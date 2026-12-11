/*
 * vio_test.c - Ingenic X2000H Mini-Lite DVP Camera Capture, Embedded
 *              Private-Data Extractor & Live DSI/UVC Mirror Output Tool
 *
 * Supports:
 *   - Ingenic soc_camera.ko capture nodes: /dev/vic0 (VIC0 ISP-bypass DMA)
 *     and /dev/cim (CIM fallback with programmable PCLK sampling edge).
 *   - Standard Linux V4L2 capture nodes (e.g. /dev/video20) via --backend v4l2.
 *   - Both bit-exact 16bpp packed UYVY/YUYV (dma_mode=3, 640x516, 1280 B/row)
 *     and zero-copy semi-planar NV12/NV21 (dma_mode=6/7, 640x516, 640 B/row).
 *   - Embedded 67-byte FPGA private-data extraction from top 4 lines (rows 0..3
 *     per docs/board/DVP输出协议.pdf, with fallback scan for legacy row 512 or
 *     vertical timing shifts) and clean separation of 640x512 active IR video.
 *   - Live double-buffered DSI display output (/dev/fb2 960x720 ARGB8888 via
 *     FBIOPAN_DISPLAY) running on a decoupled asynchronous display thread with
 *     a 1-slot latest-frame mailbox and MIPS MSA SIMD conversion, automatically
 *     mirrored to PC by the running uvc_test daemon (--source auto).
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <linux/videodev2.h>

#include "dsi_render.h"
#include "dvp_param.h"

/* --------------------------------------------------------------------------
 * Ingenic soc_camera.ko UAPI (/dev/vic0 & /dev/cim)
 * Matches vendor/module_driver/include/camera.h and vic_channel_mem.c / cim.c
 * -------------------------------------------------------------------------- */
#define CAM_FOURCC(a, b, c, d) \
	((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

#define CAM_PIX_FMT_GREY  CAM_FOURCC('G', 'R', 'E', 'Y')
#define CAM_PIX_FMT_YUYV  CAM_FOURCC('Y', 'U', 'Y', 'V')
#define CAM_PIX_FMT_UYVY  CAM_FOURCC('U', 'Y', 'V', 'Y')
#define CAM_PIX_FMT_YVYU  CAM_FOURCC('Y', 'V', 'Y', 'U')
#define CAM_PIX_FMT_VYUY  CAM_FOURCC('V', 'Y', 'U', 'Y')
#define CAM_PIX_FMT_NV12  CAM_FOURCC('N', 'V', '1', '2')
#define CAM_PIX_FMT_NV21  CAM_FOURCC('N', 'V', '2', '1')

struct vic_camera_info {
	char          name[64];
	unsigned int  width;
	unsigned int  height;
	unsigned int  fps;
	unsigned int  data_fmt;
	unsigned int  line_length;
	unsigned int  frame_size;
	unsigned int  frame_nums;
	unsigned long phys_mem;
	void         *mapped_mem;
	unsigned int  frame_align_size;
};

struct vic_frame_info {
	unsigned int       index;
	unsigned int       sequence;
	unsigned int       width;
	unsigned int       height;
	unsigned int       pixfmt;
	unsigned int       size;
	void              *vaddr;
	unsigned long      paddr;
	unsigned long long timestamp;
	unsigned int       isp_timestamp;
	unsigned int       shutter_count;
};

#define VIC_CMD_GET_INFO    _IOWR('C', 120, struct vic_camera_info)
#define VIC_CMD_POWER_ON    _IO('C', 121)
#define VIC_CMD_POWER_OFF   _IO('C', 122)
#define VIC_CMD_STREAM_ON   _IO('C', 123)
#define VIC_CMD_STREAM_OFF  _IO('C', 124)
#define VIC_CMD_DQBUF_WAIT  _IO('C', 133)
#define VIC_CMD_QBUF        _IO('C', 134)

/* --------------------------------------------------------------------------
 * Backend & Configuration Types
 * -------------------------------------------------------------------------- */
enum capture_backend {
	BACKEND_AUTO = 0,
	BACKEND_VIC,
	BACKEND_V4L2,
};

struct v4l2_mmap_buf {
	void  *start;
	size_t length;
};

struct cap_ctx {
	enum capture_backend backend;
	char                 dev_path[PATH_MAX];
	int                  fd;

	uint32_t             width;
	uint32_t             height;
	uint32_t             stride;
	uint32_t             frame_size;
	uint32_t             fourcc;
	enum dvp_pix_layout  layout;
	char                 sensor_name[64];
	bool                 powered;
	bool                 streaming;

	/* VIC/CIM mmap ring */
	struct vic_camera_info vic_info;
	void                  *vic_map;
	size_t                 vic_map_len;

	/* V4L2 mmap ring */
	struct v4l2_mmap_buf   v4l2_bufs[8];
	uint32_t               v4l2_nbufs;

	/* Serializes concurrent cap_requeue() between capture and DSI threads */
	pthread_mutex_t        qbuf_lock;
	bool                   qbuf_lock_init;
};

struct cap_frame {
	const uint8_t        *data;
	uint32_t              size;
	uint32_t              sequence;
	uint64_t              ts_us;
	unsigned long         paddr;
	struct vic_frame_info vic_fi;
	struct v4l2_buffer    v4l2_buf;
};

struct app_opts {
	char                 dev_path[PATH_MAX];
	enum capture_backend backend;
	uint32_t             max_frames;
	double               max_seconds;
	uint32_t             v4l2_width;
	uint32_t             v4l2_height;
	uint32_t             v4l2_fourcc;

	bool                 dsi_enable;
	char                 fb_dev[PATH_MAX];
	enum dsi_fit_mode    fit;
	bool                 full_range;
	bool                 osd_enable;
	bool                 blank_on_exit;

	int                  img_row_offset; /* -1 = auto */
	bool                 hexdump_param;
	uint32_t             hexdump_bytes;
	bool                 scan_all;
	bool                 check_timing;
	uint32_t             print_every;
	bool                 print_every_explicit;
	bool                 json_out;
	bool                 verbose;
	bool                 quiet;

	char                 dump_raw_path[PATH_MAX];
	char                 dump_param_path[PATH_MAX];
	char                 dump_img_path[PATH_MAX];
};

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint64_t mono_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do {
		r = ioctl(fd, req, arg);
	} while (r < 0 && errno == EINTR && !g_stop);
	return r;
}

static void fourcc_to_str(uint32_t fcc, char out[5])
{
	out[0] = (char)(fcc & 0xFFU);
	out[1] = (char)((fcc >> 8) & 0xFFU);
	out[2] = (char)((fcc >> 16) & 0xFFU);
	out[3] = (char)((fcc >> 24) & 0xFFU);
	out[4] = '\0';
}

static enum dvp_pix_layout fourcc_to_layout(uint32_t fcc)
{
	switch (fcc) {
	case CAM_PIX_FMT_NV12: return DVP_LAYOUT_NV12;
	case CAM_PIX_FMT_NV21: return DVP_LAYOUT_NV21;
	case CAM_PIX_FMT_YUYV: return DVP_LAYOUT_YUYV;
	case CAM_PIX_FMT_YVYU: return DVP_LAYOUT_YUYV;
	case CAM_PIX_FMT_UYVY: return DVP_LAYOUT_UYVY;
	case CAM_PIX_FMT_VYUY: return DVP_LAYOUT_UYVY;
	case CAM_PIX_FMT_GREY: return DVP_LAYOUT_GREY8;
	default:               return DVP_LAYOUT_UYVY;
	}
}

static bool write_file_all(const char *path, const void *buf, size_t len)
{
	FILE *fp = fopen(path, "wb");
	if (!fp) {
		fprintf(stderr, "[vio_test] ERROR: fopen(%s) failed: %s\n",
			path, strerror(errno));
		return false;
	}
	bool ok = (len == 0 || fwrite(buf, 1, len, fp) == len);
	if (!ok) {
		fprintf(stderr, "[vio_test] ERROR: fwrite(%s, %zu) failed: %s\n",
			path, len, strerror(errno));
	}
	fclose(fp);
	return ok;
}

static bool read_sysfs_text(const char *path, char *buf, size_t buf_len)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;
	ssize_t n = read(fd, buf, buf_len - 1U);
	close(fd);
	if (n < 0)
		return false;
	buf[n] = '\0';
	return true;
}

/* --------------------------------------------------------------------------
 * Capture Backend: Open / Start / Dequeue / Queue / Stop / Close
 * -------------------------------------------------------------------------- */
static int cap_select_device(struct cap_ctx *cap, const struct app_opts *opts)
{
	if (opts->dev_path[0]) {
		snprintf(cap->dev_path, sizeof(cap->dev_path), "%s", opts->dev_path);
		if (opts->backend != BACKEND_AUTO) {
			cap->backend = opts->backend;
		} else if (strstr(cap->dev_path, "video") != NULL) {
			cap->backend = BACKEND_V4L2;
		} else {
			cap->backend = BACKEND_VIC;
		}
		return 0;
	}

	if (opts->backend == BACKEND_V4L2) {
		if (access("/dev/video20", R_OK | W_OK) == 0) {
			snprintf(cap->dev_path, sizeof(cap->dev_path), "/dev/video20");
			cap->backend = BACKEND_V4L2;
			return 0;
		}
		fprintf(stderr, "[vio_test] ERROR: no V4L2 capture device found (try -d /dev/video20)\n");
		return -1;
	}

	static const char *const vic_cands[] = { "/dev/vic0", "/dev/cim" };
	for (size_t i = 0; i < sizeof(vic_cands) / sizeof(vic_cands[0]); i++) {
		if (access(vic_cands[i], R_OK | W_OK) == 0) {
			snprintf(cap->dev_path, sizeof(cap->dev_path), "%s", vic_cands[i]);
			cap->backend = BACKEND_VIC;
			return 0;
		}
	}

	if (opts->backend == BACKEND_AUTO && access("/dev/video20", R_OK | W_OK) == 0) {
		snprintf(cap->dev_path, sizeof(cap->dev_path), "/dev/video20");
		cap->backend = BACKEND_V4L2;
		return 0;
	}

	fprintf(stderr,
		"[vio_test] ERROR: no capture device found (/dev/vic0, /dev/cim, /dev/video20).\n"
		"           Load soc_camera.ko + sensor_planck640_dvp.ko first (e.g. /etc/init.d/S10ko load-media).\n");
	return -1;
}

static int cap_open_vic(struct cap_ctx *cap)
{
	cap->fd = open(cap->dev_path, O_RDWR);
	if (cap->fd < 0) {
		fprintf(stderr, "[vio_test] ERROR: open(%s) failed: %s\n",
			cap->dev_path, strerror(errno));
		return -1;
	}

	memset(&cap->vic_info, 0, sizeof(cap->vic_info));
	if (xioctl(cap->fd, VIC_CMD_GET_INFO, &cap->vic_info) < 0) {
		fprintf(stderr, "[vio_test] ERROR: CMD_get_info on %s failed: %s\n",
			cap->dev_path, strerror(errno));
		close(cap->fd);
		cap->fd = -1;
		return -1;
	}

	cap->vic_map_len = (size_t)cap->vic_info.frame_align_size *
			   (size_t)cap->vic_info.frame_nums;
	if (cap->vic_map_len == 0) {
		fprintf(stderr, "[vio_test] ERROR: invalid mmap length 0 from %s\n",
			cap->dev_path);
		close(cap->fd);
		cap->fd = -1;
		return -1;
	}

	cap->vic_map = mmap(NULL, cap->vic_map_len, PROT_READ | PROT_WRITE,
			    MAP_SHARED, cap->fd, 0);
	if (cap->vic_map == MAP_FAILED) {
		fprintf(stderr, "[vio_test] ERROR: mmap(%s, %zu) failed: %s\n",
			cap->dev_path, cap->vic_map_len, strerror(errno));
		cap->vic_map = NULL;
		close(cap->fd);
		cap->fd = -1;
		return -1;
	}

	cap->width = cap->vic_info.width;
	cap->height = cap->vic_info.height;
	cap->stride = cap->vic_info.line_length;
	cap->frame_size = cap->vic_info.frame_size;
	cap->fourcc = cap->vic_info.data_fmt;
	cap->layout = fourcc_to_layout(cap->fourcc);
	snprintf(cap->sensor_name, sizeof(cap->sensor_name), "%.*s",
		 (int)sizeof(cap->sensor_name) - 1, cap->vic_info.name);
	return 0;
}

static int cap_open_v4l2(struct cap_ctx *cap, const struct app_opts *opts)
{
	struct v4l2_capability vcap;
	struct v4l2_format fmt;
	struct v4l2_requestbuffers req;

	cap->fd = open(cap->dev_path, O_RDWR | O_NONBLOCK);
	if (cap->fd < 0) {
		fprintf(stderr, "[vio_test] ERROR: open(%s) failed: %s\n",
			cap->dev_path, strerror(errno));
		return -1;
	}

	memset(&vcap, 0, sizeof(vcap));
	if (xioctl(cap->fd, VIDIOC_QUERYCAP, &vcap) < 0) {
		fprintf(stderr, "[vio_test] ERROR: VIDIOC_QUERYCAP failed: %s\n",
			strerror(errno));
		goto err_close;
	}

	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	fmt.fmt.pix.width = opts->v4l2_width;
	fmt.fmt.pix.height = opts->v4l2_height;
	fmt.fmt.pix.pixelformat = opts->v4l2_fourcc;
	fmt.fmt.pix.field = V4L2_FIELD_NONE;
	if (xioctl(cap->fd, VIDIOC_S_FMT, &fmt) < 0) {
		fprintf(stderr, "[vio_test] ERROR: VIDIOC_S_FMT(%ux%u) failed: %s\n",
			opts->v4l2_width, opts->v4l2_height, strerror(errno));
		goto err_close;
	}

	cap->width = fmt.fmt.pix.width;
	cap->height = fmt.fmt.pix.height;
	cap->stride = fmt.fmt.pix.bytesperline;
	cap->frame_size = fmt.fmt.pix.sizeimage;
	cap->fourcc = fmt.fmt.pix.pixelformat;
	cap->layout = fourcc_to_layout(cap->fourcc);
	snprintf(cap->sensor_name, sizeof(cap->sensor_name), "%.*s",
		 (int)sizeof(cap->sensor_name) - 1, (const char *)vcap.card);

	memset(&req, 0, sizeof(req));
	req.count = 4;
	req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	req.memory = V4L2_MEMORY_MMAP;
	if (xioctl(cap->fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 2) {
		fprintf(stderr, "[vio_test] ERROR: VIDIOC_REQBUFS failed: %s\n",
			strerror(errno));
		goto err_close;
	}
	if (req.count > 8)
		req.count = 8;
	cap->v4l2_nbufs = req.count;

	for (uint32_t i = 0; i < cap->v4l2_nbufs; i++) {
		struct v4l2_buffer b;
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = i;
		if (xioctl(cap->fd, VIDIOC_QUERYBUF, &b) < 0) {
			fprintf(stderr, "[vio_test] ERROR: VIDIOC_QUERYBUF(%u) failed: %s\n",
				i, strerror(errno));
			goto err_unmap;
		}
		void *p = mmap(NULL, b.length, PROT_READ | PROT_WRITE,
			       MAP_SHARED, cap->fd, b.m.offset);
		if (p == MAP_FAILED) {
			fprintf(stderr, "[vio_test] ERROR: mmap(v4l2 buf %u) failed: %s\n",
				i, strerror(errno));
			goto err_unmap;
		}
		cap->v4l2_bufs[i].start = p;
		cap->v4l2_bufs[i].length = b.length;
		if (xioctl(cap->fd, VIDIOC_QBUF, &b) < 0) {
			fprintf(stderr, "[vio_test] ERROR: VIDIOC_QBUF(%u) failed: %s\n",
				i, strerror(errno));
			goto err_unmap;
		}
	}
	return 0;

err_unmap:
	for (uint32_t i = 0; i < cap->v4l2_nbufs; i++) {
		if (cap->v4l2_bufs[i].start) {
			munmap(cap->v4l2_bufs[i].start, cap->v4l2_bufs[i].length);
			cap->v4l2_bufs[i].start = NULL;
		}
	}
err_close:
	close(cap->fd);
	cap->fd = -1;
	return -1;
}

static int cap_start(struct cap_ctx *cap)
{
	if (cap->backend == BACKEND_VIC) {
		if (xioctl(cap->fd, VIC_CMD_POWER_ON, NULL) < 0) {
			fprintf(stderr, "[vio_test] ERROR: CMD_power_on failed: %s\n",
				strerror(errno));
			return -1;
		}
		cap->powered = true;
		if (xioctl(cap->fd, VIC_CMD_STREAM_ON, NULL) < 0) {
			fprintf(stderr, "[vio_test] ERROR: CMD_stream_on failed: %s\n",
				strerror(errno));
			(void)xioctl(cap->fd, VIC_CMD_POWER_OFF, NULL);
			cap->powered = false;
			return -1;
		}
		cap->streaming = true;
		return 0;
	}

	enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (xioctl(cap->fd, VIDIOC_STREAMON, &type) < 0) {
		fprintf(stderr, "[vio_test] ERROR: VIDIOC_STREAMON failed: %s\n",
			strerror(errno));
		return -1;
	}
	cap->streaming = true;
	return 0;
}

static int cap_dequeue(struct cap_ctx *cap, struct cap_frame *frm)
{
	memset(frm, 0, sizeof(*frm));

	if (cap->backend == BACKEND_VIC) {
		int r = ioctl(cap->fd, VIC_CMD_DQBUF_WAIT, &frm->vic_fi);
		if (r < 0)
			return -errno;
		frm->data = (const uint8_t *)frm->vic_fi.vaddr;
		frm->size = frm->vic_fi.size;
		frm->sequence = frm->vic_fi.sequence;
		frm->ts_us = frm->vic_fi.timestamp;
		frm->paddr = frm->vic_fi.paddr;
		return 0;
	}

	struct pollfd pfd = { .fd = cap->fd, .events = POLLIN };
	int pr = poll(&pfd, 1, 3000);
	if (pr == 0)
		return -ETIMEDOUT;
	if (pr < 0)
		return -errno;

	frm->v4l2_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	frm->v4l2_buf.memory = V4L2_MEMORY_MMAP;
	if (ioctl(cap->fd, VIDIOC_DQBUF, &frm->v4l2_buf) < 0)
		return -errno;

	uint32_t idx = frm->v4l2_buf.index;
	frm->data = (const uint8_t *)cap->v4l2_bufs[idx].start;
	frm->size = frm->v4l2_buf.bytesused ? frm->v4l2_buf.bytesused :
		    (uint32_t)cap->v4l2_bufs[idx].length;
	frm->sequence = frm->v4l2_buf.sequence;
	frm->ts_us = (uint64_t)frm->v4l2_buf.timestamp.tv_sec * 1000000ULL +
		     (uint64_t)frm->v4l2_buf.timestamp.tv_usec;
	return 0;
}

static void cap_requeue(struct cap_ctx *cap, struct cap_frame *frm)
{
	if (cap->qbuf_lock_init)
		pthread_mutex_lock(&cap->qbuf_lock);
	if (cap->backend == BACKEND_VIC) {
		(void)ioctl(cap->fd, VIC_CMD_QBUF, &frm->vic_fi);
	} else {
		(void)ioctl(cap->fd, VIDIOC_QBUF, &frm->v4l2_buf);
	}
	if (cap->qbuf_lock_init)
		pthread_mutex_unlock(&cap->qbuf_lock);
}

static void cap_stop_stream(struct cap_ctx *cap)
{
	if (!cap->streaming || cap->fd < 0)
		return;
	if (cap->backend == BACKEND_VIC) {
		(void)ioctl(cap->fd, VIC_CMD_STREAM_OFF, NULL);
	} else {
		enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		(void)ioctl(cap->fd, VIDIOC_STREAMOFF, &type);
	}
	cap->streaming = false;
}

static void cap_close(struct cap_ctx *cap)
{
	cap_stop_stream(cap);

	if (cap->backend == BACKEND_VIC) {
		if (cap->powered && cap->fd >= 0) {
			(void)ioctl(cap->fd, VIC_CMD_POWER_OFF, NULL);
			cap->powered = false;
		}
		if (cap->vic_map && cap->vic_map != MAP_FAILED) {
			munmap(cap->vic_map, cap->vic_map_len);
			cap->vic_map = NULL;
		}
	} else {
		for (uint32_t i = 0; i < cap->v4l2_nbufs; i++) {
			if (cap->v4l2_bufs[i].start) {
				munmap(cap->v4l2_bufs[i].start, cap->v4l2_bufs[i].length);
				cap->v4l2_bufs[i].start = NULL;
			}
		}
	}

	if (cap->fd >= 0) {
		close(cap->fd);
		cap->fd = -1;
	}
	if (cap->qbuf_lock_init) {
		pthread_mutex_destroy(&cap->qbuf_lock);
		cap->qbuf_lock_init = false;
	}
}

/* --------------------------------------------------------------------------
 * Asynchronous DSI Display Thread & 1-Slot Latest-Frame Mailbox
 *
 * Decouples VIC0/V4L2 capture (50.00 Hz) from /dev/fb2 rendering + blocking
 * FBIOPAN_DISPLAY VSYNC waits. The worker thread renders into the inactive
 * back-buffer using MSA SIMD and IMMEDIATELY requeues the capture DMA buffer
 * via cap_requeue() BEFORE FBIOPAN_DISPLAY sleeps on DPU VSYNC. If a newer
 * capture frame arrives before the worker picks up a pending slot, the older
 * unrendered slot is superseded and immediately requeued so capture never
 * stalls or drops DMA buffers even under heavy PC UVC contention.
 * -------------------------------------------------------------------------- */
struct dsi_mailbox {
	pthread_mutex_t      lock;
	pthread_cond_t       cond;

	struct cap_ctx      *cap;
	struct dsi_ctx      *dsi;

	bool                 has_frame;
	bool                 stop;

	/* Pending latest frame owned by mailbox while has_frame == true */
	struct cap_frame     frm;
	struct dvp_param_row pr;
	uint32_t             active_row;
	uint32_t             active_h;
	int                  lane;
	double               osd_fps;

	/* Statistics protected by lock */
	uint64_t             presented;
	uint64_t             skipped;
	uint64_t             render_ns_sum;
	uint64_t             render_ns_max;
	uint64_t             render_cnt;
	uint64_t             flip_ns_sum;
	uint64_t             flip_ns_max;
	uint64_t             flip_cnt;
	uint64_t             first_present_ns;
	uint64_t             last_present_ns;
};

static int dsi_mailbox_init(struct dsi_mailbox *mb, struct cap_ctx *cap,
			    struct dsi_ctx *dsi)
{
	memset(mb, 0, sizeof(*mb));
	mb->cap = cap;
	mb->dsi = dsi;
	if (pthread_mutex_init(&mb->lock, NULL) != 0)
		return -1;
	if (pthread_cond_init(&mb->cond, NULL) != 0) {
		pthread_mutex_destroy(&mb->lock);
		return -1;
	}
	return 0;
}

static void dsi_mailbox_destroy(struct dsi_mailbox *mb)
{
	pthread_cond_destroy(&mb->cond);
	pthread_mutex_destroy(&mb->lock);
}

static void dsi_mailbox_submit(struct dsi_mailbox *mb,
			       const struct cap_frame *frm,
			       const struct dvp_param_row *pr,
			       uint32_t active_row, uint32_t active_h,
			       int lane, double osd_fps)
{
	bool had_old = false;
	struct cap_frame old_frm;

	pthread_mutex_lock(&mb->lock);
	if (mb->has_frame) {
		old_frm = mb->frm;
		had_old = true;
		mb->skipped++;
	}
	mb->frm = *frm;
	mb->pr = *pr;
	mb->active_row = active_row;
	mb->active_h = active_h;
	mb->lane = lane;
	mb->osd_fps = osd_fps;
	mb->has_frame = true;
	pthread_cond_signal(&mb->cond);
	pthread_mutex_unlock(&mb->lock);

	/* Requeue superseded buffer outside mb->lock to avoid lock nesting */
	if (had_old)
		cap_requeue(mb->cap, &old_frm);
}

static void dsi_mailbox_snapshot(struct dsi_mailbox *mb,
				 uint64_t *presented_out,
				 uint64_t *skipped_out)
{
	pthread_mutex_lock(&mb->lock);
	if (presented_out)
		*presented_out = mb->presented;
	if (skipped_out)
		*skipped_out = mb->skipped;
	pthread_mutex_unlock(&mb->lock);
}

static void *dsi_worker_fn(void *arg)
{
	struct dsi_mailbox *mb = (struct dsi_mailbox *)arg;

	for (;;) {
		struct cap_frame frm;
		struct dvp_param_row pr;
		uint32_t active_row, active_h;
		int lane;
		double osd_fps;

		pthread_mutex_lock(&mb->lock);
		while (!mb->has_frame && !mb->stop)
			pthread_cond_wait(&mb->cond, &mb->lock);
		if (g_stop || (!mb->has_frame && mb->stop)) {
			pthread_mutex_unlock(&mb->lock);
			break;
		}
		frm = mb->frm;
		pr = mb->pr;
		active_row = mb->active_row;
		active_h = mb->active_h;
		lane = mb->lane;
		osd_fps = mb->osd_fps;
		mb->has_frame = false;
		pthread_mutex_unlock(&mb->lock);

		const uint8_t *img_y = frm.data + (size_t)active_row * mb->cap->stride;
		const uint8_t *img_uv = NULL;
		if (mb->cap->layout == DVP_LAYOUT_NV12 || mb->cap->layout == DVP_LAYOUT_NV21) {
			size_t uv_base_off = (size_t)mb->cap->stride * mb->cap->height;
			size_t uv_act_off = (size_t)(active_row / 2U) * mb->cap->stride;
			if (uv_base_off + uv_act_off + (size_t)(active_h / 2U) * mb->cap->stride <= frm.size)
				img_uv = frm.data + uv_base_off + uv_act_off;
		}

		/* Step 1: Convert & scale active frame into /dev/fb2 back-buffer */
		uint32_t next_buf = 0;
		uint64_t t_ren0 = mono_ns();
		int rc = dsi_render_backbuf(mb->dsi, img_y, mb->cap->stride,
					    img_uv, mb->cap->stride,
					    mb->cap->width, active_h,
					    mb->cap->layout, lane,
					    &pr, osd_fps, &next_buf);
		uint64_t t_ren1 = mono_ns();

		/*
		 * Step 2: Immediately return the capture DMA buffer to VIC0/V4L2
		 * BEFORE FBIOPAN_DISPLAY sleeps waiting on DPU VSYNC.
		 */
		cap_requeue(mb->cap, &frm);

		if (rc != 0)
			continue;

		uint64_t ren_ns = t_ren1 - t_ren0;
		if (g_stop) {
			pthread_mutex_lock(&mb->lock);
			mb->render_ns_sum += ren_ns;
			if (ren_ns > mb->render_ns_max)
				mb->render_ns_max = ren_ns;
			mb->render_cnt++;
			pthread_mutex_unlock(&mb->lock);
			continue;
		}

		/* Step 3: Atomic back-buffer flip (waits for DPU VSYNC) */
		uint64_t t_flp0 = mono_ns();
		int frc = dsi_flip_backbuf(mb->dsi, next_buf);
		uint64_t t_flp1 = mono_ns();

		pthread_mutex_lock(&mb->lock);
		mb->render_ns_sum += ren_ns;
		if (ren_ns > mb->render_ns_max)
			mb->render_ns_max = ren_ns;
		mb->render_cnt++;
		if (frc == 0) {
			uint64_t flp_ns = t_flp1 - t_flp0;
			mb->flip_ns_sum += flp_ns;
			if (flp_ns > mb->flip_ns_max)
				mb->flip_ns_max = flp_ns;
			mb->flip_cnt++;
			mb->presented++;
			if (mb->first_present_ns == 0U)
				mb->first_present_ns = t_flp1;
			mb->last_present_ns = t_flp1;
		}
		pthread_mutex_unlock(&mb->lock);
	}

	return NULL;
}

/* --------------------------------------------------------------------------
 * Sysfs Timing / Hardware Register Diagnostics (called before CMD_power_off!)
 * -------------------------------------------------------------------------- */
static void print_hw_timing_diagnostics(const struct cap_ctx *cap, bool dsi_active,
					bool verbose)
{
	char buf[4096];

	if (cap->backend == BACKEND_VIC && strstr(cap->dev_path, "vic0") != NULL) {
		if (read_sysfs_text("/sys/vic0/show_frm_cnt", buf, sizeof(buf))) {
			printf("[vio_test] /sys/vic0/show_frm_cnt:\n%s", buf);
			if (buf[0] && buf[strlen(buf) - 1] != '\n')
				printf("\n");
		}
		/* Only dump registers while VIC0 is powered on (safe with patched hal/vic.c) */
		if (verbose && cap->powered &&
		    read_sysfs_text("/sys/vic0/dump_vic_reg", buf, sizeof(buf))) {
			printf("[vio_test] /sys/vic0/dump_vic_reg (key DVP/DMA regs):\n");
			char *saveptr = NULL;
			for (char *line = strtok_r(buf, "\n", &saveptr);
			     line != NULL;
			     line = strtok_r(NULL, "\n", &saveptr)) {
				if (strstr(line, "VIC_RESOLUTION") ||
				    strstr(line, "VIC_INPUT_INTF") ||
				    strstr(line, "VIC_INPUT_DVP") ||
				    strstr(line, "VIC_IN_HOR_PARA0") ||
				    strstr(line, "VIC_VC_CONTROL_CH0_") ||
				    strstr(line, "VIC_CONTROL_DELAY") ||
				    strstr(line, "VIC_INT_STA") ||
				    strstr(line, "VIC_DMA_CONFIGURE") ||
				    strstr(line, "VIC_DMA_RESOLUTION") ||
				    strstr(line, "DMA_Y_CH_LINE_STRIDE")) {
					printf("  %s\n", line);
				}
			}
		}
	}

	if (dsi_active &&
	    read_sysfs_text("/sys/module/soc_fb/parameters/tft_underrun_count",
			    buf, sizeof(buf))) {
		printf("[vio_test] soc_fb tft_underrun_count = %s", buf);
		if (buf[0] && buf[strlen(buf) - 1] != '\n')
			printf("\n");
	}
}

/* --------------------------------------------------------------------------
 * CLI Usage & Parsing
 * -------------------------------------------------------------------------- */
static void print_usage(const char *prog)
{
	printf(
		"Usage: %s [options]\n"
		"\n"
		"X2000H Mini-Lite DVP Camera Capture, Private-Data Parser & DSI/UVC Output\n"
		"\n"
		"Capture Options:\n"
		"  -d, --dev <path>          Capture device (default: auto /dev/vic0 -> /dev/cim -> /dev/video20)\n"
		"  -b, --backend <mode>      Capture backend: auto | vic | v4l2 (default: auto)\n"
		"  -n, --frames <N>          Capture N frames (0 = continuous until Ctrl-C, default: 0)\n"
		"  -t, --seconds <S>         Run for S seconds (0 = unlimited, default: 0)\n"
		"      --img-row-offset <N>  Active 640x512 start row: auto | 0 | 4 (default: auto)\n"
		"\n"
		"DSI Display & UVC Mirror Options (live /dev/fb2 -> auto-mirrored by uvc_test):\n"
		"      --dsi                 Enable live DSI /dev/fb2 output (default: ON)\n"
		"      --no-dsi              Disable DSI output (headless capture/diagnostics only)\n"
		"      --fb-dev <path>       DSI framebuffer node (default: /dev/fb2)\n"
		"      --fit <mode>          DSI scale fit: stretch (960x720) | aspect (900x720) (default: stretch)\n"
		"      --osd                 Draw hot/cold crosshairs & private-data telemetry bar on DSI\n"
		"      --yuv-range <mode>    BT.601 YUV->RGB range: full | limited (default: full)\n"
		"      --blank-on-exit       Power down /dev/fb2 on exit (default: keep last frame)\n"
		"\n"
		"Private-Data & Timing Diagnostics:\n"
		"      --hexdump-param [B]   Hexdump first B bytes (default 128) of rows 0..3 & 512 on frame 1\n"
		"      --scan-all            Enable full-frame scan for test magic if top rows miss\n"
		"      --check-timing        Print VIC0 latched ISR counters, FPS, jitter & seq continuity\n"
		"      --dump-raw <path>     Save first full 640x516 frame to file\n"
		"      --dump-param <path>   Save first 4 parameter rows (rows 0..3) to file\n"
		"      --dump-img <path>     Save first stripped 640x512 active image to file\n"
		"      --print-every <N>     Print parsed private data every N frames\n"
		"      --json                Emit final summary as single-line JSON\n"
		"  -v, --verbose             Verbose output (includes VIC register summary on --check-timing)\n"
		"  -q, --quiet               Suppress per-frame logs\n"
		"  -h, --help                Show this help\n",
		prog);
}

static int parse_args(int argc, char **argv, struct app_opts *o)
{
	enum {
		OPT_DSI = 1000,
		OPT_NO_DSI,
		OPT_FB_DEV,
		OPT_FIT,
		OPT_OSD,
		OPT_YUV_RANGE,
		OPT_BLANK_EXIT,
		OPT_IMG_ROW_OFF,
		OPT_HEXDUMP,
		OPT_SCAN_ALL,
		OPT_CHECK_TIMING,
		OPT_DUMP_RAW,
		OPT_DUMP_PARAM,
		OPT_DUMP_IMG,
		OPT_PRINT_EVERY,
		OPT_JSON,
	};

	static const struct option long_opts[] = {
		{ "dev",            required_argument, NULL, 'd' },
		{ "backend",        required_argument, NULL, 'b' },
		{ "frames",         required_argument, NULL, 'n' },
		{ "seconds",        required_argument, NULL, 't' },
		{ "dsi",            no_argument,       NULL, OPT_DSI },
		{ "no-dsi",         no_argument,       NULL, OPT_NO_DSI },
		{ "fb-dev",         required_argument, NULL, OPT_FB_DEV },
		{ "fit",            required_argument, NULL, OPT_FIT },
		{ "osd",            no_argument,       NULL, OPT_OSD },
		{ "yuv-range",      required_argument, NULL, OPT_YUV_RANGE },
		{ "blank-on-exit",  no_argument,       NULL, OPT_BLANK_EXIT },
		{ "img-row-offset", required_argument, NULL, OPT_IMG_ROW_OFF },
		{ "hexdump-param",  optional_argument, NULL, OPT_HEXDUMP },
		{ "scan-all",       no_argument,       NULL, OPT_SCAN_ALL },
		{ "check-timing",   no_argument,       NULL, OPT_CHECK_TIMING },
		{ "dump-raw",       required_argument, NULL, OPT_DUMP_RAW },
		{ "dump-param",     required_argument, NULL, OPT_DUMP_PARAM },
		{ "dump-img",       required_argument, NULL, OPT_DUMP_IMG },
		{ "print-every",    required_argument, NULL, OPT_PRINT_EVERY },
		{ "json",           no_argument,       NULL, OPT_JSON },
		{ "verbose",        no_argument,       NULL, 'v' },
		{ "quiet",          no_argument,       NULL, 'q' },
		{ "help",           no_argument,       NULL, 'h' },
		{ NULL,             0,                 NULL, 0 }
	};

	memset(o, 0, sizeof(*o));
	o->backend = BACKEND_AUTO;
	o->v4l2_width = 640U;
	o->v4l2_height = 516U;
	o->v4l2_fourcc = V4L2_PIX_FMT_UYVY;
	o->dsi_enable = true;
	snprintf(o->fb_dev, sizeof(o->fb_dev), "/dev/fb2");
	o->fit = DSI_FIT_STRETCH;
	o->full_range = true;
	o->img_row_offset = -1;
	o->hexdump_bytes = 128U;
	o->print_every = 25U;

	int c;
	while ((c = getopt_long(argc, argv, "d:b:n:t:vqh", long_opts, NULL)) != -1) {
		switch (c) {
		case 'd':
			snprintf(o->dev_path, sizeof(o->dev_path), "%s", optarg);
			break;
		case 'b':
			if (strcmp(optarg, "auto") == 0)
				o->backend = BACKEND_AUTO;
			else if (strcmp(optarg, "vic") == 0 || strcmp(optarg, "cim") == 0)
				o->backend = BACKEND_VIC;
			else if (strcmp(optarg, "v4l2") == 0)
				o->backend = BACKEND_V4L2;
			else {
				fprintf(stderr, "Invalid --backend '%s'\n", optarg);
				return -1;
			}
			break;
		case 'n':
			o->max_frames = (uint32_t)strtoul(optarg, NULL, 0);
			break;
		case 't':
			o->max_seconds = strtod(optarg, NULL);
			break;
		case OPT_DSI:
			o->dsi_enable = true;
			break;
		case OPT_NO_DSI:
			o->dsi_enable = false;
			break;
		case OPT_FB_DEV:
			snprintf(o->fb_dev, sizeof(o->fb_dev), "%s", optarg);
			break;
		case OPT_FIT:
			if (strcmp(optarg, "stretch") == 0)
				o->fit = DSI_FIT_STRETCH;
			else if (strcmp(optarg, "aspect") == 0)
				o->fit = DSI_FIT_ASPECT;
			else {
				fprintf(stderr, "Invalid --fit '%s' (use stretch|aspect)\n", optarg);
				return -1;
			}
			break;
		case OPT_OSD:
			o->osd_enable = true;
			break;
		case OPT_YUV_RANGE:
			if (strcmp(optarg, "full") == 0)
				o->full_range = true;
			else if (strcmp(optarg, "limited") == 0)
				o->full_range = false;
			else {
				fprintf(stderr, "Invalid --yuv-range '%s' (use full|limited)\n", optarg);
				return -1;
			}
			break;
		case OPT_BLANK_EXIT:
			o->blank_on_exit = true;
			break;
		case OPT_IMG_ROW_OFF:
			if (strcmp(optarg, "auto") == 0)
				o->img_row_offset = -1;
			else
				o->img_row_offset = atoi(optarg);
			break;
		case OPT_HEXDUMP:
			o->hexdump_param = true;
			if (optarg && optarg[0])
				o->hexdump_bytes = (uint32_t)strtoul(optarg, NULL, 0);
			if (o->hexdump_bytes == 0U)
				o->hexdump_bytes = 128U;
			break;
		case OPT_SCAN_ALL:
			o->scan_all = true;
			break;
		case OPT_CHECK_TIMING:
			o->check_timing = true;
			break;
		case OPT_DUMP_RAW:
			snprintf(o->dump_raw_path, sizeof(o->dump_raw_path), "%s", optarg);
			break;
		case OPT_DUMP_PARAM:
			snprintf(o->dump_param_path, sizeof(o->dump_param_path), "%s", optarg);
			break;
		case OPT_DUMP_IMG:
			snprintf(o->dump_img_path, sizeof(o->dump_img_path), "%s", optarg);
			break;
		case OPT_PRINT_EVERY:
			o->print_every = (uint32_t)strtoul(optarg, NULL, 0);
			if (o->print_every == 0U)
				o->print_every = 1U;
			o->print_every_explicit = true;
			break;
		case OPT_JSON:
			o->json_out = true;
			break;
		case 'v':
			o->verbose = true;
			break;
		case 'q':
			o->quiet = true;
			break;
		case 'h':
			print_usage(argv[0]);
			return 1;
		default:
			print_usage(argv[0]);
			return -1;
		}
	}

	if (!o->print_every_explicit && o->max_frames > 0 && o->max_frames <= 10)
		o->print_every = 1U;

	return 0;
}

static void print_param_line(uint64_t cap_idx, const struct dvp_param_row *pr,
			     double fps, bool dsi_active, double dsi_fps,
			     uint64_t dsi_skipped, uint32_t active_row)
{
	char dsi_tag[64];

	if (dsi_active) {
		snprintf(dsi_tag, sizeof(dsi_tag), " dsi=%.2f(skip=%" PRIu64 ")",
			 dsi_fps, dsi_skipped);
	} else {
		dsi_tag[0] = '\0';
	}

	if (!pr->found) {
		printf("[vio_test] frm=#%" PRIu64 " fps=%.2f%s param=NOT_FOUND (active_row=%u)\n",
		       cap_idx, fps, dsi_tag, active_row);
		return;
	}

	printf("[vio_test] frm=#%" PRIu64 " fps=%.2f%s row=%d lane=%d%s pkt=%uB seq=%u "
	       "hot=(%u,%u) cold=(%u,%u) opt=%ux%u shutter=%u/%u "
	       "fpa=%d board=%d nuc=%u/%u blind=%u upd=%u sharp=%" PRIu64 " csum=0x%02x(%s)\n",
	       cap_idx, fps, dsi_tag, pr->row, pr->lane,
	       pr->is_test_magic ? "(TEST)" : "",
	       (unsigned)pr->pkt_format,
	       pr->frame_seq,
	       pr->hot_x, pr->hot_y,
	       pr->cold_x, pr->cold_y,
	       pr->optical_w, pr->optical_h,
	       pr->auto_shutter_en, pr->can_shutter,
	       (int)pr->fpa_temp, (int)pr->board_temp,
	       pr->nuc_mean_before, pr->nuc_mean_after,
	       pr->blind_done, pr->fpga_upd_state,
	       pr->sharpness, pr->checksum,
	       pr->checksum_valid ? "OK" : "raw");
}

/* --------------------------------------------------------------------------
 * Main
 * -------------------------------------------------------------------------- */
int main(int argc, char **argv)
{
	struct app_opts opts;
	struct cap_ctx cap;
	struct dsi_ctx dsi;
	bool dsi_active = false;
	int rc;

	rc = parse_args(argc, argv, &opts);
	if (rc > 0)
		return 0;
	if (rc < 0)
		return 1;

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGPIPE, SIG_IGN);

	memset(&cap, 0, sizeof(cap));
	cap.fd = -1;
	if (pthread_mutex_init(&cap.qbuf_lock, NULL) == 0)
		cap.qbuf_lock_init = true;
	memset(&dsi, 0, sizeof(dsi));
	dsi.fd = -1;

	if (cap_select_device(&cap, &opts) < 0) {
		cap_close(&cap);
		return 1;
	}

	if (cap.backend == BACKEND_VIC) {
		if (cap_open_vic(&cap) < 0) {
			cap_close(&cap);
			return 1;
		}
	} else {
		if (cap_open_v4l2(&cap, &opts) < 0) {
			cap_close(&cap);
			return 1;
		}
	}

	char fcc_str[5];
	fourcc_to_str(cap.fourcc, fcc_str);

	if (!opts.quiet) {
		printf("[vio_test] Capture: %s (%s) sensor='%s' %ux%u fmt=%s(%s) stride=%u frame_size=%u\n",
		       cap.dev_path,
		       (cap.backend == BACKEND_VIC) ? "vic/cim" : "v4l2",
		       cap.sensor_name, cap.width, cap.height, fcc_str,
		       dvp_layout_name(cap.layout), cap.stride, cap.frame_size);
	}

	if (opts.dsi_enable) {
		if (dsi_open(&dsi, opts.fb_dev, opts.fit, opts.full_range, opts.osd_enable) == 0) {
			dsi_active = true;
			if (!opts.quiet) {
#if defined(__mips_msa)
				const char *simd_mode = "msa-simd";
#else
				const char *simd_mode = "scalar";
#endif
				printf("[vio_test] DSI output: %s (%ux%u %ubpp, %u bufs, %s, %s, async-thread, fit=%s, osd=%s) -> auto-mirrored by uvc_test\n",
				       dsi.dev_path, dsi.width, dsi.height, dsi.bpp, dsi.num_bufs,
				       dsi.double_buffered ? "double-buf" : "single-buf",
				       simd_mode,
				       (opts.fit == DSI_FIT_ASPECT) ? "aspect" : "stretch",
				       opts.osd_enable ? "on" : "off");
			}
		} else {
			fprintf(stderr, "[vio_test] WARN: DSI output unavailable; continuing headless capture\n");
		}
	}

	if (cap_start(&cap) < 0) {
		if (dsi_active)
			dsi_close(&dsi, opts.blank_on_exit);
		cap_close(&cap);
		return 1;
	}

	struct dsi_mailbox mb;
	pthread_t dsi_tid;
	bool dsi_thread_started = false;
	if (dsi_active) {
		if (dsi_mailbox_init(&mb, &cap, &dsi) != 0) {
			fprintf(stderr, "[vio_test] WARN: failed to init DSI mailbox; continuing headless\n");
			dsi_close(&dsi, opts.blank_on_exit);
			dsi_active = false;
		} else if (pthread_create(&dsi_tid, NULL, dsi_worker_fn, &mb) != 0) {
			fprintf(stderr, "[vio_test] WARN: failed to start DSI thread; continuing headless\n");
			dsi_mailbox_destroy(&mb);
			dsi_close(&dsi, opts.blank_on_exit);
			dsi_active = false;
		} else {
			dsi_thread_started = true;
		}
	}

	/* Run statistics */
	uint64_t frames_ok = 0;
	uint64_t timeouts = 0;
	uint64_t param_found = 0;
	uint64_t param_missed = 0;
	uint64_t seq_gaps = 0;
	uint64_t seq_repeats = 0;
	uint64_t hot_bounds_err = 0;
	bool     have_seq = false;
	uint32_t first_seq = 0;
	uint32_t last_seq = 0;
	int      last_param_row = -1;
	int      last_param_lane = -1;
	bool     dumped_raw = false;
	bool     dumped_param = false;
	bool     dumped_img = false;
	bool     dumped_hex = false;

	uint64_t t_start_ns = mono_ns();
	uint64_t t_first_frm_ns = 0;
	uint64_t t_prev_frm_ns = 0;
	double   dt_min_ms = 1e9;
	double   dt_max_ms = 0.0;
	double   dt_sum_ms = 0.0;
	uint64_t dt_cnt = 0;

	/* Rolling ~1-second windowed instantaneous FPS (capture + DSI) */
	uint64_t win_start_ns = 0;
	uint64_t win_cap_base = 0;
	uint64_t win_dsi_base = 0;
	double   win_cap_fps = 0.0;
	double   win_dsi_fps = 0.0;
	double   disp_cap_fps = 0.0;
	double   disp_dsi_fps = 0.0;
	uint64_t cur_dsi_presented = 0;
	uint64_t cur_dsi_skipped = 0;

	struct dvp_param_row last_pr;
	memset(&last_pr, 0, sizeof(last_pr));
	last_pr.row = -1;

	while (!g_stop) {
		if (opts.max_frames > 0 && frames_ok >= opts.max_frames)
			break;
		if (opts.max_seconds > 0.0) {
			double elapsed = (double)(mono_ns() - t_start_ns) / 1e9;
			if (elapsed >= opts.max_seconds)
				break;
		}

		struct cap_frame frm;
		int r = cap_dequeue(&cap, &frm);
		if (r < 0) {
			if (r == -EINTR || g_stop)
				break;
			if (r == -ETIMEDOUT) {
				timeouts++;
				fprintf(stderr, "[vio_test] WARN: dequeue timeout (%" PRIu64 ")\n", timeouts);
				if (timeouts >= 3U && frames_ok == 0U)
					break;
				continue;
			}
			fprintf(stderr, "[vio_test] ERROR: dequeue failed: %s\n", strerror(-r));
			break;
		}

		uint64_t now_ns = mono_ns();
		if (frames_ok == 0U) {
			t_first_frm_ns = now_ns;
			win_start_ns = now_ns;
			win_cap_base = 1U;
			win_dsi_base = 0U;
		} else {
			double dt_ms = (double)(now_ns - t_prev_frm_ns) / 1e6;
			if (dt_ms < dt_min_ms)
				dt_min_ms = dt_ms;
			if (dt_ms > dt_max_ms)
				dt_max_ms = dt_ms;
			dt_sum_ms += dt_ms;
			dt_cnt++;
		}
		t_prev_frm_ns = now_ns;
		frames_ok++;

		if (frames_ok > 1U) {
			uint64_t win_ns = now_ns - win_start_ns;
			if (win_ns >= 950000000ULL) {
				double win_s = (double)win_ns / 1e9;
				if (dsi_thread_started)
					dsi_mailbox_snapshot(&mb, &cur_dsi_presented, &cur_dsi_skipped);
				win_cap_fps = (double)(frames_ok - win_cap_base) / win_s;
				win_dsi_fps = (double)(cur_dsi_presented - win_dsi_base) / win_s;
				win_start_ns = now_ns;
				win_cap_base = frames_ok;
				win_dsi_base = cur_dsi_presented;
				disp_cap_fps = win_cap_fps;
				disp_dsi_fps = win_dsi_fps;
			} else if (win_cap_fps == 0.0 && win_ns > 1000000ULL) {
				/* Early warmup estimate before the first ~1s window closes */
				double win_s = (double)win_ns / 1e9;
				if (dsi_thread_started)
					dsi_mailbox_snapshot(&mb, &cur_dsi_presented, &cur_dsi_skipped);
				disp_cap_fps = (double)(frames_ok - win_cap_base) / win_s;
				disp_dsi_fps = (double)(cur_dsi_presented - win_dsi_base) / win_s;
			}
		}

		/* 1) Hexdump first frame parameter rows if requested */
		if (opts.hexdump_param && !dumped_hex) {
			dvp_param_hexdump(stdout, frm.data, cap.height, cap.stride,
					  cap.layout, opts.hexdump_bytes);
			dumped_hex = true;
		}

		/* 2) Extract & validate embedded FPGA private data */
		struct dvp_param_row pr;
		bool found = dvp_param_extract(frm.data, cap.width, cap.height,
					       cap.stride, cap.layout,
					       opts.scan_all, &pr);
		uint32_t active_row = dvp_select_active_row(cap.height, &pr, opts.img_row_offset);
		uint32_t active_h = (cap.height >= active_row + DVP_ACTIVE_IMG_H) ?
				    DVP_ACTIVE_IMG_H : (cap.height - active_row);

		if (found) {
			param_found++;
			last_param_row = pr.row;
			last_param_lane = pr.lane;
			last_pr = pr;
			if (!have_seq) {
				first_seq = pr.frame_seq;
				last_seq = pr.frame_seq;
				have_seq = true;
			} else {
				uint32_t delta = pr.frame_seq - last_seq;
				if (delta == 0U)
					seq_repeats++;
				else if (delta != 1U)
					seq_gaps += (uint64_t)(delta - 1U);
				last_seq = pr.frame_seq;
			}
			if (pr.hot_x >= cap.width || pr.hot_y >= active_h)
				hot_bounds_err++;
		} else {
			param_missed++;
		}

		/* 3) Optional file dumps on frame 1 (completed before handing buffer to DSI thread) */
		if (opts.dump_raw_path[0] && !dumped_raw) {
			size_t raw_bytes = (cap.frame_size > 0 && cap.frame_size <= frm.size) ?
					   cap.frame_size : frm.size;
			if (write_file_all(opts.dump_raw_path, frm.data, raw_bytes) && !opts.quiet)
				printf("[vio_test] Dumped raw %ux%u (%zu B) -> %s\n",
				       cap.width, cap.height, raw_bytes, opts.dump_raw_path);
			dumped_raw = true;
		}
		if (opts.dump_param_path[0] && !dumped_param) {
			uint32_t p_start = (active_row == 0U && cap.height >= DVP_ACTIVE_IMG_H + DVP_PARAM_TOP_ROWS) ?
					   DVP_ACTIVE_IMG_H : 0U;
			uint32_t p_rows = (cap.height >= p_start + DVP_PARAM_TOP_ROWS) ?
					  DVP_PARAM_TOP_ROWS : (cap.height - p_start);
			size_t p_bytes = (size_t)p_rows * cap.stride;
			if (write_file_all(opts.dump_param_path,
					   frm.data + (size_t)p_start * cap.stride, p_bytes) &&
			    !opts.quiet)
				printf("[vio_test] Dumped %u param rows (row %u..%u, %zu B) -> %s\n",
				       p_rows, p_start, p_start + p_rows - 1U, p_bytes,
				       opts.dump_param_path);
			dumped_param = true;
		}
		if (opts.dump_img_path[0] && !dumped_img) {
			const uint8_t *img_y = frm.data + (size_t)active_row * cap.stride;
			const uint8_t *img_uv = NULL;
			if (cap.layout == DVP_LAYOUT_NV12 || cap.layout == DVP_LAYOUT_NV21) {
				size_t uv_base_off = (size_t)cap.stride * cap.height;
				size_t uv_act_off = (size_t)(active_row / 2U) * cap.stride;
				if (uv_base_off + uv_act_off + (size_t)(active_h / 2U) * cap.stride <= frm.size)
					img_uv = frm.data + uv_base_off + uv_act_off;
			}
			FILE *fp = fopen(opts.dump_img_path, "wb");
			if (fp) {
				size_t y_bytes = (size_t)active_h * cap.stride;
				size_t total_w = fwrite(img_y, 1, y_bytes, fp);
				if (img_uv) {
					size_t uv_bytes = (size_t)(active_h / 2U) * cap.stride;
					total_w += fwrite(img_uv, 1, uv_bytes, fp);
				}
				fclose(fp);
				if (!opts.quiet)
					printf("[vio_test] Dumped active image %ux%u (row %u..%u, %zu B) -> %s\n",
					       cap.width, active_h, active_row, active_row + active_h - 1U,
					       total_w, opts.dump_img_path);
			}
			dumped_img = true;
		}

		/* 4) Hand frame to asynchronous DSI worker (or requeue immediately if headless) */
		if (dsi_thread_started) {
			int lane = found ? pr.lane : ((cap.layout == DVP_LAYOUT_YUYV) ? 0 : 1);
			dsi_mailbox_submit(&mb, &frm, &pr, active_row, active_h,
					   lane, disp_cap_fps);
		} else {
			cap_requeue(&cap, &frm);
		}

		/* 5) Periodic telemetry print (instantaneous windowed FPS) */
		if (!opts.quiet && (frames_ok == 1U || (frames_ok % opts.print_every) == 0U)) {
			if (dsi_thread_started)
				dsi_mailbox_snapshot(&mb, &cur_dsi_presented, &cur_dsi_skipped);
			print_param_line(frames_ok, &pr, disp_cap_fps,
					 dsi_thread_started, disp_dsi_fps,
					 cur_dsi_skipped, active_row);
			if (frames_ok == 1U && found &&
			    (cap.layout == DVP_LAYOUT_UYVY || cap.layout == DVP_LAYOUT_YUYV)) {
				printf("[vio_test] Wire check: lane=%d (%s), chroma[0..3]=%02x %02x %02x %02x (all_80=%s)\n",
				       pr.lane,
				       (pr.lane == 1) ? "UYVY odd-Y (exact wire order)" :
							"YUYV even-Y (check byte order / 1-clk slip)",
				       pr.chroma_first4[0], pr.chroma_first4[1],
				       pr.chroma_first4[2], pr.chroma_first4[3],
				       pr.chroma_all_80 ? "yes" : "no");
			}
		}
	}

	/*
	 * Race-free shutdown: join DSI thread FIRST so no DMA buffer is accessed
	 * or requeued after CMD_stream_off / munmap, then requeue any leftover
	 * mailbox slot before stopping VIC0/V4L2 stream.
	 */
	uint64_t dsi_presented = 0;
	uint64_t dsi_skipped = 0;
	double   avg_dsi_fps = 0.0;
	double   render_avg_ms = 0.0;
	double   render_max_ms = 0.0;
	double   flip_avg_ms = 0.0;

	if (dsi_thread_started) {
		pthread_mutex_lock(&mb.lock);
		mb.stop = true;
		pthread_cond_broadcast(&mb.cond);
		pthread_mutex_unlock(&mb.lock);

		(void)pthread_join(dsi_tid, NULL);

		if (mb.has_frame) {
			cap_requeue(&cap, &mb.frm);
			mb.has_frame = false;
		}

		dsi_presented = mb.presented;
		dsi_skipped = mb.skipped;
		if (mb.presented > 1U && mb.last_present_ns > mb.first_present_ns) {
			double dsi_span_s = (double)(mb.last_present_ns - mb.first_present_ns) / 1e9;
			if (dsi_span_s > 0.001)
				avg_dsi_fps = (double)(mb.presented - 1U) / dsi_span_s;
		}
		if (mb.render_cnt > 0U)
			render_avg_ms = (double)mb.render_ns_sum / (double)mb.render_cnt / 1e6;
		render_max_ms = (double)mb.render_ns_max / 1e6;
		if (mb.flip_cnt > 0U)
			flip_avg_ms = (double)mb.flip_ns_sum / (double)mb.flip_cnt / 1e6;

		dsi_mailbox_destroy(&mb);
	}

	uint64_t t_stop_begin_ns = mono_ns();
	cap_stop_stream(&cap);
	uint64_t t_stop_end_ns = mono_ns();
	double stop_ms = (double)(t_stop_end_ns - t_stop_begin_ns) / 1e6;

	/* Read VIC0 hardware counters & registers BEFORE CMD_power_off */
	if (opts.check_timing)
		print_hw_timing_diagnostics(&cap, dsi_active, opts.verbose);

	if (dsi_active)
		dsi_close(&dsi, opts.blank_on_exit);
	cap_close(&cap);

	double total_s = (frames_ok > 1U) ? ((double)(t_prev_frm_ns - t_first_frm_ns) / 1e9) : 0.0;
	double avg_fps = (total_s > 0.001) ? ((double)(frames_ok - 1U) / total_s) : 0.0;
	double avg_dt_ms = (dt_cnt > 0U) ? (dt_sum_ms / (double)dt_cnt) : 0.0;
	if (dt_cnt == 0U)
		dt_min_ms = 0.0;

	if (opts.json_out) {
		printf("{\"dev\":\"%s\",\"width\":%u,\"height\":%u,\"layout\":\"%s\","
		       "\"frames\":%" PRIu64 ",\"timeouts\":%" PRIu64 ",\"fps\":%.2f,"
		       "\"dt_min_ms\":%.2f,\"dt_avg_ms\":%.2f,\"dt_max_ms\":%.2f,"
		       "\"param_found\":%" PRIu64 ",\"param_missed\":%" PRIu64 ","
		       "\"param_row\":%d,\"param_lane\":%d,"
		       "\"seq_first\":%u,\"seq_last\":%u,\"seq_gaps\":%" PRIu64 ",\"seq_repeats\":%" PRIu64 ","
		       "\"hot_bounds_err\":%" PRIu64 ",\"dsi_frames\":%" PRIu64 ",\"dsi_skipped\":%" PRIu64 ","
		       "\"dsi_fps\":%.2f,\"render_avg_ms\":%.2f,\"render_max_ms\":%.2f,"
		       "\"flip_avg_ms\":%.2f,\"stop_ms\":%.2f}\n",
		       cap.dev_path, cap.width, cap.height, dvp_layout_name(cap.layout),
		       frames_ok, timeouts, avg_fps, dt_min_ms, avg_dt_ms, dt_max_ms,
		       param_found, param_missed, last_param_row, last_param_lane,
		       first_seq, last_seq, seq_gaps, seq_repeats,
		       hot_bounds_err, dsi_presented, dsi_skipped,
		       avg_dsi_fps, render_avg_ms, render_max_ms,
		       flip_avg_ms, stop_ms);
	} else {
		printf("[vio_test] Summary: frames=%" PRIu64 " timeouts=%" PRIu64 " fps=%.2f "
		       "dt(min/avg/max)=%.2f/%.2f/%.2f ms stop=%.2f ms\n",
		       frames_ok, timeouts, avg_fps, dt_min_ms, avg_dt_ms, dt_max_ms, stop_ms);
		printf("[vio_test] PrivateData: found=%" PRIu64 "/%" PRIu64 " row=%d lane=%d "
		       "seq=%u..%u gaps=%" PRIu64 " repeats=%" PRIu64 " hot_oob=%" PRIu64 "\n",
		       param_found, frames_ok, last_param_row, last_param_lane,
		       first_seq, last_seq, seq_gaps, seq_repeats, hot_bounds_err);
		if (dsi_active) {
			printf("[vio_test] DSI: presented=%" PRIu64 " skipped=%" PRIu64 " dsi_fps=%.2f "
			       "render(avg/max)=%.2f/%.2f ms flip_avg=%.2f ms -> %s (%ux%u, fit=%s)\n",
			       dsi_presented, dsi_skipped, avg_dsi_fps,
			       render_avg_ms, render_max_ms, flip_avg_ms,
			       dsi.dev_path, dsi.width, dsi.height,
			       (opts.fit == DSI_FIT_ASPECT) ? "aspect" : "stretch");
		}
	}

	return (frames_ok > 0U) ? 0 : 2;
}
