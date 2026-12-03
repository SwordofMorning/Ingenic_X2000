// SPDX-License-Identifier: GPL-2.0
/*
 * AIC8800D80 (BL-M8800DS2) SDIO WiFi Power-Control for Ingenic X2000H Mini-Lite
 *
 * Verified schematic topology (A-PCB-MB-TSIN01 + A-PCB-JK-THG-CNT_VA + A-PCB-JK-THG02-WIFI):
 *   - SDIO bus:         MSC1 (wlan_mmc_num = 1, PD08..PD13 4-bit 1.8V SDIO)
 *   - 3.3V power rail:  PB01 (GPIO_PB(1), WIFI_PWR_EN_3V3, active-HIGH)
 *   - Module enable:    PE02 (GPIO_PE(2), WL_REG_ON, active-HIGH 1.8V)
 *
 * Power-on sequence:
 *   PB01 HIGH -> msleep(20) -> PE02 HIGH -> msleep(50) -> ingenic_mmc_manual_detect(1, 1)
 * Power-off sequence (fully idempotent for aicsdio.c err1->err0 double-call & S60WiFi stop/start):
 *   ingenic_mmc_manual_detect(1, 0) -> msleep(50) -> PE02 LOW -> msleep(10) -> PB01 LOW
 *
 * MSC1 clock refcounting is owned exclusively by ingenic_mmc_manual_detect(mmc, 1|0)
 * tracked via sdio_attached so every +1 enable is paired with exactly one -1 disable.
 */

#include <linux/mmc/host.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/gpio.h>
#include <linux/err.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <soc/gpio.h>
#include <utils/gpio.h>

#include "../../module_wakeup_lock.h"

/* Built-in X2000 SDHCI symbol (module_drivers/drivers/mmc/host/sdhci-ingenic.c) */
extern int ingenic_mmc_manual_detect(int index, int on);

#define AIC_DEFAULT_WLAN_MMC_NUM	1
#define AIC_DEFAULT_WLAN_PWR_GPIO	GPIO_PB(1)	/* WIFI_PWR_EN_3V3 */
#define AIC_DEFAULT_WLAN_REG_ON_GPIO	GPIO_PE(2)	/* WL_REG_ON */

#define RESET				0
#define NORMAL				1

static DEFINE_MUTEX(wlan_pwr_lock);
static bool is_inited;
static bool is_powered;
static bool sdio_attached;
static bool wake_locked;
static bool pwr_gpio_req;
static bool reg_gpio_req;

static int wlan_pwr = AIC_DEFAULT_WLAN_PWR_GPIO;
static int wlan_reg_on = AIC_DEFAULT_WLAN_REG_ON_GPIO;
static int wlan_wake_host = -1;
static int wlan_mmc_num = AIC_DEFAULT_WLAN_MMC_NUM;

/* Snapshotted at aic_wlan_init_locked() so request/use/free always target identical IDs */
static int active_pwr_gpio = -1;
static int active_reg_on_gpio = -1;
static int active_mmc_num = AIC_DEFAULT_WLAN_MMC_NUM;

static struct wake_lock wifi_wake_lock;

module_param_gpio_named(gpio_wlan_pwr, wlan_pwr, 0444);
MODULE_PARM_DESC(gpio_wlan_pwr, "WiFi 3.3V power enable GPIO (default PB01)");

module_param_gpio_named(gpio_wlan_reg_on, wlan_reg_on, 0444);
MODULE_PARM_DESC(gpio_wlan_reg_on, "WiFi WL_REG_ON GPIO (default PE02)");

module_param_gpio_named(gpio_wlan_wake_host, wlan_wake_host, 0444);
MODULE_PARM_DESC(gpio_wlan_wake_host, "Optional WiFi wake-host GPIO (-1 unused)");

module_param(wlan_mmc_num, int, 0444);
MODULE_PARM_DESC(wlan_mmc_num, "SDIO MSC host index (default 1 for MSC1)");

static int aic_wlan_init_locked(void)
{
	char gpio_str[16];
	int mmc_num, pwr_gpio, reg_gpio;
	int ret;

	if (is_inited)
		return 0;

	/* Fall back to Mini-Lite board defaults if module params are unset or < 0 */
	mmc_num = (wlan_mmc_num >= 0) ? wlan_mmc_num : AIC_DEFAULT_WLAN_MMC_NUM;
	pwr_gpio = (wlan_pwr >= 0) ? wlan_pwr : AIC_DEFAULT_WLAN_PWR_GPIO;
	reg_gpio = (wlan_reg_on >= 0) ? wlan_reg_on : AIC_DEFAULT_WLAN_REG_ON_GPIO;

	ret = gpio_request_one(pwr_gpio, GPIOF_OUT_INIT_LOW, "wlan_pwr_3v3");
	if (ret < 0) {
		gpio_to_str(pwr_gpio, gpio_str);
		pr_err("aic_wlan: gpio_wlan_pwr(%s) request failed: %d\n",
		       gpio_str, ret);
		return ret;
	}
	active_pwr_gpio = pwr_gpio;
	pwr_gpio_req = true;

	ret = gpio_request_one(reg_gpio, GPIOF_OUT_INIT_LOW, "wlan_reg_on");
	if (ret < 0) {
		gpio_to_str(reg_gpio, gpio_str);
		pr_err("aic_wlan: gpio_wlan_reg_on(%s) request failed: %d\n",
		       gpio_str, ret);
		gpio_free(active_pwr_gpio);
		active_pwr_gpio = -1;
		pwr_gpio_req = false;
		return ret;
	}
	active_reg_on_gpio = reg_gpio;
	reg_gpio_req = true;
	active_mmc_num = mmc_num;

	wake_lock_init(&wifi_wake_lock, WAKE_LOCK_SUSPEND, "wifi_wake_lock");
	is_inited = true;
	is_powered = false;
	sdio_attached = false;
	wake_locked = false;

	pr_info("aic_wlan: init ok (msc=%d, pwr=%s",
		active_mmc_num, gpio_to_str(active_pwr_gpio, gpio_str));
	pr_cont(", reg_on=%s)\n", gpio_to_str(active_reg_on_gpio, gpio_str));
	return 0;
}

int aic_wlan_init(void)
{
	int ret;

	mutex_lock(&wlan_pwr_lock);
	ret = aic_wlan_init_locked();
	mutex_unlock(&wlan_pwr_lock);
	return ret;
}
EXPORT_SYMBOL(aic_wlan_init);

static void aic_wlan_power_down_locked(bool detach_sdio)
{
	if (detach_sdio && sdio_attached) {
		ingenic_mmc_manual_detect(active_mmc_num, 0);
		sdio_attached = false;
		msleep(50);
	}

	if (is_powered) {
		if (reg_gpio_req)
			gpio_set_value(active_reg_on_gpio, 0);
		msleep(10);
		if (pwr_gpio_req)
			gpio_set_value(active_pwr_gpio, 0);
		is_powered = false;
	}

	if (wake_locked) {
		wake_unlock(&wifi_wake_lock);
		wake_locked = false;
	}
}

int aic_wlan_deinit(void)
{
	mutex_lock(&wlan_pwr_lock);
	if (!is_inited) {
		mutex_unlock(&wlan_pwr_lock);
		return 0;
	}

	aic_wlan_power_down_locked(true);
	wake_lock_destroy(&wifi_wake_lock);

	if (reg_gpio_req) {
		gpio_free(active_reg_on_gpio);
		active_reg_on_gpio = -1;
		reg_gpio_req = false;
	}
	if (pwr_gpio_req) {
		gpio_free(active_pwr_gpio);
		active_pwr_gpio = -1;
		pwr_gpio_req = false;
	}

	is_inited = false;
	mutex_unlock(&wlan_pwr_lock);
	return 0;
}
EXPORT_SYMBOL(aic_wlan_deinit);

int aic_wlan_power_on(int flag)
{
	int ret;

	mutex_lock(&wlan_pwr_lock);
	if (!is_inited) {
		ret = aic_wlan_init_locked();
		if (ret) {
			mutex_unlock(&wlan_pwr_lock);
			return ret;
		}
	}

	pr_info("aic_wlan: power on (%s)\n", flag ? "NORMAL" : "RESET");

	switch (flag) {
	case RESET:
		if (!is_powered) {
			gpio_set_value(active_pwr_gpio, 1);
			msleep(20);
		}
		gpio_set_value(active_reg_on_gpio, 0);
		msleep(10);
		gpio_set_value(active_reg_on_gpio, 1);
		msleep(50);
		is_powered = true;
		break;

	case NORMAL:
	default:
		/* Ensure clean cold power-on sequence: PB01(3.3V) -> 20ms -> PE02(WL_REG_ON) -> 50ms -> MSC1 */
		if (is_powered || sdio_attached) {
			aic_wlan_power_down_locked(true);
			msleep(20);
		}
		gpio_set_value(active_reg_on_gpio, 0);
		gpio_set_value(active_pwr_gpio, 1);
		msleep(20);
		gpio_set_value(active_reg_on_gpio, 1);
		msleep(50);
		is_powered = true;
		ingenic_mmc_manual_detect(active_mmc_num, 1);
		sdio_attached = true;
		break;
	}

	if (!wake_locked) {
		wake_lock(&wifi_wake_lock);
		wake_locked = true;
	}

	mutex_unlock(&wlan_pwr_lock);
	return 0;
}
EXPORT_SYMBOL(aic_wlan_power_on);

int aic_wlan_power_off(int flag)
{
	mutex_lock(&wlan_pwr_lock);
	if (!is_inited) {
		mutex_unlock(&wlan_pwr_lock);
		return 0;
	}

	pr_info("aic_wlan: power off (%s)\n", flag ? "NORMAL" : "RESET");

	switch (flag) {
	case RESET:
		aic_wlan_power_down_locked(false);
		break;
	case NORMAL:
	default:
		aic_wlan_power_down_locked(true);
		break;
	}

	mutex_unlock(&wlan_pwr_lock);
	return 0;
}
EXPORT_SYMBOL(aic_wlan_power_off);
