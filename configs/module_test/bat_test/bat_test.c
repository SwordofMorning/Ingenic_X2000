// SPDX-License-Identifier: GPL-2.0
/*
 * bat_test.c -- Ingenic X2000H Mini-Lite Real-Time Battery & Power Monitor
 *
 * Interfaces supported (in priority order with graceful fallback):
 *   1. BQ25798 driver sysfs (/sys/devices/platform/bq25798/status,
 *      /sys/class/power_manager/bq25798/status) + /dev/charge_status wakeup
 *   2. Standard Linux power_supply class (/sys/class/power_supply/bq25798*)
 *   3. Direct Ingenic X2000 SADC misc devices (/dev/ingenic_adc_aux_1,
 *      /dev/ingenic_adc_aux_0) and optional IIO fallback (in_voltage1/0)
 *
 * Verified A-PCB-MB-TSIN01 + CNT_VA + USB_VA schematic SADC channel mapping (#35):
 *   - USB_VA CON7.8 (BAT_IN,   Internal 2S 16340) -> CNT CON6.8 -> CNT CON1.63
 *       <-> MB CON5.37 (37+63=100) -> SADC_AUX1 (Ball V1, /dev/ingenic_adc_aux_1)
 *   - USB_VA CON7.9 (VBAT_OUT, External 2S 18650) -> CNT CON6.9 -> CNT CON1.61
 *       <-> MB CON5.39 (39+61=100) -> SADC_AUX0 (Ball T3, /dev/ingenic_adc_aux_0)
 *
 * Resistor divider on both channels: R_high=402k, R_low=100k -> ratio = 502/100.
 * Note: read() on /dev/ingenic_adc_aux_N already returns scaled pin voltage in
 * millivolts (0..1800 mV); do NOT re-scale by 1800/1024!
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BQ_SYSFS_DIR		"/sys/devices/platform/bq25798"
#define BQ_CLASS_DIR		"/sys/class/power_manager/bq25798"
#define PSY_CLASS_DIR		"/sys/class/power_supply"
#define PSY_BAT_DIR		"/sys/class/power_supply/bq25798-battery"
#define PSY_BAT_CAP_PATH	"/sys/class/power_supply/bq25798-battery/capacity"
#define CHG_DEV_PATH		"/dev/charge_status"
#define BQ_I2C_BIND_PATH	"/sys/bus/i2c/drivers/bq25798-charger/bind"
#define BQ_I2C_CLIENT_ID	"6-006b"

/* Authoritative X2000H MB-TSIN01 schematic SADC mapping (#35): AUX1=INT, AUX0=EXT */
#define SADC_INT_CH		1
#define SADC_EXT_CH		0
#define SADC_INT_DEV_PATH	"/dev/ingenic_adc_aux_1"
#define SADC_EXT_DEV_PATH	"/dev/ingenic_adc_aux_0"
#define SADC_DIV_NUM		502U	/* 402k + 100k */
#define SADC_DIV_DEN		100U	/* 100k */

#define C_RESET		"\033[0m"
#define C_BOLD		"\033[1m"
#define C_DIM		"\033[2m"
#define C_GREEN		"\033[1;32m"
#define C_YELLOW	"\033[1;33m"
#define C_RED		"\033[1;31m"
#define C_CYAN		"\033[1;36m"

static volatile sig_atomic_t g_stop = 0;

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
	sa.sa_flags = 0; /* Do not set SA_RESTART so poll()/sleep() exit immediately */
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
}

struct bat_snapshot {
	char backend[32];
	char power_mode[24];
	char active_source[24];
	char charge_status[24];
	char policy[24];
	char disp_src[16];
	char int_raw_str[24];

	unsigned int code;
	int charge_en;
	int usb_present;
	int int_bat_present;
	int ext_bat_present;

	unsigned int capacity;
	unsigned int int_bat_capacity;
	unsigned int ext_bat_capacity;

	unsigned int voltage_mv;
	unsigned int int_bat_mv;
	unsigned int int_vocv_mv;
	unsigned int ext_bat_mv;
	unsigned int usb_mv;
	unsigned int vbus_mv;
	unsigned int vsys_mv;
	unsigned int vbat_adc_mv;
	unsigned int vac2_adc_mv;
	unsigned int sadc_int_mv;	/* SADC_AUX1 (Internal 16340 BAT_IN) */
	unsigned int sadc_int_raw;
	unsigned int sadc_ext_mv;	/* SADC_AUX0 (External 18650 VBAT_OUT) */
	unsigned int sadc_ext_raw;

	int ibat_ma;
	int ibus_ma;
	unsigned int ichg_set_ma;
	unsigned int iindpm_set_ma;
	unsigned int vindpm_mv;
	int tdie_decic;
	unsigned int pwm_freq_khz;

	int r_chg_mohm;
	int r_dis_mohm;
	int v_polar_mv;
	unsigned int design_mah;
	int full_latch;
	int empty_bay;
};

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

static void trim_crlf(char *s)
{
	size_t n = strlen(s);

	while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' '))
		s[--n] = '\0';
}

/*
 * Direct read of Ingenic X2000 SADC misc device (/dev/ingenic_adc_aux_<ch>).
 * Returns pin voltage in mV (0..1800 mV) and divider-scaled battery voltage in mV.
 */
static int read_ingenic_sadc_ch(int ch, unsigned int *pin_mv_out, unsigned int *bat_mv_out)
{
	char path[64];
	unsigned int pin_mv = 0;
	int fd;
	ssize_t n;

	snprintf(path, sizeof(path), "/dev/ingenic_adc_aux_%d", ch);
	fd = open(path, O_RDONLY);
	if (fd >= 0) {
		n = read(fd, &pin_mv, sizeof(pin_mv));
		close(fd);
		if (n == (ssize_t)sizeof(pin_mv) && pin_mv <= 3300U) {
			if (pin_mv_out)
				*pin_mv_out = pin_mv;
			if (bat_mv_out)
				*bat_mv_out = (pin_mv * SADC_DIV_NUM + SADC_DIV_DEN / 2U) / SADC_DIV_DEN;
			return 0;
		}
	}

	/* Fallback: Linux IIO ADC (/sys/bus/iio/devices/iio:deviceN/in_voltage<ch>_raw) */
	DIR *dir = opendir("/sys/bus/iio/devices");
	if (dir) {
		struct dirent *de;
		while ((de = readdir(dir)) != NULL) {
			char rpath[320], spath[320], rbuf[64], sbuf[64];
			if (strncmp(de->d_name, "iio:device", 10) != 0)
				continue;
			snprintf(rpath, sizeof(rpath), "/sys/bus/iio/devices/%s/in_voltage%d_raw",
				 de->d_name, ch);
			if (read_text_file(rpath, rbuf, sizeof(rbuf)) == 0) {
				double raw = strtod(rbuf, NULL);
				double scale = 1800.0 / 1024.0;
				snprintf(spath, sizeof(spath), "/sys/bus/iio/devices/%s/in_voltage_scale",
					 de->d_name);
				if (read_text_file(spath, sbuf, sizeof(sbuf)) == 0) {
					double s = strtod(sbuf, NULL);
					if (s > 0.0)
						scale = s;
				}
				pin_mv = (unsigned int)(raw * scale + 0.5);
				closedir(dir);
				if (pin_mv_out)
					*pin_mv_out = pin_mv;
				if (bat_mv_out)
					*bat_mv_out = (pin_mv * SADC_DIV_NUM + SADC_DIV_DEN / 2U) / SADC_DIV_DEN;
				return 0;
			}
		}
		closedir(dir);
	}

	return -1;
}

static unsigned int estimate_2s_soc_5pct(unsigned int mv)
{
	/* Simple fallback 2S Li-ion OCV -> 5%-quantized SoC (6.20V=0% .. 8.30V=100%) */
	unsigned int pct;

	if (mv < 6200U)
		return 0;
	if (mv >= 8300U)
		return 100;
	pct = ((mv - 6200U) * 100U) / (8300U - 6200U);
	return ((pct + 2U) / 5U) * 5U;
}

static const char *find_bq_sysfs_dir(char *buf, size_t sz)
{
	char test_path[192];

	snprintf(test_path, sizeof(test_path), "%s/status", BQ_SYSFS_DIR);
	if (access(test_path, R_OK) == 0) {
		snprintf(buf, sz, "%s", BQ_SYSFS_DIR);
		return buf;
	}
	snprintf(test_path, sizeof(test_path), "%s/status", BQ_CLASS_DIR);
	if (access(test_path, R_OK) == 0) {
		snprintf(buf, sz, "%s", BQ_CLASS_DIR);
		return buf;
	}
	return NULL;
}

static bool has_bq25798_sysfs(void)
{
	char base[128];
	DIR *dir;
	struct dirent *de;

	if (find_bq_sysfs_dir(base, sizeof(base)) != NULL)
		return true;
	if (access(PSY_BAT_DIR, R_OK) == 0)
		return true;

	dir = opendir(PSY_CLASS_DIR);
	if (dir) {
		while ((de = readdir(dir)) != NULL) {
			if (strncmp(de->d_name, "bq25798", 7) == 0) {
				closedir(dir);
				return true;
			}
		}
		closedir(dir);
	}
	return false;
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

static int locate_bq25798_ko(char *out, size_t out_sz)
{
	const char *direct = "/module_driver/bq25798_charger.ko";
	struct utsname uts;

	if (access(direct, R_OK) == 0) {
		snprintf(out, out_sz, "%s", direct);
		return 0;
	}
	if (uname(&uts) == 0 && uts.release[0]) {
		char mod_root[256];

		snprintf(mod_root, sizeof(mod_root), "/lib/modules/%s", uts.release);
		if (find_ko_recursive(mod_root, "bq25798_charger.ko", 0, out, out_sz) == 0)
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

static bool is_bq25798_module_loaded(void)
{
	char buf[4096];

	if (access(BQ_I2C_BIND_PATH, F_OK) == 0)
		return true;
	if (read_text_file("/proc/modules", buf, sizeof(buf)) == 0) {
		if (strncmp(buf, "bq25798_charger ", 16) == 0 ||
		    strstr(buf, "\nbq25798_charger ") != NULL)
			return true;
	}
	return false;
}

static void try_bind_bq25798_i2c(void)
{
	int fd = open(BQ_I2C_BIND_PATH, O_WRONLY);

	if (fd < 0)
		return;
	/* Ignore EBUSY (already bound) and ENODEV/ENXIO (unpowered) gracefully */
	if (write(fd, BQ_I2C_CLIENT_ID, strlen(BQ_I2C_CLIENT_ID)) < 0) {
		/* Graceful no-op */
	}
	close(fd);
}

static void maybe_autoload_bq25798_ko(void)
{
	char ko_path[512];
	int i;

	if (has_bq25798_sysfs() || geteuid() != 0)
		return;

	if (!is_bq25798_module_loaded()) {
		if (locate_bq25798_ko(ko_path, sizeof(ko_path)) != 0)
			return;
		(void)run_insmod_ko(ko_path);
	}

	/*
	 * If bq25798_charger.ko was loaded while BQ25798 had VBUS=0 & VBAT=0
	 * (unpowered on bench PWR_SYS), i2c_add_driver() succeeded so the module
	 * stays in /proc/modules while 6-006b remained unbound. Trigger I2C bind
	 * once VBUS/battery power arrives.
	 */
	if (!has_bq25798_sysfs() && access(BQ_I2C_BIND_PATH, F_OK) == 0)
		try_bind_bq25798_i2c();

	for (i = 0; i < 12; i++) {
		if (has_bq25798_sysfs())
			break;
		usleep(25000);
	}
}

static int write_sysfs_str(const char *attr, const char *val)
{
	char base[128], path[192], out[64];
	int fd, len, rc;

	if (!find_bq_sysfs_dir(base, sizeof(base)))
		snprintf(base, sizeof(base), "%s", BQ_SYSFS_DIR);

	snprintf(path, sizeof(path), "%s/%s", base, attr);
	fd = open(path, O_WRONLY);
	if (fd < 0) {
		perror(path);
		return -1;
	}
	len = snprintf(out, sizeof(out), "%s\n", val);
	rc = (write(fd, out, (size_t)len) == len) ? 0 : -1;
	if (rc < 0)
		perror("write sysfs");
	close(fd);
	return rc;
}

static const char *find_key(const char *text, const char *key)
{
	const char *p = text;
	size_t klen = strlen(key);

	while ((p = strstr(p, key)) != NULL) {
		if (p == text || p[-1] == ' ' || p[-1] == '\n' ||
		    p[-1] == '(' || p[-1] == '\t') {
			return p + klen;
		}
		p += klen;
	}
	return NULL;
}

static void parse_str_val(const char *text, const char *key, char *dst, size_t dsz)
{
	const char *v = find_key(text, key);
	size_t i = 0;

	if (!v) {
		dst[0] = '\0';
		return;
	}
	while (v[i] && v[i] != ' ' && v[i] != '\n' && v[i] != '\r' &&
	       v[i] != ')' && i + 1 < dsz) {
		dst[i] = v[i];
		i++;
	}
	dst[i] = '\0';
}

static long parse_long_val(const char *text, const char *key, long def_val)
{
	const char *v = find_key(text, key);

	if (!v)
		return def_val;
	return strtol(v, NULL, 10);
}

static int load_from_power_supply_or_sadc(struct bat_snapshot *s)
{
	char psy_dir[320] = {0};
	char buf[128];
	bool have_psy = false;
	bool have_sadc = false;
	unsigned int int_pin_mv = 0, int_bat_mv = 0;
	unsigned int ext_pin_mv = 0, ext_bat_mv = 0;

	/* Locate /sys/class/power_supply/bq25798* */
	if (access(PSY_BAT_DIR, R_OK) == 0) {
		snprintf(psy_dir, sizeof(psy_dir), "%s", PSY_BAT_DIR);
		have_psy = true;
	} else {
		DIR *dir = opendir(PSY_CLASS_DIR);
		if (dir) {
			struct dirent *de;
			while ((de = readdir(dir)) != NULL) {
				if (strncmp(de->d_name, "bq25798", 7) == 0) {
					snprintf(psy_dir, sizeof(psy_dir), "%s/%s",
						 PSY_CLASS_DIR, de->d_name);
					have_psy = true;
					break;
				}
			}
			closedir(dir);
		}
	}

	if (read_ingenic_sadc_ch(SADC_INT_CH, &int_pin_mv, &int_bat_mv) == 0) {
		s->sadc_int_mv = int_bat_mv;
		s->sadc_int_raw = int_pin_mv;
		have_sadc = true;
	}
	if (read_ingenic_sadc_ch(SADC_EXT_CH, &ext_pin_mv, &ext_bat_mv) == 0) {
		s->sadc_ext_mv = ext_bat_mv;
		s->sadc_ext_raw = ext_pin_mv;
		have_sadc = true;
	}

	if (!have_psy && !have_sadc)
		return -1;

	snprintf(s->backend, sizeof(s->backend), "%s",
		 have_psy ? "power_supply+sadc" : "sadc_direct");
	snprintf(s->power_mode, sizeof(s->power_mode), "auto");
	snprintf(s->policy, sizeof(s->policy), "prefer_ext");
	snprintf(s->disp_src, sizeof(s->disp_src), "int");
	snprintf(s->charge_status, sizeof(s->charge_status), "unknown");
	snprintf(s->active_source, sizeof(s->active_source), "int_battery");

	if (have_psy) {
		char p[384];

		snprintf(p, sizeof(p), "%s/status", psy_dir);
		if (read_text_file(p, buf, sizeof(buf)) == 0) {
			trim_crlf(buf);
			snprintf(s->charge_status, sizeof(s->charge_status), "%.23s", buf);
		}
		snprintf(p, sizeof(p), "%s/capacity", psy_dir);
		if (read_text_file(p, buf, sizeof(buf)) == 0) {
			s->capacity = (unsigned int)strtoul(buf, NULL, 10);
			s->int_bat_capacity = s->capacity;
		}
		snprintf(p, sizeof(p), "%s/voltage_now", psy_dir);
		if (read_text_file(p, buf, sizeof(buf)) == 0) {
			long uv = strtol(buf, NULL, 10);
			if (uv > 100000L)
				s->int_bat_mv = (unsigned int)(uv / 1000L);
			else
				s->int_bat_mv = (unsigned int)uv;
			s->voltage_mv = s->int_bat_mv;
			s->int_vocv_mv = s->int_bat_mv;
		}
		snprintf(p, sizeof(p), "%s/current_now", psy_dir);
		if (read_text_file(p, buf, sizeof(buf)) == 0)
			s->ibat_ma = (int)(strtol(buf, NULL, 10) / 1000L);
		snprintf(p, sizeof(p), "%s/present", psy_dir);
		if (read_text_file(p, buf, sizeof(buf)) == 0)
			s->int_bat_present = (int)strtol(buf, NULL, 10);
	}

	if (s->int_bat_mv == 0 && s->sadc_int_mv > 0) {
		s->int_bat_mv = s->sadc_int_mv;
		s->int_vocv_mv = s->sadc_int_mv;
		s->voltage_mv = s->sadc_int_mv;
	}
	if (s->ext_bat_mv == 0 && s->sadc_ext_mv > 0)
		s->ext_bat_mv = s->sadc_ext_mv;

	if (!s->int_bat_present)
		s->int_bat_present = (s->int_bat_mv >= 4500U) ? 1 : 0;
	s->ext_bat_present = (s->ext_bat_mv >= 5000U) ? 1 : 0;

	if (!have_psy) {
		s->int_bat_capacity = s->int_bat_present ? estimate_2s_soc_5pct(s->int_bat_mv) : 0;
		s->ext_bat_capacity = s->ext_bat_present ? estimate_2s_soc_5pct(s->ext_bat_mv) : 0;
		s->capacity = s->ext_bat_present ? s->ext_bat_capacity : s->int_bat_capacity;
		if (s->ext_bat_present)
			snprintf(s->active_source, sizeof(s->active_source), "ext_battery");
	} else if (s->ext_bat_present && s->ext_bat_capacity == 0) {
		s->ext_bat_capacity = estimate_2s_soc_5pct(s->ext_bat_mv);
	}

	return 0;
}

static int load_snapshot(struct bat_snapshot *s)
{
	char base[128], status_path[192], raw[2048];
	const char *p;

	memset(s, 0, sizeof(*s));
	if (!find_bq_sysfs_dir(base, sizeof(base)))
		return load_from_power_supply_or_sadc(s);

	snprintf(status_path, sizeof(status_path), "%s/status", base);
	if (read_text_file(status_path, raw, sizeof(raw)) != 0)
		return load_from_power_supply_or_sadc(s);

	snprintf(s->backend, sizeof(s->backend), "bq25798_sysfs");
	parse_str_val(raw, "power_mode=",    s->power_mode,    sizeof(s->power_mode));
	parse_str_val(raw, "active_source=", s->active_source, sizeof(s->active_source));
	parse_str_val(raw, "charge_status=", s->charge_status, sizeof(s->charge_status));
	parse_str_val(raw, "policy=",        s->policy,        sizeof(s->policy));
	parse_str_val(raw, "disp_src=",      s->disp_src,      sizeof(s->disp_src));
	parse_str_val(raw, "int_raw=",       s->int_raw_str,   sizeof(s->int_raw_str));

	if (!s->policy[0])
		snprintf(s->policy, sizeof(s->policy), "prefer_ext");
	if (!s->disp_src[0])
		snprintf(s->disp_src, sizeof(s->disp_src), "int");

	s->code             = (unsigned int)parse_long_val(raw, "code=", 0);
	s->charge_en        = (int)parse_long_val(raw, "charge_en=", 0);
	s->usb_present      = (int)parse_long_val(raw, "usb_present=", 0);
	s->int_bat_present  = (int)parse_long_val(raw, "int_bat_present=", 0);
	s->ext_bat_present  = (int)parse_long_val(raw, "ext_bat_present=", 0);

	s->capacity         = (unsigned int)parse_long_val(raw, "capacity=", 0);
	s->int_bat_capacity = (unsigned int)parse_long_val(raw, "int_bat_capacity=", 0);
	s->ext_bat_capacity = (unsigned int)parse_long_val(raw, "ext_bat_capacity=", 0);

	s->voltage_mv       = (unsigned int)parse_long_val(raw, "voltage_mv=", 0);
	s->int_bat_mv       = (unsigned int)parse_long_val(raw, "int_bat_mv=", 0);
	s->int_vocv_mv      = (unsigned int)parse_long_val(raw, "int_vocv_mv=", s->int_bat_mv);
	s->ext_bat_mv       = (unsigned int)parse_long_val(raw, "ext_bat_mv=", 0);
	s->usb_mv           = (unsigned int)parse_long_val(raw, "usb_mv=", 0);
	s->vbus_mv          = (unsigned int)parse_long_val(raw, "vbus_mv=", 0);
	s->vsys_mv          = (unsigned int)parse_long_val(raw, "vsys_mv=", 0);
	s->vbat_adc_mv      = (unsigned int)parse_long_val(raw, "vbat_adc_mv=", 0);
	s->vac2_adc_mv      = (unsigned int)parse_long_val(raw, "vac2_adc_mv=", 0);

	/*
	 * Per kernel contract (#38): bq25798_charger.c populates lsadc_ch0_mv from
	 * configured int_bat_adc_ch (SADC_AUX1 = Internal 16340) and lsadc_ch1_mv
	 * from configured ext_bat_adc_ch (SADC_AUX0 = External 18650).
	 */
	s->sadc_int_mv = (unsigned int)parse_long_val(raw, "lsadc_ch0_mv=", 0);
	s->sadc_ext_mv = (unsigned int)parse_long_val(raw, "lsadc_ch1_mv=", 0);

	p = find_key(raw, "lsadc_ch0_mv=");
	if (p && (p = strstr(p, "(raw=")) != NULL)
		s->sadc_int_raw = (unsigned int)strtoul(p + 5, NULL, 10);
	p = find_key(raw, "lsadc_ch1_mv=");
	if (p && (p = strstr(p, "(raw=")) != NULL)
		s->sadc_ext_raw = (unsigned int)strtoul(p + 5, NULL, 10);

	s->ibat_ma          = (int)parse_long_val(raw, "ibat_ma=", 0);
	s->ibus_ma          = (int)parse_long_val(raw, "ibus_ma=", 0);
	s->ichg_set_ma      = (unsigned int)parse_long_val(raw, "ichg_set_ma=", 450);
	s->iindpm_set_ma    = (unsigned int)parse_long_val(raw, "iindpm_set_ma=", 1000);
	s->vindpm_mv        = (unsigned int)parse_long_val(raw, "vindpm_mv=", 4600);
	s->tdie_decic       = (int)parse_long_val(raw, "tdie_decic=", 0);
	s->pwm_freq_khz     = (unsigned int)parse_long_val(raw, "pwm_freq_khz=", 750);

	s->r_chg_mohm       = (int)parse_long_val(raw, "r_chg=", 950);
	s->r_dis_mohm       = (int)parse_long_val(raw, "r_dis=", 880);
	s->v_polar_mv       = (int)parse_long_val(raw, "v_polar=", 0);
	s->design_mah       = (unsigned int)parse_long_val(raw, "design=", 650);
	s->full_latch       = (int)parse_long_val(raw, "full_latch=", 0);
	s->empty_bay        = (int)parse_long_val(raw, "empty_bay=", 0);

	return 0;
}

static void build_5pct_bar(unsigned int cap, int present, char *bar, size_t sz)
{
	unsigned int filled, i;

	if (sz < 23)
		return;
	if (!present) {
		snprintf(bar, sz, "[----  NO BAT  ----  ]");
		return;
	}
	if (cap > 100)
		cap = 100;
	filled = cap / 5U; /* 20 blocks: 1 block = 5% step */
	bar[0] = '[';
	for (i = 0; i < 20; i++)
		bar[1 + i] = (i < filled) ? '#' : '.';
	bar[21] = ']';
	bar[22] = '\0';
}

static const char *soc_color(unsigned int cap, int present, bool use_color)
{
	if (!use_color)
		return "";
	if (!present || cap <= 15)
		return C_RED;
	if (cap <= 35)
		return C_YELLOW;
	return C_GREEN;
}

static void format_now_hms(char *buf, size_t sz)
{
	time_t t = time(NULL);
	struct tm tmv;

	localtime_r(&t, &tmv);
	snprintf(buf, sz, "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
}

static unsigned int calc_sys_pwr_mw(const struct bat_snapshot *s)
{
	long vin_mv, ibus_ma, p_in_mw, p_sys_mw;

	if (strcmp(s->active_source, "int_battery") == 0 ||
	    (s->ibat_ma < -5 && s->ibus_ma <= 35)) {
		long idis = (s->ibat_ma < 0) ? -s->ibat_ma : 0;

		return (unsigned int)(((long)s->int_bat_mv * idis + 500L) / 1000L);
	}

	ibus_ma = (s->ibus_ma > 0) ? s->ibus_ma : 0;
	vin_mv = (s->vbus_mv > 0) ? (long)s->vbus_mv :
		 ((strcmp(s->active_source, "ext_battery") == 0) ?
		  (long)s->ext_bat_mv : (long)s->usb_mv);
	p_in_mw = (vin_mv * ibus_ma + 500L) / 1000L;
	p_sys_mw = (p_in_mw * 90L + 50L) / 100L;

	if (s->charge_en && s->ibat_ma > 5) {
		long p_chg_mw = ((long)s->int_bat_mv * (long)s->ibat_ma + 500L) / 1000L;
		p_sys_mw -= p_chg_mw;
	} else if (s->ibat_ma < -5) {
		p_sys_mw += ((long)s->int_bat_mv * (long)(-s->ibat_ma) + 500L) / 1000L;
	}

	if (p_sys_mw < 0)
		p_sys_mw = 0;
	return (unsigned int)p_sys_mw;
}

static void print_card(const struct bat_snapshot *s, bool use_color)
{
	char ibar[24], ebar[24], hms[16];
	unsigned int pwr_mw = calc_sys_pwr_mw(s);
	const char *col = soc_color(s->int_bat_capacity, s->int_bat_present, use_color);
	const char *rst = use_color ? C_RESET : "";
	const char *bld = use_color ? C_BOLD : "";
	const char *cyn = use_color ? C_CYAN : "";
	const char *dim = use_color ? C_DIM : "";

	format_now_hms(hms, sizeof(hms));
	build_5pct_bar(s->int_bat_capacity, s->int_bat_present, ibar, sizeof(ibar));
	build_5pct_bar(s->ext_bat_capacity, s->ext_bat_present, ebar, sizeof(ebar));

	printf("%s========================================================================%s\n", cyn, rst);
	printf(" %s[%s] X2000H INTERNAL BATTERY (2S 16340, 5%%-Step) [%s]%s\n",
	       bld, hms, s->backend, rst);
	printf("   %s>>>  SOC : %s  %3u%%  <<<%s   (raw=%s  full_latch=%d  present=%d)\n",
	       col, ibar, s->int_bat_capacity, rst,
	       s->int_raw_str[0] ? s->int_raw_str : "n/a",
	       s->full_latch, s->int_bat_present);
	printf("   %sVoltage  :%s Vbat=%u.%03u V  |  Vocv=%u.%03u V  |  SADC_AUX1(INT)=%u.%03u V (raw=%u)\n",
	       bld, rst,
	       s->int_bat_mv / 1000, s->int_bat_mv % 1000,
	       s->int_vocv_mv / 1000, s->int_vocv_mv % 1000,
	       s->sadc_int_mv / 1000, s->sadc_int_mv % 1000, s->sadc_int_raw);
	printf("   %sCurrent  :%s Ibat=%+d mA (%s)  |  Charge Stage=%s (code=%u, CE_en=%d)\n",
	       bld, rst, s->ibat_ma,
	       (s->ibat_ma > 10) ? "CHARGING" : ((s->ibat_ma < -10) ? "DISCHARGING" : "RESTING"),
	       s->charge_status, s->code, s->charge_en);
	printf("%s------------------------------------------------------------------------%s\n", dim, rst);
	printf(" %s[Reference Telemetry]%s\n", dim, rst);
	printf("   Supply   : mode=%s  active=%s  |  USB=%d (%u.%03uV, Vbus=%u.%03uV, Ibus=%d mA)\n",
	       s->power_mode, s->active_source, s->usb_present,
	       s->usb_mv / 1000, s->usb_mv % 1000,
	       s->vbus_mv / 1000, s->vbus_mv % 1000, s->ibus_ma);
	printf("   System   : Vsys=%u.%03u V  |  ICHG_set=%u mA  IINDPM=%u mA  VINDPM=%u mV  Tdie=%d.%d C\n",
	       s->vsys_mv / 1000, s->vsys_mv % 1000,
	       s->ichg_set_ma, s->iindpm_set_ma, s->vindpm_mv,
	       s->tdie_decic / 10, abs(s->tdie_decic % 10));
	printf("   Ext Bat  : present=%d  %s %3u%%  (Vext=%u.%03u V, SADC_AUX0(EXT)=%u.%03u V)\n",
	       s->ext_bat_present, ebar, s->ext_bat_capacity,
	       s->ext_bat_mv / 1000, s->ext_bat_mv % 1000,
	       s->sadc_ext_mv / 1000, s->sadc_ext_mv % 1000);
	printf("   Model    : TopCap=%u%% (policy=%s -> %s)  |  Design=%u mAh  Rchg=%d/Rdis=%d mOhm  Vpol=%d mV\n",
	       s->capacity, s->policy, s->disp_src, s->design_mah,
	       s->r_chg_mohm, s->r_dis_mohm, s->v_polar_mv);
	printf("   PwrCons  : %u.%02u W (%u mW estimated system load)\n",
	       pwr_mw / 1000, (pwr_mw % 1000 + 5) / 10, pwr_mw);
	printf("%s========================================================================%s\n", cyn, rst);
}

static void print_stream_line(const struct bat_snapshot *s, bool use_color)
{
	char ibar[24], hms[16], ext_info[32];
	unsigned int pwr_mw = calc_sys_pwr_mw(s);
	unsigned int pwr_centiw = (pwr_mw + 5U) / 10U;
	const char *col = soc_color(s->int_bat_capacity, s->int_bat_present, use_color);
	const char *rst = use_color ? C_RESET : "";
	const char *dim = use_color ? C_DIM : "";

	format_now_hms(hms, sizeof(hms));
	build_5pct_bar(s->int_bat_capacity, s->int_bat_present, ibar, sizeof(ibar));
	if (s->ext_bat_present)
		snprintf(ext_info, sizeof(ext_info), "%u%%(%u.%02uV)",
			 s->ext_bat_capacity, s->ext_bat_mv / 1000,
			 (s->ext_bat_mv % 1000) / 10);
	else
		snprintf(ext_info, sizeof(ext_info), "OFF");

	printf("[%s] %s>>> INT_BAT: %s %3u%% <<<%s "
	       "(raw=%-7s Vbat=%u.%03uV Vocv=%u.%03uV Ibat=%+4dmA) "
	       "%s| chg=%s(en=%d) src=%s Vusb=%u.%02uV Ibus=%3dmA Vsys=%u.%02uV "
	       "Ext=%s Cap=%u%%(%s) R=%d/%dmOhm T=%d.%dC PwrCons=%u.%02uW%s\n",
	       hms, col, ibar, s->int_bat_capacity, rst,
	       s->int_raw_str[0] ? s->int_raw_str : "-",
	       s->int_bat_mv / 1000, s->int_bat_mv % 1000,
	       s->int_vocv_mv / 1000, s->int_vocv_mv % 1000,
	       s->ibat_ma,
	       dim, s->charge_status, s->charge_en, s->active_source,
	       s->usb_mv / 1000, (s->usb_mv % 1000) / 10,
	       s->ibus_ma,
	       s->vsys_mv / 1000, (s->vsys_mv % 1000) / 10,
	       ext_info, s->capacity, s->disp_src,
	       s->r_chg_mohm, s->r_dis_mohm,
	       s->tdie_decic / 10, abs(s->tdie_decic % 10),
	       pwr_centiw / 100U, pwr_centiw % 100U, rst);
	fflush(stdout);
}

static int run_sadc_direct_dump(int max_count, int interval_ms)
{
	int count = 0;

	printf("=== X2000H Direct SADC Battery Monitor (AUX1=INT 16340, AUX0=EXT 18650) ===\n");
	while (!g_stop) {
		unsigned int int_pin = 0, int_bat = 0, ext_pin = 0, ext_bat = 0;
		char hms[16];
		int rc_int = read_ingenic_sadc_ch(SADC_INT_CH, &int_pin, &int_bat);
		int rc_ext = read_ingenic_sadc_ch(SADC_EXT_CH, &ext_pin, &ext_bat);

		format_now_hms(hms, sizeof(hms));
		if (rc_int != 0 && rc_ext != 0) {
			fprintf(stderr, "Error: Cannot read %s or %s\n",
				SADC_INT_DEV_PATH, SADC_EXT_DEV_PATH);
			return 1;
		}
		printf("[%s] SADC_AUX1 (INT 16340): pin=%4u mV -> Vbat=%u.%03u V (%s) | "
		       "SADC_AUX0 (EXT 18650): pin=%4u mV -> Vext=%u.%03u V (%s)\n",
		       hms,
		       int_pin, int_bat / 1000, int_bat % 1000, (rc_int == 0) ? "OK" : "ERR",
		       ext_pin, ext_bat / 1000, ext_bat % 1000, (rc_ext == 0) ? "OK" : "ERR");
		fflush(stdout);
		count++;
		if (max_count > 0 && count >= max_count)
			break;
		usleep((useconds_t)interval_ms * 1000U);
	}
	return 0;
}

static int run_self_test(void)
{
	struct bat_snapshot s;
	char buf[256];
	unsigned int psy_cap = 0;
	unsigned int int_pin = 0, int_bat = 0, ext_pin = 0, ext_bat = 0;

	printf("=== X2000H Mini-Lite Battery & Charger Subsystem Self-Test ===\n");
	if (load_snapshot(&s) != 0) {
		printf("[FAIL] Cannot read BQ25798 sysfs, power_supply, or Ingenic SADC\n");
		return 1;
	}
	printf("[PASS] Battery snapshot (%s): INT_BAT=%u%% (present=%d, Vbat=%umV, Vocv=%umV, Ibat=%dmA)\n",
	       s.backend, s.int_bat_capacity, s.int_bat_present, s.int_bat_mv, s.int_vocv_mv, s.ibat_ma);

	if ((s.int_bat_capacity % 5U) != 0 || (s.ext_bat_capacity % 5U) != 0 ||
	    (s.capacity % 5U) != 0) {
		printf("[FAIL] 5%%-step invariant violated: cap=%u int=%u ext=%u\n",
		       s.capacity, s.int_bat_capacity, s.ext_bat_capacity);
		return 1;
	}
	printf("[PASS] 5%%-step quantization verified: cap=%u%% int=%u%% ext=%u%% (policy=%s->%s)\n",
	       s.capacity, s.int_bat_capacity, s.ext_bat_capacity, s.policy, s.disp_src);

	if (read_text_file(PSY_BAT_CAP_PATH, buf, sizeof(buf)) == 0) {
		psy_cap = (unsigned int)strtoul(buf, NULL, 10);
		if (psy_cap != s.capacity || (psy_cap % 5U) != 0) {
			printf("[FAIL] power_supply capacity (%u) != bq25798 capacity (%u)\n",
			       psy_cap, s.capacity);
			return 1;
		}
		printf("[PASS] power_supply/bq25798-battery/capacity = %u%%\n", psy_cap);
	} else {
		printf("[WARN] %s not present (power_supply check skipped)\n", PSY_BAT_CAP_PATH);
	}

	if (read_ingenic_sadc_ch(SADC_INT_CH, &int_pin, &int_bat) == 0) {
		printf("[PASS] %s (SADC_AUX1 = INT 16340): pin=%umV, Vbat=%umV\n",
		       SADC_INT_DEV_PATH, int_pin, int_bat);
	} else {
		printf("[FAIL] Cannot read %s (SADC_AUX1 INT 16340)\n", SADC_INT_DEV_PATH);
		return 1;
	}

	if (read_ingenic_sadc_ch(SADC_EXT_CH, &ext_pin, &ext_bat) == 0) {
		printf("[PASS] %s (SADC_AUX0 = EXT 18650): pin=%umV, Vext=%umV\n",
		       SADC_EXT_DEV_PATH, ext_pin, ext_bat);
	} else {
		printf("[FAIL] Cannot read %s (SADC_AUX0 EXT 18650)\n", SADC_EXT_DEV_PATH);
		return 1;
	}

	printf("=== ALL BATTERY SELF-TESTS PASSED ===\n");
	return 0;
}

static void usage(const char *prog)
{
	printf("Usage: %s [options]\n"
	       "  X2000H Mini-Lite real-time battery monitor (BQ25798 + Ingenic SADC).\n"
	       "  SADC mapping (#35): AUX1=/dev/ingenic_adc_aux_1 (INT 16340),\n"
	       "                      AUX0=/dev/ingenic_adc_aux_0 (EXT 18650).\n\n"
	       "Options:\n"
	       "  -i <ms>     Refresh interval in ms (default: 1000, min: 250)\n"
	       "  -n <count>  Number of samples before exit (default: 0 = continuous)\n"
	       "  -1, -s      Print single detailed snapshot card and exit\n"
	       "  -d          Dashboard mode (refresh card in-place on terminal)\n"
	       "  -a          Direct Ingenic SADC raw/scaled monitor (AUX1 INT + AUX0 EXT)\n"
	       "  -c <0|1>    Set charge_enable (0=disable via CE, 1=enable) before monitoring\n"
	       "  -p <mode>   Set power_source (auto|usb|ext|int) before monitoring\n"
	       "  -N          Disable ANSI colors\n"
	       "  -t          Run automated subsystem self-test and exit\n"
	       "  -h          Show this help message\n", prog);
}

int main(int argc, char **argv)
{
	int interval_ms = 1000;
	int max_count = 0;
	bool single_shot = false;
	bool dashboard = false;
	bool sadc_only = false;
	bool self_test = false;
	bool use_color = isatty(STDOUT_FILENO) != 0;
	const char *set_chg = NULL;
	const char *set_pwr = NULL;
	struct bat_snapshot prev, cur;
	bool has_prev = false;
	int chg_fd = -1;
	int count = 0;
	int opt;

	while ((opt = getopt(argc, argv, "i:n:1sdac:p:Nth")) != -1) {
		switch (opt) {
		case 'i':
			interval_ms = atoi(optarg);
			if (interval_ms < 250)
				interval_ms = 250;
			break;
		case 'n':
			max_count = atoi(optarg);
			break;
		case '1':
		case 's':
			single_shot = true;
			break;
		case 'd':
			dashboard = true;
			break;
		case 'a':
			sadc_only = true;
			break;
		case 'c':
			set_chg = optarg;
			break;
		case 'p':
			set_pwr = optarg;
			break;
		case 'N':
			use_color = false;
			break;
		case 't':
			self_test = true;
			break;
		case 'h':
		default:
			usage(argv[0]);
			return (opt == 'h') ? 0 : 1;
		}
	}

	install_signal_handlers();

	if (sadc_only)
		return run_sadc_direct_dump(max_count, interval_ms);

	maybe_autoload_bq25798_ko();

	if (self_test)
		return run_self_test();

	if (set_pwr && write_sysfs_str("power_source", set_pwr) != 0)
		return 1;
	if (set_chg && write_sysfs_str("charge_enable", set_chg) != 0)
		return 1;
	if (set_pwr || set_chg)
		usleep(300 * 1000);

	if (single_shot) {
		if (load_snapshot(&cur) != 0) {
			perror("bat_test load_snapshot");
			return 1;
		}
		print_card(&cur, use_color);
		return 0;
	}

	chg_fd = open(CHG_DEV_PATH, O_RDONLY | O_NONBLOCK);
	if (chg_fd >= 0) {
		unsigned char dummy;
		ssize_t nr = read(chg_fd, &dummy, 1);
		(void)nr;
	}

	if (load_snapshot(&cur) != 0) {
		perror("bat_test load_snapshot");
		if (chg_fd >= 0)
			close(chg_fd);
		return 1;
	}

	if (!dashboard) {
		const char *cyn = use_color ? C_CYAN : "";
		const char *rst = use_color ? C_RESET : "";

		printf("%s====================================================================================================%s\n",
		       cyn, rst);
		printf(" X2000H Mini-Lite Battery Monitor (bat_test) | Backend=%s | Interval=%dms | Policy=%s->%s\n",
		       cur.backend, interval_ms, cur.policy, cur.disp_src);
		printf(" Primary Focus: INT_BAT (SADC_AUX1, Design=%umAh, Rchg=%dmOhm, Rdis=%dmOhm) | Press Ctrl+C to stop\n",
		       cur.design_mah, cur.r_chg_mohm, cur.r_dis_mohm);
		printf("%s====================================================================================================%s\n",
		       cyn, rst);
	}

	while (!g_stop) {
		if (count > 0 && load_snapshot(&cur) != 0) {
			perror("bat_test load_snapshot");
			break;
		}

		if (dashboard) {
			if (use_color)
				printf("\033[2J\033[H");
			print_card(&cur, use_color);
		} else {
			if (has_prev) {
				if (cur.int_bat_capacity != prev.int_bat_capacity ||
				    strcmp(cur.charge_status, prev.charge_status) != 0 ||
				    strcmp(cur.active_source, prev.active_source) != 0 ||
				    cur.charge_en != prev.charge_en) {
					printf("  %s* [CHANGE] INT_BAT %u%%->%u%% | chg: %s(en=%d)->%s(en=%d) | src: %s->%s%s\n",
					       use_color ? C_YELLOW : "",
					       prev.int_bat_capacity, cur.int_bat_capacity,
					       prev.charge_status, prev.charge_en,
					       cur.charge_status, cur.charge_en,
					       prev.active_source, cur.active_source,
					       use_color ? C_RESET : "");
				}
			}
			print_stream_line(&cur, use_color);
		}

		prev = cur;
		has_prev = true;
		count++;
		if (max_count > 0 && count >= max_count)
			break;

		if (chg_fd >= 0) {
			struct pollfd pfd = { .fd = chg_fd, .events = POLLIN };
			int pr = poll(&pfd, 1, interval_ms);

			if (pr > 0 && (pfd.revents & POLLIN)) {
				unsigned char code_byte = 0;
				ssize_t nr = read(chg_fd, &code_byte, 1);
				(void)nr;
			}
		} else {
			struct timespec ts;
			ts.tv_sec = interval_ms / 1000;
			ts.tv_nsec = (long)(interval_ms % 1000) * 1000000L;
			nanosleep(&ts, NULL);
		}
	}

	if (chg_fd >= 0)
		close(chg_fd);
	return 0;
}
