// SPDX-License-Identifier: GPL-2.0
/*
 * rtc_test.c -- Ingenic X2000H Mini-Lite RTC Manager, Universal Auto-Sync & Self-Test
 *
 * Supports all three X2000H RTC interfaces seamlessly:
 *   1. /sys/devices/platform/hisi_rtc/ compatibility sysfs (exported by rtc-ingenic.c)
 *   2. /dev/rtc0 character device (RTC_RD_TIME / RTC_SET_TIME ioctls)
 *   3. /sys/class/rtc/rtc0/ standard Linux RTC class attributes
 *
 * Also provides zero-config automatic UTC synchronization across:
 *   - USB RNDIS Host PCs (SNTP UDP/123, Windows SMB2 SystemTime TCP/445, HTTP Date)
 *   - WiFi STA / WAN Networks (Global SNTP pools + HTTP Date fallback)
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/rtc.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define HISI_RTC_DIR		"/sys/devices/platform/hisi_rtc"
#define RTC0_DEV_PATH		"/dev/rtc0"
#define RTC0_CLASS_DIR		"/sys/class/rtc/rtc0"
#define ETC_TZ_PATH		"/etc/TZ"
#define NTP_UNIX_OFFSET		2208988800ULL
#define SMB2_UNIX_OFFSET	11644473600ULL
#define MIN_VALID_EPOCH		1767225600LL	/* 2026-01-01T00:00:00Z */
#define MAX_VALID_EPOCH		2147483600LL	/* 2038-01-19 (32-bit time_t safe) */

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
	sa.sa_flags = 0;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
}

static int read_sysfs_file(const char *dir, const char *attr, char *buf, size_t sz)
{
	char path[192];
	int fd;
	ssize_t n;

	snprintf(path, sizeof(path), "%s/%s", dir, attr);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sz - 1);
	close(fd);
	if (n <= 0)
		return -1;
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		n--;
	buf[n] = '\0';
	return 0;
}

static int rtc_read_str(const char *attr, char *buf, size_t sz)
{
	return read_sysfs_file(HISI_RTC_DIR, attr, buf, sz);
}

static int rtc_write_str(const char *attr, const char *val)
{
	char path[192], out[96];
	int fd, len, rc;

	snprintf(path, sizeof(path), "%s/%s", HISI_RTC_DIR, attr);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -errno;
	len = snprintf(out, sizeof(out), "%s\n", val);
	rc = (write(fd, out, (size_t)len) == len) ? 0 : -errno;
	close(fd);
	return rc;
}

static long long rtc_read_ll(const char *attr, long long def_val)
{
	char buf[64];

	if (rtc_read_str(attr, buf, sizeof(buf)) != 0)
		return def_val;
	return strtoll(buf, NULL, 10);
}

static bool has_hisi_rtc_sysfs(void)
{
	return access(HISI_RTC_DIR "/epoch_sec", R_OK) == 0;
}

/* --- /dev/rtc0 ioctl helpers (RTC_RD_TIME / RTC_SET_TIME) --- */

static int dev_rtc_read_time(struct rtc_time *rt, int64_t *epoch_out)
{
	int fd = open(RTC0_DEV_PATH, O_RDONLY);
	struct tm tmv;

	if (fd < 0)
		return -errno;
	memset(rt, 0, sizeof(*rt));
	if (ioctl(fd, RTC_RD_TIME, rt) < 0) {
		int err = errno;
		close(fd);
		return -err;
	}
	close(fd);

	if (epoch_out) {
		memset(&tmv, 0, sizeof(tmv));
		tmv.tm_sec  = rt->tm_sec;
		tmv.tm_min  = rt->tm_min;
		tmv.tm_hour = rt->tm_hour;
		tmv.tm_mday = rt->tm_mday;
		tmv.tm_mon  = rt->tm_mon;
		tmv.tm_year = rt->tm_year;
		*epoch_out = (int64_t)timegm(&tmv);
	}
	return 0;
}

static int dev_rtc_set_epoch(int64_t epoch_sec)
{
	time_t t = (time_t)epoch_sec;
	struct tm tmv;
	struct rtc_time rt;
	struct timeval tv;
	int fd, rc;

	gmtime_r(&t, &tmv);
	memset(&rt, 0, sizeof(rt));
	rt.tm_sec  = tmv.tm_sec;
	rt.tm_min  = tmv.tm_min;
	rt.tm_hour = tmv.tm_hour;
	rt.tm_mday = tmv.tm_mday;
	rt.tm_mon  = tmv.tm_mon;
	rt.tm_year = tmv.tm_year;
	rt.tm_wday = tmv.tm_wday;
	rt.tm_yday = tmv.tm_yday;

	fd = open(RTC0_DEV_PATH, O_RDWR);
	if (fd < 0)
		return -errno;
	rc = (ioctl(fd, RTC_SET_TIME, &rt) == 0) ? 0 : -errno;
	close(fd);

	if (rc == 0) {
		tv.tv_sec = t;
		tv.tv_usec = 0;
		(void)settimeofday(&tv, NULL);
	}
	return rc;
}

static void apply_process_tz(const char *tz_str)
{
	if (!tz_str || !tz_str[0])
		return;
	if (setenv("TZ", tz_str, 1) == 0)
		tzset();
}

static int read_etc_tz(char *buf, size_t sz)
{
	int fd;
	ssize_t n;

	if (!buf || sz < 2)
		return -1;
	fd = open(ETC_TZ_PATH, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sz - 1);
	close(fd);
	if (n <= 0)
		return -1;
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
			 buf[n - 1] == ' '  || buf[n - 1] == '\t'))
		n--;
	buf[n] = '\0';
	return (n > 0) ? 0 : -1;
}

static void init_process_tz(void)
{
	char tz[64];

	/*
	 * On glibc 2.28 (unlike uClibc/musl), tzset() reads getenv("TZ") or
	 * /etc/localtime rather than /etc/TZ. Sync process TZ from /etc/TZ
	 * and live hisi_rtc/posix_tz so localtime_r() matches immediately.
	 */
	if (read_etc_tz(tz, sizeof(tz)) == 0)
		apply_process_tz(tz);
	if (has_hisi_rtc_sysfs() &&
	    rtc_read_str("posix_tz", tz, sizeof(tz)) == 0 && tz[0])
		apply_process_tz(tz);
}

static void sync_etc_tz(void)
{
	char tz[64];
	char out[72];
	int fd, len;

	if (rtc_read_str("posix_tz", tz, sizeof(tz)) != 0 || !tz[0])
		return;
	fd = open(ETC_TZ_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		len = snprintf(out, sizeof(out), "%s\n", tz);
		if (len > 0 && (size_t)len < sizeof(out)) {
			ssize_t wr = write(fd, out, (size_t)len);
			(void)wr;
		}
		close(fd);
	}
	apply_process_tz(tz);
}

/* --- 1. SNTP Client (UDP/123, RFC 5905) --- */
static int query_sntp_host(const char *host, int timeout_ms, int64_t *out_sec)
{
	struct addrinfo hints, *res = NULL, *rp;
	uint8_t pkt[48];
	int sock = -1, rc = -1;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	if (getaddrinfo(host, "123", &hints, &res) != 0 || !res)
		return -1;

	for (rp = res; rp != NULL; rp = rp->ai_next) {
		struct pollfd pfd;
		ssize_t n;

		sock = socket(rp->ai_family, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_UDP);
		if (sock < 0)
			continue;
		memset(pkt, 0, sizeof(pkt));
		pkt[0] = 0x23; /* LI=0, VN=4, Mode=3 (Client) */
		if (sendto(sock, pkt, sizeof(pkt), 0, rp->ai_addr, rp->ai_addrlen) == sizeof(pkt)) {
			pfd.fd = sock;
			pfd.events = POLLIN;
			if (poll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLIN)) {
				n = recv(sock, pkt, sizeof(pkt), 0);
				if (n >= 48 && (pkt[0] & 0x07) >= 4 && pkt[1] > 0 && pkt[1] < 16) {
					uint32_t tx_s = ((uint32_t)pkt[40] << 24) |
							((uint32_t)pkt[41] << 16) |
							((uint32_t)pkt[42] << 8)  |
							(uint32_t)pkt[43];
					uint32_t tx_f = ((uint32_t)pkt[44] << 24) |
							((uint32_t)pkt[45] << 16);
					if (tx_s > NTP_UNIX_OFFSET) {
						int64_t u = (int64_t)(tx_s - NTP_UNIX_OFFSET);

						if (tx_f >= 0x80000000U)
							u++;
						if (u >= MIN_VALID_EPOCH && u <= MAX_VALID_EPOCH) {
							*out_sec = u;
							rc = 0;
							close(sock);
							break;
						}
					}
				}
			}
		}
		close(sock);
		sock = -1;
	}
	freeaddrinfo(res);
	return rc;
}

static int connect_nonblock_ip(const char *ip, uint16_t port, int timeout_ms)
{
	struct sockaddr_in sa;
	struct pollfd pfd;
	int fd, err = 0;
	socklen_t elen = sizeof(err);

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	if (inet_pton(AF_INET, ip, &sa.sin_addr) != 1)
		return -1;

	fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -1;
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0)
		return fd;
	if (errno != EINPROGRESS) {
		close(fd);
		return -1;
	}
	pfd.fd = fd;
	pfd.events = POLLOUT;
	if (poll(&pfd, 1, timeout_ms) <= 0 || !(pfd.revents & POLLOUT)) {
		close(fd);
		return -1;
	}
	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 || err != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* --- 2. SMB2 Negotiate SystemTime (TCP/445) --- */
static int query_smb2_time(const char *ip, int timeout_ms, int64_t *out_sec)
{
	static const uint8_t smb2_neg[108] = {
		0x00, 0x00, 0x00, 0x68,
		0xfe, 'S', 'M', 'B', 0x40, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x24, 0x00, 0x02, 0x00, 0x01, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x11, 0x22, 0x33, 0x44,
		0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc,
		0xdd, 0xee, 0xff, 0x01, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x02, 0x02, 0x10, 0x02
	};
	uint8_t rx[160];
	struct pollfd pfd;
	int fd = connect_nonblock_ip(ip, 445, timeout_ms);
	ssize_t n;

	if (fd < 0)
		return -1;
	if (send(fd, smb2_neg, sizeof(smb2_neg), MSG_NOSIGNAL) != sizeof(smb2_neg)) {
		close(fd);
		return -1;
	}
	pfd.fd = fd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, timeout_ms) <= 0 || !(pfd.revents & POLLIN)) {
		close(fd);
		return -1;
	}
	n = recv(fd, rx, sizeof(rx), 0);
	close(fd);
	if (n >= 116 && rx[4] == 0xfe && rx[5] == 'S' && rx[6] == 'M' && rx[7] == 'B') {
		uint64_t ft = 0;
		int i;

		for (i = 0; i < 8; i++)
			ft |= ((uint64_t)rx[108 + i]) << (i * 8);
		if (ft > SMB2_UNIX_OFFSET * 10000000ULL) {
			int64_t u = (int64_t)(ft / 10000000ULL - SMB2_UNIX_OFFSET);

			if (u >= MIN_VALID_EPOCH && u <= MAX_VALID_EPOCH) {
				*out_sec = u;
				return 0;
			}
		}
	}
	return -1;
}

/* --- 3. HTTP RFC-7231 Date Header Parser --- */
static int parse_http_date_gmt(const char *hdr, int64_t *out_sec)
{
	static const char * const months[12] = {
		"Jan", "Feb", "Mar", "Apr", "May", "Jun",
		"Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
	};
	const char *p = strcasestr(hdr, "\nDate:");
	char mstr[8] = {0};
	int day = 0, year = 0, hh = 0, mm = 0, ss = 0, mon = -1, i;
	struct tm tmv;
	time_t ep;

	if (!p)
		return -1;
	p += 6;
	while (*p == ' ' || *p == '\t')
		p++;
	if (strchr(p, ',') && (strchr(p, ',') - p) < 12)
		p = strchr(p, ',') + 1;
	while (*p == ' ')
		p++;
	if (sscanf(p, "%d %3s %d %d:%d:%d", &day, mstr, &year, &hh, &mm, &ss) != 6)
		return -1;
	for (i = 0; i < 12; i++) {
		if (strncasecmp(mstr, months[i], 3) == 0) {
			mon = i;
			break;
		}
	}
	if (mon < 0 || year < 2026 || year > 2037)
		return -1;

	memset(&tmv, 0, sizeof(tmv));
	tmv.tm_year = year - 1900;
	tmv.tm_mon  = mon;
	tmv.tm_mday = day;
	tmv.tm_hour = hh;
	tmv.tm_min  = mm;
	tmv.tm_sec  = ss;
	ep = timegm(&tmv);
	if ((int64_t)ep < MIN_VALID_EPOCH || (int64_t)ep > MAX_VALID_EPOCH)
		return -1;
	*out_sec = (int64_t)ep;
	return 0;
}

static int query_http_date_host_port(const char *host, uint16_t port,
				     int timeout_ms, int64_t *out_sec)
{
	struct addrinfo hints, *res = NULL;
	char port_str[12], req[160], rx[1024];
	char ip_str[INET_ADDRSTRLEN] = {0};
	struct pollfd pfd;
	int fd, len;
	ssize_t n;

	snprintf(port_str, sizeof(port_str), "%u", port);
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res)
		return -1;
	inet_ntop(AF_INET, &((struct sockaddr_in *)res->ai_addr)->sin_addr,
		  ip_str, sizeof(ip_str));
	freeaddrinfo(res);

	fd = connect_nonblock_ip(ip_str, port, timeout_ms);
	if (fd < 0)
		return -1;
	len = snprintf(req, sizeof(req),
		       "HEAD / HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n",
		       host);
	if (send(fd, req, (size_t)len, MSG_NOSIGNAL) != len) {
		close(fd);
		return -1;
	}
	pfd.fd = fd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, timeout_ms) <= 0 || !(pfd.revents & POLLIN)) {
		close(fd);
		return -1;
	}
	n = recv(fd, rx, sizeof(rx) - 1, 0);
	close(fd);
	if (n <= 0)
		return -1;
	rx[n] = '\0';
	return parse_http_date_gmt(rx, out_sec);
}

struct peer_entry {
	char ip[INET_ADDRSTRLEN];
	char dev[16];
};

static void add_unique_peer(struct peer_entry *list, int *cnt, int max_cnt,
			    const char *ip, const char *dev)
{
	int i;

	if (!ip || !ip[0] || strcmp(ip, "0.0.0.0") == 0 ||
	    strncmp(ip, "127.", 4) == 0 || *cnt >= max_cnt)
		return;
	for (i = 0; i < *cnt; i++) {
		if (strcmp(list[i].ip, ip) == 0)
			return;
	}
	snprintf(list[*cnt].ip, sizeof(list[*cnt].ip), "%s", ip);
	snprintf(list[*cnt].dev, sizeof(list[*cnt].dev), "%s", dev ? dev : "lan");
	(*cnt)++;
}

static int discover_peers_and_gw(struct peer_entry *peers, int max_peers,
				 bool *has_def_route)
{
	FILE *fp;
	char line[256];
	int cnt = 0;
	bool usb0_has_arp = false;

	*has_def_route = false;

	fp = fopen("/proc/net/arp", "r");
	if (fp) {
		if (fgets(line, sizeof(line), fp)) {
			while (fgets(line, sizeof(line), fp)) {
				char ip[32] = {0}, hw[32] = {0}, fl[16] = {0};
				char mac[32] = {0}, msk[16] = {0}, dev[16] = {0};

				if (sscanf(line, "%31s %31s %15s %31s %15s %15s",
					   ip, hw, fl, mac, msk, dev) == 6) {
					unsigned long flags = strtoul(fl, NULL, 0);

					if ((flags & 0x2) && strcmp(mac, "00:00:00:00:00:00") != 0) {
						add_unique_peer(peers, &cnt, max_peers, ip, dev);
						if (strcmp(dev, "usb0") == 0)
							usb0_has_arp = true;
					}
				}
			}
		}
		fclose(fp);
	}

	if (!usb0_has_arp && access("/sys/class/net/usb0", F_OK) == 0)
		add_unique_peer(peers, &cnt, max_peers, "192.168.8.20", "usb0");

	fp = fopen("/proc/net/route", "r");
	if (fp) {
		if (fgets(line, sizeof(line), fp)) {
			while (fgets(line, sizeof(line), fp)) {
				char iface[16] = {0};
				unsigned int dest = 1, gw = 0, flags = 0;

				if (sscanf(line, "%15s %x %x %x", iface, &dest, &gw, &flags) == 4) {
					if (dest == 0 && (flags & 0x2) && gw != 0) {
						struct in_addr in = { .s_addr = gw };
						char gw_ip[INET_ADDRSTRLEN];

						*has_def_route = true;
						if (inet_ntop(AF_INET, &in, gw_ip, sizeof(gw_ip)))
							add_unique_peer(peers, &cnt, max_peers, gw_ip, iface);
					}
				}
			}
		}
		fclose(fp);
	}

	return cnt;
}

static int apply_synced_epoch(int64_t epoch_sec, const char *src_tag, bool quiet)
{
	char cmd[64];
	int rc;

	if (has_hisi_rtc_sysfs()) {
		snprintf(cmd, sizeof(cmd), "%lld %s", (long long)epoch_sec, src_tag);
		rc = rtc_write_str("sync_epoch_sec", cmd);
		if (rc == 0) {
			sync_etc_tz();
			if (!quiet) {
				char utc[40] = {0};
				rtc_read_str("iso8601_utc", utc, sizeof(utc));
				printf("[rtc_test] Auto-synced UTC=%s (epoch=%lld) via %s\n",
				       utc, (long long)epoch_sec, src_tag);
			}
		} else if (!quiet) {
			printf("[rtc_test] sync_epoch_sec rejected (%s)\n", strerror(-rc));
		}
		return rc;
	}

	rc = dev_rtc_set_epoch(epoch_sec);
	if (rc == 0 && !quiet) {
		printf("[rtc_test] Auto-synced /dev/rtc0 epoch=%lld via %s\n",
		       (long long)epoch_sec, src_tag);
	}
	return rc;
}

static int run_auto_sync(const char *explicit_host, bool quiet)
{
	static const uint16_t http_ports[] = {
		80, 8080, 8060, 12000, 8000, 8888, 5357, 631
	};
	static const char * const wan_ntp_hosts[] = {
		"time.cloudflare.com",
		"pool.ntp.org",
		"ntp.aliyun.com",
		"time.apple.com"
	};
	static const char * const wan_http_hosts[] = {
		"cloudflare.com",
		"www.baidu.com"
	};
	struct peer_entry peers[8];
	bool has_def_route = false;
	int npeers = 0, i;
	size_t k;
	int64_t sec = 0;

	if (has_hisi_rtc_sysfs() && rtc_read_ll("auto_calibrate", 0) == 0) {
		if (!quiet)
			printf("[rtc_test] auto_calibrate=0 (manual mode), skipping auto sync.\n");
		return 0;
	}

	if (explicit_host && explicit_host[0])
		add_unique_peer(peers, &npeers, 8, explicit_host, "manual-host");
	else
		npeers = discover_peers_and_gw(peers, 8, &has_def_route);

	for (i = 0; i < npeers; i++) {
		const char *ip = peers[i].ip;
		bool is_usb = (strcmp(peers[i].dev, "usb0") == 0);

		if (query_sntp_host(ip, 350, &sec) == 0)
			return apply_synced_epoch(sec, is_usb ? "rndis-ntp" : "lan-ntp", quiet);

		if (query_smb2_time(ip, 250, &sec) == 0)
			return apply_synced_epoch(sec, is_usb ? "rndis-smb2" : "lan-smb2", quiet);

		for (k = 0; k < sizeof(http_ports) / sizeof(http_ports[0]); k++) {
			if (query_http_date_host_port(ip, http_ports[k], 250, &sec) == 0)
				return apply_synced_epoch(sec,
					is_usb ? "rndis-http" : "lan-http", quiet);
		}
	}

	if (has_def_route || (explicit_host && explicit_host[0])) {
		for (k = 0; k < sizeof(wan_ntp_hosts) / sizeof(wan_ntp_hosts[0]); k++) {
			if (query_sntp_host(wan_ntp_hosts[k], 1000, &sec) == 0)
				return apply_synced_epoch(sec, "wan-ntp", quiet);
		}
		for (k = 0; k < sizeof(wan_http_hosts) / sizeof(wan_http_hosts[0]); k++) {
			if (query_http_date_host_port(wan_http_hosts[k], 80, 1200, &sec) == 0)
				return apply_synced_epoch(sec, "wan-http", quiet);
		}
	}

	if (!quiet)
		printf("[rtc_test] No reachable time reference found right now.\n");
	return -EAGAIN;
}

static int run_daemon_loop(void)
{
	static const int retry_delays_s[] = { 1, 2, 4, 8 };
	size_t idx = 0;

	sync_etc_tz();
	while (!g_stop) {
		int wait_s = 2;

		if (!has_hisi_rtc_sysfs() || rtc_read_ll("auto_calibrate", 0) == 1) {
			if (run_auto_sync(NULL, true) == 0) {
				idx = sizeof(retry_delays_s) / sizeof(retry_delays_s[0]);
				wait_s = 1800;
			} else if (idx < sizeof(retry_delays_s) / sizeof(retry_delays_s[0])) {
				wait_s = retry_delays_s[idx++];
			} else {
				wait_s = (rtc_read_ll("time_valid", 0) == 1) ? 600 : 30;
			}
		} else {
			idx = 0;
			wait_s = 2;
		}

		while (wait_s > 0 && !g_stop) {
			sleep(1);
			wait_s--;
			if (wait_s > 2 && has_hisi_rtc_sysfs() && rtc_read_ll("auto_calibrate", 0) == 0)
				break;
		}
	}
	return 0;
}

static void print_status_card(void)
{
	char status_buf[1024] = {0};
	char cls_name[64] = {0}, cls_date[32] = {0}, cls_time[32] = {0}, cls_ep[32] = {0};
	struct rtc_time rt;
	int64_t dev_ep = 0;

	printf("=== X2000H Mini-Lite RTC Status ===\n");
	if (rtc_read_str("status", status_buf, sizeof(status_buf)) == 0) {
		printf("[compat sysfs: %s]\n%s\n", HISI_RTC_DIR, status_buf);
	}
	if (dev_rtc_read_time(&rt, &dev_ep) == 0) {
		time_t t = (time_t)dev_ep;
		struct tm loc_tm;
		const char *tz_env = getenv("TZ");

		printf("[/dev/rtc0 ioctl] %04d-%02d-%02d %02d:%02d:%02d UTC (epoch=%lld)\n",
		       rt.tm_year + 1900, rt.tm_mon + 1, rt.tm_mday,
		       rt.tm_hour, rt.tm_min, rt.tm_sec, (long long)dev_ep);
		if (localtime_r(&t, &loc_tm)) {
			printf("[glibc localtime] %04d-%02d-%02d %02d:%02d:%02d (TZ=%s, gmtoff=%+ldm)\n",
			       loc_tm.tm_year + 1900, loc_tm.tm_mon + 1, loc_tm.tm_mday,
			       loc_tm.tm_hour, loc_tm.tm_min, loc_tm.tm_sec,
			       (tz_env && tz_env[0]) ? tz_env : "unset",
			       loc_tm.tm_gmtoff / 60L);
		}
	} else {
		printf("[/dev/rtc0 ioctl] unavailable (%s)\n", strerror(errno));
	}
	if (read_sysfs_file(RTC0_CLASS_DIR, "since_epoch", cls_ep, sizeof(cls_ep)) == 0) {
		read_sysfs_file(RTC0_CLASS_DIR, "name", cls_name, sizeof(cls_name));
		read_sysfs_file(RTC0_CLASS_DIR, "date", cls_date, sizeof(cls_date));
		read_sysfs_file(RTC0_CLASS_DIR, "time", cls_time, sizeof(cls_time));
		printf("[/sys/class/rtc/rtc0] name=%s date=%s time=%s since_epoch=%s\n",
		       cls_name[0] ? cls_name : "?",
		       cls_date[0] ? cls_date : "?",
		       cls_time[0] ? cls_time : "?",
		       cls_ep);
	}
}

static int run_self_test(void)
{
	struct rtc_time rt;
	int64_t dev_ep = 0;
	char buf[128];

	printf("=== X2000H Mini-Lite RTC Subsystem Self-Test ===\n");

	if (dev_rtc_read_time(&rt, &dev_ep) != 0) {
		printf("[FAIL] Cannot read %s via RTC_RD_TIME\n", RTC0_DEV_PATH);
		return 1;
	}
	printf("[PASS] /dev/rtc0 RTC_RD_TIME = %04d-%02d-%02d %02d:%02d:%02d UTC (epoch=%lld)\n",
	       rt.tm_year + 1900, rt.tm_mon + 1, rt.tm_mday,
	       rt.tm_hour, rt.tm_min, rt.tm_sec, (long long)dev_ep);

	if (read_sysfs_file(RTC0_CLASS_DIR, "since_epoch", buf, sizeof(buf)) == 0)
		printf("[PASS] /sys/class/rtc/rtc0/since_epoch = %s\n", buf);
	else
		printf("[WARN] /sys/class/rtc/rtc0/since_epoch not readable\n");

	if (has_hisi_rtc_sysfs()) {
		long long orig_auto = rtc_read_ll("auto_calibrate", 0);
		long long orig_tz   = rtc_read_ll("tz_offset_min", 0);
		long long orig_sec  = rtc_read_ll("epoch_sec", -1);
		int rc;

		if (orig_sec < MIN_VALID_EPOCH) {
			printf("[FAIL] epoch_sec (%lld) < fallback floor (%lld)\n",
			       orig_sec, (long long)MIN_VALID_EPOCH);
			return 1;
		}
		printf("[PASS] %s/epoch_sec = %lld\n", HISI_RTC_DIR, orig_sec);

		if (rtc_write_str("auto_calibrate", "0") != 0) {
			printf("[FAIL] Cannot set auto_calibrate=0\n");
			return 1;
		}
		snprintf(buf, sizeof(buf), "%lld self-test", orig_sec + 10);
		rc = rtc_write_str("sync_epoch_sec", buf);
		if (rc != -EPERM) {
			printf("[FAIL] sync_epoch_sec should return -EPERM when auto_calibrate=0 (got %d)\n", rc);
			rtc_write_str("auto_calibrate", orig_auto ? "1" : "0");
			return 1;
		}
		printf("[PASS] auto_calibrate=0 blocks sync_epoch_sec (-EPERM)\n");

		if (rtc_write_str("tz_offset_min", "480") != 0 ||
		    rtc_read_str("posix_tz", buf, sizeof(buf)) != 0 ||
		    strcmp(buf, "UTC-08:00") != 0) {
			printf("[FAIL] tz_offset_min=480 expected posix_tz='UTC-08:00', got '%s'\n", buf);
			snprintf(buf, sizeof(buf), "%lld", orig_tz);
			rtc_write_str("tz_offset_min", buf);
			rtc_write_str("auto_calibrate", orig_auto ? "1" : "0");
			sync_etc_tz();
			return 1;
		}
		sync_etc_tz();
		{
			time_t ref_utc = (time_t)MIN_VALID_EPOCH; /* 2026-01-01T00:00:00Z */
			struct tm loc_tm;

			if (!localtime_r(&ref_utc, &loc_tm) ||
			    loc_tm.tm_hour != 8 || loc_tm.tm_min != 0 ||
			    loc_tm.tm_gmtoff != 480L * 60L) {
				printf("[FAIL] glibc localtime_r() did not honor TZ='%s' (got %02d:%02d, gmtoff=%ld)\n",
				       buf, loc_tm.tm_hour, loc_tm.tm_min, loc_tm.tm_gmtoff);
				snprintf(buf, sizeof(buf), "%lld", orig_tz);
				rtc_write_str("tz_offset_min", buf);
				rtc_write_str("auto_calibrate", orig_auto ? "1" : "0");
				sync_etc_tz();
				return 1;
			}
		}
		snprintf(buf, sizeof(buf), "%lld", orig_tz);
		rtc_write_str("tz_offset_min", buf);
		sync_etc_tz();
		printf("[PASS] tz_offset_min, POSIX TZ, and glibc localtime_r() verified\n");

		rtc_write_str("auto_calibrate", orig_auto ? "1" : "0");
		if (orig_auto == 1) {
			if (run_auto_sync(NULL, false) == 0)
				printf("[PASS] Live RNDIS/Network auto-sync succeeded!\n");
			else
				printf("[INFO] Live network reference not currently reachable (skipped)\n");
		}
		sync_etc_tz();
	} else {
		printf("[INFO] %s compatibility sysfs absent; validated /dev/rtc0 + /sys/class/rtc/rtc0\n",
		       HISI_RTC_DIR);
	}

	print_status_card();
	printf("=== ALL RTC SELF-TESTS PASSED ===\n");
	return 0;
}

static int parse_datetime_utc(const char *str, int64_t *epoch_out)
{
	struct tm tmv;
	int y, mo, d, h, mi, s;

	if (sscanf(str, "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6 &&
	    sscanf(str, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6)
		return -1;
	memset(&tmv, 0, sizeof(tmv));
	tmv.tm_year = y - 1900;
	tmv.tm_mon  = mo - 1;
	tmv.tm_mday = d;
	tmv.tm_hour = h;
	tmv.tm_min  = mi;
	tmv.tm_sec  = s;
	*epoch_out = (int64_t)timegm(&tmv);
	return 0;
}

static void usage(const char *prog)
{
	printf("Usage: %s [options]\n"
	       "  X2000H Mini-Lite RTC inspection (/dev/rtc0 + hisi_rtc compat sysfs),\n"
	       "  manual/auto UTC sync, and self-test utility.\n\n"
	       "Options:\n"
	       "  -r, -s, -1            Read and print current RTC status card (default)\n"
	       "  -w                    Watch live UTC/local time & epoch at 1Hz\n"
	       "  -n <count>            Stop watch mode (-w) after <count> ticks\n"
	       "  -a                    Run one-shot automatic time sync (RNDIS peer + WAN NTP/HTTP)\n"
	       "  -H <ip/host>          Specify explicit peer/host IP for -a\n"
	       "  -D                    Run background auto-sync daemon (honors auto_calibrate)\n"
	       "  -e <epoch>            Manually set UTC Unix timestamp\n"
	       "  -S <YYYY-MM-DD HH:MM:SS> Manually set UTC date/time\n"
	       "  -z <minutes>          Set timezone offset in minutes (-720..840, e.g. 480=UTC+8)\n"
	       "  -c <0|1>              Set auto_calibrate (1=enable auto sync, 0=manual mode)\n"
	       "  -t                    Run automated subsystem self-test\n"
	       "  -h                    Show this help\n", prog);
}

int main(int argc, char **argv)
{
	bool watch_mode = false;
	bool do_auto = false;
	bool daemon_mode = false;
	unsigned long max_ticks = 0;
	const char *host_arg = NULL;
	const char *set_ep = NULL;
	const char *set_dt = NULL;
	const char *set_tz = NULL;
	const char *set_ac = NULL;
	int opt;

	init_process_tz();

	while ((opt = getopt(argc, argv, "rs1wn:aH:De:S:z:c:th")) != -1) {
		switch (opt) {
		case 'r':
		case 's':
		case '1':
			break;
		case 'w':
			watch_mode = true;
			break;
		case 'n':
			max_ticks = strtoul(optarg, NULL, 0);
			break;
		case 'a':
			do_auto = true;
			break;
		case 'H':
			host_arg = optarg;
			break;
		case 'D':
			daemon_mode = true;
			break;
		case 'e':
			set_ep = optarg;
			break;
		case 'S':
			set_dt = optarg;
			break;
		case 'z':
			set_tz = optarg;
			break;
		case 'c':
			set_ac = optarg;
			break;
		case 't':
			return run_self_test();
		case 'h':
		default:
			usage(argv[0]);
			return (opt == 'h') ? 0 : 1;
		}
	}

	install_signal_handlers();

	if (set_ac && rtc_write_str("auto_calibrate", set_ac) != 0) {
		perror("auto_calibrate");
		return 1;
	}
	if (set_tz) {
		if (rtc_write_str("tz_offset_min", set_tz) != 0) {
			perror("tz_offset_min");
			return 1;
		}
		sync_etc_tz();
	}
	if (set_dt) {
		int64_t ep = 0;
		char ep_str[32];
		if (parse_datetime_utc(set_dt, &ep) != 0) {
			fprintf(stderr, "Error: Invalid datetime '%s' (expected 'YYYY-MM-DD HH:MM:SS')\n",
				set_dt);
			return 1;
		}
		snprintf(ep_str, sizeof(ep_str), "%lld", (long long)ep);
		if (has_hisi_rtc_sysfs()) {
			if (rtc_write_str("epoch_sec", ep_str) != 0) {
				perror("epoch_sec");
				return 1;
			}
		} else if (dev_rtc_set_epoch(ep) != 0) {
			perror("RTC_SET_TIME");
			return 1;
		}
	}
	if (set_ep) {
		if (has_hisi_rtc_sysfs()) {
			if (rtc_write_str("epoch_sec", set_ep) != 0) {
				perror("epoch_sec");
				return 1;
			}
		} else {
			int64_t ep = strtoll(set_ep, NULL, 10);
			if (dev_rtc_set_epoch(ep) != 0) {
				perror("RTC_SET_TIME");
				return 1;
			}
		}
	}

	if (daemon_mode)
		return run_daemon_loop();

	if (do_auto) {
		int rc = run_auto_sync(host_arg, false);

		print_status_card();
		return (rc == 0) ? 0 : 1;
	}

	if (watch_mode) {
		unsigned long tick = 0;

		while (!g_stop && (max_ticks == 0 || tick < max_ticks)) {
			if (has_hisi_rtc_sysfs()) {
				char utc[40] = {0}, loc[48] = {0};
				long long ep_ms = rtc_read_ll("epoch_ms", 0);
				long long val   = rtc_read_ll("time_valid", 0);
				long long ac    = rtc_read_ll("auto_calibrate", 1);
				long long ppm   = rtc_read_ll("xtal_ppm", 0);
				long long tc    = rtc_read_ll("soc_temp_degc", 25);

				rtc_read_str("iso8601_utc", utc, sizeof(utc));
				rtc_read_str("local_time", loc, sizeof(loc));
				printf("UTC=%s | Local=%s | epoch_ms=%lld | valid=%lld auto=%lld ppm=%+lld T=%lldC\n",
				       utc, loc, ep_ms, val, ac, ppm, tc);
			} else {
				struct rtc_time rt;
				int64_t ep = 0;

				if (dev_rtc_read_time(&rt, &ep) == 0) {
					time_t t = (time_t)ep;
					struct tm loc_tm;

					if (localtime_r(&t, &loc_tm)) {
						printf("RTC0=%04d-%02d-%02dT%02d:%02d:%02dZ | Local=%04d-%02d-%02d %02d:%02d:%02d | epoch=%lld\n",
						       rt.tm_year + 1900, rt.tm_mon + 1, rt.tm_mday,
						       rt.tm_hour, rt.tm_min, rt.tm_sec,
						       loc_tm.tm_year + 1900, loc_tm.tm_mon + 1, loc_tm.tm_mday,
						       loc_tm.tm_hour, loc_tm.tm_min, loc_tm.tm_sec,
						       (long long)ep);
					} else {
						printf("RTC0=%04d-%02d-%02dT%02d:%02d:%02dZ | epoch=%lld\n",
						       rt.tm_year + 1900, rt.tm_mon + 1, rt.tm_mday,
						       rt.tm_hour, rt.tm_min, rt.tm_sec, (long long)ep);
					}
				} else {
					perror(RTC0_DEV_PATH);
					return 1;
				}
			}
			fflush(stdout);
			tick++;
			if (max_ticks == 0 || tick < max_ticks)
				sleep(1);
		}
		return 0;
	}

	print_status_card();
	return 0;
}
