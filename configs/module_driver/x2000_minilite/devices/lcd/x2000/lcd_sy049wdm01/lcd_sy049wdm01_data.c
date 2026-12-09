// SPDX-License-Identifier: GPL-2.0
/*
 * lcd_sy049wdm01_data.c - Ingenic X2000H 2-Lane MIPI-DSI + I2C1 Driver for
 *                         SeeYA 0.49" Micro-OLED (SY049WDM01) + TPS65132
 *
 * Exposes /sys/devices/platform/seeya049/{mode,brightness,standby,mirror_flip,
 * colortemp,colorbar,status} and registers struct lcdc_data with soc_fb.ko.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/i2c.h>
#include <linux/platform_device.h>
#include <linux/device.h>
#include <linux/sysfs.h>
#include <linux/gpio.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/kthread.h>
#include <linux/wait.h>
#include <linux/completion.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/ctype.h>
#include <soc/gpio.h>

#include <fb/lcdc_data.h>
#include <mipi_dsi/jz_mipi_dsi.h>

#define SEEYA049_DRV_NAME           "seeya049"
#define SY049_I2C_BUS_ID            1
#define TPS65132_I2C_ADDR           0x3E
#define SY049_I2C_ADDR              0x4E
#define SY049_RST_GPIO              GPIO_PE(22)

/* Soft-start protection window after 0x1100 (SLPOUT): 1600 ms (zero 0xF001 switches) */
#define SY049_SOFTSTART_MS          1600U
/* Default OLED emission duty cycle: 500/1024 (0x01F4) */
#define SY049_DEFAULT_BRIGHTNESS    500U
/* Default orientation: 3 = 180-deg rotation */
#define SY049_DEFAULT_MIRROR_FLIP   3U
/* Default color temperature: 6500K */
#define SY049_DEFAULT_COLORTEMP     6500U

static char *default_mode = "960p50";
module_param(default_mode, charp, 0644);
MODULE_PARM_DESC(default_mode, "Default SY049WDM01 mode (960p50/960p60/1440p40/1440p50/1280p50/540p50)");

static int scaler_r8106 = 0;
module_param(scaler_r8106, int, 0644);
MODULE_PARM_DESC(scaler_r8106, "Set 0x8106=1 when internal scaler SCACTRL!=0 (0=default, 1=enable)");

static int allow_experimental_modes = 0;
module_param(allow_experimental_modes, int, 0644);
MODULE_PARM_DESC(allow_experimental_modes, "Allow out-of-spec experimental modes such as 1440p50 (>1.0 Gbps/lane 2-lane cap)");

static int early_boot = 1;
module_param(early_boot, int, 0644);
MODULE_PARM_DESC(early_boot, "Enable async early-boot OLED bringup kthread when built-in (0=disable, 1=default)");

/* Settle delay (2 VSyncs @ 50Hz) after FBIOPAN_DISPLAY before unmuting P11:0xC000 */
#define SY049_PAN_SETTLE_MS         40U
/* Fallback unmute timeout post-curtain if userspace boot logo never pans */
#define SY049_BOOT_FALLBACK_WAIT_MS 1500U

enum sy049_panel_state {
    PANEL_STATE_OFF = 0,
    PANEL_STATE_ACTIVE,
    PANEL_STATE_STANDBY,
    PANEL_STATE_OFFLINE,
};

struct sy049_mode_cfg {
    const char *name;
    const char *alias;
    u32 width;
    u32 height;
    u32 fps;
    u16 hsa;
    u16 hbp;
    u16 hfp;
    u16 vsa;
    u16 vbp;
    u16 vfp;
    u32 pclk_hz;
    u32 byte_clock_khz;
    u16 scactrl;
    u16 col_offset_2a;
    u16 f22f;
    u8  reg_80[6];
    u8  reg_81[7];
    u8  p12_c2[7];
    bool experimental;
};

static const struct sy049_mode_cfg g_sy049_modes[] = {
    {
        /* Default: 960x720@50Hz -> 1440x1080 (1.5x SCACTRL=2, CASET=0x00A0, HTOT=1088, VTOT=998) */
        .name = "960p50",
        .alias = "960x720p50",
        .width = 960, .height = 720, .fps = 50,
        .hsa = 32, .hbp = 32, .hfp = 64,
        .vsa = 2,  .vbp = 14, .vfp = 262,
        .pclk_hz = 54285714U,
        .byte_clock_khz = 97500U,
        .scactrl = 0x0002,
        .col_offset_2a = 0x00A0,
        .f22f = 0x0001,
        .reg_80 = { 0x01, 0xF0, 0x68, 0x0E, 0x00, 0x21 },
        .reg_81 = { 0x03, 0x04, 0x00, 0x10, 0x01, 0x06, 0x00 },
        .p12_c2 = { 0xC1, 0x03, 0x92, 0x00, 0x0D, 0x00, 0xE4 },
    },
    {
        /* 960x720@60Hz -> 1440x1080 (1.5x SCACTRL=2, CASET=0x00A0, HTOT=1088, VTOT=832) */
        .name = "960p60",
        .alias = "960x720p60",
        .width = 960, .height = 720, .fps = 60,
        .hsa = 32, .hbp = 32, .hfp = 64,
        .vsa = 2,  .vbp = 14, .vfp = 96,
        .pclk_hz = 54285714U,
        .byte_clock_khz = 97500U,
        .scactrl = 0x0002,
        .col_offset_2a = 0x00A0,
        .f22f = 0x0001,
        .reg_80 = { 0x01, 0xF0, 0x68, 0x0E, 0x00, 0x21 },
        .reg_81 = { 0x03, 0x04, 0x00, 0x10, 0x00, 0x60, 0x00 },
        .p12_c2 = { 0xC1, 0x03, 0x92, 0x00, 0x0D, 0x00, 0xE4 },
    },
    {
        /* 1440x1080@40Hz native 1:1 (SCACTRL=0, CASET=0x00A0, HTOT=1504, VTOT=1112) */
        .name = "1440p40",
        .alias = "1440x1080p40",
        .width = 1440, .height = 1080, .fps = 40,
        .hsa = 16, .hbp = 16, .hfp = 32,
        .vsa = 2,  .vbp = 14, .vfp = 16,
        .pclk_hz = 66857143U,
        .byte_clock_khz = 121875U,
        .scactrl = 0x0000,
        .col_offset_2a = 0x00A0,
        .f22f = 0x0001,
        .reg_80 = { 0x00, 0x68, 0x68, 0x0E, 0x00, 0x31 },
        .reg_81 = { 0x03, 0x04, 0x00, 0x10, 0x00, 0x10, 0x00 },
        .p12_c2 = { 0xC1, 0x03, 0xFF, 0x00, 0x1B, 0x01, 0xC2 },
    },
    {
        /* 1440x1080@50Hz Stage 1 2-lane cap diagnostic (HTOT=1568, VTOT=1498, >1.0 Gbps/L physical cap) */
        .name = "1440p50",
        .alias = "1440p50_fix",
        .width = 1440, .height = 1080, .fps = 50,
        .hsa = 32, .hbp = 32, .hfp = 64,
        .vsa = 5,  .vbp = 36, .vfp = 377,
        .pclk_hz = 117333333U,
        .byte_clock_khz = 125000U,
        .scactrl = 0x0000,
        .col_offset_2a = 0x00A0,
        .f22f = 0x0001,
        .reg_80 = { 0x00, 0x68, 0x68, 0x0E, 0x00, 0x31 },
        .reg_81 = { 0x03, 0x04, 0x00, 0x29, 0x01, 0x79, 0x00 },
        .p12_c2 = { 0xC1, 0x03, 0x92, 0x00, 0x0D, 0x00, 0xE4 },
        .experimental = true,
    },
    {
        /* 1280x720@50Hz -> 1920x1080 (1.5x SCACTRL=2, CASET=0x0000, F22F=0, HTOT=1392, VTOT=998) */
        .name = "1280p50",
        .alias = "720p50",
        .width = 1280, .height = 720, .fps = 50,
        .hsa = 32, .hbp = 32, .hfp = 48,
        .vsa = 2,  .vbp = 14, .vfp = 262,
        .pclk_hz = 70222222U,
        .byte_clock_khz = 118750U,
        .scactrl = 0x0002,
        .col_offset_2a = 0x0000,
        .f22f = 0x0000,
        .reg_80 = { 0x01, 0x40, 0xE0, 0x0E, 0x00, 0x31 },
        .reg_81 = { 0x03, 0x04, 0x00, 0x10, 0x01, 0x06, 0x00 },
        .p12_c2 = { 0xC1, 0x03, 0x92, 0x00, 0x0D, 0x00, 0xE4 },
    },
    {
        /* 720x540@50Hz -> 1440x1080 (2.0x SCACTRL=3, CASET=0x00A0, HTOT=848, VTOT=748) */
        .name = "540p50",
        .alias = "720x540p50",
        .width = 720, .height = 540, .fps = 50,
        .hsa = 32, .hbp = 32, .hfp = 64,
        .vsa = 2,  .vbp = 14, .vfp = 192,
        .pclk_hz = 31666667U,
        .byte_clock_khz = 62500U,
        .scactrl = 0x0003,
        .col_offset_2a = 0x00A0,
        .f22f = 0x0001,
        .reg_80 = { 0x01, 0xB4, 0x68, 0x0E, 0x00, 0x21 },
        .reg_81 = { 0x03, 0x04, 0x00, 0x10, 0x00, 0xC0, 0x00 },
        .p12_c2 = { 0xC1, 0x03, 0x92, 0x00, 0x0D, 0x00, 0xE4 },
    },
};

struct sy049_dev {
    struct i2c_adapter *adap;
    struct platform_device *pdev;
    struct clk *div_lcd_clk;

    /* api_lock serializes mode switch outside jzfb.lock; lock protects I2C & panel state */
    struct mutex api_lock;
    struct mutex lock;

    const struct sy049_mode_cfg *mode;
    enum sy049_panel_state state;
    unsigned long last_slpout_jiffies;

    u16 brightness;
    u32 mirror_flip;
    u32 colortemp;
    bool colorbar;

    bool lcd_registered;
    bool panel_online;
    bool emission_unmuted;
    bool frame_presented;
    bool curtain_done;
    bool first_pan_done;
    unsigned long first_pan_jiffies;
    unsigned int bringup_seq;

    wait_queue_head_t boot_wq;
    struct completion boot_done;
    bool boot_thread_started;
    bool boot_abort;
    bool boot_rendezvous;

    bool tps65132_ack;
    u8   tps65132_regs[4];
    bool sy049_ack;
    int  last_i2c_err;
};

static struct sy049_dev *g_sy049;
static struct lcdc_data sy049_pdata;

static const char *sy049_state_str(enum sy049_panel_state st)
{
    switch (st) {
    case PANEL_STATE_OFF:     return "OFF";
    case PANEL_STATE_ACTIVE:  return "ACTIVE";
    case PANEL_STATE_STANDBY: return "STANDBY";
    case PANEL_STATE_OFFLINE: return "OFFLINE";
    default:                  return "UNKNOWN";
    }
}

static inline bool sy049_in_softstart_window(struct sy049_dev *sdev)
{
    if (!sdev->last_slpout_jiffies)
        return false;
    return time_before(jiffies, sdev->last_slpout_jiffies +
                       msecs_to_jiffies(SY049_SOFTSTART_MS));
}

static void sy049_wait_softstart_clear(struct sy049_dev *sdev)
{
    unsigned long end_jiffies;
    unsigned long rem_ms;

    if (!sdev->last_slpout_jiffies)
        return;
    end_jiffies = sdev->last_slpout_jiffies +
                  msecs_to_jiffies(SY049_SOFTSTART_MS + 20U);
    if (!time_before(jiffies, end_jiffies))
        return;
    rem_ms = jiffies_to_msecs(end_jiffies - jiffies);
    if (rem_ms > SY049_SOFTSTART_MS + 50U)
        rem_ms = SY049_SOFTSTART_MS + 50U;
    if (rem_ms > 0)
        msleep(rem_ms);
}

static int tps65132_write8(struct sy049_dev *sdev, u8 reg, u8 val)
{
    u8 buf[2] = { reg, val };
    struct i2c_msg msg = {
        .addr  = TPS65132_I2C_ADDR,
        .flags = 0,
        .len   = 2,
        .buf   = buf,
    };
    int ret;

    if (!sdev->adap)
        return -ENODEV;

    ret = i2c_transfer(sdev->adap, &msg, 1);
    if (ret != 1) {
        udelay(30);
        ret = i2c_transfer(sdev->adap, &msg, 1);
    }
    return (ret == 1) ? 0 : (ret < 0 ? ret : -EIO);
}

static int tps65132_read8(struct sy049_dev *sdev, u8 reg, u8 *val)
{
    u8 out = reg;
    u8 in = 0;
    struct i2c_msg msgs[2] = {
        { .addr = TPS65132_I2C_ADDR, .flags = 0,        .len = 1, .buf = &out },
        { .addr = TPS65132_I2C_ADDR, .flags = I2C_M_RD, .len = 1, .buf = &in  },
    };
    int ret;

    if (!sdev->adap)
        return -ENODEV;

    ret = i2c_transfer(sdev->adap, msgs, 2);
    if (ret != 2) {
        udelay(30);
        ret = i2c_transfer(sdev->adap, msgs, 2);
    }
    if (ret != 2)
        return (ret < 0) ? ret : -EIO;
    *val = in;
    return 0;
}

static void tps65132_probe_regs(struct sy049_dev *sdev)
{
    int i, ret;
    bool ok = true;

    for (i = 0; i < 4; i++) {
        ret = tps65132_read8(sdev, (u8)i, &sdev->tps65132_regs[i]);
        if (ret < 0) {
            ok = false;
            sdev->tps65132_regs[i] = 0;
            sdev->last_i2c_err = ret;
            break;
        }
    }
    sdev->tps65132_ack = ok;
}

static int sy049_write16(struct sy049_dev *sdev, u16 reg, u16 val)
{
    u8 buf[4] = {
        (u8)(reg >> 8), (u8)(reg & 0xFF),
        (u8)(val >> 8), (u8)(val & 0xFF),
    };
    struct i2c_msg msg = {
        .addr  = SY049_I2C_ADDR,
        .flags = 0,
        .len   = 4,
        .buf   = buf,
    };
    int ret;

    if (!sdev->adap)
        return -ENODEV;

    ret = i2c_transfer(sdev->adap, &msg, 1);
    if (ret != 1) {
        udelay(30);
        ret = i2c_transfer(sdev->adap, &msg, 1);
    }
    if (ret != 1) {
        int err = (ret < 0) ? ret : -EIO;
        sdev->last_i2c_err = err;
        return err;
    }
    return 0;
}

static int sy049_read16(struct sy049_dev *sdev, u16 reg, u16 *val)
{
    u8 out[2] = { (u8)(reg >> 8), (u8)(reg & 0xFF) };
    u8 in[2] = { 0, 0 };
    struct i2c_msg msgs[2] = {
        { .addr = SY049_I2C_ADDR, .flags = 0,        .len = 2, .buf = out },
        { .addr = SY049_I2C_ADDR, .flags = I2C_M_RD, .len = 2, .buf = in  },
    };
    int ret;

    if (!sdev->adap)
        return -ENODEV;

    ret = i2c_transfer(sdev->adap, msgs, 2);
    if (ret != 2) {
        udelay(30);
        ret = i2c_transfer(sdev->adap, msgs, 2);
    }
    if (ret != 2) {
        int err = (ret < 0) ? ret : -EIO;
        sdev->last_i2c_err = err;
        return err;
    }
    *val = ((u16)in[0] << 8) | in[1];
    return 0;
}

static void sy049_select_page(struct sy049_dev *sdev, u16 page)
{
    sy049_write16(sdev, 0xF000, 0x00AA);
    sy049_write16(sdev, 0xF001, page);
    udelay(100);
}

static void sy049_select_page11(struct sy049_dev *sdev)
{
    sy049_select_page(sdev, 0x0011);
}

static u16 sy049_mirror_flip_to_r3600(u32 mode)
{
    switch (mode) {
    case 1:  return 0x0002;
    case 2:  return 0x0001;
    case 3:  return 0x0003;
    default: return 0x0000;
    }
}

static void sy049_write_mirror_flip_regs(struct sy049_dev *sdev, u32 mode)
{
    static const u8 c4_fwd[6] = { 0x31, 0x42, 0x56, 0x12, 0x53, 0x64 };
    static const u8 c4_rev[6] = { 0x12, 0x53, 0x64, 0x31, 0x42, 0x56 };
    const u8 *seq;
    u16 r3600 = sy049_mirror_flip_to_r3600(mode);
    u16 c101, b001;
    int i;

    switch (mode) {
    case 0:
    case 1:
        c101 = 0x0022;
        b001 = 0x0054;
        seq = c4_fwd;
        break;
    case 2:
    default:
        c101 = 0x00A2;
        b001 = 0x0055;
        seq = c4_rev;
        break;
    }

    sy049_write16(sdev, 0x3600, r3600);
    sy049_select_page(sdev, 0x0013);
    sy049_write16(sdev, 0xC101, c101);
    for (i = 0; i < 6; i++)
        sy049_write16(sdev, (u16)(0xC400 + i), seq[i]);

    sy049_select_page(sdev, 0x0016);
    for (i = 0; i < 6; i++)
        sy049_write16(sdev, (u16)(0xB600 + i), seq[i]);
    sy049_write16(sdev, 0xB000, 0x0000);
    sy049_write16(sdev, 0xB001, b001);

    sy049_select_page11(sdev);
}

static void sy049_write_colortemp_regs(struct sy049_dev *sdev, u32 ct)
{
    sy049_select_page(sdev, 0x0015);
    if (ct == 5000) {
        sy049_write16(sdev, 0xB900, 0x0000);
        sy049_write16(sdev, 0xB901, 0x0031);
        sy049_write16(sdev, 0xB902, 0x00FF);
        sy049_write16(sdev, 0xB903, 0x00D9);
        sy049_write16(sdev, 0xB904, 0x00C0);
    } else if (ct == 6500) {
        sy049_write16(sdev, 0xB900, 0x0010);
        sy049_write16(sdev, 0xB901, 0x0031);
        sy049_write16(sdev, 0xB905, 0x00FF);
        sy049_write16(sdev, 0xB906, 0x00FF);
        sy049_write16(sdev, 0xB907, 0x00FF);
    } else {
        sy049_write16(sdev, 0xB900, 0x0020);
        sy049_write16(sdev, 0xB901, 0x0031);
        sy049_write16(sdev, 0xB908, 0x00DD);
        sy049_write16(sdev, 0xB909, 0x00CD);
        sy049_write16(sdev, 0xB90A, 0x00FF);
    }
    sy049_select_page11(sdev);
}

static int sy049_write_brightness_regs(struct sy049_dev *sdev, u16 val)
{
    u16 em_wd = (val == 0) ? 5U : val;
    u16 hi = (em_wd >> 8) & 0x03U;
    u16 lo = em_wd & 0xFFU;
    int ret;

    if (!sy049_in_softstart_window(sdev)) {
        u16 dbv = (val > 0x01FFU) ? 0x01FFU : val;

        sy049_write16(sdev, 0x5100, dbv & 0xFFU);
        sy049_write16(sdev, 0x5101, (dbv >> 8) & 0x01U);
        sy049_select_page11(sdev);
    }

    ret = sy049_write16(sdev, 0xC200, hi);
    if (ret < 0)
        return ret;
    ret = sy049_write16(sdev, 0xC201, lo);
    if (ret < 0)
        return ret;
    sy049_write16(sdev, 0xC202, hi);
    sy049_write16(sdev, 0xC203, lo);
    sy049_write16(sdev, 0xC204, hi);
    sy049_write16(sdev, 0xC205, lo);
    sy049_write16(sdev, 0xC206, hi);
    sy049_write16(sdev, 0xC207, lo);
    return sy049_write16(sdev, 0xC208, 0x0082);
}

static int sy049_write_panel_table(struct sy049_dev *sdev,
                                   const struct sy049_mode_cfg *mc)
{
    static const u8 f9_curve[13] = {
        0x5E, 0x62, 0x66, 0x6A, 0x6F, 0x73, 0x77,
        0x7B, 0x7F, 0x84, 0x88, 0x8C, 0x90
    };
    u16 dbv = (sdev->brightness > 0x01FFU) ? 0x01FFU : sdev->brightness;
    u16 em_wd = (sdev->brightness == 0) ? 5U : sdev->brightness;
    u16 em_hi = (em_wd >> 8) & 0x03U;
    u16 em_lo = em_wd & 0xFFU;
    u16 r8106_val = (scaler_r8106 && mc->scactrl != 0) ? 0x0001 : mc->reg_81[6];
    u16 f22f_val = mc->f22f;
    int i;

    /* Page 0: DBV Brightness & Scaler geometry */
    sy049_write16(sdev, 0x5300, 0x0029);
    sy049_write16(sdev, 0x5100, dbv & 0xFFU);
    sy049_write16(sdev, 0x5101, (dbv >> 8) & 0x01U);

    for (i = 0; i < 6; i++)
        sy049_write16(sdev, (u16)(0x8000 + i), mc->reg_80[i]);

    /* Page 0: Input Porch (0x8100..0x8106) & Free-Run Porch (0x8200..0x8206=0) */
    for (i = 0; i < 6; i++)
        sy049_write16(sdev, (u16)(0x8100 + i), mc->reg_81[i]);
    sy049_write16(sdev, 0x8106, r8106_val);

    for (i = 0; i < 6; i++)
        sy049_write16(sdev, (u16)(0x8200 + i), mc->reg_81[i]);
    sy049_write16(sdev, 0x8206, 0x0000); /* Free-run white strictly OFF */

    /* Page 0: TE, Gamma, SCACTRL (0x6900), 2-Lane MIPI IFCONF (0x6B00=0x0002), CASET */
    sy049_write16(sdev, 0x3500, 0x0000);
    sy049_write16(sdev, 0x2600, 0x0020);
    sy049_write16(sdev, 0x6900, mc->scactrl);
    sy049_write16(sdev, 0x6B00, 0x0002); /* 2-Lane MIPI-DSI */
    sy049_write16(sdev, 0x2A00, (u16)((mc->col_offset_2a >> 8) & 0xFFU));
    sy049_write16(sdev, 0x2A01, (u16)(mc->col_offset_2a & 0xFFU));

    /* Page 11 (F0=AA11): Emission muted (C000=0) + EM_WD duty cycle */
    sy049_select_page11(sdev);
    sy049_write16(sdev, 0xC000, 0x0000);
    sy049_write16(sdev, 0xC200, em_hi);
    sy049_write16(sdev, 0xC201, em_lo);
    sy049_write16(sdev, 0xC202, em_hi);
    sy049_write16(sdev, 0xC203, em_lo);
    sy049_write16(sdev, 0xC204, em_hi);
    sy049_write16(sdev, 0xC205, em_lo);
    sy049_write16(sdev, 0xC206, em_hi);
    sy049_write16(sdev, 0xC207, em_lo);
    sy049_write16(sdev, 0xC208, 0x0082);

    /* Page 12 (F0=AA12): Temp sensor bias & internal osc line divider */
    sy049_select_page(sdev, 0x0012);
    sy049_write16(sdev, 0xBF00, 0x0037);
    sy049_write16(sdev, 0xBF01, 0x00A9);
    for (i = 0; i < 7; i++)
        sy049_write16(sdev, (u16)(0xC200 + i), mc->p12_c2[i]);

    /* Page 13 (F0=AA13): GIP scan phase */
    sy049_select_page(sdev, 0x0013);
    sy049_write16(sdev, 0xC100, 0x0094);
    sy049_write16(sdev, 0xC101, 0x0022);

    /* Bank FF=5A80: F22F line-width mode select */
    sy049_write16(sdev, 0xFF00, 0x005A);
    sy049_write16(sdev, 0xFF01, 0x0080);
    udelay(100);
    sy049_write16(sdev, 0xF22F, f22f_val);

    /* Bank FF=5A81: Analog bias & temp curve */
    sy049_write16(sdev, 0xFF00, 0x005A);
    sy049_write16(sdev, 0xFF01, 0x0081);
    udelay(100);
    sy049_write16(sdev, 0xF205, 0x0022);
    sy049_write16(sdev, 0xF20A, 0x0000);
    for (i = 0; i < 13; i++)
        sy049_write16(sdev, (u16)(0xF917 + i), f9_curve[i]);

    /* Orientation (default rot180=3) & color temperature (default 6500K) */
    sy049_write_mirror_flip_regs(sdev, sdev->mirror_flip);
    sy049_write_colortemp_regs(sdev, sdev->colortemp);

    /*
     * Pre-select Page 11 + C000=0x0000 BEFORE SLPOUT (0x1100) so zero 0xF001
     * page switches occur during the 1600 ms soft-start window.
     */
    sy049_select_page11(sdev);
    sy049_write16(sdev, 0xC000, 0x0000);
    return 0;
}

static void sy049_unmute_locked(struct sy049_dev *sdev)
{
    if (!sdev->panel_online || sdev->emission_unmuted)
        return;
    if (!sy049_in_softstart_window(sdev))
        sy049_select_page11(sdev);
    sy049_write16(sdev, 0xC000, 0x00FF);
    WRITE_ONCE(sdev->emission_unmuted, true);
    if (!sdev->colorbar)
        sdev->boot_rendezvous = false;
    pr_info("sy049: emission unmuted (P11:0xC000=0x00FF, mode=%s, pan=%d)\n",
            sdev->mode->name, sdev->first_pan_done ? 1 : 0);
}

static void sy049_cancel_boot_bringup(struct sy049_dev *sdev)
{
    bool wait_kthread = false;

    if (!sdev)
        return;

    mutex_lock(&sdev->lock);
    if (sdev->boot_thread_started) {
        WRITE_ONCE(sdev->boot_abort, true);
        sdev->boot_rendezvous = false;
        sdev->bringup_seq++;
        wake_up_all(&sdev->boot_wq);
        wait_kthread = true;
    }
    mutex_unlock(&sdev->lock);

    if (wait_kthread)
        wait_for_completion(&sdev->boot_done);
}

static int sy049_power_on(struct lcdc *lcdc)
{
    struct sy049_dev *sdev = g_sy049;
    int r0, r1;

    (void)lcdc;
    if (!sdev)
        return 0;

    mutex_lock(&sdev->lock);

    sdev->bringup_seq++;
    sdev->last_slpout_jiffies = 0;
    sdev->curtain_done = false;
    sdev->first_pan_jiffies = 0;
    WRITE_ONCE(sdev->first_pan_done, false);
    WRITE_ONCE(sdev->emission_unmuted, false);
    WRITE_ONCE(sdev->frame_presented, false);

    r0 = tps65132_write8(sdev, 0x00, 0x0E); /* VPOS = +5.4V */
    r1 = tps65132_write8(sdev, 0x01, 0x0E); /* VNEG = -5.4V */
    if (r0 == 0 && r1 == 0) {
        tps65132_probe_regs(sdev);
    } else {
        sdev->tps65132_ack = false;
        sdev->last_i2c_err = (r0 < 0) ? r0 : r1;
        pr_warn("sy049: TPS65132 (0x3E) write failed (r0=%d, r1=%d)\n", r0, r1);
    }

    msleep(10);

    gpio_set_value_cansleep(SY049_RST_GPIO, 0);
    msleep(20);
    gpio_set_value_cansleep(SY049_RST_GPIO, 1);
    msleep(60);

    mutex_unlock(&sdev->lock);
    return 0;
}

static void sy049_lcd_init(void)
{
    struct sy049_dev *sdev = g_sy049;
    const struct sy049_mode_cfg *mc;
    int ret;

    if (!sdev)
        return;

    mutex_lock(&sdev->lock);
    mc = sdev->mode;

    ret = sy049_write16(sdev, 0x0300, 0x0000);
    if (ret < 0) {
        sdev->sy049_ack = false;
        WRITE_ONCE(sdev->panel_online, false);
        sdev->last_i2c_err = ret;
        sdev->state = PANEL_STATE_OFFLINE;
        pr_warn("sy049: 0x4E NACK on I2C1 during lcd_init (err=%d, tps65132_ack=%d [%02x %02x %02x %02x]); skipping curtain delays\n",
                ret, sdev->tps65132_ack ? 1 : 0,
                sdev->tps65132_regs[0], sdev->tps65132_regs[1],
                sdev->tps65132_regs[2], sdev->tps65132_regs[3]);
        mutex_unlock(&sdev->lock);
        return;
    }

    sdev->sy049_ack = true;
    WRITE_ONCE(sdev->panel_online, true);
    sdev->last_i2c_err = 0;

    msleep(20);
    sy049_write_panel_table(sdev, mc);
    msleep(20);

    ret = sy049_write16(sdev, 0x1100, 0x0000); /* SLPOUT */
    if (ret < 0) {
        sdev->sy049_ack = false;
        WRITE_ONCE(sdev->panel_online, false);
        sdev->last_i2c_err = ret;
        sdev->state = PANEL_STATE_OFFLINE;
        pr_warn("sy049: SLPOUT (0x1100) failed on 0x4E: %d\n", ret);
        mutex_unlock(&sdev->lock);
        return;
    }

    sdev->last_slpout_jiffies = jiffies ? jiffies : 1UL;
    pr_info("sy049: SLPOUT issued for mode '%s' (%ux%u@%uHz, byte_clock=%u kHz); starting HS DPI video < 1 ms\n",
            mc->name, mc->width, mc->height, mc->fps, mc->byte_clock_khz);

    mutex_unlock(&sdev->lock);
}

static void sy049_post_dsi_enable(void)
{
    struct sy049_dev *sdev = g_sy049;
    unsigned int seq;

    if (!sdev)
        return;

    mutex_lock(&sdev->lock);
    if (!sdev->panel_online) {
        mutex_unlock(&sdev->lock);
        return;
    }
    seq = sdev->bringup_seq;
    sdev->boot_rendezvous = false;
    mutex_unlock(&sdev->lock);

    /* Continuous HS DPI video (VPG_EN=0) is already running < 1 ms after SLPOUT */
    msleep(120);

    mutex_lock(&sdev->lock);
    if (!sdev->panel_online || sdev->bringup_seq != seq) {
        mutex_unlock(&sdev->lock);
        return;
    }
    sy049_write16(sdev, 0x2900, 0x0000); /* DISPON (Page 0, preserves P11 selection) */
    mutex_unlock(&sdev->lock);

    msleep(380); /* 19 VSyncs dark curtain for DFLL lock, zero 0xF001 page switches */

    mutex_lock(&sdev->lock);
    if (!sdev->panel_online || sdev->bringup_seq != seq) {
        mutex_unlock(&sdev->lock);
        return;
    }
    sdev->curtain_done = true;
    sdev->state = PANEL_STATE_ACTIVE;
    sy049_unmute_locked(sdev);
    mutex_unlock(&sdev->lock);
}

static void sy049_post_first_frame(void)
{
    struct sy049_dev *sdev = g_sy049;
    unsigned int seq;
    bool do_unmute_here = false;

    if (!sdev)
        return;

    WRITE_ONCE(sdev->frame_presented, true);
    if (READ_ONCE(sdev->emission_unmuted) || !READ_ONCE(sdev->panel_online))
        return;

    mutex_lock(&sdev->lock);
    sdev->frame_presented = true;
    if (!sdev->first_pan_done) {
        sdev->first_pan_jiffies = jiffies ? jiffies : 1UL;
        WRITE_ONCE(sdev->first_pan_done, true);
        wake_up_all(&sdev->boot_wq);
    }
    seq = sdev->bringup_seq;
    if (sdev->panel_online && sdev->curtain_done &&
        sdev->state == PANEL_STATE_ACTIVE && !sdev->emission_unmuted) {
        do_unmute_here = true;
    }
    mutex_unlock(&sdev->lock);

    if (!do_unmute_here)
        return;

    /* Wait 2 VSyncs (40 ms @ 50Hz) so SY049 scaler & row scan latch the panned frame */
    msleep(SY049_PAN_SETTLE_MS);

    mutex_lock(&sdev->lock);
    if (sdev->panel_online && sdev->bringup_seq == seq &&
        sdev->curtain_done && sdev->state == PANEL_STATE_ACTIVE &&
        !sdev->emission_unmuted) {
        sy049_unmute_locked(sdev);
        wake_up_all(&sdev->boot_wq);
    }
    mutex_unlock(&sdev->lock);
}

static int sy049_power_off(struct lcdc *lcdc)
{
    struct sy049_dev *sdev = g_sy049;

    (void)lcdc;
    if (!sdev)
        return 0;

    mutex_lock(&sdev->lock);
    WRITE_ONCE(sdev->boot_abort, true);
    sdev->boot_rendezvous = false;
    sdev->bringup_seq++;
    wake_up_all(&sdev->boot_wq);

    if (sdev->panel_online &&
        (sdev->state == PANEL_STATE_ACTIVE || sdev->last_slpout_jiffies != 0)) {
        if (!sy049_in_softstart_window(sdev))
            sy049_select_page11(sdev);
        sy049_write16(sdev, 0xC000, 0x0000);
        msleep(10);
        sy049_write16(sdev, 0x2800, 0x0000); /* DISPOFF */
        msleep(20);
        sy049_write16(sdev, 0x1000, 0x0000); /* SLPIN */
        msleep(60);
    }

    gpio_set_value_cansleep(SY049_RST_GPIO, 0);
    sdev->last_slpout_jiffies = 0;
    sdev->curtain_done = false;
    sdev->first_pan_jiffies = 0;
    WRITE_ONCE(sdev->first_pan_done, false);
    WRITE_ONCE(sdev->emission_unmuted, false);
    WRITE_ONCE(sdev->frame_presented, false);
    sdev->state = PANEL_STATE_OFF;
    mutex_unlock(&sdev->lock);
    return 0;
}

static const struct sy049_mode_cfg *sy049_find_mode(const char *name)
{
    char clean[32];
    size_t len;
    int i;

    if (!name)
        return NULL;

    strscpy(clean, name, sizeof(clean));
    len = strlen(clean);
    while (len > 0 && isspace(clean[len - 1]))
        clean[--len] = '\0';

    for (i = 0; i < ARRAY_SIZE(g_sy049_modes); i++) {
        if (sysfs_streq(clean, g_sy049_modes[i].name) ||
            (g_sy049_modes[i].alias && sysfs_streq(clean, g_sy049_modes[i].alias)))
            return &g_sy049_modes[i];
    }
    return NULL;
}

static void sy049_fill_pdata(struct lcdc_data *pdata, const struct sy049_mode_cfg *mc)
{
    memset(pdata, 0, sizeof(*pdata));

    pdata->name         = mc->name;
    pdata->refresh      = mc->fps;
    pdata->xres         = mc->width;
    pdata->yres         = mc->height;
    pdata->pixclock     = mc->pclk_hz;
    pdata->hsync_len    = mc->hsa;
    pdata->left_margin  = mc->hbp;
    pdata->right_margin = mc->hfp;
    pdata->vsync_len    = mc->vsa;
    pdata->upper_margin = mc->vbp;
    pdata->lower_margin = mc->vfp;

    pdata->fb_fmt       = fb_fmt_ARGB8888;
    pdata->lcd_mode     = TFT_MIPI;
    pdata->out_format   = OUT_FORMAT_RGB888;

    pdata->mipi.num_of_lanes          = 2;
    pdata->mipi.virtual_channel       = 0;
    pdata->mipi.color_coding          = COLOR_CODE_24BIT;
    pdata->mipi.data_en_polarity      = AT_RISING_EDGE;
    pdata->mipi.byte_clock            = mc->byte_clock_khz;
    pdata->mipi.max_hs_to_lp_cycles   = 100;
    pdata->mipi.max_lp_to_hs_cycles   = 40;
    pdata->mipi.max_bta_cycles        = 4095;
    pdata->mipi.color_mode_polarity   = AT_RISING_EDGE;
    pdata->mipi.shut_down_polarity    = AT_RISING_EDGE;
    pdata->mipi.video_mode            = VIDEO_BURST_WITH_SYNC_PULSES;
    pdata->mipi.hsync_active_level    = AT_LOW_LEVEL;
    pdata->mipi.vsync_active_level    = AT_LOW_LEVEL;
    pdata->mipi.slcd_te_pin_mode      = TE_NOT_EANBLE;

    pdata->height           = 6;
    pdata->width            = 11;
    pdata->power_on         = sy049_power_on;
    pdata->power_off        = sy049_power_off;
    pdata->lcd_init         = sy049_lcd_init;
    pdata->post_dsi_enable  = sy049_post_dsi_enable;
    pdata->post_first_frame = sy049_post_first_frame;
    pdata->owner            = THIS_MODULE;
}

static int lcdc_reinit_lcd(struct lcdc_data *pdata, const struct sy049_mode_cfg *mc)
{
    struct sy049_dev *sdev = g_sy049;
    const struct sy049_mode_cfg *prev_mc;
    int ret;

    if (!sdev)
        return -ENODEV;

    prev_mc = sdev->mode;
    if (sdev->lcd_registered) {
        ret = jzfb_try_unregister_lcd(pdata);
        if (ret < 0)
            return ret;
        sdev->lcd_registered = false;
    }

    mutex_lock(&sdev->lock);
    sdev->mode = mc;
    sy049_fill_pdata(pdata, mc);
    mutex_unlock(&sdev->lock);

    ret = jzfb_register_lcd(pdata);
    if (ret < 0) {
        pr_err("sy049: jzfb_register_lcd failed for mode '%s' (ret=%d), restoring '%s'\n",
               mc->name, ret, prev_mc->name);
        mutex_lock(&sdev->lock);
        sdev->mode = prev_mc;
        sy049_fill_pdata(pdata, prev_mc);
        mutex_unlock(&sdev->lock);
        if (jzfb_register_lcd(pdata) == 0)
            sdev->lcd_registered = true;
        return ret;
    }

    sdev->lcd_registered = true;
    pr_info("sy049: registered LCD mode '%s' (%ux%u@%uHz, pclk=%u Hz, byte_clock=%u kHz)\n",
            mc->name, mc->width, mc->height, mc->fps, mc->pclk_hz, mc->byte_clock_khz);
    return 0;
}

/* ---------------- Sysfs Attributes (/sys/devices/platform/seeya049/) ---------------- */

static ssize_t mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct sy049_dev *sdev = g_sy049;
    ssize_t len;

    (void)dev;
    (void)attr;
    mutex_lock(&sdev->lock);
    len = scnprintf(buf, PAGE_SIZE, "%s\n", sdev->mode->name);
    mutex_unlock(&sdev->lock);
    return len;
}

static ssize_t mode_store(struct device *dev, struct device_attribute *attr,
                          const char *buf, size_t count)
{
    struct sy049_dev *sdev = g_sy049;
    const struct sy049_mode_cfg *mc = sy049_find_mode(buf);
    int ret;

    (void)dev;
    (void)attr;
    if (!mc)
        return -EINVAL;

    if (mc->experimental && !allow_experimental_modes) {
        pr_warn("sy049: rejecting mode '%s' (%ux%u@%uHz requires >1.0 Gbps/lane on 2-lane MIPI-DSI; set lcd_sy049wdm01.allow_experimental_modes=1 to override)\n",
                mc->name, mc->width, mc->height, mc->fps);
        return -ERANGE;
    }

    if (mutex_lock_interruptible(&sdev->api_lock))
        return -ERESTARTSYS;

    if (jzfb_get_open_count() != 0) {
        mutex_unlock(&sdev->api_lock);
        return -EBUSY;
    }

    sy049_cancel_boot_bringup(sdev);

    if (jzfb_get_open_count() != 0) {
        mutex_unlock(&sdev->api_lock);
        return -EBUSY;
    }

    ret = lcdc_reinit_lcd(&sy049_pdata, mc);
    mutex_unlock(&sdev->api_lock);
    return (ret < 0) ? ret : (ssize_t)count;
}

static ssize_t brightness_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct sy049_dev *sdev = g_sy049;
    ssize_t len;

    (void)dev;
    (void)attr;
    mutex_lock(&sdev->lock);
    len = scnprintf(buf, PAGE_SIZE, "%u\n", sdev->brightness);
    mutex_unlock(&sdev->lock);
    return len;
}

static ssize_t brightness_store(struct device *dev, struct device_attribute *attr,
                                const char *buf, size_t count)
{
    struct sy049_dev *sdev = g_sy049;
    unsigned long val;
    int ret = 0;

    (void)dev;
    (void)attr;
    if (kstrtoul(buf, 0, &val) || val > 1023UL)
        return -EINVAL;

    if (mutex_lock_interruptible(&sdev->lock))
        return -ERESTARTSYS;

    sdev->brightness = (u16)val;
    if (sdev->panel_online && sdev->state == PANEL_STATE_ACTIVE)
        ret = sy049_write_brightness_regs(sdev, sdev->brightness);

    mutex_unlock(&sdev->lock);
    return (ret < 0) ? ret : (ssize_t)count;
}

static ssize_t standby_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct sy049_dev *sdev = g_sy049;
    ssize_t len;

    (void)dev;
    (void)attr;
    mutex_lock(&sdev->lock);
    len = scnprintf(buf, PAGE_SIZE, "%d\n", (sdev->state == PANEL_STATE_STANDBY) ? 1 : 0);
    mutex_unlock(&sdev->lock);
    return len;
}

static ssize_t standby_store(struct device *dev, struct device_attribute *attr,
                             const char *buf, size_t count)
{
    struct sy049_dev *sdev = g_sy049;
    unsigned long val;
    int ret = 0;

    (void)dev;
    (void)attr;
    if (kstrtoul(buf, 0, &val) || val > 1UL)
        return -EINVAL;

    if (mutex_lock_interruptible(&sdev->api_lock))
        return -ERESTARTSYS;

    if (val == 1UL) {
        bool do_lp11 = false;

        sy049_cancel_boot_bringup(sdev);

        mutex_lock(&sdev->lock);
        if (sdev->state == PANEL_STATE_ACTIVE || sdev->last_slpout_jiffies != 0) {
            sdev->bringup_seq++;
            if (sdev->panel_online) {
                if (!sy049_in_softstart_window(sdev))
                    sy049_select_page11(sdev);
                sy049_write16(sdev, 0xC000, 0x0000);
                msleep(20);
                sy049_write16(sdev, 0x2800, 0x0000); /* DISPOFF */
                msleep(20);
                sy049_write16(sdev, 0x1000, 0x0000); /* SLPIN */
                msleep(60);
            }
            sdev->last_slpout_jiffies = 0;
            sdev->curtain_done = false;
            WRITE_ONCE(sdev->emission_unmuted, false);
            sdev->state = PANEL_STATE_STANDBY;
            do_lp11 = true;
        }
        mutex_unlock(&sdev->lock);

        if (do_lp11)
            jzfb_dsi_standby_enter();
    } else {
        bool was_standby = false;
        bool online = false;
        bool cb = false;
        unsigned int seq = 0;

        mutex_lock(&sdev->lock);
        if (sdev->state == PANEL_STATE_STANDBY) {
            was_standby = true;
            online = sdev->panel_online;
            cb = sdev->colorbar;
            seq = ++sdev->bringup_seq;
        }
        mutex_unlock(&sdev->lock);

        if (was_standby) {
            if (online) {
                jzfb_dsi_standby_enter();

                mutex_lock(&sdev->lock);
                sy049_write16(sdev, 0x8206, 0x0000);
                sy049_write_mirror_flip_regs(sdev, sdev->mirror_flip);
                sy049_write_colortemp_regs(sdev, sdev->colortemp);
                sy049_write_brightness_regs(sdev, sdev->brightness);
                sy049_select_page11(sdev);
                sy049_write16(sdev, 0xC000, 0x0000);
                msleep(20);
                ret = sy049_write16(sdev, 0x1100, 0x0000); /* SLPOUT */
                if (ret == 0)
                    sdev->last_slpout_jiffies = jiffies ? jiffies : 1UL;
                cb = sdev->colorbar;
                mutex_unlock(&sdev->lock);

                if (ret == 0) {
                    /* Resume HS video (VPG_EN=cb) + clean DPU restart < 1 ms after SLPOUT */
                    jzfb_dsi_standby_resume(cb);
                    msleep(120);

                    mutex_lock(&sdev->lock);
                    if (sdev->panel_online && sdev->bringup_seq == seq)
                        sy049_write16(sdev, 0x2900, 0x0000); /* DISPON */
                    mutex_unlock(&sdev->lock);

                    msleep(380);

                    mutex_lock(&sdev->lock);
                    if (sdev->panel_online && sdev->bringup_seq == seq) {
                        sdev->curtain_done = true;
                        sdev->state = PANEL_STATE_ACTIVE;
                        sy049_unmute_locked(sdev);
                    }
                    mutex_unlock(&sdev->lock);
                }
            } else {
                jzfb_dsi_standby_resume(cb);
                mutex_lock(&sdev->lock);
                sdev->state = PANEL_STATE_OFFLINE;
                mutex_unlock(&sdev->lock);
            }
        }
    }

    mutex_unlock(&sdev->api_lock);
    return (ret < 0) ? ret : (ssize_t)count;
}

static ssize_t mirror_flip_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct sy049_dev *sdev = g_sy049;
    ssize_t len;

    (void)dev;
    (void)attr;
    mutex_lock(&sdev->lock);
    len = scnprintf(buf, PAGE_SIZE, "%u\n", sdev->mirror_flip);
    mutex_unlock(&sdev->lock);
    return len;
}

static ssize_t mirror_flip_store(struct device *dev, struct device_attribute *attr,
                                 const char *buf, size_t count)
{
    struct sy049_dev *sdev = g_sy049;
    unsigned long val;

    (void)dev;
    (void)attr;
    if (kstrtoul(buf, 0, &val) || val > 3UL)
        return -EINVAL;

    if (mutex_lock_interruptible(&sdev->lock))
        return -ERESTARTSYS;

    sdev->mirror_flip = (u32)val;
    if (sdev->panel_online && sdev->state == PANEL_STATE_ACTIVE) {
        sy049_wait_softstart_clear(sdev);
        sy049_write_mirror_flip_regs(sdev, sdev->mirror_flip);
    }

    mutex_unlock(&sdev->lock);
    return (ssize_t)count;
}

static ssize_t colortemp_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct sy049_dev *sdev = g_sy049;
    ssize_t len;

    (void)dev;
    (void)attr;
    mutex_lock(&sdev->lock);
    len = scnprintf(buf, PAGE_SIZE, "%u\n", sdev->colortemp);
    mutex_unlock(&sdev->lock);
    return len;
}

static ssize_t colortemp_store(struct device *dev, struct device_attribute *attr,
                               const char *buf, size_t count)
{
    struct sy049_dev *sdev = g_sy049;
    unsigned long val;

    (void)dev;
    (void)attr;
    if (kstrtoul(buf, 0, &val))
        return -EINVAL;
    if (val != 5000UL && val != 6500UL && val != 8000UL)
        return -EINVAL;

    if (mutex_lock_interruptible(&sdev->lock))
        return -ERESTARTSYS;

    sdev->colortemp = (u32)val;
    if (sdev->panel_online && sdev->state == PANEL_STATE_ACTIVE) {
        sy049_wait_softstart_clear(sdev);
        sy049_write_colortemp_regs(sdev, sdev->colortemp);
    }

    mutex_unlock(&sdev->lock);
    return (ssize_t)count;
}

static ssize_t colorbar_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct sy049_dev *sdev = g_sy049;
    ssize_t len;

    (void)dev;
    (void)attr;
    mutex_lock(&sdev->lock);
    len = scnprintf(buf, PAGE_SIZE, "%d\n", sdev->colorbar ? 1 : 0);
    mutex_unlock(&sdev->lock);
    return len;
}

static ssize_t colorbar_store(struct device *dev, struct device_attribute *attr,
                              const char *buf, size_t count)
{
    struct sy049_dev *sdev = g_sy049;
    unsigned long val;
    bool cb;

    (void)dev;
    (void)attr;
    if (kstrtoul(buf, 0, &val) || val > 1UL)
        return -EINVAL;

    cb = (val == 1UL);

    if (mutex_lock_interruptible(&sdev->api_lock))
        return -ERESTARTSYS;

    /* Update DSI VPG outside sdev->lock to preserve jzfb.lock -> sdev->lock order */
    jzfb_set_vpg_keep(cb);

    mutex_lock(&sdev->lock);
    sdev->colorbar = cb;
    if (sdev->panel_online && sdev->state == PANEL_STATE_ACTIVE) {
        if (sdev->colorbar && !sdev->emission_unmuted) {
            sy049_unmute_locked(sdev);
        } else if (!sdev->colorbar && sdev->boot_rendezvous &&
                   !sdev->first_pan_done && sdev->emission_unmuted) {
            if (!sy049_in_softstart_window(sdev))
                sy049_select_page11(sdev);
            sy049_write16(sdev, 0xC000, 0x0000);
            WRITE_ONCE(sdev->emission_unmuted, false);
        }
    }
    mutex_unlock(&sdev->lock);

    mutex_unlock(&sdev->api_lock);
    return (ssize_t)count;
}

static ssize_t status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct sy049_dev *sdev = g_sy049;
    const struct sy049_mode_cfg *mc;
    u16 r0a00 = 0, r0500 = 0, r3600 = 0, r6600 = 0, r6800 = 0, rb608 = 0, rbf02 = 0;
    unsigned long live_pclk_hz;
    bool softstart;
    bool b608_read = false;
    ssize_t len = 0;

    (void)dev;
    (void)attr;
    if (mutex_lock_interruptible(&sdev->lock))
        return -ERESTARTSYS;

    mc = sdev->mode;
    tps65132_probe_regs(sdev);

    softstart = sy049_in_softstart_window(sdev);
    if (sdev->state != PANEL_STATE_OFF) {
        /* Read Page 0 telemetry BEFORE any 0xF001 page switch */
        if (sy049_read16(sdev, 0x0A00, &r0a00) == 0) {
            sdev->sy049_ack = true;
            WRITE_ONCE(sdev->panel_online, true);
            sy049_read16(sdev, 0x0500, &r0500);
            sy049_read16(sdev, 0x3600, &r3600);
            sy049_read16(sdev, 0x6600, &r6600);
            sy049_read16(sdev, 0x6800, &r6800);

            if (!softstart && sdev->state == PANEL_STATE_ACTIVE) {
                sy049_select_page(sdev, 0x0010);
                if (sy049_read16(sdev, 0xB608, &rb608) == 0)
                    b608_read = true;
                sy049_select_page(sdev, 0x0012);
                sy049_read16(sdev, 0xBF02, &rbf02);
                sy049_select_page11(sdev);
            }
        } else {
            sdev->sy049_ack = false;
            WRITE_ONCE(sdev->panel_online, false);
        }
    }

    if (sdev->state != PANEL_STATE_OFF && sdev->div_lcd_clk && !IS_ERR(sdev->div_lcd_clk))
        live_pclk_hz = clk_get_rate(sdev->div_lcd_clk);
    else
        live_pclk_hz = mc->pclk_hz;

    len += scnprintf(buf + len, PAGE_SIZE - len,
                     "state=%s\n"
                     "mode=%s\n"
                     "res=%ux%u@%u\n"
                     "scactrl=0x%04X\n"
                     "col_offset_2a=0x%04X\n"
                     "pclk_hz=%lu\n"
                     "byte_clock_khz=%u\n"
                     "brightness=%u\n"
                     "mirror_flip=%u\n"
                     "colortemp=%u\n"
                     "colorbar=%d\n"
                     "tps65132_ack=%d\n"
                     "tps65132_regs=0x%02X,0x%02X,0x%02X,0x%02X\n"
                     "sy049_ack=%d\n"
                     "last_i2c_err=%d\n"
                     "softstart_active=%d\n",
                     sy049_state_str(sdev->state),
                     mc->name,
                     mc->width, mc->height, mc->fps,
                     mc->scactrl,
                     mc->col_offset_2a,
                     live_pclk_hz,
                     mc->byte_clock_khz,
                     sdev->brightness,
                     sdev->mirror_flip,
                     sdev->colortemp,
                     sdev->colorbar ? 1 : 0,
                     sdev->tps65132_ack ? 1 : 0,
                     sdev->tps65132_regs[0], sdev->tps65132_regs[1],
                     sdev->tps65132_regs[2], sdev->tps65132_regs[3],
                     sdev->sy049_ack ? 1 : 0,
                     sdev->last_i2c_err,
                     softstart ? 1 : 0);

    if (sdev->sy049_ack && sdev->state != PANEL_STATE_OFF) {
        len += scnprintf(buf + len, PAGE_SIZE - len,
                         "P00_0A00=0x%04X\n"
                         "P00_0500=0x%04X\n"
                         "P00_3600=0x%04X\n"
                         "P00_6600=0x%04X\n"
                         "P00_6800=0x%04X\n",
                         r0a00, r0500, r3600, r6600, r6800);
        if (softstart) {
            len += scnprintf(buf + len, PAGE_SIZE - len,
                             "P10_B608=LOCKED_SOFTSTART\n");
        } else if (b608_read) {
            len += scnprintf(buf + len, PAGE_SIZE - len,
                             "P10_B608=0x%04X\n"
                             "P12_BF02=0x%04X\n",
                             rb608, rbf02);
        } else {
            len += scnprintf(buf + len, PAGE_SIZE - len,
                             "P10_B608=N/A\n");
        }
    }

    mutex_unlock(&sdev->lock);
    return len;
}

static DEVICE_ATTR_RW(mode);
static DEVICE_ATTR_RW(brightness);
static DEVICE_ATTR_RW(standby);
static DEVICE_ATTR_RW(mirror_flip);
static DEVICE_ATTR_RW(colortemp);
static DEVICE_ATTR_RW(colorbar);
static DEVICE_ATTR_RO(status);

static struct attribute *sy049_attrs[] = {
    &dev_attr_mode.attr,
    &dev_attr_brightness.attr,
    &dev_attr_standby.attr,
    &dev_attr_mirror_flip.attr,
    &dev_attr_colortemp.attr,
    &dev_attr_colorbar.attr,
    &dev_attr_status.attr,
    NULL,
};

static const struct attribute_group sy049_attr_group = {
    .attrs = sy049_attrs,
};

#ifndef MODULE
static bool sy049_cmdline_bootlogo_disabled(void)
{
    const char *p = saved_command_line;

    if (!p)
        return false;

    while ((p = strstr(p, "bootlogo=0")) != NULL) {
        bool start_ok = (p == saved_command_line) || isspace((unsigned char)p[-1]);
        char end_c = p[10];
        bool end_ok = (end_c == '\0') || isspace((unsigned char)end_c);

        if (start_ok && end_ok)
            return true;
        p += 10;
    }
    return false;
}

static int sy049_boot_bringup_fn(void *data)
{
    struct sy049_dev *sdev = data;
    unsigned int seq;
    int ret;

    ret = jzfb_boot_enable_fb(&sy049_pdata, 2);
    if (ret < 0)
        goto out_done;

    mutex_lock(&sdev->lock);
    if (sdev->boot_abort || !sdev->panel_online) {
        mutex_unlock(&sdev->lock);
        goto out_done;
    }
    seq = sdev->bringup_seq;
    mutex_unlock(&sdev->lock);

    /* 120 ms post-SLPOUT T6 delay (HS video with VPG_EN=0 & zeroed black frame 0 active) */
    wait_event_timeout(sdev->boot_wq, READ_ONCE(sdev->boot_abort),
                       msecs_to_jiffies(120));

    mutex_lock(&sdev->lock);
    if (sdev->boot_abort || !sdev->panel_online || sdev->bringup_seq != seq) {
        mutex_unlock(&sdev->lock);
        goto out_done;
    }
    sy049_write16(sdev, 0x2900, 0x0000); /* DISPON (Page 0, preserves P11 selection) */
    mutex_unlock(&sdev->lock);

    /* 380 ms (19 VSyncs) dark curtain overlapping mmc0 + rootfs mount + dsi_test */
    wait_event_timeout(sdev->boot_wq, READ_ONCE(sdev->boot_abort),
                       msecs_to_jiffies(380));

    mutex_lock(&sdev->lock);
    if (sdev->boot_abort || !sdev->panel_online || sdev->bringup_seq != seq) {
        mutex_unlock(&sdev->lock);
        goto out_done;
    }
    sdev->curtain_done = true;
    sdev->state = PANEL_STATE_ACTIVE;
    if (sdev->colorbar) {
        sy049_unmute_locked(sdev);
        mutex_unlock(&sdev->lock);
        goto out_done;
    }
    mutex_unlock(&sdev->lock);

    /*
     * Two-condition unmute rendezvous:
     * Wait until first_pan_done (set by FBIOPAN_DISPLAY -> sy049_post_first_frame)
     * or 1500 ms post-curtain fallback if userspace boot logo never pans.
     */
    wait_event_timeout(sdev->boot_wq,
                       READ_ONCE(sdev->boot_abort) ||
                       READ_ONCE(sdev->first_pan_done) ||
                       READ_ONCE(sdev->emission_unmuted),
                       msecs_to_jiffies(SY049_BOOT_FALLBACK_WAIT_MS));

    mutex_lock(&sdev->lock);
    if (sdev->boot_abort || !sdev->panel_online || sdev->bringup_seq != seq ||
        sdev->state != PANEL_STATE_ACTIVE || sdev->emission_unmuted) {
        mutex_unlock(&sdev->lock);
        goto out_done;
    }

    if (sdev->first_pan_done) {
        unsigned long target = sdev->first_pan_jiffies +
                               msecs_to_jiffies(SY049_PAN_SETTLE_MS);
        if (time_before(jiffies, target)) {
            unsigned long wait_j = target - jiffies;

            mutex_unlock(&sdev->lock);
            wait_event_timeout(sdev->boot_wq,
                               READ_ONCE(sdev->boot_abort) ||
                               READ_ONCE(sdev->emission_unmuted),
                               wait_j);
            mutex_lock(&sdev->lock);
            if (sdev->boot_abort || !sdev->panel_online ||
                sdev->bringup_seq != seq ||
                sdev->state != PANEL_STATE_ACTIVE ||
                sdev->emission_unmuted) {
                mutex_unlock(&sdev->lock);
                goto out_done;
            }
        }
    } else {
        pr_info("sy049: boot logo pan timeout (%u ms post-curtain), fallback unmuting\n",
                SY049_BOOT_FALLBACK_WAIT_MS);
    }

    sdev->boot_rendezvous = false;
    sy049_unmute_locked(sdev);
    mutex_unlock(&sdev->lock);

out_done:
    mutex_lock(&sdev->lock);
    sdev->boot_thread_started = false;
    sdev->boot_rendezvous = false;
    mutex_unlock(&sdev->lock);
    complete_all(&sdev->boot_done);
    return 0;
}
#endif

static int __init lcd_sy049wdm01_init(void)
{
    struct sy049_dev *sdev;
    const struct sy049_mode_cfg *mc;
    int ret;

    sdev = kzalloc(sizeof(*sdev), GFP_KERNEL);
    if (!sdev)
        return -ENOMEM;

    mutex_init(&sdev->api_lock);
    mutex_init(&sdev->lock);
    init_waitqueue_head(&sdev->boot_wq);
    init_completion(&sdev->boot_done);
    complete_all(&sdev->boot_done);

    mc = sy049_find_mode(default_mode);
    if (!mc) {
        pr_warn("sy049: unknown default_mode='%s', falling back to '960p50'\n",
                default_mode ? default_mode : "");
        mc = &g_sy049_modes[0];
    } else if (mc->experimental && !allow_experimental_modes) {
        pr_warn("sy049: default_mode='%s' exceeds 2-lane 1.0 Gbps/lane cap and allow_experimental_modes=0; falling back to '960p50'\n",
                mc->name);
        mc = &g_sy049_modes[0];
    }

    sdev->mode        = mc;
    sdev->state       = PANEL_STATE_OFF;
    sdev->brightness  = SY049_DEFAULT_BRIGHTNESS;
    sdev->mirror_flip = SY049_DEFAULT_MIRROR_FLIP;
    sdev->colortemp   = SY049_DEFAULT_COLORTEMP;
    sdev->colorbar    = false;

    sdev->adap = i2c_get_adapter(SY049_I2C_BUS_ID);
    if (!sdev->adap) {
        pr_warn("sy049: i2c_get_adapter(%d) not available; continuing in offline mode\n",
                SY049_I2C_BUS_ID);
        sdev->last_i2c_err = -ENODEV;
    } else {
        tps65132_probe_regs(sdev);
    }

    sdev->div_lcd_clk = clk_get(NULL, "div_lcd");
    if (IS_ERR(sdev->div_lcd_clk))
        sdev->div_lcd_clk = NULL;

    ret = gpio_request_one(SY049_RST_GPIO, GPIOF_OUT_INIT_LOW, "sy049_rst");
    if (ret < 0) {
        pr_err("sy049: failed to request GPIO_PE(22) (%d): %d\n", SY049_RST_GPIO, ret);
        goto err_clk;
    }

    g_sy049 = sdev;
    sy049_fill_pdata(&sy049_pdata, mc);

    ret = jzfb_register_lcd(&sy049_pdata);
    if (ret < 0) {
        pr_err("sy049: jzfb_register_lcd failed: %d\n", ret);
        goto err_gpio;
    }
    sdev->lcd_registered = true;

    sdev->pdev = platform_device_register_simple(SEEYA049_DRV_NAME, -1, NULL, 0);
    if (IS_ERR(sdev->pdev)) {
        ret = PTR_ERR(sdev->pdev);
        sdev->pdev = NULL;
        pr_err("sy049: platform_device_register_simple failed: %d\n", ret);
        goto err_unreg_lcd;
    }

    ret = sysfs_create_group(&sdev->pdev->dev.kobj, &sy049_attr_group);
    if (ret) {
        pr_err("sy049: sysfs_create_group failed: %d\n", ret);
        goto err_pdev;
    }

    pr_info("sy049: SeeYA 0.49\" OLED driver ready (mode=%s %ux%u@%uHz, tps65132_ack=%d)\n",
            mc->name, mc->width, mc->height, mc->fps, sdev->tps65132_ack ? 1 : 0);

#ifndef MODULE
    if (early_boot && sdev->adap && sdev->tps65132_ack &&
        !sy049_cmdline_bootlogo_disabled()) {
        struct task_struct *tsk;

        reinit_completion(&sdev->boot_done);
        sdev->boot_abort = false;
        sdev->boot_rendezvous = true;
        sdev->boot_thread_started = true;

        tsk = kthread_run(sy049_boot_bringup_fn, sdev, "sy049_boot");
        if (IS_ERR(tsk)) {
            pr_warn("sy049: failed to start async boot bringup kthread (%ld)\n",
                    PTR_ERR(tsk));
            mutex_lock(&sdev->lock);
            sdev->boot_thread_started = false;
            sdev->boot_rendezvous = false;
            mutex_unlock(&sdev->lock);
            complete_all(&sdev->boot_done);
        }
    }
#endif

    return 0;

err_pdev:
    platform_device_unregister(sdev->pdev);
err_unreg_lcd:
    jzfb_try_unregister_lcd(&sy049_pdata);
    sdev->lcd_registered = false;
err_gpio:
    g_sy049 = NULL;
    gpio_free(SY049_RST_GPIO);
err_clk:
    if (sdev->div_lcd_clk)
        clk_put(sdev->div_lcd_clk);
    if (sdev->adap)
        i2c_put_adapter(sdev->adap);
    kfree(sdev);
    return ret;
}

static void __exit lcd_sy049wdm01_exit(void)
{
    struct sy049_dev *sdev = g_sy049;

    if (!sdev)
        return;

    sy049_cancel_boot_bringup(sdev);

    if (sdev->pdev) {
        sysfs_remove_group(&sdev->pdev->dev.kobj, &sy049_attr_group);
        platform_device_unregister(sdev->pdev);
        sdev->pdev = NULL;
    }

    jzfb_set_vpg_keep(false);

    if (sdev->lcd_registered) {
        jzfb_try_unregister_lcd(&sy049_pdata);
        sdev->lcd_registered = false;
    }

    gpio_set_value_cansleep(SY049_RST_GPIO, 0);
    gpio_free(SY049_RST_GPIO);

    if (sdev->div_lcd_clk)
        clk_put(sdev->div_lcd_clk);
    if (sdev->adap)
        i2c_put_adapter(sdev->adap);

    g_sy049 = NULL;
    kfree(sdev);
}

#ifdef MODULE
module_init(lcd_sy049wdm01_init);
#else
fs_initcall_sync(lcd_sy049wdm01_init);
#endif
module_exit(lcd_sy049wdm01_exit);

MODULE_DESCRIPTION("SeeYA 0.49-inch MIPI-DSI Micro-OLED (SY049WDM01) + TPS65132 Driver for X2000H");
MODULE_AUTHOR("Dandelion");
MODULE_LICENSE("GPL v2");
