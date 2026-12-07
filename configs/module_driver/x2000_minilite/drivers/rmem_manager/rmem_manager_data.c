// SPDX-License-Identifier: GPL-2.0
#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/io.h>
#include <linux/device.h>
#include <linux/ctype.h>
#include <linux/fs.h>
#include <asm/device.h>
#include <linux/dma-mapping.h>
#include <linux/platform_device.h>
#include <common.h>
#include <linux/string.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/of_device.h>
#include <linux/version.h>
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(4, 4, 0))
#include <linux/of_reserved_mem.h>
#endif
#include <linux/of.h>

#include "rmem_manager.h"
#include "rmem_dev.c"

#define RMEM_PAGE_SIZE 4096

static unsigned long rmem_start = 0;
module_param(rmem_start, ulong, 0644);

static unsigned int rmem_size = 0;
module_param(rmem_size, uint, 0644);

#ifndef MODULE
/*
 * Parse U-Boot SPL's "rmem=<size>@<phys>" kernel bootarg (e.g. rmem=64M@0xc000000)
 * when rmem_manager is built-in (=y), while still allowing explicit
 * rmem_manager.rmem_start / rmem_manager.rmem_size overrides on bootargs.
 */
static int __init rmem_cmdline_setup(char *str)
{
    char *endp;
    unsigned long long sz, base;

    if (!str || !*str)
        return 0;

    if (rmem_start && rmem_size)
        return 1;

    sz = memparse(str, &endp);
    if (!sz || *endp != '@')
        return 0;

    base = memparse(endp + 1, &endp);
    if (!base || sz > (unsigned long long)UINT_MAX || base > (unsigned long long)ULONG_MAX)
        return 0;

    if (!rmem_size)
        rmem_size = (unsigned int)sz;
    if (!rmem_start)
        rmem_start = (unsigned long)base;
    return 1;
}
__setup("rmem=", rmem_cmdline_setup);
#endif

static unsigned int rmem_total_size = 0;

static LIST_HEAD(free_list);
static LIST_HEAD(alloc_list);
static LIST_HEAD(index_list);
static LIST_HEAD(slab_list);
static DEFINE_MUTEX(mutex);

static struct device *rmem_src_dev = NULL;

struct rmem {
    struct list_head link;
    unsigned long alloc_addr;
    unsigned long aligned_addr;
    int size;
};

struct rmem_slab_hdr {
    struct list_head slab_link;
};

static void rmem_add_index(struct rmem *rmem)
{
    rmem->alloc_addr = 0;
    rmem->aligned_addr = 0;
    rmem->size = 0;

    list_add_tail(&rmem->link, &index_list);
}

/* Caller must hold mutex */
static int rmem_grow_index_locked(gfp_t gfp)
{
    void *page;
    struct rmem_slab_hdr *hdr;
    struct rmem *entries;
    size_t hdr_bytes = ALIGN(sizeof(struct rmem_slab_hdr), __alignof__(struct rmem));
    size_t count = (RMEM_PAGE_SIZE - hdr_bytes) / sizeof(struct rmem);
    size_t i;

    if (count == 0)
        return -ENOMEM;

    page = kzalloc(RMEM_PAGE_SIZE, gfp);
    if (!page)
        return -ENOMEM;

    hdr = (struct rmem_slab_hdr *)page;
    list_add_tail(&hdr->slab_link, &slab_list);

    entries = (struct rmem *)((char *)page + hdr_bytes);
    for (i = 0; i < count; i++)
        rmem_add_index(&entries[i]);

    return 0;
}

/* Caller must hold mutex */
static struct rmem *rmem_get_index(void)
{
    if (list_empty(&index_list)) {
        if (rmem_grow_index_locked(GFP_KERNEL) < 0 || list_empty(&index_list)) {
            pr_err("rmem: index memory is full\n");
            return NULL;
        }
    }

    return list_first_entry(&index_list, struct rmem, link);
}

/* Caller must hold mutex */
static void rmem_add_free(struct rmem *rmem)
{
    struct rmem *prev = NULL;
    struct rmem *next = NULL;
    struct rmem *iter;

    list_for_each_entry(iter, &free_list, link) {
        if (iter->alloc_addr > rmem->alloc_addr) {
            next = iter;
            break;
        }
        prev = iter;
    }

    /* Coalesce with successor if contiguous */
    if (next && rmem->alloc_addr + (unsigned long)rmem->size == next->alloc_addr) {
        rmem->size += next->size;
        list_del(&next->link);
        rmem_add_index(next);
    }

    /* Coalesce with predecessor if contiguous */
    if (prev && prev->alloc_addr + (unsigned long)prev->size == rmem->alloc_addr) {
        prev->size += rmem->size;
        rmem_add_index(rmem);
        return;
    }

    if (prev)
        list_add(&rmem->link, &prev->link);
    else
        list_add(&rmem->link, &free_list);
}

int rmem_add_extra_mem(unsigned long mem, int size)
{
    struct rmem *rmem;
    unsigned long extra_mem;

    if (!mem || size <= 0 || !PAGE_ALIGNED(mem) || !PAGE_ALIGNED(size))
        return -EINVAL;
    if ((u64)mem + (u64)size > RMEM_KSEG0_PHYS_LIMIT)
        return -EINVAL;

    extra_mem = (unsigned long)CKSEG0ADDR(mem);

    mutex_lock(&mutex);

    list_for_each_entry(rmem, &alloc_list, link) {
        if (extra_mem < rmem->alloc_addr) {
            if (extra_mem + (unsigned long)size > rmem->alloc_addr)
                goto extra_fail;
        } else {
            if (rmem->alloc_addr + (unsigned long)rmem->size > extra_mem)
                goto extra_fail;
        }
    }

    list_for_each_entry(rmem, &free_list, link) {
        if (extra_mem < rmem->alloc_addr) {
            if (extra_mem + (unsigned long)size > rmem->alloc_addr)
                goto extra_fail;
        } else {
            if (rmem->alloc_addr + (unsigned long)rmem->size > extra_mem)
                goto extra_fail;
        }
    }

    rmem = rmem_get_index();
    if (!rmem) {
        mutex_unlock(&mutex);
        return -ENOMEM;
    }

    list_del(&rmem->link);

    rmem->alloc_addr = extra_mem;
    rmem->aligned_addr = extra_mem;
    rmem->size = size;

    rmem_total_size += (unsigned int)size;

    rmem_add_free(rmem);

    mutex_unlock(&mutex);
    return 0;

extra_fail:
    pr_err("rmem: extra_mem mem 0x%lx, size %d overlaps existing rmem\n", mem, size);
    mutex_unlock(&mutex);
    return -EINVAL;
}
EXPORT_SYMBOL(rmem_add_extra_mem);

void *rmem_alloc_aligned(int size, int align)
{
    unsigned long pad;
    int need_size = 0;
    int is_found = 0;
    void *ret = NULL;
    struct rmem *rmem = NULL;
    struct rmem *rmem_new;
    unsigned long aligned_addr = 0;

    if (size <= 0)
        return NULL;

    if (align < 4)
        align = 4;

    if (align & (align - 1))
        return NULL;

    mutex_lock(&mutex);

    if (!rmem_total_size || list_empty(&free_list)) {
        ret = NULL;
        goto unlock;
    }

    list_for_each_entry(rmem, &free_list, link) {
        aligned_addr = (unsigned long)ALIGN(rmem->alloc_addr, (unsigned long)align);
        if (aligned_addr < rmem->alloc_addr)
            continue;
        pad = aligned_addr - rmem->alloc_addr;
        if (pad > (unsigned long)(INT_MAX - size))
            continue;
        need_size = size + (int)pad;

        if (rmem->size >= need_size) {
            is_found = 1;
            break;
        }
    }

    if (!is_found) {
        ret = NULL;
        goto unlock;
    }

    rmem->aligned_addr = aligned_addr;
    if (rmem->size - need_size < 4) {
        list_del(&rmem->link);
        list_add_tail(&rmem->link, &alloc_list);
        ret = (void *)rmem->aligned_addr;
        goto unlock;
    }

    rmem_new = rmem_get_index();
    if (!rmem_new) {
        ret = NULL;
        goto unlock;
    }

    list_del(&rmem_new->link);
    list_del(&rmem->link);

    rmem_new->alloc_addr = rmem->alloc_addr + (unsigned long)need_size;
    rmem_new->aligned_addr = rmem_new->alloc_addr;
    rmem_new->size = rmem->size - need_size;
    rmem_add_free(rmem_new);

    rmem->aligned_addr = aligned_addr;
    rmem->size = need_size;
    list_add_tail(&rmem->link, &alloc_list);

    ret = (void *)rmem->aligned_addr;

unlock:
    mutex_unlock(&mutex);
    return ret;
}
EXPORT_SYMBOL(rmem_alloc_aligned);

void *rmem_alloc(int size)
{
    return rmem_alloc_aligned(size, 4);
}
EXPORT_SYMBOL(rmem_alloc);

void rmem_free(void *ptr, int size)
{
    int is_found = 0;
    unsigned long aligned_addr = (unsigned long)ptr;
    struct rmem *alloc = NULL;

    (void)size;
    if (!ptr)
        return;

    mutex_lock(&mutex);

    list_for_each_entry(alloc, &alloc_list, link) {
        if (alloc->aligned_addr == aligned_addr) {
            is_found = 1;
            break;
        }
    }

    if (!is_found) {
        pr_err("rmem: this addr: %p not rmem_alloc\n", ptr);
        mutex_unlock(&mutex);
        return;
    }

    list_del(&alloc->link);
    rmem_add_free(alloc);

    mutex_unlock(&mutex);
}
EXPORT_SYMBOL(rmem_free);

static int rmem_init(void)
{
    struct rmem *rmem;

    if (!rmem_size) {
        pr_info("rmem: no rmem region configured (rmem_size=0)\n");
        return 0;
    }

    if (!rmem_start || !PAGE_ALIGNED(rmem_start) || !PAGE_ALIGNED(rmem_size) ||
        (u64)rmem_start + (u64)rmem_size > RMEM_KSEG0_PHYS_LIMIT ||
        rmem_size > (unsigned int)INT_MAX) {
        pr_err("rmem: invalid rmem_start=0x%lx rmem_size=0x%x\n",
               rmem_start, rmem_size);
        return -EINVAL;
    }

    mutex_lock(&mutex);
    if (rmem_grow_index_locked(GFP_KERNEL) < 0) {
        mutex_unlock(&mutex);
        return -ENOMEM;
    }

    rmem = rmem_get_index();
    if (!rmem) {
        mutex_unlock(&mutex);
        return -ENOMEM;
    }
    list_del(&rmem->link);

    rmem->alloc_addr = (unsigned long)CKSEG0ADDR(rmem_start);
    rmem->aligned_addr = rmem->alloc_addr;
    rmem->size = (int)rmem_size;

    rmem_total_size = rmem_size;
    list_add_tail(&rmem->link, &free_list);
    mutex_unlock(&mutex);

    return 0;
}

static void rmem_cleanup_slabs(void)
{
    struct rmem_slab_hdr *hdr, *next;

    mutex_lock(&mutex);
    if (!list_empty(&alloc_list))
        pr_warn("rmem: unloading while alloc_list is non-empty\n");

    INIT_LIST_HEAD(&free_list);
    INIT_LIST_HEAD(&alloc_list);
    INIT_LIST_HEAD(&index_list);

    list_for_each_entry_safe(hdr, next, &slab_list, slab_link) {
        list_del(&hdr->slab_link);
        kfree(hdr);
    }

    rmem_total_size = 0;
    mutex_unlock(&mutex);
}

static int rmem_src_probe(struct platform_device *pdev)
{
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(4, 4, 0))
    int ret;

    ret = of_reserved_mem_device_init(&pdev->dev);
    if (ret) {
        dev_warn(&pdev->dev, "failed to init reserved mem\n");
        return ret;
    }
#endif

    rmem_src_dev = &pdev->dev;
    return 0;
}

static int rmem_src_remove(struct platform_device *pdev)
{
    if (rmem_src_dev == &pdev->dev)
        rmem_src_dev = NULL;
    return 0;
}

static const struct of_device_id rmem_src_of_match[] = {
    { .compatible = "ingenic,md-rmem-src" },
    {},
};

static struct platform_driver rmem_src_driver = {
    .probe = rmem_src_probe,
    .remove = rmem_src_remove,
    .driver = {
        .name = "rmem_src",
        .of_match_table = rmem_src_of_match,
    },
};

static int rmem_manager_probe(struct platform_device *pdev)
{
    int ret;

    rmem_src_dev = &pdev->dev;

    ret = rmem_init();
    if (ret)
        return ret;

    ret = rmem_dev_register();
    if (ret) {
        rmem_cleanup_slabs();
        return ret;
    }

    return 0;
}

static int rmem_manager_remove(struct platform_device *pdev)
{
    (void)pdev;
    rmem_dev_unregister();
    rmem_cleanup_slabs();
    return 0;
}

static struct platform_driver rmem_manager_driver = {
    .probe = rmem_manager_probe,
    .remove = rmem_manager_remove,
    .driver = {
        .owner = THIS_MODULE,
        .name = "rmem-manager",
    },
};

/* stop no dev release warning */
static void jz_hash_dev_release(struct device *dev)
{
    (void)dev;
}

static struct platform_device rmem_manager_device = {
    .name = "rmem-manager",
    .dev  = {
        .release = jz_hash_dev_release,
    },
};

static int __init rmem_manager_init(void)
{
    int ret;

    ret = platform_device_register(&rmem_manager_device);
    if (ret)
        return ret;

    ret = platform_driver_register(&rmem_manager_driver);
    if (ret) {
        platform_device_unregister(&rmem_manager_device);
        return ret;
    }

    ret = platform_driver_register(&rmem_src_driver);
    if (ret) {
        platform_driver_unregister(&rmem_manager_driver);
        platform_device_unregister(&rmem_manager_device);
        return ret;
    }

    return 0;
}
#ifdef MODULE
module_init(rmem_manager_init);
#else
fs_initcall_sync(rmem_manager_init);
#endif

static void __exit rmem_manager_exit(void)
{
    platform_driver_unregister(&rmem_src_driver);
    platform_driver_unregister(&rmem_manager_driver);
    platform_device_unregister(&rmem_manager_device);
}
module_exit(rmem_manager_exit);

MODULE_DESCRIPTION("Ingenic rmem_manager driver");
MODULE_LICENSE("GPL");
