// SPDX-License-Identifier: GPL-2.0
/*
 * icm20948_test.c -- Ingenic X2000H ICM-20948 9-Axis IMU Diagnostic & AHRS Tool
 *
 * Supported backends (in automatic priority order):
 *   1. /dev/icm20948 char miscdevice (poll + read + ioctl) + /sys/devices/platform/icm20948/
 *   2. Linux IIO subsystem (/sys/bus/iio/devices/iio:deviceN)
 *   3. Direct userspace I2C fallback (/dev/i2c-5 @ 0x68, configurable via -I / -A)
 *
 * Features:
 *   - Raw 9-axis (Accel/Gyro/AK09916 Mag) + die temperature (mdegC)
 *   - Real-time 9-DOF / 6-DOF Mahony complementary AHRS fusion + tilt-compensated compass
 *   - Startup gyro bias calibration (-c), dynamic ODR/scale (-r / -a / -g),
 *     compact CSV mode (-s), single snapshot (-1), finite count (-n), and ABI self-test (-t)
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/i2c-dev.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "icm20948.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define DEG2RAD			((float)(M_PI / 180.0))
#define RAD2DEG			((float)(180.0 / M_PI))
#define AK09916_UT_PER_LSB	0.15f
#define SYSFS_BASE_PLAT		"/sys/devices/platform/icm20948"
#define SYSFS_BASE_CLASS	"/sys/class/imu_sensor/icm20948"
#define DEV_PATH		"/dev/icm20948"
#define DEFAULT_I2C_DEV		"/dev/i2c-5"
#define DEFAULT_I2C_ADDR	0x68U

enum imu_backend {
	BACKEND_CHARDEV = 0,
	BACKEND_IIO,
	BACKEND_I2C_DIRECT,
};

static volatile sig_atomic_t g_stop = 0;
static char g_sysfs_base[128] = SYSFS_BASE_PLAT;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void install_signal_handlers(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_sig;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
}

static uint64_t mono_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

struct ahrs_state {
	float q0, q1, q2, q3;
	float ex_int, ey_int, ez_int;
	float kp, ki;
	float gyro_bias_dps[3];
	bool initialized;
	bool use_mag;
};

struct euler_attitude {
	float roll_deg;
	float pitch_deg;
	float yaw_deg;
	float mag_heading_deg;
	float accel_norm_g;
	float mag_norm_ut;
};

struct imu_ctx {
	enum imu_backend backend;
	int fd;
	uint8_t i2c_addr;
	bool i2c_mag_ok;
	char iio_dir[320];
	bool use_poll;
	uint16_t active_rate;
};

static void detect_sysfs_base(void)
{
	if (access(SYSFS_BASE_PLAT, R_OK) == 0)
		snprintf(g_sysfs_base, sizeof(g_sysfs_base), "%s", SYSFS_BASE_PLAT);
	else if (access(SYSFS_BASE_CLASS, R_OK) == 0)
		snprintf(g_sysfs_base, sizeof(g_sysfs_base), "%s", SYSFS_BASE_CLASS);
	else
		snprintf(g_sysfs_base, sizeof(g_sysfs_base), "%s", SYSFS_BASE_PLAT);
}

static int find_ko_recursive(const char *dir_path, const char *ko_name,
			     int depth, char *out, size_t out_sz)
{
	DIR *dir;
	struct dirent *de;

	if (depth > 5)
		return -1;
	dir = opendir(dir_path);
	if (!dir)
		return -1;

	while ((de = readdir(dir)) != NULL) {
		char child[512];
		struct stat st;

		if (de->d_name[0] == '.')
			continue;
		snprintf(child, sizeof(child), "%s/%s", dir_path, de->d_name);
		if (strcmp(de->d_name, ko_name) == 0 && access(child, R_OK) == 0) {
			snprintf(out, out_sz, "%s", child);
			closedir(dir);
			return 0;
		}
		if (stat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
			if (find_ko_recursive(child, ko_name, depth + 1, out, out_sz) == 0) {
				closedir(dir);
				return 0;
			}
		}
	}
	closedir(dir);
	return -1;
}

static int locate_icm20948_ko(char *out, size_t out_sz)
{
	const char *direct = "/module_driver/icm20948.ko";
	struct utsname uts;

	if (access(direct, R_OK) == 0) {
		snprintf(out, out_sz, "%s", direct);
		return 0;
	}
	if (uname(&uts) == 0 && uts.release[0]) {
		char mod_root[256];

		snprintf(mod_root, sizeof(mod_root), "/lib/modules/%s", uts.release);
		if (find_ko_recursive(mod_root, "icm20948.ko", 0, out, out_sz) == 0)
			return 0;
	}
	return -1;
}

static int run_insmod_ko(const char *ko_path)
{
	pid_t pid = fork();
	int status = 0;

	if (pid < 0)
		return -1;
	if (pid == 0) {
		char * const args_sbin[] = { (char *)"/sbin/insmod", (char *)ko_path, NULL };
		char * const args_bin[]  = { (char *)"/bin/insmod",  (char *)ko_path, NULL };
		char * const args_path[] = { (char *)"insmod",       (char *)ko_path, NULL };

		execv("/sbin/insmod", args_sbin);
		execv("/bin/insmod", args_bin);
		execvp("insmod", args_path);
		_exit(127);
	}
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -1;
	}
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static void maybe_autoload_icm20948_ko(void)
{
	char ko_path[512];
	int i;

	if (access(DEV_PATH, F_OK) == 0 || geteuid() != 0)
		return;
	if (locate_icm20948_ko(ko_path, sizeof(ko_path)) != 0)
		return;

	(void)run_insmod_ko(ko_path);
	for (i = 0; i < 6; i++) {
		if (access(DEV_PATH, F_OK) == 0)
			break;
		usleep(25000);
	}
	detect_sysfs_base();
}

static int read_text_file(const char *path, char *buf, size_t sz)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = read(fd, buf, sz - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	return 0;
}

static int read_sysfs_u64(const char *attr, uint64_t *out)
{
	char path[192], buf[64];

	snprintf(path, sizeof(path), "%s/%s", g_sysfs_base, attr);
	if (read_text_file(path, buf, sizeof(buf)) != 0)
		return -1;
	*out = strtoull(buf, NULL, 0);
	return 0;
}

static int read_iio_int(const char *dir, const char *attr, int *out)
{
	char path[384], buf[64];

	snprintf(path, sizeof(path), "%s/%s", dir, attr);
	if (read_text_file(path, buf, sizeof(buf)) != 0)
		return -1;
	*out = (int)strtol(buf, NULL, 10);
	return 0;
}

static bool find_iio_icm20948(char *dir_out, size_t sz)
{
	DIR *dir = opendir("/sys/bus/iio/devices");
	struct dirent *de;

	if (!dir)
		return false;

	while ((de = readdir(dir)) != NULL) {
		char npath[320], name[64];
		if (strncmp(de->d_name, "iio:device", 10) != 0)
			continue;
		snprintf(npath, sizeof(npath), "/sys/bus/iio/devices/%s/name", de->d_name);
		if (read_text_file(npath, name, sizeof(name)) == 0) {
			if (strcasestr(name, "icm20948") || strcasestr(name, "icm-20948") ||
			    strcasestr(name, "inv_mpu") || strcasestr(name, "mpu")) {
				snprintf(dir_out, sz, "/sys/bus/iio/devices/%s", de->d_name);
				closedir(dir);
				return true;
			}
		}
	}
	closedir(dir);
	return false;
}

/* --- Direct /dev/i2c-5 fallback helpers --- */

static int i2c_write_reg(int fd, uint8_t addr, uint8_t reg, uint8_t val)
{
	uint8_t buf[2] = { reg, val };

	if (ioctl(fd, I2C_SLAVE, addr) < 0)
		return -1;
	return (write(fd, buf, 2) == 2) ? 0 : -1;
}

static int i2c_read_regs(int fd, uint8_t addr, uint8_t reg, uint8_t *buf, size_t len)
{
	if (ioctl(fd, I2C_SLAVE, addr) < 0)
		return -1;
	if (write(fd, &reg, 1) != 1)
		return -1;
	return (read(fd, buf, len) == (ssize_t)len) ? 0 : -1;
}

static int i2c_direct_init(struct imu_ctx *ctx, const char *i2c_dev, uint8_t addr)
{
	uint8_t who = 0, wia[2] = {0};

	ctx->fd = open(i2c_dev, O_RDWR);
	if (ctx->fd < 0)
		return -1;
	ctx->i2c_addr = addr;

	if (i2c_write_reg(ctx->fd, addr, ICM20948_REG_BANK_SEL, ICM20948_BANK_0) != 0 ||
	    i2c_read_regs(ctx->fd, addr, ICM20948_REG_WHO_AM_I, &who, 1) != 0 ||
	    who != ICM20948_WHO_AM_I_VAL) {
		fprintf(stderr, "I2C direct probe failed on %s @ 0x%02x (WHO_AM_I=0x%02x, expected 0x%02x)\n",
			i2c_dev, addr, who, ICM20948_WHO_AM_I_VAL);
		close(ctx->fd);
		ctx->fd = -1;
		return -1;
	}

	/* Wake sensor (auto-select clock) and enable I2C bypass for AK09916 */
	(void)i2c_write_reg(ctx->fd, addr, ICM20948_REG_PWR_MGMT_1, ICM20948_BIT_CLK_AUTO);
	(void)i2c_write_reg(ctx->fd, addr, ICM20948_REG_PWR_MGMT_2, 0x00);
	(void)i2c_write_reg(ctx->fd, addr, ICM20948_REG_USER_CTRL, 0x00);
	(void)i2c_write_reg(ctx->fd, addr, ICM20948_REG_INT_PIN_CFG, ICM20948_BIT_BYPASS_EN);
	usleep(20000);

	ctx->i2c_mag_ok = false;
	if (i2c_read_regs(ctx->fd, AK09916_I2C_ADDR, AK09916_REG_WIA1, wia, 2) == 0 &&
	    wia[0] == AK09916_WIA1_VAL && wia[1] == AK09916_WIA2_VAL) {
		(void)i2c_write_reg(ctx->fd, AK09916_I2C_ADDR, AK09916_REG_CNTL2, AK09916_MODE_CONT_20HZ);
		ctx->i2c_mag_ok = true;
	}
	return 0;
}

static int i2c_direct_read_sample(struct imu_ctx *ctx, struct icm20948_sample *s)
{
	uint8_t raw[14];
	int16_t traw;

	memset(s, 0, sizeof(*s));
	if (i2c_read_regs(ctx->fd, ctx->i2c_addr, ICM20948_REG_ACCEL_XOUT_H, raw, sizeof(raw)) != 0)
		return -1;

	s->accel.x = (int16_t)(((uint16_t)raw[0] << 8) | raw[1]);
	s->accel.y = (int16_t)(((uint16_t)raw[2] << 8) | raw[3]);
	s->accel.z = (int16_t)(((uint16_t)raw[4] << 8) | raw[5]);
	s->gyro.x  = (int16_t)(((uint16_t)raw[6] << 8) | raw[7]);
	s->gyro.y  = (int16_t)(((uint16_t)raw[8] << 8) | raw[9]);
	s->gyro.z  = (int16_t)(((uint16_t)raw[10] << 8) | raw[11]);
	traw       = (int16_t)(((uint16_t)raw[12] << 8) | raw[13]);
	/* Temp_degC = (TEMP_OUT - 21) / 333.87 + 21 */
	s->temp_mdegc = (int32_t)(((double)(traw - 21) / 333.87 + 21.0) * 1000.0);

	if (ctx->i2c_mag_ok) {
		uint8_t mraw[8];
		if (i2c_read_regs(ctx->fd, AK09916_I2C_ADDR, AK09916_REG_HXL, mraw, sizeof(mraw)) == 0 &&
		    !(mraw[7] & AK09916_BIT_HOFL)) {
			int16_t mx = (int16_t)(((uint16_t)mraw[1] << 8) | mraw[0]);
			int16_t my = (int16_t)(((uint16_t)mraw[3] << 8) | mraw[2]);
			int16_t mz = (int16_t)(((uint16_t)mraw[5] << 8) | mraw[4]);
			/* Align AK09916 (X,+Y,-Z -> X,-Y,-Z) to ICM-20948 accel/gyro frame */
			s->mag.x = mx;
			s->mag.y = (int16_t)(-my);
			s->mag.z = (int16_t)(-mz);
		}
	}

	s->timestamp_ns = mono_ns();
	return 0;
}

static int iio_read_sample(struct imu_ctx *ctx, struct icm20948_sample *s)
{
	int v = 0;

	memset(s, 0, sizeof(*s));
	if (read_iio_int(ctx->iio_dir, "in_accel_x_raw", &v) != 0)
		return -1;
	s->accel.x = (int16_t)v;
	if (read_iio_int(ctx->iio_dir, "in_accel_y_raw", &v) == 0) s->accel.y = (int16_t)v;
	if (read_iio_int(ctx->iio_dir, "in_accel_z_raw", &v) == 0) s->accel.z = (int16_t)v;
	if (read_iio_int(ctx->iio_dir, "in_anglvel_x_raw", &v) == 0) s->gyro.x = (int16_t)v;
	if (read_iio_int(ctx->iio_dir, "in_anglvel_y_raw", &v) == 0) s->gyro.y = (int16_t)v;
	if (read_iio_int(ctx->iio_dir, "in_anglvel_z_raw", &v) == 0) s->gyro.z = (int16_t)v;
	if (read_iio_int(ctx->iio_dir, "in_magn_x_raw", &v) == 0) s->mag.x = (int16_t)v;
	if (read_iio_int(ctx->iio_dir, "in_magn_y_raw", &v) == 0) s->mag.y = (int16_t)v;
	if (read_iio_int(ctx->iio_dir, "in_magn_z_raw", &v) == 0) s->mag.z = (int16_t)v;
	if (read_iio_int(ctx->iio_dir, "in_temp_raw", &v) == 0)
		s->temp_mdegc = (int32_t)(((double)(v - 21) / 333.87 + 21.0) * 1000.0);
	s->timestamp_ns = mono_ns();
	return 0;
}

static float accel_lsb_per_g(uint16_t fs_g)
{
	switch (fs_g) {
	case 4:  return 8192.0f;
	case 8:  return 4096.0f;
	case 16: return 2048.0f;
	case 2:
	default: return 16384.0f;
	}
}

static float gyro_lsb_per_dps(uint16_t fs_dps)
{
	switch (fs_dps) {
	case 250:  return 131.0f;
	case 500:  return 65.5f;
	case 2000: return 16.4f;
	case 1000:
	default:   return 32.8f;
	}
}

static const char *heading_to_cardinal(float deg)
{
	static const char * const dirs[8] = {
		"N ", "NE", "E ", "SE", "S ", "SW", "W ", "NW"
	};
	int idx;

	while (deg < 0.0f)
		deg += 360.0f;
	while (deg >= 360.0f)
		deg -= 360.0f;
	idx = ((int)((deg + 22.5f) / 45.0f)) & 7;
	return dirs[idx];
}

static float wrap_360(float deg)
{
	while (deg < 0.0f)
		deg += 360.0f;
	while (deg >= 360.0f)
		deg -= 360.0f;
	return deg;
}

static void euler_to_quat(float roll, float pitch, float yaw,
			  float *q0, float *q1, float *q2, float *q3)
{
	float cr = cosf(roll * 0.5f), sr = sinf(roll * 0.5f);
	float cp = cosf(pitch * 0.5f), sp = sinf(pitch * 0.5f);
	float cy = cosf(yaw * 0.5f), sy = sinf(yaw * 0.5f);

	*q0 = cr * cp * cy + sr * sp * sy;
	*q1 = sr * cp * cy - cr * sp * sy;
	*q2 = cr * sp * cy + sr * cp * sy;
	*q3 = cr * cp * sy - sr * sp * cy;
}

static void quat_to_euler(float q0, float q1, float q2, float q3,
			  float *roll_deg, float *pitch_deg, float *yaw_deg)
{
	float sinr_cosp = 2.0f * (q0 * q1 + q2 * q3);
	float cosr_cosp = 1.0f - 2.0f * (q1 * q1 + q2 * q2);
	float sinp = 2.0f * (q0 * q2 - q3 * q1);
	float siny_cosp = 2.0f * (q0 * q3 + q1 * q2);
	float cosy_cosp = 1.0f - 2.0f * (q2 * q2 + q3 * q3);

	*roll_deg = atan2f(sinr_cosp, cosr_cosp) * RAD2DEG;
	if (fabsf(sinp) >= 1.0f)
		*pitch_deg = copysignf(90.0f, sinp);
	else
		*pitch_deg = asinf(sinp) * RAD2DEG;
	*yaw_deg = wrap_360(atan2f(siny_cosp, cosy_cosp) * RAD2DEG);
}

static float compute_tilt_mag_heading(float ax, float ay, float az,
				      float mx, float my, float mz)
{
	float roll = atan2f(ay, az);
	float pitch = atan2f(-ax, sqrtf(ay * ay + az * az));
	float cr = cosf(roll), sr = sinf(roll);
	float cp = cosf(pitch), sp = sinf(pitch);
	float xh = mx * cp + my * sr * sp + mz * cr * sp;
	float yh = my * cr - mz * sr;

	if (xh == 0.0f && yh == 0.0f)
		return 0.0f;
	return wrap_360(atan2f(-yh, xh) * RAD2DEG);
}

static void ahrs_update(struct ahrs_state *st,
			float ax_g, float ay_g, float az_g,
			float gx_dps, float gy_dps, float gz_dps,
			float mx_ut, float my_ut, float mz_ut,
			float dt_sec, struct euler_attitude *out)
{
	float q0 = st->q0, q1 = st->q1, q2 = st->q2, q3 = st->q3;
	float a_norm = sqrtf(ax_g * ax_g + ay_g * ay_g + az_g * az_g);
	float m_norm = sqrtf(mx_ut * mx_ut + my_ut * my_ut + mz_ut * mz_ut);
	float gx = (gx_dps - st->gyro_bias_dps[0]) * DEG2RAD;
	float gy = (gy_dps - st->gyro_bias_dps[1]) * DEG2RAD;
	float gz = (gz_dps - st->gyro_bias_dps[2]) * DEG2RAD;
	float ex = 0.0f, ey = 0.0f, ez = 0.0f;
	float q_norm;

	out->accel_norm_g = a_norm;
	out->mag_norm_ut = m_norm;
	out->mag_heading_deg = (a_norm > 0.1f && m_norm > 1.0f) ?
		compute_tilt_mag_heading(ax_g, ay_g, az_g, mx_ut, my_ut, mz_ut) : 0.0f;

	if (!st->initialized && a_norm > 0.1f) {
		float r0 = atan2f(ay_g, az_g);
		float p0 = atan2f(-ax_g, sqrtf(ay_g * ay_g + az_g * az_g));
		float y0 = (st->use_mag && m_norm > 5.0f) ?
			   (out->mag_heading_deg * DEG2RAD) : 0.0f;

		euler_to_quat(r0, p0, y0, &st->q0, &st->q1, &st->q2, &st->q3);
		st->initialized = true;
		quat_to_euler(st->q0, st->q1, st->q2, st->q3,
			      &out->roll_deg, &out->pitch_deg, &out->yaw_deg);
		return;
	}

	if (dt_sec <= 0.0f || dt_sec > 1.0f)
		dt_sec = 0.1f;

	if (a_norm > 0.5f && a_norm < 1.6f) {
		float inv_a = 1.0f / a_norm;
		float ax = ax_g * inv_a, ay = ay_g * inv_a, az = az_g * inv_a;
		float vx = 2.0f * (q1 * q3 - q0 * q2);
		float vy = 2.0f * (q0 * q1 + q2 * q3);
		float vz = q0 * q0 - q1 * q1 - q2 * q2 + q3 * q3;

		ex += (ay * vz - az * vy);
		ey += (az * vx - ax * vz);
		ez += (ax * vy - ay * vx);
	}

	if (st->use_mag && m_norm > 10.0f && m_norm < 150.0f) {
		float inv_m = 1.0f / m_norm;
		float mx = mx_ut * inv_m, my = my_ut * inv_m, mz = mz_ut * inv_m;
		float q0q1 = q0 * q1, q0q2 = q0 * q2, q0q3 = q0 * q3;
		float q1q1 = q1 * q1, q1q2 = q1 * q2, q1q3 = q1 * q3;
		float q2q2 = q2 * q2, q2q3 = q2 * q3, q3q3 = q3 * q3;
		float hx = 2.0f * (mx * (0.5f - q2q2 - q3q3) +
				   my * (q1q2 - q0q3) + mz * (q1q3 + q0q2));
		float hy = 2.0f * (mx * (q1q2 + q0q3) +
				   my * (0.5f - q1q1 - q3q3) + mz * (q2q3 - q0q1));
		float bx = sqrtf(hx * hx + hy * hy);
		float bz = 2.0f * (mx * (q1q3 - q0q2) + my * (q2q3 + q0q1) +
				   mz * (0.5f - q1q1 - q2q2));
		float wx = 2.0f * (bx * (0.5f - q2q2 - q3q3) + bz * (q1q3 - q0q2));
		float wy = 2.0f * (bx * (q1q2 - q0q3) + bz * (q0q1 + q2q3));
		float wz = 2.0f * (bx * (q0q2 + q1q3) + bz * (0.5f - q1q1 - q2q2));

		ex += (my * wz - mz * wy);
		ey += (mz * wx - mx * wz);
		ez += (mx * wy - my * wx);
	}

	if (st->ki > 0.0f) {
		st->ex_int += st->ki * ex * dt_sec;
		st->ey_int += st->ki * ey * dt_sec;
		st->ez_int += st->ki * ez * dt_sec;
		gx += st->ex_int;
		gy += st->ey_int;
		gz += st->ez_int;
	}
	gx += st->kp * ex;
	gy += st->kp * ey;
	gz += st->kp * ez;

	q0 += (-q1 * gx - q2 * gy - q3 * gz) * (0.5f * dt_sec);
	q1 += ( q0 * gx + q2 * gz - q3 * gy) * (0.5f * dt_sec);
	q2 += ( q0 * gy - q1 * gz + q3 * gx) * (0.5f * dt_sec);
	q3 += ( q0 * gz + q1 * gy - q2 * gx) * (0.5f * dt_sec);

	q_norm = sqrtf(q0 * q0 + q1 * q1 + q2 * q2 + q3 * q3);
	if (q_norm > 0.0f) {
		float inv_q = 1.0f / q_norm;

		st->q0 = q0 * inv_q;
		st->q1 = q1 * inv_q;
		st->q2 = q2 * inv_q;
		st->q3 = q3 * inv_q;
	}

	quat_to_euler(st->q0, st->q1, st->q2, st->q3,
		      &out->roll_deg, &out->pitch_deg, &out->yaw_deg);
}

static int fetch_next_sample(struct imu_ctx *ctx, struct icm20948_sample *s)
{
	if (ctx->backend == BACKEND_IIO)
		return iio_read_sample(ctx, s);
	if (ctx->backend == BACKEND_I2C_DIRECT)
		return i2c_direct_read_sample(ctx, s);

	if (ctx->use_poll && ctx->active_rate > 0) {
		struct pollfd pfd = { .fd = ctx->fd, .events = POLLIN };
		int timeout_ms = (int)(3000U / ctx->active_rate) + 200;
		int rc = poll(&pfd, 1, timeout_ms);

		if (rc > 0 && read(ctx->fd, s, sizeof(*s)) == (ssize_t)sizeof(*s))
			return 0;
		if (g_stop)
			return -EINTR;
	}
	return ioctl(ctx->fd, ICM20948_GET_ALL, s);
}

static int calibrate_gyro_bias(struct imu_ctx *ctx, float g_lsb,
			       float bias_dps[3], int samples)
{
	double sum[3] = { 0.0, 0.0, 0.0 };
	struct icm20948_sample s;
	int i;

	printf("Calibrating gyro zero-bias (%d stationary samples, keep board still)...\n",
	       samples);
	for (i = 0; i < samples && !g_stop; i++) {
		if (fetch_next_sample(ctx, &s) != 0)
			return -1;
		sum[0] += (double)s.gyro.x / g_lsb;
		sum[1] += (double)s.gyro.y / g_lsb;
		sum[2] += (double)s.gyro.z / g_lsb;
		if (ctx->backend != BACKEND_CHARDEV || !ctx->use_poll || ctx->active_rate == 0)
			usleep(20000);
	}
	if (i == 0)
		return -1;
	bias_dps[0] = (float)(sum[0] / i);
	bias_dps[1] = (float)(sum[1] / i);
	bias_dps[2] = (float)(sum[2] / i);
	printf("Gyro bias calibrated: bx=%+.3f dps, by=%+.3f dps, bz=%+.3f dps\n\n",
	       bias_dps[0], bias_dps[1], bias_dps[2]);
	return 0;
}

static int run_abi_selftest(int fd)
{
	sensor_data_t acc = {0}, gyr = {0}, mag = {0};
	int32_t temp_mc = 0, press = 0;
	uint8_t mag_mode = 0, dmp_en = 1;
	uint16_t orig_rate = 10, rate = 50, fifo_cnt = 0;
	struct icm20948_sample all = {0};
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	struct timespec t0, t1;
	long elapsed_ms;
	int i, rc;

	printf("=== X2000H ICM-20948 Kernel Driver ABI & Timing Self-Test ===\n");
	if (ioctl(fd, ICM20948_GET_ACCEL, &acc) != 0 ||
	    ioctl(fd, ICM20948_GET_GYRO, &gyr) != 0 ||
	    ioctl(fd, ICM20948_GET_MAG, &mag) != 0 ||
	    ioctl(fd, ICM20948_GET_TEMP, &temp_mc) != 0 ||
	    ioctl(fd, ICM20948_GET_MAG_MODE, &mag_mode) != 0 ||
	    ioctl(fd, ICM20948_GET_SAMPLE_RATE, &orig_rate) != 0) {
		perror("FAIL: basic ioctl read");
		return 1;
	}
	printf("[PASS] Legacy ioctl 1..4,8: ACC=(%d,%d,%d) GYR=(%d,%d,%d) MAG=(%d,%d,%d) T=%d mdegC mode=0x%02X\n",
	       acc.x, acc.y, acc.z, gyr.x, gyr.y, gyr.z,
	       mag.x, mag.y, mag.z, temp_mc, mag_mode);

	errno = 0;
	rc = ioctl(fd, ICM20948_GET_PRESS, &press);
	if (rc != -1 || errno != ENODEV) {
		printf("[FAIL] GET_PRESS expected -ENODEV, got rc=%d errno=%d\n", rc, errno);
		return 1;
	}
	printf("[PASS] Legacy BMP280 stub ioctl returns -ENODEV as expected\n");

	rate = 50;
	if (ioctl(fd, ICM20948_SET_SAMPLE_RATE, &rate) != 0) {
		perror("FAIL: SET_SAMPLE_RATE(50)");
		return 1;
	}
	poll(&pfd, 1, 200);
	if (read(fd, &all, sizeof(all)) < 0) {
		/* non-fatal drain before timed 50Hz test */
	}
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (i = 0; i < 5; i++) {
		if (poll(&pfd, 1, 200) <= 0 ||
		    read(fd, &all, sizeof(all)) != (ssize_t)sizeof(all)) {
			printf("[FAIL] 50Hz poll/read timeout at sample %d\n", i);
			ioctl(fd, ICM20948_SET_SAMPLE_RATE, &orig_rate);
			return 1;
		}
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000L +
		     (t1.tv_nsec - t0.tv_nsec) / 1000000L;
	ioctl(fd, ICM20948_SET_SAMPLE_RATE, &orig_rate);
	printf("[PASS] 50Hz PE05 IRQ poll+read: 5 samples in %ld ms (restored rate=%u Hz)\n",
	       elapsed_ms, orig_rate);

	if (ioctl(fd, ICM20948_GET_FIFO_COUNT, &fifo_cnt) != 0) {
		perror("FAIL: GET_FIFO_COUNT");
		return 1;
	}
	errno = 0;
	rc = ioctl(fd, ICM20948_SET_DMP_EN, &dmp_en);
	if (rc != -1 || errno != ENOENT) {
		printf("[FAIL] SET_DMP_EN without fw expected -ENOENT, got rc=%d errno=%d\n",
		       rc, errno);
		return 1;
	}
	printf("[PASS] Reserved DMP/FIFO ioctls verified (fifo_cnt=%u, unloaded DMP guard=-ENOENT)\n",
	       fifo_cnt);
	printf("=== ALL SELF-TESTS PASSED ===\n");
	return 0;
}

static void print_usage(const char *prog)
{
	printf("Usage: %s [options]\n"
	       "  X2000H ICM-20948 9-Axis Raw + Physical + AHRS Attitude Test Utility\n"
	       "  (I2C5 @ 0x68, IRQ PE05; backends: /dev/icm20948 -> IIO -> /dev/i2c-5)\n\n"
	       "Options:\n"
	       "  -r <hz>     Set sample/IRQ rate during run (0=on-demand, 5..500 Hz; default: keep 10Hz)\n"
	       "  -a <g>      Set accelerometer full-scale: 2 | 4 | 8 | 16 g\n"
	       "  -g <dps>    Set gyroscope full-scale: 250 | 500 | 1000 | 2000 dps\n"
	       "  -n <count>  Stop after <count> frames (default: 0 = continuous until Ctrl+C)\n"
	       "  -1          Read and solve a single snapshot frame (-n 1)\n"
	       "  -c          Calibrate stationary gyro bias (20 frames) before streaming\n"
	       "  -6          6-axis IMU fusion only (ignore magnetometer in AHRS yaw)\n"
	       "  -s          Compact single-line tabular/CSV-friendly output\n"
	       "  -I <bus>    Force direct I2C device fallback (default: %s)\n"
	       "  -A <addr>   I2C address for direct fallback (default: 0x%02x)\n"
	       "  -t          Run full kernel ioctl/poll/DMP-guard self-test suite\n"
	       "  -h          Show this help message\n", prog, DEFAULT_I2C_DEV, DEFAULT_I2C_ADDR);
}

int main(int argc, char **argv)
{
	int opt;
	int req_rate = -1, req_afs = -1, req_gfs = -1;
	unsigned long max_frames = 0, frame_idx = 0;
	bool do_cal = false, single_line = false, selftest = false;
	const char *force_i2c_dev = NULL;
	uint8_t i2c_addr = DEFAULT_I2C_ADDR;
	struct ahrs_state ahrs;
	struct imu_ctx ctx;
	uint16_t orig_rate = 10;
	uint64_t afs_val = 2, gfs_val = 1000, irq_en_val = 1, irq_cnt = 0;
	bool rate_changed = false;
	uint64_t prev_ts_ns = 0;
	float a_lsb, g_lsb;

	memset(&ahrs, 0, sizeof(ahrs));
	ahrs.q0 = 1.0f;
	ahrs.kp = 2.0f;
	ahrs.ki = 0.02f;
	ahrs.use_mag = true;

	memset(&ctx, 0, sizeof(ctx));
	ctx.fd = -1;
	ctx.active_rate = 10;

	detect_sysfs_base();

	while ((opt = getopt(argc, argv, "r:a:g:n:1c6sI:A:th")) != -1) {
		switch (opt) {
		case 'r': req_rate = atoi(optarg); break;
		case 'a': req_afs = atoi(optarg); break;
		case 'g': req_gfs = atoi(optarg); break;
		case 'n': max_frames = strtoul(optarg, NULL, 0); break;
		case '1': max_frames = 1; break;
		case 'c': do_cal = true; break;
		case '6': ahrs.use_mag = false; break;
		case 's': single_line = true; break;
		case 'I': force_i2c_dev = optarg; break;
		case 'A': i2c_addr = (uint8_t)strtoul(optarg, NULL, 0); break;
		case 't': selftest = true; break;
		case 'h':
			print_usage(argv[0]);
			return 0;
		default:
			print_usage(argv[0]);
			return 1;
		}
	}

	setvbuf(stdout, NULL, _IOLBF, 0);
	install_signal_handlers();

	if (force_i2c_dev) {
		if (i2c_direct_init(&ctx, force_i2c_dev, i2c_addr) != 0)
			return 1;
		ctx.backend = BACKEND_I2C_DIRECT;
	} else {
		maybe_autoload_icm20948_ko();
		ctx.fd = open(DEV_PATH, O_RDWR);
		if (ctx.fd >= 0) {
			ctx.backend = BACKEND_CHARDEV;
		} else if (find_iio_icm20948(ctx.iio_dir, sizeof(ctx.iio_dir))) {
			ctx.backend = BACKEND_IIO;
		} else if (i2c_direct_init(&ctx, DEFAULT_I2C_DEV, i2c_addr) == 0) {
			ctx.backend = BACKEND_I2C_DIRECT;
		} else {
			perror("Failed to open " DEV_PATH " (and no IIO or " DEFAULT_I2C_DEV " found)");
			return 1;
		}
	}

	if (selftest) {
		int rc;
		if (ctx.backend != BACKEND_CHARDEV) {
			fprintf(stderr, "Self-test requires %s kernel driver\n", DEV_PATH);
			if (ctx.fd >= 0)
				close(ctx.fd);
			return 1;
		}
		rc = run_abi_selftest(ctx.fd);
		close(ctx.fd);
		return rc;
	}

	if (ctx.backend == BACKEND_CHARDEV) {
		ioctl(ctx.fd, ICM20948_GET_SAMPLE_RATE, &orig_rate);
		ctx.active_rate = orig_rate;

		if (req_afs > 0) {
			uint16_t v = (uint16_t)req_afs;
			if (ioctl(ctx.fd, ICM20948_SET_ACCEL_FS, &v) != 0)
				perror("ICM20948_SET_ACCEL_FS");
		}
		if (req_gfs > 0) {
			uint16_t v = (uint16_t)req_gfs;
			if (ioctl(ctx.fd, ICM20948_SET_GYRO_FS, &v) != 0)
				perror("ICM20948_SET_GYRO_FS");
		}
		if (req_rate >= 0) {
			uint16_t v = (uint16_t)req_rate;
			if (ioctl(ctx.fd, ICM20948_SET_SAMPLE_RATE, &v) == 0) {
				ctx.active_rate = v;
				rate_changed = (v != orig_rate);
			} else {
				perror("ICM20948_SET_SAMPLE_RATE");
			}
		}

		read_sysfs_u64("accel_fs", &afs_val);
		read_sysfs_u64("gyro_fs", &gfs_val);
		read_sysfs_u64("irq_enable", &irq_en_val);
		read_sysfs_u64("irq_count", &irq_cnt);
		ctx.use_poll = (irq_en_val != 0 && ctx.active_rate > 0);
	} else {
		afs_val = 2;
		gfs_val = 250;
		ctx.use_poll = false;
		if (req_rate > 0)
			ctx.active_rate = (uint16_t)req_rate;
	}

	a_lsb = accel_lsb_per_g((uint16_t)afs_val);
	g_lsb = gyro_lsb_per_dps((uint16_t)gfs_val);

	printf("================================================================================\n");
	if (ctx.backend == BACKEND_CHARDEV) {
		printf(" X2000H ICM-20948 9-Axis Monitor | Dev: %s | Sysfs: %s\n",
		       DEV_PATH, g_sysfs_base);
		printf(" ODR: %u Hz (%s) | Scale: +/-%llu g (%.0f LSB/g), +/-%llu dps (%.1f LSB/dps), 0.15 uT/LSB\n",
		       ctx.active_rate, ctx.use_poll ? "PE05 IRQ" : "On-Demand",
		       (unsigned long long)afs_val, a_lsb,
		       (unsigned long long)gfs_val, g_lsb);
	} else if (ctx.backend == BACKEND_IIO) {
		printf(" X2000H ICM-20948 Monitor | Backend: IIO (%s)\n", ctx.iio_dir);
	} else {
		printf(" X2000H ICM-20948 Monitor | Backend: Direct I2C (%s @ 0x%02x, mag=%s)\n",
		       force_i2c_dev ? force_i2c_dev : DEFAULT_I2C_DEV,
		       ctx.i2c_addr, ctx.i2c_mag_ok ? "AK09916" : "none");
	}
	printf(" Fusion: %s Mahony AHRS | Press Ctrl+C to stop\n",
	       ahrs.use_mag ? "9-DOF (Accel+Gyro+AK09916)" : "6-DOF (Accel+Gyro)");
	printf("================================================================================\n");

	if (do_cal)
		calibrate_gyro_bias(&ctx, g_lsb, ahrs.gyro_bias_dps, 20);

	if (single_line) {
		printf("#seq,dt_ms,ax_raw,ay_raw,az_raw,gx_raw,gy_raw,gz_raw,mx_raw,my_raw,mz_raw,"
		       "ax_g,ay_g,az_g,gx_dps,gy_dps,gz_dps,mx_ut,my_ut,mz_ut,temp_c,"
		       "roll_deg,pitch_deg,yaw_deg,mag_hdg_deg\n");
	}

	while (!g_stop && (max_frames == 0 || frame_idx < max_frames)) {
		struct icm20948_sample s;
		struct euler_attitude att;
		float ax_g, ay_g, az_g, gx_dps, gy_dps, gz_dps, mx_ut, my_ut, mz_ut;
		float dt_sec = (ctx.active_rate > 0) ? (1.0f / ctx.active_rate) : 0.1f;

		if (fetch_next_sample(&ctx, &s) != 0) {
			if (g_stop)
				break;
			perror("read/ioctl sample");
			break;
		}

		if (prev_ts_ns != 0 && s.timestamp_ns > prev_ts_ns)
			dt_sec = (float)(s.timestamp_ns - prev_ts_ns) * 1e-9f;
		prev_ts_ns = s.timestamp_ns;

		ax_g = (float)s.accel.x / a_lsb;
		ay_g = (float)s.accel.y / a_lsb;
		az_g = (float)s.accel.z / a_lsb;
		gx_dps = (float)s.gyro.x / g_lsb;
		gy_dps = (float)s.gyro.y / g_lsb;
		gz_dps = (float)s.gyro.z / g_lsb;
		mx_ut = (float)s.mag.x * AK09916_UT_PER_LSB;
		my_ut = (float)s.mag.y * AK09916_UT_PER_LSB;
		mz_ut = (float)s.mag.z * AK09916_UT_PER_LSB;

		ahrs_update(&ahrs, ax_g, ay_g, az_g, gx_dps, gy_dps, gz_dps,
			    mx_ut, my_ut, mz_ut, dt_sec, &att);
		if (ctx.backend == BACKEND_CHARDEV)
			read_sysfs_u64("irq_count", &irq_cnt);

		if (single_line) {
			printf("%lu,%.2f,%d,%d,%d,%d,%d,%d,%d,%d,%d,"
			       "%+.3f,%+.3f,%+.3f,%+.2f,%+.2f,%+.2f,%+.1f,%+.1f,%+.1f,%.2f,"
			       "%+.2f,%+.2f,%.2f,%.2f\n",
			       frame_idx, dt_sec * 1000.0f,
			       s.accel.x, s.accel.y, s.accel.z,
			       s.gyro.x, s.gyro.y, s.gyro.z,
			       s.mag.x, s.mag.y, s.mag.z,
			       ax_g, ay_g, az_g, gx_dps, gy_dps, gz_dps,
			       mx_ut, my_ut, mz_ut, s.temp_mdegc / 1000.0f,
			       att.roll_deg, att.pitch_deg, att.yaw_deg, att.mag_heading_deg);
		} else {
			printf("[#%05lu | dt=%6.2fms | Temp=%6.2f C (%d mdegC) | IRQ=%llu]\n",
			       frame_idx, dt_sec * 1000.0f,
			       s.temp_mdegc / 1000.0f, s.temp_mdegc,
			       (unsigned long long)irq_cnt);
			printf("  RAW : ACC=(%6d, %6d, %6d)  GYR=(%6d, %6d, %6d)  MAG=(%6d, %6d, %6d)\n",
			       s.accel.x, s.accel.y, s.accel.z,
			       s.gyro.x, s.gyro.y, s.gyro.z,
			       s.mag.x, s.mag.y, s.mag.z);
			printf("  PHY : ACC=(%+6.3f, %+6.3f, %+6.3f)g |a|=%.3fg  GYR=(%+7.2f, %+7.2f, %+7.2f)dps  MAG=(%+6.1f, %+6.1f, %+6.1f)uT |B|=%.1fuT\n",
			       ax_g, ay_g, az_g, att.accel_norm_g,
			       gx_dps, gy_dps, gz_dps,
			       mx_ut, my_ut, mz_ut, att.mag_norm_ut);
			printf("  AHRS: Roll=%+7.2f deg  Pitch=%+7.2f deg  Yaw=%6.2f deg (%s) | MagHdg=%6.2f deg (%s) | Q=(%+.4f,%+.4f,%+.4f,%+.4f)\n",
			       att.roll_deg, att.pitch_deg,
			       att.yaw_deg, heading_to_cardinal(att.yaw_deg),
			       att.mag_heading_deg, heading_to_cardinal(att.mag_heading_deg),
			       ahrs.q0, ahrs.q1, ahrs.q2, ahrs.q3);
		}

		frame_idx++;
		if ((!ctx.use_poll || ctx.backend != BACKEND_CHARDEV) &&
		    (max_frames == 0 || frame_idx < max_frames) && !g_stop) {
			unsigned int us = (ctx.active_rate > 0) ? (1000000U / ctx.active_rate) : 100000U;
			if (us < 5000U)
				us = 5000U;
			usleep(us);
		}
	}

	if (ctx.backend == BACKEND_CHARDEV && rate_changed) {
		ioctl(ctx.fd, ICM20948_SET_SAMPLE_RATE, &orig_rate);
		printf("\nRestored sample_rate_hz=%u Hz.\n", orig_rate);
	}

	if (ctx.fd >= 0)
		close(ctx.fd);
	return 0;
}
