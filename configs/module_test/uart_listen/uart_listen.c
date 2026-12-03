// SPDX-License-Identifier: GPL-2.0
/*
 * uart_listen.c -- Ingenic X2000H Mini-Lite Serial HEX/ASCII Listener, TX Tester & Passthrough
 *
 * X2000H UART mapping (A-PCB-MB-TSIN01):
 *   - /dev/ttyS3  : UART3 debug console (PC25/PC26, 115200 8N1)
 *   - /dev/ttyS2  : UART2 IR core FPGA  (PD30/PD31) [-F / --fpga / --ir]
 *   - /dev/ttyS9  : UART9 LRF module    (PB30/PB31) [-L / --lrf]
 *   - /dev/ttyGS0 : USB CDC-ACM gadget  (S85USB)
 *
 * Features:
 *   - Listen on /dev/ttyS2, /dev/ttyS9, /dev/ttyGS0, or any tty in 8N1 raw binary mode
 *   - Burst frame grouping with uppercase HEX + optional ASCII column (-a)
 *   - Full-duplex passthrough (-p <tty>, -F -> /dev/ttyS2, -L -> /dev/ttyS9)
 *   - One-shot raw HEX TX (-s "FF AA 11") and ASCII TX test (-t "HELLO\r\n")
 *   - Clean SIGINT/SIGTERM handling restoring original termios (tcsetattr) before exit
 */

#define _GNU_SOURCE
#include <ctype.h>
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
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_LISTEN_DEV	"/dev/ttyS2"
#define DEFAULT_IR_DEV		"/dev/ttyS2"
#define DEFAULT_LRF_DEV		"/dev/ttyS9"
#define DEFAULT_USB_DEV		"/dev/ttyGS0"
#define DEFAULT_BAUD		115200U
#define DEFAULT_GAP_MS		10
#define MAX_FRAME_BYTES		4096
#define PID_FILE_PATH		"/tmp/run/uart_listen.pid"
#define USB_SWITCH_LOCK		"/tmp/run/usb_switching"
#define USB_GADGET_DIR		"/sys/kernel/config/usb_gadget"

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_release_usb = 0;

struct serial_port {
	int fd;
	struct termios orig_tio;
	bool tio_saved;
};

static void on_signal(int sig)
{
	if (sig == SIGUSR1) {
		g_release_usb = 1;
		return;
	}
	g_stop = 1;
}

static void install_signal_handlers(void)
{
	struct sigaction sa;

	signal(SIGTTIN, SIG_IGN);
	signal(SIGTTOU, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0; /* Do not set SA_RESTART so poll()/read() wake immediately */
	sigaction(SIGINT,  &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGUSR1, &sa, NULL);
}

static bool is_usb_serial_ready(const char *dev_path)
{
	if (strncmp(dev_path, "/dev/ttyGS", 10) != 0)
		return true;
	if (access(USB_SWITCH_LOCK, F_OK) == 0)
		return false;
	if (access(dev_path, F_OK) != 0)
		return false;

	DIR *dir = opendir(USB_GADGET_DIR);
	if (!dir)
		return true;

	bool bound = false;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		char udc_path[320], buf[64];
		snprintf(udc_path, sizeof(udc_path), "%s/%s/UDC", USB_GADGET_DIR, de->d_name);
		int fd = open(udc_path, O_RDONLY | O_CLOEXEC);
		if (fd >= 0) {
			ssize_t n = read(fd, buf, sizeof(buf) - 1);
			close(fd);
			if (n > 0) {
				buf[n] = '\0';
				for (ssize_t i = 0; i < n; i++) {
					if (!isspace((unsigned char)buf[i])) {
						bound = true;
						break;
					}
				}
			}
		}
		if (bound)
			break;
	}
	closedir(dir);
	return bound;
}

static speed_t baud_to_speed(unsigned int baud)
{
	switch (baud) {
	case 9600:    return B9600;
	case 19200:   return B19200;
	case 38400:   return B38400;
	case 57600:   return B57600;
	case 115200:  return B115200;
	case 230400:  return B230400;
	case 460800:  return B460800;
	case 500000:  return B500000;
	case 576000:  return B576000;
	case 921600:  return B921600;
	case 1000000: return B1000000;
	case 1152000: return B1152000;
	case 1500000: return B1500000;
	case 2000000: return B2000000;
#ifdef B3000000
	case 3000000: return B3000000;
#endif
#ifdef B4000000
	case 4000000: return B4000000;
#endif
	default:      return B0;
	}
}

static void close_raw_serial(struct serial_port *port)
{
	if (!port || port->fd < 0)
		return;
	if (port->tio_saved) {
		(void)tcsetattr(port->fd, TCSANOW, &port->orig_tio);
		port->tio_saved = false;
	}
	close(port->fd);
	port->fd = -1;
}

static int open_raw_serial(const char *path, unsigned int baud, struct serial_port *port)
{
	struct termios tio;
	speed_t spd = baud_to_speed(baud);
	int fd;

	port->fd = -1;
	port->tio_saved = false;

	if (spd == B0) {
		fprintf(stderr, "[uart_listen] ERROR: unsupported baud rate %u\n", baud);
		return -EINVAL;
	}

	fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return -errno;

	memset(&tio, 0, sizeof(tio));
	if (tcgetattr(fd, &tio) != 0) {
		int err = errno;
		close(fd);
		return -err;
	}
	port->orig_tio = tio;
	port->tio_saved = true;

	cfmakeraw(&tio);
	tio.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP |
			 INLCR | IGNCR | ICRNL | IXON | IXOFF | IXANY);
	tio.c_oflag &= ~OPOST;
	tio.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
	tio.c_cflag &= ~(CSIZE | PARENB | CSTOPB | CRTSCTS);
	tio.c_cflag |= (CS8 | CREAD | CLOCAL);
	tio.c_cc[VMIN]  = 0;
	tio.c_cc[VTIME] = 0;

	cfsetispeed(&tio, spd);
	cfsetospeed(&tio, spd);

	if (tcsetattr(fd, TCSANOW, &tio) != 0) {
		int err = errno;
		close(fd);
		port->tio_saved = false;
		return -err;
	}

	tcflush(fd, TCIOFLUSH);
	port->fd = fd;
	return 0;
}

static int write_all_nonblock(int fd, const uint8_t *buf, size_t len, int timeout_ms)
{
	size_t off = 0;

	while (off < len && !g_stop) {
		ssize_t n = write(fd, buf + off, len - off);
		if (n > 0) {
			off += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			struct pollfd pfd = { .fd = fd, .events = POLLOUT };
			int prc = poll(&pfd, 1, timeout_ms);
			if (prc <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
				return -EIO;
			continue;
		}
		return -errno;
	}
	return (off == len) ? 0 : -EINTR;
}

static void print_hex_frame(const char *tag, const uint8_t *buf, size_t len, bool show_ascii)
{
	size_t i;

	if (len == 0)
		return;

	printf("[uart_listen] %s (%zuB): ", tag, len);
	for (i = 0; i < len; i++)
		printf("%02X%s", buf[i], (i + 1 < len) ? " " : "");
	if (show_ascii) {
		printf("  |");
		for (i = 0; i < len; i++)
			putchar((buf[i] >= 0x20 && buf[i] <= 0x7E) ? (char)buf[i] : '.');
		putchar('|');
	}
	putchar('\n');
	fflush(stdout);
}

static int parse_hex_string(const char *hex_str, uint8_t *out, size_t max_len)
{
	size_t count = 0;
	const char *p = hex_str;

	while (*p) {
		while (*p && (isspace((unsigned char)*p) || *p == ',' || *p == ':' || *p == '-'))
			p++;
		if (!*p)
			break;
		if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
			p += 2;
		if (!isxdigit((unsigned char)p[0]))
			return -EINVAL;

		char byte_str[3] = { p[0], '\0', '\0' };
		p++;
		if (isxdigit((unsigned char)p[0])) {
			byte_str[1] = p[0];
			p++;
		}
		if (count >= max_len)
			return -ENOSPC;
		out[count++] = (uint8_t)strtoul(byte_str, NULL, 16);
	}
	return (int)count;
}

static void write_pid_file(void)
{
	FILE *fp;

	mkdir("/tmp/run", 0755);
	fp = fopen(PID_FILE_PATH, "w");
	if (fp) {
		fprintf(fp, "%d\n", (int)getpid());
		fclose(fp);
	}
}

static void remove_pid_file(void)
{
	FILE *fp = fopen(PID_FILE_PATH, "r");
	if (fp) {
		int pid = 0;
		if (fscanf(fp, "%d", &pid) == 1 && pid == (int)getpid()) {
			fclose(fp);
			unlink(PID_FILE_PATH);
			return;
		}
		fclose(fp);
	}
}

static int kill_running_instance(void)
{
	FILE *fp = fopen(PID_FILE_PATH, "r");
	int pid = 0;

	if (!fp) {
		printf("[uart_listen] no active pidfile (%s)\n", PID_FILE_PATH);
		return 0;
	}
	if (fscanf(fp, "%d", &pid) != 1 || pid <= 1) {
		fclose(fp);
		unlink(PID_FILE_PATH);
		return 1;
	}
	fclose(fp);

	if (kill((pid_t)pid, SIGTERM) != 0) {
		if (errno == ESRCH) {
			unlink(PID_FILE_PATH);
			printf("[uart_listen] cleaned stale pidfile (PID %d)\n", pid);
			return 0;
		}
		perror("[uart_listen] kill");
		return 1;
	}

	for (int i = 0; i < 20; i++) {
		usleep(50000);
		if (kill((pid_t)pid, 0) != 0 && errno == ESRCH) {
			unlink(PID_FILE_PATH);
			printf("[uart_listen] stopped PID %d\n", pid);
			return 0;
		}
		char stat_path[64], sbuf[128];
		snprintf(stat_path, sizeof(stat_path), "/proc/%d/stat", pid);
		int sfd = open(stat_path, O_RDONLY | O_CLOEXEC);
		if (sfd >= 0) {
			ssize_t sn = read(sfd, sbuf, sizeof(sbuf) - 1);
			close(sfd);
			if (sn > 0) {
				sbuf[sn] = '\0';
				char *rp = strrchr(sbuf, ')');
				if (rp && rp[1] == ' ' && rp[2] == 'Z') {
					unlink(PID_FILE_PATH);
					printf("[uart_listen] stopped PID %d\n", pid);
					return 0;
				}
			}
		}
	}
	kill((pid_t)pid, SIGKILL);
	unlink(PID_FILE_PATH);
	printf("[uart_listen] force-stopped PID %d\n", pid);
	return 0;
}

static void usage(const char *prog)
{
	printf("Usage: %s [OPTIONS]\n"
	       "\n"
	       "X2000H Mini-Lite UART HEX/ASCII Listener, TX Tester & Passthrough\n"
	       "  IR Core FPGA : %s (UART2, PD30/31)\n"
	       "  LRF Module   : %s (UART9, PB30/31)\n"
	       "  USB CDC-ACM  : %s\n"
	       "\n"
	       "Options:\n"
	       "  -d, --dev <tty>          Listen serial device (default: %s; %s when -F/-L/-p used)\n"
	       "  -b, --baud <rate>        Listen baud rate (default: %u)\n"
	       "  -p, --passthrough <tty>  Bidirectional raw passthrough UART (e.g. %s or %s)\n"
	       "  -F, --fpga, --ir         Bridge %s <-> %s (UART2 IR core)\n"
	       "  -L, --lrf                Bridge %s <-> %s (UART9 LRF)\n"
	       "  -B, --peer-baud <rate>   Passthrough UART baud rate (default: same as -b)\n"
	       "  -g, --gap-ms <ms>        Inter-byte frame grouping gap in ms (default: %d)\n"
	       "  -n, --count <frames>     Stop cleanly after receiving <frames> frames\n"
	       "  -a, --ascii              Append printable ASCII column beside HEX output\n"
	       "  -q, --quiet              Suppress HEX frame printing during passthrough\n"
	       "  -s, --send <hex>         Send raw HEX string once to -d device and exit\n"
	       "  -t, --tx-test [text]     Send ASCII TX test string (or default probe) and exit\n"
	       "  -K, --kill               Stop running background uart_listen instance\n"
	       "  -h, --help               Show this help message\n"
	       "\n"
	       "Examples:\n"
	       "  %s -d /dev/ttyS2 -b 115200 -a            # Listen on UART2 (IR core)\n"
	       "  %s -d /dev/ttyS9 -b 115200 -a            # Listen on UART9 (LRF)\n"
	       "  %s -F &                                  # Bridge /dev/ttyGS0 <-> /dev/ttyS2\n"
	       "  %s -d /dev/ttyS2 -s \"FF AA 11\"           # One-shot HEX TX on UART2\n",
	       prog, DEFAULT_IR_DEV, DEFAULT_LRF_DEV, DEFAULT_USB_DEV,
	       DEFAULT_LISTEN_DEV, DEFAULT_USB_DEV, DEFAULT_BAUD,
	       DEFAULT_IR_DEV, DEFAULT_LRF_DEV,
	       DEFAULT_USB_DEV, DEFAULT_IR_DEV,
	       DEFAULT_USB_DEV, DEFAULT_LRF_DEV,
	       DEFAULT_GAP_MS, prog, prog, prog, prog);
}

struct rx_accumulator {
	uint8_t buf[MAX_FRAME_BYTES];
	size_t len;
	uint64_t last_rx_ms;
};

static uint64_t mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static void flush_rx_acc(struct rx_accumulator *acc, const char *tag,
			 bool quiet, bool show_ascii, unsigned long *frame_cnt)
{
	if (acc->len == 0)
		return;
	if (!quiet)
		print_hex_frame(tag, acc->buf, acc->len, show_ascii);
	acc->len = 0;
	if (frame_cnt)
		(*frame_cnt)++;
}

int main(int argc, char **argv)
{
	const char *main_dev = NULL;
	const char *peer_dev = NULL;
	const char *send_hex = NULL;
	const char *tx_ascii = NULL;
	unsigned int main_baud = DEFAULT_BAUD;
	unsigned int peer_baud = 0;
	unsigned long max_frames = 0, frame_cnt = 0;
	int gap_ms = DEFAULT_GAP_MS;
	bool show_ascii = false;
	bool quiet = false;

	static const struct option long_opts[] = {
		{ "dev",         required_argument, NULL, 'd' },
		{ "baud",        required_argument, NULL, 'b' },
		{ "passthrough", required_argument, NULL, 'p' },
		{ "fpga",        no_argument,       NULL, 'F' },
		{ "ir",          no_argument,       NULL, 'F' },
		{ "lrf",         no_argument,       NULL, 'L' },
		{ "fpga-baud",   required_argument, NULL, 'B' },
		{ "peer-baud",   required_argument, NULL, 'B' },
		{ "gap-ms",      required_argument, NULL, 'g' },
		{ "count",       required_argument, NULL, 'n' },
		{ "ascii",       no_argument,       NULL, 'a' },
		{ "quiet",       no_argument,       NULL, 'q' },
		{ "send",        required_argument, NULL, 's' },
		{ "tx-test",     optional_argument, NULL, 't' },
		{ "kill",        no_argument,       NULL, 'K' },
		{ "help",        no_argument,       NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};

	int opt;
	while ((opt = getopt_long(argc, argv, "d:b:p:FLB:g:n:aqs:t::Kh", long_opts, NULL)) != -1) {
		switch (opt) {
		case 'd': main_dev = optarg; break;
		case 'b': main_baud = (unsigned int)strtoul(optarg, NULL, 10); break;
		case 'p': peer_dev = optarg; break;
		case 'F': peer_dev = DEFAULT_IR_DEV; break;
		case 'L': peer_dev = DEFAULT_LRF_DEV; break;
		case 'B': peer_baud = (unsigned int)strtoul(optarg, NULL, 10); break;
		case 'g':
			gap_ms = atoi(optarg);
			if (gap_ms < 0) gap_ms = 0;
			if (gap_ms > 1000) gap_ms = 1000;
			break;
		case 'n': max_frames = strtoul(optarg, NULL, 0); break;
		case 'a': show_ascii = true; break;
		case 'q': quiet = true; break;
		case 's': send_hex = optarg; break;
		case 't':
			if (optarg && optarg[0])
				tx_ascii = optarg;
			else if (optind < argc && argv[optind][0] != '-')
				tx_ascii = argv[optind++];
			else
				tx_ascii = "X2000_UART_TX_TEST\r\n";
			break;
		case 'K':
			return kill_running_instance();
		case 'h':
			usage(argv[0]);
			return 0;
		default:
			usage(argv[0]);
			return 1;
		}
	}

	if (!main_dev)
		main_dev = peer_dev ? DEFAULT_USB_DEV : DEFAULT_LISTEN_DEV;
	if (peer_baud == 0)
		peer_baud = main_baud;

	install_signal_handlers();
	setvbuf(stdout, NULL, _IONBF, 0);

	/* One-shot raw HEX or ASCII TX test */
	if (send_hex || tx_ascii) {
		uint8_t tx_buf[MAX_FRAME_BYTES];
		int tx_len = 0;
		struct serial_port tx_port = { .fd = -1, .tio_saved = false };
		int rc;

		if (send_hex) {
			tx_len = parse_hex_string(send_hex, tx_buf, sizeof(tx_buf));
			if (tx_len <= 0) {
				fprintf(stderr, "[uart_listen] ERROR: invalid HEX string '%s'\n", send_hex);
				return 1;
			}
		} else {
			size_t slen = strlen(tx_ascii);
			if (slen == 0 || slen > sizeof(tx_buf)) {
				fprintf(stderr, "[uart_listen] ERROR: invalid TX test string length\n");
				return 1;
			}
			memcpy(tx_buf, tx_ascii, slen);
			tx_len = (int)slen;
		}

		rc = open_raw_serial(main_dev, main_baud, &tx_port);
		if (rc != 0) {
			fprintf(stderr, "[uart_listen] ERROR: open %s failed: %s\n",
				main_dev, strerror(-rc));
			return 1;
		}
		rc = write_all_nonblock(tx_port.fd, tx_buf, (size_t)tx_len, 1000);
		(void)tcdrain(tx_port.fd);
		close_raw_serial(&tx_port);
		if (rc != 0) {
			fprintf(stderr, "[uart_listen] ERROR: write %s failed: %s\n",
				main_dev, strerror(-rc));
			return 1;
		}
		if (!quiet)
			print_hex_frame("TX", tx_buf, (size_t)tx_len, show_ascii || (tx_ascii != NULL));
		return 0;
	}

	struct serial_port peer_port = { .fd = -1, .tio_saved = false };
	if (peer_dev) {
		int rc = open_raw_serial(peer_dev, peer_baud, &peer_port);
		if (rc != 0) {
			fprintf(stderr, "[uart_listen] ERROR: open peer UART %s (%u) failed: %s\n",
				peer_dev, peer_baud, strerror(-rc));
			return 1;
		}
	}

	write_pid_file();

	struct serial_port main_port = { .fd = -1, .tio_saved = false };
	bool wait_logged = false;
	struct rx_accumulator main_acc = { .len = 0, .last_rx_ms = 0 };
	struct rx_accumulator peer_acc = { .len = 0, .last_rx_ms = 0 };
	const char *rx_tag = peer_dev ? "HOST -> UART" : "RX";
	const char *peer_tag = "UART -> HOST";

	while (!g_stop && (max_frames == 0 || frame_cnt < max_frames)) {
		if (g_release_usb) {
			g_release_usb = 0;
			if (main_port.fd >= 0) {
				flush_rx_acc(&main_acc, rx_tag, quiet, show_ascii, &frame_cnt);
				close_raw_serial(&main_port);
			}
		}

		if (main_port.fd < 0) {
			if (is_usb_serial_ready(main_dev))
				(void)open_raw_serial(main_dev, main_baud, &main_port);
			if (main_port.fd < 0) {
				if (!wait_logged) {
					printf("[uart_listen] waiting for %s (%u 8N1) ...\n",
					       main_dev, main_baud);
					wait_logged = true;
				}
				if (peer_port.fd >= 0) {
					struct pollfd p = { .fd = peer_port.fd, .events = POLLIN };
					if (poll(&p, 1, 200) > 0 && (p.revents & POLLIN)) {
						uint8_t tmp[512];
						ssize_t n = read(peer_port.fd, tmp, sizeof(tmp));
						if (n > 0 && !quiet)
							print_hex_frame("UART (peer detached)",
									tmp, (size_t)n, show_ascii);
					}
				} else {
					usleep(200000);
				}
				continue;
			}
			wait_logged = false;
			if (peer_dev) {
				printf("[uart_listen] passthrough active: %s (%u) <-> %s (%u) [8N1 raw]\n",
				       main_dev, main_baud, peer_dev, peer_baud);
			} else {
				printf("[uart_listen] listening on %s (%u 8N1 raw)\n",
				       main_dev, main_baud);
			}
		}

		int timeout_ms = -1;
		uint64_t now = mono_ms();
		if (main_acc.len > 0) {
			int rem = gap_ms - (int)(now - main_acc.last_rx_ms);
			timeout_ms = (rem > 0) ? rem : 0;
		}
		if (peer_acc.len > 0) {
			int rem = gap_ms - (int)(now - peer_acc.last_rx_ms);
			if (rem < 0)
				rem = 0;
			if (timeout_ms < 0 || rem < timeout_ms)
				timeout_ms = rem;
		}

		struct pollfd pfds[2];
		nfds_t nfds = 1;
		pfds[0].fd = main_port.fd;
		pfds[0].events = POLLIN;
		pfds[0].revents = 0;

		if (peer_port.fd >= 0) {
			pfds[1].fd = peer_port.fd;
			pfds[1].events = POLLIN;
			pfds[1].revents = 0;
			nfds = 2;
		}

		int prc = poll(pfds, nfds, timeout_ms);
		if (prc < 0) {
			if (errno == EINTR) {
				if (g_release_usb && main_port.fd >= 0) {
					g_release_usb = 0;
					flush_rx_acc(&main_acc, rx_tag, quiet, show_ascii, &frame_cnt);
					close_raw_serial(&main_port);
				}
				continue;
			}
			perror("[uart_listen] poll");
			break;
		}

		now = mono_ms();

		if (pfds[0].revents & POLLIN) {
			uint8_t chunk[512];
			for (;;) {
				ssize_t n = read(main_port.fd, chunk, sizeof(chunk));
				if (n > 0) {
					if (peer_port.fd >= 0)
						(void)write_all_nonblock(peer_port.fd, chunk, (size_t)n, 500);

					if (gap_ms == 0) {
						if (!quiet)
							print_hex_frame(rx_tag, chunk, (size_t)n, show_ascii);
						frame_cnt++;
					} else {
						size_t off = 0;
						while (off < (size_t)n) {
							size_t space = sizeof(main_acc.buf) - main_acc.len;
							size_t copy = ((size_t)n - off < space) ? ((size_t)n - off) : space;
							memcpy(main_acc.buf + main_acc.len, chunk + off, copy);
							main_acc.len += copy;
							main_acc.last_rx_ms = now;
							off += copy;
							if (main_acc.len == sizeof(main_acc.buf))
								flush_rx_acc(&main_acc, rx_tag, quiet, show_ascii, &frame_cnt);
						}
					}
					continue;
				}
				break;
			}
		}

		if (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
			flush_rx_acc(&main_acc, rx_tag, quiet, show_ascii, &frame_cnt);
			close_raw_serial(&main_port);
			usleep(100000);
		}

		if (peer_port.fd >= 0 && (pfds[1].revents & POLLIN)) {
			uint8_t chunk[512];
			for (;;) {
				ssize_t n = read(peer_port.fd, chunk, sizeof(chunk));
				if (n > 0) {
					if (main_port.fd >= 0)
						(void)write_all_nonblock(main_port.fd, chunk, (size_t)n, 500);

					if (gap_ms == 0) {
						if (!quiet)
							print_hex_frame(peer_tag, chunk, (size_t)n, show_ascii);
						frame_cnt++;
					} else {
						size_t off = 0;
						while (off < (size_t)n) {
							size_t space = sizeof(peer_acc.buf) - peer_acc.len;
							size_t copy = ((size_t)n - off < space) ? ((size_t)n - off) : space;
							memcpy(peer_acc.buf + peer_acc.len, chunk + off, copy);
							peer_acc.len += copy;
							peer_acc.last_rx_ms = now;
							off += copy;
							if (peer_acc.len == sizeof(peer_acc.buf))
								flush_rx_acc(&peer_acc, peer_tag, quiet, show_ascii, &frame_cnt);
						}
					}
					continue;
				}
				break;
			}
		}

		now = mono_ms();
		if (main_acc.len > 0 && (int)(now - main_acc.last_rx_ms) >= gap_ms)
			flush_rx_acc(&main_acc, rx_tag, quiet, show_ascii, &frame_cnt);
		if (peer_acc.len > 0 && (int)(now - peer_acc.last_rx_ms) >= gap_ms)
			flush_rx_acc(&peer_acc, peer_tag, quiet, show_ascii, &frame_cnt);
	}

	flush_rx_acc(&main_acc, rx_tag, quiet, show_ascii, &frame_cnt);
	flush_rx_acc(&peer_acc, peer_tag, quiet, show_ascii, &frame_cnt);

	close_raw_serial(&main_port);
	close_raw_serial(&peer_port);
	remove_pid_file();
	printf("[uart_listen] stopped (termios restored)\n");
	return 0;
}
