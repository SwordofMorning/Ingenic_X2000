/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Userspace ABI header for ICM-20948 9-Axis IMU Driver on X2000H Mini-Lite
 * Matches configs/kernel/x2000_minilite/drivers/misc/icm20948/icm20948.h byte-for-byte.
 */
#ifndef _LINUX_ICM20948_H_
#define _LINUX_ICM20948_H_

#include <linux/ioctl.h>
#include <linux/types.h>

#define ICM20948_DRV_NAME		"icm20948"
#define ICM20948_CLASS_NAME		"imu_sensor"

/* Register Bank Selection (common to all banks) */
#define ICM20948_REG_BANK_SEL		0x7F
#define ICM20948_BANK_0			0x00
#define ICM20948_BANK_1			0x10
#define ICM20948_BANK_2			0x20
#define ICM20948_BANK_3			0x30

/* User Bank 0 Registers */
#define ICM20948_REG_WHO_AM_I		0x00
#define ICM20948_WHO_AM_I_VAL		0xEA
#define ICM20948_REG_USER_CTRL		0x03
#define ICM20948_BIT_DMP_EN		0x80
#define ICM20948_BIT_FIFO_EN		0x40
#define ICM20948_BIT_I2C_MST_EN		0x20
#define ICM20948_BIT_I2C_IF_DIS		0x10
#define ICM20948_BIT_DMP_RST		0x08
#define ICM20948_BIT_SRAM_RST		0x04
#define ICM20948_BIT_I2C_MST_RST	0x02

#define ICM20948_REG_LP_CONFIG		0x05
#define ICM20948_BIT_I2C_MST_CYCLE	0x40
#define ICM20948_REG_PWR_MGMT_1		0x06
#define ICM20948_BIT_DEVICE_RESET	0x80
#define ICM20948_BIT_SLEEP		0x40
#define ICM20948_BIT_CLK_AUTO		0x01
#define ICM20948_REG_PWR_MGMT_2		0x07

#define ICM20948_REG_INT_PIN_CFG	0x0F
#define ICM20948_BIT_INT1_ACTL		0x80
#define ICM20948_BIT_INT1_OPEN		0x40
#define ICM20948_BIT_INT1_LATCH_EN	0x20
#define ICM20948_BIT_INT_ANYRD_2CLEAR	0x10
#define ICM20948_BIT_BYPASS_EN		0x02

#define ICM20948_REG_INT_ENABLE		0x10
#define ICM20948_BIT_DMP_INT1_EN	0x02
#define ICM20948_REG_INT_ENABLE_1	0x11
#define ICM20948_BIT_RAW_DATA_0_RDY_EN	0x01
#define ICM20948_REG_INT_ENABLE_2	0x12
#define ICM20948_REG_INT_ENABLE_3	0x13

#define ICM20948_REG_I2C_MST_STATUS	0x17
#define ICM20948_BIT_I2C_SLV4_DONE	0x40
#define ICM20948_BIT_I2C_SLV4_NACK	0x10

#define ICM20948_REG_INT_STATUS		0x19
#define ICM20948_REG_INT_STATUS_1	0x1A
#define ICM20948_REG_ACCEL_XOUT_H	0x2D
#define ICM20948_REG_GYRO_XOUT_H	0x33
#define ICM20948_REG_TEMP_OUT_H		0x39
#define ICM20948_REG_EXT_SLV_DATA_00	0x3B
#define ICM20948_BURST_DATA_LEN		23 /* 0x2D..0x43: Acc(6)+Gyr(6)+Tmp(2)+Mag(9) */

#define ICM20948_REG_FIFO_EN_1		0x66
#define ICM20948_REG_FIFO_EN_2		0x67
#define ICM20948_REG_FIFO_RST		0x68
#define ICM20948_REG_FIFO_MODE		0x69
#define ICM20948_REG_FIFO_COUNTH	0x70
#define ICM20948_REG_FIFO_R_W		0x72

/* User Bank 2 Registers */
#define ICM20948_REG_GYRO_SMPLRT_DIV	0x00
#define ICM20948_REG_GYRO_CONFIG_1	0x01
#define ICM20948_BIT_GYRO_FCHOICE	0x01
#define ICM20948_REG_ODR_ALIGN_EN	0x09
#define ICM20948_REG_ACCEL_SMPLRT_DIV_1	0x10
#define ICM20948_REG_ACCEL_SMPLRT_DIV_2	0x11
#define ICM20948_REG_ACCEL_CONFIG	0x14
#define ICM20948_BIT_ACCEL_FCHOICE	0x01

/* Internal AK09916 Magnetometer (on ICM-20948 Aux I2C Bus) */
#define AK09916_I2C_ADDR		0x0C
#define AK09916_READ_FLAG		0x80
#define AK09916_REG_WIA1		0x00
#define AK09916_WIA1_VAL		0x48
#define AK09916_REG_WIA2		0x01
#define AK09916_WIA2_VAL		0x09
#define AK09916_REG_ST1			0x10
#define AK09916_BIT_DRDY		0x01
#define AK09916_REG_HXL			0x11
#define AK09916_REG_ST2			0x18
#define AK09916_BIT_HOFL		0x08
#define AK09916_REG_CNTL2		0x31
#define AK09916_MODE_POWER_DOWN		0x00
#define AK09916_MODE_SINGLE		0x01
#define AK09916_MODE_CONT_10HZ		0x02
#define AK09916_MODE_CONT_20HZ		0x04
#define AK09916_MODE_CONT_50HZ		0x06
#define AK09916_MODE_CONT_100HZ		0x08
#define AK09916_MODE_SELF_TEST		0x10
#define AK09916_REG_CNTL3		0x32
#define AK09916_BIT_SRST		0x01

/* Legacy & Extended Userspace IOCTL Data Structures */
typedef struct {
	__s16 x;
	__s16 y;
	__s16 z;
} sensor_data_t;

typedef struct {
	__u16 dig_T1;
	__s16 dig_T2;
	__s16 dig_T3;
	__u16 dig_P1;
	__s16 dig_P2;
	__s16 dig_P3;
	__s16 dig_P4;
	__s16 dig_P5;
	__s16 dig_P6;
	__s16 dig_P7;
	__s16 dig_P8;
	__s16 dig_P9;
} bmp280_calib_data_t;

struct icm20948_sample {
	sensor_data_t accel;
	sensor_data_t gyro;
	sensor_data_t mag;
	__s32 temp_mdegc;
	__u64 timestamp_ns;
};

struct icm20948_dmp_fw {
	__u64 data_ptr;
	__u32 size;
	__u16 start_addr;
	__u16 load_offset;
};

struct icm20948_fifo_xfer {
	__u64 buf_ptr;
	__u32 max_len;
	__u32 bytes_read;
};

/* IOCTL Commands (Magic 'I' - full ABI parity with kernel driver) */
#define ICM20948_MAGIC			'I'
#define ICM20948_GET_ACCEL		_IOR(ICM20948_MAGIC, 1, sensor_data_t)
#define ICM20948_GET_GYRO		_IOR(ICM20948_MAGIC, 2, sensor_data_t)
#define ICM20948_GET_MAG		_IOR(ICM20948_MAGIC, 3, sensor_data_t)
#define ICM20948_GET_TEMP		_IOR(ICM20948_MAGIC, 4, __s32)
#define ICM20948_GET_PRESS		_IOR(ICM20948_MAGIC, 5, __s32)
#define ICM20948_GET_BMP280_CALIB	_IOR(ICM20948_MAGIC, 6, bmp280_calib_data_t)
#define ICM20948_SET_MAG_MODE		_IOW(ICM20948_MAGIC, 7, __u8)
#define ICM20948_GET_MAG_MODE		_IOR(ICM20948_MAGIC, 8, __u8)

/* Extended IOCTL Commands */
#define ICM20948_GET_ALL		_IOR(ICM20948_MAGIC, 9, struct icm20948_sample)
#define ICM20948_SET_SAMPLE_RATE	_IOW(ICM20948_MAGIC, 10, __u16)
#define ICM20948_GET_SAMPLE_RATE	_IOR(ICM20948_MAGIC, 11, __u16)
#define ICM20948_SET_ACCEL_FS		_IOW(ICM20948_MAGIC, 12, __u16)
#define ICM20948_SET_GYRO_FS		_IOW(ICM20948_MAGIC, 13, __u16)
#define ICM20948_SET_IRQ_EN		_IOW(ICM20948_MAGIC, 14, __u8)
#define ICM20948_LOAD_DMP_FW		_IOW(ICM20948_MAGIC, 15, struct icm20948_dmp_fw)
#define ICM20948_SET_DMP_EN		_IOW(ICM20948_MAGIC, 16, __u8)
#define ICM20948_GET_FIFO_COUNT		_IOR(ICM20948_MAGIC, 17, __u16)
#define ICM20948_READ_FIFO		_IOWR(ICM20948_MAGIC, 18, struct icm20948_fifo_xfer)

#endif /* _LINUX_ICM20948_H_ */
