#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/clk.h>
#include <linux/slab.h>
#include <linux/irq.h>
#include <linux/interrupt.h>
#include <linux/fb.h>
#include <linux/dma-mapping.h>
#include <linux/platform_device.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/spinlock.h>
#include <linux/mm.h>
#include <linux/list.h>
#include <linux/string.h>
#include <linux/delay.h>
#include <linux/vmalloc.h>
#include <linux/sched.h>
#include <linux/ioctl.h>
#include <linux/compiler.h>
#include <linux/uaccess.h>
#include <linux/smp.h>
#include <linux/fcntl.h>
#include <asm/cacheflush.h>
#include <asm/r4kcache.h>
#include <asm/pgtable-bits.h>
#include <soc/base.h>

#include "common.h"

#include "drivers/rmem_manager/rmem_manager.h"

#include "../mipi_dsi/jz_mipi_dsi.c"
#include "lcdc.c"
#include "../fb_layer_mixer/fb_layer_mixer.h"
#include "../rotator/rotator.h"

#define CMD_set_cfg       _IOWR('i', 80, struct lcdc_layer)
#define CMD_enable_cfg    _IO('i', 81)
#define CMD_disable_cfg   _IO('i', 82)
#define CMD_read_reg      _IOWR('i', 83, unsigned long)
#define CMD_get_wb_index  _IOR('i', 84, int)
#define CMD_sync_cache    _IOW('i', 85, unsigned int)

#define JZFB_CACHE_L2_CHUNK_SIZE  (16UL * 1024UL)
#define JZFB_CACHE_BATCH_SIZE     (256UL * 1024UL)

enum display_mode {
    COMPOSER_DISPLAY,
    SRDMA_DISPLAY,
};

struct fb_mem_info {
    void *fb_mem;
    enum fb_fmt fb_fmt;
    unsigned int xres;
    unsigned int yres;
    unsigned int bytes_per_line;
    unsigned int bytes_per_frame;
    unsigned int frame_count;
};

struct fbdev_user_config {
    int width;
    int height;
    int xpos;
    int ypos;
    int scaling_enable;
    int scaling_width;
    int scaling_height;
};

struct fbdev_data {
    struct mutex dev_lock;
    struct fb_info *fb;
    int is_enable;
    int is_power_on;

    int frame_count;
    unsigned int alpha;
    void *fb_mem;
    unsigned int fb_mem_size;
    struct fb_mem_info user;
    struct fb_videomode videomode;

    int is_user_setting;
    struct lcdc_layer user_cfg;
    struct lcdc_layer layer_cfg;
    struct srdma_cfg srdma_cfg;

    int enable_fbdev_user_cfg;
    struct fbdev_user_config fbdev_user_cfg;

    int is_display;
};

struct lcdc_frame {
    struct framedesc *framedesc;
    struct layerdesc *layers[4];
    struct srdmadesc *srdmadesc;
};

#define State_clear 0
#define State_display_start   1
#define State_display_end     2

static struct {
    int underrun_count;
    int display_count;

    struct clk *clk;
    struct clk *pclk;
    int irq;
    struct mutex lock;
    struct mutex frames_lock;
    spinlock_t spinlock;

    struct lcdc_frame frames[3];
    struct lcdc_frame *active_hw_frame;
    struct lcdc_data *pdata;
    enum display_mode display_mode;
    int is_inited;
    int is_enabled;
    int is_open;
    int display_state;
    int pan_display_sync;
    int frame_index;
    int wb_index;
    int last_wb_index;

    wait_queue_head_t wait_queue;

    struct fbdev_data fbdev[5];

    int layer_xres;
    int layer_yres;
    void *rotator_buf;
    struct rotator_config_data rotator;

    int mixer_enable;
    struct fb_layer_mixer_dev *mixer;
    struct fb_layer_mixer_output_cfg mixer_cfg;

    int use_default_order;
    int vpg_active;
    int vpg_keep;
    int dsi_standby;
    int registering;
    int unregistering;

    struct device *dev;
} jzfb = {
    .pan_display_sync = 1,
    .fbdev = {
        [0] = { .is_enable = 1, .frame_count = 0, .alpha = 255 },
        [1] = { .is_enable = 1, .frame_count = 0, .alpha = 255 },
        [2] = { .is_enable = 1, .frame_count = 2, .alpha = 255 },
        [3] = { .is_enable = 0, .frame_count = 0, .alpha = 255 },
        [4] = { .is_enable = 0, .frame_count = 0, .alpha = 0 },
    },
};

int lcd_is_inited = 0;
module_param(lcd_is_inited, int, 0644);

module_param_named(pan_display_sync, jzfb.pan_display_sync, int, 0644);

static int is_rotated = 0;
static int rotator_angle = 0;
module_param(is_rotated, int, 0644);
module_param(rotator_angle, int, 0644);

module_param_named(use_default_order, jzfb.use_default_order, int, 0644);
module_param_named(layer0_enable, jzfb.fbdev[0].is_enable, int, 0644);
module_param_named(layer0_frames, jzfb.fbdev[0].frame_count, int, 0644);
module_param_named(layer0_alpha, jzfb.fbdev[0].alpha, int, 0644);

module_param_named(layer1_enable, jzfb.fbdev[1].is_enable, int, 0644);
module_param_named(layer1_frames, jzfb.fbdev[1].frame_count, int, 0644);
module_param_named(layer1_alpha, jzfb.fbdev[1].alpha, int, 0644);

module_param_named(layer2_enable, jzfb.fbdev[2].is_enable, int, 0644);
module_param_named(layer2_frames, jzfb.fbdev[2].frame_count, int, 0644);
module_param_named(layer2_alpha, jzfb.fbdev[2].alpha, int, 0644);

module_param_named(layer3_enable, jzfb.fbdev[3].is_enable, int, 0644);
module_param_named(layer3_frames, jzfb.fbdev[3].frame_count, int, 0644);
module_param_named(layer3_alpha, jzfb.fbdev[3].alpha, int, 0644);

module_param_named(srdma_enable, jzfb.fbdev[4].is_enable, int, 0644);
module_param_named(srdma_frames, jzfb.fbdev[4].frame_count, int, 0644);

module_param_named(mixer_enable, jzfb.mixer_enable, int, 0644);

module_param_named(tft_underrun_count, jzfb.underrun_count, int, 0644);

module_param_named(user_fb0_enable, jzfb.fbdev[0].enable_fbdev_user_cfg, int, 0644);
module_param_named(user_fb0_width, jzfb.fbdev[0].fbdev_user_cfg.width, int, 0644);
module_param_named(user_fb0_height, jzfb.fbdev[0].fbdev_user_cfg.height, int, 0644);
module_param_named(user_fb0_xpos, jzfb.fbdev[0].fbdev_user_cfg.xpos, int, 0644);
module_param_named(user_fb0_ypos, jzfb.fbdev[0].fbdev_user_cfg.ypos, int, 0644);
module_param_named(user_fb0_scaling_enable, jzfb.fbdev[0].fbdev_user_cfg.scaling_enable, int, 0644);
module_param_named(user_fb0_scaling_width, jzfb.fbdev[0].fbdev_user_cfg.scaling_width, int, 0644);
module_param_named(user_fb0_scaling_height, jzfb.fbdev[0].fbdev_user_cfg.scaling_height, int, 0644);

module_param_named(user_fb1_enable, jzfb.fbdev[1].enable_fbdev_user_cfg, int, 0644);
module_param_named(user_fb1_width, jzfb.fbdev[1].fbdev_user_cfg.width, int, 0644);
module_param_named(user_fb1_height, jzfb.fbdev[1].fbdev_user_cfg.height, int, 0644);
module_param_named(user_fb1_xpos, jzfb.fbdev[1].fbdev_user_cfg.xpos, int, 0644);
module_param_named(user_fb1_ypos, jzfb.fbdev[1].fbdev_user_cfg.ypos, int, 0644);
module_param_named(user_fb1_scaling_enable, jzfb.fbdev[1].fbdev_user_cfg.scaling_enable, int, 0644);
module_param_named(user_fb1_scaling_width, jzfb.fbdev[1].fbdev_user_cfg.scaling_width, int, 0644);
module_param_named(user_fb1_scaling_height, jzfb.fbdev[1].fbdev_user_cfg.scaling_height, int, 0644);

module_param_named(user_fb2_enable, jzfb.fbdev[2].enable_fbdev_user_cfg, int, 0644);
module_param_named(user_fb2_width, jzfb.fbdev[2].fbdev_user_cfg.width, int, 0644);
module_param_named(user_fb2_height, jzfb.fbdev[2].fbdev_user_cfg.height, int, 0644);
module_param_named(user_fb2_xpos, jzfb.fbdev[2].fbdev_user_cfg.xpos, int, 0644);
module_param_named(user_fb2_ypos, jzfb.fbdev[2].fbdev_user_cfg.ypos, int, 0644);
module_param_named(user_fb2_scaling_enable, jzfb.fbdev[2].fbdev_user_cfg.scaling_enable, int, 0644);
module_param_named(user_fb2_scaling_width, jzfb.fbdev[2].fbdev_user_cfg.scaling_width, int, 0644);
module_param_named(user_fb2_scaling_height, jzfb.fbdev[2].fbdev_user_cfg.scaling_height, int, 0644);

module_param_named(user_fb3_enable, jzfb.fbdev[3].enable_fbdev_user_cfg, int, 0644);
module_param_named(user_fb3_width, jzfb.fbdev[3].fbdev_user_cfg.width, int, 0644);
module_param_named(user_fb3_height, jzfb.fbdev[3].fbdev_user_cfg.height, int, 0644);
module_param_named(user_fb3_xpos, jzfb.fbdev[3].fbdev_user_cfg.xpos, int, 0644);
module_param_named(user_fb3_ypos, jzfb.fbdev[3].fbdev_user_cfg.ypos, int, 0644);
module_param_named(user_fb3_scaling_enable, jzfb.fbdev[3].fbdev_user_cfg.scaling_enable, int, 0644);
module_param_named(user_fb3_scaling_width, jzfb.fbdev[3].fbdev_user_cfg.scaling_width, int, 0644);
module_param_named(user_fb3_scaling_height, jzfb.fbdev[3].fbdev_user_cfg.scaling_height, int, 0644);

static inline void dump_frame(void)
{
    int i;
    for (i = 0; i < 3; i++) {
        struct lcdc_frame *frame = &jzfb.frames[i];
        printk("frame%d\n", i);
        printk("FrameCfgAddr %08lx\n", frame->framedesc->FrameCfgAddr);
        printk("FrameSize %08lx\n", frame->framedesc->FrameSize);
        printk("FrameCtrl %08lx\n", frame->framedesc->FrameCtrl);
        printk("WritebackBufferAddr %08lx\n", frame->framedesc->WritebackBufferAddr);
        printk("WritebackStride %08lx\n", frame->framedesc->WritebackStride);
        printk("Layer0CfgAddr %08lx\n", frame->framedesc->Layer0CfgAddr);
        printk("Layer1CfgAddr %08lx\n", frame->framedesc->Layer1CfgAddr);
        printk("Layer2CfgAddr %08lx\n", frame->framedesc->Layer2CfgAddr);
        printk("Layer3CfgAddr %08lx\n", frame->framedesc->Layer3CfgAddr);
        printk("LayerCfgScaleEn %08lx\n", frame->framedesc->LayerCfgScaleEn);
        printk("InterruptControl %08lx\n", frame->framedesc->InterruptControl);

        int j;
        for (j = 0; j < 4; j++) {
            printk("LayerSize %08lx\n", frame->layers[j]->LayerSize);
            printk("LayerCfg %08lx\n", frame->layers[j]->LayerCfg);
            printk("LayerBufferAddr %08lx\n", frame->layers[j]->LayerBufferAddr);
            printk("LayerTargetSize %08lx\n", frame->layers[j]->LayerTargetSize);
            printk("Reserved1 %08lx\n", frame->layers[j]->Reserved1);
            printk("Reserved2 %08lx\n", frame->layers[j]->Reserved2);
            printk("LayerPos %08lx\n", frame->layers[j]->LayerPos);
            printk("Layer_Resize_Coef_X %08lx\n", frame->layers[j]->Layer_Resize_Coef_X);
            printk("Layer_Resize_Coef_Y %08lx\n", frame->layers[j]->Layer_Resize_Coef_Y);
            printk("LayerStride %08lx\n", frame->layers[j]->LayerStride);
            printk("BufferAddr_UV %08lx\n", frame->layers[j]->BufferAddr_UV);
            printk("stride_UV %08lx\n", frame->layers[j]->stride_UV);
            printk("\n");
        }

    }
}

static void init_video_mode(struct fb_mem_info *info, struct fb_videomode *mode)
{
    struct lcdc_data *pdata = jzfb.pdata;

    mode->name = pdata->name;
    mode->refresh = pdata->refresh;
    mode->xres = info->xres;
    mode->yres = info->yres;
    mode->pixclock = pdata->pixclock;
    mode->left_margin = pdata->left_margin;
    mode->right_margin = pdata->right_margin;
    mode->upper_margin = pdata->upper_margin;
    mode->lower_margin = pdata->lower_margin;
    mode->hsync_len = pdata->hsync_len;
    mode->vsync_len = pdata->vsync_len;
    mode->sync = 0;
    mode->vmode = 0;
    mode->flag = 0;
}

static void init_fix_info(struct fb_mem_info *info, struct fb_fix_screeninfo *fix)
{
    strcpy(fix->id, "jzfb");
    fix->type = FB_TYPE_PACKED_PIXELS;
    fix->visual = FB_VISUAL_TRUECOLOR;
    fix->xpanstep = 0;
    fix->ypanstep = 1;
    fix->ywrapstep = 0;
    fix->accel = FB_ACCEL_NONE;
    fix->line_length = info->bytes_per_line;
    fix->smem_start = info->fb_mem ? virt_to_phys(info->fb_mem) : 0;
    fix->smem_len = info->frame_count * info->bytes_per_frame;
    fix->mmio_start = 0;
    fix->mmio_len = 0;
}

static inline void set_fb_bitfield(struct fb_bitfield *field, int length, int offset, int msb_right)
{
    field->length = length;
    field->offset = offset;
    field->msb_right = msb_right;
}

static void init_var_info(struct fb_mem_info *info, struct fb_var_screeninfo *var)
{
    struct lcdc_data *pdata = jzfb.pdata;

    var->xres = info->xres;
    var->yres = info->yres;
    var->xres_virtual = info->xres;
    var->yres_virtual = info->yres * info->frame_count;
    var->xoffset = 0;
    var->yoffset = 0;
    var->height = pdata->height;
    var->width = pdata->width;
    var->pixclock = pdata->pixclock;
    var->left_margin = pdata->left_margin;
    var->right_margin = pdata->right_margin;
    var->upper_margin = pdata->upper_margin;
    var->lower_margin = pdata->lower_margin;
    var->hsync_len = pdata->hsync_len;
    var->vsync_len = pdata->vsync_len;
    var->sync = 0;
    var->vmode = 0;

    var->bits_per_pixel = bits_per_pixel(pdata->fb_fmt);
    switch (pdata->fb_fmt) {
    case fb_fmt_RGB555:
        set_fb_bitfield(&var->red, 5, 10, 0);
        set_fb_bitfield(&var->green, 5, 5, 0);
        set_fb_bitfield(&var->blue, 5, 0, 0);
        set_fb_bitfield(&var->transp, 0, 0, 0);
        break;
    case fb_fmt_RGB565:
        set_fb_bitfield(&var->red, 5, 11, 0);
        set_fb_bitfield(&var->green, 6, 5, 0);
        set_fb_bitfield(&var->blue, 5, 0, 0);
        set_fb_bitfield(&var->transp, 0, 0, 0);
        break;
    case fb_fmt_RGB888:
        set_fb_bitfield(&var->red, 8, 16, 0);
        set_fb_bitfield(&var->green, 8, 8, 0);
        set_fb_bitfield(&var->blue, 8, 0, 0);
        set_fb_bitfield(&var->transp, 0, 0, 0);
        break;
    case fb_fmt_ARGB8888:
        set_fb_bitfield(&var->red, 8, 16, 0);
        set_fb_bitfield(&var->green, 8, 8, 0);
        set_fb_bitfield(&var->blue, 8, 0, 0);
        set_fb_bitfield(&var->transp, 8, 24, 0);
        break;
    default:
        assert(0);
    }
}

static inline void *m_dma_alloc_coherent(int size, int align)
{
    void *mem = rmem_alloc_aligned(ALIGN(size, 64), align);
    assert(mem);

    return mem;
}

static inline void m_dma_free_coherent(void *mem, int size)
{
    rmem_free(mem, ALIGN(size, 64));
}

static inline void m_cache_sync(void *mem, int size)
{
    dma_cache_wback((unsigned long)mem, size);
}

struct jzfb_cache_range_args {
    unsigned long start;
    unsigned long end;
};

static void jzfb_smp_wback_inv_l1d_all(void *info)
{
    unsigned long lsize = cpu_dcache_line_size();
    unsigned long start = INDEX_BASE;
    unsigned long end = start + current_cpu_data.dcache.waysize;
    unsigned long ws_inc = 1UL << current_cpu_data.dcache.waybit;
    unsigned long ws_end = current_cpu_data.dcache.ways <<
                           current_cpu_data.dcache.waybit;
    unsigned long ws, addr;

    (void)info;
    if (!lsize)
        return;

    for (ws = 0; ws < ws_end; ws += ws_inc)
        for (addr = start; addr < end; addr += lsize)
            flush_dcache_line_indexed(addr | ws);
    __sync();
}

static void jzfb_smp_inv_l1d_edges(void *info)
{
    const struct jzfb_cache_range_args *args = info;
    unsigned long lsize = cpu_dcache_line_size();
    unsigned long cmask = lsize - 1;
    unsigned long lmask = ~cmask;
    unsigned long start = args->start;
    unsigned long end = args->end;

    if (!lsize || start >= end)
        return;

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

static void jzfb_smp_inv_l1d_pure(void *info)
{
    const struct jzfb_cache_range_args *args = info;

    if (args->start < args->end)
        blast_inv_dcache_range(args->start, args->end);
    __sync();
}

/*
 * SMP-safe DEV_TO_MEM cache invalidation for dual-core XBurst2 (non-inclusive
 * 32 KiB per-core L1D + shared PIPT L2). Keeps dma_cache_inv() sub-chunks at
 * 16 KiB (< 32 KiB dcache_size) so r4k_dma_cache_inv() never degrades into
 * local-only Index_Writeback_Inv_D.
 */
static void jzfb_smp_dma_inv(void *mem, unsigned long size)
{
    unsigned long cur = (unsigned long)mem;
    unsigned long remaining = size;

    if (!mem || !size)
        return;

    while (remaining > 0) {
        unsigned long batch = min(remaining, JZFB_CACHE_BATCH_SIZE);
        struct jzfb_cache_range_args args;
        unsigned long sub_cur, sub_rem;

        if (batch < remaining && !PAGE_ALIGNED(cur + batch)) {
            unsigned long aligned_end = ALIGN(cur + batch, PAGE_SIZE);
            if (aligned_end > cur && aligned_end - cur < remaining)
                batch = aligned_end - cur;
        }

        args.start = cur;
        args.end = cur + batch;

        on_each_cpu(jzfb_smp_inv_l1d_edges, &args, 1);

        sub_cur = cur;
        sub_rem = batch;
        while (sub_rem > 0) {
            unsigned long sub = min(sub_rem, JZFB_CACHE_L2_CHUNK_SIZE);

            if (sub < sub_rem && !PAGE_ALIGNED(sub_cur + sub)) {
                unsigned long aligned_end = ALIGN(sub_cur + sub, PAGE_SIZE);
                if (aligned_end > sub_cur && aligned_end - sub_cur < sub_rem &&
                    aligned_end - sub_cur <= JZFB_CACHE_L2_CHUNK_SIZE)
                    sub = aligned_end - sub_cur;
                else if ((sub_cur + sub) & ~PAGE_MASK)
                    sub = (sub_cur + sub) - ((sub_cur + sub) & ~PAGE_MASK);
            }

            dma_cache_inv(sub_cur, sub);
            sub_cur += sub;
            sub_rem -= sub;
        }

        on_each_cpu(jzfb_smp_inv_l1d_pure, &args, 1);

        cur += batch;
        remaining -= batch;

        if (remaining > 0)
            cond_resched();
    }
}

static void init_fbdev_frame_layer(void)
{
    int i;
    for (i = 0; i < 3; i++) {
        init_frame_desc(jzfb.pdata, jzfb.frames[i].framedesc, jzfb.frames[i].layers[0],\
                                                 jzfb.frames[i].layers[1],\
                                                 jzfb.frames[i].layers[2],\
                                                 jzfb.frames[i].layers[3]);
        m_cache_sync(jzfb.frames[i].framedesc, sizeof(*jzfb.frames[i].framedesc));
    }
}

static void init_fbdev_data(struct fbdev_data *fbdev, int frame_count)
{
    int fb_mem_size;
    struct fb_mem_info *info = &fbdev->user;
    struct lcdc_data *pdata = jzfb.pdata;
    int xpos = 0;
    int ypos = 0;
    int scaling_enable = 0;
    int scaling_width = 0;
    int scaling_height = 0;

    info->fb_fmt = pdata->fb_fmt;
    if (fbdev->enable_fbdev_user_cfg) {
        info->xres = fbdev->fbdev_user_cfg.width;
        info->yres = fbdev->fbdev_user_cfg.height;
        xpos = fbdev->fbdev_user_cfg.xpos;
        ypos = fbdev->fbdev_user_cfg.ypos;
        scaling_enable = fbdev->fbdev_user_cfg.scaling_enable;
        scaling_width = fbdev->fbdev_user_cfg.scaling_width;
        scaling_height = fbdev->fbdev_user_cfg.scaling_height;
    } else {
        info->xres = jzfb.layer_xres;
        info->yres = jzfb.layer_yres;
    }

    info->bytes_per_line = bytes_per_line(info->xres, info->fb_fmt);

    fbdev->is_power_on = 0;
    fbdev->is_user_setting = 0;
    fbdev->layer_cfg.layer_enable = 0;
    fbdev->user_cfg.layer_enable = 0;

    info->bytes_per_frame = bytes_per_frame(info->bytes_per_line, info->yres);
    fb_mem_size = info->bytes_per_frame * frame_count;
    fb_mem_size = ALIGN(fb_mem_size, PAGE_SIZE);
    info->frame_count = frame_count;

    if (frame_count > 0 && fb_mem_size > 0) {
        fbdev->fb_mem = m_dma_alloc_coherent(fb_mem_size, PAGE_SIZE);
        fbdev->fb_mem_size = fb_mem_size;
        memset(fbdev->fb_mem, 0, fb_mem_size);
        dma_cache_wback_inv((unsigned long)fbdev->fb_mem, fb_mem_size);
    } else {
        fbdev->fb_mem = NULL;
        fbdev->fb_mem_size = 0;
    }
    info->fb_mem = fbdev->fb_mem;

    if (fbdev - jzfb.fbdev < 4) {
        struct lcdc_layer *cfg = &fbdev->layer_cfg;
        cfg->xpos = xpos;
        cfg->ypos = ypos;
        cfg->scaling.enable = scaling_enable;
        cfg->scaling.xres = scaling_width;
        cfg->scaling.yres = scaling_height;
        cfg->xres = info->xres;
        cfg->yres = info->yres;
        cfg->fb_fmt = info->fb_fmt;
        cfg->rgb.mem = info->fb_mem;
        cfg->rgb.stride = info->bytes_per_line;
        cfg->alpha.enable = (fbdev->alpha < 255) ? 1 : 0;
        cfg->alpha.value = fbdev->alpha;
    } else {
        info->xres = pdata->xres;
        info->yres = pdata->yres;
        info->bytes_per_line = bytes_per_line(info->xres, info->fb_fmt);
        struct srdma_cfg *srdma_cfg = &fbdev->srdma_cfg;
        srdma_cfg->is_video = is_video_mode(jzfb.pdata);
        srdma_cfg->fb_fmt = info->fb_fmt;
        srdma_cfg->fb_mem = info->fb_mem;
        srdma_cfg->stride = info->xres;
    }

    mutex_init(&fbdev->dev_lock);
}

static void lcdc_init_fbdev(void)
{
    int i;
    for(i = 0; i < 5; i++) {
        if(jzfb.fbdev[i].is_enable)
            init_fbdev_data(&jzfb.fbdev[i], jzfb.fbdev[i].frame_count);
    }

    jzfb.fbdev[0].layer_cfg.layer_order = lcdc_layer_0;
    jzfb.fbdev[1].layer_cfg.layer_order = lcdc_layer_1;
    jzfb.fbdev[2].layer_cfg.layer_order = lcdc_layer_2;
    jzfb.fbdev[3].layer_cfg.layer_order = lcdc_layer_3;
}

static void lcdc_alloc_desc(void)
{
    int i;
    for (i = 0; i < 3;i++) {
        jzfb.frames[i].framedesc = m_dma_alloc_coherent(sizeof(*jzfb.frames[i].framedesc), 64);
        jzfb.frames[i].layers[0] = m_dma_alloc_coherent(sizeof(*jzfb.frames[i].layers[0]), 64);
        jzfb.frames[i].layers[1] = m_dma_alloc_coherent(sizeof(*jzfb.frames[i].layers[1]), 64);
        jzfb.frames[i].layers[2] = m_dma_alloc_coherent(sizeof(*jzfb.frames[i].layers[2]), 64);
        jzfb.frames[i].layers[3] = m_dma_alloc_coherent(sizeof(*jzfb.frames[i].layers[3]), 64);

        jzfb.frames[i].srdmadesc = m_dma_alloc_coherent(sizeof(*jzfb.frames[i].srdmadesc), 64);
    }

    mutex_init(&jzfb.frames_lock);
    jzfb.frame_index = 0;
}

static int free_mem(void)
{
    int i, j;

    for (i = 0; i < 5; i++) {
        struct fbdev_data *fbdev = &jzfb.fbdev[i];
        if (fbdev->fb_mem) {
            m_dma_free_coherent(fbdev->fb_mem, fbdev->fb_mem_size);
            fbdev->fb_mem = NULL;
            fbdev->fb_mem_size = 0;
            fbdev->user.fb_mem = NULL;
        }
    }

    for (i = 0; i < 3; i++) {
        if (jzfb.frames[i].framedesc) {
            m_dma_free_coherent(jzfb.frames[i].framedesc, sizeof(*jzfb.frames[i].framedesc));
            jzfb.frames[i].framedesc = NULL;
        }
        for (j = 0; j < 4; j++) {
            if (jzfb.frames[i].layers[j]) {
                m_dma_free_coherent(jzfb.frames[i].layers[j], sizeof(*jzfb.frames[i].layers[j]));
                jzfb.frames[i].layers[j] = NULL;
            }
        }
        if (jzfb.frames[i].srdmadesc) {
            m_dma_free_coherent(jzfb.frames[i].srdmadesc, sizeof(*jzfb.frames[i].srdmadesc));
            jzfb.frames[i].srdmadesc = NULL;
        }
    }

    return 0;
}

static unsigned long rotator_size_calculate(void)
{
    int rotator_pixsize = jzfb.rotator.frame_width * jzfb.rotator.frame_height;
    unsigned int pixel_byte = rotator_bytes_per_pixel(jzfb.rotator.src_fmt);

    return rotator_pixsize * pixel_byte;
}

static void init_rotator_cfg(void)
{
    jzfb.rotator.rotate_angle = rotator_angle;
    jzfb.rotator.frame_width = jzfb.layer_xres;
    jzfb.rotator.frame_height = jzfb.layer_yres;
    jzfb.rotator.horizontal_mirror = ROTATOR_NO_MIRROR;
    jzfb.rotator.convert_order = ROTATOR_ORDER_RGB_TO_RGB;
    jzfb.rotator.vertical_mirror = ROTATOR_NO_MIRROR;

    unsigned int rotator_fmt = 0;
    switch (jzfb.pdata->fb_fmt)
    {
    case fb_fmt_RGB555:
    case fb_fmt_RGB565:
        rotator_fmt = ROTATOR_RGB565;
        break;

    case fb_fmt_RGB888:
    case fb_fmt_ARGB8888:
        rotator_fmt = ROTATOR_ARGB8888;
        break;

    default:
        printk(KERN_ERR "[rotator_err] rotator source fmt %d no support!\n", jzfb.pdata->fb_fmt);
        printk(KERN_ERR "[rotator_err] rotator stop!\n");
        goto err;
    }

    jzfb.rotator.src_fmt = rotator_fmt;
    jzfb.rotator.dst_fmt = rotator_fmt;

    unsigned int pixel_byte = rotator_bytes_per_pixel(jzfb.rotator.src_fmt);
    unsigned int src_line_length = pixel_byte * jzfb.rotator.frame_width;
    unsigned int dst_line_length = pixel_byte * jzfb.pdata->xres;

    jzfb.rotator.src_stride = src_line_length / pixel_byte;
    jzfb.rotator.dst_stride = dst_line_length / pixel_byte;

    int rotator_size = rotator_size_calculate();
    jzfb.rotator_buf = m_dma_alloc_coherent(rotator_size, PAGE_SIZE);
    if (!jzfb.rotator_buf)
        goto err;

    jzfb.rotator.src_buf = (void*)virt_to_phys(jzfb.rotator_buf);
    jzfb.rotator.dst_buf = (void*)virt_to_phys(jzfb.fbdev[4].user.fb_mem);

    return;
err:
    is_rotated = 0;
    return;
}

static void free_rotator(void)
{
    int rotator_size = rotator_size_calculate();

    m_dma_free_coherent(jzfb.rotator_buf, rotator_size);
}

static void process_slcd_data_table(struct smart_lcd_data_table *table, unsigned int length)
{
    int i = 0;

    for (; i < length; i++) {
        switch (table[i].type) {
        case SMART_CONFIG_CMD:
            slcd_send_cmd(table[i].value);
            break;
        case SMART_CONFIG_DATA:
            slcd_send_data(table[i].value);
            break;
        case SMART_CONFIG_UDELAY:
            if (table[i].value >= 500)
                usleep_range(table[i].value, table[i].value);
            else
                udelay(table[i].value);
            break;
        default:
            panic("why this type: %d\n", table[i].type);
            break;
        }
    }

    if (slcd_wait_busy(10 * 1000))
        panic("lcdc busy\n");
}

int slcd_read_data(int reg, int count, char *buffer)
{
    int i, ret;
    ret = slcd_wait_busy_us(100*1000);
    if (ret) {
        printk(KERN_ERR "slcd is busy\n");
        return -1;
    }

    ret = slcd_init_gpio_status(1, jzfb.pdata);
    if (ret < 0) {
        printk(KERN_ERR "not set rd gpio\n");
        return -1;
    }

    slcd_gpio_send(reg, jzfb.pdata);

    slcd_init_gpio_status(0, jzfb.pdata);
    for (i = 0; i < count; i++)
        buffer[i] = slcd_gpio_receive(jzfb.pdata);

    slcd_reset_gpio_status();

    slcd_send_cmd(jzfb.pdata->slcd.cmd_of_start_frame);

    return 0;
}

int slcd_read_data_only(int reg, int count, char *buffer)
{
    int i, ret;

    if (jzfb.is_enabled) {
        ret = slcd_wait_busy_us(100*1000);
        if (ret) {
            printk(KERN_ERR "slcd is busy\n");
            return -1;
        }
    }

    ret = slcd_init_gpio_status(1, jzfb.pdata);
    if (ret < 0) {
        printk(KERN_ERR "not set rd gpio\n");
        return -1;
    }

    slcd_gpio_send(reg, jzfb.pdata);

    slcd_init_gpio_status(0, jzfb.pdata);
    for (i = 0; i < count; i++)
        buffer[i] = slcd_gpio_receive(jzfb.pdata);

    slcd_reset_gpio_status();

    return 0;
}

static void calculate_spi_mode_delay_time(void)
{
    if (jzfb.pdata->lcd_mode < SLCD_SPI_3LINE) {
        spi_send_delay = 0;
        return;
    }

    int cycle = 0;
    int width = jzfb.pdata->slcd.mcu_data_width;
    int pixclock = jzfb.pdata->pixclock;

    if (width == MCU_WIDTH_8BITS)
        cycle = 8;
    if (width == MCU_WIDTH_9BITS)
        cycle = 9;
    if (width == MCU_WIDTH_16BITS)
        cycle = 16;

    assert(cycle);

    spi_send_delay = cycle * 1000000 / pixclock + ((cycle * 1000000 % pixclock) != 0);
}

static void jzfb_stop_dpu_locked(void);
static void jzfb_start_dpu_locked(struct lcdc_frame *frame);
static void jzfb_prepare_initial_frames_locked(struct fbdev_data *preferred_fbdev);

static void enable_fb_locked(struct fbdev_data *preferred_fbdev, bool run_post_dsi)
{
    int i;
    unsigned int actual_pclk;
    if (jzfb.is_enabled++ != 0)
        return;

    init_fbdev_frame_layer();

    unsigned int rate = jzfb.pdata->pixclock;
    if (is_slcd(jzfb.pdata)) {
        if (jzfb.pdata->slcd.pixclock_when_init)
            rate = jzfb.pdata->slcd.pixclock_when_init;
    }

    clk_prepare_enable(jzfb.clk);
    clk_prepare_enable(jzfb.pclk);
    clk_set_rate(jzfb.pclk, rate);

    calculate_spi_mode_delay_time();

    init_lcdc(jzfb.pdata, jzfb.frames[0].framedesc);

    jzfb.display_state = State_clear;
    jzfb.dsi_standby = 0;
    jzfb.active_hw_frame = &jzfb.frames[0];

    dpu_config_composer_ch();
    jzfb.display_mode = COMPOSER_DISPLAY;

    if (jzfb.mixer_enable && jzfb.fbdev[4].is_enable &&
        jzfb.fbdev[4].user.frame_count > 0 && jzfb.fbdev[4].fb_mem) {
        jzfb.mixer_cfg.xres = jzfb.layer_xres;
        jzfb.mixer_cfg.yres = jzfb.layer_yres;
        jzfb.mixer_cfg.format = jzfb.pdata->fb_fmt;
        jzfb.mixer_cfg.dst_mem = jzfb.fbdev[4].fb_mem;

        jzfb.mixer = fb_layer_mixer_create(jzfb.dev);
        if (jzfb.mixer) {
            fb_layer_mixer_set_output_frame(jzfb.mixer, &jzfb.mixer_cfg);

            for (i = 0; i < 4; i++) {
                if (jzfb.fbdev[i].is_enable)
                    fb_layer_mixer_set_input_layer(jzfb.mixer, i, &jzfb.fbdev[i].layer_cfg);
            }

            jzfb.display_mode = SRDMA_DISPLAY;
            dpu_config_srdma_ch();
        } else {
            printk(KERN_ERR "jzfb: fb_layer_mixer_create failed; staying in COMPOSER_DISPLAY\n");
        }
    }

    jzfb_prepare_initial_frames_locked(preferred_fbdev);

    if (lcd_is_inited)
        return;

    if (is_tft_mipi(jzfb.pdata) || is_slcd_mipi(jzfb.pdata))
        jz_enable_mipi_dsi();

    jzfb.pdata->power_on(NULL);

    if (jzfb.pdata->lcd_init)
        jzfb.pdata->lcd_init();

    if (is_slcd(jzfb.pdata)) {
        process_slcd_data_table(
            jzfb.pdata->slcd_data_table, jzfb.pdata->slcd_data_table_length);
    }

    if (rate != jzfb.pdata->pixclock)
        clk_set_rate(jzfb.pclk, jzfb.pdata->pixclock);

    if (is_slcd(jzfb.pdata)) {
        slcd_send_cmd(jzfb.pdata->slcd.cmd_of_start_frame);
        dpu_set_bit(SLCD_CFG, FMT_EN, 1);
    }

    actual_pclk = (unsigned int)clk_get_rate(jzfb.pclk);
    if (!actual_pclk)
        actual_pclk = jzfb.pdata->pixclock;

    if (is_tft_mipi(jzfb.pdata)) {
        bool vpg = READ_ONCE(jzfb.vpg_keep) != 0;

        jz_dsi_video_cfg(actual_pclk, vpg);
        jzfb.vpg_active = vpg ? 1 : 0;
        if (!vpg)
            jzfb_start_dpu_locked(jzfb.active_hw_frame);
    }

    if (is_slcd_mipi(jzfb.pdata))
        jz_dsi_command_cfg();

    if (run_post_dsi && jzfb.pdata->post_dsi_enable)
        jzfb.pdata->post_dsi_enable();
}

static void disable_fb(void)
{
    unsigned long flags;

    if (--jzfb.is_enabled != 0)
        return;

    if (jzfb.display_state == State_display_start) {
        wait_event_timeout(jzfb.wait_queue,
                           jzfb.display_state != State_display_start,
                           msecs_to_jiffies(100));
    }

    if (jzfb.display_mode == SRDMA_DISPLAY)
        dpu_quick_stop_srdma();
    else
        dpu_quick_stop_display();

    usleep_range(1000, 1100);

    spin_lock_irqsave(&jzfb.spinlock, flags);
    jzfb.display_state = State_clear;
    spin_unlock_irqrestore(&jzfb.spinlock, flags);
    jzfb.active_hw_frame = NULL;
    jzfb.dsi_standby = 0;

    jzfb.vpg_active = 0;
    if (is_tft_mipi(jzfb.pdata) || is_slcd_mipi(jzfb.pdata))
        jz_disable_mipi_dsi();

    jzfb.pdata->power_off(NULL);

    clk_disable_unprepare(jzfb.clk);
    clk_disable_unprepare(jzfb.pclk);

    if (jzfb.display_mode == SRDMA_DISPLAY && jzfb.mixer) {
        fb_layer_mixer_delete(jzfb.mixer);
        jzfb.mixer = NULL;
    }
    jzfb.display_mode = COMPOSER_DISPLAY;

    if (lcd_is_inited)
        lcd_is_inited = 0;
}

static void lcdc_config_layer(struct lcdc_frame *frame,
     unsigned int layer_id, struct lcdc_layer *cfg)
{
    assert(layer_id < 4);
    struct layerdesc *layer = frame->layers[layer_id];

    dpu_init_layer_desc(layer, cfg);
    dpu_enable_layer(frame->framedesc, layer_id, !!cfg->layer_enable);
    dpu_enable_layer_scaling(frame->framedesc, layer_id, !!cfg->scaling.enable);
    dpu_set_layer_order(frame->framedesc, layer_id, cfg->layer_order);

    m_cache_sync(layer, sizeof(*layer));
    m_cache_sync(frame->framedesc, sizeof(*frame->framedesc));
}


static int lcdc_tft_pan_display(struct lcdc_frame *frame, struct fbdev_data *fbdev)
{
    unsigned long flags;

    spin_lock_irqsave(&jzfb.spinlock, flags);
    jzfb.display_state = State_display_start;

    if (jzfb.display_mode != COMPOSER_DISPLAY) {
        dpu_write(SRD_CHAIN_ADDR, virt_to_phys(frame->srdmadesc));
        dpu_start_simple_dma();
    } else {
        dpu_write(FRM_CFG_ADDR, virt_to_phys(frame->framedesc));
        dpu_start_composer();
    }

    spin_unlock_irqrestore(&jzfb.spinlock, flags);

    wait_event_timeout(jzfb.wait_queue,
    jzfb.display_state == State_display_end, msecs_to_jiffies(300));
    if (jzfb.display_state != State_display_end) {
        printk(KERN_EMERG "jzfb: tft pan display wait timeout %d\n", jzfb.display_state);
        return -1;
    }

    return 0;
}

static int lcdc_slcd_pan_display(struct lcdc_frame *frame, struct fbdev_data *fbdev)
{
    /*等待旧的一帧刷新完成*/
    if (jzfb.display_state != State_clear) {
        wait_event_timeout(jzfb.wait_queue,
            jzfb.display_state == State_display_end, msecs_to_jiffies(300));
        if (jzfb.display_state != State_display_end) {
            printk(KERN_EMERG "jzfb: slcd pan display wait timeout\n");
            return -1;
        }
    }

    slcd_wait_busy_us(10*1000);
    jzfb.display_state = State_display_start;

    if(jzfb.display_mode != COMPOSER_DISPLAY) {
        dpu_write(SRD_CHAIN_ADDR, virt_to_phys(frame->srdmadesc));
        dpu_start_simple_dma();
    } else {
        dpu_write(FRM_CFG_ADDR, virt_to_phys(frame->framedesc));
        dpu_start_composer();
    }

    return 0;
}

static void lcdc_config_composer_layer(struct fbdev_data *fbdev,  struct lcdc_frame *frame, unsigned int fb_index)
{
    int layer_id = fbdev - jzfb.fbdev;

    if (fbdev->user.fb_mem && fbdev->user.frame_count > 0 &&
        fb_index < fbdev->user.frame_count)
        fbdev->layer_cfg.rgb.mem = fbdev->user.fb_mem + fb_index * fbdev->user.bytes_per_frame;

    if (!fbdev->is_user_setting)
        lcdc_config_layer(frame, layer_id, &fbdev->layer_cfg);
    else
        lcdc_config_layer(frame, layer_id, &fbdev->user_cfg);
}

static void lcdc_config_mixer_layer(struct fbdev_data *fbdev, struct fb_layer_mixer_dev *mixer, unsigned int fb_index)
{
    int layer_id = fbdev - jzfb.fbdev;

    if (fbdev->user.fb_mem && fbdev->user.frame_count > 0 &&
        fb_index < fbdev->user.frame_count)
        fbdev->layer_cfg.rgb.mem = fbdev->user.fb_mem + fb_index * fbdev->user.bytes_per_frame;

    if (!fbdev->is_user_setting)
        fb_layer_mixer_set_input_layer(mixer, layer_id, &fbdev->layer_cfg);
    else
        fb_layer_mixer_set_input_layer(mixer, layer_id, &fbdev->user_cfg);

}

static void lcdc_config_srdma(struct fbdev_data *fbdev, struct lcdc_frame *frame, unsigned int wb_index)
{
    fbdev->srdma_cfg.fb_mem = fbdev->user.fb_mem + wb_index * fbdev->user.bytes_per_frame;

    lcdc_config_srdma_desc(frame->srdmadesc, &fbdev->srdma_cfg);
    m_cache_sync(frame->srdmadesc, sizeof(struct srdmadesc));
}

static void run_fb_mixer(int index)
{
    struct fbdev_data *fb_srdma = &jzfb.fbdev[4];
    void *dst_mem;

    if (is_rotated)
        dst_mem = jzfb.rotator_buf;
    else
        dst_mem = fb_srdma->user.fb_mem + index * fb_srdma->user.bytes_per_frame;

    jzfb.mixer_cfg.dst_mem = dst_mem;
    fb_layer_mixer_set_output_frame(jzfb.mixer, &jzfb.mixer_cfg);

    fb_layer_mixer_work_out_one_frame(jzfb.mixer);

    if (!is_rotated && dst_mem && fb_srdma->user.bytes_per_frame > 0)
        jzfb_smp_dma_inv(dst_mem, fb_srdma->user.bytes_per_frame);
}

static struct lcdc_frame *get_display_frame(void)
{
    int frame_index;
    struct lcdc_frame *display_frame;

    jzfb.frame_index++;
    frame_index = jzfb.frame_index % 2;
    display_frame = &jzfb.frames[frame_index];

    return display_frame;
}

static int get_wb_index(void)
{
    int index;
    struct fbdev_data *fb_srdma = &jzfb.fbdev[4];

    if (fb_srdma->user.frame_count == 0)
        return 0;

    index = jzfb.wb_index % fb_srdma->user.frame_count;
    jzfb.wb_index++;

    return index;
}

static void copy_lcdc_frame(struct lcdc_frame *dst, const struct lcdc_frame *src)
{
    int i;

    *dst->framedesc = *src->framedesc;
    dst->framedesc->FrameCfgAddr = virt_to_phys(dst->framedesc);
    dst->framedesc->Layer0CfgAddr = virt_to_phys(dst->layers[0]);
    dst->framedesc->Layer1CfgAddr = virt_to_phys(dst->layers[1]);
    dst->framedesc->Layer2CfgAddr = virt_to_phys(dst->layers[2]);
    dst->framedesc->Layer3CfgAddr = virt_to_phys(dst->layers[3]);

    for (i = 0; i < 4; i++) {
        *dst->layers[i] = *src->layers[i];
        m_cache_sync(dst->layers[i], sizeof(*dst->layers[i]));
    }

    if (dst->srdmadesc && src->srdmadesc) {
        *dst->srdmadesc = *src->srdmadesc;
        dst->srdmadesc->RdmaNextCfgAddr = virt_to_phys(dst->srdmadesc);
        m_cache_sync(dst->srdmadesc, sizeof(*dst->srdmadesc));
    }

    m_cache_sync(dst->framedesc, sizeof(*dst->framedesc));
}

static void jzfb_stop_dpu_locked(void)
{
    unsigned long flags;

    if (jzfb.display_mode == SRDMA_DISPLAY)
        dpu_quick_stop_srdma();
    else
        dpu_quick_stop_display();

    usleep_range(1000, 1100);

    spin_lock_irqsave(&jzfb.spinlock, flags);
    jzfb.display_state = State_clear;
    spin_unlock_irqrestore(&jzfb.spinlock, flags);
    wake_up_all(&jzfb.wait_queue);
}

static void jzfb_start_dpu_locked(struct lcdc_frame *frame)
{
    unsigned long flags;

    if (!frame)
        frame = &jzfb.frames[0];
    jzfb.active_hw_frame = frame;

    spin_lock_irqsave(&jzfb.spinlock, flags);
    jzfb.display_state = State_display_start;
    if (jzfb.display_mode != COMPOSER_DISPLAY) {
        dpu_write(SRD_CHAIN_ADDR, virt_to_phys(frame->srdmadesc));
        dpu_start_simple_dma();
    } else {
        dpu_write(FRM_CFG_ADDR, virt_to_phys(frame->framedesc));
        dpu_start_composer();
    }
    spin_unlock_irqrestore(&jzfb.spinlock, flags);
}

static void jzfb_prepare_initial_frames_locked(struct fbdev_data *preferred_fbdev)
{
    struct lcdc_frame *ready_frame = &jzfb.frames[2];
    int i, has_active = 0;

    for (i = 0; i < 4; i++) {
        if (jzfb.fbdev[i].is_enable && jzfb.fbdev[i].user.frame_count > 0 &&
            jzfb.fbdev[i].is_power_on)
            has_active = 1;
    }

    mutex_lock(&jzfb.frames_lock);
    if (has_active) {
        for (i = 0; i < 4; i++) {
            struct fbdev_data *fb = &jzfb.fbdev[i];
            unsigned int frm_idx = 0;

            if (!fb->is_enable || fb->user.frame_count == 0 || !fb->is_power_on)
                continue;
            if (fb->fb && fb->fb->var.yres > 0) {
                frm_idx = fb->fb->var.yoffset / fb->fb->var.yres;
                if (frm_idx >= fb->user.frame_count)
                    frm_idx = 0;
            }
            if (jzfb.display_mode == COMPOSER_DISPLAY)
                lcdc_config_composer_layer(fb, ready_frame, frm_idx);
            else
                lcdc_config_mixer_layer(fb, jzfb.mixer, frm_idx);
        }
    } else {
        /* Fallback when a 0-frame layer was unblanked first: scan zeroed frame 0 */
        int pick = -1;

        if (preferred_fbdev && (preferred_fbdev - jzfb.fbdev < 4) &&
            preferred_fbdev->is_enable && preferred_fbdev->user.frame_count > 0) {
            pick = (int)(preferred_fbdev - jzfb.fbdev);
        } else if (jzfb.fbdev[2].is_enable && jzfb.fbdev[2].user.frame_count > 0) {
            pick = 2;
        } else {
            for (i = 0; i < 4; i++) {
                if (jzfb.fbdev[i].is_enable && jzfb.fbdev[i].user.frame_count > 0) {
                    pick = i;
                    break;
                }
            }
        }
        if (pick >= 0) {
            struct lcdc_layer tmp_cfg = jzfb.fbdev[pick].layer_cfg;

            tmp_cfg.layer_enable = 1;
            tmp_cfg.rgb.mem = jzfb.fbdev[pick].user.fb_mem;
            if (jzfb.display_mode == COMPOSER_DISPLAY)
                lcdc_config_layer(ready_frame, pick, &tmp_cfg);
            else
                fb_layer_mixer_set_input_layer(jzfb.mixer, pick, &tmp_cfg);
        }
    }
    copy_lcdc_frame(&jzfb.frames[0], ready_frame);
    copy_lcdc_frame(&jzfb.frames[1], ready_frame);
    mutex_unlock(&jzfb.frames_lock);

    if (jzfb.display_mode == SRDMA_DISPLAY && jzfb.fbdev[4].is_enable &&
        jzfb.fbdev[4].user.frame_count > 0) {
        run_fb_mixer(0);
        if (is_rotated) {
            void *dst_buf = jzfb.fbdev[4].user.fb_mem;

            jzfb.rotator.dst_buf = (void *)virt_to_phys(dst_buf);
            rotator_complete_conversion(&jzfb.rotator);
            jzfb_smp_dma_inv(dst_buf, jzfb.fbdev[4].user.bytes_per_frame);
        }
        smp_wmb();
        WRITE_ONCE(jzfb.last_wb_index, 0);
        jzfb.wb_index = 1;
        lcdc_config_srdma(&jzfb.fbdev[4], &jzfb.frames[0], 0);
        lcdc_config_srdma(&jzfb.fbdev[4], &jzfb.frames[1], 0);
    }

    jzfb.active_hw_frame = &jzfb.frames[0];
}

void lcdc_pan_display(struct fbdev_data *fbdev, unsigned int fb_index)
{
    int ret = 0;
    void (*post_fn)(void) = NULL;
    unsigned int wb_index;
    struct lcdc_frame *ready_frame = &jzfb.frames[2];
    struct lcdc_frame *display_frame;
    bool skip_hw_pan;

    if (!fbdev || !fbdev->is_enable)
        return;

    if (!fbdev->is_user_setting && fbdev->layer_cfg.layer_enable &&
        (fbdev->user.frame_count == 0 || fb_index >= fbdev->user.frame_count)) {
        printk(KERN_ERR "jzfb: pan_display invalid fb_index=%u (frame_count=%u)\n",
               fb_index, fbdev->user.frame_count);
        return;
    }

    /* 刷新非cacheline对齐的写穿透cache/内存 */
    fast_iob();

    mutex_lock(&jzfb.frames_lock);

    jzfb.display_count++;

    if (jzfb.display_mode == COMPOSER_DISPLAY)
        lcdc_config_composer_layer(fbdev, ready_frame, fb_index);
    else
        lcdc_config_mixer_layer(fbdev, jzfb.mixer, fb_index);

    mutex_unlock(&jzfb.frames_lock);

    mutex_lock(&jzfb.lock);

    mutex_lock(&jzfb.frames_lock);

    if (!jzfb.display_count) {
        mutex_unlock(&jzfb.frames_lock);
        mutex_unlock(&jzfb.lock);
        return;
    }
    jzfb.display_count = 0;

    display_frame = get_display_frame();
    copy_lcdc_frame(display_frame, ready_frame);

    mutex_unlock(&jzfb.frames_lock);

    if (jzfb.display_mode == SRDMA_DISPLAY) {
        wb_index = get_wb_index();

        run_fb_mixer(wb_index);

        if (is_rotated) {
            void *dst_buf = jzfb.fbdev[4].user.fb_mem + wb_index * jzfb.fbdev[4].user.bytes_per_frame;
            jzfb.rotator.dst_buf = (void*)virt_to_phys(dst_buf);
            rotator_complete_conversion(&jzfb.rotator);
            jzfb_smp_dma_inv(dst_buf, jzfb.fbdev[4].user.bytes_per_frame);
        }

        smp_wmb();
        WRITE_ONCE(jzfb.last_wb_index, (int)wb_index);

        lcdc_config_srdma(&jzfb.fbdev[4], display_frame, wb_index);
    }

    jzfb.active_hw_frame = display_frame;
    skip_hw_pan = (jzfb.vpg_active != 0) || (jzfb.dsi_standby != 0);

    if (!skip_hw_pan) {
        if (!is_video_mode(jzfb.pdata))
            ret = lcdc_slcd_pan_display(display_frame, fbdev);
        else
            ret = lcdc_tft_pan_display(display_frame, fbdev);

        if (ret == 0 && !READ_ONCE(jzfb.vpg_keep) && jzfb.pdata)
            post_fn = jzfb.pdata->post_first_frame;
    }

    mutex_unlock(&jzfb.lock);

    if (ret < 0)
        return;

    if (!skip_hw_pan && jzfb.pan_display_sync) {
        wait_event_timeout(jzfb.wait_queue,
            jzfb.display_state == State_display_end, msecs_to_jiffies(300));
        if (jzfb.display_state != State_display_end)
            printk(KERN_EMERG "jzfb: sync lcd pan display wait timeout\n");
    }

    if (post_fn)
        post_fn();
}


static irqreturn_t jzfb_irq_handler(int irq, void *data)
{
    unsigned long flags = dpu_read(INT_FLAG);

    if (get_bit_field(&flags, DISP_END)) {
        dpu_write(CLR_ST, bit_field_val(CLR_DISP_END, 1));
        jzfb.display_state = State_display_end;
        wake_up_all(&jzfb.wait_queue);
        return IRQ_HANDLED;
    }

    if (get_bit_field(&flags, SRD_END)) {
        dpu_write(CLR_ST, bit_field_val(CLR_SRD_END, 1));
        jzfb.display_state = State_display_end;
        wake_up_all(&jzfb.wait_queue);
        return IRQ_HANDLED;
    }

    if (get_bit_field(&flags, TFT_UNDR)) {
        jzfb.underrun_count++;
        if (!(jzfb.underrun_count % 1000))
            printk(KERN_ERR "err: lcd underrun, tft_underrun_count = %d\n", jzfb.underrun_count);

        dpu_write(CLR_ST, bit_field_val(CLR_TFT_UNDR, 1));
        return IRQ_HANDLED;
    }

    return IRQ_HANDLED;
}


static int jzfb_mmap(struct fb_info *info, struct vm_area_struct *vma)
{
    struct fbdev_data *fbdev = info->par;
    unsigned long start;
    unsigned long off;
    u32 len;

    if (fbdev->fb->fix.smem_len == 0)
        return -ENOMEM;

    off = vma->vm_pgoff << PAGE_SHIFT;

    len = fbdev->fb->fix.smem_len;
    len = ALIGN(len, PAGE_SIZE);
    if ((vma->vm_end - vma->vm_start + off) > len)
        return -EINVAL;

    start = fbdev->fb->fix.smem_start;
    start &= PAGE_MASK;
    off += start;

    vma->vm_pgoff = off >> PAGE_SHIFT;
    vma->vm_flags |= VM_IO;

    /* 0: cachable,write through (cache + cacheline对齐写穿)
     * 1: uncachable,write Acceleration (uncache + 硬件写加速)
     * 2: uncachable (selected when opened with O_DSYNC)
     * 3: cachable
     * pan_display 模式需要调用pan_display 接口,在那里去fast_iob()
     * 把非cacheline 对齐的内存同步一下
     */
    pgprot_val(vma->vm_page_prot) &= ~_CACHE_MASK;
    if (vma->vm_file && (vma->vm_file->f_flags & O_DSYNC))
        pgprot_val(vma->vm_page_prot) |= _CACHE_UNCACHED;
    else
        pgprot_val(vma->vm_page_prot) |= 0;

    if (io_remap_pfn_range(vma, vma->vm_start, off >> PAGE_SHIFT,
                           vma->vm_end - vma->vm_start, vma->vm_page_prot))
    {
        return -EAGAIN;
    }

    return 0;
}

static int jzfb_check_var(struct fb_var_screeninfo *var, struct fb_info *info)
{
    struct fbdev_data *fbdev = info->par;

    if (var->xres != fbdev->user.xres ||
        var->yres != fbdev->user.yres)
        return -EINVAL;

    init_var_info(&fbdev->user, var);

    return 0;
}

static int jzfb_set_par(struct fb_info *info)
{
    return jzfb_check_var(&info->var, info);
}

static void lock_frame_and_dev(struct fbdev_data *fbdev)
{
    mutex_lock(&fbdev->dev_lock);
    mutex_lock(&jzfb.frames_lock);
}

static void unlock_frame_and_dev(struct fbdev_data *fbdev)
{
    mutex_unlock(&jzfb.frames_lock);
    mutex_unlock(&fbdev->dev_lock);
}

static int jzfb_ioctl(struct fb_info *info, unsigned int cmd, unsigned long arg)
{
    struct fbdev_data *fbdev = info->par;
    int ret;

    if (!jzfb.pdata || jzfb.unregistering)
        return -ENODEV;

    /* Handled before >= 4 reject so SRDMA /dev/fb3 (fbdev[4]) is supported */
    if (cmd == CMD_get_wb_index) {
        int idx;

        if (!jzfb.fbdev[4].is_enable || jzfb.fbdev[4].user.frame_count == 0)
            return -ENODEV;
        idx = READ_ONCE(jzfb.last_wb_index);
        if (idx < 0 || idx >= (int)jzfb.fbdev[4].user.frame_count)
            idx = 0;
        if (put_user(idx, (int __user *)arg))
            return -EFAULT;
        return 0;
    }

    if (cmd == CMD_sync_cache) {
        unsigned int frm_idx = 0;

        if (arg && get_user(frm_idx, (unsigned int __user *)arg))
            return -EFAULT;

        if (fbdev - jzfb.fbdev < 4) {
            /* CPU-written FB (CCA=0 write-through): sync both cores' 32 KiB L1D */
            on_each_cpu(jzfb_smp_wback_inv_l1d_all, NULL, 1);
            return 0;
        }

        /* SRDMA DMA writeback FB: SMP-invalidate L1D + L2 for requested slot */
        if (!fbdev->user.fb_mem || fbdev->user.frame_count == 0)
            return 0;
        if (frm_idx >= fbdev->user.frame_count)
            return -EINVAL;
        jzfb_smp_dma_inv(fbdev->user.fb_mem +
                         frm_idx * fbdev->user.bytes_per_frame,
                         fbdev->user.bytes_per_frame);
        return 0;
    }

    if (fbdev - jzfb.fbdev >= 4) {
        printk(KERN_ERR "jzfb: srdma fb not support ioctl 0x%x\n", cmd);
        return -EINVAL;
    }

    switch (cmd) {
    case CMD_set_cfg: {
        struct lcdc_layer kcfg;
        struct lcdc_layer *cfg = &kcfg;

        if (!arg)
            return -EINVAL;
        if (copy_from_user(&kcfg, (void __user *)arg, sizeof(kcfg)))
            return -EFAULT;
        if (cfg->layer_order > lcdc_layer_3) {
            printk(KERN_ERR "jzfb: invalid order: %d\n", cfg->layer_order);
            return -EINVAL;
        }
        if (cfg->alpha.value >= 256) {
            printk(KERN_ERR "jzfb: invalid alpha: %x\n", cfg->alpha.value);
            return -EINVAL;
        }
        if (cfg->fb_fmt > fb_fmt_NV21) {
            printk(KERN_ERR "jzfb: invalid fmt: %d\n", cfg->fb_fmt);
            return -EINVAL;
        }
        if (cfg->fb_fmt < fb_fmt_NV12) {
            if (cfg->rgb.mem >= (void *)(512*1024*1024)) {
                printk(KERN_ERR "jzfb: must be phys address\n");
                return -EINVAL;
            }
        } else {
            if (cfg->y.mem >= (void *)(512*1024*1024)) {
                printk(KERN_ERR "jzfb: must be phys address\n");
                return -EINVAL;
            }
            if (cfg->uv.mem >= (void *)(512*1024*1024)) {
                printk(KERN_ERR "jzfb: must be phys address\n");
                return -EINVAL;
            }
        }

        if (!cfg->scaling.enable) {
            if (cfg->xres + cfg->xpos > jzfb.layer_xres) {
                printk(KERN_ERR "jzfb: invalid xres: %d %d\n", cfg->xres, cfg->xpos);
                return -EINVAL;
            }
            if (cfg->yres + cfg->ypos > jzfb.layer_yres) {
                printk(KERN_ERR "jzfb: invalid yres: %d %d\n", cfg->yres, cfg->ypos);
                return -EINVAL;
            }
        } else {
            if (cfg->scaling.xres + cfg->xpos > jzfb.layer_xres) {
                printk(KERN_ERR "jzfb: invalid scaling xres: %d %d\n", cfg->scaling.xres, cfg->xpos);
                return -EINVAL;
            }
            if (cfg->scaling.yres + cfg->ypos > jzfb.layer_yres) {
                printk(KERN_ERR "jzfb: invalid scaling yres: %d %d\n", cfg->scaling.yres, cfg->ypos);
                return -EINVAL;
            }
        }


        lock_frame_and_dev(fbdev);
        fbdev->user_cfg = *cfg;
        if (jzfb.use_default_order)
            fbdev->user_cfg.layer_order = (fbdev - jzfb.fbdev) + 2;

        if (cfg->fb_fmt < fb_fmt_NV12) {
            fbdev->user_cfg.rgb.mem = (void *)CKSEG0ADDR(cfg->rgb.mem);
        } else {
            fbdev->user_cfg.y.mem = (void *)CKSEG0ADDR(cfg->y.mem);
            fbdev->user_cfg.uv.mem = (void *)CKSEG0ADDR(cfg->uv.mem);
        }
        unlock_frame_and_dev(fbdev);

        return 0;
    }

    case CMD_enable_cfg:
        lock_frame_and_dev(fbdev);
        fbdev->is_user_setting = 1;
        unlock_frame_and_dev(fbdev);
        return 0;

    case CMD_disable_cfg:
        lock_frame_and_dev(fbdev);
        fbdev->is_user_setting = 0;
        unlock_frame_and_dev(fbdev);
        return 0;

    case CMD_read_reg: {
        unsigned long data[3];
        int reg, count;
        void __user *ubuf;
        char *kbuf;

        if (!arg || copy_from_user(data, (void __user *)arg, sizeof(data)))
            return -EFAULT;
        reg = (int)data[0];
        count = (int)data[1];
        ubuf = (void __user *)data[2];
        if (count <= 0 || count > 256 || !ubuf)
            return -EINVAL;

        kbuf = kmalloc(count, GFP_KERNEL);
        if (!kbuf)
            return -ENOMEM;

        mutex_lock(&jzfb.lock);
        ret = slcd_read_data(reg, count, kbuf);
        mutex_unlock(&jzfb.lock);
        if (ret == 0 && copy_to_user(ubuf, kbuf, count))
            ret = -EFAULT;
        kfree(kbuf);
        if (ret < 0)
            return ret;
        return 0;
    }

    default:
        printk("jzfb: not support this cmd: %x\n", cmd);
        return -EINVAL;
    }

    return 0;
}

static int jzfb_open(struct fb_info *info, int user)
{
    int ret = 0;

    (void)info;
    (void)user;
    mutex_lock(&jzfb.lock);
    if (!jzfb.pdata || jzfb.unregistering) {
        ret = -ENODEV;
        goto unlock;
    }
    if (jzfb.pdata->owner && !try_module_get(jzfb.pdata->owner)) {
        ret = -ENODEV;
        goto unlock;
    }
    jzfb.is_open++;
unlock:
    mutex_unlock(&jzfb.lock);
    return ret;
}

static int jzfb_release(struct fb_info *info, int user)
{
    struct fbdev_data *fbdev = info->par;
    struct module *lcd_owner = NULL;

    (void)user;
    mutex_lock(&jzfb.lock);
    jzfb.is_open--;
    fbdev->is_user_setting = 0;
    if (jzfb.pdata)
        lcd_owner = jzfb.pdata->owner;
    mutex_unlock(&jzfb.lock);

    if (lcd_owner)
        module_put(lcd_owner);
    return 0;
}

static int jzfb_blank(int blank_mode, struct fb_info *info)
{
    struct fbdev_data *fbdev = info->par;
    bool need_pan = false;

    if (fbdev - jzfb.fbdev >= 4)
        return -EINVAL;

    mutex_lock(&fbdev->dev_lock);
    mutex_lock(&jzfb.lock);

    if (blank_mode == FB_BLANK_UNBLANK) {
        if (!fbdev->is_power_on) {
            fbdev->is_power_on = 1;
            fbdev->layer_cfg.layer_enable = 1;
            fbdev->user_cfg.layer_enable = 1;
            enable_fb_locked(fbdev, true);
        }
    } else {
        if (fbdev->is_power_on) {
            disable_fb();
            fbdev->is_power_on = 0;
            fbdev->layer_cfg.layer_enable = 0;
            fbdev->user_cfg.layer_enable = 0;
            if (jzfb.is_enabled != 0)
                need_pan = true;
        }
    }

    mutex_unlock(&jzfb.lock);

    if (need_pan)
        lcdc_pan_display(fbdev, 0);

    mutex_unlock(&fbdev->dev_lock);
    return 0;
}

static inline int is_bottom(int layer_order)
{
    return layer_order == lcdc_layer_bottom || layer_order == lcdc_layer_3;
}

static int jzfb_pan_display(struct fb_var_screeninfo *var, struct fb_info *info)
{
    struct fbdev_data *fbdev = info->par;
    struct fb_mem_info *user = &fbdev->user;
    int next_frm;
    int ret = -EINVAL;

    mutex_lock(&fbdev->dev_lock);

    if (fbdev - jzfb.fbdev >= 4) {
        printk(KERN_ERR "jzfb: srdma fb not support pan_display\n");
        mutex_unlock(&fbdev->dev_lock);
        return -1;
    }

    if (!fbdev->user.frame_count && !fbdev->is_user_setting)
        goto unlock;

    if (var->xoffset - info->var.xoffset) {
        printk(KERN_ERR "jzfb: No support for X panning for now\n");
        goto unlock;
    }

    if (!var->yres)
        goto unlock;

    next_frm = var->yoffset / var->yres;
    if (!fbdev->is_user_setting && next_frm >= (int)user->frame_count) {
        printk(KERN_ERR "jzfb: yoffset is out of framebuffer: %d\n", var->yoffset);
        goto unlock;
    }

    if (!fbdev->is_power_on) {
        printk(KERN_ERR "jzfb: layer%d is not enabled\n", (int)(fbdev - jzfb.fbdev));
        ret = -EBUSY;
        goto unlock;
    }

    if (fbdev->is_user_setting && next_frm) {
        printk(KERN_ERR "jzfb: can't use yoffset, if use cfg\n");
        goto unlock;
    }


    lcdc_pan_display(fbdev, next_frm);
    ret = 0;

unlock:
    mutex_unlock(&fbdev->dev_lock);
    return ret;
}

static void jzfb_destroy(struct fb_info *info)
{
    if (info)
        framebuffer_release(info);
}

static struct fb_ops jzfb_ops = {
    .owner = THIS_MODULE,
    .fb_open = jzfb_open,
    .fb_release = jzfb_release,
    .fb_destroy = jzfb_destroy,
    .fb_check_var = jzfb_check_var,
    .fb_set_par = jzfb_set_par,
    .fb_blank = jzfb_blank,
    .fb_pan_display = jzfb_pan_display,
    // .fb_fillrect = cfb_fillrect,
    // .fb_copyarea = cfb_copyarea,
    // .fb_imageblit = cfb_imageblit,
    .fb_ioctl = jzfb_ioctl,
    .fb_mmap = jzfb_mmap,
};


static struct fb_info *alloc_one_fb_locked(struct fbdev_data *fbdev)
{
    struct fb_info *fb;
    struct fb_mem_info *info;

    if (!fbdev->is_enable)
        return NULL;

    fb = framebuffer_alloc(0, jzfb.dev);
    assert(fb);

    fb->par = fbdev;
    fbdev->fb = fb;
    info = &fbdev->user;
    init_video_mode(info, &fbdev->videomode);
    fb_videomode_to_modelist(&fbdev->videomode, 1, &fb->modelist);
    init_fix_info(info, &fb->fix);
    if (fbdev - jzfb.fbdev >= 4)
        strlcpy(fb->fix.id, "jzfb-srdma", sizeof(fb->fix.id));
    init_var_info(info, &fb->var);
    fb->fbops = &jzfb_ops;
    fb->flags = FBINFO_DEFAULT;
    fb->screen_base = info->fb_mem;
    fb->screen_size = info->frame_count ? info->bytes_per_frame : 0;
    return fb;
}

static int check_scld_fmt(struct lcdc_data *pdata)
{
    int pix_fmt = pdata->out_format;

    int width = pdata->slcd.mcu_data_width;
    if (width == MCU_WIDTH_8BITS) {
        if (pix_fmt != OUT_FORMAT_RGB565 && pix_fmt != OUT_FORMAT_RGB888)
            return -1;
    }
    if (width == MCU_WIDTH_9BITS) {
        if (pix_fmt != OUT_FORMAT_RGB666)
            return -1;
    }
    if (width == MCU_WIDTH_16BITS) {
        if (pix_fmt != OUT_FORMAT_RGB565)
            return -1;
    }

    return 0;
}

#define error_if(_cond) \
    do { \
        if (_cond) { \
            printk(KERN_ERR "jzfb: failed to check: %s\n", #_cond); \
            ret = -1; \
            goto unlock; \
        } \
    } while (0)

static int check_fbdev_user_cfg(struct fbdev_data *fbdev)
{
    if (!fbdev->enable_fbdev_user_cfg)
        return 0;

    if (fbdev->fbdev_user_cfg.scaling_enable) {
        if (fbdev->fbdev_user_cfg.xpos + fbdev->fbdev_user_cfg.scaling_width > jzfb.layer_xres) {
            printk("jzfb: invalid fbdev user scaling_width and xpos: %d, %d\n", fbdev->fbdev_user_cfg.scaling_width, fbdev->fbdev_user_cfg.xpos);
            return -1;
        }

        if (fbdev->fbdev_user_cfg.ypos + fbdev->fbdev_user_cfg.scaling_height > jzfb.layer_yres) {
            printk("jzfb: invalid fbdev user scaling_height and xpos: %d, %d\n", fbdev->fbdev_user_cfg.scaling_height, fbdev->fbdev_user_cfg.ypos);
            return -1;
        }
    } else {
        if (fbdev->fbdev_user_cfg.xpos + fbdev->fbdev_user_cfg.width > jzfb.layer_xres) {
            printk("jzfb: invalid fbdev user width and xpos: %d, %d\n", fbdev->fbdev_user_cfg.width, fbdev->fbdev_user_cfg.xpos);
            return -1;
        }

        if (fbdev->fbdev_user_cfg.ypos + fbdev->fbdev_user_cfg.height > jzfb.layer_yres) {
            printk("jzfb: invalid fbdev user height and xpos: %d, %d\n", fbdev->fbdev_user_cfg.height, fbdev->fbdev_user_cfg.ypos);
            return -1;
        }
    }

    return 0;
}

int jzfb_register_lcd(struct lcdc_data *pdata)
{
    struct fb_info *fbs[5] = { NULL };
    int ret = 0;
    int i;

    mutex_lock(&jzfb.lock);

    error_if(jzfb.unregistering || jzfb.registering);
    error_if(jzfb.pdata != NULL);
    error_if(pdata == NULL);
    error_if(pdata->name == NULL);
    error_if(pdata->power_on == NULL);
    error_if(pdata->power_off == NULL);
    error_if(pdata->xres < 32 || pdata->xres >= 2048);
    error_if(pdata->yres < 32 || pdata->yres >= 2048);
    error_if(pdata->fb_fmt >= fb_fmt_NV12);

    if (is_slcd(pdata))
        error_if(check_scld_fmt(pdata));

    auto_calculate_pixel_clock(pdata);

    if (is_slcd_mipi(pdata) || is_tft_mipi(pdata)) {
        ret = jz_mipi_dsi_data_init(pdata);
        if (ret < 0)
            goto unlock;
    }

    ret = init_gpio(pdata);
    if (ret)
        goto unlock;

    jzfb.registering = 1;
    jzfb.pdata = pdata;

    jzfb.layer_xres = rotator_angle % 2 ? jzfb.pdata->yres : jzfb.pdata->xres;
    jzfb.layer_yres = rotator_angle % 2 ? jzfb.pdata->xres : jzfb.pdata->yres;

    for (i = 0; i < 4; i++) {
        ret = check_fbdev_user_cfg(&jzfb.fbdev[i]);
        if (ret < 0) {
            jzfb_release_pins();
            jzfb.pdata = NULL;
            jzfb.registering = 0;
            goto unlock;
        }
    }

    lcdc_alloc_desc();

    lcdc_init_fbdev();

    if (is_rotated)
        init_rotator_cfg();

    for (i = 0; i < 5; i++)
        fbs[i] = alloc_one_fb_locked(&jzfb.fbdev[i]);

    /* Register framebuffers outside jzfb.lock to respect console_lock -> fb_info->lock -> jzfb.lock */
    mutex_unlock(&jzfb.lock);
    for (i = 0; i < 5; i++) {
        if (fbs[i]) {
            int r = register_framebuffer(fbs[i]);
            assert(!r);
        }
    }
    mutex_lock(&jzfb.lock);
    jzfb.registering = 0;

unlock:
    mutex_unlock(&jzfb.lock);

    return ret;
}

int jzfb_try_unregister_lcd(struct lcdc_data *pdata)
{
    struct fb_info *fbs[5] = { NULL };
    int i;

    mutex_lock(&jzfb.lock);

    if (pdata == NULL || pdata != jzfb.pdata) {
        mutex_unlock(&jzfb.lock);
        return -EINVAL;
    }

    if (jzfb.is_open > 0 || jzfb.unregistering || jzfb.registering) {
        mutex_unlock(&jzfb.lock);
        return -EBUSY;
    }

    jzfb.unregistering = 1;

    if (jzfb.is_enabled) {
        jzfb.is_enabled = 1;
        disable_fb();
    }

    for (i = 0; i < 5; i++) {
        jzfb.fbdev[i].is_power_on = 0;
        jzfb.fbdev[i].is_user_setting = 0;
        jzfb.fbdev[i].layer_cfg.layer_enable = 0;
        jzfb.fbdev[i].user_cfg.layer_enable = 0;
        fbs[i] = jzfb.fbdev[i].fb;
        jzfb.fbdev[i].fb = NULL;
    }
    jzfb.display_count = 0;
    jzfb.wb_index = 0;
    WRITE_ONCE(jzfb.last_wb_index, 0);
    jzfb.display_mode = COMPOSER_DISPLAY;
    jzfb.vpg_active = 0;
    jzfb.dsi_standby = 0;
    jzfb.active_hw_frame = NULL;

    /* Unregister framebuffers outside jzfb.lock to prevent AB-BA with fb_open / console_lock */
    mutex_unlock(&jzfb.lock);
    for (i = 0; i < 5; i++) {
        if (fbs[i])
            unregister_framebuffer(fbs[i]);
    }
    mutex_lock(&jzfb.lock);

    free_mem();

    if (is_rotated)
        free_rotator();

    jzfb_release_pins();

    jzfb.pdata = NULL;
    jzfb.unregistering = 0;

    mutex_unlock(&jzfb.lock);
    return 0;
}

void jzfb_unregister_lcd(struct lcdc_data *pdata)
{
    int ret = jzfb_try_unregister_lcd(pdata);
    if (ret < 0)
        printk(KERN_ERR "jzfb: jzfb_unregister_lcd failed (ret=%d, is_open=%d)\n",
               ret, READ_ONCE(jzfb.is_open));
}

int jzfb_get_open_count(void)
{
    return READ_ONCE(jzfb.is_open);
}

void jzfb_set_vpg_keep(bool keep)
{
    mutex_lock(&jzfb.lock);
    WRITE_ONCE(jzfb.vpg_keep, keep ? 1 : 0);
    if (jzfb.is_enabled && !jzfb.dsi_standby &&
        jzfb.pdata && is_tft_mipi(jzfb.pdata)) {
        bool want = keep ? true : false;

        if ((jzfb.vpg_active != 0) != want) {
            jzfb_stop_dpu_locked();
            jz_dsi_set_vpg(want, false);
            jzfb.vpg_active = want ? 1 : 0;
            if (!want)
                jzfb_start_dpu_locked(jzfb.active_hw_frame);
        }
    }
    mutex_unlock(&jzfb.lock);
}

int jzfb_boot_enable_fb(struct lcdc_data *pdata, int preferred_layer)
{
    struct fbdev_data *fbdev;
    int idx = preferred_layer;
    int i, ret = 0;

    if (idx < 0 || idx >= 4 || !jzfb.fbdev[idx].is_enable ||
        jzfb.fbdev[idx].user.frame_count <= 0) {
        idx = -1;
        for (i = 0; i < 4; i++) {
            if (jzfb.fbdev[i].is_enable && jzfb.fbdev[i].user.frame_count > 0) {
                idx = i;
                break;
            }
        }
        if (idx < 0)
            return -ENODEV;
    }

    fbdev = &jzfb.fbdev[idx];
    mutex_lock(&fbdev->dev_lock);
    mutex_lock(&jzfb.lock);

    if (!jzfb.pdata || jzfb.pdata != pdata || jzfb.unregistering ||
        !fbdev->is_enable || fbdev->user.frame_count <= 0) {
        ret = -ENODEV;
    } else if (jzfb.is_enabled || fbdev->is_power_on) {
        ret = -EBUSY;
    } else {
        fbdev->is_power_on = 1;
        fbdev->layer_cfg.layer_enable = 1;
        fbdev->user_cfg.layer_enable = 1;
        enable_fb_locked(fbdev, false);
    }

    mutex_unlock(&jzfb.lock);
    mutex_unlock(&fbdev->dev_lock);
    return ret;
}

void jzfb_dsi_standby_enter(void)
{
    mutex_lock(&jzfb.lock);
    if (jzfb.is_enabled && jzfb.pdata && is_tft_mipi(jzfb.pdata)) {
        jzfb_stop_dpu_locked();
        jz_dsi_set_lp11(true, false);
        jzfb.vpg_active = 0;
        jzfb.dsi_standby = 1;
    }
    mutex_unlock(&jzfb.lock);
}

void jzfb_dsi_standby_resume(bool vpg_en)
{
    mutex_lock(&jzfb.lock);
    WRITE_ONCE(jzfb.vpg_keep, vpg_en ? 1 : 0);
    if (jzfb.is_enabled && jzfb.pdata && is_tft_mipi(jzfb.pdata)) {
        jzfb_stop_dpu_locked();
        jz_dsi_set_lp11(false, vpg_en);
        jzfb.vpg_active = vpg_en ? 1 : 0;
        jzfb.dsi_standby = 0;
        if (!vpg_en)
            jzfb_start_dpu_locked(jzfb.active_hw_frame);
    }
    mutex_unlock(&jzfb.lock);
}

static int ingenic_fb_probe(struct platform_device *pdev)
{
    int ret;

    jzfb.dev = &pdev->dev;

    /* srdma 不使能时 layer0 也就是fb0 一定会有
     */
    if(jzfb.fbdev[4].is_enable) {
        if (jzfb.fbdev[4].frame_count < 0) {
            printk(KERN_ERR "jzfb: frame_count invalid: srdma\n");
            return -EINVAL;
        }
    } else {
        jzfb.fbdev[4].frame_count = 0;
        jzfb.fbdev[0].is_enable = 1;
    }

    int i, save_i = 4;
    for (i = 0; i < 4; i++) {
        struct fbdev_data *fbdev = &jzfb.fbdev[i];
        if (!fbdev->is_enable) {
            save_i = i;
            break;
        }
    }

    for (i = save_i + 1; i < 4; i++) {
        struct fbdev_data *fbdev = &jzfb.fbdev[i];
        if (fbdev->is_enable) {
            printk(KERN_ERR "jzfb: can't enable layer%d, because layer%d is disabled\n", i, save_i);
            return -EINVAL;
        }
    }

    for (i = 0; i < 4; i++) {
        struct fbdev_data *fbdev = &jzfb.fbdev[i];
        if (!fbdev->is_enable)
            fbdev->frame_count = 0;

        if (fbdev->frame_count < 0) {
            printk(KERN_ERR "jzfb: frame_count invalid: layer%d\n", i);
            return -EINVAL;
        }

        if (fbdev->alpha >= 256)
            fbdev->alpha = 255;
    }

    mutex_init(&jzfb.lock);
    spin_lock_init(&jzfb.spinlock);
    init_waitqueue_head(&jzfb.wait_queue);
    jzfb.irq = IRQ_INTC_BASE + 31;

    jzfb.clk = clk_get(NULL, "gate_lcd");
    assert(!IS_ERR(jzfb.clk));

    jzfb.pclk = clk_get(NULL, "div_lcd");
    assert(!IS_ERR(jzfb.pclk));

    ret = request_irq(jzfb.irq, jzfb_irq_handler, IRQF_SHARED, "jzfb", &jzfb);
    assert(!ret);

    jz_mipi_dsi_init();

    return 0;
}

static int ingenic_fb_remove(struct platform_device *pdev)
{
    assert(!jzfb.pdata);

    jz_mipi_dsi_exit();

    clk_put(jzfb.clk);
    clk_put(jzfb.pclk);

    free_irq(jzfb.irq, &jzfb);

    return 0;
}

static struct platform_driver ingenic_fb_driver = {
    .probe = ingenic_fb_probe,
    .remove = ingenic_fb_remove,
    .driver = {
        .owner = THIS_MODULE,
        .name = "ingenic-fb",
    },
};

/* stop no dev release warning */
static void jz_fb_dev_release(struct device *dev){}

struct platform_device ingenic_fb_device = {
    .name = "ingenic-fb",
    .dev  = {
        .release = jz_fb_dev_release,
    },
};

static int __init jzfb_module_init(void)
{
    int ret = platform_device_register(&ingenic_fb_device);
    if (ret)
        return ret;

    return platform_driver_register(&ingenic_fb_driver);
}
#ifdef MODULE
module_init(jzfb_module_init);
#else
fs_initcall_sync(jzfb_module_init);
#endif

static void __exit jzfb_module_exit(void)
{
    platform_device_unregister(&ingenic_fb_device);

    platform_driver_unregister(&ingenic_fb_driver);
}
module_exit(jzfb_module_exit);

EXPORT_SYMBOL(jzfb_register_lcd);
EXPORT_SYMBOL(jzfb_unregister_lcd);
EXPORT_SYMBOL(jzfb_try_unregister_lcd);
EXPORT_SYMBOL(jzfb_get_open_count);
EXPORT_SYMBOL(jzfb_set_vpg_keep);
EXPORT_SYMBOL(jzfb_boot_enable_fb);
EXPORT_SYMBOL(jzfb_dsi_standby_enter);
EXPORT_SYMBOL(jzfb_dsi_standby_resume);
EXPORT_SYMBOL(slcd_read_data_only);

MODULE_DESCRIPTION("Ingenic Soc FB driver");
MODULE_LICENSE("GPL");