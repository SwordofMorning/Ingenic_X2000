// SPDX-License-Identifier: GPL-2.0
/*
 * TI BQ25798 Dual-Input Buck-Boost Battery Charger Driver for Ingenic X2000 Mini-Lite
 *
 * Hardware topology on A-PCB-MB-TSIN01 + A-PCB-JK-THG-CNT_VA + A-PCB-JK-THG02-USB_VA:
 *   - I2C: i2c-gpio (PC10 SDA / PC11 SCL), slave address 0x6b
 *   - /CE: PC14 (active-low; physical LOW enables charging, physical HIGH disables)
 *   - /INT: PC12 (open-drain falling-edge IRQ)
 *   - SADC_AUX1 (Ball V1, ch 1): Internal 2S 16340 BAT_IN via 402k/100k divider
 *     (USB_VA CON7.8 -> CNT CON6.8 -> CNT CON1.63 <-> MB CON5.37 [37+63=100] -> ADC_CH1_IN)
 *   - SADC_AUX0 (Ball T3, ch 0): External 2S 18650 VBAT_OUT via 402k/100k divider
 *     (USB_VA CON7.9 -> CNT CON6.9 -> CNT CON1.61 <-> MB CON5.39 [39+61=100] -> ADC_CH0_IN)
 *   - PWM switching frequency forced to 750 kHz in SW (REG13 Bit 5 = 1 for L2=2.2uH,
 *     overriding USB_VA R26=6.04kOhm 1.5 MHz POR strap; RF-11)
 *
 * Copyright (C) 2020 Texas Instruments Incorporated - http://www.ti.com/
 */

#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/types.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/delay.h>
#include <linux/usb/phy.h>
#include <linux/device.h>
#include <linux/acpi.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/kthread.h>
#include <linux/workqueue.h>
#include <linux/timer.h>
#include <linux/poll.h>
#include <linux/fs.h>
#include <linux/platform_device.h>
#include <linux/io.h>
#include <linux/ctype.h>
#include <linux/math64.h>
#include <linux/pm.h>
#include <linux/spinlock.h>
#include <linux/of.h>
#include <linux/mfd/ingenic_adc.h>
#include "bq25798_charger.h"

#define DEVICE_NAME "charge_status"
#define BQ25798_PLAT_NAME "bq25798"
#define BQ25798_CLASS_NAME "power_manager"
#define MINI_2S_VSYSMIN_REG	0x12	/* 7000 mV */
#define MINI_2S_VREG_MSB	0x03
#define MINI_2S_VREG_LSB	0x48	/* 8400 mV */
#define MINI_2S_ICHG_MSB	0x00
#define MINI_2S_ICHG_LSB	0x2d	/* 450 mA */
#define MINI_2S_PRECHG_REG	0xc3	/* VBAT_LOWV=71.4%*VREG, IPRECHG=120mA */
/*
 * BQ25798 senses ITERM across internal 11mOhm BATFET (~-195mA analog offset on
 * board_xjt): 0x06 (240mA nominal) trips top-off at ~45mA actual IBAT_ADC,
 * followed by 15min Top-Off CV soak (REG0E=0x7D) down to ~20mA -> full (code=7).
 */
#define MINI_2S_TERM_REG	0x06
#define MINI_2S_RECHG_REG	0x63	/* CELL=2S, TRECHG=1024ms, VRECHG=200mV */
#define MINI_2S_TIMER_REG	0x7d	/* TOPOFF_TMR=15min + safety timers + TMR2X */
#define MINI_2S_CTRL1_REG	0xa8	/* VBUS_BACKUP=80%, VAC_OVP=12V, WD_RST=1, WD=Dis */
#define MINI_2S_VINDPM_USB_REG		0x2e	/* 4600 mV for 5V USB SDP (VAC1) */
#define MINI_2S_VINDPM_USB_WALL_REG	0x2d	/* 4500 mV for 5V wall adapter (VAC1) */
#define MINI_2S_VINDPM_EXT_REG		0x3c	/* 6000 mV (3.0V/cell) for Ext 2S 18650 (VAC2) */
#define MINI_2S_VINDPM_USB_MV		4600
#define MINI_2S_VINDPM_USB_WALL_MV	4500
#define MINI_2S_VINDPM_EXT_MV		6000
#define MINI_2S_IINDPM_USB_ENUM_MA	500
#define MINI_2S_IINDPM_USB_SDP_MA	1000
#define MINI_2S_IINDPM_USB_WALL_MA	1600
#define MINI_2S_IINDPM_EXT_MA		1300
#define MINI_UDC_FUNCTION_PATH		"/sys/class/udc/13500000.otg/function"
#define MINI_UDC_STATE_PATH		"/sys/class/udc/13500000.otg/state"
#define MINI_USB_PLUG_HOLD_MS		1500U
#define MINI_USB_WALL_DEBOUNCE_MS	5000U
#define MINI_UVP_PROBE_MS		1500U
#define BQ25798_NUM_WD_VAL	8

/*
 * Authoritative schematic SADC channel mapping & 402k/100k resistor divider:
 *   - Internal 2S 16340 (BAT_IN):  USB_VA CON7.8 -> CNT CON6.8 -> CNT CON1.63
 *                                  <-> MB CON5.37 (37+63=100) -> SADC_AUX1 (Ball V1, ch 1)
 *   - External 2S 18650 (VBAT_OUT): USB_VA CON7.9 -> CNT CON6.9 -> CNT CON1.61
 *                                  <-> MB CON5.39 (39+61=100) -> SADC_AUX0 (Ball T3, ch 0)
 */
#define BQ25798_DEFAULT_INT_ADC_CH	1U	/* SADC_AUX1 (V1): internal 2S 16340 BAT_IN */
#define BQ25798_DEFAULT_EXT_ADC_CH	0U	/* SADC_AUX0 (T3): external 2S 18650 VBAT_OUT */
#define BQ25798_DEFAULT_DIV_HIGH_KOHM	402U	/* A-PCB-JK-THG02-USB_VA 402k 1% */
#define BQ25798_DEFAULT_DIV_LOW_KOHM	100U	/* A-PCB-JK-THG02-USB_VA 100k 1% */

static int int_adc_ch = -1;
module_param(int_adc_ch, int, 0444);
MODULE_PARM_DESC(int_adc_ch,
	"Override X2000 SADC AUX channel (0..5) for internal 2S 16340 BAT_IN (-1=use DT/default 1)");

static int ext_adc_ch = -1;
module_param(ext_adc_ch, int, 0444);
MODULE_PARM_DESC(ext_adc_ch,
	"Override X2000 SADC AUX channel (0..5) for external 2S 18650 VBAT_OUT (-1=use DT/default 0)");

enum bq25798_power_mode {
	BQ_PWR_MODE_AUTO = 0,
	BQ_PWR_MODE_USB  = 1,
	BQ_PWR_MODE_EXT  = 2,
	BQ_PWR_MODE_INT  = 3,
};

enum bq25798_active_src {
	BQ_ACT_SRC_NONE = 0,
	BQ_ACT_SRC_USB  = 1,
	BQ_ACT_SRC_EXT  = 2,
	BQ_ACT_SRC_INT  = 3,
};

enum bq25798_cap_policy {
	BQ_CAP_PREFER_EXT = 0,
	BQ_CAP_ACTIVE     = 1,
	BQ_CAP_PREFER_INT = 2,
};

enum bq25798_disp_bat_src {
	BQ_DISP_BAT_NONE = 0,
	BQ_DISP_BAT_EXT  = 1,
	BQ_DISP_BAT_INT  = 2,
};

static struct bq25798_device *bq;
enum cg_status {
	not_charge_status,
	trickle_charge_status,
	pre_charge_status,
	fast_charge_status,
	taper_charge_status,
	unknow_charge_status,
	top_off_timer_active_chargingstatus,
	charge_termination_done_status
};

static int chrg_stat_1_prev = -1;
static int chrg_stat_1_now;
static wait_queue_head_t read_queue;
static DEFINE_SPINLOCK(charge_status_lock);
static int data_available;

struct bq25798_init_data {
	u32 ichg;	/* charge current		*/
	u32 ilim;	/* input current		*/
	u32 vreg;	/* regulation voltage		*/
	u32 iterm;	/* termination current		*/
	u32 iprechg;	/* precharge current		*/
	u32 vlim;	/* minimum system voltage limit */
	u32 max_ichg;
	u32 max_vreg;
};

struct bq25798_soc_engine {
	/* Internal 2S 16340 battery estimator (4-layer fusion + 5% steps) */
	u32 design_mah;
	int r_chg_mohm;
	int r_dis_mohm;
	int v_polar_mv;
	u32 vocv_ring[3];
	u8 vocv_ring_cnt;
	u8 vocv_ring_idx;
	u32 vocv_ema_mv;
	int soc_x100;
	u32 disp_soc;
	bool seeded;
	bool full_latched;
	unsigned long last_update_jiffies;
	unsigned long last_step_jiffies;
	unsigned long rest_start_jiffies;
	bool in_rest;

	/* Opportunistic online R_ESR calibration anchors */
	u32 rest_anchor_mv;
	unsigned long rest_anchor_jiffies;
	bool rest_anchor_valid;
	u32 last_dis_mv;
	int last_dis_ma;
	unsigned long last_dis_jiffies;
	u32 last_cc_mv;
	int last_cc_ma;
	unsigned long cc_start_jiffies;
	unsigned long last_cc_jiffies;
	int prev_ibat_ma;
	s64 coul_rem;

	/* External 2S 18650 battery estimator (decoupled profile + 5% steps) */
	int r_ext_mohm;
	u32 ext_vocv_ema_mv;
	int ext_soc_x100;
	u32 ext_disp_soc;
	bool ext_seeded;
	unsigned long ext_last_step_jiffies;
};

struct bq25798_state {
	bool online;
	bool vbat_present;
	bool ac1_present;
	bool ac2_present;
	bool int_bat_present;
	bool ext_bat_present;
	bool usb_present;
	u8 stat_0;
	u8 chrg_status;
	u8 chrg_type;
	u8 health;
	u8 chrg_fault;
	u8 vbus_status;
	u8 fault_0;
	u8 fault_1;
	u8 ctrl_0;
	u8 ctrl_1;
	u8 ctrl_2;
	u8 ctrl_3;
	u8 ctrl_4;
	u8 ctrl_5;
	u8 ntc_ctrl_1;
	u8 adc_ctrl;
	enum bq25798_active_src active_source;
	enum bq25798_disp_bat_src disp_src;
	u32 ichg_ma;
	u32 vindpm_mv;
	u32 iindpm_ma;
	u32 vbat_adc;
	u32 vbus_adc;
	int ibus_adc;
	int ibat_adc;
	u32 vbat_adc_mv;
	u32 vbus_adc_mv;
	u32 vsys_adc_mv;
	u32 vac1_adc_mv;
	u32 vac2_adc_mv;
	int ibus_adc_ma;
	int ibat_adc_ma;
	int tdie_decic;
	u32 lsadc_ch0_mv;
	u32 lsadc_ch1_mv;
	u32 lsadc_ch0_raw;
	u32 lsadc_ch1_raw;
	u32 sadc_aux0_mv;
	u32 sadc_aux1_mv;
	u32 sadc_aux0_raw;
	u32 sadc_aux1_raw;
	u32 int_bat_mv;
	u32 ext_bat_mv;
	u32 int_vocv_mv;
	u32 ext_vocv_mv;
	int int_soc_x100;
	int ext_soc_x100;
	u32 voltage_mv;
	u32 int_bat_capacity;
	u32 ext_bat_capacity;
	u32 capacity;
};

struct bq25798_device {
	struct i2c_client *client;
	struct device *dev;
	struct power_supply *charger;
	struct power_supply *battery;
	struct platform_device *pdev;
	struct class *pm_class;
	struct device *class_dev;
	struct mutex lock;

	/* X2000 SADC battery monitoring channels and resistor divider */
	u32 int_bat_adc_ch;
	u32 ext_bat_adc_ch;
	u32 adc_div_high_kohm;
	u32 adc_div_low_kohm;

	struct usb_phy *usb2_phy;
	struct usb_phy *usb3_phy;
	/* PC14: BQ25798 /CE (active-low: physical LOW enables charging) */
	struct gpio_desc *ce_gpio;
	struct gpio_desc *qon_gpio;
	struct gpio_desc *int_gpio;
	struct notifier_block usb2_nb;
	struct notifier_block usb3_nb;
	struct work_struct usb_work;
	struct delayed_work charge_policy_work;
	unsigned long usb_event;
	struct regmap *regmap;

	char model_name[I2C_NAME_SIZE];
	int device_id;

	enum bq25798_power_mode power_mode;
	enum bq25798_cap_policy cap_policy;
	bool user_charge_enable;
	bool user_ilim_override;
	bool ext_charge_int_en;
	bool int_bat_verified;
	bool empty_bay_latched;
	bool uvp_probe_active;
	bool uvp_probe_done_for_plug;
	bool hold_chg_off_once;
	bool prev_ext_pwr_present;
	bool prev_usb_present;
	bool usb_wall_mode;
	bool irq_masked;
	bool removing;
	bool suspended;
	bool safe_regs_verified;
	bool irq_requested;
	bool usb2_nb_registered;
	bool usb3_nb_registered;
	bool i2c_sysfs_created;
	u8 latched_fault_flag_0;
	unsigned long uvp_probe_start_jiffies;
	unsigned long chg_hold_until_jiffies;
	unsigned long usb_plug_jiffies;
	unsigned long usb_wall_cand_jiffies;
	unsigned int usb_wall_cand_polls;
	u32 charge_current_ma;
	u32 input_limit_ma;
	u32 last_written_iindpm_ma;

	struct bq25798_soc_engine soc;
	struct bq25798_init_data init_data;
	struct bq25798_state state;
	unsigned long state_jiffies;
	unsigned long last_irq_jiffies;
	unsigned long last_psy_notify_jiffies;
	bool state_valid;
	u32 watchdog_timer;
};

static struct reg_default __maybe_unused bq25798_reg_defs[] = {
	{BQ25798_INPUT_V_LIM, 0x24},
	{BQ25798_INPUT_I_LIM_MSB, 0x01},
	{BQ25798_INPUT_I_LIM_LSB, 0x2c},
	{BQ25798_PRECHRG_CTRL, 0xc3},
	{BQ25798_TERM_CTRL, 0x5},
	{BQ25798_VOTG_REG, 0xdc},
	{BQ25798_IOTG_REG, 0x4b},
	{BQ25798_TIMER_CTRL, 0x3d},
	{BQ25798_CHRG_CTRL_0, 0xa2},
	{BQ25798_CHRG_CTRL_1, 0x85},
	{BQ25798_CHRG_CTRL_2, 0x40},
	{BQ25798_CHRG_CTRL_3, 0x12},
	{BQ25798_CHRG_CTRL_5, 0x16},
	{BQ25798_MPPT_CTRL, 0xaa},
	{BQ25798_TEMP_CTRL, 0xc0},
	{BQ25798_NTC_CTRL_0, 0x7a},
	{BQ25798_NTC_CTRL_1, 0x54},
	{BQ25798_ICO_I_LIM, 0x0},
	{BQ25798_CHRG_STAT_0, 0x0},
	{BQ25798_CHRG_STAT_1, 0x0},
	{BQ25798_CHRG_STAT_2, 0x0},
	{BQ25798_CHRG_STAT_3, 0x0},
	{BQ25798_CHRG_STAT_4, 0x0},
	{BQ25798_FAULT_STAT_0, 0x0},
	{BQ25798_FAULT_STAT_1, 0x0},
	{BQ25798_CHRG_FLAG_0, 0x0},
	{BQ25798_CHRG_FLAG_1, 0x0},
	{BQ25798_CHRG_FLAG_2, 0x0},
	{BQ25798_CHRG_FLAG_3, 0x0},
	{BQ25798_FAULT_FLAG_0, 0x0},
	{BQ25798_FAULT_FLAG_1, 0x0},
	{BQ25798_CHRG_MSK_0, 0x0},
	{BQ25798_CHRG_MSK_1, 0x0},
	{BQ25798_CHRG_MSK_2, 0x0},
	{BQ25798_CHRG_MSK_3, 0x0},
	{BQ25798_FAULT_MSK_0, 0x0},
	{BQ25798_FAULT_MSK_1, 0x0},
	{BQ25798_ADC_CTRL, 0x30},
	{BQ25798_FN_DISABE_0, 0x0},
	{BQ25798_FN_DISABE_1, 0x0},
	{BQ25798_ADC_IBUS_MSB, 0x0},
	{BQ25798_ADC_IBUS_LSB, 0x0},
	{BQ25798_ADC_IBAT_MSB, 0x0},
	{BQ25798_ADC_IBAT_LSB, 0x0},
	{BQ25798_ADC_VAC1, 0x0},
	{BQ25798_ADC_VAC2, 0x0},
	{BQ25798_ADC_VBAT_MSB, 0x0},
	{BQ25798_ADC_VBAT_LSB, 0x0},
	{BQ25798_ADC_VBUS_MSB, 0x0},
	{BQ25798_ADC_VBUS_LSB, 0x0},
	{BQ25798_ADC_TS, 0x0},
	{BQ25798_ADC_TDIE, 0x0},
	{BQ25798_ADC_DP, 0x0},
	{BQ25798_ADC_DM, 0x0},
	{BQ25798_DPDM_DRV, 0x0},
	{BQ25798_PART_INFO, 0x0},
};

static enum power_supply_usb_type bq25798_usb_type[] = {
	POWER_SUPPLY_USB_TYPE_ACA,
	POWER_SUPPLY_USB_TYPE_SDP,
	POWER_SUPPLY_USB_TYPE_CDP,
	POWER_SUPPLY_USB_TYPE_DCP,
	POWER_SUPPLY_USB_TYPE_UNKNOWN,
};

static int bq25798_usb2_notifier(struct notifier_block *nb, unsigned long val,
				 void *priv)
{
	struct bq25798_device *bq_dev =
			container_of(nb, struct bq25798_device, usb2_nb);

	if (READ_ONCE(bq_dev->removing) || READ_ONCE(bq_dev->suspended))
		return NOTIFY_DONE;
	bq_dev->usb_event = val;
	queue_work(system_power_efficient_wq, &bq_dev->usb_work);
	return NOTIFY_OK;
}

static int bq25798_usb3_notifier(struct notifier_block *nb, unsigned long val,
				 void *priv)
{
	struct bq25798_device *bq_dev =
			container_of(nb, struct bq25798_device, usb3_nb);

	if (READ_ONCE(bq_dev->removing) || READ_ONCE(bq_dev->suspended))
		return NOTIFY_DONE;
	bq_dev->usb_event = val;
	queue_work(system_power_efficient_wq, &bq_dev->usb_work);
	return NOTIFY_OK;
}

static void bq25798_notify_psy(struct bq25798_device *bq)
{
	unsigned long now = jiffies;

	if (!bq || READ_ONCE(bq->removing) || IS_ERR_OR_NULL(bq->charger))
		return;
	if (bq->last_psy_notify_jiffies &&
	    time_before(now, bq->last_psy_notify_jiffies + msecs_to_jiffies(1000)))
		return;

	bq->last_psy_notify_jiffies = now ? now : 1;
	power_supply_changed(bq->charger);
	if (!IS_ERR_OR_NULL(bq->battery))
		power_supply_changed(bq->battery);
}

/* Caller should hold bq->lock when reading/latching fault flags */
static void bq25798_clear_irq_flags(struct bq25798_device *bq)
{
	u8 flags[6];

	if (bq && bq->regmap) {
		if (regmap_bulk_read(bq->regmap, BQ25798_CHRG_FLAG_0,
				     flags, sizeof(flags)) == 0) {
			/* flags[4] == REG26 (BQ25798_FAULT_FLAG_0) */
			bq->latched_fault_flag_0 |= flags[4];
		}
	}
}

static void bq25798_update_charge_status_dev(u8 chrg_status)
{
	unsigned long irqflags;
	int now_code = (int)((chrg_status >> 5) & 0x7);
	bool do_wake = false;

	spin_lock_irqsave(&charge_status_lock, irqflags);
	chrg_stat_1_now = now_code;
	if (chrg_stat_1_prev < 0) {
		chrg_stat_1_prev = now_code;
	} else if (chrg_stat_1_prev != now_code) {
		chrg_stat_1_prev = now_code;
		data_available = 1;
		do_wake = true;
	}
	spin_unlock_irqrestore(&charge_status_lock, irqflags);

	if (do_wake)
		wake_up_interruptible(&read_queue);
}

static void bq25798_usb_work(struct work_struct *data)
{
	struct bq25798_device *bq =
			container_of(data, struct bq25798_device, usb_work);

	if (READ_ONCE(bq->removing) || READ_ONCE(bq->suspended))
		return;

	switch (bq->usb_event) {
	case USB_EVENT_ID:
		break;

	case USB_EVENT_NONE:
		bq25798_notify_psy(bq);
		break;
	}
}

static int bq25798_read_u16_be(struct bq25798_device *bq, u8 msb_reg, u32 *val)
{
	u8 buf[2] = { 0, 0 };
	int ret;

	ret = regmap_bulk_read(bq->regmap, msb_reg, buf, sizeof(buf));
	if (ret)
		return ret;
	*val = ((u32)buf[0] << 8) | (u32)buf[1];
	return 0;
}

static int __maybe_unused bq25798_read_s16_be(struct bq25798_device *bq, u8 msb_reg, int *val)
{
	u32 raw = 0;
	int ret;

	ret = bq25798_read_u16_be(bq, msb_reg, &raw);
	if (ret)
		return ret;
	*val = (int)(s16)raw;
	return 0;
}

static int bq25798_get_term_curr(struct bq25798_device *bq)
{
	int ret;
	int reg_val;

	ret = regmap_read(bq->regmap, BQ25798_TERM_CTRL, &reg_val);
	if (ret)
		return ret;

	reg_val &= BQ25798_TERMCHRG_CUR_MASK;

	return reg_val * BQ25798_TERMCHRG_CURRENT_STEP_uA;
}

static int bq25798_get_prechrg_curr(struct bq25798_device *bq)
{
	int ret;
	int reg_val;

	ret = regmap_read(bq->regmap, BQ25798_PRECHRG_CTRL, &reg_val);
	if (ret)
		return ret;

	reg_val &= BQ25798_PRECHRG_CUR_MASK;

	return reg_val * BQ25798_PRECHRG_CURRENT_STEP_uA;
}

static int bq25798_get_ichg_curr(struct bq25798_device *bq)
{
	u32 ichg = 0;
	int ret;

	ret = bq25798_read_u16_be(bq, BQ25798_CHRG_I_LIM_MSB, &ichg);
	if (ret)
		return ret;

	return (int)(ichg * BQ25798_ICHRG_CURRENT_STEP_uA);
}

static int bq25798_set_term_curr(struct bq25798_device *bq, int term_current)
{
	int reg_val;

	if (term_current < BQ25798_TERMCHRG_I_MIN_uA)
		term_current = BQ25798_TERMCHRG_I_MIN_uA;
	else if (term_current > BQ25798_TERMCHRG_I_MAX_uA)
		term_current = BQ25798_TERMCHRG_I_MAX_uA;

	reg_val = term_current / BQ25798_TERMCHRG_CURRENT_STEP_uA;

	return regmap_update_bits(bq->regmap, BQ25798_TERM_CTRL,
				  BQ25798_TERMCHRG_CUR_MASK, reg_val);
}

static int bq25798_set_prechrg_curr(struct bq25798_device *bq, int pre_current)
{
	int reg_val;

	if (pre_current < BQ25798_PRECHRG_I_MIN_uA)
		pre_current = BQ25798_PRECHRG_I_MIN_uA;
	else if (pre_current > BQ25798_PRECHRG_I_MAX_uA)
		pre_current = BQ25798_PRECHRG_I_MAX_uA;

	reg_val = pre_current / BQ25798_PRECHRG_CURRENT_STEP_uA;

	return regmap_update_bits(bq->regmap, BQ25798_PRECHRG_CTRL,
				  BQ25798_PRECHRG_CUR_MASK, reg_val);
}

static int bq25798_set_ichrg_curr(struct bq25798_device *bq, int chrg_curr)
{
	int ichg;
	u8 buf[2];

	if (chrg_curr < BQ25798_ICHRG_I_MIN_uA)
		chrg_curr = BQ25798_ICHRG_I_MIN_uA;
	else if (chrg_curr > bq->init_data.max_ichg)
		chrg_curr = bq->init_data.max_ichg;

	ichg = chrg_curr / BQ25798_ICHRG_CURRENT_STEP_uA;
	buf[0] = (u8)((ichg >> 8) & 0xff);
	buf[1] = (u8)(ichg & 0xff);

	return regmap_bulk_write(bq->regmap, BQ25798_CHRG_I_LIM_MSB,
				 buf, sizeof(buf));
}

static int bq25798_set_chrg_volt(struct bq25798_device *bq, int chrg_volt)
{
	int vlim;
	u8 buf[2];

	if (chrg_volt < BQ25798_VREG_V_MIN_uV)
		chrg_volt = BQ25798_VREG_V_MIN_uV;
	else if (chrg_volt > bq->init_data.max_vreg)
		chrg_volt = bq->init_data.max_vreg;

	vlim = chrg_volt / BQ25798_VREG_V_STEP_uV;
	buf[0] = (u8)((vlim >> 8) & 0xff);
	buf[1] = (u8)(vlim & 0xff);

	return regmap_bulk_write(bq->regmap, BQ25798_CHRG_V_LIM_MSB,
				 buf, sizeof(buf));
}

static int bq25798_get_chrg_volt(struct bq25798_device *bq)
{
	u32 chrg_volt = 0;
	int ret;

	ret = bq25798_read_u16_be(bq, BQ25798_CHRG_V_LIM_MSB, &chrg_volt);
	if (ret)
		return ret;

	return (int)(chrg_volt * BQ25798_VREG_V_STEP_uV);
}

static int __maybe_unused bq25798_set_input_volt_lim(struct bq25798_device *bq, int vindpm)
{
	int vlim;

	if (vindpm < BQ25798_VINDPM_V_MIN_uV ||
	    vindpm > BQ25798_VINDPM_V_MAX_uV)
		return -EINVAL;

	vlim = vindpm / BQ25798_VINDPM_STEP_uV;
	/* REG05 is an 8-bit register (100mV/LSB); write once without clobbering to 0 */
	return regmap_write(bq->regmap, BQ25798_INPUT_V_LIM, vlim & 0xff);
}

static int __maybe_unused bq25798_get_input_volt_lim(struct bq25798_device *bq)
{
	int ret;
	int vlim;

	ret = regmap_read(bq->regmap, BQ25798_INPUT_V_LIM, &vlim);
	if (ret)
		return ret;

	return vlim * BQ25798_VINDPM_STEP_uV;
}

static int bq25798_set_input_curr_lim(struct bq25798_device *bq, int iindpm)
{
	int ilim, ret;
	u8 buf[2];

	if (iindpm < BQ25798_IINDPM_I_MIN_uA ||
	    iindpm > BQ25798_IINDPM_I_MAX_uA)
		return -EINVAL;

	ilim = iindpm / BQ25798_IINDPM_STEP_uA;
	buf[0] = (u8)((ilim >> 8) & 0xff);
	buf[1] = (u8)(ilim & 0xff);

	ret = regmap_bulk_write(bq->regmap, BQ25798_INPUT_I_LIM_MSB,
				buf, sizeof(buf));
	if (!ret)
		bq->last_written_iindpm_ma = (u32)ilim * 10U;
	return ret;
}

static int bq25798_get_input_curr_lim(struct bq25798_device *bq)
{
	u32 ilim = 0;
	int ret;

	ret = bq25798_read_u16_be(bq, BQ25798_INPUT_I_LIM_MSB, &ilim);
	if (ret)
		return ret;

	return (int)(ilim * BQ25798_IINDPM_STEP_uA);
}

static int bq25798_read_sadc_battery_mv(struct bq25798_device *bq,
					u32 ch, u32 *bat_mv, u32 *raw_out)
{
	unsigned int raw = 0, pin_mv = 0;
	u64 scaled;
	int ret;

	ret = ingenic_sadc_read_raw((int)ch, &raw, &pin_mv);
	if (ret) {
		if (bat_mv)
			*bat_mv = 0;
		if (raw_out)
			*raw_out = 0;
		return ret;
	}

	/*
	 * CRITICAL: ingenic_sadc_read_raw() ALREADY converts 10-bit raw
	 * (0..1023) to SADC pin voltage in millivolts (0..1800 mV via
	 * (raw * 1800) / 1024). Do NOT double-scale by 1800 / 1024!
	 * Only apply the board resistor divider ratio (402k + 100k) / 100k.
	 */
	scaled = (u64)pin_mv * (u64)(bq->adc_div_high_kohm + bq->adc_div_low_kohm);
	scaled += bq->adc_div_low_kohm / 2U;
	if (bat_mv)
		*bat_mv = (u32)div_u64(scaled, bq->adc_div_low_kohm);
	if (raw_out)
		*raw_out = (u32)raw;
	return 0;
}

struct bq_ocv_point_x100 {
	u32 mv;
	int soc_x100;
};

/* Internal 2S 16340 Li-ion resting OCV table (0.01% units: 0..10000) */
static const struct bq_ocv_point_x100 bq25798_int_2s_ocv_table[] = {
	{ 8360, 10000 },
	{ 8220,  9500 },
	{ 8060,  8500 },
	{ 7880,  7500 },
	{ 7720,  6500 },
	{ 7580,  5500 },
	{ 7480,  4500 },
	{ 7380,  3000 },
	{ 7240,  2000 },
	{ 7080,  1500 },
	{ 6960,  1000 },
	{ 6680,   500 },
	{ 6000,     0 },
};

/* External 2S 18650 Li-ion resting OCV table (0.01% units: 0..10000) */
static const struct bq_ocv_point_x100 bq25798_ext_2s_ocv_table[] = {
	{ 8340, 10000 },
	{ 8180,  9500 },
	{ 8020,  8500 },
	{ 7840,  7500 },
	{ 7680,  6500 },
	{ 7520,  5500 },
	{ 7400,  4500 },
	{ 7280,  3000 },
	{ 7120,  2000 },
	{ 6920,  1000 },
	{ 6600,   500 },
	{ 6000,     0 },
};

static int bq25798_lookup_ocv_x100(const struct bq_ocv_point_x100 *tbl,
				   size_t len, u32 mv)
{
	size_t i;

	if (mv >= tbl[0].mv)
		return 10000;
	if (mv <= tbl[len - 1].mv)
		return 0;

	for (i = 0; i < len - 1; i++) {
		int v_hi = (int)tbl[i].mv;
		int v_lo = (int)tbl[i + 1].mv;
		int c_hi = tbl[i].soc_x100;
		int c_lo = tbl[i + 1].soc_x100;

		if ((int)mv <= v_hi && (int)mv >= v_lo) {
			return c_lo + (((int)mv - v_lo) * (c_hi - c_lo) +
				       (v_hi - v_lo) / 2) / (v_hi - v_lo);
		}
	}
	return 0;
}

static u32 bq25798_median3_u32(u32 a, u32 b, u32 c)
{
	if (a > b)
		swap(a, b);
	if (b > c)
		swap(b, c);
	if (a > b)
		swap(a, b);
	return b;
}

/* Map 0..10000 (0.01%) to initial 5%-step bucket (0, 5, 10, ..., 95, 100) */
static u32 bq25798_round_5pct(int soc_x100, bool allow_100)
{
	u32 step;

	soc_x100 = clamp(soc_x100, 0, 10000);
	if (soc_x100 <= 150)
		return 0;
	step = ((u32)(soc_x100 + 250) / 500U) * 5U;
	if (step == 0)
		step = 5;
	if (step > 100)
		step = 100;
	if (!allow_100 && step > 95)
		step = 95;
	return step;
}

/*
 * Advance 5%-step display SoC by at most +-5% per slew window with +-1.0%
 * Schmitt hysteresis around the 2.5% midpoint and directional monotonicity.
 */
static u32 bq25798_step_5pct(u32 prev_step, int soc_x100, bool allow_up,
			     bool allow_down, bool allow_100, bool force_full,
			     unsigned long now, unsigned long *last_step_jif,
			     unsigned int min_step_ms)
{
	u32 next = prev_step;
	int cur_x100 = (int)prev_step * 100;

	if (force_full) {
		if (prev_step < 95) {
			if (!*last_step_jif ||
			    time_after_eq(now, *last_step_jif + msecs_to_jiffies(2000))) {
				next = prev_step + 5;
				*last_step_jif = now ? now : 1;
			}
		} else if (prev_step < 100) {
			next = 100;
			*last_step_jif = now ? now : 1;
		}
		return next;
	}

	if (*last_step_jif &&
	    time_before(now, *last_step_jif + msecs_to_jiffies(min_step_ms)))
		return prev_step;

	if (allow_up && prev_step < (allow_100 ? 100U : 95U)) {
		int up_thr = (prev_step == 95U) ? 9800 : (cur_x100 + 350);

		if (soc_x100 >= up_thr) {
			next = prev_step + 5U;
			*last_step_jif = now ? now : 1;
			return next;
		}
	}

	if (allow_down && prev_step > 0U) {
		int dn_thr = (prev_step == 5U) ? 150 : (cur_x100 - 350);

		if (soc_x100 <= dn_thr) {
			next = prev_step - 5U;
			*last_step_jif = now ? now : 1;
			return next;
		}
	}

	if (!allow_100 && next > 95U)
		next = 95U;
	return next;
}

static void bq25798_update_soc_engine_locked(struct bq25798_device *bq,
					     struct bq25798_state *state)
{
	struct bq25798_soc_engine *eng = &bq->soc;
	unsigned long now = jiffies;
	unsigned int dt_ms = 0;
	bool advance_time = false;

	if (eng->last_update_jiffies) {
		dt_ms = jiffies_to_msecs(now - eng->last_update_jiffies);
		if (dt_ms > 5000U)
			dt_ms = 5000U;
		if (dt_ms >= 150U)
			advance_time = true;
	} else {
		dt_ms = 1000U;
		advance_time = true;
	}

	/* --- 1. Internal 2S 16340 4-Layer Estimator --- */
	if (!state->int_bat_present || state->int_bat_mv < 4500U) {
		eng->seeded = false;
		eng->full_latched = false;
		eng->in_rest = false;
		eng->rest_anchor_valid = false;
		eng->cc_start_jiffies = 0;
		eng->last_dis_jiffies = 0;
		eng->last_cc_jiffies = 0;
		eng->vocv_ring_cnt = 0;
		eng->v_polar_mv = 0;
		eng->coul_rem = 0;
		state->int_vocv_mv = 0;
		state->int_soc_x100 = 0;
		state->int_bat_capacity = 0;
	} else if (!eng->seeded && state->vbat_adc_mv == 0U) {
		/* Cold-boot 0ms before first 15-bit VBAT_ADC conversion completes: preview only */
		int preview_x100 = bq25798_lookup_ocv_x100(bq25798_int_2s_ocv_table,
					ARRAY_SIZE(bq25798_int_2s_ocv_table),
					state->int_bat_mv);
		bool boot_full = (state->chrg_status == BQ25798_TERM_CHRG) ||
				 (state->chrg_status == BQ25798_NOT_CHRGING &&
				  state->int_bat_mv >= 8320U);

		state->int_vocv_mv = state->int_bat_mv;
		state->int_soc_x100 = preview_x100;
		state->int_bat_capacity = bq25798_round_5pct(preview_x100, boot_full);
	} else {
		u32 vbat_mv = state->int_bat_mv;
		int ibat_ma = state->ibat_adc_ma;
		int prev_ibat = eng->prev_ibat_ma;
		int r_use, ir_drop_mv, vocv_inst, soc_ocv_x100;
		bool is_charging = (state->chrg_status != BQ25798_NOT_CHRGING) ||
				   (ibat_ma > 25);
		bool is_discharging = !is_charging &&
				      (state->active_source == BQ_ACT_SRC_INT ||
				       ibat_ma < -25);
		bool is_rest = !is_charging && !is_discharging &&
			       (abs(ibat_ma) <= 15);

		if (advance_time) {
			/* Layer 1: Opportunistic online R_ESR calibration */
			if (is_discharging && ibat_ma <= -60 && ibat_ma >= -1200) {
				eng->last_dis_mv = vbat_mv;
				eng->last_dis_ma = ibat_ma;
				eng->last_dis_jiffies = now ? now : 1;
			}

			if (state->chrg_status == BQ25798_FAST_CHRG &&
			    vbat_mv < 8250U && ibat_ma >= 150 &&
			    !(state->stat_0 & (BQ25798_IINDPM_STAT | BQ25798_VINDPM_STAT))) {
				if (!eng->cc_start_jiffies)
					eng->cc_start_jiffies = now ? now : 1;
				if (time_after_eq(now, eng->cc_start_jiffies + msecs_to_jiffies(4000)) &&
				    abs(ibat_ma - prev_ibat) <= 25) {
					eng->last_cc_mv = vbat_mv;
					eng->last_cc_ma = ibat_ma;
					eng->last_cc_jiffies = now ? now : 1;

					if (eng->rest_anchor_valid &&
					    time_before(now, eng->rest_anchor_jiffies + msecs_to_jiffies(15000))) {
						int v_diff = (int)vbat_mv - (int)eng->rest_anchor_mv - 25;
						int r_meas = (v_diff * 1000) / ibat_ma;

						if (r_meas >= 300 && r_meas <= 2500)
							eng->r_chg_mohm = (eng->r_chg_mohm * 6 + r_meas * 4 + 5) / 10;
						eng->rest_anchor_valid = false;
					}
				}
			} else {
				eng->cc_start_jiffies = 0;
			}

			if (is_rest) {
				if (!eng->in_rest) {
					eng->in_rest = true;
					eng->rest_start_jiffies = now ? now : 1;
				}
				if (eng->last_dis_jiffies &&
				    time_before(now, eng->last_dis_jiffies + msecs_to_jiffies(3000))) {
					int r_dis_m = (((int)vbat_mv - (int)eng->last_dis_mv) * 1000) /
						      (-eng->last_dis_ma);

					if (r_dis_m >= 300 && r_dis_m <= 2500)
						eng->r_dis_mohm = (eng->r_dis_mohm * 7 + r_dis_m * 3 + 5) / 10;
					eng->last_dis_jiffies = 0;
				}
				if (eng->last_cc_jiffies &&
				    time_after_eq(now, eng->rest_start_jiffies + msecs_to_jiffies(2000)) &&
				    time_before(now, eng->last_cc_jiffies + msecs_to_jiffies(8000))) {
					int v_diff = (int)eng->last_cc_mv - (int)vbat_mv - 20;
					int r_meas = (v_diff * 1000) / eng->last_cc_ma;

					if (r_meas >= 300 && r_meas <= 2500)
						eng->r_chg_mohm = (eng->r_chg_mohm * 6 + r_meas * 4 + 5) / 10;
					eng->last_cc_jiffies = 0;
				}
				eng->rest_anchor_mv = vbat_mv;
				eng->rest_anchor_jiffies = now ? now : 1;
				eng->rest_anchor_valid = true;
			} else {
				eng->in_rest = false;
			}

			/* Layer 2: Polarization relaxation + Dynamic IR compensation */
			{
				int vp_target = 0;
				int tau_ms = 45000;
				int diff, step_vp;

				if (ibat_ma > 25) {
					vp_target = min(60, ibat_ma / 8);
					tau_ms = 30000;
				} else if (ibat_ma < -25) {
					vp_target = max(-40, ibat_ma / 7);
					tau_ms = 30000;
				}
				diff = vp_target - eng->v_polar_mv;
				step_vp = (diff * (int)dt_ms) / tau_ms;
				if (step_vp == 0 && diff != 0 && dt_ms >= 500U)
					step_vp = (diff > 0) ? 1 : -1;
				eng->v_polar_mv = clamp(eng->v_polar_mv + step_vp, -60, 70);
			}
			eng->prev_ibat_ma = ibat_ma;
		}

		r_use = (ibat_ma >= 0) ? eng->r_chg_mohm : eng->r_dis_mohm;
		ir_drop_mv = clamp((ibat_ma * r_use) / 1000, -1200, 1200);
		vocv_inst = clamp((int)vbat_mv - ir_drop_mv - eng->v_polar_mv, 4500, 8600);

		/* Detect hot-swapped battery pack (large sudden open-circuit jump) */
		if (!eng->seeded ||
		    (abs(vocv_inst - (int)eng->vocv_ema_mv) >= 650 &&
		     abs(ibat_ma - prev_ibat) <= 80)) {
			eng->vocv_ring[0] = (u32)vocv_inst;
			eng->vocv_ring[1] = (u32)vocv_inst;
			eng->vocv_ring[2] = (u32)vocv_inst;
			eng->vocv_ring_cnt = 3;
			eng->vocv_ring_idx = 0;
			eng->vocv_ema_mv = (u32)vocv_inst;
			soc_ocv_x100 = bq25798_lookup_ocv_x100(bq25798_int_2s_ocv_table,
					ARRAY_SIZE(bq25798_int_2s_ocv_table),
					eng->vocv_ema_mv);
			eng->soc_x100 = soc_ocv_x100;
			eng->full_latched = (state->chrg_status == BQ25798_TERM_CHRG &&
					     vbat_mv >= 8150U) ||
					    (!is_charging && eng->vocv_ema_mv >= 8320U);
			if (eng->full_latched)
				eng->soc_x100 = 10000;
			eng->disp_soc = bq25798_round_5pct(eng->soc_x100, eng->full_latched);
			eng->last_step_jiffies = now ? now : 1;
			eng->coul_rem = 0;
			eng->seeded = true;
		} else if (advance_time) {
			u32 med_mv;
			int w = clamp((int)dt_ms / 250, 1, 4);
			int delta_coul, err, gain_pm, max_corr, corr;
			s64 eff_cma;
			s32 denom, rem = 0;

			eng->vocv_ring[eng->vocv_ring_idx] = (u32)vocv_inst;
			eng->vocv_ring_idx = (eng->vocv_ring_idx + 1) % 3;
			if (eng->vocv_ring_cnt < 3)
				eng->vocv_ring_cnt++;
			med_mv = (eng->vocv_ring_cnt == 3) ?
				 bq25798_median3_u32(eng->vocv_ring[0],
						     eng->vocv_ring[1],
						     eng->vocv_ring[2]) :
				 (u32)vocv_inst;
			eng->vocv_ema_mv = (u32)(((16 - w) * (int)eng->vocv_ema_mv +
						  w * (int)med_mv + 8) / 16);

			/* Layer 3: Soft Coulomb (with sub-unit remainder) + Adaptive OCV Fusion */
			soc_ocv_x100 = bq25798_lookup_ocv_x100(bq25798_int_2s_ocv_table,
					ARRAY_SIZE(bq25798_int_2s_ocv_table),
					eng->vocv_ema_mv);
			eff_cma = (ibat_ma > 0) ? ((s64)ibat_ma * 97LL)
						: ((s64)ibat_ma * 100LL);
			denom = (s32)(max(eng->design_mah, 200U) * 36000U);
			eng->coul_rem += eff_cma * (s64)dt_ms;
			delta_coul = (int)div_s64_rem(eng->coul_rem, denom, &rem);
			eng->coul_rem = rem;
			eng->soc_x100 = clamp(eng->soc_x100 + delta_coul, 0, 10000);
			if ((eng->soc_x100 == 0 && eng->coul_rem < 0) ||
			    (eng->soc_x100 == 10000 && eng->coul_rem > 0))
				eng->coul_rem = 0;

			err = soc_ocv_x100 - eng->soc_x100;
			if (is_rest && eng->in_rest &&
			    time_after_eq(now, eng->rest_start_jiffies + msecs_to_jiffies(45000))) {
				gain_pm = 80;
				max_corr = max(1, (int)(30U * dt_ms / 1000U));
			} else if (eng->soc_x100 < 1500 || eng->soc_x100 > 8500 ||
				   state->chrg_status == BQ25798_TAPER_CHRG ||
				   state->chrg_status == BQ25798_TOP_OFF_CHRG) {
				gain_pm = 50;
				max_corr = max(1, (int)(20U * dt_ms / 1000U));
			} else {
				gain_pm = 15;
				max_corr = max(1, (int)(5U * dt_ms / 1000U));
			}
			corr = (int)div_s64((s64)err * (s64)gain_pm * (s64)dt_ms, 1000000LL);
			if (corr == 0 && abs(err) >= 80)
				corr = (err > 0) ? 1 : -1;
			corr = clamp(corr, -max_corr, max_corr);
			/*
			 * While charging, cap upward OCV pull to +0.02%/s (+1.2%/min)
			 * so CV terminal voltage rise never outruns real 650mAh coulomb rate.
			 */
			if (is_charging && corr > 0) {
				int max_chg_up = max(1, (int)(2U * dt_ms / 1000U));

				if (corr > max_chg_up)
					corr = max_chg_up;
			}
			eng->soc_x100 = clamp(eng->soc_x100 + corr, 0, 10000);
		}

		/* Layer 4: Hardware Full Latch + 5%-Step Monotonicity */
		if (state->chrg_status == BQ25798_TERM_CHRG && vbat_mv >= 8150U) {
			eng->full_latched = true;
			eng->soc_x100 = max(eng->soc_x100, 9850);
			if (advance_time && eng->soc_x100 < 10000)
				eng->soc_x100 = min(10000, eng->soc_x100 + 50);
		} else if (eng->full_latched) {
			if (eng->soc_x100 <= 9350)
				eng->full_latched = false;
		}

		{
			bool allow_up = false, allow_down = false;
			unsigned int min_step_ms = 5000U;
			bool force_full = (state->chrg_status == BQ25798_TERM_CHRG &&
					   eng->full_latched);

			if (is_charging) {
				allow_up = true;
			} else if (is_discharging) {
				allow_down = true;
			} else if (eng->in_rest &&
				   time_after_eq(now, eng->rest_start_jiffies + msecs_to_jiffies(60000)) &&
				   abs(eng->soc_x100 - (int)eng->disp_soc * 100) >= 600) {
				allow_up = true;
				allow_down = true;
				min_step_ms = 20000U;
			}

			eng->disp_soc = bq25798_step_5pct(eng->disp_soc, eng->soc_x100,
							  allow_up, allow_down,
							  eng->full_latched, force_full,
							  now, &eng->last_step_jiffies,
							  min_step_ms);
		}

		state->int_vocv_mv = eng->vocv_ema_mv;
		state->int_soc_x100 = eng->soc_x100;
		state->int_bat_capacity = eng->disp_soc;
	}

	/* --- 2. External 2S 18650 Decoupled Estimator (5% steps) --- */
	if (!state->ext_bat_present || state->ext_bat_mv < 4500U) {
		eng->ext_seeded = false;
		state->ext_vocv_mv = 0;
		state->ext_soc_x100 = 0;
		state->ext_bat_capacity = 0;
	} else {
		int ext_i_ma = (state->active_source == BQ_ACT_SRC_EXT) ?
			       -state->ibus_adc_ma : 0;
		int ext_ir = clamp((ext_i_ma * eng->r_ext_mohm) / 1000, -600, 600);
		u32 ext_vocv = (u32)clamp((int)state->ext_bat_mv - ext_ir, 4500, 8600);

		if (!eng->ext_seeded ||
		    abs((int)ext_vocv - (int)eng->ext_vocv_ema_mv) >= 400) {
			eng->ext_vocv_ema_mv = ext_vocv;
			eng->ext_soc_x100 = bq25798_lookup_ocv_x100(bq25798_ext_2s_ocv_table,
					ARRAY_SIZE(bq25798_ext_2s_ocv_table),
					eng->ext_vocv_ema_mv);
			eng->ext_disp_soc = bq25798_round_5pct(eng->ext_soc_x100, true);
			eng->ext_last_step_jiffies = now ? now : 1;
			eng->ext_seeded = true;
		} else if (advance_time) {
			bool ext_dis = (state->active_source == BQ_ACT_SRC_EXT);

			eng->ext_vocv_ema_mv = (eng->ext_vocv_ema_mv * 3U + ext_vocv + 2U) / 4U;
			eng->ext_soc_x100 = bq25798_lookup_ocv_x100(bq25798_ext_2s_ocv_table,
					ARRAY_SIZE(bq25798_ext_2s_ocv_table),
					eng->ext_vocv_ema_mv);
			eng->ext_disp_soc = bq25798_step_5pct(eng->ext_disp_soc,
					eng->ext_soc_x100,
					!ext_dis && abs(eng->ext_soc_x100 - (int)eng->ext_disp_soc * 100) >= 600,
					true, true, false,
					now, &eng->ext_last_step_jiffies,
					ext_dis ? 5000U : 15000U);
		}
		state->ext_vocv_mv = eng->ext_vocv_ema_mv;
		state->ext_soc_x100 = eng->ext_soc_x100;
		state->ext_bat_capacity = eng->ext_disp_soc;
	}

	if (advance_time)
		eng->last_update_jiffies = now ? now : 1;

	/* --- 3. Aggregate Display Battery Selection (Default: prefer_ext) --- */
	switch (bq->cap_policy) {
	case BQ_CAP_PREFER_INT:
		if (state->int_bat_present)
			state->disp_src = BQ_DISP_BAT_INT;
		else if (state->ext_bat_present)
			state->disp_src = BQ_DISP_BAT_EXT;
		else
			state->disp_src = BQ_DISP_BAT_NONE;
		break;

	case BQ_CAP_ACTIVE:
		if (state->active_source == BQ_ACT_SRC_EXT ||
		    (!state->int_bat_present && state->ext_bat_present))
			state->disp_src = BQ_DISP_BAT_EXT;
		else if (state->int_bat_present)
			state->disp_src = BQ_DISP_BAT_INT;
		else
			state->disp_src = BQ_DISP_BAT_NONE;
		break;

	case BQ_CAP_PREFER_EXT:
	default:
		if (state->ext_bat_present &&
		    (state->ext_bat_capacity > 0U || !state->int_bat_present ||
		     state->active_source == BQ_ACT_SRC_EXT))
			state->disp_src = BQ_DISP_BAT_EXT;
		else if (state->int_bat_present)
			state->disp_src = BQ_DISP_BAT_INT;
		else
			state->disp_src = BQ_DISP_BAT_NONE;
		break;
	}

	if (state->disp_src == BQ_DISP_BAT_EXT) {
		state->capacity = state->ext_bat_capacity;
		state->voltage_mv = state->ext_bat_mv;
	} else if (state->disp_src == BQ_DISP_BAT_INT) {
		state->capacity = state->int_bat_capacity;
		state->voltage_mv = state->int_bat_mv;
	} else {
		state->capacity = 0;
		state->voltage_mv = state->int_bat_mv;
	}
}

static const char *bq25798_cap_policy_str(enum bq25798_cap_policy pol)
{
	switch (pol) {
	case BQ_CAP_ACTIVE:
		return "active";
	case BQ_CAP_PREFER_INT:
		return "prefer_int";
	case BQ_CAP_PREFER_EXT:
	default:
		return "prefer_ext";
	}
}

static const char *bq25798_disp_bat_src_str(enum bq25798_disp_bat_src src)
{
	switch (src) {
	case BQ_DISP_BAT_EXT:
		return "ext";
	case BQ_DISP_BAT_INT:
		return "int";
	case BQ_DISP_BAT_NONE:
	default:
		return "none";
	}
}

static const char *bq25798_power_mode_str(enum bq25798_power_mode mode)
{
	switch (mode) {
	case BQ_PWR_MODE_USB:
		return "usb";
	case BQ_PWR_MODE_EXT:
		return "ext";
	case BQ_PWR_MODE_INT:
		return "int";
	case BQ_PWR_MODE_AUTO:
	default:
		return "auto";
	}
}

static const char *bq25798_active_src_str(enum bq25798_active_src src)
{
	switch (src) {
	case BQ_ACT_SRC_USB:
		return "usb";
	case BQ_ACT_SRC_EXT:
		return "ext_battery";
	case BQ_ACT_SRC_INT:
		return "int_battery";
	case BQ_ACT_SRC_NONE:
	default:
		return "none";
	}
}

static const char *bq25798_chrg_status_str(u8 chrg_status)
{
	switch (chrg_status) {
	case BQ25798_TRICKLE_CHRG:
		return "trickle";
	case BQ25798_PRECHRG:
		return "precharge";
	case BQ25798_FAST_CHRG:
		return "fast_charge";
	case BQ25798_TAPER_CHRG:
		return "taper_charge";
	case BQ25798_TOP_OFF_CHRG:
		return "top_off";
	case BQ25798_TERM_CHRG:
		return "full";
	case BQ25798_NOT_CHRGING:
	default:
		return "not_charging";
	}
}

static inline u32 bq25798_clamp_pos_u16_mv(u8 msb, u8 lsb)
{
	s16 raw = (s16)(((u16)msb << 8) | lsb);

	return (raw > 0) ? (u32)raw : 0U;
}

/* Caller must hold bq->lock */
static int bq25798_get_state(struct bq25798_device *bq,
			     struct bq25798_state *state)
{
	u8 dpm_buf[5] = { 0 };
	u8 ctrl_buf[10] = { 0 };
	u8 stat_buf[7] = { 0 };
	u8 adc_buf[21] = { 0 };
	u32 vbat_mv, vbus_mv, vsys_mv, vac1_mv, vac2_mv;
	int ibus_ma, ibat_ma, tdie_raw;
	bool adc_active, int_sadc_ok, ext_sadc_ok;
	int ret;

	memset(state, 0, sizeof(*state));

	/* 1. Bulk read REG03..REG07: ICHG + VINDPM + IINDPM (5 bytes) */
	ret = regmap_bulk_read(bq->regmap, BQ25798_CHRG_I_LIM_MSB,
			       dpm_buf, sizeof(dpm_buf));
	if (ret)
		return ret;
	state->ichg_ma   = ((((u32)dpm_buf[0] << 8) | (u32)dpm_buf[1]) * 10U);
	state->vindpm_mv = (u32)dpm_buf[2] * 100U;
	state->iindpm_ma = ((((u32)dpm_buf[3] << 8) | (u32)dpm_buf[4]) * 10U);

	/* 2. Bulk read REG0F..REG18: CHRG_CTRL_0..5 + MPPT/TEMP/NTC_CTRL_0..1 (10 bytes) */
	ret = regmap_bulk_read(bq->regmap, BQ25798_CHRG_CTRL_0,
			       ctrl_buf, sizeof(ctrl_buf));
	if (ret)
		return ret;
	state->ctrl_0     = ctrl_buf[0];
	state->ctrl_1     = ctrl_buf[1];
	state->ctrl_2     = ctrl_buf[2];
	state->ctrl_3     = ctrl_buf[3];
	state->ctrl_4     = ctrl_buf[4];
	state->ctrl_5     = ctrl_buf[5];
	state->ntc_ctrl_1 = ctrl_buf[9];

	/* 3. Bulk read REG1B..REG21: CHRG_STAT_0..4 + FAULT_STAT_0..1 (7 bytes, non-clearing) */
	ret = regmap_bulk_read(bq->regmap, BQ25798_CHRG_STAT_0,
			       stat_buf, sizeof(stat_buf));
	if (ret)
		return ret;
	state->stat_0      = stat_buf[0];
	state->vbus_status = stat_buf[0] & BQ25798_VBUS_PRESENT;
	state->ac1_present = !!(stat_buf[0] & BQ25798_AC1_PRESENT);
	state->ac2_present = !!(stat_buf[0] & BQ25798_AC2_PRESENT);
	state->online      = !!(stat_buf[0] & BQ25798_PG_STAT);

	if (state->ctrl_0 & BQ25798_CHRG_EN)
		state->chrg_status = stat_buf[1] & BQ25798_CHG_STAT_MSK;
	else
		state->chrg_status = BQ25798_NOT_CHRGING;
	state->chrg_type    = stat_buf[1] & BQ25798_VBUS_STAT_MSK;
	state->vbat_present = !!(stat_buf[2] & BQ25798_VBAT_PRESENT);
	state->health       = stat_buf[4] & BQ25798_TEMP_MASK;
	state->fault_0      = stat_buf[5];
	state->fault_1      = stat_buf[6];

	/* 4. Bulk read REG2E..REG42: ADC_CTRL/DIS + IBUS..TDIE (21 bytes) */
	ret = regmap_bulk_read(bq->regmap, BQ25798_ADC_CTRL,
			       adc_buf, sizeof(adc_buf));
	if (ret)
		return ret;

	state->adc_ctrl = adc_buf[0];
	adc_active = !!(state->adc_ctrl & BQ25798_ADC_EN);

	ibus_ma  = (int)(s16)(((u16)adc_buf[3]  << 8) | adc_buf[4]);
	ibat_ma  = (int)(s16)(((u16)adc_buf[5]  << 8) | adc_buf[6]);
	vbus_mv  = bq25798_clamp_pos_u16_mv(adc_buf[7],  adc_buf[8]);
	vac1_mv  = bq25798_clamp_pos_u16_mv(adc_buf[9],  adc_buf[10]);
	vac2_mv  = bq25798_clamp_pos_u16_mv(adc_buf[11], adc_buf[12]);
	vbat_mv  = bq25798_clamp_pos_u16_mv(adc_buf[13], adc_buf[14]);
	vsys_mv  = bq25798_clamp_pos_u16_mv(adc_buf[15], adc_buf[16]);
	tdie_raw = (int)(s16)(((u16)adc_buf[19] << 8) | adc_buf[20]);

	/*
	 * TI DS §9.3.6.5: entering HIZ (EN_HIZ 0->1) clears REG2E[7] ADC_EN to 0
	 * while holding stale non-zero ADC registers. Always restore 15-bit
	 * continuous ADC (0x80) if ADC_EN was cleared or ADC_SAMPLE reverted.
	 */
	if (!adc_active || (state->adc_ctrl & 0x30U) != 0U) {
		if (regmap_write(bq->regmap, BQ25798_ADC_CTRL, 0x80) == 0)
			state->adc_ctrl = 0x80;
	}

	state->vbat_adc_mv = vbat_mv;
	state->vbus_adc_mv = vbus_mv;
	state->vsys_adc_mv = vsys_mv;
	state->vac1_adc_mv = vac1_mv;
	state->vac2_adc_mv = vac2_mv;
	state->ibus_adc_ma = ibus_ma;
	state->ibat_adc_ma = ibat_ma;
	state->tdie_decic  = tdie_raw * 5;

	state->vbat_adc = vbat_mv * BQ25798_ADC_VOLT_STEP_uV;
	state->vbus_adc = vbus_mv * BQ25798_ADC_VOLT_STEP_uV;
	state->ibus_adc = ibus_ma * BQ25798_ADC_CURR_STEP_uA;
	state->ibat_adc = ibat_ma * BQ25798_ADC_CURR_STEP_uA;

	/*
	 * 5. Read Ingenic X2000 10-bit SADC channels.
	 *    Logical legacy fields: lsadc_ch0_* = int_bat_adc_ch (default AUX1 = BAT_IN),
	 *                           lsadc_ch1_* = ext_bat_adc_ch (default AUX0 = VBAT_OUT).
	 *    Physical fields:       sadc_aux0_* = SADC_AUX0 (T3), sadc_aux1_* = SADC_AUX1 (V1).
	 */
	int_sadc_ok = (bq25798_read_sadc_battery_mv(bq, bq->int_bat_adc_ch,
				     &state->lsadc_ch0_mv, &state->lsadc_ch0_raw) == 0);
	ext_sadc_ok = (bq25798_read_sadc_battery_mv(bq, bq->ext_bat_adc_ch,
				     &state->lsadc_ch1_mv, &state->lsadc_ch1_raw) == 0);

	if (bq->int_bat_adc_ch == 0U) {
		state->sadc_aux0_mv  = state->lsadc_ch0_mv;
		state->sadc_aux0_raw = state->lsadc_ch0_raw;
	} else if (bq->ext_bat_adc_ch == 0U) {
		state->sadc_aux0_mv  = state->lsadc_ch1_mv;
		state->sadc_aux0_raw = state->lsadc_ch1_raw;
	} else {
		bq25798_read_sadc_battery_mv(bq, 0U, &state->sadc_aux0_mv,
					     &state->sadc_aux0_raw);
	}

	if (bq->int_bat_adc_ch == 1U) {
		state->sadc_aux1_mv  = state->lsadc_ch0_mv;
		state->sadc_aux1_raw = state->lsadc_ch0_raw;
	} else if (bq->ext_bat_adc_ch == 1U) {
		state->sadc_aux1_mv  = state->lsadc_ch1_mv;
		state->sadc_aux1_raw = state->lsadc_ch1_raw;
	} else {
		bq25798_read_sadc_battery_mv(bq, 1U, &state->sadc_aux1_mv,
					     &state->sadc_aux1_raw);
	}

	state->usb_present = state->ac1_present || (adc_active && vac1_mv >= 4000U);

	/*
	 * Never allow stale 192ms-sweep BQ25798 ADC registers (when !adc_active,
	 * EN_HIZ=1, or right after CHRG_EN=0 + FORCE_IBATDIS discharges empty
	 * CON8 to 0V) to mask instantaneous X2000 SADC readings.
	 */
	if (ext_sadc_ok && (state->ctrl_0 & BQ25798_EN_HIZ) &&
	    abs((int)vac2_mv - (int)state->lsadc_ch1_mv) > 600)
		state->ext_bat_mv = state->lsadc_ch1_mv;
	else if (adc_active && vac2_mv >= 3000U)
		state->ext_bat_mv = vac2_mv;
	else if (ext_sadc_ok)
		state->ext_bat_mv = state->lsadc_ch1_mv;
	else
		state->ext_bat_mv = adc_active ? vac2_mv : 0U;

	state->ext_bat_present = state->ac2_present || (state->ext_bat_mv >= 5000U);

	if (int_sadc_ok &&
	    (!(state->ctrl_0 & BQ25798_CHRG_EN) ||
	     (state->ctrl_0 & BQ25798_EN_HIZ)) &&
	    abs((int)vbat_mv - (int)state->lsadc_ch0_mv) > 600)
		state->int_bat_mv = state->lsadc_ch0_mv;
	else if (adc_active && vbat_mv >= 3000U)
		state->int_bat_mv = vbat_mv;
	else if (int_sadc_ok)
		state->int_bat_mv = state->lsadc_ch0_mv;
	else
		state->int_bat_mv = adc_active ? vbat_mv : 0U;

	/* Empty-bay VBAT_OVP detection (empty bay has ~0mA current, never >30mA) */
	if ((state->ctrl_0 & BQ25798_CHRG_EN) && ibat_ma < 30 &&
	    ((state->fault_0 & BQ25798_VBAT_OVP_STAT) ||
	     (bq->latched_fault_flag_0 & BQ25798_VBAT_OVP_STAT))) {
		state->int_bat_present = false;
		bq->int_bat_verified = false;
		bq->empty_bay_latched = true;
	} else if ((state->ctrl_0 & BQ25798_CHRG_EN) && ibat_ma >= 30) {
		bq->latched_fault_flag_0 &= ~BQ25798_VBAT_OVP_STAT;
		state->int_bat_present = (state->int_bat_mv >= 4500U);
		if (state->int_bat_present)
			bq->int_bat_verified = true;
	} else if (!(state->ctrl_0 & BQ25798_CHRG_EN)) {
		state->int_bat_present = (state->int_bat_mv >= 4500U);
		bq->int_bat_verified = state->int_bat_present;
		if (state->int_bat_mv >= 3000U)
			bq->empty_bay_latched = false;
	} else if (bq->uvp_probe_active) {
		state->int_bat_present = false;
	} else {
		if ((bq->int_bat_verified || ibat_ma >= 25) &&
		    state->int_bat_mv >= 4500U &&
		    !(vbat_mv > 8440U && ibat_ma < 15))
			state->int_bat_present = true;
		else
			state->int_bat_present = false;
	}
	state->vbat_present = state->int_bat_present;

	/* Determine active input source supplying the system */
	if (state->ctrl_0 & BQ25798_EN_HIZ) {
		state->active_source = state->int_bat_present ?
				       BQ_ACT_SRC_INT : BQ_ACT_SRC_NONE;
	} else if ((state->ctrl_4 & BQ25798_EN_ACDRV1) && state->usb_present) {
		state->active_source = BQ_ACT_SRC_USB;
	} else if ((state->ctrl_4 & BQ25798_EN_ACDRV2) && state->ext_bat_present) {
		state->active_source = BQ_ACT_SRC_EXT;
	} else if (state->usb_present) {
		state->active_source = BQ_ACT_SRC_USB;
	} else if (state->ext_bat_present) {
		state->active_source = BQ_ACT_SRC_EXT;
	} else if (state->int_bat_present) {
		state->active_source = BQ_ACT_SRC_INT;
	} else {
		state->active_source = BQ_ACT_SRC_NONE;
	}

	bq25798_update_soc_engine_locked(bq, state);
	bq25798_update_charge_status_dev(state->chrg_status);

	return 0;
}

/*
 * Drive BQ25798 /CE (PC14, hardware active-low: physical LOW enables charging,
 * physical HIGH disables charging) regardless of whether DT declares
 * GPIO_ACTIVE_LOW or GPIO_ACTIVE_HIGH.
 */
static void bq25798_set_ce_gpio(struct bq25798_device *bq, bool enable)
{
	int val;

	if (!bq->ce_gpio)
		return;
	val = gpiod_is_active_low(bq->ce_gpio) ? (enable ? 1 : 0)
					       : (enable ? 0 : 1);
	gpiod_set_value_cansleep(bq->ce_gpio, val);
}

/*
 * Synchronize PC14 /CE GPIO and REG0F.EN_CHG so both enable paths match.
 * /CE (PC14) MUST remain inactive (physical HIGH, charging inhibited) until
 * safe 750kHz, 450mA ICHG, 12V VAC_OVP, 8.4V VREG, and TS_IGNORE registers
 * have been written and verified on I2C.
 */
static int bq25798_set_charge_enable(struct bq25798_device *bq, bool enable)
{
	int ret;

	if (enable && !READ_ONCE(bq->safe_regs_verified))
		enable = false;

	if (!enable)
		bq25798_set_ce_gpio(bq, false);

	ret = regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_0,
				 BQ25798_CHRG_EN, enable ? BQ25798_CHRG_EN : 0);
	if (ret) {
		bq25798_set_ce_gpio(bq, false);
		return ret;
	}

	if (enable)
		bq25798_set_ce_gpio(bq, true);

	return 0;
}

static bool bq25798_need_iindpm_write(const struct bq25798_device *bq,
				      const struct bq25798_state *state,
				      u32 target_ma)
{
	u32 target_q = (target_ma / 10U) * 10U;

	if (state->iindpm_ma == target_q)
		return false;

	/*
	 * Hardware ILIM_HIZ divider (R24=127k / R31=100k from REGN 4.6..5.0V)
	 * clamps REG06_07 readback to ~1280..1500 mA whenever EN_EXTILIM=1 and
	 * software writes a higher limit. Skip 1 Hz I2C rewrites once target_q
	 * has already been written and hardware is clamping readback.
	 */
	if ((state->ctrl_5 & BQ25798_EN_EXTILIM) &&
	    bq->last_written_iindpm_ma == target_q &&
	    target_q > state->iindpm_ma &&
	    state->iindpm_ma >= 1200U && state->iindpm_ma <= 1550U)
		return false;

	return true;
}

/* Mini 2S parameters are configured and verified with /CE held disabled. */
static int bq25798_mini_2s_init(struct bq25798_device *bq)
{
	u32 ichg_val, iindpm_val, rb_vreg = 0, rb_ichg = 0;
	unsigned int rb_ctrl1 = 0, rb_ctrl4 = 0, rb_ntc1 = 0;
	u8 buf2[2];
	int ret;

	WRITE_ONCE(bq->safe_regs_verified, false);
	bq25798_set_charge_enable(bq, false);

	/* 1. Set VAC_OVP=12V, VBUS_BACKUP=80%, reset & disable 40s I2C watchdog */
	ret = regmap_write(bq->regmap, BQ25798_CHRG_CTRL_1, MINI_2S_CTRL1_REG);
	if (ret) return ret;

	/* 2. Disable AUTO_INDET_EN (D+/D- are floating TP1/TP2); preserve SDRV bits */
	ret = regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_2,
				 BQ25798_AUTO_INDET_EN, 0);
	if (ret) return ret;
	ret = regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_0,
				 BQ25798_EN_ICO, 0);
	if (ret) return ret;
	ret = regmap_write(bq->regmap, BQ25798_CHRG_CTRL_3, 0x00);
	if (ret) return ret;

	/* 3. Set REG13 Bit 5 (PWM_FREQ) = 1 (750kHz for 2.2uH power inductor L2) */
	ret = regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_4,
				 BQ25798_PWM_FREQ_750KHZ,
				 BQ25798_PWM_FREQ_750KHZ);
	if (ret) return ret;

	/* 4. Enable Ship FET (Q9) presence, IBAT sensing, and polite ILIM_HIZ clamp */
	ret = regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_5,
				 BQ25798_SFET_PRESENT | BQ25798_EN_IBAT |
				 BQ25798_EN_EXTILIM,
				 BQ25798_SFET_PRESENT | BQ25798_EN_IBAT |
				 BQ25798_EN_EXTILIM);
	if (ret) return ret;

	/* 5. Ignore TS thermistor (fixed bias divider on board) */
	ret = regmap_update_bits(bq->regmap, BQ25798_NTC_CTRL_1,
				 BQ25798_TS_IGNORE, BQ25798_TS_IGNORE);
	if (ret) return ret;

	/* 6. Set REG0A (CELL=2S, VRECHG=200mV) FIRST before VSYSMIN/VREG/ICHG */
	ret = regmap_write(bq->regmap, BQ25798_RECHRG_CTRL, MINI_2S_RECHG_REG);
	if (ret) return ret;
	ret = regmap_write(bq->regmap, BQ25798_MIN_SYS_V, MINI_2S_VSYSMIN_REG);
	if (ret) return ret;

	buf2[0] = MINI_2S_VREG_MSB;
	buf2[1] = MINI_2S_VREG_LSB;
	ret = regmap_bulk_write(bq->regmap, BQ25798_CHRG_V_LIM_MSB, buf2, 2);
	if (ret) return ret;

	ret = regmap_write(bq->regmap, BQ25798_INPUT_V_LIM, MINI_2S_VINDPM_USB_REG);
	if (ret) return ret;

	/*
	 * Start at 1000 mA SDP limit during init (CHRG_EN=0, /CE HIGH):
	 * int_bat_present is not yet verified, and clamping to 500 mA on a
	 * battery-less USB-powered board (~2.1 W post-boost, no Supplement Mode)
	 * causes VSYS UVLO brownout during OLED + Wi-Fi + USB-HS bring-up.
	 */
	iindpm_val = ((bq->user_ilim_override && bq->input_limit_ma) ?
		      bq->input_limit_ma : MINI_2S_IINDPM_USB_SDP_MA) / 10U;
	buf2[0] = (u8)((iindpm_val >> 8) & 0xff);
	buf2[1] = (u8)(iindpm_val & 0xff);
	ret = regmap_bulk_write(bq->regmap, BQ25798_INPUT_I_LIM_MSB, buf2, 2);
	if (ret) return ret;
	bq->last_written_iindpm_ma = iindpm_val * 10U;

	ichg_val = (bq->charge_current_ma ? bq->charge_current_ma : 450U) / 10U;
	buf2[0] = (u8)((ichg_val >> 8) & 0xff);
	buf2[1] = (u8)(ichg_val & 0xff);
	ret = regmap_bulk_write(bq->regmap, BQ25798_CHRG_I_LIM_MSB, buf2, 2);
	if (ret) return ret;

	ret = regmap_write(bq->regmap, BQ25798_PRECHRG_CTRL, MINI_2S_PRECHG_REG);
	if (ret) return ret;
	ret = regmap_write(bq->regmap, BQ25798_TERM_CTRL, MINI_2S_TERM_REG);
	if (ret) return ret;
	ret = regmap_write(bq->regmap, BQ25798_TIMER_CTRL, MINI_2S_TIMER_REG);
	if (ret) return ret;

	/*
	 * 7. Mask non-plug interrupts so /INT only pulses on VBUS/AC1/AC2 plug/unplug
	 *    (REG28[2:0] = 0 unmasked; all ADC_DONE, regulation, CHG_STAT, and fault
	 *    oscillation flags masked — 1Hz charge_policy_work polls state cleanly).
	 */
	ret = regmap_write(bq->regmap, BQ25798_CHRG_MSK_0, 0xF8);
	if (ret) return ret;
	ret = regmap_write(bq->regmap, BQ25798_CHRG_MSK_1, 0xFF);
	if (ret) return ret;
	ret = regmap_write(bq->regmap, BQ25798_CHRG_MSK_2, 0xFF);
	if (ret) return ret;
	ret = regmap_write(bq->regmap, BQ25798_CHRG_MSK_3, 0xFF);
	if (ret) return ret;
	ret = regmap_write(bq->regmap, BQ25798_FAULT_MSK_0, 0xFF);
	if (ret) return ret;
	ret = regmap_write(bq->regmap, BQ25798_FAULT_MSK_1, 0xFF);
	if (ret) return ret;

	/* 8. Enable 15-bit continuous ADC (disable unused TS & DP/DM channels) */
	ret = regmap_write(bq->regmap, BQ25798_FN_DISABE_0, BQ25798_TS_ADC_DIS);
	if (ret) return ret;
	ret = regmap_write(bq->regmap, BQ25798_FN_DISABE_1, 0xC0);
	if (ret) return ret;
	ret = regmap_write(bq->regmap, BQ25798_ADC_CTRL, 0x80);
	if (ret) return ret;

	/*
	 * 9. Verify critical safety registers over I2C before permitting /CE
	 *    assertion: 12V VAC_OVP & WD=Dis (REG10), 750kHz PWM (REG13),
	 *    TS_IGNORE (REG18), 2S VREG, and configured ICHG limit.
	 */
	if (regmap_read(bq->regmap, BQ25798_CHRG_CTRL_1, &rb_ctrl1) ||
	    regmap_read(bq->regmap, BQ25798_CHRG_CTRL_4, &rb_ctrl4) ||
	    regmap_read(bq->regmap, BQ25798_NTC_CTRL_1, &rb_ntc1) ||
	    bq25798_read_u16_be(bq, BQ25798_CHRG_V_LIM_MSB, &rb_vreg) ||
	    bq25798_read_u16_be(bq, BQ25798_CHRG_I_LIM_MSB, &rb_ichg)) {
		bq25798_set_charge_enable(bq, false);
		return -EIO;
	}
	if ((rb_ctrl1 & (BQ25798_VAC_OVP_MASK | BQ25798_WATCHDOG_MASK)) !=
	    (BQ25798_VAC_OVP_12V | BQ25798_WATCHDOG_DIS) ||
	    !(rb_ctrl4 & BQ25798_PWM_FREQ_750KHZ) ||
	    !(rb_ntc1 & BQ25798_TS_IGNORE) ||
	    rb_vreg != (((u32)MINI_2S_VREG_MSB << 8) | MINI_2S_VREG_LSB) ||
	    rb_ichg != ichg_val) {
		dev_err(bq->dev,
			"BQ25798 safety register readback mismatch (REG10=0x%02X REG13=0x%02X REG18=0x%02X VREG=%u ICHG=%u!=%u)\n",
			rb_ctrl1, rb_ctrl4, rb_ntc1, rb_vreg, rb_ichg, ichg_val);
		bq25798_set_charge_enable(bq, false);
		return -EIO;
	}

	bq25798_clear_irq_flags(bq);
	bq->latched_fault_flag_0 = 0;
	bq->irq_masked = false;

	ret = bq25798_set_charge_enable(bq, false);
	if (!ret)
		WRITE_ONCE(bq->safe_regs_verified, true);
	return ret;
}

static inline int bq25798_hw_init(struct bq25798_device *bq)
{
	return bq25798_mini_2s_init(bq);
}

/*
 * Pulse REG0F.FORCE_IBATDIS (~30 mA internal BAT discharge sink) for 20 ms
 * after disabling CHRG_EN=0 so empty CON8 (C20+C21 = 20 uF || 502 kOhm)
 * discharges from 8.4 V to 0 V in < 6 ms without disturbing a real 2S cell.
 */
static void bq25798_bleed_ibat_probe_cap(struct bq25798_device *bq)
{
	bq25798_set_charge_enable(bq, false);
	if (regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_0,
			       BQ25798_FORCE_IBATDIS,
			       BQ25798_FORCE_IBATDIS) == 0) {
		usleep_range(20000, 25000);
		regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_0,
				   BQ25798_FORCE_IBATDIS, 0);
	} else {
		usleep_range(20000, 25000);
	}
}

static int bq25798_read_sysfs_str(const char *path, char *buf, size_t bufsz)
{
	struct file *f;
	loff_t pos = 0;
	ssize_t n;

	if (!buf || bufsz < 2)
		return -EINVAL;
	buf[0] = '\0';

	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);

	n = kernel_read(f, buf, bufsz - 1, &pos);
	filp_close(f, NULL);
	if (n < 0) {
		buf[0] = '\0';
		return (int)n;
	}

	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
			 buf[n - 1] == ' '  || buf[n - 1] == '\t'))
		n--;
	buf[n] = '\0';
	return (int)n;
}

static void bq25798_get_udc_usb_status(bool *udc_bound, bool *is_not_attached,
				       bool *is_configured)
{
	char func_buf[64];
	char state_buf[32];
	int func_len, state_len;

	*udc_bound = false;
	*is_not_attached = false;
	*is_configured = false;

	func_len = bq25798_read_sysfs_str(MINI_UDC_FUNCTION_PATH,
					  func_buf, sizeof(func_buf));
	if (func_len > 0 && strcmp(func_buf, "none") != 0)
		*udc_bound = true;

	state_len = bq25798_read_sysfs_str(MINI_UDC_STATE_PATH,
					   state_buf, sizeof(state_buf));
	if (state_len > 0) {
		*is_not_attached = (strcmp(state_buf, "not attached") == 0);
		*is_configured = (strcmp(state_buf, "configured") == 0);
	}
}

static int bq25798_apply_power_policy_locked(struct bq25798_device *bq,
					     unsigned int *next_delay_ms)
{
	struct bq25798_state state;
	unsigned long now = jiffies ? jiffies : 1;
	unsigned int delay_ms = 1000U;
	bool allow_charge = false;
	bool hw_changed = false;
	bool ext_pwr_can_chg = false;
	u8 new_ctrl4;
	int ret;

	ret = bq25798_get_state(bq, &state);
	if (ret) {
		/*
		 * Unpowered I2C NACK (-ENXIO when VBUS=0 & VBAT=0 while X2000
		 * runs from PWR_SYS): inhibit /CE and reset plug/probe/empty-bay
		 * latches so the next power-up or battery insertion probes cleanly.
		 */
		bq25798_set_ce_gpio(bq, false);
		WRITE_ONCE(bq->safe_regs_verified, false);
		bq->state_valid = false;
		bq->prev_ext_pwr_present = false;
		bq->prev_usb_present = false;
		bq->usb_plug_jiffies = 0;
		bq->usb_wall_cand_jiffies = 0;
		bq->usb_wall_cand_polls = 0;
		bq->usb_wall_mode = false;
		bq->uvp_probe_done_for_plug = false;
		bq->empty_bay_latched = false;
		bq->uvp_probe_active = false;
		bq->hold_chg_off_once = false;
		bq->chg_hold_until_jiffies = 0;
		return ret;
	}

	/*
	 * Self-healing IC-reset check: USB_VA R26=6.04kOhm straps POR REG13[5]=0
	 * (1.5MHz, overridden in SW to REG13[5]=1 750kHz for L2=2.2uH); if a
	 * board also has RF-11 (R26=8.2kOhm), REG13[5] straps high at POR and is
	 * not cleared by WATCHDOG or REG_RST (TI DS Table 9-29 p.76). Check all
	 * resettable regs: REG10 (VAC_OVP=12V & WD=Dis), REG18 (TS_IGNORE),
	 * REG03_04 (ICHG), and REG14 (SFET_PRESENT & EN_IBAT), plus REG13[5].
	 */
	if (!READ_ONCE(bq->safe_regs_verified) ||
	    !(state.ctrl_4 & BQ25798_PWM_FREQ_750KHZ) ||
	    (state.ctrl_1 & (BQ25798_VAC_OVP_MASK | BQ25798_WATCHDOG_MASK)) !=
		    (BQ25798_VAC_OVP_12V | BQ25798_WATCHDOG_DIS) ||
	    !(state.ntc_ctrl_1 & BQ25798_TS_IGNORE) ||
	    state.ichg_ma > max(bq->charge_current_ma + 50U, 500U) ||
	    !(state.ctrl_5 & (BQ25798_SFET_PRESENT | BQ25798_EN_IBAT))) {
		dev_warn(bq->dev,
			 "BQ25798 reset/drift detected (REG10=0x%02X REG13=0x%02X REG14=0x%02X REG18=0x%02X ICHG=%umA), re-initializing\n",
			 state.ctrl_1, state.ctrl_4, state.ctrl_5,
			 state.ntc_ctrl_1, state.ichg_ma);
		bq->prev_ext_pwr_present = false;
		bq->usb_wall_mode = false;
		bq->usb_wall_cand_jiffies = 0;
		bq->usb_wall_cand_polls = 0;
		bq->uvp_probe_done_for_plug = false;
		bq->empty_bay_latched = false;
		bq->uvp_probe_active = false;
		bq->hold_chg_off_once = false;
		bq->chg_hold_until_jiffies = 0;
		ret = bq25798_hw_init(bq);
		if (ret)
			return ret;
		ret = bq25798_get_state(bq, &state);
		if (ret)
			return ret;
	}

	/* Keep AUTO_INDET_EN=0 (floating D+/D- TP1/TP2) without clobbering SDRV bits */
	if (state.ctrl_2 & BQ25798_AUTO_INDET_EN) {
		if (regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_2,
				       BQ25798_AUTO_INDET_EN, 0) == 0) {
			state.ctrl_2 &= ~BQ25798_AUTO_INDET_EN;
			hw_changed = true;
		}
	}

	/* Re-unmask plug/unplug IRQ after 1s hardware debounce cooldown */
	if (bq->irq_masked &&
	    time_after_eq(now, bq->last_irq_jiffies + msecs_to_jiffies(1000))) {
		bq25798_clear_irq_flags(bq);
		regmap_write(bq->regmap, BQ25798_CHRG_MSK_0, 0xF8);
		bq->irq_masked = false;
	}

	/*
	 * Recover REG12[7] DIS_ACDRV after transient IBUS_OCP once live
	 * IBUS_OCP_STAT clears so AC1/AC2 (USB / Ext 2S battery) never stay
	 * permanently latched off (TI DS §9.3.13.1.8 p.52).
	 */
	if ((state.ctrl_3 & BQ25798_DIS_ACDRV) &&
	    !(state.fault_0 & BQ25798_IBUS_OCP_STAT)) {
		if (regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_3,
				       BQ25798_DIS_ACDRV, 0) == 0) {
			state.ctrl_3 &= ~BQ25798_DIS_ACDRV;
			hw_changed = true;
		}
	}

	new_ctrl4 = (u8)(state.ctrl_4 | BQ25798_PWM_FREQ_750KHZ);

	switch (bq->power_mode) {
	case BQ_PWR_MODE_INT:
		if (state.int_bat_present) {
			if (state.ctrl_0 & BQ25798_CHRG_EN) {
				bq25798_set_charge_enable(bq, false);
				hw_changed = true;
			}
			if (state.ctrl_3 & BQ25798_PFM_FWD_DIS) {
				regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_3,
						   BQ25798_PFM_FWD_DIS, 0);
			}
			if (state.ctrl_0 & BQ25798_EN_ICO) {
				regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_0,
						   BQ25798_EN_ICO, 0);
				hw_changed = true;
			}
			if (!(state.ctrl_5 & BQ25798_EN_EXTILIM)) {
				regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_5,
						   BQ25798_EN_EXTILIM,
						   BQ25798_EN_EXTILIM);
				hw_changed = true;
			}
			if (!(state.ctrl_0 & BQ25798_EN_HIZ)) {
				regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_0,
						   BQ25798_EN_HIZ, BQ25798_EN_HIZ);
				/*
				 * TI DS §9.3.6.5: EN_HIZ 0->1 clears ADC_EN to 0.
				 * Re-enable 15-bit continuous ADC immediately after
				 * entering HIZ so IBAT/VBAT/VSYS telemetry stays live.
				 */
				regmap_write(bq->regmap, BQ25798_ADC_CTRL, 0x80);
				usleep_range(25000, 35000);
				hw_changed = true;
			} else if (!(state.adc_ctrl & BQ25798_ADC_EN)) {
				regmap_write(bq->regmap, BQ25798_ADC_CTRL, 0x80);
				hw_changed = true;
			}
			if (hw_changed) {
				struct bq25798_state tmp_state;

				if (bq25798_get_state(bq, &tmp_state) == 0) {
					state = tmp_state;
					bq->state_valid = true;
				} else {
					bq->state_valid = false;
				}
			} else {
				bq->state_valid = true;
			}
			bq->prev_ext_pwr_present = false;
			bq->prev_usb_present = false;
			bq->usb_plug_jiffies = 0;
			bq->usb_wall_cand_jiffies = 0;
			bq->usb_wall_cand_polls = 0;
			bq->usb_wall_mode = false;
			bq->hold_chg_off_once = false;
			bq->chg_hold_until_jiffies = 0;
			bq->uvp_probe_active = false;
			bq->state = state;
			bq->state_jiffies = now;
			if (next_delay_ms)
				*next_delay_ms = 1000U;
			return 0;
		}
		fallthrough;
	case BQ_PWR_MODE_AUTO:
		if (state.ctrl_0 & BQ25798_EN_HIZ) {
			regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_0,
					   BQ25798_EN_HIZ, 0);
			hw_changed = true;
		}
		if (state.usb_present && !(state.ctrl_4 & BQ25798_EN_ACDRV1)) {
			u32 default_usb_ilim = state.int_bat_present ?
					       MINI_2S_IINDPM_USB_ENUM_MA :
					       MINI_2S_IINDPM_USB_SDP_MA;
			u32 init_usb_ilim = (bq->user_ilim_override && bq->input_limit_ma) ?
					    bq->input_limit_ma : default_usb_ilim;

			/*
			 * Pre-clamp USB input before closing ACDRV1 FETs:
			 * 500 mA when internal 2S battery can provide Supplement Mode,
			 * 1000 mA on battery-less boards to prevent VSYS UVLO brownout.
			 */
			if (!(state.ctrl_5 & BQ25798_EN_EXTILIM)) {
				regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_5,
						   BQ25798_EN_EXTILIM,
						   BQ25798_EN_EXTILIM);
				state.ctrl_5 |= BQ25798_EN_EXTILIM;
			}
			if (state.ctrl_0 & BQ25798_EN_ICO) {
				regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_0,
						   BQ25798_EN_ICO, 0);
				state.ctrl_0 &= ~BQ25798_EN_ICO;
			}
			if (state.vindpm_mv != MINI_2S_VINDPM_USB_MV)
				regmap_write(bq->regmap, BQ25798_INPUT_V_LIM,
					     MINI_2S_VINDPM_USB_REG);
			if (bq25798_need_iindpm_write(bq, &state, init_usb_ilim))
				bq25798_set_input_curr_lim(bq, (int)(init_usb_ilim * 1000U));
			state.vindpm_mv = MINI_2S_VINDPM_USB_MV;
			state.iindpm_ma = init_usb_ilim;
			new_ctrl4 = (new_ctrl4 & ~BQ25798_EN_ACDRV2) |
				    BQ25798_EN_ACDRV1;
			regmap_write(bq->regmap, BQ25798_CHRG_CTRL_4, new_ctrl4);
			state.active_source = BQ_ACT_SRC_USB;
			hw_changed = true;
		} else if (!state.usb_present && state.ext_bat_present &&
			   !(state.ctrl_4 & BQ25798_EN_ACDRV2)) {
			new_ctrl4 = (new_ctrl4 & ~BQ25798_EN_ACDRV1) |
				    BQ25798_EN_ACDRV2;
			regmap_write(bq->regmap, BQ25798_CHRG_CTRL_4, new_ctrl4);
			state.active_source = BQ_ACT_SRC_EXT;
			hw_changed = true;
		}
		break;

	case BQ_PWR_MODE_USB:
		if (state.ctrl_0 & BQ25798_EN_HIZ) {
			regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_0,
					   BQ25798_EN_HIZ, 0);
			hw_changed = true;
		}
		if (state.usb_present && !(state.ctrl_4 & BQ25798_EN_ACDRV1)) {
			u32 default_usb_ilim = state.int_bat_present ?
					       MINI_2S_IINDPM_USB_ENUM_MA :
					       MINI_2S_IINDPM_USB_SDP_MA;
			u32 init_usb_ilim = (bq->user_ilim_override && bq->input_limit_ma) ?
					    bq->input_limit_ma : default_usb_ilim;

			if (!(state.ctrl_5 & BQ25798_EN_EXTILIM)) {
				regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_5,
						   BQ25798_EN_EXTILIM,
						   BQ25798_EN_EXTILIM);
				state.ctrl_5 |= BQ25798_EN_EXTILIM;
			}
			if (state.ctrl_0 & BQ25798_EN_ICO) {
				regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_0,
						   BQ25798_EN_ICO, 0);
				state.ctrl_0 &= ~BQ25798_EN_ICO;
			}
			if (state.vindpm_mv != MINI_2S_VINDPM_USB_MV)
				regmap_write(bq->regmap, BQ25798_INPUT_V_LIM,
					     MINI_2S_VINDPM_USB_REG);
			if (bq25798_need_iindpm_write(bq, &state, init_usb_ilim))
				bq25798_set_input_curr_lim(bq, (int)(init_usb_ilim * 1000U));
			state.vindpm_mv = MINI_2S_VINDPM_USB_MV;
			state.iindpm_ma = init_usb_ilim;
			new_ctrl4 = (new_ctrl4 & ~BQ25798_EN_ACDRV2) |
				    BQ25798_EN_ACDRV1;
			regmap_write(bq->regmap, BQ25798_CHRG_CTRL_4, new_ctrl4);
			state.active_source = BQ_ACT_SRC_USB;
			hw_changed = true;
		}
		break;

	case BQ_PWR_MODE_EXT:
		if (state.ctrl_0 & BQ25798_EN_HIZ) {
			regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_0,
					   BQ25798_EN_HIZ, 0);
			hw_changed = true;
		}
		if (state.ext_bat_present && !(state.ctrl_4 & BQ25798_EN_ACDRV2)) {
			new_ctrl4 = (new_ctrl4 & ~BQ25798_EN_ACDRV1) |
				    BQ25798_EN_ACDRV2;
			regmap_write(bq->regmap, BQ25798_CHRG_CTRL_4, new_ctrl4);
			state.active_source = BQ_ACT_SRC_EXT;
			hw_changed = true;
		}
		break;
	}

	if (state.usb_present && !bq->prev_usb_present) {
		bq->usb_plug_jiffies = now;
		bq->usb_wall_cand_jiffies = 0;
		bq->usb_wall_cand_polls = 0;
		bq->usb_wall_mode = false;
	} else if (!state.usb_present) {
		bq->usb_plug_jiffies = 0;
		bq->usb_wall_cand_jiffies = 0;
		bq->usb_wall_cand_polls = 0;
		bq->usb_wall_mode = false;
	}
	bq->prev_usb_present = state.usb_present;

	/*
	 * Dynamically maintain VINDPM, IINDPM, EN_EXTILIM, and EN_ICO per active source:
	 * - USB initial plug-in (<5s), unbound UDC boot window, or attach/reset:
	 *     IINDPM = 500mA when internal 2S battery is present (Supplement Mode),
	 *     or 1000mA when battery-less (avoids VSYS UVLO brownout),
	 *     VINDPM = 4600mV, EN_EXTILIM = 1, EN_ICO = 0
	 * - USB host configured (>=5s):
	 *     IINDPM = 1000mA, VINDPM = 4600mV, EN_EXTILIM = 1, EN_ICO = 0
	 * - USB wall adapter (UDC gadget bound AND state == "not attached" continuously >=5s):
	 *     IINDPM = 1600mA, VINDPM = 4500mV, EN_EXTILIM = 0, EN_ICO = 1 (~7.2W)
	 * - Ext 2S 18650 (VAC2):
	 *     IINDPM >= 1300mA, VINDPM = 6000mV, EN_EXTILIM = 1, EN_ICO = 0
	 */
	if (state.active_source == BQ_ACT_SRC_USB) {
		bool udc_bound = false, udc_not_attached = false, udc_configured = false;
		bool want_extilim, want_ico;
		u32 want_vindpm_mv, want_ilim_ma;
		u8 want_vindpm_reg;

		bq25798_get_udc_usb_status(&udc_bound, &udc_not_attached,
					   &udc_configured);
		if (udc_bound && udc_not_attached) {
			if (!bq->usb_wall_cand_jiffies) {
				bq->usb_wall_cand_jiffies = now;
				bq->usb_wall_cand_polls = 1;
			} else {
				bq->usb_wall_cand_polls++;
				if (bq->usb_wall_cand_polls >= 3 &&
				    bq->usb_plug_jiffies &&
				    time_after_eq(now, bq->usb_plug_jiffies +
						  msecs_to_jiffies(MINI_USB_WALL_DEBOUNCE_MS)) &&
				    time_after_eq(now, bq->usb_wall_cand_jiffies +
						  msecs_to_jiffies(MINI_USB_WALL_DEBOUNCE_MS))) {
					bq->usb_wall_mode = true;
				}
			}
		} else {
			bq->usb_wall_cand_jiffies = 0;
			bq->usb_wall_cand_polls = 0;
			bq->usb_wall_mode = false;
		}

		if (bq->user_ilim_override && bq->input_limit_ma) {
			want_ilim_ma = bq->input_limit_ma;
			want_vindpm_mv = bq->usb_wall_mode ?
					 MINI_2S_VINDPM_USB_WALL_MV : MINI_2S_VINDPM_USB_MV;
			want_vindpm_reg = bq->usb_wall_mode ?
					  MINI_2S_VINDPM_USB_WALL_REG : MINI_2S_VINDPM_USB_REG;
			want_extilim = (want_ilim_ma <= 1300U) && !bq->usb_wall_mode;
			want_ico = bq->usb_wall_mode;
		} else if (bq->usb_wall_mode) {
			want_extilim = false;
			want_ico = true;
			want_vindpm_mv = MINI_2S_VINDPM_USB_WALL_MV;
			want_vindpm_reg = MINI_2S_VINDPM_USB_WALL_REG;
			want_ilim_ma = MINI_2S_IINDPM_USB_WALL_MA;
		} else {
			want_extilim = true;
			want_ico = false;
			want_vindpm_mv = MINI_2S_VINDPM_USB_MV;
			want_vindpm_reg = MINI_2S_VINDPM_USB_REG;
			/*
			 * Only clamp to 500 mA pre-enumeration when internal 2S
			 * battery is confirmed present for BQ25798 Supplement Mode;
			 * keep 1000 mA on battery-less USB boards to prevent VSYS UVLO.
			 */
			if (!state.int_bat_present ||
			    (udc_configured && bq->usb_plug_jiffies &&
			     time_after_eq(now, bq->usb_plug_jiffies +
					   msecs_to_jiffies(MINI_USB_WALL_DEBOUNCE_MS))))
				want_ilim_ma = MINI_2S_IINDPM_USB_SDP_MA;
			else
				want_ilim_ma = MINI_2S_IINDPM_USB_ENUM_MA;
		}

		if (!want_ico && (state.ctrl_0 & BQ25798_EN_ICO)) {
			regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_0,
					   BQ25798_EN_ICO, 0);
			state.ctrl_0 &= ~BQ25798_EN_ICO;
			hw_changed = true;
		}
		if (!!(state.ctrl_5 & BQ25798_EN_EXTILIM) != want_extilim) {
			regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_5,
					   BQ25798_EN_EXTILIM,
					   want_extilim ? BQ25798_EN_EXTILIM : 0);
			if (want_extilim)
				state.ctrl_5 |= BQ25798_EN_EXTILIM;
			else
				state.ctrl_5 &= ~BQ25798_EN_EXTILIM;
			hw_changed = true;
		}
		if (state.vindpm_mv != want_vindpm_mv) {
			regmap_write(bq->regmap, BQ25798_INPUT_V_LIM,
				     want_vindpm_reg);
			hw_changed = true;
		}
		if (bq25798_need_iindpm_write(bq, &state, want_ilim_ma)) {
			bq25798_set_input_curr_lim(bq, (int)(want_ilim_ma * 1000U));
			hw_changed = true;
		}
		/* Enable EN_ICO | FORCE_ICO last so BQ25798 starts ICO (AUTO_INDET_EN=0) */
		if (want_ico && !(state.ctrl_0 & BQ25798_EN_ICO)) {
			regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_0,
					   BQ25798_EN_ICO | BQ25798_FORCE_ICO,
					   BQ25798_EN_ICO | BQ25798_FORCE_ICO);
			hw_changed = true;
		}
	} else if (state.active_source == BQ_ACT_SRC_EXT) {
		u32 ext_ilim = max(bq->user_ilim_override ? bq->input_limit_ma : 0U,
				   (u32)MINI_2S_IINDPM_EXT_MA);

		if (state.ctrl_0 & BQ25798_EN_ICO) {
			regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_0,
					   BQ25798_EN_ICO, 0);
			hw_changed = true;
		}
		if (!(state.ctrl_5 & BQ25798_EN_EXTILIM)) {
			regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_5,
					   BQ25798_EN_EXTILIM,
					   BQ25798_EN_EXTILIM);
			state.ctrl_5 |= BQ25798_EN_EXTILIM;
			hw_changed = true;
		}
		if (state.vindpm_mv != MINI_2S_VINDPM_EXT_MV) {
			regmap_write(bq->regmap, BQ25798_INPUT_V_LIM,
				     MINI_2S_VINDPM_EXT_REG);
			hw_changed = true;
		}
		if (bq25798_need_iindpm_write(bq, &state, ext_ilim)) {
			bq25798_set_input_curr_lim(bq, (int)(ext_ilim * 1000U));
			hw_changed = true;
		}
	} else {
		/*
		 * Unplugged: pre-stage polite 500 mA USB defaults only when an
		 * internal battery is present for Supplement Mode; otherwise 1000 mA.
		 */
		u32 default_idle_ilim = state.int_bat_present ?
					MINI_2S_IINDPM_USB_ENUM_MA :
					MINI_2S_IINDPM_USB_SDP_MA;
		u32 idle_ilim = (bq->user_ilim_override && bq->input_limit_ma) ?
				bq->input_limit_ma : default_idle_ilim;

		if (state.ctrl_0 & BQ25798_EN_ICO) {
			regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_0,
					   BQ25798_EN_ICO, 0);
			hw_changed = true;
		}
		if (!(state.ctrl_5 & BQ25798_EN_EXTILIM)) {
			regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_5,
					   BQ25798_EN_EXTILIM,
					   BQ25798_EN_EXTILIM);
			state.ctrl_5 |= BQ25798_EN_EXTILIM;
			hw_changed = true;
		}
		if (state.vindpm_mv != MINI_2S_VINDPM_USB_MV) {
			regmap_write(bq->regmap, BQ25798_INPUT_V_LIM,
				     MINI_2S_VINDPM_USB_REG);
			hw_changed = true;
		}
		if (bq25798_need_iindpm_write(bq, &state, idle_ilim)) {
			bq25798_set_input_curr_lim(bq, (int)(idle_ilim * 1000U));
			hw_changed = true;
		}
	}

	ext_pwr_can_chg = (state.active_source == BQ_ACT_SRC_USB) ||
			  (state.active_source == BQ_ACT_SRC_EXT &&
			   bq->ext_charge_int_en);

	if (ext_pwr_can_chg && !bq->prev_ext_pwr_present) {
		bq->uvp_probe_done_for_plug = false;
		if (state.active_source == BQ_ACT_SRC_USB ||
		    (state.int_bat_mv >= 4500U && !(state.ctrl_0 & BQ25798_CHRG_EN))) {
			bq->hold_chg_off_once = true;
			bq->chg_hold_until_jiffies = now +
				msecs_to_jiffies(MINI_USB_PLUG_HOLD_MS);
		}
	}
	if (!ext_pwr_can_chg) {
		bq->uvp_probe_active = false;
		bq->hold_chg_off_once = false;
		bq->chg_hold_until_jiffies = 0;
	}
	bq->prev_ext_pwr_present = ext_pwr_can_chg;

	/* Poll clear-on-read FAULT_FLAG_0 when charging or probing to catch transient VBAT_OVP */
	if ((state.ctrl_0 & BQ25798_CHRG_EN) || bq->uvp_probe_active) {
		unsigned int ff0 = 0;

		if (regmap_read(bq->regmap, BQ25798_FAULT_FLAG_0, &ff0) == 0)
			bq->latched_fault_flag_0 |= (u8)ff0;
	}

	if ((state.ctrl_0 & BQ25798_CHRG_EN) && state.ibat_adc_ma < 30 &&
	    ((state.fault_0 & BQ25798_VBAT_OVP_STAT) ||
	     (bq->latched_fault_flag_0 & BQ25798_VBAT_OVP_STAT))) {
		/* Empty CON8 bay hit VBAT_OVP: bleed 20 uF cap and latch silent */
		bq->latched_fault_flag_0 &= ~BQ25798_VBAT_OVP_STAT;
		bq->uvp_probe_active = false;
		bq25798_bleed_ibat_probe_cap(bq);
		state.ctrl_0 &= ~BQ25798_CHRG_EN;
		bq->empty_bay_latched = true;
		bq->int_bat_verified = false;
		state.int_bat_present = false;
		allow_charge = false;
		hw_changed = true;
	} else if (bq->uvp_probe_active) {
		if (!ext_pwr_can_chg || !bq->user_charge_enable ||
		    (state.vbat_adc_mv > 8420U && state.ibat_adc_ma < 15)) {
			bq->uvp_probe_active = false;
			if (state.ctrl_0 & BQ25798_CHRG_EN) {
				bq25798_bleed_ibat_probe_cap(bq);
				state.ctrl_0 &= ~BQ25798_CHRG_EN;
				hw_changed = true;
			}
			bq->empty_bay_latched = true;
			bq->int_bat_verified = false;
			state.int_bat_present = false;
			allow_charge = false;
		} else if (time_after_eq(now,
			   bq->uvp_probe_start_jiffies +
			   msecs_to_jiffies(MINI_UVP_PROBE_MS))) {
			u32 check_mv = 0;

			bq->uvp_probe_active = false;
			bq25798_bleed_ibat_probe_cap(bq);
			state.ctrl_0 &= ~BQ25798_CHRG_EN;
			if (bq25798_read_sadc_battery_mv(bq, bq->int_bat_adc_ch,
							 &check_mv, NULL) != 0) {
				/* Fallback to ADC_VBAT only if X2000 SADC fails */
				msleep(200);
				bq25798_read_u16_be(bq, BQ25798_ADC_VBAT_MSB,
						    &check_mv);
			}
			if (check_mv >= 4500U &&
			    !(bq->latched_fault_flag_0 & BQ25798_VBAT_OVP_STAT)) {
				bq->empty_bay_latched = false;
				bq->int_bat_verified = true;
				state.int_bat_present = true;
				allow_charge = true;
			} else {
				bq->empty_bay_latched = true;
				bq->int_bat_verified = false;
				state.int_bat_present = false;
				allow_charge = false;
			}
			hw_changed = true;
		} else {
			allow_charge = true;
			delay_ms = 250U;
		}
	} else if (ext_pwr_can_chg && bq->user_charge_enable) {
		if (bq->hold_chg_off_once && bq->chg_hold_until_jiffies &&
		    time_before(now, bq->chg_hold_until_jiffies)) {
			/*
			 * Hold CHRG_EN=0 for 1500ms on USB plug-in so PC USB 2.0
			 * enumeration never suffers VBUS droop or cable GND bounce,
			 * while also capturing clean V_rest.
			 */
			unsigned int rem_ms = jiffies_to_msecs(
				bq->chg_hold_until_jiffies - now);

			allow_charge = false;
			delay_ms = clamp(rem_ms, 50U, MINI_USB_PLUG_HOLD_MS);
		} else {
			bq->hold_chg_off_once = false;
			bq->chg_hold_until_jiffies = 0;
			if (state.int_bat_present) {
				allow_charge = true;
			} else if (!bq->empty_bay_latched && !bq->uvp_probe_done_for_plug) {
				/* Single 1500ms 100mA IBAT_SHORT wake-up probe after plug hold */
				bq->latched_fault_flag_0 = 0;
				bq->uvp_probe_active = true;
				bq->uvp_probe_done_for_plug = true;
				bq->uvp_probe_start_jiffies = now;
				allow_charge = true;
				delay_ms = 250U;
			}
		}
	}

	/* Disable forward PFM during active charging for termination accuracy; re-enable once full/idle */
	{
		bool want_pwm = allow_charge &&
				(state.chrg_status != BQ25798_TERM_CHRG);

		if (!!(state.ctrl_3 & BQ25798_PFM_FWD_DIS) != want_pwm) {
			regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_3,
					   BQ25798_PFM_FWD_DIS,
					   want_pwm ? BQ25798_PFM_FWD_DIS : 0);
		}
	}

	if (!!(state.ctrl_0 & BQ25798_CHRG_EN) != allow_charge) {
		bq25798_set_charge_enable(bq, allow_charge);
		hw_changed = true;
	}

	if (hw_changed) {
		struct bq25798_state tmp_state;

		if (bq25798_get_state(bq, &tmp_state) == 0) {
			state = tmp_state;
			bq->state_valid = true;
		} else {
			bq->state_valid = false;
		}
	} else {
		bq->state_valid = true;
	}

	bq->state = state;
	bq->state_jiffies = now;
	if (next_delay_ms)
		*next_delay_ms = delay_ms;
	return 0;
}

static int bq25798_get_state_cached_locked(struct bq25798_device *bq,
					   struct bq25798_state *state)
{
	int ret;

	if (bq->state_valid &&
	    time_before(jiffies, bq->state_jiffies + msecs_to_jiffies(250))) {
		*state = bq->state;
		return 0;
	}
	ret = bq25798_get_state(bq, state);
	if (!ret) {
		bq->state = *state;
		bq->state_jiffies = jiffies;
		bq->state_valid = true;
	}
	return ret;
}

static bool bq25798_meaningful_diff(const struct bq25798_state *a,
				    const struct bq25798_state *b)
{
	return (a->chrg_status != b->chrg_status ||
		a->chrg_fault != b->chrg_fault ||
		a->online != b->online ||
		a->usb_present != b->usb_present ||
		a->int_bat_present != b->int_bat_present ||
		a->ext_bat_present != b->ext_bat_present ||
		a->active_source != b->active_source ||
		a->disp_src != b->disp_src ||
		a->health != b->health ||
		a->fault_0 != b->fault_0 ||
		a->fault_1 != b->fault_1 ||
		a->chrg_type != b->chrg_type ||
		a->capacity != b->capacity);
}

static void bq25798_charge_policy_work(struct work_struct *work)
{
	struct bq25798_device *bq =
		container_of(to_delayed_work(work), struct bq25798_device,
			     charge_policy_work);
	struct bq25798_state prev_state, new_state;
	unsigned int delay_ms = 1000U;
	bool had_prev;
	int ret;

	mutex_lock(&bq->lock);
	if (bq->removing || bq->suspended) {
		mutex_unlock(&bq->lock);
		return;
	}
	had_prev = bq->state_valid;
	prev_state = bq->state;
	ret = bq25798_apply_power_policy_locked(bq, &delay_ms);
	new_state = bq->state;
	if (!bq->removing && !bq->suspended)
		schedule_delayed_work(&bq->charge_policy_work,
				      msecs_to_jiffies(delay_ms));
	mutex_unlock(&bq->lock);

	if (!ret && had_prev && !READ_ONCE(bq->removing) &&
	    bq25798_meaningful_diff(&prev_state, &new_state))
		bq25798_notify_psy(bq);
}

static int bq25798_charger_set_property(struct power_supply *psy,
		enum power_supply_property prop,
		const union power_supply_propval *val)
{
	struct bq25798_device *bq = power_supply_get_drvdata(psy);
	unsigned int delay_ms = 1000U;
	int ret = -EINVAL;

	switch (prop) {
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		mutex_lock(&bq->lock);
		if (bq->removing) {
			mutex_unlock(&bq->lock);
			return -ENODEV;
		}
		ret = bq25798_set_input_curr_lim(bq, val->intval);
		if (!ret) {
			bq->input_limit_ma = (u32)(val->intval / 1000);
			bq->user_ilim_override = true;
			bq->state_valid = false;
		}
		mutex_unlock(&bq->lock);
		break;
	case POWER_SUPPLY_PROP_STATUS:
		mutex_lock(&bq->lock);
		if (bq->removing) {
			mutex_unlock(&bq->lock);
			return -ENODEV;
		}
		if (val->intval == POWER_SUPPLY_STATUS_CHARGING ||
		    val->intval == POWER_SUPPLY_STATUS_FULL) {
			bq->user_charge_enable = true;
			ret = bq25798_apply_power_policy_locked(bq, &delay_ms);
		} else {
			bq->user_charge_enable = false;
			bq->hold_chg_off_once = false;
			bq->chg_hold_until_jiffies = 0;
			ret = bq25798_apply_power_policy_locked(bq, &delay_ms);
		}
		if (!ret && !bq->removing)
			mod_delayed_work(system_wq, &bq->charge_policy_work,
					 msecs_to_jiffies(delay_ms));
		mutex_unlock(&bq->lock);
		break;
	default:
		return -EINVAL;
	}

	return ret;
}

static int bq25798_battery_set_property(struct power_supply *psy,
		enum power_supply_property prop,
		const union power_supply_propval *val)
{
	struct bq25798_device *bq = power_supply_get_drvdata(psy);
	int ret = -EINVAL;

	mutex_lock(&bq->lock);
	if (bq->removing) {
		mutex_unlock(&bq->lock);
		return -ENODEV;
	}

	switch (prop) {
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		ret = bq25798_set_chrg_volt(bq, val->intval);
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		ret = bq25798_set_ichrg_curr(bq, val->intval);
		if (!ret)
			bq->charge_current_ma = clamp_t(u32,
				(u32)max(val->intval, 0) / 1000U, 50U, 1500U);
		break;
	case POWER_SUPPLY_PROP_PRECHARGE_CURRENT:
		ret = bq25798_set_prechrg_curr(bq, val->intval);
		break;
	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
		ret = bq25798_set_term_curr(bq, val->intval);
		break;
	default:
		ret = -EINVAL;
		break;
	}
	if (!ret)
		bq->state_valid = false;
	mutex_unlock(&bq->lock);

	return ret;
}

static int bq25798_charger_get_property(struct power_supply *psy,
				enum power_supply_property psp,
				union power_supply_propval *val)
{
	struct bq25798_device *bq = power_supply_get_drvdata(psy);
	struct bq25798_state state;
	int ret = 0;

	mutex_lock(&bq->lock);
	if (bq->removing) {
		mutex_unlock(&bq->lock);
		return -ENODEV;
	}
	ret = bq25798_get_state_cached_locked(bq, &state);
	mutex_unlock(&bq->lock);
	if (ret)
		return ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		if ((!state.usb_present && !state.ext_bat_present) ||
		    state.active_source == BQ_ACT_SRC_INT ||
		    state.chrg_type == BQ25798_OTG_MODE)
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		else if (state.chrg_status == BQ25798_TERM_CHRG)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else if (state.chrg_status != BQ25798_NOT_CHRGING)
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		break;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		switch (state.chrg_status) {
		case BQ25798_TRICKLE_CHRG:
			val->intval = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
			break;
		case BQ25798_PRECHRG:
			val->intval = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
			break;
		case BQ25798_FAST_CHRG:
			val->intval = POWER_SUPPLY_CHARGE_TYPE_FAST;
			break;
		case BQ25798_TAPER_CHRG:
			//val->intval = POWER_SUPPLY_CHARGE_TYPE_STANDARD;
			val->intval =POWER_SUPPLY_CHARGE_TYPE_FAST;
			break;
		case BQ25798_TOP_OFF_CHRG:
			val->intval = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
			break;
		case BQ25798_NOT_CHRGING:
			val->intval = POWER_SUPPLY_CHARGE_TYPE_NONE;
			break;
		default:
			val->intval = POWER_SUPPLY_CHARGE_TYPE_UNKNOWN;
		}
		break;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = BQ25798_MANUFACTURER;
		break;

	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = BQ25798_NAME;
		break;

	/* Mini wiring: VAC2 is VBAT_OUT (external battery input). */
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = state.ac2_present;
		break;
	/* Mini wiring: online when either USB (VAC1) or Ext 2S (VAC2) supplies power. */
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = (state.usb_present || state.ext_bat_present) ? 1 : 0;
		break;
	case POWER_SUPPLY_PROP_USB_TYPE:
		if (!state.chrg_type) {
			val->intval = POWER_SUPPLY_USB_TYPE_UNKNOWN;
			break;
		}
		switch (state.chrg_type) {
		case BQ25798_USB_SDP:
			val->intval = POWER_SUPPLY_USB_TYPE_SDP;
			break;
		case BQ25798_USB_CDP:
			val->intval = POWER_SUPPLY_USB_TYPE_CDP;
			break;
		case BQ25798_USB_DCP:
			val->intval = POWER_SUPPLY_USB_TYPE_DCP;
			break;
		case BQ25798_OTG_MODE:
			val->intval = POWER_SUPPLY_USB_TYPE_ACA;
			break;

		default:
			val->intval = POWER_SUPPLY_USB_TYPE_UNKNOWN;
			break;
		}
		break;

	case POWER_SUPPLY_PROP_HEALTH:
		if ((state.fault_1 & (BQ25798_OTG_OVP | BQ25798_VSYS_OVP)) ||
		    (state.fault_0 & (BQ25798_VBUS_OVP_STAT | BQ25798_VBAT_OVP_STAT |
				      BQ25798_VAC1_OVP_STAT | BQ25798_VAC2_OVP_STAT)))
			val->intval = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		else if ((state.fault_0 & (BQ25798_IBUS_OCP_STAT | BQ25798_IBAT_OCP_STAT |
					   BQ25798_CONV_OCP_STAT)) ||
			 (state.fault_1 & BQ25798_VSYS_SHORT_STAT))
			val->intval = POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
		else if (state.fault_1 & BQ25798_TSHUT_STAT)
			val->intval = POWER_SUPPLY_HEALTH_OVERHEAT;
		else
			val->intval = POWER_SUPPLY_HEALTH_GOOD;

		switch (state.health) {
		case BQ25798_TEMP_HOT:
		case BQ25798_TEMP_WARM:
			val->intval = POWER_SUPPLY_HEALTH_OVERHEAT;
			break;
		case BQ25798_TEMP_COOL:
		case BQ25798_TEMP_COLD:
			val->intval = POWER_SUPPLY_HEALTH_COLD;
			break;
		}
		break;

	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = state.vbus_adc;
		break;

	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = state.ibus_adc;
		break;
#if 0
	case POWER_SUPPLY_PROP_INPUT_VOLTAGE_LIMIT:
		ret = bq25798_get_input_volt_lim(bq);
		if (ret < 0)
			return ret;

		val->intval = ret;
		break;
#endif
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		mutex_lock(&bq->lock);
		if (bq->removing) {
			mutex_unlock(&bq->lock);
			return -ENODEV;
		}
		ret = bq25798_get_input_curr_lim(bq);
		mutex_unlock(&bq->lock);
		if (ret < 0)
			return ret;

		val->intval = ret;
		ret = 0;
		break;
	default:
		return -EINVAL;
	}

	return ret;
}

static int bq25798_battery_get_property(struct power_supply *psy,
				       enum power_supply_property psp,
				       union power_supply_propval *val)
{
	struct bq25798_device *bq = power_supply_get_drvdata(psy);
	struct bq25798_state state;
	int ret = 0;

	mutex_lock(&bq->lock);
	if (bq->removing) {
		mutex_unlock(&bq->lock);
		return -ENODEV;
	}
	ret = bq25798_get_state_cached_locked(bq, &state);
	mutex_unlock(&bq->lock);
	if (ret)
		return ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		if (state.chrg_status == BQ25798_TERM_CHRG)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else if (state.chrg_status != BQ25798_NOT_CHRGING)
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else if (state.active_source == BQ_ACT_SRC_INT ||
			 (!state.usb_present && !state.ext_bat_present))
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = state.int_bat_present || state.ext_bat_present;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = state.capacity;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = state.voltage_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		if (state.disp_src == BQ_DISP_BAT_EXT)
			val->intval = (state.active_source == BQ_ACT_SRC_EXT) ?
				      -state.ibus_adc : 0;
		else
			val->intval = state.ibat_adc;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		mutex_lock(&bq->lock);
		if (bq->removing) {
			mutex_unlock(&bq->lock);
			return -ENODEV;
		}
		ret = bq25798_get_ichg_curr(bq);
		mutex_unlock(&bq->lock);
		if (ret < 0)
			return ret;

		val->intval = ret;
		ret = 0;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
		val->intval = bq->init_data.max_ichg;
		break;

	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		mutex_lock(&bq->lock);
		if (bq->removing) {
			mutex_unlock(&bq->lock);
			return -ENODEV;
		}
		ret = bq25798_get_chrg_volt(bq);
		mutex_unlock(&bq->lock);
		if (ret < 0)
			return ret;

		val->intval = ret;
		ret = 0;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX:
		val->intval = bq->init_data.max_vreg;
		break;

	case POWER_SUPPLY_PROP_PRECHARGE_CURRENT:
		mutex_lock(&bq->lock);
		if (bq->removing) {
			mutex_unlock(&bq->lock);
			return -ENODEV;
		}
		ret = bq25798_get_prechrg_curr(bq);
		mutex_unlock(&bq->lock);
		if (ret < 0)
			return ret;

		val->intval = ret;
		ret = 0;
		break;
	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
		mutex_lock(&bq->lock);
		if (bq->removing) {
			mutex_unlock(&bq->lock);
			return -ENODEV;
		}
		ret = bq25798_get_term_curr(bq);
		mutex_unlock(&bq->lock);
		if (ret < 0)
			return ret;

		val->intval = ret;
		ret = 0;
		break;
	default:
		return -EINVAL;
	}

	return ret;
}

static irqreturn_t bq25798_irq_handler_thread(int irq, void *private)
{
	struct bq25798_device *bq = private;

	/*
	 * Mask BQ25798 /INT at chip level immediately (preventing >1Hz IRQ storm
	 * on contact bounce / brownout) and schedule policy work in 50ms.
	 * apply_power_policy_locked() re-unmasks CHRG_MSK_0=0xF8 after 1000ms.
	 */
	mutex_lock(&bq->lock);
	if (bq->removing || bq->suspended) {
		mutex_unlock(&bq->lock);
		return IRQ_HANDLED;
	}
	regmap_write(bq->regmap, BQ25798_CHRG_MSK_0, 0xFF);
	bq25798_clear_irq_flags(bq);
	bq->irq_masked = true;
	bq->last_irq_jiffies = jiffies ? jiffies : 1;
	mod_delayed_work(system_wq, &bq->charge_policy_work,
			 msecs_to_jiffies(50));
	mutex_unlock(&bq->lock);

	return IRQ_HANDLED;
}

static enum power_supply_property bq25798_power_supply_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_MANUFACTURER,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	//POWER_SUPPLY_PROP_INPUT_VOLTAGE_LIMIT,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_USB_TYPE,
};

static enum power_supply_property bq25798_battery_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_PRECHARGE_CURRENT,
	POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT,
};

static char *bq25798_charger_supplied_to[] = {
	"main-battery",
};

static int bq25798_property_is_writeable(struct power_supply *psy,
					 enum power_supply_property prop)
{
	switch (prop) {
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
	case POWER_SUPPLY_PROP_PRECHARGE_CURRENT:
	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
	//case POWER_SUPPLY_PROP_INPUT_VOLTAGE_LIMIT:
		return true;
	case POWER_SUPPLY_PROP_STATUS:
		return psy && psy->desc &&
		       psy->desc->type == POWER_SUPPLY_TYPE_USB;
	default:
		return false;
	}
}

static const struct power_supply_desc bq25798_power_supply_desc = {
	.name = "bq25798-charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = bq25798_usb_type,
	.num_usb_types = ARRAY_SIZE(bq25798_usb_type),
	.properties = bq25798_power_supply_props,
	.num_properties = ARRAY_SIZE(bq25798_power_supply_props),
	.get_property = bq25798_charger_get_property,
	.set_property = bq25798_charger_set_property,
	.property_is_writeable = bq25798_property_is_writeable,
};

static const struct power_supply_desc bq25798_battery_desc = {
	.name = "bq25798-battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.get_property = bq25798_battery_get_property,
	.set_property = bq25798_battery_set_property,
	.properties = bq25798_battery_props,
	.num_properties = ARRAY_SIZE(bq25798_battery_props),
	.property_is_writeable = bq25798_property_is_writeable,
};

static bool __maybe_unused bq25798_is_volatile_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case BQ25798_ICO_I_LIM...BQ25798_FAULT_FLAG_1:
	case BQ25798_ADC_CTRL...BQ25798_ADC_DM:
	case BQ25798_CHRG_CTRL_0:
	
		return true;
	default:
		return false;
	}
}

static const struct regmap_config bq25798_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,

	.max_register = BQ25798_PART_INFO,
	.cache_type = REGCACHE_NONE,
};

static int bq25798_power_supply_init(struct bq25798_device *bq,
							struct device *dev)
{
	struct power_supply_config psy_cfg = { .drv_data = bq,
						.of_node = dev->of_node, };

	psy_cfg.supplied_to = bq25798_charger_supplied_to;
	psy_cfg.num_supplicants = ARRAY_SIZE(bq25798_charger_supplied_to);

	bq->charger = devm_power_supply_register(bq->dev,
						 &bq25798_power_supply_desc,
						 &psy_cfg);
	if (IS_ERR(bq->charger)) {
		bq->charger = NULL;
		return -EINVAL;
	}

	bq->battery = devm_power_supply_register(bq->dev,
						      &bq25798_battery_desc,
						      &psy_cfg);
	if (IS_ERR(bq->battery)) {
		bq->battery = NULL;
		return -EINVAL;
	}
	return 0;
}

static int bq25798_parse_dt(struct bq25798_device *bq)
{
	int ret;

	ret = device_property_read_u32(bq->dev, "watchdog-timer",
				       &bq->watchdog_timer);
	if (ret)
		bq->watchdog_timer = BQ25798_WATCHDOG_DIS;

	if (bq->watchdog_timer > BQ25798_WATCHDOG_MAX)
		return -EINVAL;

	ret = device_property_read_u32(bq->dev,
				       "input-voltage-limit-microvolt",
				       &bq->init_data.vlim);
	if (ret)
		bq->init_data.vlim = BQ25798_VINDPM_V_MAX_uV;

	if (bq->init_data.vlim > BQ25798_VINDPM_V_MAX_uV ||
	    bq->init_data.vlim < BQ25798_VINDPM_V_MIN_uV)
		return -EINVAL;

	ret = device_property_read_u32(bq->dev,
				       "input-current-limit-microamp",
				       &bq->init_data.ilim);
	if (ret)
		bq->init_data.ilim = BQ25798_IINDPM_I_MIN_uA;
	if (bq->init_data.ilim > BQ25798_IINDPM_I_MAX_uA ||
	    bq->init_data.ilim < BQ25798_IINDPM_I_MIN_uA)
		return -EINVAL;

	/*
	 * Authoritative schematic SADC channel mapping:
	 *   - Internal 2S 16340 (BAT_IN):  USB CON7.8 -> CNT CON6.8 -> CNT CON1.63
	 *                                  <-> MB CON5.37 (37+63=100) -> SADC_AUX1 (ch 1)
	 *   - External 2S 18650 (VBAT_OUT): USB CON7.9 -> CNT CON6.9 -> CNT CON1.61
	 *                                  <-> MB CON5.39 (39+61=100) -> SADC_AUX0 (ch 0)
	 */
	ret = device_property_read_u32(bq->dev, "ti,int-bat-adc-channel",
				       &bq->int_bat_adc_ch);
	if (ret)
		bq->int_bat_adc_ch = BQ25798_DEFAULT_INT_ADC_CH;
	if (bq->int_bat_adc_ch > 5U) {
		dev_warn(bq->dev, "Invalid ti,int-bat-adc-channel=%u, using %u\n",
			 bq->int_bat_adc_ch, BQ25798_DEFAULT_INT_ADC_CH);
		bq->int_bat_adc_ch = BQ25798_DEFAULT_INT_ADC_CH;
	}

	ret = device_property_read_u32(bq->dev, "ti,ext-bat-adc-channel",
				       &bq->ext_bat_adc_ch);
	if (ret)
		bq->ext_bat_adc_ch = BQ25798_DEFAULT_EXT_ADC_CH;
	if (bq->ext_bat_adc_ch > 5U) {
		dev_warn(bq->dev, "Invalid ti,ext-bat-adc-channel=%u, using %u\n",
			 bq->ext_bat_adc_ch, BQ25798_DEFAULT_EXT_ADC_CH);
		bq->ext_bat_adc_ch = BQ25798_DEFAULT_EXT_ADC_CH;
	}

	/* Optional module_param overrides (default -1 = keep DT/default) */
	if (int_adc_ch >= 0 && int_adc_ch <= 5) {
		dev_info(bq->dev, "Overriding int_bat_adc_ch via module_param: AUX%d\n",
			 int_adc_ch);
		bq->int_bat_adc_ch = (u32)int_adc_ch;
	} else if (int_adc_ch != -1) {
		dev_warn(bq->dev, "Ignoring out-of-range module_param int_adc_ch=%d\n",
			 int_adc_ch);
	}

	if (ext_adc_ch >= 0 && ext_adc_ch <= 5) {
		dev_info(bq->dev, "Overriding ext_bat_adc_ch via module_param: AUX%d\n",
			 ext_adc_ch);
		bq->ext_bat_adc_ch = (u32)ext_adc_ch;
	} else if (ext_adc_ch != -1) {
		dev_warn(bq->dev, "Ignoring out-of-range module_param ext_adc_ch=%d\n",
			 ext_adc_ch);
	}

	ret = device_property_read_u32(bq->dev, "ti,adc-divider-high-kohm",
				       &bq->adc_div_high_kohm);
	if (ret)
		bq->adc_div_high_kohm = BQ25798_DEFAULT_DIV_HIGH_KOHM;

	ret = device_property_read_u32(bq->dev, "ti,adc-divider-low-kohm",
				       &bq->adc_div_low_kohm);
	if (ret || bq->adc_div_low_kohm == 0U)
		bq->adc_div_low_kohm = BQ25798_DEFAULT_DIV_LOW_KOHM;

	return 0;
}

static int bq25798_refresh_state(struct bq25798_device *bq,
				 struct bq25798_state *state)
{
	int ret;

	if (!bq)
		return -ENODEV;
	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	if (bq->removing) {
		mutex_unlock(&bq->lock);
		return -ENODEV;
	}
	ret = bq25798_get_state_cached_locked(bq, state);
	mutex_unlock(&bq->lock);
	return ret;
}

static ssize_t charge_status_read(struct file *file, char __user *buf,
				  size_t count, loff_t *offset)
{
	struct bq25798_state st;
	unsigned long irqflags;
	char status_byte;
	int ret;

	if (count < 1)
		return -EINVAL;

	ret = bq25798_refresh_state(bq, &st);
	if (ret)
		return ret;

	spin_lock_irqsave(&charge_status_lock, irqflags);
	status_byte = (char)((st.chrg_status >> 5) & 0x7);
	chrg_stat_1_now = (int)status_byte;
	data_available = 0;
	spin_unlock_irqrestore(&charge_status_lock, irqflags);

	if (copy_to_user(buf, &status_byte, 1))
		return -EFAULT;

	return 1;
}

static int charge_status_open(struct inode *inode, struct file *file)
{
	return 0;
}

static __poll_t charge_status_poll(struct file *filp, poll_table *wait)
{
	unsigned long irqflags;
	__poll_t mask = 0;

	poll_wait(filp, &read_queue, wait);

	spin_lock_irqsave(&charge_status_lock, irqflags);
	if (data_available)
		mask |= EPOLLIN | EPOLLRDNORM;
	spin_unlock_irqrestore(&charge_status_lock, irqflags);

	return mask;
}

static const struct file_operations charge_status_fops = {
	.owner = THIS_MODULE,
	.open  = charge_status_open,
	.read  = charge_status_read,
	.poll  = charge_status_poll,
};

static struct miscdevice charge_status_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name  = DEVICE_NAME,
	.fops  = &charge_status_fops,
};

#define BQ25798_STATE_RO_ATTR(_name, _field, _fmt)			\
static ssize_t _name##_show(struct device *dev,				\
			    struct device_attribute *attr, char *buf)	\
{									\
	struct bq25798_state st;					\
	int ret = bq25798_refresh_state(bq, &st);			\
	if (ret)							\
		return ret;						\
	return scnprintf(buf, PAGE_SIZE, _fmt "\n", st._field);		\
}									\
static DEVICE_ATTR_RO(_name)

BQ25798_STATE_RO_ATTR(capacity,          capacity,          "%u");
BQ25798_STATE_RO_ATTR(voltage_mv,        voltage_mv,        "%u");
BQ25798_STATE_RO_ATTR(int_bat_capacity,  int_bat_capacity,  "%u");
BQ25798_STATE_RO_ATTR(ext_bat_capacity,  ext_bat_capacity,  "%u");
BQ25798_STATE_RO_ATTR(int_bat_mv,        int_bat_mv,        "%u");
BQ25798_STATE_RO_ATTR(int_bat_vocv_mv,   int_vocv_mv,       "%u");
BQ25798_STATE_RO_ATTR(ext_bat_mv,        ext_bat_mv,        "%u");
BQ25798_STATE_RO_ATTR(vbat_adc_mv,       vbat_adc_mv,       "%u");
BQ25798_STATE_RO_ATTR(vac1_adc_mv,       vac1_adc_mv,       "%u");
BQ25798_STATE_RO_ATTR(usb_mv,            vac1_adc_mv,       "%u");
BQ25798_STATE_RO_ATTR(vac2_adc_mv,       vac2_adc_mv,       "%u");
BQ25798_STATE_RO_ATTR(vbus_mv,           vbus_adc_mv,       "%u");
BQ25798_STATE_RO_ATTR(vsys_mv,           vsys_adc_mv,       "%u");
BQ25798_STATE_RO_ATTR(lsadc_ch0_mv,      lsadc_ch0_mv,      "%u");
BQ25798_STATE_RO_ATTR(lsadc_ch1_mv,      lsadc_ch1_mv,      "%u");
BQ25798_STATE_RO_ATTR(lsadc_ch0_raw,     lsadc_ch0_raw,     "%u");
BQ25798_STATE_RO_ATTR(lsadc_ch1_raw,     lsadc_ch1_raw,     "%u");
BQ25798_STATE_RO_ATTR(sadc_aux0_mv,      sadc_aux0_mv,      "%u");
BQ25798_STATE_RO_ATTR(sadc_aux1_mv,      sadc_aux1_mv,      "%u");
BQ25798_STATE_RO_ATTR(sadc_aux0_raw,     sadc_aux0_raw,     "%u");
BQ25798_STATE_RO_ATTR(sadc_aux1_raw,     sadc_aux1_raw,     "%u");
BQ25798_STATE_RO_ATTR(sadc_ch0_mv,       sadc_aux0_mv,      "%u");
BQ25798_STATE_RO_ATTR(sadc_ch1_mv,       sadc_aux1_mv,      "%u");
BQ25798_STATE_RO_ATTR(sadc_ch0_raw,      sadc_aux0_raw,     "%u");
BQ25798_STATE_RO_ATTR(sadc_ch1_raw,      sadc_aux1_raw,     "%u");
BQ25798_STATE_RO_ATTR(ibat_ma,           ibat_adc_ma,       "%d");
BQ25798_STATE_RO_ATTR(ibus_ma,           ibus_adc_ma,       "%d");
BQ25798_STATE_RO_ATTR(tdie_decic,        tdie_decic,        "%d");

static ssize_t usb_present_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct bq25798_state st;
	int ret = bq25798_refresh_state(bq, &st);

	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%d\n", st.usb_present ? 1 : 0);
}
static DEVICE_ATTR_RO(usb_present);

static ssize_t int_bat_present_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct bq25798_state st;
	int ret = bq25798_refresh_state(bq, &st);

	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%d\n", st.int_bat_present ? 1 : 0);
}
static DEVICE_ATTR_RO(int_bat_present);

static ssize_t ext_bat_present_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct bq25798_state st;
	int ret = bq25798_refresh_state(bq, &st);

	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%d\n", st.ext_bat_present ? 1 : 0);
}
static DEVICE_ATTR_RO(ext_bat_present);

static ssize_t active_source_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct bq25798_state st;
	int ret = bq25798_refresh_state(bq, &st);

	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%s\n",
			 bq25798_active_src_str(st.active_source));
}
static DEVICE_ATTR_RO(active_source);

static ssize_t charge_status_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct bq25798_state st;
	int ret = bq25798_refresh_state(bq, &st);

	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%s\n",
			 bq25798_chrg_status_str(st.chrg_status));
}
static DEVICE_ATTR_RO(charge_status);

static ssize_t charge_state_code_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct bq25798_state st;
	int ret = bq25798_refresh_state(bq, &st);

	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%u\n",
			 (unsigned int)((st.chrg_status >> 5) & 0x7));
}
static DEVICE_ATTR_RO(charge_state_code);

static ssize_t pwm_freq_khz_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct bq25798_state st;
	int ret = bq25798_refresh_state(bq, &st);

	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%u\n",
			 (st.ctrl_4 & BQ25798_PWM_FREQ_750KHZ) ? 750 : 1500);
}
static DEVICE_ATTR_RO(pwm_freq_khz);

static ssize_t power_source_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	enum bq25798_power_mode mode;

	if (!bq)
		return -ENODEV;
	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	if (bq->removing) {
		mutex_unlock(&bq->lock);
		return -ENODEV;
	}
	mode = bq->power_mode;
	mutex_unlock(&bq->lock);
	return scnprintf(buf, PAGE_SIZE, "%s\n",
			 bq25798_power_mode_str(mode));
}

static ssize_t power_source_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	enum bq25798_power_mode new_mode;
	unsigned int delay_ms = 1000U;
	int ret;

	if (!bq)
		return -ENODEV;
	if (sysfs_streq(buf, "auto") || sysfs_streq(buf, "0"))
		new_mode = BQ_PWR_MODE_AUTO;
	else if (sysfs_streq(buf, "usb") || sysfs_streq(buf, "1"))
		new_mode = BQ_PWR_MODE_USB;
	else if (sysfs_streq(buf, "ext") || sysfs_streq(buf, "ext_battery") ||
		 sysfs_streq(buf, "2"))
		new_mode = BQ_PWR_MODE_EXT;
	else if (sysfs_streq(buf, "int") || sysfs_streq(buf, "int_battery") ||
		 sysfs_streq(buf, "3"))
		new_mode = BQ_PWR_MODE_INT;
	else
		return -EINVAL;

	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	if (bq->removing) {
		mutex_unlock(&bq->lock);
		return -ENODEV;
	}
	bq->power_mode = new_mode;
	ret = bq25798_apply_power_policy_locked(bq, &delay_ms);
	if (!ret && !bq->removing)
		mod_delayed_work(system_wq, &bq->charge_policy_work,
				 msecs_to_jiffies(delay_ms));
	mutex_unlock(&bq->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(power_source);

static ssize_t charge_enable_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct bq25798_state st;
	int ret = bq25798_refresh_state(bq, &st);

	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%d\n",
			 (st.ctrl_0 & BQ25798_CHRG_EN) ? 1 : 0);
}

static ssize_t charge_enable_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	unsigned int delay_ms = 1000U;
	unsigned long val;
	int ret;

	if (!bq)
		return -ENODEV;
	if (kstrtoul(buf, 0, &val) || val > 1)
		return -EINVAL;
	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	if (bq->removing) {
		mutex_unlock(&bq->lock);
		return -ENODEV;
	}
	bq->user_charge_enable = (val == 1);
	if (!bq->user_charge_enable) {
		bq->hold_chg_off_once = false;
		bq->chg_hold_until_jiffies = 0;
	}
	ret = bq25798_apply_power_policy_locked(bq, &delay_ms);
	if (!ret && !bq->removing)
		mod_delayed_work(system_wq, &bq->charge_policy_work,
				 msecs_to_jiffies(delay_ms));
	mutex_unlock(&bq->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(charge_enable);
static struct device_attribute dev_attr_charge_en =
	__ATTR(charge_en, 0644, charge_enable_show, charge_enable_store);

static ssize_t ext_charge_int_en_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	bool en;

	if (!bq)
		return -ENODEV;
	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	if (bq->removing) {
		mutex_unlock(&bq->lock);
		return -ENODEV;
	}
	en = bq->ext_charge_int_en;
	mutex_unlock(&bq->lock);
	return scnprintf(buf, PAGE_SIZE, "%d\n", en ? 1 : 0);
}

static ssize_t ext_charge_int_en_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	unsigned int delay_ms = 1000U;
	unsigned long val;
	int ret;

	if (!bq)
		return -ENODEV;
	if (kstrtoul(buf, 0, &val) || val > 1)
		return -EINVAL;
	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	if (bq->removing) {
		mutex_unlock(&bq->lock);
		return -ENODEV;
	}
	bq->ext_charge_int_en = (val == 1);
	ret = bq25798_apply_power_policy_locked(bq, &delay_ms);
	if (!ret && !bq->removing)
		mod_delayed_work(system_wq, &bq->charge_policy_work,
				 msecs_to_jiffies(delay_ms));
	mutex_unlock(&bq->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(ext_charge_int_en);

static ssize_t int_bat_resr_mohm_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	int resr;

	if (!bq)
		return -ENODEV;
	mutex_lock(&bq->lock);
	resr = bq->soc.r_chg_mohm;
	mutex_unlock(&bq->lock);
	return scnprintf(buf, PAGE_SIZE, "%d\n", resr);
}

static ssize_t int_bat_resr_mohm_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	unsigned long val;

	if (!bq)
		return -ENODEV;
	if (kstrtoul(buf, 0, &val) || val < 300 || val > 2500)
		return -EINVAL;
	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	bq->soc.r_chg_mohm = (int)val;
	bq->soc.r_dis_mohm = clamp((int)val - 70, 300, 2500);
	bq->state_valid = false;
	mutex_unlock(&bq->lock);
	return count;
}
static DEVICE_ATTR_RW(int_bat_resr_mohm);

static ssize_t int_bat_design_mah_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	u32 mah;

	if (!bq)
		return -ENODEV;
	mutex_lock(&bq->lock);
	mah = bq->soc.design_mah;
	mutex_unlock(&bq->lock);
	return scnprintf(buf, PAGE_SIZE, "%u\n", mah);
}

static ssize_t int_bat_design_mah_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	unsigned long val;

	if (!bq)
		return -ENODEV;
	if (kstrtoul(buf, 0, &val) || val < 200 || val > 10000)
		return -EINVAL;
	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	bq->soc.design_mah = (u32)val;
	mutex_unlock(&bq->lock);
	return count;
}
static DEVICE_ATTR_RW(int_bat_design_mah);

static ssize_t capacity_policy_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	enum bq25798_cap_policy pol;

	if (!bq)
		return -ENODEV;
	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	if (bq->removing) {
		mutex_unlock(&bq->lock);
		return -ENODEV;
	}
	pol = bq->cap_policy;
	mutex_unlock(&bq->lock);
	return scnprintf(buf, PAGE_SIZE, "%s\n",
			 bq25798_cap_policy_str(pol));
}

static ssize_t capacity_policy_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	enum bq25798_cap_policy pol;

	if (!bq)
		return -ENODEV;
	if (sysfs_streq(buf, "prefer_ext") || sysfs_streq(buf, "0"))
		pol = BQ_CAP_PREFER_EXT;
	else if (sysfs_streq(buf, "active") || sysfs_streq(buf, "1"))
		pol = BQ_CAP_ACTIVE;
	else if (sysfs_streq(buf, "prefer_int") || sysfs_streq(buf, "2"))
		pol = BQ_CAP_PREFER_INT;
	else
		return -EINVAL;

	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	bq->cap_policy = pol;
	bq->state_valid = false;
	mutex_unlock(&bq->lock);
	return count;
}
static DEVICE_ATTR_RW(capacity_policy);

static ssize_t display_battery_source_show(struct device *dev,
					   struct device_attribute *attr,
					   char *buf)
{
	struct bq25798_state st;
	int ret = bq25798_refresh_state(bq, &st);

	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%s\n",
			 bq25798_disp_bat_src_str(st.disp_src));
}
static DEVICE_ATTR_RO(display_battery_source);

static ssize_t charge_current_ma_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	int ua;

	if (!bq)
		return -ENODEV;
	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	ua = bq25798_get_ichg_curr(bq);
	mutex_unlock(&bq->lock);
	if (ua < 0)
		return ua;
	return scnprintf(buf, PAGE_SIZE, "%d\n", ua / 1000);
}

static ssize_t charge_current_ma_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	unsigned long ma;
	int ret;

	if (!bq)
		return -ENODEV;
	if (kstrtoul(buf, 0, &ma) || ma < 50 || ma > 1500)
		return -EINVAL;
	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	bq->charge_current_ma = (u32)ma;
	ret = bq25798_set_ichrg_curr(bq, (int)(ma * 1000));
	bq->state_valid = false;
	mutex_unlock(&bq->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(charge_current_ma);
static struct device_attribute dev_attr_ichg_ma =
	__ATTR(ichg_ma, 0644, charge_current_ma_show, charge_current_ma_store);

static ssize_t input_current_limit_ma_show(struct device *dev,
					   struct device_attribute *attr,
					   char *buf)
{
	int ua;

	if (!bq)
		return -ENODEV;
	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	ua = bq25798_get_input_curr_lim(bq);
	mutex_unlock(&bq->lock);
	if (ua < 0)
		return ua;
	return scnprintf(buf, PAGE_SIZE, "%d\n", ua / 1000);
}

static ssize_t input_current_limit_ma_store(struct device *dev,
					    struct device_attribute *attr,
					    const char *buf, size_t count)
{
	unsigned long ma;
	int ret;

	if (!bq)
		return -ENODEV;
	if (kstrtoul(buf, 0, &ma) || (ma != 0 && (ma < 100 || ma > 3300)))
		return -EINVAL;
	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	if (bq->removing) {
		mutex_unlock(&bq->lock);
		return -ENODEV;
	}
	if (ma == 0) {
		unsigned int delay_ms = 1000U;

		bq->user_ilim_override = false;
		bq->input_limit_ma = MINI_2S_IINDPM_USB_SDP_MA;
		ret = bq25798_apply_power_policy_locked(bq, &delay_ms);
		if (!ret && !bq->removing)
			mod_delayed_work(system_wq, &bq->charge_policy_work,
					 msecs_to_jiffies(delay_ms));
	} else {
		bq->input_limit_ma = (u32)ma;
		bq->user_ilim_override = true;
		ret = bq25798_set_input_curr_lim(bq, (int)(ma * 1000));
		bq->state_valid = false;
	}
	mutex_unlock(&bq->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(input_current_limit_ma);
static struct device_attribute dev_attr_iindpm_ma =
	__ATTR(iindpm_ma, 0644, input_current_limit_ma_show, input_current_limit_ma_store);

static ssize_t ship_mode_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	unsigned int ctrl2 = 0;
	int ret;

	if (!bq)
		return -ENODEV;
	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	if (bq->removing) {
		mutex_unlock(&bq->lock);
		return -ENODEV;
	}
	ret = regmap_read(bq->regmap, BQ25798_CHRG_CTRL_2, &ctrl2);
	mutex_unlock(&bq->lock);
	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%u\n",
			 (unsigned int)((ctrl2 & BQ25798_SDRV_CTRL_MASK) >> 1));
}

static ssize_t ship_mode_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	unsigned long val;
	int ret;

	if (!bq)
		return -ENODEV;
	if (kstrtoul(buf, 0, &val) || val > 2)
		return -EINVAL;
	if (mutex_lock_interruptible(&bq->lock))
		return -ERESTARTSYS;
	if (bq->removing) {
		mutex_unlock(&bq->lock);
		return -ENODEV;
	}
	ret = regmap_update_bits(bq->regmap, BQ25798_CHRG_CTRL_2,
				 BQ25798_SDRV_CTRL_MASK,
				 val ? BQ25798_SDRV_SHIP_MODE : 0);
	mutex_unlock(&bq->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(ship_mode);

static ssize_t status_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	struct bq25798_state st;
	int r_chg, r_dis, v_pol;
	bool full_latched, empty_latched;
	u32 design_mah, ichg_ma;
	enum bq25798_cap_policy pol;
	enum bq25798_power_mode pmode;
	int ret;

	if (!bq)
		return -ENODEV;
	ret = bq25798_refresh_state(bq, &st);
	if (ret)
		return ret;

	mutex_lock(&bq->lock);
	if (bq->removing) {
		mutex_unlock(&bq->lock);
		return -ENODEV;
	}
	r_chg = bq->soc.r_chg_mohm;
	r_dis = bq->soc.r_dis_mohm;
	v_pol = bq->soc.v_polar_mv;
	full_latched = bq->soc.full_latched;
	empty_latched = bq->empty_bay_latched;
	design_mah = bq->soc.design_mah;
	ichg_ma = bq->charge_current_ma;
	pol = bq->cap_policy;
	pmode = bq->power_mode;
	mutex_unlock(&bq->lock);

	return scnprintf(buf, PAGE_SIZE,
		"power_mode=%s active_source=%s charge_status=%s (code=%u) charge_en=%d\n"
		"usb_present=%d int_bat_present=%d ext_bat_present=%d\n"
		"capacity=%u%% int_bat_capacity=%u%% ext_bat_capacity=%u%% (step=5%% policy=%s disp_src=%s)\n"
		"voltage_mv=%u int_bat_mv=%u int_vocv_mv=%u ext_bat_mv=%u usb_mv=%u vbus_mv=%u vsys_mv=%u\n"
		"vbat_adc_mv=%u vac1_adc_mv=%u vac2_adc_mv=%u lsadc_ch0_mv=%u(raw=%u) lsadc_ch1_mv=%u(raw=%u)\n"
		"sadc_aux1_mv=%u(raw=%u) sadc_aux0_mv=%u(raw=%u) (int=AUX%u ext=AUX%u)\n"
		"ibat_ma=%d ibus_ma=%d ichg_set_ma=%u iindpm_set_ma=%u vindpm_mv=%u tdie_decic=%d pwm_freq_khz=%u\n"
		"SOC(int_raw=%d.%02d%% r_chg=%dmOhm r_dis=%dmOhm v_polar=%dmV design=%umAh full_latch=%d empty_bay=%d)\n"
		"REG(0F=0x%02X 10=0x%02X 11=0x%02X 12=0x%02X 13=0x%02X 14=0x%02X 1B=0x%02X 20=0x%02X 21=0x%02X)\n",
		bq25798_power_mode_str(pmode),
		bq25798_active_src_str(st.active_source),
		bq25798_chrg_status_str(st.chrg_status),
		(unsigned int)((st.chrg_status >> 5) & 0x7),
		(st.ctrl_0 & BQ25798_CHRG_EN) ? 1 : 0,
		st.usb_present ? 1 : 0,
		st.int_bat_present ? 1 : 0,
		st.ext_bat_present ? 1 : 0,
		st.capacity, st.int_bat_capacity, st.ext_bat_capacity,
		bq25798_cap_policy_str(pol),
		bq25798_disp_bat_src_str(st.disp_src),
		st.voltage_mv, st.int_bat_mv, st.int_vocv_mv, st.ext_bat_mv,
		st.vac1_adc_mv, st.vbus_adc_mv, st.vsys_adc_mv,
		st.vbat_adc_mv, st.vac1_adc_mv, st.vac2_adc_mv,
		st.lsadc_ch0_mv, st.lsadc_ch0_raw,
		st.lsadc_ch1_mv, st.lsadc_ch1_raw,
		st.sadc_aux1_mv, st.sadc_aux1_raw,
		st.sadc_aux0_mv, st.sadc_aux0_raw,
		bq->int_bat_adc_ch, bq->ext_bat_adc_ch,
		st.ibat_adc_ma, st.ibus_adc_ma,
		ichg_ma, st.iindpm_ma, st.vindpm_mv,
		st.tdie_decic,
		(st.ctrl_4 & BQ25798_PWM_FREQ_750KHZ) ? 750 : 1500,
		st.int_soc_x100 / 100, abs(st.int_soc_x100 % 100),
		r_chg, r_dis, v_pol, design_mah,
		full_latched ? 1 : 0, empty_latched ? 1 : 0,
		st.ctrl_0, st.ctrl_1, st.ctrl_2, st.ctrl_3, st.ctrl_4, st.ctrl_5,
		st.stat_0, st.fault_0, st.fault_1);
}
static DEVICE_ATTR_RO(status);

static struct attribute *bq25798_sysfs_attrs[] = {
	&dev_attr_capacity.attr,
	&dev_attr_voltage_mv.attr,
	&dev_attr_int_bat_capacity.attr,
	&dev_attr_ext_bat_capacity.attr,
	&dev_attr_int_bat_mv.attr,
	&dev_attr_int_bat_vocv_mv.attr,
	&dev_attr_int_bat_resr_mohm.attr,
	&dev_attr_int_bat_design_mah.attr,
	&dev_attr_ext_bat_mv.attr,
	&dev_attr_vbat_adc_mv.attr,
	&dev_attr_vac1_adc_mv.attr,
	&dev_attr_usb_mv.attr,
	&dev_attr_vac2_adc_mv.attr,
	&dev_attr_vbus_mv.attr,
	&dev_attr_vsys_mv.attr,
	&dev_attr_lsadc_ch0_mv.attr,
	&dev_attr_lsadc_ch1_mv.attr,
	&dev_attr_lsadc_ch0_raw.attr,
	&dev_attr_lsadc_ch1_raw.attr,
	&dev_attr_sadc_aux0_mv.attr,
	&dev_attr_sadc_aux1_mv.attr,
	&dev_attr_sadc_aux0_raw.attr,
	&dev_attr_sadc_aux1_raw.attr,
	&dev_attr_sadc_ch0_mv.attr,
	&dev_attr_sadc_ch1_mv.attr,
	&dev_attr_sadc_ch0_raw.attr,
	&dev_attr_sadc_ch1_raw.attr,
	&dev_attr_ibat_ma.attr,
	&dev_attr_ibus_ma.attr,
	&dev_attr_tdie_decic.attr,
	&dev_attr_usb_present.attr,
	&dev_attr_int_bat_present.attr,
	&dev_attr_ext_bat_present.attr,
	&dev_attr_active_source.attr,
	&dev_attr_display_battery_source.attr,
	&dev_attr_capacity_policy.attr,
	&dev_attr_charge_status.attr,
	&dev_attr_charge_state_code.attr,
	&dev_attr_pwm_freq_khz.attr,
	&dev_attr_power_source.attr,
	&dev_attr_charge_enable.attr,
	&dev_attr_charge_en.attr,
	&dev_attr_ext_charge_int_en.attr,
	&dev_attr_charge_current_ma.attr,
	&dev_attr_ichg_ma.attr,
	&dev_attr_input_current_limit_ma.attr,
	&dev_attr_iindpm_ma.attr,
	&dev_attr_ship_mode.attr,
	&dev_attr_status.attr,
	NULL,
};

static const struct attribute_group bq25798_attr_group = {
	.attrs = bq25798_sysfs_attrs,
};

static const struct attribute_group *bq25798_attr_groups[] = {
	&bq25798_attr_group,
	NULL,
};

static int bq25798_probe(struct i2c_client *client,
			 const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct bq25798_device *bq_dev;
	unsigned int part_info = 0;
	unsigned int init_delay_ms = 300U;
	int ret;

	bq_dev = devm_kzalloc(dev, sizeof(*bq_dev), GFP_KERNEL);
	if (!bq_dev)
		return -ENOMEM;
	bq_dev->client = client;
	bq_dev->dev = dev;
	bq_dev->power_mode = BQ_PWR_MODE_AUTO;
	bq_dev->cap_policy = BQ_CAP_PREFER_EXT;
	bq_dev->user_charge_enable = true;
	bq_dev->ext_charge_int_en = false;
	bq_dev->charge_current_ma = 450;
	bq_dev->input_limit_ma = 1000;
	bq_dev->init_data.max_ichg = 1500000;
	bq_dev->init_data.max_vreg = 8400000;

	bq_dev->soc.design_mah = 650;
	bq_dev->soc.r_chg_mohm = 950;
	bq_dev->soc.r_dis_mohm = 880;
	bq_dev->soc.r_ext_mohm = 220;

	bq_dev->int_bat_adc_ch = BQ25798_DEFAULT_INT_ADC_CH;
	bq_dev->ext_bat_adc_ch = BQ25798_DEFAULT_EXT_ADC_CH;
	bq_dev->adc_div_high_kohm = BQ25798_DEFAULT_DIV_HIGH_KOHM;
	bq_dev->adc_div_low_kohm = BQ25798_DEFAULT_DIV_LOW_KOHM;

	/*
	 * Request /CE (PC14, GPIO_ACTIVE_LOW in DT) initialized INACTIVE
	 * (GPIOD_OUT_LOW -> physical PC14 HIGH = 3.3V, charging inhibited)
	 * and hold it inactive until safe 2S registers are written & verified.
	 */
	bq_dev->ce_gpio = devm_gpiod_get_optional(dev, "ce", GPIOD_OUT_LOW);
	if (IS_ERR(bq_dev->ce_gpio))
		return PTR_ERR(bq_dev->ce_gpio);
	if (bq_dev->ce_gpio)
		bq25798_set_ce_gpio(bq_dev, false);
	bq_dev->qon_gpio = devm_gpiod_get_optional(dev, "qon", GPIOD_IN);
	if (IS_ERR(bq_dev->qon_gpio)) {
		if (PTR_ERR(bq_dev->qon_gpio) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		bq_dev->qon_gpio = NULL;
	}
	/* Accept either irq-gpios or int-gpios as fallback when client->irq is unset */
	bq_dev->int_gpio = devm_gpiod_get_optional(dev, "irq", GPIOD_IN);
	if (IS_ERR(bq_dev->int_gpio)) {
		if (PTR_ERR(bq_dev->int_gpio) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		bq_dev->int_gpio = NULL;
	}
	if (!bq_dev->int_gpio) {
		bq_dev->int_gpio = devm_gpiod_get_optional(dev, "int", GPIOD_IN);
		if (IS_ERR(bq_dev->int_gpio)) {
			if (PTR_ERR(bq_dev->int_gpio) == -EPROBE_DEFER)
				return -EPROBE_DEFER;
			bq_dev->int_gpio = NULL;
		}
	}

	mutex_init(&bq_dev->lock);
	INIT_WORK(&bq_dev->usb_work, bq25798_usb_work);
	INIT_DELAYED_WORK(&bq_dev->charge_policy_work, bq25798_charge_policy_work);
	chrg_stat_1_prev = -1;
	chrg_stat_1_now = 0;
	data_available = 0;
	init_waitqueue_head(&read_queue);

	bq_dev->regmap = devm_regmap_init_i2c(client, &bq25798_regmap_config);
	if (IS_ERR(bq_dev->regmap)) {
		dev_err(dev, "Failed to allocate register map\n");
		return PTR_ERR(bq_dev->regmap);
	}
	i2c_set_clientdata(client, bq_dev);

	ret = regmap_read(bq_dev->regmap, BQ25798_PART_INFO, &part_info);
	if (ret) {
		dev_err(dev, "Failed to read BQ25798 PART_INFO: %d\n", ret);
		return ret;
	}
	dev_info(dev, "BQ25798 detected (PART_INFO=0x%02X)\n", part_info);

	ret = bq25798_parse_dt(bq_dev);
	if (ret) {
		dev_err(dev, "Failed to read device tree properties: %d\n", ret);
		return ret;
	}

	/*
	 * Ensure X2000 SADC AUX channels (BAT_IN / VBAT_OUT) have probed before
	 * running initial 2S charge policy when ingenic,x2000-sadc is enabled.
	 */
	{
		struct device_node *sadc_np =
			of_find_compatible_node(NULL, NULL, "ingenic,x2000-sadc");
		bool sadc_enabled = sadc_np && of_device_is_available(sadc_np);

		of_node_put(sadc_np);
		if (sadc_enabled) {
			unsigned int raw_probe = 0, mv_probe = 0;

			if (ingenic_sadc_read_raw((int)bq_dev->int_bat_adc_ch,
						  &raw_probe, &mv_probe) == -ENODEV ||
			    ingenic_sadc_read_raw((int)bq_dev->ext_bat_adc_ch,
						  &raw_probe, &mv_probe) == -ENODEV) {
				bq25798_set_ce_gpio(bq_dev, false);
				return -EPROBE_DEFER;
			}
		}
	}

	ret = bq25798_hw_init(bq_dev);
	if (ret) {
		dev_err(dev, "failed to initialize 2S charging parameters: %d\n", ret);
		bq25798_set_ce_gpio(bq_dev, false);
		return ret;
	}

	/* Allow initial 15-bit ADC conversion (~24ms/ch) to settle before snapshot */
	usleep_range(25000, 35000);

	mutex_lock(&bq_dev->lock);
	bq25798_apply_power_policy_locked(bq_dev, &init_delay_ms);
	mutex_unlock(&bq_dev->lock);

	/* OTG / USB PHY reporting (separate notifier blocks to prevent list corruption) */
	bq_dev->usb2_phy = devm_usb_get_phy(dev, USB_PHY_TYPE_USB2);
	if (!IS_ERR_OR_NULL(bq_dev->usb2_phy)) {
		bq_dev->usb2_nb.notifier_call = bq25798_usb2_notifier;
		if (usb_register_notifier(bq_dev->usb2_phy, &bq_dev->usb2_nb) == 0)
			bq_dev->usb2_nb_registered = true;
	}

	bq_dev->usb3_phy = devm_usb_get_phy(dev, USB_PHY_TYPE_USB3);
	if (!IS_ERR_OR_NULL(bq_dev->usb3_phy)) {
		bq_dev->usb3_nb.notifier_call = bq25798_usb3_notifier;
		if (usb_register_notifier(bq_dev->usb3_phy, &bq_dev->usb3_nb) == 0)
			bq_dev->usb3_nb_registered = true;
	}

	if (!client->irq && !IS_ERR_OR_NULL(bq_dev->int_gpio)) {
		int gpio_irq = gpiod_to_irq(bq_dev->int_gpio);

		if (gpio_irq > 0)
			client->irq = gpio_irq;
	}

	if (client->irq > 0) {
		ret = devm_request_threaded_irq(dev, client->irq, NULL,
						bq25798_irq_handler_thread,
						IRQF_TRIGGER_FALLING |
						IRQF_ONESHOT,
						dev_name(&client->dev), bq_dev);
		if (ret)
			dev_warn(dev, "Failed to request IRQ %d: %d (using polling)\n",
				 client->irq, ret);
		else
			bq_dev->irq_requested = true;
	}

	ret = bq25798_power_supply_init(bq_dev, dev);
	if (ret) {
		dev_err(dev, "Failed to register power supply\n");
		goto error_out;
	}

	/* Publish global singleton only once device is ready for sysfs/misc consumers */
	bq = bq_dev;

	/* 1. Register platform device /sys/devices/platform/bq25798/ */
	bq_dev->pdev = platform_device_register_simple(BQ25798_PLAT_NAME, -1, NULL, 0);
	if (IS_ERR(bq_dev->pdev)) {
		ret = PTR_ERR(bq_dev->pdev);
		bq_dev->pdev = NULL;
		goto error_out;
	}
	ret = sysfs_create_group(&bq_dev->pdev->dev.kobj, &bq25798_attr_group);
	if (ret)
		goto err_pdev;

	/* 2. Also expose attributes on /sys/bus/i2c/devices/0-006b/ */
	ret = sysfs_create_group(&client->dev.kobj, &bq25798_attr_group);
	if (ret)
		dev_warn(dev, "Failed to create i2c dev sysfs group: %d\n", ret);
	else
		bq_dev->i2c_sysfs_created = true;

	/* 3. Register class /sys/class/power_manager/bq25798/ */
	bq_dev->pm_class = class_create(THIS_MODULE, BQ25798_CLASS_NAME);
	if (!IS_ERR(bq_dev->pm_class)) {
		bq_dev->class_dev = device_create_with_groups(bq_dev->pm_class, dev,
							  MKDEV(0, 0), bq_dev,
							  bq25798_attr_groups,
							  BQ25798_PLAT_NAME);
		if (IS_ERR(bq_dev->class_dev))
			bq_dev->class_dev = NULL;
	} else {
		bq_dev->pm_class = NULL;
	}

	charge_status_device.minor = MISC_DYNAMIC_MINOR;
	if (misc_register(&charge_status_device) < 0) {
		dev_err(dev, "Failed to register charge_status misc device\n");
		ret = -ENOMEM;
		goto err_class;
	}

	mutex_lock(&bq_dev->lock);
	if (!bq_dev->removing && !bq_dev->suspended)
		schedule_delayed_work(&bq_dev->charge_policy_work,
				      msecs_to_jiffies(init_delay_ms));
	mutex_unlock(&bq_dev->lock);
	dev_info(dev, "BQ25798 initialized: PWM_FREQ=750kHz, ICHG=%umA, TopOff=15m, SoC=5%%-step(%s), SADC(int=AUX%u, ext=AUX%u, div=%u/%uk)\n",
		 bq_dev->charge_current_ma, bq25798_cap_policy_str(bq_dev->cap_policy),
		 bq_dev->int_bat_adc_ch, bq_dev->ext_bat_adc_ch,
		 bq_dev->adc_div_high_kohm, bq_dev->adc_div_low_kohm);
	return 0;

err_class:
	mutex_lock(&bq_dev->lock);
	WRITE_ONCE(bq_dev->removing, true);
	mutex_unlock(&bq_dev->lock);
	if (bq_dev->class_dev && bq_dev->pm_class) {
		device_destroy(bq_dev->pm_class, MKDEV(0, 0));
		bq_dev->class_dev = NULL;
	}
	if (bq_dev->pm_class) {
		class_destroy(bq_dev->pm_class);
		bq_dev->pm_class = NULL;
	}
	if (bq_dev->i2c_sysfs_created) {
		sysfs_remove_group(&client->dev.kobj, &bq25798_attr_group);
		bq_dev->i2c_sysfs_created = false;
	}
	if (bq_dev->pdev)
		sysfs_remove_group(&bq_dev->pdev->dev.kobj, &bq25798_attr_group);
err_pdev:
	if (bq_dev->pdev) {
		platform_device_unregister(bq_dev->pdev);
		bq_dev->pdev = NULL;
	}
error_out:
	mutex_lock(&bq_dev->lock);
	WRITE_ONCE(bq_dev->removing, true);
	mutex_unlock(&bq_dev->lock);
	if (bq_dev->irq_requested && client->irq > 0) {
		disable_irq(client->irq);
		devm_free_irq(dev, client->irq, bq_dev);
		bq_dev->irq_requested = false;
	}
	if (bq_dev->usb2_nb_registered && !IS_ERR_OR_NULL(bq_dev->usb2_phy)) {
		usb_unregister_notifier(bq_dev->usb2_phy, &bq_dev->usb2_nb);
		bq_dev->usb2_nb_registered = false;
	}
	if (bq_dev->usb3_nb_registered && !IS_ERR_OR_NULL(bq_dev->usb3_phy)) {
		usb_unregister_notifier(bq_dev->usb3_phy, &bq_dev->usb3_nb);
		bq_dev->usb3_nb_registered = false;
	}
	cancel_delayed_work_sync(&bq_dev->charge_policy_work);
	cancel_work_sync(&bq_dev->usb_work);
	mutex_lock(&bq_dev->lock);
	if (bq_dev->regmap)
		bq25798_set_charge_enable(bq_dev, false);
	else
		bq25798_set_ce_gpio(bq_dev, false);
	mutex_unlock(&bq_dev->lock);
	if (bq == bq_dev)
		bq = NULL;
	return ret;
}

static int bq25798_remove(struct i2c_client *client)
{
	struct bq25798_device *bq_dev = i2c_get_clientdata(client);

	if (!bq_dev)
		return 0;

	/* Block new workqueue scheduling before tearing down IRQ/notifiers/sysfs */
	mutex_lock(&bq_dev->lock);
	WRITE_ONCE(bq_dev->removing, true);
	mutex_unlock(&bq_dev->lock);

	if (bq_dev->irq_requested && client->irq > 0) {
		disable_irq(client->irq);
		devm_free_irq(&client->dev, client->irq, bq_dev);
		bq_dev->irq_requested = false;
	}
	if (bq_dev->usb2_nb_registered && !IS_ERR_OR_NULL(bq_dev->usb2_phy)) {
		usb_unregister_notifier(bq_dev->usb2_phy, &bq_dev->usb2_nb);
		bq_dev->usb2_nb_registered = false;
	}
	if (bq_dev->usb3_nb_registered && !IS_ERR_OR_NULL(bq_dev->usb3_phy)) {
		usb_unregister_notifier(bq_dev->usb3_phy, &bq_dev->usb3_nb);
		bq_dev->usb3_nb_registered = false;
	}

	misc_deregister(&charge_status_device);
	if (bq_dev->class_dev && bq_dev->pm_class) {
		device_destroy(bq_dev->pm_class, MKDEV(0, 0));
		bq_dev->class_dev = NULL;
	}
	if (bq_dev->pm_class) {
		class_destroy(bq_dev->pm_class);
		bq_dev->pm_class = NULL;
	}
	if (bq_dev->i2c_sysfs_created) {
		sysfs_remove_group(&client->dev.kobj, &bq25798_attr_group);
		bq_dev->i2c_sysfs_created = false;
	}
	if (bq_dev->pdev) {
		sysfs_remove_group(&bq_dev->pdev->dev.kobj, &bq25798_attr_group);
		platform_device_unregister(bq_dev->pdev);
		bq_dev->pdev = NULL;
	}

	cancel_delayed_work_sync(&bq_dev->charge_policy_work);
	cancel_work_sync(&bq_dev->usb_work);

	/*
	 * Inhibit charging (/CE PC14 HIGH + REG0F.CHRG_EN=0), mask /INT, and
	 * restore PFM efficiency so unloading bq25798_charger.ko never leaves
	 * unsupervised charging active without the kernel policy loop.
	 */
	mutex_lock(&bq_dev->lock);
	if (bq_dev->regmap) {
		bq25798_set_charge_enable(bq_dev, false);
		regmap_update_bits(bq_dev->regmap, BQ25798_CHRG_CTRL_3,
				   BQ25798_PFM_FWD_DIS, 0);
		regmap_write(bq_dev->regmap, BQ25798_CHRG_MSK_0, 0xFF);
	} else {
		bq25798_set_ce_gpio(bq_dev, false);
	}
	mutex_unlock(&bq_dev->lock);

	if (bq == bq_dev)
		bq = NULL;
	return 0;
}

static void bq25798_shutdown(struct i2c_client *client)
{
	struct bq25798_device *bq_dev = i2c_get_clientdata(client);
	unsigned int stat0 = 0;

	if (!bq_dev)
		return;

	mutex_lock(&bq_dev->lock);
	WRITE_ONCE(bq_dev->removing, true);
	mutex_unlock(&bq_dev->lock);

	if (bq_dev->irq_requested && client->irq > 0)
		disable_irq(client->irq);

	cancel_delayed_work_sync(&bq_dev->charge_policy_work);
	cancel_work_sync(&bq_dev->usb_work);

	mutex_lock(&bq_dev->lock);
	if (bq_dev->regmap) {
		/* Inhibit unsupervised charging (/CE PC14 HIGH + CHRG_EN=0) */
		bq25798_set_charge_enable(bq_dev, false);
		/* Restore light-load PFM efficiency and mask /INT */
		regmap_update_bits(bq_dev->regmap, BQ25798_CHRG_CTRL_3,
				   BQ25798_PFM_FWD_DIS, 0);
		regmap_write(bq_dev->regmap, BQ25798_CHRG_MSK_0, 0xFF);
		/* On battery-only poweroff, turn off 15-bit ADC (~1.5mA -> ~15uA) */
		if (system_state == SYSTEM_POWER_OFF &&
		    regmap_read(bq_dev->regmap, BQ25798_CHRG_STAT_0, &stat0) == 0 &&
		    !(stat0 & (BQ25798_AC1_PRESENT | BQ25798_AC2_PRESENT |
			       BQ25798_VBUS_PRESENT))) {
			regmap_write(bq_dev->regmap, BQ25798_ADC_CTRL, 0x00);
		}
	} else {
		bq25798_set_ce_gpio(bq_dev, false);
	}
	mutex_unlock(&bq_dev->lock);
}

static int __maybe_unused bq25798_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct bq25798_device *bq_dev = i2c_get_clientdata(client);

	if (!bq_dev)
		return 0;

	mutex_lock(&bq_dev->lock);
	WRITE_ONCE(bq_dev->suspended, true);
	if (bq_dev->regmap) {
		bq25798_set_charge_enable(bq_dev, false);
		regmap_update_bits(bq_dev->regmap, BQ25798_CHRG_CTRL_3,
				   BQ25798_PFM_FWD_DIS, 0);
	} else {
		bq25798_set_ce_gpio(bq_dev, false);
	}
	mutex_unlock(&bq_dev->lock);

	if (bq_dev->irq_requested && client->irq > 0) {
		if (device_may_wakeup(dev))
			enable_irq_wake(client->irq);
		else
			disable_irq(client->irq);
	}

	cancel_delayed_work_sync(&bq_dev->charge_policy_work);
	cancel_work_sync(&bq_dev->usb_work);
	return 0;
}

static int __maybe_unused bq25798_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct bq25798_device *bq_dev = i2c_get_clientdata(client);
	unsigned int delay_ms = 1000U;
	int ret = 0;

	if (!bq_dev)
		return 0;

	mutex_lock(&bq_dev->lock);
	WRITE_ONCE(bq_dev->suspended, false);
	bq_dev->state_valid = false;
	bq_dev->prev_ext_pwr_present = false;
	bq_dev->prev_usb_present = false;
	bq_dev->usb_plug_jiffies = 0;
	bq_dev->usb_wall_cand_jiffies = 0;
	bq_dev->usb_wall_cand_polls = 0;
	bq_dev->usb_wall_mode = false;
	bq_dev->uvp_probe_done_for_plug = false;
	bq_dev->empty_bay_latched = false;
	bq_dev->uvp_probe_active = false;
	bq_dev->hold_chg_off_once = false;
	bq_dev->chg_hold_until_jiffies = 0;
	bq_dev->soc.last_update_jiffies = 0;
	ret = bq25798_hw_init(bq_dev);
	if (ret) {
		dev_err(dev, "Failed to re-init BQ25798 on resume: %d\n", ret);
	} else {
		usleep_range(25000, 35000);
		bq25798_apply_power_policy_locked(bq_dev, &delay_ms);
	}
	if (!bq_dev->removing)
		schedule_delayed_work(&bq_dev->charge_policy_work,
				      msecs_to_jiffies(delay_ms));
	mutex_unlock(&bq_dev->lock);

	if (bq_dev->irq_requested && client->irq > 0) {
		if (device_may_wakeup(dev))
			disable_irq_wake(client->irq);
		else
			enable_irq(client->irq);
	}

	bq25798_notify_psy(bq_dev);
	return 0;
}

static SIMPLE_DEV_PM_OPS(bq25798_pm_ops, bq25798_suspend, bq25798_resume);

static const struct i2c_device_id bq25798_i2c_ids[] = {
	{ BQ25798_NAME, 0 },
	{},
};
MODULE_DEVICE_TABLE(i2c, bq25798_i2c_ids);

static const struct of_device_id bq25798_of_match[] = {
	{ .compatible = "ti,bq25798", },
	{ },
};
MODULE_DEVICE_TABLE(of, bq25798_of_match);

static const struct acpi_device_id bq25798_acpi_match[] = {
	{BQ25798_NAME, 0},
	{},
};
MODULE_DEVICE_TABLE(acpi, bq25798_acpi_match);

static struct i2c_driver bq25798_driver = {
	.driver = {
		.name = "bq25798-charger",
		.of_match_table = bq25798_of_match,
		.acpi_match_table = ACPI_PTR(bq25798_acpi_match),
		.pm = &bq25798_pm_ops,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.probe = bq25798_probe,
	.remove = bq25798_remove,
	.shutdown = bq25798_shutdown,
	.id_table = bq25798_i2c_ids,
};
module_i2c_driver(bq25798_driver);

MODULE_AUTHOR("Dan Murphy <dmurphy@ti.com>");
MODULE_AUTHOR("Ricardo Rivera-Matos <r-rivera-matos@ti.com>");
MODULE_DESCRIPTION("bq25798 charger driver");
MODULE_LICENSE("GPL v2");
