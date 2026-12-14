// v4l2-relay: libcamerasrc -> appsink -> libswscale -> v4l2loopback
//
// The GStreamer v4l2sink path stalls after one frame with libcamerasrc on
// this stack (dmabuf/lifetime interaction).  This bridge takes RGBA samples
// from an appsink, converts them to the RGB24 the loopback/browser wants, and
// copies them into its own V4L2 output buffers on /dev/videoN, which is the
// path v4l2sink itself uses for videotestsrc and which works.
//
// It also owns exposure and (rear) focus through erhai-cam-core — the same
// AE/AF loops ErhaiCam runs — because libcamera has no sensor helper for
// either sensor and its IPA AGC can only apply software gain.  The core
// writes the sensors' integration-time/VTS registers and the cn3927 lens
// directly, exactly like ErhaiCam.
//
// Build (from tmp/camera-browser):
//   gcc -O2 -Wall -o v4l2-relay v4l2-relay.c erhai-cam-core.c
//       -I../../oneplus-erhai-ubuntu/main/oneplus-erhai-erhaicam/src
//       $(pkg-config --cflags --libs gstreamer-1.0 gstreamer-app-1.0 libswscale) -lm
//
// Run (front camera):
//   ./v4l2-relay --device /dev/video10 --width 1628 --height 1224
//     --camera /base/soc@0/geniqup@8c0000/i2c@884000/camera-sensor@10
//
// The loopback device must be created by the v4l2loopback module first.

#include <gst/gst.h>
#include <gst/app/gstappsink.h>

#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>

#include <linux/videodev2.h>

#include "erhai-cam-core.h"

#ifndef V4L2_CID_KEEP_FORMAT
#define V4L2_CID_KEEP_FORMAT 0x0098f900
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

struct outbuf {
	void *start;
	size_t length;
};

static int v4l2_fd = -1;
static struct outbuf outbufs[8];
static unsigned int n_outbufs;
static GMainLoop *main_loop;
static volatile sig_atomic_t stop_requested;
static unsigned long frame_count;
static struct SwsContext *sws;
static unsigned int out_w, out_h;

/* On-demand camera: the libcamera pipeline is only started while some other
 * process holds the loopback device open (a browser capturing from it).  The
 * relay never keeps the real sensor busy, so erhai-cam and every other
 * libcamera client work whenever no consumer is attached. */
static GstElement *gst_pipeline;
static gboolean pipeline_playing;
static const char *device_path;
static gint64 next_start_us;
static const char *camera_file;
static const char *camera_default;
static char camera_kind[16];
static gboolean no_ae;
static gboolean no_af;

/* Consumer detection.  Sweeping /proc (consumers_of) costs ~22 ms of system
 * time per pass - 26k readlinkat, measured with strace on 2026-12-14 - and it
 * ran 2.5x/s per relay, i.e. ~2 % of a core on each of the two relays for a
 * camera nobody had open (42 s CPU in 32 min).  inotify on the loopback node
 * answers the same question for free: the kernel reports every open/close as
 * an event and the 400 ms tick only drains the queue.  The sweep stays, but
 * only as the startup/lost-watch decision and a slow correction pass. */
#define CONSUMER_RESCAN_S 30
static int inotify_fd = -1;
static int consumer_count;
static gboolean consumer_rescan;
static gint64 consumer_rescan_us;

/* AE/AF: the shared ErhaiCam core drives the sensor and the rear lens from
 * the frames this relay already maps.  No helper process, no FIFO. */
static struct erhai_sensor *sensor;
static struct erhai_lens *lens;
static struct erhai_ae ae;
static struct erhai_af af;
static uint8_t stats_gray[ERHAI_STATS_W * ERHAI_STATS_H];
static gboolean camera_attached;
static gboolean exposure_probed;
static int exposure_probe_tries;
/* AF runs at the mode table's frame (both sensors ~30 fps since 2026-12-09)
 * with the AE frozen, so a full coarse+fine sweep takes well under a second.
 * The sharpness metric is relative, so the same sweep locks the same focus as
 * a brighter frame.  In low light the AE ladder may have lengthened the frame;
 * af_prepare_sweep returns to the base frame first. */
static gboolean af_sweep_prepared;

static const char *camera_for_kind(const char *kind);
static int read_kind(char *buf, size_t len, const char *path);
static int pipeline_build(const char *camera);
static void pipeline_destroy(void);
static void camera_attach(void);
static void camera_detach(void);
static void af_prepare_sweep(void);

static void on_signal(int sig)
{
	(void)sig;
	stop_requested = 1;
	if (main_loop)
		g_main_loop_quit(main_loop);
}

static int xioctl(int fd, unsigned long request, void *arg)
{
	int r;

	do {
		r = ioctl(fd, request, arg);
	} while (r == -1 && errno == EINTR);
	return r;
}

static int v4l2_output_init(const char *device, unsigned int width,
			    unsigned int height)
{
	struct v4l2_format fmt;
	struct v4l2_requestbuffers req;
	enum v4l2_buf_type type;
	unsigned int i;

	v4l2_fd = open(device, O_RDWR | O_NONBLOCK);
	if (v4l2_fd < 0) {
		fprintf(stderr, "open %s: %s\n", device, strerror(errno));
		return -1;
	}

	/* The loopback keeps the last format while a previous opener is still
	 * attached (keep_format is a device-wide control), so S_FMT can come
	 * back with the old size.  Retry until the requested size sticks and
	 * never trust a size we did not get. */
	{
		unsigned int attempt;

		for (attempt = 0; attempt < 10; attempt++) {
			struct v4l2_control ctrl;

			memset(&ctrl, 0, sizeof(ctrl));
			ctrl.id = V4L2_CID_KEEP_FORMAT;
			ctrl.value = 0;
			xioctl(v4l2_fd, VIDIOC_S_CTRL, &ctrl);

			memset(&fmt, 0, sizeof(fmt));
			fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
			fmt.fmt.pix.width = width;
			fmt.fmt.pix.height = height;
			fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_RGB24;
			fmt.fmt.pix.field = V4L2_FIELD_NONE;
			fmt.fmt.pix.bytesperline = width * 3;
			fmt.fmt.pix.sizeimage = width * height * 3;
			if (xioctl(v4l2_fd, VIDIOC_S_FMT, &fmt) < 0) {
				fprintf(stderr, "VIDIOC_S_FMT: %s\n",
					strerror(errno));
				return -1;
			}
			if (fmt.fmt.pix.width == width &&
			    fmt.fmt.pix.height == height &&
			    fmt.fmt.pix.pixelformat == V4L2_PIX_FMT_RGB24)
				break;
			fprintf(stderr,
				"output kept %ux%u, wanted %ux%u, retrying\n",
				fmt.fmt.pix.width, fmt.fmt.pix.height,
				width, height);
			usleep(200000);
		}
		if (fmt.fmt.pix.width != width ||
		    fmt.fmt.pix.height != height ||
		    fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_RGB24) {
			fprintf(stderr,
				"cannot set output %ux%u RGB24 (got %ux%u %c%c%c%c)\n",
				width, height, fmt.fmt.pix.width,
				fmt.fmt.pix.height,
				fmt.fmt.pix.pixelformat & 0xff,
				(fmt.fmt.pix.pixelformat >> 8) & 0xff,
				(fmt.fmt.pix.pixelformat >> 16) & 0xff,
				(fmt.fmt.pix.pixelformat >> 24) & 0xff);
			return -1;
		}
	}
	fprintf(stderr, "output %ux%u fourcc=%c%c%c%c size=%u\n",
		fmt.fmt.pix.width, fmt.fmt.pix.height,
		fmt.fmt.pix.pixelformat & 0xff,
		(fmt.fmt.pix.pixelformat >> 8) & 0xff,
		(fmt.fmt.pix.pixelformat >> 16) & 0xff,
		(fmt.fmt.pix.pixelformat >> 24) & 0xff,
		fmt.fmt.pix.sizeimage);

	memset(&req, 0, sizeof(req));
	req.count = 4;
	req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	req.memory = V4L2_MEMORY_MMAP;
	if (xioctl(v4l2_fd, VIDIOC_REQBUFS, &req) < 0) {
		fprintf(stderr, "VIDIOC_REQBUFS: %s\n", strerror(errno));
		return -1;
	}
	if (req.count < 2) {
		fprintf(stderr, "only %u output buffers\n", req.count);
		return -1;
	}
	n_outbufs = req.count;

	for (i = 0; i < n_outbufs; i++) {
		struct v4l2_buffer buf;

		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = i;
		if (xioctl(v4l2_fd, VIDIOC_QUERYBUF, &buf) < 0) {
			fprintf(stderr, "VIDIOC_QUERYBUF %u: %s\n", i,
				strerror(errno));
			return -1;
		}
		outbufs[i].length = buf.length;
		outbufs[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE,
					MAP_SHARED, v4l2_fd, buf.m.offset);
		if (outbufs[i].start == MAP_FAILED) {
			fprintf(stderr, "mmap %u: %s\n", i, strerror(errno));
			return -1;
		}
		if (xioctl(v4l2_fd, VIDIOC_QBUF, &buf) < 0) {
			fprintf(stderr, "VIDIOC_QBUF %u: %s\n", i,
				strerror(errno));
			return -1;
		}
	}

	type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	if (xioctl(v4l2_fd, VIDIOC_STREAMON, &type) < 0) {
		fprintf(stderr, "VIDIOC_STREAMON: %s\n", strerror(errno));
		return -1;
	}

	{
		struct v4l2_control ctrl;

		memset(&ctrl, 0, sizeof(ctrl));
		ctrl.id = V4L2_CID_KEEP_FORMAT;
		ctrl.value = 1;
		if (xioctl(v4l2_fd, VIDIOC_S_CTRL, &ctrl) < 0)
			fprintf(stderr, "keep_format: %s\n", strerror(errno));
	}

	return 0;
}

static void v4l2_output_fini(void)
{
	enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	unsigned int i;

	if (v4l2_fd < 0)
		return;
	xioctl(v4l2_fd, VIDIOC_STREAMOFF, &type);
	for (i = 0; i < n_outbufs; i++) {
		if (outbufs[i].start && outbufs[i].start != MAP_FAILED)
			munmap(outbufs[i].start, outbufs[i].length);
	}
	close(v4l2_fd);
	v4l2_fd = -1;
}

static enum erhai_sensor_id sensor_id_for_kind(const char *kind)
{
	if (!strcmp(kind, "rear"))
		return ERHAI_SENSOR_REAR;
	return ERHAI_SENSOR_FRONT;
}

/* <config>/erhai/erhaicam.conf [lowlight] front|rear: mean-luma gate for the
 * low-light VTS ladder (0..1; higher = ladder sooner = brighter but lower
 * fps).  Read on every camera attach, so an edited file applies to the next
 * stream without restarting the unit. */
static double lowlight_luma_from_config(const char *kind)
{
	const char *key = strcmp(kind, "rear") ? "front" : "rear";
	double value = ERHAI_LOWLIGHT_LUMA_DEFAULT;
	gchar *path = g_build_filename(g_get_user_config_dir(), "erhai",
				       "erhaicam.conf", NULL);
	GKeyFile *kf = g_key_file_new();

	if (g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
		gchar *text = g_key_file_get_string(kf, "lowlight", key, NULL);

		if (text) {
			char *end = NULL;
			double parsed = g_ascii_strtod(text, &end);

			if (end && *end == '\0' && parsed >= 0.0 && parsed <= 1.0)
				value = parsed;
			g_free(text);
		}
	}
	g_key_file_unref(kf);
	g_free(path);
	return value;
}

/* Put the sensor back at the mode table's shortest frame and max exposure
 * before a sweep.  The AE is frozen while af.mode == SWEEP (see
 * on_new_sample), so the focus scores are measured at one constant exposure
 * and the sweep stays at the sensor's base frame rate. */
static void af_prepare_sweep(void)
{
	if (!sensor)
		return;
	if (erhai_sensor_vts(sensor) != erhai_sensor_vts_default(sensor)) {
		if (erhai_sensor_set_vts(sensor,
					 erhai_sensor_vts_default(sensor)))
			fprintf(stderr, "relay: AF: base frame %d lines\n",
				erhai_sensor_vts_default(sensor));
	}
	if (erhai_sensor_set_exposure(sensor,
				      erhai_sensor_max_lines(sensor))) {
		ae.exposure = erhai_sensor_max_lines(sensor);
		ae.settle = 2;
		ae.stride = 0;
	}
}

/* The libcamera stream is running: attach the sensor the CURRENT pipeline
 * streams from and put its register state in step with the controller.  A
 * stream start reloads the driver's mode table, so VTS is back at its default
 * and the integration time must be re-asserted (ErhaiCam does the same). */
static void camera_attach(void)
{
	enum erhai_sensor_id id = sensor_id_for_kind(camera_kind);
	int lines = 0;

	camera_attached = TRUE;
	erhai_ae_init(&ae);
	ae.lowlight_luma = lowlight_luma_from_config(camera_kind);
	erhai_af_init(&af);
	ae.enabled = !no_ae;
	af.enabled = !no_af;
	af_sweep_prepared = FALSE;

	sensor = erhai_sensor_open(id);
	if (!sensor) {
		fprintf(stderr, "relay: no %s sensor; AE disabled\n",
			id == ERHAI_SENSOR_REAR ? "rear" : "front");
		return;
	}
	exposure_probed = FALSE;
	exposure_probe_tries = 0;
	ae.exposure = erhai_sensor_ae_max(sensor);
	if (erhai_sensor_read_exposure(sensor, &lines)) {
		ae.exposure = lines;
		exposure_probed = TRUE;
	}
	erhai_sensor_set_vts(sensor, erhai_sensor_vts_default(sensor));
	/* Only re-assert a value we actually read: if the first read raced the
	 * sensor's power-up, leave the mode-table value alone and let the
	 * retry in on_new_sample() pick it up before the first AE step. */
	if (exposure_probed)
		erhai_sensor_set_exposure(sensor, ae.exposure);
	ae.settle = 2;
	fprintf(stderr, "relay: AE on %s (%d lines, frame %d)\n",
		erhai_sensor_name(sensor), ae.exposure,
		erhai_sensor_vts(sensor));

	if (id == ERHAI_SENSOR_REAR && af.enabled) {
		lens = erhai_lens_open();
		if (lens) {
			af_prepare_sweep();
			erhai_af_start(&af, lens);
			af_sweep_prepared = TRUE;
			fprintf(stderr, "relay: AF sweep at base frame %d\n",
				erhai_sensor_vts(sensor));
		}
	}
}

static void camera_detach(void)
{
	af_sweep_prepared = FALSE;
	if (lens) {
		erhai_lens_close(lens);
		lens = NULL;
	}
	if (sensor) {
		erhai_sensor_close(sensor);
		sensor = NULL;
	}
	camera_attached = FALSE;
}

static GstFlowReturn on_new_sample(GstAppSink *sink, gpointer user_data)
{
	struct v4l2_buffer vb;
	GstSample *sample;
	GstBuffer *buffer;
	GstMapInfo map;
	size_t copy_len;

	(void)user_data;
	if (stop_requested)
		return GST_FLOW_EOS;

	sample = gst_app_sink_pull_sample(sink);
	if (!sample)
		return GST_FLOW_ERROR;
	buffer = gst_sample_get_buffer(sample);
	if (!buffer || !gst_buffer_map(buffer, &map, GST_MAP_READ)) {
		gst_sample_unref(sample);
		return GST_FLOW_OK;
	}

	memset(&vb, 0, sizeof(vb));
	vb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	vb.memory = V4L2_MEMORY_MMAP;
	if (xioctl(v4l2_fd, VIDIOC_DQBUF, &vb) < 0) {
		/* No free loopback buffer (no consumer yet): drop. */
		if (frame_count < 20)
			fprintf(stderr, "sample %lu dropped (dq: %s)\n",
				frame_count, strerror(errno));
		gst_buffer_unmap(buffer, &map);
		gst_sample_unref(sample);
		return GST_FLOW_OK;
	}
	if (frame_count < 20)
		fprintf(stderr, "sample %lu dq=%u size=%zu\n",
			frame_count, vb.index, map.size);

	{
		const uint8_t *src_data[4] = { map.data, NULL, NULL, NULL };
		int src_stride[4] = { (int)(out_w * 4), 0, 0, 0 };
		uint8_t *dst_data[4] = {
			outbufs[vb.index].start, NULL, NULL, NULL
		};
		int dst_stride[4] = { (int)(out_w * 3), 0, 0, 0 };
		size_t needed = (size_t)out_w * out_h * 3;

		/* Never write past the loopback buffer. */
		if (map.size < (size_t)out_w * out_h * 4 ||
		    needed > outbufs[vb.index].length) {
			fprintf(stderr,
				"size mismatch: sample %zu, buffer %zu, need %zu\n",
				map.size, outbufs[vb.index].length, needed);
			gst_buffer_unmap(buffer, &map);
			gst_sample_unref(sample);
			xioctl(v4l2_fd, VIDIOC_QBUF, &vb);
			return GST_FLOW_OK;
		}

		sws_scale(sws, src_data, src_stride, 0, out_h,
			  dst_data, dst_stride);
		copy_len = needed;
	}
	vb.bytesused = copy_len;
	vb.field = V4L2_FIELD_NONE;

	if (xioctl(v4l2_fd, VIDIOC_QBUF, &vb) < 0)
		fprintf(stderr, "VIDIOC_QBUF: %s\n", strerror(errno));

	frame_count++;

	/* AE/AF run on the frame we already have mapped, in this thread —
	 * the same thing ErhaiCam does on its streaming thread.  AF measures
	 * the middle 60 % of the frame, AE the whole one. */
	if (!camera_attached)
		camera_attach();
	if (sensor && !exposure_probed && exposure_probe_tries < 10) {
		int lines = 0;

		exposure_probe_tries++;
		if (erhai_sensor_read_exposure(sensor, &lines)) {
			ae.exposure = lines;
			exposure_probed = TRUE;
			fprintf(stderr, "relay: exposure %d lines\n", lines);
		}
	}
	if (sensor) {
		struct erhai_frame_stats stats;
		int stride = (int)(out_w * 4);

		/* A monitor-triggered re-sweep starts inside erhai_af_step;
		 * put the sensor back on its base frame before the first
		 * scored position. */
		if (lens && af.enabled && af.mode == ERHAI_AF_SWEEP &&
		    !af_sweep_prepared) {
			af_prepare_sweep();
			af_sweep_prepared = TRUE;
		}
		if (lens && af.enabled && af.mode != ERHAI_AF_IDLE) {
			int x0 = (int)out_w / 5;
			int y0 = (int)out_h / 5;

			erhai_sample_gray(map.data, (int)out_w, (int)out_h,
					  stride, x0, (int)out_w - x0, y0,
					  (int)out_h - y0, stats_gray);
			erhai_stats(stats_gray, &stats);
			erhai_af_step(&af, lens, stats.sharp,
				      g_get_monotonic_time());
		}
		/* Freeze the AE for the sweep: the focus metric compares
		 * positions, so a moving exposure would corrupt the curve.
		 * It resumes (and may lengthen the frame) after the lock. */
		if (af.mode != ERHAI_AF_SWEEP) {
			erhai_sample_gray(map.data, (int)out_w, (int)out_h,
					  stride, 0, (int)out_w, 0,
					  (int)out_h, stats_gray);
			erhai_stats(stats_gray, &stats);
			erhai_ae_step(&ae, sensor, &stats, false);
		}
		if (af.mode != ERHAI_AF_SWEEP)
			af_sweep_prepared = FALSE;
	}

	if (frame_count % 100 == 0)
		fprintf(stderr, "relayed %lu frames (last %zu bytes)\n",
			frame_count, copy_len);

	gst_buffer_unmap(buffer, &map);
	gst_sample_unref(sample);
	return GST_FLOW_OK;
}

static void pipeline_release(const char *why)
{
	if (!pipeline_playing)
		return;
	fprintf(stderr, "relay: %s, releasing camera\n", why);
	gst_element_set_state(gst_pipeline, GST_STATE_NULL);
	pipeline_playing = FALSE;
	camera_detach();
	/* Give the camera a moment to settle after a failed start. */
	next_start_us = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
}

static gboolean on_bus_message(GstBus *bus, GstMessage *msg, gpointer user_data)
{
	(void)bus;
	(void)user_data;

	switch (GST_MESSAGE_TYPE(msg)) {
	case GST_MESSAGE_ERROR: {
		GError *err = NULL;
		gchar *debug = NULL;

		gst_message_parse_error(msg, &err, &debug);
		fprintf(stderr, "pipeline error: %s\n", err->message);
		if (debug)
			fprintf(stderr, "  debug: %s\n", debug);
		g_clear_error(&err);
		g_free(debug);
		/* The camera may be busy (another libcamera client); keep the
		 * relay alive and retry once it is free. */
		pipeline_playing = TRUE;
		pipeline_release("pipeline error");
		break;
	}
	case GST_MESSAGE_EOS:
		fprintf(stderr, "pipeline EOS\n");
		pipeline_playing = TRUE;
		pipeline_release("pipeline EOS");
		break;
	default:
		break;
	}
	return TRUE;
}

/* Does /proc/<pid>/cmdline contain needle?  NUL-separated args, so a full
 * argument (e.g. the sampler's element name) is a safe marker. */
static int cmdline_has(const char *pid, const char *needle)
{
	char path[PATH_MAX];
	char buf[512];
	int fd, n;

	snprintf(path, sizeof(path), "/proc/%s/cmdline", pid);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	n = (int)read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return 0;
	buf[n] = '\0';
	return strstr(buf, needle) != NULL;
}

/* Number of processes (other than this one) holding the loopback device
 * open.  A browser opens it when a page captures from the camera. */
static unsigned consumers_of(const char *path)
{
	unsigned count = 0;
	pid_t self = getpid();
	DIR *proc;
	struct dirent *de;

	proc = opendir("/proc");
	if (!proc)
		return 0;

	while ((de = readdir(proc))) {
		char fddir[PATH_MAX];
		DIR *fds;
		struct dirent *fe;

		if (de->d_name[0] < '0' || de->d_name[0] > '9')
			continue;
		if ((pid_t)strtol(de->d_name, NULL, 10) == self)
			continue;

		snprintf(fddir, sizeof(fddir), "/proc/%s/fd", de->d_name);
		fds = opendir(fddir);
		if (!fds)
			continue;

		while ((fe = readdir(fds))) {
			char link[PATH_MAX + 320];
			char target[PATH_MAX];
			ssize_t n;

			if (fe->d_name[0] == '.')
				continue;
			snprintf(link, sizeof(link), "%s/%s", fddir,
				 fe->d_name);
			n = readlink(link, target, sizeof(target) - 1);
			if (n <= 0)
				continue;
			target[n] = '\0';
			if (!strcmp(target, path)) {
				if (cmdline_has(de->d_name, "name=erhai-ae"))
					continue;
				count++;
				break;
			}
		}
		closedir(fds);
	}

	closedir(proc);
	return count;
}

/* Watch the loopback node for opens/closes.  Called after v4l2_output_init()
 * has opened its own fd, so the relay's own handle is not counted. */
static void consumer_watch_setup(void)
{
	inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (inotify_fd < 0) {
		fprintf(stderr, "relay: inotify unavailable (%s), polling /proc\n",
			strerror(errno));
		return;
	}
	if (inotify_add_watch(inotify_fd, device_path,
			      IN_OPEN | IN_CLOSE | IN_DELETE_SELF |
			      IN_MOVE_SELF) < 0) {
		/* no /proc polling fallback for a device node: just drop the
		 * watch, consumers() falls back to the sweep then */
		fprintf(stderr, "relay: cannot watch %s (%s), polling /proc\n",
			device_path, strerror(errno));
		close(inotify_fd);
		inotify_fd = -1;
	}
}

static void consumer_watch_lost(void)
{
	if (inotify_fd < 0)
		return;
	close(inotify_fd);
	inotify_fd = -1;
	consumer_count = 0;
	consumer_rescan = TRUE;
	/* the node may be back already (module reload): re-arm the watch and
	 * let the next tick decide; if that fails we stay on /proc sweeps */
	consumer_watch_setup();
}

static void consumer_watch_drain(void)
{
	char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
	ssize_t len;

	for (;;) {
		char *p;

		len = read(inotify_fd, buf, sizeof(buf));
		if (len < 0 && errno == EINTR)
			continue;
		if (len <= 0)
			return;

		for (p = buf; p < buf + len; ) {
			const struct inotify_event *ev =
				(const struct inotify_event *)p;

			if (ev->mask & IN_OPEN) {
				consumer_count++;
			} else if (ev->mask & (IN_CLOSE_WRITE |
					       IN_CLOSE_NOWRITE)) {
				if (consumer_count > 0)
					consumer_count--;
			}
			if (ev->mask & (IN_DELETE_SELF | IN_MOVE_SELF |
					IN_UNMOUNT | IN_IGNORED)) {
				consumer_watch_lost();
				return;
			}
			p += sizeof(*ev) + ev->len;
		}
	}
}

/* How many other processes hold the loopback open right now. */
static unsigned consumers_now(void)
{
	gint64 now;

	if (inotify_fd >= 0) {
		consumer_watch_drain();
		now = g_get_monotonic_time();
		if (!consumer_rescan &&
		    now - consumer_rescan_us <
			    CONSUMER_RESCAN_S * G_TIME_SPAN_SECOND)
			return (unsigned)consumer_count;
	}

	/* First pass, a lost watch, or the periodic correction: one sweep
	 * costs ~22 ms, so at most 1/30 s of them.  It also catches a
	 * consumer that was already attached when a restarted relay came up. */
	consumer_count = (int)consumers_of(device_path);
	consumer_rescan = FALSE;
	consumer_rescan_us = g_get_monotonic_time();
	return (unsigned)consumer_count;
}

static gboolean on_tick(gpointer data)
{
	char kind[16];
	unsigned consumers;

	(void)data;
	if (stop_requested)
		return G_SOURCE_REMOVE;

	/* erhai-cam-switch writes front|rear; rebuild the libcamera pipeline
	 * (the loopback stays open, so the browser's track survives). */
	if (camera_file && read_kind(kind, sizeof(kind), camera_file) == 0 &&
	    strcmp(kind, camera_kind)) {
		fprintf(stderr, "relay: switching to %s camera\n", kind);
		pipeline_destroy();
		snprintf(camera_kind, sizeof(camera_kind), "%s", kind);
		if (camera_for_kind(kind))
			camera_default = camera_for_kind(kind);
		if (pipeline_build(camera_default) < 0)
			fprintf(stderr, "relay: rebuild failed\n");
		next_start_us = 0;
		return G_SOURCE_CONTINUE;
	}

	if (!gst_pipeline && pipeline_build(camera_default) < 0)
		return G_SOURCE_CONTINUE;

	consumers = consumers_now();

	if (consumers && !pipeline_playing) {
		gint64 now = g_get_monotonic_time();

		if (now < next_start_us)
			return G_SOURCE_CONTINUE;

		fprintf(stderr, "relay: consumer present, starting camera\n");
		if (gst_element_set_state(gst_pipeline, GST_STATE_PLAYING) ==
		    GST_STATE_CHANGE_FAILURE) {
			fprintf(stderr, "relay: cannot start pipeline\n");
			next_start_us = now + 2 * G_TIME_SPAN_SECOND;
		} else {
			pipeline_playing = TRUE;
		}
	} else if (!consumers && pipeline_playing) {
		pipeline_release("no consumer");
	}

	return G_SOURCE_CONTINUE;
}

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s [--device /dev/videoN] [--width W] [--height H]\n"
		"          [--fps N] [--camera NAME] [--camera-file PATH]\n"
		"          [--kind front|rear] [--no-ae] [--no-af]\n"
		"  --camera NAME     libcamera camera (default: first camera)\n"
		"  --camera-file P   file holding front|rear; wins over --camera\n"
		"  --kind K          sensor kind; the libcamera name is derived\n"
		"  --no-ae           do not drive the sensor exposure\n"
		"  --no-af           do not drive the rear lens\n", argv0);
}

/* libcamera camera names of the two sensors (from `cam -l`). */
static const char *camera_for_kind(const char *kind)
{
	if (!strcmp(kind, "rear"))
		return "/base/soc@0/cci@ac7b000/i2c-bus@1/camera-sensor@36";
	if (!strcmp(kind, "front"))
		return "/base/soc@0/geniqup@8c0000/i2c@884000/camera-sensor@10";
	return NULL;
}

static int read_kind(char *buf, size_t len, const char *path)
{
	FILE *f = fopen(path, "r");
	size_t n;

	if (!f)
		return -1;
	if (!fgets(buf, len, f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	n = strlen(buf);
	while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
		     buf[n - 1] == ' '))
		buf[--n] = '\0';
	return n ? 0 : -1;
}

static int pipeline_build(const char *camera)
{
	GstElement *sink;
	GstBus *bus;
	GError *err = NULL;
	gchar *desc;

	if (camera)
		desc = g_strdup_printf(
			"libcamerasrc camera-name=\"%s\" ae-enable=false saturation=1.0 gamma=2.2 ! "
			"video/x-raw,width=%u,height=%u,framerate=%u/1 ! "
			"queue max-size-buffers=4 leaky=downstream ! "
			"video/x-raw,format=RGBA ! "
			"appsink name=sink emit-signals=true max-buffers=2 "
			"drop=true sync=false",
			camera, out_w, out_h, 30u);
	else
		desc = g_strdup_printf(
			"libcamerasrc ae-enable=false saturation=1.0 gamma=2.2 ! "
			"video/x-raw,width=%u,height=%u,framerate=%u/1 ! "
			"queue max-size-buffers=4 leaky=downstream ! "
			"video/x-raw,format=RGBA ! "
			"appsink name=sink emit-signals=true max-buffers=2 "
			"drop=true sync=false",
			out_w, out_h, 30u);

	gst_pipeline = gst_parse_launch(desc, &err);
	g_free(desc);
	if (!gst_pipeline || err) {
		fprintf(stderr, "pipeline: %s\n",
			err ? err->message : "unknown error");
		if (err)
			g_error_free(err);
		if (gst_pipeline)
			gst_object_unref(gst_pipeline);
		gst_pipeline = NULL;
		return -1;
	}

	sink = gst_bin_get_by_name(GST_BIN(gst_pipeline), "sink");
	if (!sink) {
		fprintf(stderr, "no appsink\n");
		gst_object_unref(gst_pipeline);
		gst_pipeline = NULL;
		return -1;
	}
	g_signal_connect(sink, "new-sample", G_CALLBACK(on_new_sample), NULL);
	gst_object_unref(sink);

	bus = gst_element_get_bus(gst_pipeline);
	gst_bus_add_watch(bus, on_bus_message, NULL);
	gst_object_unref(bus);
	return 0;
}

static void pipeline_destroy(void)
{
	if (!gst_pipeline)
		return;
	if (pipeline_playing) {
		gst_element_set_state(gst_pipeline, GST_STATE_NULL);
		pipeline_playing = FALSE;
	}
	camera_detach();
	gst_object_unref(gst_pipeline);
	gst_pipeline = NULL;
}

int main(int argc, char **argv)
{
	const char *device = "/dev/video10";
	const char *camera = NULL;
	const char *kind_opt = NULL;
	unsigned int width = 1280, height = 720, fps = 30;
	char kind[16] = "front";
	int i;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--device") && i + 1 < argc)
			device = argv[++i];
		else if (!strcmp(argv[i], "--width") && i + 1 < argc)
			width = (unsigned int)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--height") && i + 1 < argc)
			height = (unsigned int)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--fps") && i + 1 < argc)
			fps = (unsigned int)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--camera") && i + 1 < argc)
			camera = argv[++i];
		else if (!strcmp(argv[i], "--camera-file") && i + 1 < argc)
			camera_file = argv[++i];
		else if (!strcmp(argv[i], "--kind") && i + 1 < argc)
			kind_opt = argv[++i];
		else if (!strcmp(argv[i], "--no-ae"))
			no_ae = TRUE;
		else if (!strcmp(argv[i], "--no-af"))
			no_af = TRUE;
		else {
			usage(argv[0]);
			return 2;
		}
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGPIPE, SIG_IGN);

	out_w = width;
	out_h = height;
	/* RGBA -> RGB24 is a byte shuffle (0.25 ms/frame at 1628x1224) and
	 * Chromium converts RGB24 to I420 itself; RGBA -> NV12 would cost
	 * 5.8 ms in libswscale. */
	sws = sws_getContext(width, height, AV_PIX_FMT_RGBA,
			     width, height, AV_PIX_FMT_RGB24,
			     SWS_POINT, NULL, NULL, NULL);
	if (!sws) {
		fprintf(stderr, "sws_getContext failed\n");
		return 1;
	}

	erhai_core_set_log_prefix("relay");

	if (v4l2_output_init(device, width, height) < 0) {
		v4l2_output_fini();
		return 1;
	}

	gst_init(&argc, &argv);

	if (kind_opt && camera_for_kind(kind_opt)) {
		snprintf(camera_kind, sizeof(camera_kind), "%s", kind_opt);
		camera = camera_for_kind(kind_opt);
	} else if (camera_file && read_kind(kind, sizeof(kind), camera_file) == 0) {
		snprintf(camera_kind, sizeof(camera_kind), "%s", kind);
		if (camera_for_kind(kind))
			camera = camera_for_kind(kind);
	} else if (camera) {
		snprintf(camera_kind, sizeof(camera_kind), "custom");
	}
	camera_default = camera;

	if (pipeline_build(camera) < 0) {
		v4l2_output_fini();
		return 1;
	}

	device_path = device;
	/* After v4l2_output_init(): the relay's own open must not count as a
	 * consumer.  A consumer that was already attached (a browser surviving
	 * a relay restart) is found by the first sweep. */
	consumer_watch_setup();
	main_loop = g_main_loop_new(NULL, FALSE);
	fprintf(stderr, "relay: %s (%s) -> %s (%ux%u@%u), on demand\n",
		camera ? camera : "default camera", camera_kind, device,
		width, height, fps);

	/* The camera is only opened while a consumer holds the loopback
	 * device; this keeps erhai-cam and other libcamera clients usable. */
	g_timeout_add(400, on_tick, NULL);

	g_main_loop_run(main_loop);

	pipeline_destroy();
	g_main_loop_unref(main_loop);
	gst_deinit();
	sws_freeContext(sws);
	v4l2_output_fini();
	fprintf(stderr, "relay stopped after %lu frames\n", frame_count);
	return 0;
}
