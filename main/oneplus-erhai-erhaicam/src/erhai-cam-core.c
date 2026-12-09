// SPDX-License-Identifier: GPL-2.0-only
/*
 * erhai-cam-core — shared auto-exposure / autofocus / sensor core.
 *
 * See erhai-cam-core.h.  The algorithms are the ones ErhaiCam has used since
 * 2.8/2.9 (log-domain exposure on the sensor's integration register, the
 * low-light VTS ladder, the Tenengrad focus sweep); this file is the same
 * code without the GTK/GStreamer application around it, so the V4L2 camera
 * relay and ErhaiCam drive the hardware identically.
 */

#define _GNU_SOURCE
#include "erhai-cam-core.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <linux/videodev2.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define EXPOSURE_MIN 1
#define EXPOSURE_SHIFT 5
#define VTS_REG_HI 0x320e
#define VTS_REG_LO 0x320f

#define AE_TARGET 0.45
#define AE_STRIDE 3
#define AE_SETTLE 2
#define AE_DEADBAND 0.06
#define AE_GAIN 0.5
#define AE_MAX_STEP 0.25
#define AE_RAW_EPSILON 0.02
/* Only lengthen the frame when the scene is genuinely dark: the 30 fps base
 * frame's max exposure already yields a usable picture down to ~0.15 mean
 * luma.  Without this gate the ladder engages in any normally lit room (the
 * old 11-19 fps base had much longer exposures and hid the difference).
 * Tunable at runtime: ~/.config/erhai/erhaicam.conf [lowlight] front=/rear=
 * (higher = ladder sooner = brighter but lower fps). */
#define AE_LOWLIGHT_LUMA_DEFAULT ERHAI_LOWLIGHT_LUMA_DEFAULT

#define AF_SETTLE_FRAMES 1
#define AF_MONITOR_STRIDE 6
#define AF_MONITOR_FRAMES 3
#define AF_LOW_CHECKS 4
#define AF_TAP_HOLD_US (5 * 1000000LL)
#define AF_MIN_DETAIL 5e-5

struct sensor_spec {
	const char *name;
	int addr;
	int vts_default;
	int vts_max;
	int ae_reserve;
	int default_lines;
};

static const struct sensor_spec sensor_specs[] = {
	[ERHAI_SENSOR_FRONT] = { "sc820cs", 0x10, 2586, 12512, 0, 2500 },
	[ERHAI_SENSOR_REAR] = { "sc1320cs", 0x36, 3308, 25616, 0, 3000 },
};

struct erhai_sensor {
	int fd;
	const struct sensor_spec *spec;
	int exposure;
	int vts;
};

struct erhai_lens {
	int fd;
	int position;
};

static const char *log_prefix = "erhai-cam-core";

void erhai_core_set_log_prefix(const char *prefix)
{
	log_prefix = prefix ? prefix : "erhai-cam-core";
}

static double clampd(double value, double lo, double hi)
{
	return value < lo ? lo : value > hi ? hi : value;
}

static int clampi(int value, int lo, int hi)
{
	return value < lo ? lo : value > hi ? hi : value;
}

static bool read_text_file(const char *path, char *buf, size_t len)
{
	FILE *file = fopen(path, "r");
	size_t n;

	if (!file)
		return false;
	if (!fgets(buf, (int)len, file)) {
		fclose(file);
		return false;
	}
	fclose(file);
	n = strlen(buf);
	while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
		     buf[n - 1] == ' '))
		buf[--n] = '\0';
	return n > 0;
}

static bool find_sensor_path(const struct sensor_spec *spec, char *out,
			     size_t out_len)
{
	DIR *dir = opendir("/sys/bus/i2c/devices");
	struct dirent *entry;

	if (!dir)
		return false;
	while ((entry = readdir(dir))) {
		char path[PATH_MAX];
		char name[64];
		const char *dash;
		size_t bus_len;

		if (entry->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "/sys/bus/i2c/devices/%s/name",
			 entry->d_name);
		if (!read_text_file(path, name, sizeof(name)))
			continue;
		if (strcmp(name, spec->name))
			continue;
		dash = strchr(entry->d_name, '-');
		if (!dash)
			continue;
		bus_len = (size_t)(dash - entry->d_name);
		if (bus_len == 0 || bus_len >= 32)
			continue;
		snprintf(out, out_len, "/dev/i2c-%.*s", (int)bus_len,
			 entry->d_name);
		closedir(dir);
		return true;
	}
	closedir(dir);
	return false;
}

static bool find_lens_path(char *out, size_t out_len)
{
	DIR *dir = opendir("/sys/class/video4linux");
	struct dirent *entry;

	if (!dir)
		return false;
	while ((entry = readdir(dir))) {
		char path[PATH_MAX];
		char name[64];

		if (strncmp(entry->d_name, "v4l-subdev", 10))
			continue;
		snprintf(path, sizeof(path), "/sys/class/video4linux/%s/name",
			 entry->d_name);
		if (!read_text_file(path, name, sizeof(name)))
			continue;
		if (strcmp(name, "cn3927 focus"))
			continue;
		snprintf(out, out_len, "/dev/%s", entry->d_name);
		closedir(dir);
		return true;
	}
	closedir(dir);
	return false;
}

static bool sensor_write_reg(struct erhai_sensor *sensor, int reg, int value)
{
	unsigned char msg[3] = {
		(unsigned char)((reg >> 8) & 0xff),
		(unsigned char)(reg & 0xff),
		(unsigned char)(value & 0xff),
	};
	struct i2c_msg m = {};
	struct i2c_rdwr_ioctl_data xfer = { &m, 1 };

	m.addr = sensor->spec->addr;
	m.flags = 0;
	m.len = sizeof(msg);
	m.buf = msg;
	return ioctl(sensor->fd, I2C_RDWR, &xfer) >= 0;
}

struct erhai_sensor *erhai_sensor_open(enum erhai_sensor_id id)
{
	const struct sensor_spec *spec;
	struct erhai_sensor *sensor;
	char path[PATH_MAX];
	int fd;

	if (id != ERHAI_SENSOR_FRONT && id != ERHAI_SENSOR_REAR)
		return NULL;
	spec = &sensor_specs[id];
	if (!find_sensor_path(spec, path, sizeof(path))) {
		fprintf(stderr, "%s: no %s i2c client\n", log_prefix,
			spec->name);
		return NULL;
	}
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "%s: open %s: %s\n", log_prefix, path,
			strerror(errno));
		return NULL;
	}
	sensor = calloc(1, sizeof(*sensor));
	if (!sensor) {
		close(fd);
		return NULL;
	}
	sensor->fd = fd;
	sensor->spec = spec;
	sensor->exposure = spec->default_lines;
	sensor->vts = spec->vts_default;
	return sensor;
}

void erhai_sensor_close(struct erhai_sensor *sensor)
{
	if (!sensor)
		return;
	if (sensor->fd >= 0)
		close(sensor->fd);
	free(sensor);
}

const char *erhai_sensor_name(const struct erhai_sensor *sensor)
{
	return sensor ? sensor->spec->name : NULL;
}

int erhai_sensor_max_lines(const struct erhai_sensor *sensor)
{
	return sensor ? sensor->vts - 8 : 0;
}

int erhai_sensor_ae_max(const struct erhai_sensor *sensor)
{
	int max;

	if (!sensor)
		return 0;
	max = erhai_sensor_max_lines(sensor) - sensor->spec->ae_reserve;
	return max < EXPOSURE_MIN ? EXPOSURE_MIN : max;
}

int erhai_sensor_vts(const struct erhai_sensor *sensor)
{
	return sensor ? sensor->vts : 0;
}

int erhai_sensor_vts_default(const struct erhai_sensor *sensor)
{
	return sensor ? sensor->spec->vts_default : 0;
}

int erhai_sensor_vts_max(const struct erhai_sensor *sensor)
{
	return sensor ? sensor->spec->vts_max : 0;
}

bool erhai_sensor_set_exposure(struct erhai_sensor *sensor, int lines)
{
	unsigned int value;
	unsigned char msg[5];
	struct i2c_msg m = {};
	struct i2c_rdwr_ioctl_data xfer = { &m, 1 };

	if (!sensor)
		return false;
	lines = clampi(lines, EXPOSURE_MIN, erhai_sensor_max_lines(sensor));
	value = (unsigned int)lines << EXPOSURE_SHIFT;
	msg[0] = 0x3e;
	msg[1] = 0x00;
	msg[2] = (unsigned char)((value >> 16) & 0xff);
	msg[3] = (unsigned char)((value >> 8) & 0xff);
	msg[4] = (unsigned char)(value & 0xff);

	m.addr = sensor->spec->addr;
	m.flags = 0;
	m.len = sizeof(msg);
	m.buf = msg;
	if (ioctl(sensor->fd, I2C_RDWR, &xfer) < 0)
		return false;
	sensor->exposure = lines;
	return true;
}

bool erhai_sensor_set_vts(struct erhai_sensor *sensor, int vts)
{
	if (!sensor)
		return false;
	vts = clampi(vts, sensor->spec->vts_default, sensor->spec->vts_max);
	/* The sensor ignores a VTS write while the current integration time is
	 * longer than the new frame (it stretches the frame to the exposure).
	 * Lower the exposure first when shrinking the frame; the caller raises
	 * it again after the frame change if it wants. */
	if (vts < sensor->vts && sensor->exposure > vts - 8) {
		if (!erhai_sensor_set_exposure(sensor, vts - 8))
			return false;
	}
	if (!sensor_write_reg(sensor, VTS_REG_HI, vts >> 8) ||
	    !sensor_write_reg(sensor, VTS_REG_LO, vts & 0xff))
		return false;
	sensor->vts = vts;
	return true;
}

bool erhai_sensor_read_exposure(struct erhai_sensor *sensor, int *lines)
{
	unsigned char addr[2] = { 0x3e, 0x00 };
	unsigned char data[3] = {};
	struct i2c_msg msgs[2] = {};
	struct i2c_rdwr_ioctl_data xfer = { msgs, 2 };
	unsigned int value;
	int decoded;

	if (!sensor)
		return false;
	msgs[0].addr = sensor->spec->addr;
	msgs[0].flags = 0;
	msgs[0].len = sizeof(addr);
	msgs[0].buf = addr;
	msgs[1].addr = sensor->spec->addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = sizeof(data);
	msgs[1].buf = data;
	if (ioctl(sensor->fd, I2C_RDWR, &xfer) < 0)
		return false;
	value = ((unsigned int)data[0] << 16) |
		((unsigned int)data[1] << 8) | data[2];
	decoded = (int)(value >> EXPOSURE_SHIFT);
	/* The drivers' mode tables program VTS-5 (the rear's 6399), which is
	 * three lines above this app's conservative VTS-8 ceiling.  Accept
	 * anything that fits in the frame and clamp the tracked value. */
	if (decoded <= 0 || decoded > sensor->vts)
		return false;
	if (decoded > erhai_sensor_max_lines(sensor))
		decoded = erhai_sensor_max_lines(sensor);
	sensor->exposure = decoded;
	if (lines)
		*lines = decoded;
	return true;
}

void erhai_sample_gray_format(const uint8_t *pixels, int width, int height,
			      int stride, int x0, int x1, int y0, int y1,
			      enum erhai_pixel_format format, uint8_t *out)
{
	int ro = format == ERHAI_PIXEL_BGRA ? 2 : 0;
	int bo = format == ERHAI_PIXEL_BGRA ? 0 : 2;
	int sx, sy, j;

	if (!pixels || !out || width <= 0 || height <= 0)
		return;
	x0 = clampi(x0, 0, width - 1);
	y0 = clampi(y0, 0, height - 1);
	x1 = clampi(x1, x0 + 1, width);
	y1 = clampi(y1, y0 + 1, height);
	sx = (x1 - x0) / ERHAI_STATS_W;
	sy = (y1 - y0) / ERHAI_STATS_H;
	if (sx < 1)
		sx = 1;
	if (sy < 1)
		sy = 1;

	for (j = 0; j < ERHAI_STATS_H; j++) {
		int yy = y0 + j * sy;
		const uint8_t *row;
		uint8_t *dst = out + (size_t)j * ERHAI_STATS_W;
		int i;

		if (yy >= height)
			yy = height - 1;
		row = pixels + (size_t)yy * stride;
		for (i = 0; i < ERHAI_STATS_W; i++) {
			int xx = x0 + i * sx;
			const uint8_t *p;

			if (xx >= width)
				xx = width - 1;
			p = row + (size_t)xx * 4;
			/* The same integer luma as ErhaiCam's
			 * (77R + 150G + 29B) >> 8; the offsets pick R/G/B out
			 * of either byte order. */
			dst[i] = (uint8_t)((p[ro] * 77 + p[1] * 150 +
					    p[bo] * 29) >> 8);
		}
	}
}

void erhai_sample_gray(const uint8_t *rgba, int width, int height, int stride,
		       int x0, int x1, int y0, int y1, uint8_t *out)
{
	erhai_sample_gray_format(rgba, width, height, stride, x0, x1, y0, y1,
				 ERHAI_PIXEL_RGBA, out);
}

static double tenengrad(const uint8_t *gray)
{
	const double k = 1.0 / 255.0;
	double sum = 0.0;
	int y;

	for (y = 0; y + 2 < ERHAI_STATS_H; y++) {
		const uint8_t *r0 = gray + (size_t)y * ERHAI_STATS_W;
		const uint8_t *r1 = r0 + ERHAI_STATS_W;
		const uint8_t *r2 = r1 + ERHAI_STATS_W;
		int x;

		for (x = 0; x + 2 < ERHAI_STATS_W; x++) {
			double a = r0[x] * k, b = r0[x + 1] * k,
			       c = r0[x + 2] * k;
			double d = r1[x] * k, f = r1[x + 2] * k;
			double g = r2[x] * k, h = r2[x + 1] * k,
			       i = r2[x + 2] * k;
			double gx = (c - a) + 2.0 * (f - d) + (i - g);
			double gy = (g - a) + 2.0 * (h - b) + (i - c);

			sum += gx * gx + gy * gy;
		}
	}
	return sum / ((ERHAI_STATS_W - 2) * (ERHAI_STATS_H - 2));
}

void erhai_stats(const uint8_t *gray, struct erhai_frame_stats *out)
{
	const double k = 1.0 / 255.0;
	double luma = 0.0, hi = 0.0, lo = 0.0;
	size_t n = (size_t)ERHAI_STATS_W * ERHAI_STATS_H;
	size_t i;

	for (i = 0; i < n; i++) {
		double v = gray[i] * k;

		luma += v;
		hi += clampd(v, 0.9, 1.0);
		lo += clampd(v, 0.0, 0.1);
	}
	out->sharp = tenengrad(gray);
	out->luma = luma / (double)n;
	out->hi = hi / (double)n;
	out->lo = lo / (double)n;
}

double erhai_hi_signal(double hi)
{
	return hi > 0.9 ? hi - 0.9 : 0.0;
}

void erhai_ae_init(struct erhai_ae *ae)
{
	memset(ae, 0, sizeof(*ae));
	ae->enabled = true;
	ae->settle = AE_SETTLE;
	ae->lowlight_luma = AE_LOWLIGHT_LUMA_DEFAULT;
}

int erhai_ae_step(struct erhai_ae *ae, struct erhai_sensor *sensor,
		  const struct erhai_frame_stats *stats, bool af_sweep)
{
	double luma, err, step;
	int ae_max, next;

	if (!ae->enabled || !sensor)
		return 0;
	if (++ae->stride < AE_STRIDE)
		return 0;
	ae->stride = 0;
	if (ae->settle > 0) {
		ae->settle--;
		return 0;
	}

	ae->measured = true;
	ae->last_luma = stats->luma;
	ae->last_hi = erhai_hi_signal(stats->hi);

	luma = clampd(stats->luma, 0.004, 1.0);
	err = log2(AE_TARGET / luma);
	step = clampd(err * AE_GAIN, -AE_MAX_STEP, AE_MAX_STEP);
	if (fabs(err) < AE_DEADBAND)
		step = 0.0;
	if (ae->last_hi > AE_RAW_EPSILON && step > 0.0)
		step = 0.0;
	if (step < 0.0 && ae->exposure <= EXPOSURE_MIN)
		step = 0.0;

	ae_max = erhai_sensor_ae_max(sensor);

	/* Low-light ladder: once the integration time is at the AE ceiling,
	 * a longer frame is the only way to get more light; halve it back
	 * when the scene is bright enough to give the frame rate back.
	 * Normal light runs at the 30 fps default frame; the ladder doubles
	 * only in the dark, up to the old maximum line counts. */
	if (step > 0.0 && ae->exposure >= ae_max &&
	    ae->last_luma < ae->lowlight_luma &&
	    erhai_sensor_vts(sensor) < erhai_sensor_vts_max(sensor) &&
	    !af_sweep) {
		int vts = erhai_sensor_vts(sensor) * 2;

		if (vts > erhai_sensor_vts_max(sensor))
			vts = erhai_sensor_vts_max(sensor);
		if (erhai_sensor_set_vts(sensor, vts) &&
		    erhai_sensor_set_exposure(sensor,
					      erhai_sensor_max_lines(sensor))) {
			ae->exposure = erhai_sensor_max_lines(sensor);
			ae->settle = AE_SETTLE * 2;
			ae->measured = false;
			fprintf(stderr,
				"%s: low light: frame %d lines, exposure %d (luma %.2f)\n",
				log_prefix, vts, ae->exposure, ae->last_luma);
		}
		return 0;
	}
	if (step < 0.0 &&
	    erhai_sensor_vts(sensor) > erhai_sensor_vts_default(sensor) &&
	    ae->exposure <= (erhai_sensor_vts_default(sensor) - 8) / 2) {
		int vts = erhai_sensor_vts(sensor) / 2;

		if (vts < erhai_sensor_vts_default(sensor))
			vts = erhai_sensor_vts_default(sensor);
		if (erhai_sensor_set_vts(sensor, vts)) {
			erhai_sensor_set_exposure(sensor, ae->exposure);
			ae->settle = AE_SETTLE * 2;
			fprintf(stderr,
				"%s: low light off: frame %d lines, exposure %d\n",
				log_prefix, vts, ae->exposure);
		}
		ae_max = erhai_sensor_ae_max(sensor);
	}

	next = ae->exposure;
	if (step != 0.0) {
		next = clampi((int)lround(ae->exposure * exp2(step)),
			      EXPOSURE_MIN, ae_max);
		if (next == ae->exposure)
			next = clampi(ae->exposure + (step > 0.0 ? 1 : -1),
				      EXPOSURE_MIN, ae_max);
	}
	if (next != ae->exposure) {
		if (erhai_sensor_set_exposure(sensor, next)) {
			ae->exposure = next;
			ae->settle = AE_SETTLE;
		} else {
			ae->enabled = false;
			fprintf(stderr,
				"%s: exposure write failed; auto exposure off\n",
				log_prefix);
			return -1;
		}
	}

	ae->at_limit = (ae->exposure >= ae_max && err > AE_DEADBAND) ||
		       (ae->exposure <= EXPOSURE_MIN && err < -AE_DEADBAND);
	return 0;
}

struct erhai_lens *erhai_lens_open(void)
{
	struct erhai_lens *lens;
	struct v4l2_control control = { .id = V4L2_CID_FOCUS_ABSOLUTE };
	char path[PATH_MAX];
	int fd;

	if (!find_lens_path(path, sizeof(path))) {
		fprintf(stderr, "%s: no cn3927 focus lens\n", log_prefix);
		return NULL;
	}
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "%s: open %s: %s\n", log_prefix, path,
			strerror(errno));
		return NULL;
	}
	lens = calloc(1, sizeof(*lens));
	if (!lens) {
		close(fd);
		return NULL;
	}
	lens->fd = fd;
	if (ioctl(fd, VIDIOC_G_CTRL, &control) == 0)
		lens->position = control.value;
	return lens;
}

void erhai_lens_close(struct erhai_lens *lens)
{
	if (!lens)
		return;
	if (lens->fd >= 0)
		close(lens->fd);
	free(lens);
}

bool erhai_lens_set(struct erhai_lens *lens, int position)
{
	struct v4l2_control control = { .id = V4L2_CID_FOCUS_ABSOLUTE };

	if (!lens)
		return false;
	position = clampi(position, ERHAI_FOCUS_MIN, ERHAI_FOCUS_MAX);
	control.value = position;
	if (ioctl(lens->fd, VIDIOC_S_CTRL, &control) < 0)
		return false;
	lens->position = control.value;
	return true;
}

int erhai_lens_position(const struct erhai_lens *lens)
{
	return lens ? lens->position : 0;
}

void erhai_af_init(struct erhai_af *af)
{
	memset(af, 0, sizeof(*af));
	af->enabled = true;
	af->fine_step = 64;
}

static void start_sweep(struct erhai_af *af, struct erhai_lens *lens,
			const int *positions, int n, bool fine)
{
	int current = erhai_lens_position(lens);
	int delta = positions[0] - current;
	int skip = (delta < 0 ? -delta : delta) / 128;
	int i;

	if (skip < 1)
		skip = 1;
	af->mode = ERHAI_AF_SWEEP;
	af->n_positions = n > 9 ? 9 : n;
	for (i = 0; i < af->n_positions; i++)
		af->positions[i] = positions[i];
	af->idx = 0;
	/* Let the VCM settle after the move to the first position: a
	 * 320-step move produced a false 5x peak when scored after two
	 * frames.  One skipped frame per 128 steps. */
	af->settle = -skip;
	af->frames = 0;
	af->best_pos = positions[0];
	af->best_score = -1.0;
	af->best_min = INFINITY;
	af->fine = fine;
	erhai_lens_set(lens, positions[0]);
}

static void finish_sweep(struct erhai_af *af, struct erhai_lens *lens,
			 int64_t now_us)
{
	if (!af->fine) {
		if (af->best_score - af->best_min < AF_MIN_DETAIL ||
		    af->best_score < af->best_min * 1.15) {
			erhai_lens_set(lens, af->prev_pos);
			af->mode = af->one_shot ? ERHAI_AF_IDLE :
						 ERHAI_AF_MONITOR;
			af->locked = af->best_score > 0.0 ? af->best_score : 0.0;
			fprintf(stderr, "%s: AF: no detail to lock on\n",
				log_prefix);
			return;
		}

		{
			int cand[3] = {
				clampi(af->best_pos - af->fine_step,
				       ERHAI_FOCUS_MIN, ERHAI_FOCUS_MAX),
				clampi(af->best_pos, ERHAI_FOCUS_MIN,
				       ERHAI_FOCUS_MAX),
				clampi(af->best_pos + af->fine_step,
				       ERHAI_FOCUS_MIN, ERHAI_FOCUS_MAX),
			};
			int sorted[3];
			int n = 0;
			int i, j;

			for (i = 0; i < 3; i++) {
				for (j = 0; j < n; j++)
					if (sorted[j] == cand[i])
						break;
				if (j == n)
					sorted[n++] = cand[i];
			}
			/* cand is already ascending; insertion keeps it so. */
			for (i = 1; i < n; i++) {
				int v = sorted[i];
				for (j = i; j > 0 && sorted[j - 1] > v; j--)
					sorted[j] = sorted[j - 1];
				sorted[j] = v;
			}
			/* Park on the coarse best first so the fine sweep
			 * starts with a short move, not 1023 -> 128. */
			erhai_lens_set(lens, af->best_pos);
			start_sweep(af, lens, sorted, n, true);
		}
		return;
	}

	erhai_lens_set(lens, af->best_pos);
	af->mode = af->one_shot ? ERHAI_AF_IDLE : ERHAI_AF_MONITOR;
	af->locked = af->best_score;
	af->hold_until_us = now_us + AF_TAP_HOLD_US;
	fprintf(stderr, "%s: AF locked at focus=%d (score %.3g, %d frames)\n",
		log_prefix, af->best_pos, af->best_score, af->frames);
}

void erhai_af_start(struct erhai_af *af, struct erhai_lens *lens)
{
	static const int coarse[9] = {
		0, 128, 256, 384, 512, 640, 768, 896, ERHAI_FOCUS_MAX,
	};

	if (!af->enabled || !lens)
		return;
	af->fast = false;
	af->fine_step = 64;
	af->prev_pos = erhai_lens_position(lens);
	start_sweep(af, lens, coarse, 9, false);
}

/* Five coarse positions (step 256) and a +-128 fine sweep: 8 lens positions
 * instead of 12, i.e. well under a second at the 30 fps rear base frame.  The
 * fine step is half the coarse step, so the true peak between two coarse
 * samples is still bracketed; the focus resolution drops from 64 to 128
 * steps. */
void erhai_af_start_fast(struct erhai_af *af, struct erhai_lens *lens)
{
	static const int coarse[5] = {
		0, 256, 512, 768, ERHAI_FOCUS_MAX,
	};

	if (!af->enabled || !lens)
		return;
	af->fast = true;
	af->fine_step = 128;
	af->prev_pos = erhai_lens_position(lens);
	start_sweep(af, lens, coarse, 5, false);
}

/* ERHAI_CAM_AF_DEBUG=1 logs every sweep position and its Tenengrad score
 * (the relay's journal is the only place the browser AF can be inspected). */
static int af_debug_enabled(void)
{
	static int enabled = -1;

	if (enabled < 0)
		enabled = getenv("ERHAI_CAM_AF_DEBUG") ? 1 : 0;
	return enabled;
}

static double median3(const double *values, int n)
{
	double sorted[3];
	int i, j;

	for (i = 0; i < n; i++)
		sorted[i] = values[i];
	for (i = 1; i < n; i++) {
		double v = sorted[i];

		for (j = i; j > 0 && sorted[j - 1] > v; j--)
			sorted[j] = sorted[j - 1];
		sorted[j] = v;
	}
	return sorted[n / 2];
}

int erhai_af_step(struct erhai_af *af, struct erhai_lens *lens, double sharp,
		  int64_t now_us)
{
	if (!af->enabled || !lens || af->mode == ERHAI_AF_IDLE)
		return 0;

	if (af->mode == ERHAI_AF_SWEEP) {
		if (af->settle < AF_SETTLE_FRAMES) {
			af->settle++;
			return 0;
		}
		af->frames++;
		af->score = sharp;
		if (af_debug_enabled())
			fprintf(stderr, "%s: AF pos=%d score=%.6g%s\n",
				log_prefix, af->positions[af->idx], sharp,
				af->fine ? " (fine)" : "");
		af->best_min = fmin(af->best_min, sharp);
		if (sharp > af->best_score) {
			af->best_score = sharp;
			af->best_pos = af->positions[af->idx];
		}
		af->idx++;
		af->settle = 0;
		if (af->idx < af->n_positions) {
			erhai_lens_set(lens, af->positions[af->idx]);
			return 1;
		}
		finish_sweep(af, lens, now_us);
		return 1;
	}

	if (++af->stride_count >= AF_MONITOR_STRIDE) {
		af->stride_count = 0;
		if (now_us < af->hold_until_us)
			return 0;
		af->check[af->n_check++] = sharp;
		if (af->n_check >= AF_MONITOR_FRAMES) {
			double score = median3(af->check, af->n_check);

			af->n_check = 0;
			if (score < af->locked * 0.55) {
				if (++af->low_checks >= AF_LOW_CHECKS) {
					af->low_checks = 0;
					if (af->fast)
						erhai_af_start_fast(af, lens);
					else
						erhai_af_start(af, lens);
					return 1;
				}
			} else {
				af->low_checks = 0;
				af->locked = af->locked * 0.95 + score * 0.05;
			}
		}
	}
	return 0;
}
