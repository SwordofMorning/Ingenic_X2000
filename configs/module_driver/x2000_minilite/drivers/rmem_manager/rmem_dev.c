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
#include <linux/smp.h>
#include <linux/fcntl.h>
#include <asm/addrspace.h>
#include <asm/cacheflush.h>
#include <asm/cacheops.h>
#include <asm/r4kcache.h>
#include <asm/io.h>
#include <asm/pgtable-bits.h>

#include "rmem_manager.h"

#define rmem_extra_data rmem_alloc_data

#define CMD_RMEM_ALLOC                _IOWR('R', 120, struct rmem_alloc_data *)
#define CMD_RMEM_FREE                 _IOWR('R', 121, struct rmem_alloc_data *)
#define CMD_RMEM_CACHE                _IOWR('W', 122, void *)
#define CMD_RMEM_RECT_CACHE           _IOWR('W', 123, void *)
#define CMD_RMEM_ADD_EXTRA_MEM        _IOWR('W', 124, struct rmem_extra_data *)

/* 32-bit MIPS KSEG0 direct-mapped physical address ceiling (512 MiB) */
#define RMEM_KSEG0_PHYS_LIMIT         0x20000000ULL

/*
 * X2000 XBurst2 has dual-core non-inclusive 32 KiB L1D (cpu_has_inclusive_pcaches == 0)
 * + shared PIPT L2. Passing size >= dcache_size (32 KiB) to r4k_dma_cache_inv()
 * triggers r4k_blast_dcache() (Index_Writeback_Inv_D), corrupting DEV_TO_MEM DMA
 * buffers with dirty L1D writebacks! Keep L2/dma_cache_* sub-chunks strictly at
 * 16 KiB (< 32 KiB) and run cross-CPU L1D hit ops via on_each_cpu() in 64 KiB
 * scheduling batches.
 */
#define RMEM_CACHE_L2_CHUNK_SIZE      (16UL * 1024UL)
#define RMEM_CACHE_BATCH_SIZE         (64UL * 1024UL)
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

struct rmem_alloc_block {
    struct list_head link;
    struct rmem_private_data *pdata;
    unsigned int size;
    void *mem;
    unsigned int vma_refcnt;
    bool unlinked;
};

enum rmem_cache_type {
    rmem_cache_dev_to_mem,
    rmem_cache_mem_to_dev,
};

struct rmem_cache_range_args {
    unsigned long start;
    unsigned long end;
};

static void rmem_vma_open(struct vm_area_struct *vma)
{
    struct rmem_alloc_block *block = vma->vm_private_data;

    if (!block || !block->pdata)
        return;

    mutex_lock(&block->pdata->lock);
    block->vma_refcnt++;
    mutex_unlock(&block->pdata->lock);
}

static void rmem_vma_close(struct vm_area_struct *vma)
{
    struct rmem_alloc_block *block = vma->vm_private_data;
    struct rmem_private_data *pdata;
    void *mem_to_free = NULL;
    unsigned int size_to_free = 0;

    if (!block || !block->pdata)
        return;

    pdata = block->pdata;
    mutex_lock(&pdata->lock);
    if (WARN_ON(block->vma_refcnt == 0)) {
        mutex_unlock(&pdata->lock);
        return;
    }

    block->vma_refcnt--;
    if (block->vma_refcnt == 0 && block->unlinked) {
        list_del(&block->link);
        mem_to_free = block->mem;
        size_to_free = block->size;
        kfree(block);
    }
    mutex_unlock(&pdata->lock);

    if (mem_to_free)
        rmem_free(mem_to_free, (int)size_to_free);
}

static const struct vm_operations_struct rmem_vm_ops = {
    .open = rmem_vma_open,
    .close = rmem_vma_close,
};

static int add_alloc_data(struct rmem_private_data *pdata, void *mem, unsigned int size)
{
    struct rmem_alloc_block *node = kzalloc(sizeof(*node), GFP_KERNEL);

    if (!node)
        return -ENOMEM;

    node->pdata = pdata;
    node->size = size;
    node->mem = mem;
    node->vma_refcnt = 0;
    node->unlinked = false;

    mutex_lock(&pdata->lock);
    list_add_tail(&node->link, &pdata->alloc_list);
    mutex_unlock(&pdata->lock);
    return 0;
}

/*
 * Marks an active allocation unlinked from user handles so double-free and
 * new mmap() calls are rejected immediately, but returns physical pages to
 * rmem_free() ONLY when vma_refcnt == 0 (otherwise deferred to rmem_vma_close).
 */
static int unlink_alloc_data(struct rmem_private_data *pdata, void *mem)
{
    struct rmem_alloc_block *pos;
    void *mem_to_free = NULL;
    unsigned int size_to_free = 0;
    int is_found = 0;

    mutex_lock(&pdata->lock);
    list_for_each_entry(pos, &pdata->alloc_list, link) {
        if (pos->mem == mem && !pos->unlinked) {
            is_found = 1;
            pos->unlinked = true;
            if (pos->vma_refcnt == 0) {
                list_del(&pos->link);
                mem_to_free = pos->mem;
                size_to_free = pos->size;
                kfree(pos);
            }
            break;
        }
    }
    mutex_unlock(&pdata->lock);

    if (!is_found) {
        pr_warn("RMEM: can not find active mem = %p\n", mem);
        return 0;
    }

    if (mem_to_free)
        rmem_free(mem_to_free, (int)size_to_free);

    return 1;
}

static struct rmem_alloc_block *
rmem_find_owned_block_locked(struct rmem_private_data *pdata,
                             u64 phys_start, u64 phys_end)
{
    struct rmem_alloc_block *pos;

    if (phys_end <= phys_start)
        return NULL;

    list_for_each_entry(pos, &pdata->alloc_list, link) {
        u64 base;
        u64 limit;

        if (pos->unlinked)
            continue;

        base = (u64)virt_to_phys(pos->mem);
        limit = base + (u64)pos->size;
        if (limit >= base && phys_start >= base && phys_end <= limit)
            return pos;
    }

    return NULL;
}

/*
 * Caller must hold mmap_read_lock(current->mm) and mutex_lock(&pdata->lock)
 * (in that order, matching rmem_mmap's mmap_write_lock -> pdata->lock order).
 *
 * Translates a validated userspace rmem VMA range to its KSEG0 kernel VA so
 * cache hit ops never traverse user TLB entries under IPI / preempt_disable().
 * On X2000 XBurst2, L1D is 32 KiB 8-way (4 KiB/way == PAGE_SIZE,
 * cpu_has_dc_aliases == 0) and L2 is PIPT, so KSEG0 hit ops alias-free match
 * the user VA's cache lines when mapped with _page_cachable_default (CCA=3).
 */
static int rmem_resolve_user_kaddr_locked(struct file *filp,
                                          struct rmem_private_data *pdata,
                                          unsigned long addr,
                                          u64 span,
                                          unsigned long *kaddr_out)
{
    struct vm_area_struct *vma;
    struct rmem_alloc_block *block;
    u64 phys_start, phys_end;

    if (!current->mm)
        return -EINVAL;

    if (!addr || !span || addr >= TASK_SIZE ||
        span > (u64)TASK_SIZE || (u64)addr + span > (u64)TASK_SIZE)
        return -EFAULT;

    vma = find_vma(current->mm, addr);
    if (!vma || vma->vm_start > addr)
        return -EFAULT;

    if (vma->vm_file != filp || vma->vm_ops != &rmem_vm_ops)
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

    block = rmem_find_owned_block_locked(pdata, phys_start, phys_end);
    if (!block || vma->vm_private_data != block)
        return -EINVAL;

    *kaddr_out = (unsigned long)CKSEG0ADDR((unsigned long)phys_start);
    return 0;
}

static void rmem_smp_wback_inv_l1d(void *info)
{
    const struct rmem_cache_range_args *args = info;

    blast_dcache_range(args->start, args->end);
    __sync();
}

static void rmem_smp_inv_l1d_edges(void *info)
{
    const struct rmem_cache_range_args *args = info;
    unsigned long lsize = cpu_dcache_line_size();
    unsigned long cmask = lsize - 1;
    unsigned long lmask = ~cmask;
    unsigned long start = args->start;
    unsigned long end = args->end;

    if (start & cmask) {
        flush_dcache_line(start & lmask);
        start = (start + cmask) & lmask;
    }
    if (end & cmask) {
        flush_dcache_line((end - 1) & lmask);
        end = end & lmask;
    }
    if (start < end)
        blast_inv_dcache_range(start, end);
    __sync();
}

static void rmem_smp_inv_l1d_pure(void *info)
{
    const struct rmem_cache_range_args *args = info;

    blast_inv_dcache_range(args->start, args->end);
    __sync();
}

static void rmem_cache_flush_batch(unsigned long kaddr, unsigned long size,
                                   enum rmem_cache_type type)
{
    struct rmem_cache_range_args args;
    unsigned long sub_cur;
    unsigned long sub_rem;

    if (!size)
        return;

    args.start = kaddr;
    args.end = kaddr + size;

    if (type == rmem_cache_mem_to_dev) {
        /* 1. Push dirty lines out of ALL online CPUs' non-inclusive L1D */
        on_each_cpu(rmem_smp_wback_inv_l1d, &args, 1);

        /* 2. Writeback + invalidate shared L2 in < 32 KiB chunks */
        sub_cur = kaddr;
        sub_rem = size;
        while (sub_rem > 0) {
            unsigned long sub = min(sub_rem, RMEM_CACHE_L2_CHUNK_SIZE);

            dma_cache_wback_inv(sub_cur, sub);
            sub_cur += sub;
            sub_rem -= sub;
        }
    } else {
        /* 1. Invalidate L1D across ALL online CPUs without dirty writeback
         *    on interior lines before invalidating L2 */
        on_each_cpu(rmem_smp_inv_l1d_edges, &args, 1);

        /* 2. Invalidate shared L2 in < 32 KiB page-aligned chunks (never
         *    triggering r4k_blast_dcache's Index_Writeback_Inv_D!) */
        sub_cur = kaddr;
        sub_rem = size;
        while (sub_rem > 0) {
            unsigned long sub = min(sub_rem, RMEM_CACHE_L2_CHUNK_SIZE);

            if (sub < sub_rem && !PAGE_ALIGNED(sub_cur + sub)) {
                unsigned long aligned_end = ALIGN(sub_cur + sub, PAGE_SIZE);

                if (aligned_end > sub_cur && aligned_end - sub_cur < sub_rem &&
                    aligned_end - sub_cur <= RMEM_CACHE_L2_CHUNK_SIZE)
                    sub = aligned_end - sub_cur;
                else if ((sub_cur + sub) & ~PAGE_MASK)
                    sub = (sub_cur + sub) - ((sub_cur + sub) & ~PAGE_MASK);
            }

            dma_cache_inv(sub_cur, sub);
            sub_cur += sub;
            sub_rem -= sub;
        }

        /* 3. Discard any speculative L1D line fetched on any CPU before bc_inv */
        on_each_cpu(rmem_smp_inv_l1d_pure, &args, 1);
    }
}

static void rmem_cache_flush_range(unsigned long kaddr, unsigned long size,
                                   enum rmem_cache_type type)
{
    unsigned long remaining = size;
    unsigned long cur = kaddr;

    while (remaining > 0) {
        unsigned long batch = min(remaining, RMEM_CACHE_BATCH_SIZE);

        /* Keep internal batch boundaries page-aligned to avoid artificial
         * unaligned edge writebacks when invalidating unaligned buffers. */
        if (batch < remaining && !PAGE_ALIGNED(cur + batch)) {
            unsigned long aligned_end = ALIGN(cur + batch, PAGE_SIZE);

            if (aligned_end > cur && aligned_end - cur < remaining)
                batch = aligned_end - cur;
        }

        rmem_cache_flush_batch(cur, batch, type);
        cur += batch;
        remaining -= batch;

        if (remaining > 0)
            cond_resched();
    }
}

static int rmem_rect_cache_flush(
    unsigned long kaddr, int rect_w, int rect_h, int stride,
    enum rmem_cache_type type)
{
    int i;

    if (stride == rect_w) {
        rmem_cache_flush_range(kaddr,
                               (unsigned long)rect_w * (unsigned long)rect_h,
                               type);
        return 0;
    }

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
    struct rmem_private_data *pdata = kzalloc(sizeof(*pdata), GFP_KERNEL);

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
    struct rmem_alloc_block *pos, *next;
    LIST_HEAD(to_free);
    bool empty;

    if (!pdata)
        return 0;

    mutex_lock(&pdata->lock);
    list_for_each_entry_safe(pos, next, &pdata->alloc_list, link) {
        if (!pos->unlinked) {
            pr_warn("RMEM: source not free, pid = %d, name = %s, mem = %p, size = %u\n",
                    task_pid_nr(current), current->comm, pos->mem, pos->size);
            pos->unlinked = true;
        }
        if (pos->vma_refcnt == 0)
            list_move_tail(&pos->link, &to_free);
    }
    empty = list_empty(&pdata->alloc_list);
    mutex_unlock(&pdata->lock);

    list_for_each_entry_safe(pos, next, &to_free, link) {
        list_del(&pos->link);
        rmem_free(pos->mem, (int)pos->size);
        kfree(pos);
    }

    if (likely(empty))
        kfree(pdata);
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
            unlink_alloc_data(pdata, mem);
            return -EFAULT;
        }
        break;
    }

    case CMD_RMEM_FREE: {
        struct rmem_alloc_data data;
        unsigned long phys;
        void *mem;

        if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
            return -EFAULT;

        phys = (unsigned long)data.mem;
        if (!phys || !PAGE_ALIGNED(phys) ||
            (u64)phys >= RMEM_KSEG0_PHYS_LIMIT)
            return -EINVAL;

        mem = (void *)CKSEG0ADDR(phys);
        if (!unlink_alloc_data(pdata, mem))
            return -EINVAL;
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
    struct rmem_alloc_block *block;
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
    block = rmem_find_owned_block_locked(pdata, offset, end);
    if (!block) {
        mutex_unlock(&pdata->lock);
        return -EINVAL;
    }

    vma->vm_flags |= VM_IO | VM_DONTEXPAND | VM_DONTDUMP;
    if (file->f_flags & O_DSYNC) {
        vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
    } else {
        pgprot_val(vma->vm_page_prot) =
            (pgprot_val(vma->vm_page_prot) & ~_CACHE_MASK) |
            _page_cachable_default;
    }

    if (io_remap_pfn_range(vma,
                           vma->vm_start,
                           vma->vm_pgoff,
                           size,
                           vma->vm_page_prot)) {
        ret = -EAGAIN;
    } else {
        vma->vm_ops = &rmem_vm_ops;
        vma->vm_private_data = block;
        block->vma_refcnt++;
    }
    mutex_unlock(&pdata->lock);
    return ret;
}

static const struct file_operations rmem_misc_fops = {
    .owner = THIS_MODULE,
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

static int rmem_dev_register(void)
{
    return misc_register(&rmem_mdev);
}

static void rmem_dev_unregister(void)
{
    misc_deregister(&rmem_mdev);
}
