// SPDX-License-Identifier: GPL-2.0
/*
 * TDK InvenSense ICM-20948 9-Axis IMU Driver for Ingenic X2000 Mini-Lite
 *
 * Hardware topology on Mini-Lite (A-PCB-MB-TSIN01 + A-PCB-JK-THG-CNT_VA):
 *   - Bus: I2C5 (PC27/PC28 -> level-shifted 1.8V), slave address 0x68 (AD0 -> GND)
 *   - INT1: 20948_INT_1V8 (2.2K pull-up to 1.8V) -> PE05 (1.8V VDDIO_SD domain)
 *
 * Interfaces:
 *   - /sys/devices/platform/icm20948/
 *   - /sys/class/imu_sensor/icm20948/
 *   - /sys/bus/i2c/devices/5-0068/
 *   - /dev/icm20948 (miscdevice: ioctl + poll + read)
 */

#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "icm20948.h"

#define ICM20948_DEBUG_NONE		0
#define ICM20948_DEBUG_ERROR		1
#define ICM20948_DEBUG_INFO		2
#define ICM20948_DEBUG_ALL		3

static int debug_level = ICM20948_DEBUG_INFO;
module_param(debug_level, int, 0644);
MODULE_PARM_DESC(debug_level, "Debug level (0=none, 1=err, 2=info, 3=all)");

#define icm_err(dev, fmt, ...) \
	do { if (debug_level >= ICM20948_DEBUG_ERROR) dev_err(dev, fmt, ##__VA_ARGS__); } while (0)
#define icm_info(dev, fmt, ...) \
	do { if (debug_level >= ICM20948_DEBUG_INFO) dev_info(dev, fmt, ##__VA_ARGS__); } while (0)
#define icm_dbg(dev, fmt, ...) \
	do { if (debug_level >= ICM20948_DEBUG_ALL) dev_dbg(dev, fmt, ##__VA_ARGS__); } while (0)

struct icm20948_dev {
	struct i2c_client *client;
	struct device *dev;
	struct platform_device *pdev;
	struct class *imu_class;
	struct device *class_dev;
	struct miscdevice miscdev;
	struct gpio_desc *int_gpio;

	struct mutex lock;
	wait_queue_head_t waitq;

	u8 cur_bank;
	u8 who_am_i;
	u8 mag_wia1;
	u8 mag_wia2;
	bool mag_present;
	bool hw_ready;

	/* Sensor configuration */
	u16 sample_rate_hz;	/* 0 = IRQ disabled/on-demand, 5..500 Hz */
	u16 accel_fs_g;		/* 2, 4, 8, 16 */
	u16 gyro_fs_dps;	/* 250, 500, 1000, 2000 */
	u8 mag_mode;		/* AK09916 CNTL2 mode (default 0x02 = 10Hz) */
	u8 saved_mag_mode;	/* Saved AK09916 mode across sleep/wake */
	bool sleeping;		/* On-demand low-power sleep (default false) */
	bool pm_suspended;
	bool pre_suspend_sleeping;
	bool pre_suspend_dmp_enabled;
	bool irq_enabled;	/* User IRQ enable switch (default true) */
	bool irq_registered;
	bool irq_force_sysfs;	/* Keep IRQ running with 0 open FDs when explicitly requested via sysfs */
	bool misc_sysfs_created;
	bool i2c_sysfs_created;
	bool removing;
	unsigned int open_count;

	/* DMP state (disabled by default; opt-in from userspace) */
	bool dmp_loaded;
	bool dmp_enabled;
	u32 dmp_fw_size;
	u16 dmp_start_addr;

	/* Cached sample & interrupt statistics */
	struct icm20948_sample sample;
	unsigned long sample_jiffies;
	bool sample_valid;
	u64 sample_seq;
	u64 irq_count;
	bool storm_window_init;
	unsigned long storm_window_jiffies;
	u32 storm_window_irqs;
};

static struct icm20948_dev *g_icm20948;

static inline struct icm20948_dev *icm20948_from_dev(struct device *dev)
{
	void *drv = dev ? dev_get_drvdata(dev) : NULL;
	struct icm20948_dev *g = READ_ONCE(g_icm20948);

	if (g && (dev == g->miscdev.this_device || drv == &g->miscdev))
		return g;

	return drv ? (struct icm20948_dev *)drv : g;
}

static int icm20948_write_reg_locked(struct icm20948_dev *icm, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	struct i2c_msg msg = {
		.addr = icm->client->addr,
		.flags = 0,
		.len = sizeof(buf),
		.buf = buf,
	};
	int ret = i2c_transfer(icm->client->adapter, &msg, 1);

	if (ret != 1) {
		icm->cur_bank = 0xFF;
		return (ret < 0) ? ret : -EIO;
	}
	return 0;
}

static int icm20948_write_block_locked(struct icm20948_dev *icm, u8 reg,
				       const u8 *data, u16 len)
{
	u8 buf[33];
	struct i2c_msg msg;
	int ret;

	if (len == 0 || len > 32)
		return -EINVAL;

	buf[0] = reg;
	memcpy(&buf[1], data, len);
	msg.addr = icm->client->addr;
	msg.flags = 0;
	msg.len = len + 1;
	msg.buf = buf;

	ret = i2c_transfer(icm->client->adapter, &msg, 1);
	if (ret != 1) {
		icm->cur_bank = 0xFF;
		return (ret < 0) ? ret : -EIO;
	}
	return 0;
}

static int icm20948_read_regs_locked(struct icm20948_dev *icm, u8 reg,
				     u8 *buf, u16 len)
{
	struct i2c_msg msgs[2] = {
		{
			.addr = icm->client->addr,
			.flags = 0,
			.len = 1,
			.buf = &reg,
		},
		{
			.addr = icm->client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	int ret = i2c_transfer(icm->client->adapter, msgs, 2);

	if (ret != 2) {
		icm->cur_bank = 0xFF;
		return (ret < 0) ? ret : -EIO;
	}
	return 0;
}

static int icm20948_select_bank_locked(struct icm20948_dev *icm, u8 bank)
{
	int ret;

	if (icm->cur_bank == bank)
		return 0;

	ret = icm20948_write_reg_locked(icm, ICM20948_REG_BANK_SEL, bank);
	if (ret == 0)
		icm->cur_bank = bank;
	return ret;
}

static u8 icm20948_rate_to_mst_odr_cfg(u16 rate_hz)
{
	/* 1.1 kHz / 2^odr_cfg: match AK09916 rate without wasting power */
	if (rate_hz <= 15)
		return 0x06; /* ~17.2 Hz (covers 10 Hz mag cleanly) */
	if (rate_hz <= 35)
		return 0x05; /* ~34.4 Hz (covers 20 Hz mag) */
	if (rate_hz <= 75)
		return 0x04; /* ~68.8 Hz (covers 50 Hz mag) */
	return 0x03;         /* ~137.5 Hz (covers 100 Hz mag) */
}

static int icm20948_mag_slv4_xfer_locked(struct icm20948_dev *icm, bool is_read,
					 u8 reg, u8 *val)
{
	u8 saved_odr_cfg = 0x04;
	u8 ctrl = 0, mst_stat = 0;
	int i, ret;

	/* Temporarily run I2C Master ODR at ~550Hz (cfg=1) so SLV4 finishes in ~2ms */
	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_3);
	if (ret)
		return ret;
	ret = icm20948_read_regs_locked(icm, ICM20948_REG_I2C_MST_ODR_CFG,
					&saved_odr_cfg, 1);
	if (ret)
		return ret;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_I2C_MST_ODR_CFG, 0x01);
	if (ret)
		return ret;

	ret = icm20948_write_reg_locked(icm, ICM20948_REG_I2C_SLV4_ADDR,
					AK09916_I2C_ADDR |
					(is_read ? AK09916_READ_FLAG : 0x00));
	if (ret)
		goto restore_odr;

	ret = icm20948_write_reg_locked(icm, ICM20948_REG_I2C_SLV4_REG, reg);
	if (ret)
		goto restore_odr;

	if (!is_read) {
		ret = icm20948_write_reg_locked(icm, ICM20948_REG_I2C_SLV4_DO, *val);
		if (ret)
			goto restore_odr;
	}

	ret = icm20948_write_reg_locked(icm, ICM20948_REG_I2C_SLV4_CTRL,
					ICM20948_BIT_I2C_SLV_EN);
	if (ret)
		goto restore_odr;

	ret = -ETIMEDOUT;
	for (i = 0; i < 50; i++) {
		usleep_range(1000, 1500);
		if (icm20948_read_regs_locked(icm, ICM20948_REG_I2C_SLV4_CTRL,
					      &ctrl, 1) == 0 &&
		    !(ctrl & ICM20948_BIT_I2C_SLV_EN)) {
			ret = 0;
			break;
		}
	}
	if (ret)
		goto restore_odr;

	if (is_read) {
		ret = icm20948_read_regs_locked(icm, ICM20948_REG_I2C_SLV4_DI,
						val, 1);
		if (ret)
			goto restore_odr;
	}

	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_0);
	if (ret == 0 &&
	    icm20948_read_regs_locked(icm, ICM20948_REG_I2C_MST_STATUS,
				      &mst_stat, 1) == 0 &&
	    (mst_stat & ICM20948_BIT_I2C_SLV4_NACK)) {
		ret = -ENXIO;
	}

restore_odr:
	if (icm20948_select_bank_locked(icm, ICM20948_BANK_3) == 0)
		icm20948_write_reg_locked(icm, ICM20948_REG_I2C_MST_ODR_CFG,
					  saved_odr_cfg);
	icm20948_select_bank_locked(icm, ICM20948_BANK_0);
	return ret;
}

static int icm20948_mag_write_locked(struct icm20948_dev *icm, u8 reg, u8 val)
{
	return icm20948_mag_slv4_xfer_locked(icm, false, reg, &val);
}

static int icm20948_mag_read_locked(struct icm20948_dev *icm, u8 reg, u8 *val)
{
	return icm20948_mag_slv4_xfer_locked(icm, true, reg, val);
}

static int icm20948_arm_mag_slv0_locked(struct icm20948_dev *icm, bool enable)
{
	int ret;

	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_3);
	if (ret)
		return ret;

	if (!enable) {
		ret = icm20948_write_reg_locked(icm, ICM20948_REG_I2C_SLV0_CTRL, 0x00);
		icm20948_select_bank_locked(icm, ICM20948_BANK_0);
		return ret;
	}

	/*
	 * Poll 9 bytes starting from AK09916 ST1 (0x10..0x18: ST1, HXL..HZH,
	 * RSV, ST2). Reading ST2 (0x18) at the end of every cycle is mandatory
	 * per AK09916 spec Sec 13.4 to unlatch continuous measurement updates.
	 */
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_I2C_SLV0_ADDR,
					AK09916_I2C_ADDR | AK09916_READ_FLAG);
	if (ret)
		goto out_bank0;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_I2C_SLV0_REG,
					AK09916_REG_ST1);
	if (ret)
		goto out_bank0;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_I2C_SLV0_CTRL,
					ICM20948_BIT_I2C_SLV_EN | 9);

out_bank0:
	icm20948_select_bank_locked(icm, ICM20948_BANK_0);
	return ret;
}

static int icm20948_set_mag_mode_locked(struct icm20948_dev *icm, u8 mode)
{
	int ret;

	/* Fix legacy driver typo where 50Hz was defined as 0x05 instead of 0x06 */
	if (mode == 0x05)
		mode = AK09916_MODE_CONT_50HZ;

	switch (mode) {
	case AK09916_MODE_POWER_DOWN:
	case AK09916_MODE_SINGLE:
	case AK09916_MODE_CONT_10HZ:
	case AK09916_MODE_CONT_20HZ:
	case AK09916_MODE_CONT_50HZ:
	case AK09916_MODE_CONT_100HZ:
	case AK09916_MODE_SELF_TEST:
		break;
	default:
		return -EINVAL;
	}

	if (!icm->mag_present)
		return -ENODEV;

	/* Per AK09916 datasheet, transition via Power-Down (0x00) before new mode */
	icm20948_arm_mag_slv0_locked(icm, false);
	ret = icm20948_mag_write_locked(icm, AK09916_REG_CNTL2,
					AK09916_MODE_POWER_DOWN);
	if (ret)
		return ret;
	usleep_range(1000, 2000);

	if (mode != AK09916_MODE_POWER_DOWN) {
		ret = icm20948_mag_write_locked(icm, AK09916_REG_CNTL2, mode);
		if (ret)
			return ret;
		usleep_range(1000, 2000);
		ret = icm20948_arm_mag_slv0_locked(icm, true);
		if (ret)
			return ret;
	}

	icm->mag_mode = mode;
	return 0;
}

static u8 icm20948_rate_to_mag_mode(u16 rate_hz)
{
	if (rate_hz == 0)
		return AK09916_MODE_CONT_10HZ;
	if (rate_hz <= 15)
		return AK09916_MODE_CONT_10HZ;
	if (rate_hz <= 35)
		return AK09916_MODE_CONT_20HZ;
	if (rate_hz <= 75)
		return AK09916_MODE_CONT_50HZ;
	return AK09916_MODE_CONT_100HZ;
}

static int icm20948_update_irq_mask_locked(struct icm20948_dev *icm)
{
	u8 int_en0 = 0x00;
	u8 int_en1 = 0x00;
	bool want_irq = (icm->open_count > 0) || icm->irq_force_sysfs;
	int ret;

	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_0);
	if (ret)
		return ret;

	if (icm->irq_registered && icm->irq_enabled && icm->sample_rate_hz > 0 &&
	    want_irq && !icm->sleeping) {
		if (icm->dmp_enabled)
			int_en0 = ICM20948_BIT_DMP_INT1_EN;
		else
			int_en1 = ICM20948_BIT_RAW_DATA_0_RDY_EN;
	}

	ret = icm20948_write_reg_locked(icm, ICM20948_REG_INT_ENABLE, int_en0);
	if (ret)
		return ret;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_INT_ENABLE_1, int_en1);
	if (ret)
		return ret;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_INT_ENABLE_2, 0x00);
	if (ret)
		return ret;
	return icm20948_write_reg_locked(icm, ICM20948_REG_INT_ENABLE_3, 0x00);
}

static int icm20948_apply_odr_and_fs_locked(struct icm20948_dev *icm)
{
	u16 eff_rate = icm->sample_rate_hz ? icm->sample_rate_hz : 10;
	u32 raw_div;
	u8 gyro_div;
	u16 accel_div;
	u8 dlpf_cfg;
	u8 gyro_fs_bits, accel_fs_bits;
	int ret;

	eff_rate = clamp_val(eff_rate, 5U, 500U);
	raw_div = DIV_ROUND_CLOSEST(1125U, eff_rate);
	if (raw_div > 0)
		raw_div--;
	gyro_div = (u8)clamp_val(raw_div, 0U, 255U);
	accel_div = (u16)clamp_val(raw_div, 0U, 4095U);

	if (eff_rate <= 25)
		dlpf_cfg = 6; /* 5.7 Hz 3dB anti-aliasing filter */
	else if (eff_rate <= 75)
		dlpf_cfg = 4; /* 23.9 Hz 3dB */
	else if (eff_rate <= 150)
		dlpf_cfg = 3; /* 50.4 Hz 3dB */
	else
		dlpf_cfg = 2; /* 119.5 Hz 3dB */

	switch (icm->gyro_fs_dps) {
	case 250:  gyro_fs_bits = 0x00; break;
	case 500:  gyro_fs_bits = 0x02; break;
	case 2000: gyro_fs_bits = 0x06; break;
	case 1000:
	default:   gyro_fs_bits = 0x04; icm->gyro_fs_dps = 1000; break;
	}

	switch (icm->accel_fs_g) {
	case 4:  accel_fs_bits = 0x02; break;
	case 8:  accel_fs_bits = 0x04; break;
	case 16: accel_fs_bits = 0x06; break;
	case 2:
	default: accel_fs_bits = 0x00; icm->accel_fs_g = 2; break;
	}

	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_2);
	if (ret)
		return ret;

	ret = icm20948_write_reg_locked(icm, ICM20948_REG_ODR_ALIGN_EN, 0x01);
	if (ret)
		goto out_bank0;

	ret = icm20948_write_reg_locked(icm, ICM20948_REG_GYRO_SMPLRT_DIV,
					gyro_div);
	if (ret)
		goto out_bank0;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_GYRO_CONFIG_1,
					(u8)((dlpf_cfg << 3) | gyro_fs_bits |
					     ICM20948_BIT_GYRO_FCHOICE));
	if (ret)
		goto out_bank0;

	ret = icm20948_write_reg_locked(icm, ICM20948_REG_ACCEL_SMPLRT_DIV_1,
					(u8)((accel_div >> 8) & 0x0F));
	if (ret)
		goto out_bank0;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_ACCEL_SMPLRT_DIV_2,
					(u8)(accel_div & 0xFF));
	if (ret)
		goto out_bank0;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_ACCEL_CONFIG,
					(u8)((dlpf_cfg << 3) | accel_fs_bits |
					     ICM20948_BIT_ACCEL_FCHOICE));
	if (ret)
		goto out_bank0;

	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_3);
	if (ret == 0)
		ret = icm20948_write_reg_locked(icm, ICM20948_REG_I2C_MST_ODR_CFG,
						icm20948_rate_to_mst_odr_cfg(eff_rate));

out_bank0:
	icm20948_select_bank_locked(icm, ICM20948_BANK_0);
	return ret;
}

static int icm20948_read_burst_locked(struct icm20948_dev *icm)
{
	u8 buf[ICM20948_BURST_DATA_LEN];
	s16 raw_temp;
	int ret;

	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_0);
	if (ret)
		return ret;

	ret = icm20948_read_regs_locked(icm, ICM20948_REG_ACCEL_XOUT_H,
					buf, sizeof(buf));
	if (ret)
		return ret;

	icm->sample.accel.x = (s16)((buf[0] << 8) | buf[1]);
	icm->sample.accel.y = (s16)((buf[2] << 8) | buf[3]);
	icm->sample.accel.z = (s16)((buf[4] << 8) | buf[5]);

	icm->sample.gyro.x = (s16)((buf[6] << 8) | buf[7]);
	icm->sample.gyro.y = (s16)((buf[8] << 8) | buf[9]);
	icm->sample.gyro.z = (s16)((buf[10] << 8) | buf[11]);

	/*
	 * Datasheet Sec 8.31: TEMP_degC = ((TEMP_OUT - 0) / 333.87) + 21.0
	 * In millidegrees C: 21000 + (raw_temp * 100000) / 33387
	 */
	raw_temp = (s16)((buf[12] << 8) | buf[13]);
	icm->sample.temp_mdegc = 21000 +
				 (s32)div_s64((s64)raw_temp * 100000LL, 33387);

	/*
	 * EXT_SLV_SENS_DATA_00..08 (buf[14..22]) holds AK09916 0x10..0x18:
	 *   buf[14] = ST1 (0x10), buf[15..20] = HXL..HZH (little-endian),
	 *   buf[21] = RSV (0x17), buf[22] = ST2 (0x18, bit3 = HOFL overflow).
	 * Y and Z are negated to align AK09916 die axes with ICM-20948 Acc/Gyr.
	 */
	if (icm->mag_present && !(buf[22] & AK09916_BIT_HOFL)) {
		if ((buf[14] & AK09916_BIT_DRDY) || !icm->sample_valid) {
			s16 mx = (s16)((buf[16] << 8) | buf[15]);
			s16 my = (s16)((buf[18] << 8) | buf[17]);
			s16 mz = (s16)((buf[20] << 8) | buf[19]);

			icm->sample.mag.x = mx;
			icm->sample.mag.y = (my == -32768) ? 32767 : -my;
			icm->sample.mag.z = (mz == -32768) ? 32767 : -mz;
		}
	}

	icm->sample.timestamp_ns = ktime_get_ns();
	icm->sample_jiffies = jiffies;
	icm->sample_valid = true;
	icm->sample_seq++;
	return 0;
}

static int icm20948_get_sample(struct icm20948_dev *icm,
			       struct icm20948_sample *out)
{
	unsigned long max_age;
	u16 rate;
	int ret = 0;

	mutex_lock(&icm->lock);
	if (!icm->hw_ready || icm->removing) {
		mutex_unlock(&icm->lock);
		return -ENODEV;
	}
	if (icm->sleeping) {
		mutex_unlock(&icm->lock);
		return -EAGAIN;
	}

	rate = icm->sample_rate_hz;
	if (icm->irq_registered && icm->irq_enabled && rate > 0 &&
	    ((icm->open_count > 0) || icm->irq_force_sysfs) &&
	    icm->sample_valid && !icm->dmp_enabled) {
		unsigned int period_ms = 1000U / rate;

		max_age = msecs_to_jiffies(max(period_ms * 3U, 250U));
		if (time_after(jiffies, icm->sample_jiffies + max_age))
			ret = icm20948_read_burst_locked(icm);
	} else {
		ret = icm20948_read_burst_locked(icm);
	}

	if (ret == 0 && out)
		*out = icm->sample;
	mutex_unlock(&icm->lock);
	return ret;
}

static int icm20948_hw_init_locked(struct icm20948_dev *icm)
{
	u8 wia = 0, wia1 = 0, wia2 = 0;
	int ret;

	icm->cur_bank = 0xFF;

	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_0);
	if (ret)
		return ret;

	ret = icm20948_read_regs_locked(icm, ICM20948_REG_WHO_AM_I, &wia, 1);
	if (ret)
		return ret;
	if (wia != ICM20948_WHO_AM_I_VAL) {
		icm_err(icm->dev, "Unexpected WHO_AM_I=0x%02X (expected 0x%02X)\n",
			wia, ICM20948_WHO_AM_I_VAL);
		return -ENODEV;
	}
	icm->who_am_i = wia;

	/* Device soft reset */
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_PWR_MGMT_1,
					ICM20948_BIT_DEVICE_RESET);
	if (ret)
		return ret;
	icm->cur_bank = 0xFF;
	msleep(20);

	/* Wake from sleep, auto clock PLL, enable all 6 axes, continuous mode */
	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_0);
	if (ret)
		return ret;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_PWR_MGMT_1,
					ICM20948_BIT_CLK_AUTO);
	if (ret)
		return ret;
	msleep(20);

	ret = icm20948_write_reg_locked(icm, ICM20948_REG_PWR_MGMT_2, 0x00);
	if (ret)
		return ret;
	/* Keep I2C_MST_CYCLE=1 (POR default 0x40) so internal aux I2C master clocks SLV0/SLV4 */
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_LP_CONFIG,
					ICM20948_BIT_I2C_MST_CYCLE);
	if (ret)
		return ret;

	/*
	 * Configure INT1 pin BEFORE enabling any interrupt source:
	 * Active-Low + Open-Drain + 50us pulse + Any-Read-Clear + BYPASS_EN=0
	 * (matches external R26 = 2.2K pull-up to 1.8V on THG-CNT_VA Page 5).
	 */
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_INT_PIN_CFG,
					ICM20948_BIT_INT1_ACTL |
					ICM20948_BIT_INT1_OPEN |
					ICM20948_BIT_INT_ANYRD_2CLEAR);
	if (ret)
		return ret;

	/* Configure Bank 3 internal I2C Master for AK09916 (0x0C) */
	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_3);
	if (ret)
		return ret;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_I2C_MST_ODR_CFG, 0x04);
	if (ret)
		return ret;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_I2C_MST_CTRL,
					ICM20948_VAL_I2C_MST_CTRL_345K);
	if (ret)
		return ret;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_I2C_MST_DELAY_CTRL,
					ICM20948_BIT_DELAY_ES_SHADOW);
	if (ret)
		return ret;

	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_0);
	if (ret)
		return ret;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_USER_CTRL,
					ICM20948_BIT_I2C_MST_EN);
	if (ret)
		return ret;
	usleep_range(5000, 8000);

	/* Probe & initialize internal AK09916 while ODR is still 1125Hz (fast SLV4) */
	icm20948_mag_write_locked(icm, AK09916_REG_CNTL3, AK09916_BIT_SRST);
	usleep_range(10000, 15000);

	if (icm20948_mag_read_locked(icm, AK09916_REG_WIA1, &wia1) == 0 &&
	    icm20948_mag_read_locked(icm, AK09916_REG_WIA2, &wia2) == 0 &&
	    wia1 == AK09916_WIA1_VAL && wia2 == AK09916_WIA2_VAL) {
		icm->mag_present = true;
		icm->mag_wia1 = wia1;
		icm->mag_wia2 = wia2;
		ret = icm20948_set_mag_mode_locked(icm, icm->mag_mode);
		if (ret)
			icm_err(icm->dev, "AK09916 mode 0x%02X init failed: %d\n",
				icm->mag_mode, ret);
	} else {
		icm->mag_present = false;
		icm_err(icm->dev, "AK09916 not detected (WIA=0x%02X:0x%02X)\n",
			wia1, wia2);
	}

	/* Apply default 10Hz ODR and 2g / 1000dps full-scale settings */
	ret = icm20948_apply_odr_and_fs_locked(icm);
	if (ret)
		return ret;

	icm->dmp_loaded = false;
	icm->dmp_enabled = false;
	icm->hw_ready = true;

	/* Prime initial sample cache before enabling GPIO interrupt */
	usleep_range(15000, 20000);
	icm20948_read_burst_locked(icm);

	return icm20948_update_irq_mask_locked(icm);
}

static int icm20948_set_dmp_enable_locked(struct icm20948_dev *icm, bool enable);

static int icm20948_set_sleep_locked(struct icm20948_dev *icm, bool sleep)
{
	int ret;

	if (!icm->hw_ready)
		return -ENODEV;
	if (sleep == icm->sleeping)
		return 0;

	if (sleep) {
		if (icm->dmp_enabled)
			icm20948_set_dmp_enable_locked(icm, false);

		icm->saved_mag_mode = icm->mag_mode;
		WRITE_ONCE(icm->sleeping, true);
		icm20948_update_irq_mask_locked(icm);

		if (icm->mag_present && icm->mag_mode != AK09916_MODE_POWER_DOWN)
			icm20948_set_mag_mode_locked(icm, AK09916_MODE_POWER_DOWN);

		ret = icm20948_select_bank_locked(icm, ICM20948_BANK_0);
		if (ret)
			goto err_sleep;
		ret = icm20948_write_reg_locked(icm, ICM20948_REG_USER_CTRL, 0x00);
		if (ret)
			goto err_sleep;
		ret = icm20948_write_reg_locked(icm, ICM20948_REG_PWR_MGMT_2, 0x3F);
		if (ret)
			goto err_sleep;
		ret = icm20948_write_reg_locked(icm, ICM20948_REG_PWR_MGMT_1,
						ICM20948_BIT_SLEEP |
						ICM20948_BIT_CLK_AUTO);
		if (ret)
			goto err_sleep;
		wake_up_interruptible(&icm->waitq);
		return 0;

err_sleep:
		WRITE_ONCE(icm->sleeping, false);
		return ret;
	}

	/* Wake sequence: clear SLEEP, restore clocks, ODR/FS, AK09916 & IRQ */
	icm->cur_bank = 0xFF;
	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_0);
	if (ret)
		return ret;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_PWR_MGMT_1,
					ICM20948_BIT_CLK_AUTO);
	if (ret)
		return ret;
	msleep(20);

	ret = icm20948_write_reg_locked(icm, ICM20948_REG_PWR_MGMT_2, 0x00);
	if (ret)
		return ret;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_LP_CONFIG,
					ICM20948_BIT_I2C_MST_CYCLE);
	if (ret)
		return ret;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_USER_CTRL,
					ICM20948_BIT_I2C_MST_EN);
	if (ret)
		return ret;
	usleep_range(5000, 8000);

	ret = icm20948_apply_odr_and_fs_locked(icm);
	if (ret)
		return ret;

	if (icm->mag_present && icm->saved_mag_mode != AK09916_MODE_POWER_DOWN) {
		ret = icm20948_set_mag_mode_locked(icm, icm->saved_mag_mode);
		if (ret)
			icm_err(icm->dev, "AK09916 wake restore failed: %d\n", ret);
	}

	WRITE_ONCE(icm->sleeping, false);
	icm->sample_valid = false;
	usleep_range(20000, 25000);
	icm20948_read_burst_locked(icm);
	return icm20948_update_irq_mask_locked(icm);
}

static int icm20948_set_dmp_enable_locked(struct icm20948_dev *icm, bool enable)
{
	u8 uctrl = ICM20948_BIT_I2C_MST_EN;
	int ret;

	if (icm->sleeping)
		return -EBUSY;
	if (enable && !icm->dmp_loaded)
		return -ENOENT;

	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_0);
	if (ret)
		return ret;

	if (enable) {
		/* Reset FIFO & DMP state cleanly before enabling */
		ret = icm20948_write_reg_locked(icm, ICM20948_REG_FIFO_RST, 0x1F);
		if (ret)
			return ret;
		ret = icm20948_write_reg_locked(icm, ICM20948_REG_FIFO_RST, 0x00);
		if (ret)
			return ret;
		ret = icm20948_write_reg_locked(icm, ICM20948_REG_USER_CTRL,
						uctrl | ICM20948_BIT_DMP_RST);
		if (ret)
			return ret;
		usleep_range(2000, 4000);
		uctrl |= ICM20948_BIT_DMP_EN | ICM20948_BIT_FIFO_EN;
	}

	ret = icm20948_write_reg_locked(icm, ICM20948_REG_USER_CTRL, uctrl);
	if (ret)
		return ret;

	icm->dmp_enabled = enable;
	return icm20948_update_irq_mask_locked(icm);
}

static int icm20948_load_dmp_fw_locked(struct icm20948_dev *icm, const u8 *fw,
				       u32 size, u16 start_addr, u16 load_offset)
{
	u8 verify_buf[32];
	u32 pos = 0;
	u16 mem_addr = load_offset ? load_offset : ICM20948_DMP_LOAD_OFFSET;
	u16 prgm_start = start_addr ? start_addr : ICM20948_DMP_DEFAULT_START_ADDR;
	int ret;

	if (icm->sleeping)
		return -EBUSY;
	if (!fw || size == 0 || (u32)mem_addr + size > ICM20948_DMP_MAX_FW_SIZE)
		return -EINVAL;

	if (icm->dmp_enabled)
		icm20948_set_dmp_enable_locked(icm, false);

	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_0);
	if (ret)
		return ret;

	while (pos < size) {
		u8 bank = (u8)(mem_addr >> 8);
		u8 offset = (u8)(mem_addr & 0xFF);
		u16 bank_rem = ICM20948_DMP_MEM_BANK_SIZE - offset;
		u16 chunk = (u16)min_t(u32, size - pos, min_t(u16, bank_rem, 32U));

		ret = icm20948_write_reg_locked(icm, ICM20948_REG_MEM_BANK_SEL,
						bank);
		if (ret)
			return ret;
		ret = icm20948_write_reg_locked(icm, ICM20948_REG_MEM_START_ADDR,
						offset);
		if (ret)
			return ret;
		ret = icm20948_write_block_locked(icm, ICM20948_REG_MEM_R_W,
						  fw + pos, chunk);
		if (ret)
			return ret;

		/* Read-back verification */
		ret = icm20948_write_reg_locked(icm, ICM20948_REG_MEM_START_ADDR,
						offset);
		if (ret)
			return ret;
		ret = icm20948_read_regs_locked(icm, ICM20948_REG_MEM_R_W,
						verify_buf, chunk);
		if (ret)
			return ret;
		if (memcmp(fw + pos, verify_buf, chunk) != 0) {
			icm_err(icm->dev, "DMP SRAM verify mismatch at 0x%04X\n",
				mem_addr);
			return -EIO;
		}

		mem_addr += chunk;
		pos += chunk;
	}

	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_2);
	if (ret)
		return ret;
	ret = icm20948_write_reg_locked(icm, ICM20948_REG_PRGM_START_ADDRH,
					(u8)(prgm_start >> 8));
	if (ret == 0)
		ret = icm20948_write_reg_locked(icm, ICM20948_REG_PRGM_START_ADDRL,
						(u8)(prgm_start & 0xFF));
	icm20948_select_bank_locked(icm, ICM20948_BANK_0);
	if (ret)
		return ret;

	icm->dmp_loaded = true;
	icm->dmp_fw_size = size;
	icm->dmp_start_addr = prgm_start;
	icm_info(icm->dev, "DMP firmware loaded & verified (%u bytes, start=0x%04X)\n",
		 size, prgm_start);
	return 0;
}

static int icm20948_get_fifo_count_locked(struct icm20948_dev *icm, u16 *count)
{
	u8 buf[2];
	int ret;

	ret = icm20948_select_bank_locked(icm, ICM20948_BANK_0);
	if (ret)
		return ret;
	ret = icm20948_read_regs_locked(icm, ICM20948_REG_FIFO_COUNTH, buf, 2);
	if (ret)
		return ret;
	*count = (u16)(((buf[0] & 0x1F) << 8) | buf[1]);
	return 0;
}

static irqreturn_t icm20948_irq_thread(int irq, void *data)
{
	struct icm20948_dev *icm = data;
	unsigned long now = jiffies;
	u8 status_buf[2];

	mutex_lock(&icm->lock);
	icm->irq_count++;

	/*
	 * Runaway IRQ storm guard: never emit uevents (0% udevd CPU), and if
	 * hardware pin noise ever triggers >150 IRQs within 100ms while ODR is
	 * <=500Hz, auto-mask chip IRQ to protect CPU cores.
	 */
	if (!icm->storm_window_init ||
	    time_after(now, icm->storm_window_jiffies + msecs_to_jiffies(100))) {
		icm->storm_window_init = true;
		icm->storm_window_jiffies = now;
		icm->storm_window_irqs = 1;
	} else {
		icm->storm_window_irqs++;
		if (icm->storm_window_irqs > 150) {
			icm_err(icm->dev,
				"IRQ storm detected (%u IRQs/100ms), masking INT\n",
				icm->storm_window_irqs);
			WRITE_ONCE(icm->irq_enabled, false);
			icm20948_update_irq_mask_locked(icm);
			mutex_unlock(&icm->lock);
			wake_up_interruptible(&icm->waitq);
			return IRQ_HANDLED;
		}
	}

	if (icm->hw_ready && !icm->sleeping) {
		if (icm->dmp_enabled) {
			icm20948_select_bank_locked(icm, ICM20948_BANK_0);
			icm20948_read_regs_locked(icm, ICM20948_REG_INT_STATUS,
						  status_buf, 2);
			icm->sample_seq++;
		} else {
			icm20948_read_burst_locked(icm);
		}
	}
	mutex_unlock(&icm->lock);

	wake_up_interruptible(&icm->waitq);
	return IRQ_HANDLED;
}

/* ========================= Sysfs Attributes ========================= */

static ssize_t accel_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);
	struct icm20948_sample s;
	int ret = icm ? icm20948_get_sample(icm, &s) : -ENODEV;

	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%d %d %d\n",
			 s.accel.x, s.accel.y, s.accel.z);
}
static DEVICE_ATTR_RO(accel);

static ssize_t gyro_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);
	struct icm20948_sample s;
	int ret = icm ? icm20948_get_sample(icm, &s) : -ENODEV;

	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%d %d %d\n",
			 s.gyro.x, s.gyro.y, s.gyro.z);
}
static DEVICE_ATTR_RO(gyro);

static ssize_t mag_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);
	struct icm20948_sample s;
	int ret;

	if (!icm || !icm->mag_present)
		return -ENODEV;
	ret = icm20948_get_sample(icm, &s);
	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%d %d %d\n",
			 s.mag.x, s.mag.y, s.mag.z);
}
static DEVICE_ATTR_RO(mag);

static ssize_t temperature_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);
	struct icm20948_sample s;
	int ret = icm ? icm20948_get_sample(icm, &s) : -ENODEV;

	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%d\n", s.temp_mdegc);
}
static DEVICE_ATTR_RO(temperature);

static ssize_t sample_rate_hz_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	return scnprintf(buf, PAGE_SIZE, "%u\n", icm->sample_rate_hz);
}

static ssize_t sample_rate_hz_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);
	u16 rate;
	u8 new_mag;
	int ret;

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	ret = kstrtou16(buf, 0, &rate);
	if (ret)
		return ret;
	if (rate != 0 && (rate < 5 || rate > 500))
		return -EINVAL;

	mutex_lock(&icm->lock);
	if (!icm->hw_ready || icm->removing) {
		mutex_unlock(&icm->lock);
		return -ENODEV;
	}
	if (icm->sleeping) {
		mutex_unlock(&icm->lock);
		return -EBUSY;
	}
	WRITE_ONCE(icm->sample_rate_hz, rate);
	ret = icm20948_apply_odr_and_fs_locked(icm);
	if (ret == 0 && icm->mag_present && icm->mag_mode != AK09916_MODE_POWER_DOWN) {
		new_mag = icm20948_rate_to_mag_mode(rate);
		if (new_mag != icm->mag_mode)
			icm20948_set_mag_mode_locked(icm, new_mag);
	}
	if (ret == 0)
		ret = icm20948_update_irq_mask_locked(icm);
	mutex_unlock(&icm->lock);

	if (ret == 0 && rate == 0)
		wake_up_interruptible(&icm->waitq);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(sample_rate_hz);

static ssize_t irq_enable_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	return scnprintf(buf, PAGE_SIZE, "%u\n", icm->irq_enabled ? 1 : 0);
}

static ssize_t irq_enable_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);
	bool en;
	int ret;

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	ret = kstrtobool(buf, &en);
	if (ret)
		return ret;

	mutex_lock(&icm->lock);
	if (!icm->hw_ready || icm->removing) {
		mutex_unlock(&icm->lock);
		return -ENODEV;
	}
	WRITE_ONCE(icm->irq_enabled, en);
	icm->irq_force_sysfs = en;
	icm->storm_window_irqs = 0;
	ret = icm->sleeping ? 0 : icm20948_update_irq_mask_locked(icm);
	mutex_unlock(&icm->lock);

	if (ret == 0 && !en)
		wake_up_interruptible(&icm->waitq);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(irq_enable);

static ssize_t irq_count_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	return scnprintf(buf, PAGE_SIZE, "%llu\n", icm->irq_count);
}
static DEVICE_ATTR_RO(irq_count);

static ssize_t accel_fs_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	return scnprintf(buf, PAGE_SIZE, "%u\n", icm->accel_fs_g);
}

static ssize_t accel_fs_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);
	u16 fs;
	int ret;

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	ret = kstrtou16(buf, 0, &fs);
	if (ret)
		return ret;
	if (fs != 2 && fs != 4 && fs != 8 && fs != 16)
		return -EINVAL;

	mutex_lock(&icm->lock);
	if (!icm->hw_ready || icm->removing) {
		mutex_unlock(&icm->lock);
		return -ENODEV;
	}
	if (icm->sleeping) {
		mutex_unlock(&icm->lock);
		return -EBUSY;
	}
	icm->accel_fs_g = fs;
	ret = icm20948_apply_odr_and_fs_locked(icm);
	mutex_unlock(&icm->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(accel_fs);

static ssize_t gyro_fs_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	return scnprintf(buf, PAGE_SIZE, "%u\n", icm->gyro_fs_dps);
}

static ssize_t gyro_fs_store(struct device *dev,
			     struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);
	u16 fs;
	int ret;

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	ret = kstrtou16(buf, 0, &fs);
	if (ret)
		return ret;
	if (fs != 250 && fs != 500 && fs != 1000 && fs != 2000)
		return -EINVAL;

	mutex_lock(&icm->lock);
	if (!icm->hw_ready || icm->removing) {
		mutex_unlock(&icm->lock);
		return -ENODEV;
	}
	if (icm->sleeping) {
		mutex_unlock(&icm->lock);
		return -EBUSY;
	}
	icm->gyro_fs_dps = fs;
	ret = icm20948_apply_odr_and_fs_locked(icm);
	mutex_unlock(&icm->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(gyro_fs);

static ssize_t mag_mode_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	return scnprintf(buf, PAGE_SIZE, "0x%02X\n", icm->mag_mode);
}

static ssize_t mag_mode_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);
	unsigned int mode;
	int ret;

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	ret = kstrtouint(buf, 0, &mode);
	if (ret || mode > 0xFF)
		return -EINVAL;

	mutex_lock(&icm->lock);
	if (!icm->hw_ready || icm->removing) {
		mutex_unlock(&icm->lock);
		return -ENODEV;
	}
	if (icm->sleeping) {
		mutex_unlock(&icm->lock);
		return -EBUSY;
	}
	ret = icm20948_set_mag_mode_locked(icm, (u8)mode);
	mutex_unlock(&icm->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(mag_mode);

static ssize_t dmp_loaded_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	return scnprintf(buf, PAGE_SIZE, "%u\n", icm->dmp_loaded ? 1 : 0);
}
static DEVICE_ATTR_RO(dmp_loaded);

static ssize_t dmp_enable_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	return scnprintf(buf, PAGE_SIZE, "%u\n", icm->dmp_enabled ? 1 : 0);
}

static ssize_t dmp_enable_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);
	bool en;
	int ret;

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	ret = kstrtobool(buf, &en);
	if (ret)
		return ret;

	mutex_lock(&icm->lock);
	if (!icm->hw_ready || icm->removing)
		ret = -ENODEV;
	else
		ret = icm20948_set_dmp_enable_locked(icm, en);
	mutex_unlock(&icm->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(dmp_enable);

static ssize_t fifo_count_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);
	u16 cnt = 0;
	int ret;

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	mutex_lock(&icm->lock);
	if (!icm->hw_ready || icm->removing)
		ret = -ENODEV;
	else if (icm->sleeping)
		ret = -EBUSY;
	else
		ret = icm20948_get_fifo_count_locked(icm, &cnt);
	mutex_unlock(&icm->lock);
	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%u\n", cnt);
}
static DEVICE_ATTR_RO(fifo_count);

static ssize_t sleep_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	return scnprintf(buf, PAGE_SIZE, "%u\n", icm->sleeping ? 1 : 0);
}

static ssize_t sleep_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);
	bool sleep;
	int ret;

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	ret = kstrtobool(buf, &sleep);
	if (ret)
		return ret;

	mutex_lock(&icm->lock);
	if (!icm->hw_ready || icm->removing)
		ret = -ENODEV;
	else if (icm->pm_suspended)
		ret = -EBUSY;
	else
		ret = icm20948_set_sleep_locked(icm, sleep);
	mutex_unlock(&icm->lock);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(sleep);

static ssize_t status_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct icm20948_dev *icm = icm20948_from_dev(dev);
	struct icm20948_sample s;
	bool sleeping;
	int ret;

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	mutex_lock(&icm->lock);
	sleeping = icm->sleeping;
	if (sleeping)
		s = icm->sample;
	mutex_unlock(&icm->lock);

	if (!sleeping) {
		ret = icm20948_get_sample(icm, &s);
		if (ret)
			return ret;
	}

	return scnprintf(buf, PAGE_SIZE,
		"chip=ICM-20948 who_am_i=0x%02X bus=i2c-%d addr=0x%02X hw_ready=%d sleep=%d\n"
		"mag=%s wia=0x%02X:0x%02X mag_mode=0x%02X\n"
		"sample_rate_hz=%u accel_fs=%ug gyro_fs=%udps\n"
		"irq=%d irq_registered=%d irq_enable=%d irq_count=%llu sample_seq=%llu\n"
		"dmp_loaded=%d dmp_enable=%d dmp_fw_size=%u dmp_start=0x%04X\n"
		"accel=%d %d %d\n"
		"gyro=%d %d %d\n"
		"mag_xyz=%d %d %d\n"
		"temp_mdegc=%d (%d.%03d C)\n",
		icm->who_am_i, icm->client->adapter->nr, icm->client->addr,
		icm->hw_ready ? 1 : 0, sleeping ? 1 : 0,
		icm->mag_present ? "AK09916" : "none",
		icm->mag_wia1, icm->mag_wia2, icm->mag_mode,
		icm->sample_rate_hz, icm->accel_fs_g, icm->gyro_fs_dps,
		icm->client->irq, icm->irq_registered ? 1 : 0,
		icm->irq_enabled ? 1 : 0, icm->irq_count, icm->sample_seq,
		icm->dmp_loaded ? 1 : 0, icm->dmp_enabled ? 1 : 0,
		icm->dmp_fw_size, icm->dmp_start_addr,
		s.accel.x, s.accel.y, s.accel.z,
		s.gyro.x, s.gyro.y, s.gyro.z,
		s.mag.x, s.mag.y, s.mag.z,
		s.temp_mdegc, s.temp_mdegc / 1000, abs(s.temp_mdegc % 1000));
}
static DEVICE_ATTR_RO(status);

static ssize_t sensor_status_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	return status_show(dev, attr, buf);
}
static DEVICE_ATTR_RO(sensor_status);

static ssize_t dmp_firmware_write(struct file *filp, struct kobject *kobj,
				  struct bin_attribute *bin_attr,
				  char *buf, loff_t off, size_t count)
{
	struct device *dev = kobj_to_dev(kobj);
	struct icm20948_dev *icm = icm20948_from_dev(dev);
	u16 load_addr;
	int ret;

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	if (count == 0)
		return 0;
	if (off < 0 || off + count > ICM20948_DMP_MAX_FW_SIZE - ICM20948_DMP_LOAD_OFFSET)
		return -EFBIG;

	load_addr = (u16)(ICM20948_DMP_LOAD_OFFSET + off);
	mutex_lock(&icm->lock);
	if (!icm->hw_ready || icm->removing) {
		mutex_unlock(&icm->lock);
		return -ENODEV;
	}
	ret = icm20948_load_dmp_fw_locked(icm, (const u8 *)buf, (u32)count,
					  ICM20948_DMP_DEFAULT_START_ADDR,
					  load_addr);
	if (ret == 0)
		icm->dmp_fw_size = (u32)(off + count);
	mutex_unlock(&icm->lock);

	return ret ? ret : (ssize_t)count;
}
static struct bin_attribute bin_attr_dmp_firmware = {
	.attr = {
		.name = "dmp_firmware",
		.mode = 0200,
	},
	.size = ICM20948_DMP_MAX_FW_SIZE,
	.write = dmp_firmware_write,
};

static struct attribute *icm20948_attrs[] = {
	&dev_attr_accel.attr,
	&dev_attr_gyro.attr,
	&dev_attr_mag.attr,
	&dev_attr_temperature.attr,
	&dev_attr_sample_rate_hz.attr,
	&dev_attr_irq_enable.attr,
	&dev_attr_irq_count.attr,
	&dev_attr_accel_fs.attr,
	&dev_attr_gyro_fs.attr,
	&dev_attr_mag_mode.attr,
	&dev_attr_dmp_loaded.attr,
	&dev_attr_dmp_enable.attr,
	&dev_attr_fifo_count.attr,
	&dev_attr_sleep.attr,
	&dev_attr_status.attr,
	&dev_attr_sensor_status.attr,
	NULL,
};

static struct bin_attribute *icm20948_bin_attrs[] = {
	&bin_attr_dmp_firmware,
	NULL,
};

static const struct attribute_group icm20948_attr_group = {
	.attrs = icm20948_attrs,
	.bin_attrs = icm20948_bin_attrs,
};

static const struct attribute_group *icm20948_attr_groups[] = {
	&icm20948_attr_group,
	NULL,
};

/* ==================== /dev/icm20948 Character Device ==================== */

struct icm20948_fh {
	struct icm20948_dev *icm;
	u64 last_seq;
};

static int icm20948_misc_open(struct inode *inode, struct file *file)
{
	struct icm20948_dev *icm = container_of(file->private_data,
						struct icm20948_dev, miscdev);
	struct icm20948_fh *fh;

	fh = kzalloc(sizeof(*fh), GFP_KERNEL);
	if (!fh)
		return -ENOMEM;

	mutex_lock(&icm->lock);
	if (icm->removing) {
		mutex_unlock(&icm->lock);
		kfree(fh);
		return -ENODEV;
	}
	icm->open_count++;
	if (icm->open_count == 1 && icm->hw_ready && !icm->sleeping) {
		icm->storm_window_init = false;
		icm->storm_window_irqs = 0;
		icm20948_read_burst_locked(icm);
		icm20948_update_irq_mask_locked(icm);
	}
	fh->icm = icm;
	fh->last_seq = READ_ONCE(icm->sample_seq);
	mutex_unlock(&icm->lock);

	file->private_data = fh;
	return 0;
}

static int icm20948_misc_release(struct inode *inode, struct file *file)
{
	struct icm20948_fh *fh = file->private_data;
	struct icm20948_dev *icm = fh ? fh->icm : NULL;

	if (icm) {
		mutex_lock(&icm->lock);
		if (icm->open_count > 0)
			icm->open_count--;
		if (icm->open_count == 0 && icm->hw_ready &&
		    !icm->removing && !icm->sleeping)
			icm20948_update_irq_mask_locked(icm);
		mutex_unlock(&icm->lock);
	}
	kfree(fh);
	file->private_data = NULL;
	return 0;
}

static __poll_t icm20948_misc_poll(struct file *file, poll_table *wait)
{
	struct icm20948_fh *fh = file->private_data;
	struct icm20948_dev *icm = fh ? fh->icm : g_icm20948;

	if (!icm)
		return EPOLLERR;

	poll_wait(file, &icm->waitq, wait);
	if (READ_ONCE(icm->removing))
		return EPOLLHUP | EPOLLERR;
	if (READ_ONCE(icm->sample_seq) != fh->last_seq)
		return EPOLLIN | EPOLLRDNORM;
	if (!READ_ONCE(icm->sleeping) &&
	    (!READ_ONCE(icm->irq_registered) || !READ_ONCE(icm->irq_enabled) ||
	     READ_ONCE(icm->sample_rate_hz) == 0))
		return EPOLLIN | EPOLLRDNORM;
	return 0;
}

static ssize_t icm20948_misc_read(struct file *file, char __user *buf,
				  size_t count, loff_t *ppos)
{
	struct icm20948_fh *fh = file->private_data;
	struct icm20948_dev *icm = fh ? fh->icm : g_icm20948;
	struct icm20948_sample s;
	int ret;

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;
	if (count < sizeof(s))
		return -EINVAL;

	if (READ_ONCE(icm->irq_registered) && READ_ONCE(icm->irq_enabled) &&
	    READ_ONCE(icm->sample_rate_hz) > 0 && !READ_ONCE(icm->sleeping)) {
		if (READ_ONCE(icm->sample_seq) == fh->last_seq) {
			if (file->f_flags & O_NONBLOCK)
				return -EAGAIN;
			ret = wait_event_interruptible(icm->waitq,
				READ_ONCE(icm->removing) ||
				READ_ONCE(icm->sample_seq) != fh->last_seq ||
				!READ_ONCE(icm->irq_enabled) ||
				READ_ONCE(icm->sample_rate_hz) == 0 ||
				READ_ONCE(icm->sleeping));
			if (ret)
				return ret;
			if (READ_ONCE(icm->removing))
				return -ENODEV;
		}
	}

	ret = icm20948_get_sample(icm, &s);
	if (ret)
		return ret;

	fh->last_seq = READ_ONCE(icm->sample_seq);
	if (copy_to_user(buf, &s, sizeof(s)))
		return -EFAULT;
	return sizeof(s);
}

static int icm20948_ioctl_read_fifo(struct icm20948_dev *icm, unsigned long arg)
{
	struct icm20948_fifo_xfer xfer;
	u8 *kbuf;
	u16 avail = 0, to_read, pos = 0;
	int ret;

	if (copy_from_user(&xfer, (void __user *)arg, sizeof(xfer)))
		return -EFAULT;
	if (xfer.max_len == 0)
		return -EINVAL;

	mutex_lock(&icm->lock);
	if (!icm->hw_ready || icm->removing) {
		mutex_unlock(&icm->lock);
		return -ENODEV;
	}
	if (icm->sleeping) {
		mutex_unlock(&icm->lock);
		return -EBUSY;
	}
	ret = icm20948_get_fifo_count_locked(icm, &avail);
	if (ret || avail == 0) {
		mutex_unlock(&icm->lock);
		xfer.bytes_read = 0;
		if (ret == 0 && copy_to_user((void __user *)arg, &xfer, sizeof(xfer)))
			return -EFAULT;
		return ret;
	}

	to_read = (u16)min_t(u32, avail, min_t(u32, xfer.max_len, 4096U));
	kbuf = kmalloc(to_read, GFP_KERNEL);
	if (!kbuf) {
		mutex_unlock(&icm->lock);
		return -ENOMEM;
	}

	while (pos < to_read) {
		u16 chunk = min_t(u16, to_read - pos, 32U);

		ret = icm20948_read_regs_locked(icm, ICM20948_REG_FIFO_R_W,
						kbuf + pos, chunk);
		if (ret)
			break;
		pos += chunk;
	}
	mutex_unlock(&icm->lock);

	if (ret == 0) {
		xfer.bytes_read = to_read;
		if (copy_to_user((void __user *)(uintptr_t)xfer.buf_ptr,
				 kbuf, to_read) ||
		    copy_to_user((void __user *)arg, &xfer, sizeof(xfer)))
			ret = -EFAULT;
	}
	kfree(kbuf);
	return ret;
}

static int icm20948_ioctl_load_dmp(struct icm20948_dev *icm, unsigned long arg)
{
	struct icm20948_dmp_fw req;
	u8 *fw_buf;
	int ret;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (req.size == 0 || req.size > ICM20948_DMP_MAX_FW_SIZE)
		return -EINVAL;

	fw_buf = memdup_user((const void __user *)(uintptr_t)req.data_ptr,
			     req.size);
	if (IS_ERR(fw_buf))
		return PTR_ERR(fw_buf);

	mutex_lock(&icm->lock);
	if (!icm->hw_ready || icm->removing) {
		mutex_unlock(&icm->lock);
		kfree(fw_buf);
		return -ENODEV;
	}
	ret = icm20948_load_dmp_fw_locked(icm, fw_buf, req.size,
					  req.start_addr, req.load_offset);
	mutex_unlock(&icm->lock);

	kfree(fw_buf);
	return ret;
}

static long icm20948_misc_ioctl(struct file *file, unsigned int cmd,
				unsigned long arg)
{
	struct icm20948_fh *fh = file->private_data;
	struct icm20948_dev *icm = fh ? fh->icm : g_icm20948;
	struct icm20948_sample s;
	int ret = 0;

	if (!icm || READ_ONCE(icm->removing))
		return -ENODEV;

	switch (cmd) {
	case ICM20948_GET_ACCEL:
		ret = icm20948_get_sample(icm, &s);
		if (ret == 0 && copy_to_user((void __user *)arg, &s.accel,
					     sizeof(s.accel)))
			ret = -EFAULT;
		break;

	case ICM20948_GET_GYRO:
		ret = icm20948_get_sample(icm, &s);
		if (ret == 0 && copy_to_user((void __user *)arg, &s.gyro,
					     sizeof(s.gyro)))
			ret = -EFAULT;
		break;

	case ICM20948_GET_MAG:
		if (!icm->mag_present)
			return -ENODEV;
		ret = icm20948_get_sample(icm, &s);
		if (ret == 0 && copy_to_user((void __user *)arg, &s.mag,
					     sizeof(s.mag)))
			ret = -EFAULT;
		break;

	case ICM20948_GET_TEMP:
		ret = icm20948_get_sample(icm, &s);
		if (ret == 0 && copy_to_user((void __user *)arg, &s.temp_mdegc,
					     sizeof(s.temp_mdegc)))
			ret = -EFAULT;
		break;

	case ICM20948_GET_PRESS:
	case ICM20948_GET_BMP280_CALIB:
		/* Board has no external BMP280 barometer */
		ret = -ENODEV;
		break;

	case ICM20948_SET_MAG_MODE: {
		u8 mode;

		if (copy_from_user(&mode, (void __user *)arg, sizeof(mode)))
			return -EFAULT;
		mutex_lock(&icm->lock);
		if (!icm->hw_ready || icm->removing) {
			mutex_unlock(&icm->lock);
			return -ENODEV;
		}
		if (icm->sleeping) {
			mutex_unlock(&icm->lock);
			return -EBUSY;
		}
		ret = icm20948_set_mag_mode_locked(icm, mode);
		mutex_unlock(&icm->lock);
		break;
	}

	case ICM20948_GET_MAG_MODE:
		if (copy_to_user((void __user *)arg, &icm->mag_mode,
				 sizeof(icm->mag_mode)))
			ret = -EFAULT;
		break;

	case ICM20948_GET_ALL:
		ret = icm20948_get_sample(icm, &s);
		if (ret == 0) {
			if (fh)
				fh->last_seq = READ_ONCE(icm->sample_seq);
			if (copy_to_user((void __user *)arg, &s, sizeof(s)))
				ret = -EFAULT;
		}
		break;

	case ICM20948_SET_SAMPLE_RATE: {
		u16 rate;
		u8 new_mag;

		if (copy_from_user(&rate, (void __user *)arg, sizeof(rate)))
			return -EFAULT;
		if (rate != 0 && (rate < 5 || rate > 500))
			return -EINVAL;
		mutex_lock(&icm->lock);
		if (!icm->hw_ready || icm->removing) {
			mutex_unlock(&icm->lock);
			return -ENODEV;
		}
		if (icm->sleeping) {
			mutex_unlock(&icm->lock);
			return -EBUSY;
		}
		WRITE_ONCE(icm->sample_rate_hz, rate);
		ret = icm20948_apply_odr_and_fs_locked(icm);
		if (ret == 0 && icm->mag_present &&
		    icm->mag_mode != AK09916_MODE_POWER_DOWN) {
			new_mag = icm20948_rate_to_mag_mode(rate);
			if (new_mag != icm->mag_mode)
				icm20948_set_mag_mode_locked(icm, new_mag);
		}
		if (ret == 0)
			ret = icm20948_update_irq_mask_locked(icm);
		mutex_unlock(&icm->lock);
		if (ret == 0 && rate == 0)
			wake_up_interruptible(&icm->waitq);
		break;
	}

	case ICM20948_GET_SAMPLE_RATE:
		if (copy_to_user((void __user *)arg, &icm->sample_rate_hz,
				 sizeof(icm->sample_rate_hz)))
			ret = -EFAULT;
		break;

	case ICM20948_SET_ACCEL_FS: {
		u16 fs;

		if (copy_from_user(&fs, (void __user *)arg, sizeof(fs)))
			return -EFAULT;
		if (fs != 2 && fs != 4 && fs != 8 && fs != 16)
			return -EINVAL;
		mutex_lock(&icm->lock);
		if (!icm->hw_ready || icm->removing) {
			mutex_unlock(&icm->lock);
			return -ENODEV;
		}
		if (icm->sleeping) {
			mutex_unlock(&icm->lock);
			return -EBUSY;
		}
		icm->accel_fs_g = fs;
		ret = icm20948_apply_odr_and_fs_locked(icm);
		mutex_unlock(&icm->lock);
		break;
	}

	case ICM20948_SET_GYRO_FS: {
		u16 fs;

		if (copy_from_user(&fs, (void __user *)arg, sizeof(fs)))
			return -EFAULT;
		if (fs != 250 && fs != 500 && fs != 1000 && fs != 2000)
			return -EINVAL;
		mutex_lock(&icm->lock);
		if (!icm->hw_ready || icm->removing) {
			mutex_unlock(&icm->lock);
			return -ENODEV;
		}
		if (icm->sleeping) {
			mutex_unlock(&icm->lock);
			return -EBUSY;
		}
		icm->gyro_fs_dps = fs;
		ret = icm20948_apply_odr_and_fs_locked(icm);
		mutex_unlock(&icm->lock);
		break;
	}

	case ICM20948_SET_IRQ_EN: {
		u8 en;

		if (copy_from_user(&en, (void __user *)arg, sizeof(en)))
			return -EFAULT;
		mutex_lock(&icm->lock);
		if (!icm->hw_ready || icm->removing) {
			mutex_unlock(&icm->lock);
			return -ENODEV;
		}
		if (icm->sleeping) {
			mutex_unlock(&icm->lock);
			return -EBUSY;
		}
		WRITE_ONCE(icm->irq_enabled, !!en);
		icm->storm_window_irqs = 0;
		ret = icm20948_update_irq_mask_locked(icm);
		mutex_unlock(&icm->lock);
		if (ret == 0 && !en)
			wake_up_interruptible(&icm->waitq);
		break;
	}

	case ICM20948_LOAD_DMP_FW:
		ret = icm20948_ioctl_load_dmp(icm, arg);
		break;

	case ICM20948_SET_DMP_EN: {
		u8 en;

		if (copy_from_user(&en, (void __user *)arg, sizeof(en)))
			return -EFAULT;
		mutex_lock(&icm->lock);
		if (!icm->hw_ready || icm->removing) {
			mutex_unlock(&icm->lock);
			return -ENODEV;
		}
		ret = icm20948_set_dmp_enable_locked(icm, !!en);
		mutex_unlock(&icm->lock);
		break;
	}

	case ICM20948_GET_FIFO_COUNT: {
		u16 cnt = 0;

		mutex_lock(&icm->lock);
		if (!icm->hw_ready || icm->removing)
			ret = -ENODEV;
		else if (icm->sleeping)
			ret = -EBUSY;
		else
			ret = icm20948_get_fifo_count_locked(icm, &cnt);
		mutex_unlock(&icm->lock);
		if (ret == 0 && copy_to_user((void __user *)arg, &cnt, sizeof(cnt)))
			ret = -EFAULT;
		break;
	}

	case ICM20948_READ_FIFO:
		ret = icm20948_ioctl_read_fifo(icm, arg);
		break;

	default:
		ret = -ENOTTY;
		break;
	}

	return ret;
}

static const struct file_operations icm20948_misc_fops = {
	.owner		= THIS_MODULE,
	.open		= icm20948_misc_open,
	.release	= icm20948_misc_release,
	.read		= icm20948_misc_read,
	.poll		= icm20948_misc_poll,
	.unlocked_ioctl	= icm20948_misc_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= icm20948_misc_ioctl,
#endif
	.llseek		= no_llseek,
};

static int icm20948_probe(struct i2c_client *client,
			  const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct icm20948_dev *icm;
	int ret;

	icm = devm_kzalloc(dev, sizeof(*icm), GFP_KERNEL);
	if (!icm)
		return -ENOMEM;

	icm->client = client;
	icm->dev = dev;
	mutex_init(&icm->lock);
	init_waitqueue_head(&icm->waitq);
	i2c_set_clientdata(client, icm);

	/* Default user-requested parameters: 10Hz IRQ, 2g, 1000dps, 10Hz mag */
	icm->cur_bank = 0xFF;
	icm->sample_rate_hz = 10;
	icm->accel_fs_g = 2;
	icm->gyro_fs_dps = 1000;
	icm->mag_mode = AK09916_MODE_CONT_10HZ;
	icm->irq_enabled = true;

	/* Accept client->irq directly, or fallback to irq-gpios / int-gpios (PE05) */
	icm->int_gpio = devm_gpiod_get_optional(dev, "irq", GPIOD_IN);
	if (IS_ERR(icm->int_gpio)) {
		if (PTR_ERR(icm->int_gpio) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		icm_err(dev, "Failed to get irq-gpios: %ld\n",
			PTR_ERR(icm->int_gpio));
		icm->int_gpio = NULL;
	}
	if (!icm->int_gpio) {
		icm->int_gpio = devm_gpiod_get_optional(dev, "int", GPIOD_IN);
		if (IS_ERR(icm->int_gpio)) {
			if (PTR_ERR(icm->int_gpio) == -EPROBE_DEFER)
				return -EPROBE_DEFER;
			icm_err(dev, "Failed to get int-gpios: %ld\n",
				PTR_ERR(icm->int_gpio));
			icm->int_gpio = NULL;
		}
	}

	if (!client->irq && icm->int_gpio) {
		int gpio_irq = gpiod_to_irq(icm->int_gpio);

		if (gpio_irq > 0)
			client->irq = gpio_irq;
	}

	g_icm20948 = icm;

	/* Initialize hardware before registering IRQ so INT1 starts clean */
	mutex_lock(&icm->lock);
	ret = icm20948_hw_init_locked(icm);
	mutex_unlock(&icm->lock);
	if (ret) {
		icm_err(dev, "ICM-20948 hardware init failed: %d\n", ret);
		g_icm20948 = NULL;
		return ret;
	}

	if (client->irq > 0) {
		ret = devm_request_threaded_irq(dev, client->irq, NULL,
						icm20948_irq_thread,
						IRQF_TRIGGER_FALLING |
						IRQF_ONESHOT,
						ICM20948_DRV_NAME, icm);
		if (ret) {
			icm_err(dev, "Failed to request IRQ %d: %d (on-demand fallback)\n",
				client->irq, ret);
			icm->irq_registered = false;
		} else {
			icm->irq_registered = true;
			mutex_lock(&icm->lock);
			icm20948_update_irq_mask_locked(icm);
			mutex_unlock(&icm->lock);
		}
	}

	/* 1. Register /sys/devices/platform/icm20948/ */
	icm->pdev = platform_device_register_simple(ICM20948_DRV_NAME, -1,
						    NULL, 0);
	if (IS_ERR(icm->pdev)) {
		ret = PTR_ERR(icm->pdev);
		icm->pdev = NULL;
		goto err_disable_irq;
	}
	platform_set_drvdata(icm->pdev, icm);
	ret = sysfs_create_group(&icm->pdev->dev.kobj, &icm20948_attr_group);
	if (ret)
		goto err_pdev;

	/* 2. Register /sys/class/imu_sensor/icm20948/ */
	icm->imu_class = class_create(THIS_MODULE, ICM20948_CLASS_NAME);
	if (!IS_ERR(icm->imu_class)) {
		icm->class_dev = device_create_with_groups(icm->imu_class, dev,
							   MKDEV(0, 0), icm,
							   icm20948_attr_groups,
							   ICM20948_DRV_NAME);
		if (IS_ERR(icm->class_dev))
			icm->class_dev = NULL;
	} else {
		icm->imu_class = NULL;
	}

	/* 3. Register /dev/icm20948 and /sys/class/misc/icm20948/ */
	icm->miscdev.minor = MISC_DYNAMIC_MINOR;
	icm->miscdev.name = ICM20948_DRV_NAME;
	icm->miscdev.fops = &icm20948_misc_fops;
	icm->miscdev.mode = 0666;
	ret = misc_register(&icm->miscdev);
	if (ret) {
		icm_err(dev, "Failed to register /dev/icm20948: %d\n", ret);
		goto err_class;
	}
	if (icm->miscdev.this_device) {
		/* Never overwrite miscdev.this_device drvdata: misc_deregister()
		 * expects drvdata == &icm->miscdev inside misc_devnode(). */
		if (sysfs_create_group(&icm->miscdev.this_device->kobj,
				       &icm20948_attr_group))
			dev_warn(dev, "misc sysfs group attach warning\n");
		else
			icm->misc_sysfs_created = true;
	}

	/* 4. Expose attributes on /sys/bus/i2c/devices/5-0068/ */
	if (sysfs_create_group(&dev->kobj, &icm20948_attr_group))
		dev_warn(dev, "i2c client sysfs group attach warning\n");
	else
		icm->i2c_sysfs_created = true;

	icm_info(dev,
		 "ICM-20948 ready (WHO_AM_I=0x%02X, mag=%s, rate=%uHz, irq=%d)\n",
		 icm->who_am_i, icm->mag_present ? "AK09916" : "none",
		 icm->sample_rate_hz, icm->irq_registered ? client->irq : -1);
	return 0;

err_class:
	if (icm->class_dev && icm->imu_class)
		device_destroy(icm->imu_class, MKDEV(0, 0));
	if (icm->imu_class)
		class_destroy(icm->imu_class);
	sysfs_remove_group(&icm->pdev->dev.kobj, &icm20948_attr_group);
err_pdev:
	platform_device_unregister(icm->pdev);
err_disable_irq:
	if (icm->irq_registered && client->irq > 0) {
		disable_irq(client->irq);
		devm_free_irq(&client->dev, client->irq, icm);
		WRITE_ONCE(icm->irq_registered, false);
	}
	mutex_lock(&icm->lock);
	WRITE_ONCE(icm->removing, true);
	WRITE_ONCE(icm->irq_enabled, false);
	if (icm->hw_ready && !icm->sleeping)
		icm20948_set_sleep_locked(icm, true);
	icm->hw_ready = false;
	mutex_unlock(&icm->lock);
	g_icm20948 = NULL;
	return ret;
}

static int icm20948_remove(struct i2c_client *client)
{
	struct icm20948_dev *icm = i2c_get_clientdata(client);

	if (!icm)
		return 0;

	WRITE_ONCE(icm->removing, true);
	WRITE_ONCE(icm->irq_enabled, false);

	if (icm->irq_registered && client->irq > 0) {
		disable_irq(client->irq);
		devm_free_irq(&client->dev, client->irq, icm);
		WRITE_ONCE(icm->irq_registered, false);
	}

	mutex_lock(&icm->lock);
	if (icm->hw_ready && !icm->sleeping)
		icm20948_set_sleep_locked(icm, true);
	else if (icm->hw_ready)
		icm20948_update_irq_mask_locked(icm);
	icm->hw_ready = false;
	mutex_unlock(&icm->lock);

	wake_up_interruptible(&icm->waitq);

	if (icm->i2c_sysfs_created) {
		sysfs_remove_group(&client->dev.kobj, &icm20948_attr_group);
		icm->i2c_sysfs_created = false;
	}
	if (icm->misc_sysfs_created && icm->miscdev.this_device) {
		sysfs_remove_group(&icm->miscdev.this_device->kobj,
				   &icm20948_attr_group);
		icm->misc_sysfs_created = false;
	}
	misc_deregister(&icm->miscdev);

	if (icm->class_dev && icm->imu_class)
		device_destroy(icm->imu_class, MKDEV(0, 0));
	if (icm->imu_class)
		class_destroy(icm->imu_class);

	if (icm->pdev) {
		sysfs_remove_group(&icm->pdev->dev.kobj, &icm20948_attr_group);
		platform_device_unregister(icm->pdev);
	}

	g_icm20948 = NULL;
	return 0;
}

static void icm20948_shutdown(struct i2c_client *client)
{
	struct icm20948_dev *icm = i2c_get_clientdata(client);

	if (!icm)
		return;

	WRITE_ONCE(icm->removing, true);
	WRITE_ONCE(icm->irq_enabled, false);

	if (icm->irq_registered && client->irq > 0)
		disable_irq(client->irq);

	mutex_lock(&icm->lock);
	if (icm->hw_ready && !icm->sleeping)
		icm20948_set_sleep_locked(icm, true);
	else if (icm->hw_ready)
		icm20948_update_irq_mask_locked(icm);
	icm->hw_ready = false;
	mutex_unlock(&icm->lock);

	wake_up_interruptible(&icm->waitq);
}

static int __maybe_unused icm20948_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct icm20948_dev *icm = i2c_get_clientdata(client);
	int ret = 0;

	if (!icm)
		return 0;

	if (icm->irq_registered && client->irq > 0)
		disable_irq(client->irq);

	mutex_lock(&icm->lock);
	icm->pm_suspended = true;
	icm->pre_suspend_sleeping = icm->sleeping;
	icm->pre_suspend_dmp_enabled = icm->dmp_enabled;
	if (icm->hw_ready && !icm->sleeping) {
		ret = icm20948_set_sleep_locked(icm, true);
		if (ret) {
			icm->pm_suspended = false;
			mutex_unlock(&icm->lock);
			if (icm->irq_registered && client->irq > 0)
				enable_irq(client->irq);
			return ret;
		}
	}
	mutex_unlock(&icm->lock);
	return 0;
}

static int __maybe_unused icm20948_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct icm20948_dev *icm = i2c_get_clientdata(client);
	int ret = 0;

	if (!icm)
		return 0;

	mutex_lock(&icm->lock);
	if (icm->hw_ready && !icm->pre_suspend_sleeping) {
		ret = icm20948_set_sleep_locked(icm, false);
		if (ret) {
			u8 want_mag = icm->saved_mag_mode;

			WRITE_ONCE(icm->sleeping, false);
			icm->mag_mode = want_mag;
			ret = icm20948_hw_init_locked(icm);
		} else {
			u8 int_cfg = 0;

			/* Re-run full init if VDD cycled during deep suspend */
			if (icm20948_select_bank_locked(icm, ICM20948_BANK_0) == 0 &&
			    icm20948_read_regs_locked(icm, ICM20948_REG_INT_PIN_CFG,
						      &int_cfg, 1) == 0 &&
			    !(int_cfg & ICM20948_BIT_INT1_ACTL)) {
				icm->mag_mode = icm->saved_mag_mode;
				ret = icm20948_hw_init_locked(icm);
			} else if (icm->pre_suspend_dmp_enabled && icm->dmp_loaded) {
				icm20948_set_dmp_enable_locked(icm, true);
			}
		}
	}
	icm->pm_suspended = false;
	icm->storm_window_init = false;
	icm->storm_window_irqs = 0;
	mutex_unlock(&icm->lock);

	if (icm->irq_registered && client->irq > 0)
		enable_irq(client->irq);

	wake_up_interruptible(&icm->waitq);
	return ret;
}

static SIMPLE_DEV_PM_OPS(icm20948_pm_ops, icm20948_suspend, icm20948_resume);

static const struct i2c_device_id icm20948_i2c_ids[] = {
	{ ICM20948_DRV_NAME, 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, icm20948_i2c_ids);

static const struct of_device_id icm20948_of_match[] = {
	{ .compatible = "invensense,icm20948" },
	{ .compatible = "cdjp,icm20948" },
	{ }
};
MODULE_DEVICE_TABLE(of, icm20948_of_match);

static struct i2c_driver icm20948_driver = {
	.driver = {
		.name = ICM20948_DRV_NAME,
		.of_match_table = icm20948_of_match,
		.pm = &icm20948_pm_ops,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.probe = icm20948_probe,
	.remove = icm20948_remove,
	.shutdown = icm20948_shutdown,
	.id_table = icm20948_i2c_ids,
};
module_i2c_driver(icm20948_driver);

MODULE_AUTHOR("XiaoJintao");
MODULE_DESCRIPTION("ICM-20948 9-axis IMU driver for Ingenic X2000 Mini-Lite");
MODULE_LICENSE("GPL v2");
