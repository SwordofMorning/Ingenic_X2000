// SPDX-License-Identifier: GPL-2.0
/*
 * btn_test.c -- Ingenic X2000H Mini-Lite Button Config & Reference UI State Machine
 *
 * Hardware buttons on A-PCB-MB-TSIN01 + A-PCB-JK-THG02-WIFI:
 *   - SW1 (PB28): KEY_UP    (103)
 *   - SW2 (PE25): KEY_MENU  (139)
 *   - SW3 (PB29): KEY_DOWN  (108)
 *   - SW4 (PE31): KEY_POWER (116)
 *
 * Auto-discovers the gpio_keys / gpio-keys /dev/input/event* node via:
 *   1. /sys/devices/platform/gpio_keys/event_dev (or gpio-keys/event_dev)
 *   2. /dev/input/event* EVIOCGNAME / EVIOCGBIT(EV_KEY) scan
 *   3. /dev/input/event0 fallback
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define GPIO_KEYS_SYSFS_A	"/sys/devices/platform/gpio_keys"
#define GPIO_KEYS_SYSFS_B	"/sys/devices/platform/gpio-keys"
#define DEFAULT_DBLCLK_MS	300U
#define NUM_TRACKED_KEYS	4

#define BITS_PER_LONG		(sizeof(unsigned long) * 8U)
#define NBITS(x)		((((x) - 1U) / BITS_PER_LONG) + 1U)
#define TEST_BIT(bit, arr)	(((arr)[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1UL)

static volatile sig_atomic_t g_stop = 0;
static char g_sysfs_base[128] = GPIO_KEYS_SYSFS_A;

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

struct tracked_key {
	uint16_t code;
	const char *name;
	const char *pin;
	bool pressed;
	bool long_fired;
	bool in_combo;
	bool waiting_dbl;
	uint64_t press_ms;
	uint64_t release_ms;
};

static uint64_t mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static void detect_sysfs_base(void)
{
	if (access(GPIO_KEYS_SYSFS_A, R_OK) == 0)
		snprintf(g_sysfs_base, sizeof(g_sysfs_base), "%s", GPIO_KEYS_SYSFS_A);
	else if (access(GPIO_KEYS_SYSFS_B, R_OK) == 0)
		snprintf(g_sysfs_base, sizeof(g_sysfs_base), "%s", GPIO_KEYS_SYSFS_B);
	else
		snprintf(g_sysfs_base, sizeof(g_sysfs_base), "%s", GPIO_KEYS_SYSFS_A);
}

static int sysfs_read_str(const char *base, const char *attr, char *buf, size_t sz)
{
	char path[192];
	int fd, n;

	snprintf(path, sizeof(path), "%s/%s", base, attr);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = (int)read(fd, buf, sz - 1);
	close(fd);
	if (n <= 0)
		return -1;
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		n--;
	buf[n] = '\0';
	return 0;
}

static int sysfs_read_u32(const char *attr, uint32_t *out)
{
	char buf[64];

	if (sysfs_read_str(g_sysfs_base, attr, buf, sizeof(buf)) != 0)
		return -1;
	*out = (uint32_t)strtoul(buf, NULL, 0);
	return 0;
}

static int sysfs_write_u32(const char *attr, uint32_t val)
{
	char path[192], buf[32];
	int fd, len, rc;

	snprintf(path, sizeof(path), "%s/%s", g_sysfs_base, attr);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	len = snprintf(buf, sizeof(buf), "%u\n", val);
	rc = (write(fd, buf, (size_t)len) == len) ? 0 : -1;
	close(fd);
	return rc;
}

static int discover_gpio_keys_evdev(char *path_out, size_t sz, char *name_out, size_t nsz)
{
	char candidate[64] = {0};
	char best_fallback[64] = {0};
	char best_name[128] = {0};

	/* 1. Driver-exported event_dev attribute */
	if (sysfs_read_str(g_sysfs_base, "event_dev", candidate, sizeof(candidate)) == 0 &&
	    candidate[0] == '/' && access(candidate, R_OK) == 0) {
		int fd = open(candidate, O_RDONLY);
		if (fd >= 0) {
			char nm[128] = "gpio_keys";
			ioctl(fd, EVIOCGNAME(sizeof(nm)), nm);
			close(fd);
			snprintf(path_out, sz, "%s", candidate);
			if (name_out && nsz > 0)
				snprintf(name_out, nsz, "%s", nm);
			return 0;
		}
	}

	/* 2. Scan /dev/input/event0..event15 via EVIOCGNAME and EVIOCGBIT */
	for (int idx = 0; idx < 16; idx++) {
		char dev[64];
		char nm[128] = {0};
		unsigned long evbits[NBITS(EV_MAX + 1)] = {0};
		unsigned long keybits[NBITS(KEY_MAX + 1)] = {0};
		int fd;

		snprintf(dev, sizeof(dev), "/dev/input/event%d", idx);
		fd = open(dev, O_RDONLY);
		if (fd < 0)
			continue;

		ioctl(fd, EVIOCGNAME(sizeof(nm)), nm);
		if (strcasestr(nm, "gpio_keys") || strcasestr(nm, "gpio-keys") ||
		    strcasestr(nm, "gpio keys")) {
			close(fd);
			snprintf(path_out, sz, "%s", dev);
			if (name_out && nsz > 0)
				snprintf(name_out, nsz, "%s", nm);
			return 0;
		}

		if (!best_fallback[0] &&
		    ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) >= 0 &&
		    TEST_BIT(EV_KEY, evbits) &&
		    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) >= 0) {
			if (TEST_BIT(KEY_UP, keybits) || TEST_BIT(KEY_DOWN, keybits) ||
			    TEST_BIT(KEY_MENU, keybits) || TEST_BIT(KEY_POWER, keybits)) {
				snprintf(best_fallback, sizeof(best_fallback), "%s", dev);
				snprintf(best_name, sizeof(best_name), "%s", nm[0] ? nm : "unknown");
			}
		}
		close(fd);
	}

	if (best_fallback[0]) {
		snprintf(path_out, sz, "%s", best_fallback);
		if (name_out && nsz > 0)
			snprintf(name_out, nsz, "%s", best_name);
		return 0;
	}

	/* 3. Clean X2000 default fallback (/dev/input/event0) */
	snprintf(path_out, sz, "/dev/input/event0");
	if (name_out && nsz > 0)
		snprintf(name_out, nsz, "unknown");
	return -1;
}

static const char *key_name(uint16_t code)
{
	switch (code) {
	case KEY_UP:         return "KEY_UP";
	case KEY_DOWN:       return "KEY_DOWN";
	case KEY_MENU:       return "KEY_MENU";
	case KEY_POWER:      return "KEY_POWER";
	case KEY_LEFT:       return "KEY_LEFT";
	case KEY_RIGHT:      return "KEY_RIGHT";
	case KEY_ENTER:      return "KEY_ENTER";
	case KEY_OK:         return "KEY_OK";
	case KEY_ESC:        return "KEY_ESC";
	case KEY_BACK:       return "KEY_BACK";
	case KEY_HOME:       return "KEY_HOME";
	case KEY_VOLUMEUP:   return "KEY_VOLUMEUP";
	case KEY_VOLUMEDOWN: return "KEY_VOLUMEDOWN";
	case KEY_CAMERA:     return "KEY_CAMERA";
	case KEY_F1:         return "KEY_F1";
	case KEY_F2:         return "KEY_F2";
	case KEY_F3:         return "KEY_F3";
	case KEY_F4:         return "KEY_F4";
	default:             return "KEY_OTHER";
	}
}

static const char *key_pin(uint16_t code)
{
	switch (code) {
	case KEY_UP:    return "PB28/SW1";
	case KEY_DOWN:  return "PB29/SW3";
	case KEY_MENU:  return "PE25/SW2";
	case KEY_POWER: return "PE31/SW4";
	default:        return "-";
	}
}

static int run_self_test(void)
{
	char evdev[64] = {0}, dev_name[128] = {0}, kstate[128] = {0};
	uint32_t lp = 0, plp = 0, pfo = 0, rp = 0, deb = 0, ppoll = 0, ar = 0, tmp = 0;
	unsigned long keybits[NBITS(KEY_MAX + 1)] = {0};
	int fd, rep[2] = {0, 0};

	printf("=== X2000H Mini-Lite Button & Input Subsystem Self-Test ===\n");

	if (discover_gpio_keys_evdev(evdev, sizeof(evdev), dev_name, sizeof(dev_name)) != 0) {
		printf("[FAIL] No gpio_keys input device discovered under /dev/input/event*\n");
		return 1;
	}
	printf("[PASS] Discovered button device: %s (name='%s')\n", evdev, dev_name);

	fd = open(evdev, O_RDONLY);
	if (fd < 0) {
		perror("[FAIL] open button evdev");
		return 1;
	}
	if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0) {
		perror("[FAIL] EVIOCGBIT(EV_KEY)");
		close(fd);
		return 1;
	}
	printf("[PASS] Supported keys: UP=%lu DOWN=%lu MENU=%lu POWER=%lu\n",
	       TEST_BIT(KEY_UP, keybits), TEST_BIT(KEY_DOWN, keybits),
	       TEST_BIT(KEY_MENU, keybits), TEST_BIT(KEY_POWER, keybits));
	if (!TEST_BIT(KEY_UP, keybits) || !TEST_BIT(KEY_DOWN, keybits) ||
	    !TEST_BIT(KEY_MENU, keybits) || !TEST_BIT(KEY_POWER, keybits)) {
		printf("[FAIL] Missing one or more mandatory X2000 keys (UP/DOWN/MENU/POWER)\n");
		close(fd);
		return 1;
	}

	if (sysfs_read_u32("long_press_ms", &lp) == 0 &&
	    sysfs_read_u32("power_long_press_ms", &plp) == 0 &&
	    sysfs_read_u32("power_force_off_ms", &pfo) == 0 &&
	    sysfs_read_u32("rep_period_ms", &rp) == 0 &&
	    sysfs_read_u32("debounce_ms", &deb) == 0 &&
	    sysfs_read_u32("power_poll_ms", &ppoll) == 0 &&
	    sysfs_read_u32("autorepeat", &ar) == 0 &&
	    sysfs_read_str(g_sysfs_base, "key_state", kstate, sizeof(kstate)) == 0) {
		printf("[PASS] Sysfs (%s): long_press=%ums, power_long_press=%ums, "
		       "power_force_off=%ums, rep_period=%ums, debounce=%ums, power_poll=%ums, autorepeat=%u\n",
		       g_sysfs_base, lp, plp, pfo, rp, deb, ppoll, ar);
		printf("[PASS] Live key_state: %s\n", kstate);

		if (sysfs_write_u32("long_press_ms", 1200) != 0 ||
		    sysfs_read_u32("long_press_ms", &tmp) != 0 || tmp != 1200) {
			printf("[FAIL] Dynamic write to long_press_ms failed\n");
			close(fd);
			return 1;
		}
		if (sysfs_write_u32("power_force_off_ms", 12000) != 0 ||
		    sysfs_read_u32("power_force_off_ms", &tmp) != 0 || tmp != 12000) {
			printf("[FAIL] Dynamic write to power_force_off_ms failed\n");
			sysfs_write_u32("long_press_ms", lp);
			sysfs_write_u32("power_force_off_ms", pfo);
			close(fd);
			return 1;
		}
		sysfs_write_u32("power_force_off_ms", pfo);
		if (ioctl(fd, EVIOCGREP, rep) == 0)
			printf("[PASS] EVIOCGREP synced: REP_DELAY=%d ms, REP_PERIOD=%d ms\n",
			       rep[0], rep[1]);
		sysfs_write_u32("long_press_ms", lp);
	} else {
		printf("[INFO] Extended Mini-Lite sysfs attributes under %s not present (standard gpio-keys)\n",
		       g_sysfs_base);
	}

	close(fd);
	printf("=== ALL BUTTON SELF-TESTS PASSED ===\n");
	return 0;
}

static void print_usage(const char *prog)
{
	printf("Usage: %s [options]\n"
	       "  X2000H Mini-Lite Button Config & Gesture Monitor (PB28/PB29/PE25/PE31)\n\n"
	       "Options:\n"
	       "  -e <dev>          Explicit evdev path (default: auto-discover gpio_keys)\n"
	       "  -l <ms>           Set normal button long_press_ms (default: keep driver 1000 ms)\n"
	       "  -p <ms>           Set power button power_long_press_ms (default: keep 1000 ms)\n"
	       "  -f <ms>           Set forced poweroff power_force_off_ms (default: keep 10000 ms)\n"
	       "  -r <ms>           Set repeat interval rep_period_ms (default: keep 100 ms)\n"
	       "  -d <ms>           Set double-click window in userspace state machine (default: 300 ms)\n"
	       "  -a <0|1>          Enable/disable kernel value=2 autorepeat\n"
	       "  -n <cnt>          Exit after <cnt> raw EV_KEY events\n"
	       "  -t [sec], -T <s>  Timeout in seconds (with numeric arg), OR bare -t for self-test\n"
	       "  --selftest, -S    Run automated evdev & sysfs self-test\n"
	       "  --timeout <sec>   Exit cleanly after <sec> seconds\n"
	       "  -h, --help        Show this help message\n", prog);
}

int main(int argc, char **argv)
{
	struct tracked_key keys[NUM_TRACKED_KEYS] = {
		{ KEY_UP,    "KEY_UP",    "PB28", false, false, false, false, 0, 0 },
		{ KEY_DOWN,  "KEY_DOWN",  "PB29", false, false, false, false, 0, 0 },
		{ KEY_MENU,  "KEY_MENU",  "PE25", false, false, false, false, 0, 0 },
		{ KEY_POWER, "KEY_POWER", "PE31", false, false, false, false, 0, 0 },
	};
	int opt, fd;
	int req_lp = -1, req_plp = -1, req_pfo = -1, req_rp = -1, req_ar = -1;
	uint32_t dbl_ms = DEFAULT_DBLCLK_MS;
	uint32_t orig_lp = 1000, orig_plp = 1000, orig_pfo = 10000, orig_rp = 100, orig_ar = 1;
	uint32_t cur_lp = 1000, cur_plp = 1000, cur_pfo = 10000, cur_rp = 100, cur_ar = 1;
	unsigned long max_ev = 0, ev_cnt = 0;
	unsigned long timeout_sec = 0;
	bool selftest = false, modified = false;
	const char *explicit_evdev = NULL;
	char evdev_path[64] = "/dev/input/event0";
	char evdev_name[128] = "gpio_keys";

	static const struct option long_opts[] = {
		{ "dev",      required_argument, NULL, 'e' },
		{ "timeout",  required_argument, NULL, 'T' },
		{ "selftest", no_argument,       NULL, 'S' },
		{ "help",     no_argument,       NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};

	detect_sysfs_base();

	while ((opt = getopt_long(argc, argv, "e:l:p:f:r:d:a:n:t::T:Sh", long_opts, NULL)) != -1) {
		switch (opt) {
		case 'e': explicit_evdev = optarg; break;
		case 'l': req_lp = atoi(optarg); break;
		case 'p': req_plp = atoi(optarg); break;
		case 'f': req_pfo = atoi(optarg); break;
		case 'r': req_rp = atoi(optarg); break;
		case 'd': dbl_ms = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'a': req_ar = atoi(optarg); break;
		case 'n': max_ev = strtoul(optarg, NULL, 0); break;
		case 'T': timeout_sec = strtoul(optarg, NULL, 0); break;
		case 'S': selftest = true; break;
		case 't':
			if (optarg && isdigit((unsigned char)optarg[0])) {
				timeout_sec = strtoul(optarg, NULL, 0);
			} else if (optind < argc && isdigit((unsigned char)argv[optind][0])) {
				timeout_sec = strtoul(argv[optind++], NULL, 0);
			} else {
				selftest = true;
			}
			break;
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

	if (selftest)
		return run_self_test();

	if (explicit_evdev) {
		snprintf(evdev_path, sizeof(evdev_path), "%s", explicit_evdev);
	} else {
		discover_gpio_keys_evdev(evdev_path, sizeof(evdev_path),
					 evdev_name, sizeof(evdev_name));
	}

	sysfs_read_u32("long_press_ms", &orig_lp);
	sysfs_read_u32("power_long_press_ms", &orig_plp);
	sysfs_read_u32("power_force_off_ms", &orig_pfo);
	sysfs_read_u32("rep_period_ms", &orig_rp);
	sysfs_read_u32("autorepeat", &orig_ar);

	if (req_lp >= 0 && sysfs_write_u32("long_press_ms", (uint32_t)req_lp) == 0)
		modified = true;
	if (req_plp >= 0 && sysfs_write_u32("power_long_press_ms", (uint32_t)req_plp) == 0)
		modified = true;
	if (req_pfo >= 0 && sysfs_write_u32("power_force_off_ms", (uint32_t)req_pfo) == 0)
		modified = true;
	if (req_rp >= 0 && sysfs_write_u32("rep_period_ms", (uint32_t)req_rp) == 0)
		modified = true;
	if (req_ar >= 0 && sysfs_write_u32("autorepeat", req_ar ? 1U : 0U) == 0)
		modified = true;

	sysfs_read_u32("long_press_ms", &cur_lp);
	sysfs_read_u32("power_long_press_ms", &cur_plp);
	sysfs_read_u32("power_force_off_ms", &cur_pfo);
	sysfs_read_u32("rep_period_ms", &cur_rp);
	sysfs_read_u32("autorepeat", &cur_ar);

	fd = open(evdev_path, O_RDONLY);
	if (fd < 0) {
		perror("open button event_dev");
		return 1;
	}
	ioctl(fd, EVIOCGNAME(sizeof(evdev_name)), evdev_name);

	printf("================================================================================\n");
	printf(" X2000H Mini-Lite Button Monitor | Event: %s ('%s') | Sysfs: %s\n",
	       evdev_path, evdev_name, g_sysfs_base);
	printf(" Keys: KEY_UP(PB28) KEY_DOWN(PB29) KEY_MENU(PE25) KEY_POWER(PE31)\n");
	printf(" Kernel Config: long_press=%ums, power_long_press=%ums, power_force_off=%ums, "
	       "rep_period=%ums, autorepeat=%u\n",
	       cur_lp, cur_plp, cur_pfo, cur_rp, cur_ar);
	if (timeout_sec > 0)
		printf(" UI StateMachine: dblclk=%ums | Timeout=%lus | Press Ctrl+C to stop\n",
		       dbl_ms, timeout_sec);
	else
		printf(" UI StateMachine: dblclk=%ums | Press Ctrl+C to stop\n", dbl_ms);
	printf("================================================================================\n");

	uint64_t start_ms = mono_ms();

	while (!g_stop && (max_ev == 0 || ev_cnt < max_ev)) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		uint64_t now = mono_ms();
		int i, rc, poll_ms = 100;

		if (timeout_sec > 0) {
			uint64_t elapsed = now - start_ms;
			uint64_t limit = (uint64_t)timeout_sec * 1000ULL;
			if (elapsed >= limit) {
				printf("Timeout (%lus) reached; captured %lu EV_KEY event(s).\n",
				       timeout_sec, ev_cnt);
				break;
			}
			if (limit - elapsed < (uint64_t)poll_ms)
				poll_ms = (int)(limit - elapsed);
		}

		for (i = 0; i < NUM_TRACKED_KEYS; i++) {
			if (keys[i].waiting_dbl && now - keys[i].release_ms >= dbl_ms) {
				keys[i].waiting_dbl = false;
				printf("  -> [UI ] SINGLE_CLICK : %s (%u, %s)\n",
				       keys[i].name, keys[i].code, keys[i].pin);
			}
		}

		rc = poll(&pfd, 1, poll_ms);
		if (rc > 0 && (pfd.revents & POLLIN)) {
			struct input_event ev;

			if (read(fd, &ev, sizeof(ev)) != (ssize_t)sizeof(ev))
				continue;
			if (ev.type != EV_KEY)
				continue;

			now = mono_ms();
			ev_cnt++;
			printf("[RAW] t=%ld.%06ld  %-10s (%3u, %-8s)  value=%d (%s)\n",
			       (long)ev.time.tv_sec, (long)ev.time.tv_usec,
			       key_name(ev.code), ev.code, key_pin(ev.code), ev.value,
			       ev.value == 1 ? "PRESS" :
			       (ev.value == 2 ? "LONG/REPEAT" : "RELEASE"));

			for (i = 0; i < NUM_TRACKED_KEYS; i++) {
				int j, pressed_cnt = 0;

				if (keys[i].code != ev.code)
					continue;
				if (ev.value == 1) {
					keys[i].pressed = true;
					keys[i].long_fired = false;
					keys[i].press_ms = now;
					for (j = 0; j < NUM_TRACKED_KEYS; j++)
						if (keys[j].pressed)
							pressed_cnt++;
					if (pressed_cnt >= 2) {
						char combo[128] = "";

						for (j = 0; j < NUM_TRACKED_KEYS; j++) {
							if (keys[j].pressed) {
								keys[j].in_combo = true;
								keys[j].waiting_dbl = false;
								if (combo[0])
									strcat(combo, " + ");
								strcat(combo, keys[j].name);
							}
						}
						printf("  -> [UI ] COMBO_ACTIVE : %s\n", combo);
					}
				} else if (ev.value == 2) {
					if (!keys[i].in_combo) {
						if (!keys[i].long_fired) {
							keys[i].long_fired = true;
							keys[i].waiting_dbl = false;
							printf("  -> [UI ] LONG_PRESS   : %s (held %llu ms)\n",
							       keys[i].name,
							       (unsigned long long)(now - keys[i].press_ms));
						} else {
							printf("  -> [UI ] REPEAT_HOLD  : %s (held %llu ms)\n",
							       keys[i].name,
							       (unsigned long long)(now - keys[i].press_ms));
						}
					}
				} else if (ev.value == 0) {
					uint64_t held = now - keys[i].press_ms;
					uint32_t thr = (ev.code == KEY_POWER) ? cur_plp : cur_lp;

					keys[i].pressed = false;
					if (keys[i].in_combo) {
						keys[i].in_combo = false;
					} else if (!keys[i].long_fired && thr > 0 && held >= thr) {
						printf("  -> [UI ] LONG_PRESS   : %s (held %llu ms)\n",
						       keys[i].name, (unsigned long long)held);
					} else if (!keys[i].long_fired) {
						if (keys[i].waiting_dbl &&
						    now - keys[i].release_ms < dbl_ms) {
							keys[i].waiting_dbl = false;
							printf("  -> [UI ] DOUBLE_CLICK : %s (%u)\n",
							       keys[i].name, keys[i].code);
						} else {
							keys[i].waiting_dbl = true;
							keys[i].release_ms = now;
						}
					}
					keys[i].long_fired = false;
				}
			}
		}
	}

	if (modified) {
		sysfs_write_u32("long_press_ms", orig_lp);
		sysfs_write_u32("power_long_press_ms", orig_plp);
		sysfs_write_u32("power_force_off_ms", orig_pfo);
		sysfs_write_u32("rep_period_ms", orig_rp);
		sysfs_write_u32("autorepeat", orig_ar);
		printf("\nRestored original gpio_keys sysfs parameters.\n");
	}
	close(fd);
	return 0;
}
