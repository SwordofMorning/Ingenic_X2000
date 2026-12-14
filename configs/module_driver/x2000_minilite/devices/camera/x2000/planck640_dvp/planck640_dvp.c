// SPDX-License-Identifier: GPL-2.0
/*
 * Free-running 8-bit DVP sensor sub-driver for Planck640 IR Camera Core (FPGA)
 * on Ingenic X2000H Mini-Lite (A-PCB-MB-TSIN01).
 *
 * Hardware & Protocol (DVP输出协议.pdf + A-PCB-MB-TSIN01.pdf CON4):
 *   - 1.8V Port A low 8-bit parallel DVP: PA00..PA07 (D[0:7]), PA12 (LS/HREF,
 *     active high), PA13 (FS/VSYNC, active high), PA14 (27 MHz PCLK from FPGA).
 *   - Self-clocked & always powered (VCC_5V_IR strapped ON, MCLK disconnected).
 *   - Default 640x516 active frame: top 4 parameter rows (rows 0..3) + 512
 *     active IR video rows (rows 4..515); wire byte order UYVY (U0,Y0,V0,Y1).
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <camera/hal/camera_sensor.h>

#define PLANCK640_DEFAULT_NAME          "planck640_dvp"

static int cam_bus_num = 0;         /* 0: VIC0 (/dev/vic0), 2: CIM (/dev/cim) */
static int width = 640;             /* active horizontal pixels */
static int height = 516;            /* 4 param rows + 512 active video rows */
static int dma_mode = SENSOR_DATA_DMA_MODE_NV12; /* 3=YUV422 raw, 6=NV12, 7=NV21, 100=GREY */
static int yuv_order = -1;          /* -1=auto (2 for dma_mode=3; 0 for 6/7/100), 0..3=override */
static int pclk_edge = 0;           /* 0=POLARITY_SAMPLE_RISING, 1=POLARITY_SAMPLE_FALLING (CIM) */
static long isp_clk_rate = 300000000L;
static int fps = 25;
static char *sensor_name = PLANCK640_DEFAULT_NAME;

module_param(cam_bus_num, int, 0644);
MODULE_PARM_DESC(cam_bus_num, "Controller index: 0=VIC0 (/dev/vic0), 2=CIM (/dev/cim)");
module_param(width, int, 0644);
MODULE_PARM_DESC(width, "Active pixel width (default 640)");
module_param(height, int, 0644);
MODULE_PARM_DESC(height, "Active line height including parameter rows (default 516)");
module_param(dma_mode, int, 0644);
MODULE_PARM_DESC(dma_mode, "VIC0 DMA output mode: 3=YUV422 raw, 6=NV12, 7=NV21, 100=GREY");
module_param(yuv_order, int, 0644);
MODULE_PARM_DESC(yuv_order, "VIC0 YUV_DATA_ORDER: -1=auto, 0=2_1_4_3, 1=2_3_4_1, 2=1_2_3_4, 3=1_4_3_2");
module_param(pclk_edge, int, 0644);
MODULE_PARM_DESC(pclk_edge, "CIM PCLK sample edge: 0=rising (DE_PCLK=1), 1=falling (DE_PCLK=0)");
module_param(isp_clk_rate, long, 0644);
MODULE_PARM_DESC(isp_clk_rate, "VIC ISP core clock rate in Hz (default 300000000)");
module_param(fps, int, 0644);
MODULE_PARM_DESC(fps, "Nominal frame rate (default 25)");
module_param(sensor_name, charp, 0644);
MODULE_PARM_DESC(sensor_name, "Sensor device name");

static struct sensor_attr planck640_sensor_attr;

static int planck640_power_on(void)
{
    return 0;
}

static void planck640_power_off(void)
{
}

static int planck640_stream_on(void)
{
    return 0;
}

static void planck640_stream_off(void)
{
}

static int planck640_get_fps(void)
{
    return (fps > 0) ? fps : 25;
}

static int __init planck640_dvp_init(void)
{
    yuv_data_order resolved_yuv_order;
    dvp_sample_polarity resolved_pclk_pol;
    int nom_fps;
    int ret;

    if (cam_bus_num != 0 && cam_bus_num != 2) {
        pr_err("planck640_dvp: invalid cam_bus_num=%d (only 0=VIC0 or 2=CIM support DVP)\n",
               cam_bus_num);
        return -EINVAL;
    }

    if (width < 64 || width > 2046 || (width % 8) != 0 ||
        height < 64 || height > 2046) {
        pr_err("planck640_dvp: invalid geometry %dx%d (must be 64..2046, width 8-aligned)\n",
               width, height);
        return -EINVAL;
    }

    if (dma_mode != SENSOR_DATA_DMA_MODE_YUV422 &&
        dma_mode != SENSOR_DATA_DMA_MODE_NV12 &&
        dma_mode != SENSOR_DATA_DMA_MODE_NV21 &&
        dma_mode != SENSOR_DATA_DMA_MODE_GREY) {
        pr_err("planck640_dvp: unsupported dma_mode=%d (expected 3, 6, 7, or 100)\n",
               dma_mode);
        return -EINVAL;
    }

    if ((dma_mode == SENSOR_DATA_DMA_MODE_NV12 ||
         dma_mode == SENSOR_DATA_DMA_MODE_NV21) &&
        ((width % 16) != 0 || (height % 2) != 0)) {
        pr_err("planck640_dvp: NV12/NV21 requires 16-aligned width and even height (got %dx%d)\n",
               width, height);
        return -EINVAL;
    }

    if (yuv_order >= 0 && yuv_order <= 3) {
        resolved_yuv_order = (yuv_data_order)yuv_order;
    } else if (yuv_order == -1) {
        if (dma_mode == SENSOR_DATA_DMA_MODE_YUV422)
            resolved_yuv_order = order_1_2_3_4; /* 1:1 wire-order identity passthrough */
        else
            resolved_yuv_order = order_2_1_4_3; /* UYVY wire -> contiguous Y plane */
    } else {
        pr_err("planck640_dvp: invalid yuv_order=%d (expected -1 or 0..3)\n", yuv_order);
        return -EINVAL;
    }

    resolved_pclk_pol = (pclk_edge == 0) ?
        POLARITY_SAMPLE_RISING : POLARITY_SAMPLE_FALLING;
    nom_fps = planck640_get_fps();

    memset(&planck640_sensor_attr, 0, sizeof(planck640_sensor_attr));
    planck640_sensor_attr.device_name =
        (sensor_name && sensor_name[0]) ? sensor_name : PLANCK640_DEFAULT_NAME;
    planck640_sensor_attr.dma_mode = (sensor_data_dma_mode)dma_mode;
    planck640_sensor_attr.dbus_type = SENSOR_DATA_BUS_DVP;

    planck640_sensor_attr.dvp.data_fmt = DVP_YUV422; /* enum 3 -> VIC writes hw 6 (8-bit YUV422) */
    planck640_sensor_attr.dvp.gpio_mode = DVP_PA_LOW_8BIT;
    planck640_sensor_attr.dvp.timing_mode = DVP_HREF_MODE;
    planck640_sensor_attr.dvp.yuv_data_order = resolved_yuv_order;
    planck640_sensor_attr.dvp.pclk_polarity = resolved_pclk_pol;
    planck640_sensor_attr.dvp.hsync_polarity = POLARITY_HIGH_ACTIVE;
    planck640_sensor_attr.dvp.vsync_polarity = POLARITY_HIGH_ACTIVE;
    planck640_sensor_attr.dvp.img_scan_mode = DVP_IMG_SCAN_PROGRESS;

    planck640_sensor_attr.isp_clk_rate =
        (isp_clk_rate > 0) ? isp_clk_rate : 300000000L;

    planck640_sensor_attr.sensor_info.width = width;
    planck640_sensor_attr.sensor_info.height = height;
    /*
     * For CIM (cam_bus_num == 2), FRM_WRBK_FMT=YUV422 packs [V,Y1,U,Y0] (Y0 at
     * byte 0), so C_ORDER=Y0UY1V (SENSOR_PIXEL_FMT_YUYV8_2X8) yields 1:1 wire
     * byte passthrough without CIM swapping wire UYVY into DDR YUYV.
     */
    planck640_sensor_attr.sensor_info.fmt = (cam_bus_num == 2) ?
        SENSOR_PIXEL_FMT_YUYV8_2X8 : SENSOR_PIXEL_FMT_UYVY8_2X8;
    planck640_sensor_attr.sensor_info.fps = ((unsigned int)nom_fps << 16) | 1U;
    planck640_sensor_attr.sensor_info.total_width = 864;
    planck640_sensor_attr.sensor_info.total_height = 625;

    planck640_sensor_attr.ops.power_on = planck640_power_on;
    planck640_sensor_attr.ops.power_off = planck640_power_off;
    planck640_sensor_attr.ops.stream_on = planck640_stream_on;
    planck640_sensor_attr.ops.stream_off = planck640_stream_off;

    ret = dvp_init_select_gpio(&planck640_sensor_attr.dvp, DVP_PA_LOW_8BIT);
    if (ret) {
        pr_err("planck640_dvp: failed to mux Port A low 8-bit DVP pins (ret=%d)\n", ret);
        return ret;
    }

    ret = camera_register_sensor(cam_bus_num, &planck640_sensor_attr);
    if (ret) {
        pr_err("planck640_dvp: camera_register_sensor(bus=%d) failed (ret=%d)\n",
               cam_bus_num, ret);
        dvp_deinit_gpio();
        return ret;
    }

    pr_info("planck640_dvp: registered %s on %s (%dx%d, dma_mode=%d, yuv_order=%d, pclk_edge=%d)\n",
            planck640_sensor_attr.device_name,
            (cam_bus_num == 2) ? "CIM (/dev/cim)" : "VIC0 (/dev/vic0)",
            width, height, dma_mode, (int)resolved_yuv_order, pclk_edge);
    return 0;
}

static void __exit planck640_dvp_exit(void)
{
    camera_unregister_sensor(cam_bus_num, &planck640_sensor_attr);
    dvp_deinit_gpio();
    pr_info("planck640_dvp: unregistered from bus %d\n", cam_bus_num);
}

module_init(planck640_dvp_init);
module_exit(planck640_dvp_exit);

MODULE_DESCRIPTION("Ingenic X2000 Planck640 Free-Running 8-bit DVP IR Core Driver");
MODULE_LICENSE("GPL");
