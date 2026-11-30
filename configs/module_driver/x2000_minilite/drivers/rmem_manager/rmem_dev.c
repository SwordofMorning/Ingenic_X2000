// SPDX-License-Identifier: GPL-2.0
#include <linux/version.h>
#include <linux/miscdevice.h>
#include <linux/ioctl.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <soc/base.h>
#include <linux/slab.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/dmaengine.h>
#include <linux/vmalloc.h>
#include <linux/list.h>
#include <linux/uaccess.h>
#include <linux/limits.h>
#include <linux/mm.h>
#include <linux/mmap_lock.h>
#include <linux/capability.h>
#include <asm/addrspace.h>
#include <asm/cacheflush.h>

#include "rmem_manager.h"

#define rmem_extra_data rmem_alloc_data

#define CMD_RMEM_ALLOC                _IOWR('R', 120, struct rmem_alloc_data *)
#define CMD_RMEM_FREE                 _IOWR('R', 121, struct rmem_alloc_data *)
#define CMD_RMEM_CACHE                _IOWR('W', 122, void *)
#define CMD_RMEM_RECT_CACHE           _IOWR('W', 123, void *)
#define CMD_RMEM_ADD_EXTRA_MEM        _IOWR('W', 124, struct rmem_extra_data *)

/* 32-bit MIPS KSEG0 direct-mapped physical address ceiling (512 MiB) */
#define RMEM_KSEG0_PHYS_LIMIT         0x20000000ULL
#define RMEM_CACHE_CHUNK_SIZE         (256UL * 1024UL)
#define RMEM_RECT_RESCHED_ROWS        64
#define RMEM_MAX_RECT_H               16384
#define RMEM_MAX_RECT_W               (64 << 20)

struct rmem_private_data {
    struct list_head alloc_list;
    struct mutex lock;
};

struct rmem_alloc_data {
    unsigned int size;
    void *mem;
};

struct rmem_alloc_data_list {
    struct list_head link;
    unsigned int size;
    void *mem;
};

enum rmem_cache_type {
    rmem_cache_dev_to_mem,
    rmem_cache_mem_to_dev,
};

static int add_alloc_data(struct rmem_private_data *pdata, void *mem, unsigned int size)
{
    struct rmem_alloc_data_list *node = vmalloc(sizeof(*node));

    if (!node)
        return -ENOMEM;

    node->size = size;
    node->mem = mem;

    mutex_lock(&pdata->lock);

    list_add_tail(&node->link, &pdata->alloc_list);

    mutex_unlock(&pdata->lock);
    return 0;
}

static int delete_alloc_data(struct rmem_private_data *pdata, void *mem,
                             unsigned int *size_out)
{
    struct rmem_alloc_data_list *pos;
    int is_found = 0;

    mutex_lock(&pdata->lock);

    list_for_each_entry(pos, &pdata->alloc_list, link) {
        if (pos->mem == mem) {
            is_found = 1;
            if (size_out)
                *size_out = pos->size;
            list_del(&pos->link);
            vfree(pos);
            break;
        }
    }

    if (!is_found)
        pr_warn("RMEM: can not find this mem = %p\n", mem);

    mutex_unlock(&pdata->lock);
    return is_found;
}

static bool rmem_phys_range_owned_locked(struct rmem_private_data *pdata,
                                         u64 phys_start, u64 phys_end)
{
    struct rmem_alloc_data_list *pos;

    if (phys_end <= phys_start)
        return false;

    list_for_each_entry(pos, &pdata->alloc_list, link) {
        u64 base = (u64)virt_to_phys(pos->mem);
        u64 limit = base + (u64)pos->size;

        if (limit >= base && phys_start >= base && phys_end <= limit)
            return true;
    }

    return false;
}

/*
 * Caller must hold mmap_read_lock(current->mm) and mutex_lock(&pdata->lock)
 * (in that order, matching rmem_mmap's mmap_write_lock -> pdata->lock order).
 *
 * Translates a validated userspace rmem VMA range to its KSEG0 kernel VA so
 * cache hit ops never traverse user TLB entries under preempt_disable()
 * (eliminating TLB-Invalid / JTLB-eviction oopses). On X2000 XBurst2, L1D is
 * 32 KiB 8-way (4 KiB/way == PAGE_SIZE, cpu_has_dc_aliases == 0) and L2 is
 * PIPT, so KSEG0 hit ops alias-free match the user VA's cache lines.
 */
static int rmem_resolve_user_kaddr_locked(struct file *filp,
                                          struct rmem_private_data *pdata,
                                          unsigned long addr,
                                          u64 span,
                                          unsigned long *kaddr_out)
{
    struct vm_area_struct *vma;
    u64 phys_start, phys_end;

    if (!current->mm)
        return -EINVAL;

    if (!addr || !span || addr >= TASK_SIZE ||
        span > (u64)TASK_SIZE || (u64)addr + span > (u64)TASK_SIZE)
        return -EFAULT;

    vma = find_vma(current->mm, addr);
    if (!vma || vma->vm_start > addr)
        return -EFAULT;

    if (vma->vm_file != filp)
        return -EINVAL;

    if (span > (u64)(vma->vm_end - addr))
        return -EFAULT;

    if (vma->vm_pgoff > (ULONG_MAX >> PAGE_SHIFT))
        return -EINVAL;

    phys_start = ((u64)vma->vm_pgoff << PAGE_SHIFT) +
                 (u64)(addr - vma->vm_start);
    phys_end = phys_start + span;
    if (phys_end < phys_start || phys_end > RMEM_KSEG0_PHYS_LIMIT)
        return -EINVAL;

    if (!rmem_phys_range_owned_locked(pdata, phys_start, phys_end))
        return -EINVAL;

    *kaddr_out = (unsigned long)CKSEG0ADDR((unsigned long)phys_start);
    return 0;
}

static void rmem_cache_flush_chunk(unsigned long kaddr, unsigned long size,
                                   enum rmem_cache_type type)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0)
    if (type == rmem_cache_dev_to_mem)
        dma_cache_inv(kaddr, size);
    else
        dma_cache_wback(kaddr, size);
#else
    if (type == rmem_cache_dev_to_mem)
        dma_cache_sync(NULL, (void *)kaddr, size, DMA_DEV_TO_MEM);
    else
        dma_cache_sync(NULL, (void *)kaddr, size, DMA_MEM_TO_DEV);
#endif
}

static void rmem_cache_flush_range(unsigned long kaddr, unsigned long size,
                                   enum rmem_cache_type type)
{
    unsigned long remaining = size;
    unsigned long cur = kaddr;

    while (remaining > 0) {
        unsigned long chunk = min(remaining, RMEM_CACHE_CHUNK_SIZE);

        /* Keep internal chunk boundaries page-aligned to avoid extra edge
         * writebacks when invalidating unaligned buffers. */
        if (chunk < remaining && !PAGE_ALIGNED(cur + chunk)) {
            unsigned long aligned_end = ALIGN(cur + chunk, PAGE_SIZE);

            if (aligned_end > cur && aligned_end - cur < remaining)
                chunk = aligned_end - cur;
        }

        rmem_cache_flush_chunk(cur, chunk, type);
        cur += chunk;
        remaining -= chunk;

        if (remaining > 0)
            cond_resched();
    }
}

static int rmem_rect_cache_flush(
    unsigned long kaddr, int rect_w, int rect_h, int stride,
    enum rmem_cache_type type)
{
    int i;

    for (i = 0; i < rect_h; i++) {
        unsigned long line_addr = kaddr + (unsigned long)stride * (unsigned long)i;

        rmem_cache_flush_range(line_addr, (unsigned long)rect_w, type);
        if (((i + 1) & (RMEM_RECT_RESCHED_ROWS - 1)) == 0)
            cond_resched();
    }

    return 0;
}

static int rmem_open(struct inode *inode, struct file *filp)
{
    struct rmem_private_data *pdata = vmalloc(sizeof(*pdata));

    if (!pdata)
        return -ENOMEM;

    INIT_LIST_HEAD(&pdata->alloc_list);

    mutex_init(&pdata->lock);

    filp->private_data = pdata;
    return 0;
}

static int rmem_release(struct inode *inode, struct file *filp)
{
    struct rmem_private_data *pdata = filp->private_data;
    struct rmem_alloc_data_list *pos, *next;

    if (!pdata)
        return 0;

    mutex_lock(&pdata->lock);

    list_for_each_entry_safe(pos, next, &pdata->alloc_list, link) {
        pr_warn("RMEM: source not free, pid = %d, name = %s, mem = %p, size = %u\n",
                task_pid_nr(current), current->comm, pos->mem, pos->size);

        rmem_free(pos->mem, (int)pos->size);

        list_del(&pos->link);
        vfree(pos);
    }

    mutex_unlock(&pdata->lock);

    vfree(pdata);
    filp->private_data = NULL;

    return 0;
}

static long rmem_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    struct rmem_private_data *pdata = filp->private_data;
    int ret = 0;

    if (!pdata)
        return -EINVAL;

    switch (cmd) {
    case CMD_RMEM_ALLOC: {
        struct rmem_alloc_data data;
        unsigned int size;
        void *mem;

        if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
            return -EFAULT;
        if (!data.size || data.size > (unsigned int)INT_MAX - (PAGE_SIZE - 1))
            return -EINVAL;

        size = ALIGN(data.size, PAGE_SIZE);
        if (!size || size > (unsigned int)INT_MAX)
            return -EINVAL;

        mem = rmem_alloc_aligned((int)size, PAGE_SIZE);
        if (!mem) {
            pr_err("RMEM: alloc memory %u err\n", size);
            return -ENOMEM;
        }

        ret = add_alloc_data(pdata, mem, size);
        if (ret) {
            rmem_free(mem, (int)size);
            return ret;
        }

        data.mem = (void *)(unsigned long)virt_to_phys(mem);
        if (copy_to_user((void __user *)arg, &data, sizeof(data))) {
            unsigned int alloc_size = 0;

            if (delete_alloc_data(pdata, mem, &alloc_size))
                rmem_free(mem, (int)alloc_size);
            return -EFAULT;
        }
        break;
    }

    case CMD_RMEM_FREE: {
        struct rmem_alloc_data data;
        unsigned long phys;
        unsigned int alloc_size = 0;
        void *mem;

        if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
            return -EFAULT;

        phys = (unsigned long)data.mem;
        if (!phys || !PAGE_ALIGNED(phys) ||
            (u64)phys >= RMEM_KSEG0_PHYS_LIMIT)
            return -EINVAL;

        mem = (void *)CKSEG0ADDR(phys);
        if (!delete_alloc_data(pdata, mem, &alloc_size))
            return -EINVAL;

        rmem_free(mem, (int)alloc_size);
        break;
    }

    case CMD_RMEM_CACHE: {
        unsigned long array[3];
        unsigned long addr;
        unsigned long kaddr = 0;
        int size;
        enum rmem_cache_type type;

        if (copy_from_user(array, (void __user *)arg, sizeof(array)))
            return -EFAULT;

        addr = array[0];
        size = (int)array[1];
        type = (enum rmem_cache_type)array[2];

        if (type != rmem_cache_dev_to_mem && type != rmem_cache_mem_to_dev)
            return -EINVAL;
        if (!addr || size <= 0)
            return -EINVAL;
        if (addr >= TASK_SIZE || (u64)addr + (u64)size > (u64)TASK_SIZE)
            return -EFAULT;
        if (!current->mm)
            return -EINVAL;

        mmap_read_lock(current->mm);
        mutex_lock(&pdata->lock);
        ret = rmem_resolve_user_kaddr_locked(filp, pdata, addr,
                                             (u64)size, &kaddr);
        if (!ret)
            rmem_cache_flush_range(kaddr, (unsigned long)size, type);
        mutex_unlock(&pdata->lock);
        mmap_read_unlock(current->mm);
        break;
    }

    case CMD_RMEM_RECT_CACHE: {
        unsigned long array[5];
        unsigned long addr;
        unsigned long kaddr = 0;
        int rect_w, rect_h, stride;
        enum rmem_cache_type type;
        u64 total_span;

        if (copy_from_user(array, (void __user *)arg, sizeof(array)))
            return -EFAULT;

        addr = array[0];
        rect_w = (int)array[1];
        rect_h = (int)array[2];
        stride = (int)array[3];
        type = (enum rmem_cache_type)array[4];

        if (type != rmem_cache_dev_to_mem && type != rmem_cache_mem_to_dev)
            return -EINVAL;
        if (!addr || rect_w <= 0 || rect_h <= 0 || stride < rect_w)
            return -EINVAL;
        if (rect_h > RMEM_MAX_RECT_H || rect_w > RMEM_MAX_RECT_W)
            return -EINVAL;

        total_span = (u64)(rect_h - 1) * (u64)stride + (u64)rect_w;
        if (total_span > (u64)TASK_SIZE ||
            addr >= TASK_SIZE ||
            (u64)addr + total_span > (u64)TASK_SIZE)
            return -EFAULT;
        if (!current->mm)
            return -EINVAL;

        mmap_read_lock(current->mm);
        mutex_lock(&pdata->lock);
        ret = rmem_resolve_user_kaddr_locked(filp, pdata, addr,
                                             total_span, &kaddr);
        if (!ret)
            ret = rmem_rect_cache_flush(kaddr, rect_w, rect_h, stride, type);
        mutex_unlock(&pdata->lock);
        mmap_read_unlock(current->mm);
        break;
    }

    case CMD_RMEM_ADD_EXTRA_MEM: {
        struct rmem_extra_data data;
        unsigned long phys;
        u64 end;

        if (!capable(CAP_SYS_ADMIN))
            return -EPERM;

        if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
            return -EFAULT;

        phys = (unsigned long)data.mem;
        if (!phys || !PAGE_ALIGNED(phys))
            return -EINVAL;
        if (!data.size || data.size > (unsigned int)INT_MAX ||
            !PAGE_ALIGNED(data.size))
            return -EINVAL;

        end = (u64)phys + (u64)data.size;
        if (end < (u64)phys || end > RMEM_KSEG0_PHYS_LIMIT)
            return -EINVAL;

        ret = rmem_add_extra_mem(phys, (int)data.size);
        if (ret < 0)
            ret = -EINVAL;
        break;
    }

    default:
        pr_err("RMEM: not support this cmd: 0x%x\n", cmd);
        ret = -ENOTTY;
        break;
    }

    return ret;
}

static int rmem_mmap(struct file *file, struct vm_area_struct *vma)
{
    struct rmem_private_data *pdata = file->private_data;
    size_t size = vma->vm_end - vma->vm_start;
    u64 offset, end;
    int ret = 0;

    if (!pdata || !size)
        return -EINVAL;

    if (vma->vm_pgoff > (ULONG_MAX >> PAGE_SHIFT))
        return -EINVAL;

    offset = (u64)vma->vm_pgoff << PAGE_SHIFT;
    end = offset + (u64)size;
    if (end < offset || end > RMEM_KSEG0_PHYS_LIMIT)
        return -EINVAL;

    mutex_lock(&pdata->lock);
    if (!rmem_phys_range_owned_locked(pdata, offset, end)) {
        mutex_unlock(&pdata->lock);
        return -EINVAL;
    }

    vma->vm_flags |= VM_IO;
    pgprot_val(vma->vm_page_prot) &= ~_CACHE_MASK;
    pgprot_val(vma->vm_page_prot) |= 0;

    if (io_remap_pfn_range(vma,
                vma->vm_start,
                vma->vm_pgoff,
                size,
                vma->vm_page_prot)) {
        ret = -EAGAIN;
    }
    mutex_unlock(&pdata->lock);
    return ret;
}

static struct file_operations rmem_misc_fops = {
    .open = rmem_open,
    .release = rmem_release,
    .unlocked_ioctl = rmem_ioctl,
    .mmap = rmem_mmap,
};

static struct miscdevice rmem_mdev = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "rmem_manager",
    .fops = &rmem_misc_fops,
};

void rmem_dev_register(void)
{
    int ret;

    ret = misc_register(&rmem_mdev);
    BUG_ON(ret < 0);
}

void rmem_dev_unregister(void)
{
    misc_deregister(&rmem_mdev);
}
