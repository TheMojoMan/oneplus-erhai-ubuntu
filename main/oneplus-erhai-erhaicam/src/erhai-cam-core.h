/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * erhai-cam-core — shared auto-exposure / autofocus / sensor core.
 *
 * ErhaiCam has always owned the sensors' integration-time register and the
 * cn3927 lens, because the kernel's V4L2_CID_EXPOSURE and ANALOGUE_GAIN are
 * no-ops on the SC820CS and SC1320CS and libcamera has no sensor helper for
 * either.  The V4L2 camera relay needs exactly the same loops.  This file is
 * that common core: no GTK, no GStreamer, no GLib — a fixed 320x240 grey
 * analysis frame, the log-domain exposure controller with the low-light VTS
 * ladder, the Tenengrad autofocus sweep, and the raw I2C / lens access.
 */
#ifndef ERHAI_CAM_CORE_H
#define ERHAI_CAM_CORE_H

#include <stdbool.h>
#include <stdint.h>

#define ERHAI_STATS_W 320
#define ERHAI_STATS_H 240
#define ERHAI_FOCUS_MIN 0
#define ERHAI_FOCUS_MAX 1023
/* Default mean-luma gate for the low-light VTS ladder; tunable per camera in
 * ~/.config/erhai/erhaicam.conf [lowlight] front=/rear= (0..1). */
#define ERHAI_LOWLIGHT_LUMA_DEFAULT 0.15

enum erhai_sensor_id {
	ERHAI_SENSOR_FRONT,
	ERHAI_SENSOR_REAR,
};

struct erhai_frame_stats {
	double sharp;	/* mean |grad|^2, VALID Sobel, [0,1] grey */
	double luma;	/* mean grey */
	double hi;	/* mean clip(v, 0.9, 1.0) */
	double lo;	/* mean clip(v, 0.0, 0.1) */
};

struct erhai_sensor;
struct erhai_lens;

/* Log prefix for the core's stderr messages (default "erhai-cam-core"). */
void erhai_core_set_log_prefix(const char *prefix);

/* Sensor register owner (I2C_RDWR; the kernel driver holds the CCI bus). */
struct erhai_sensor *erhai_sensor_open(enum erhai_sensor_id id);
void erhai_sensor_close(struct erhai_sensor *sensor);
const char *erhai_sensor_name(const struct erhai_sensor *sensor);
int erhai_sensor_max_lines(const struct erhai_sensor *sensor);
int erhai_sensor_ae_max(const struct erhai_sensor *sensor);
int erhai_sensor_vts(const struct erhai_sensor *sensor);
int erhai_sensor_vts_default(const struct erhai_sensor *sensor);
int erhai_sensor_vts_max(const struct erhai_sensor *sensor);
bool erhai_sensor_set_exposure(struct erhai_sensor *sensor, int lines);
bool erhai_sensor_set_vts(struct erhai_sensor *sensor, int vts);
bool erhai_sensor_read_exposure(struct erhai_sensor *sensor, int *lines);

/* Frame analysis: stride-sample 32-bit RGBA/BGRA into the fixed grey buffer,
 * then the four numbers the AF/AE loops run on. */
enum erhai_pixel_format {
	ERHAI_PIXEL_RGBA,
	ERHAI_PIXEL_BGRA,
};

void erhai_sample_gray_format(const uint8_t *pixels, int width, int height,
			      int stride, int x0, int x1, int y0, int y1,
			      enum erhai_pixel_format format, uint8_t *out);
void erhai_sample_gray(const uint8_t *rgba, int width, int height, int stride,
		       int x0, int x1, int y0, int y1, uint8_t *out);
void erhai_stats(const uint8_t *gray, struct erhai_frame_stats *out);
double erhai_hi_signal(double hi);

/* Auto exposure: log-domain controller on integration time with the
 * low-light VTS ladder.  The caller sets ae.exposure after attaching. */
struct erhai_ae {
	bool enabled;
	int exposure;		/* lines currently programmed */
	int stride;
	int settle;
	bool at_limit;
	bool measured;
	double last_luma;
	double last_hi;
	/* Mean luma below which the low-light VTS ladder may lengthen the frame
	 * (tunable via ~/.config/erhai/erhaicam.conf [lowlight] front=/rear=). */
	double lowlight_luma;
};

void erhai_ae_init(struct erhai_ae *ae);
/* Returns 1 when the sensor was reprogrammed, 0 when holding, -1 on a write
 * failure (ae->enabled is then cleared). */
int erhai_ae_step(struct erhai_ae *ae, struct erhai_sensor *sensor,
		  const struct erhai_frame_stats *stats, bool af_sweep);

/* cn3927 VCM through the kernel lens subdev. */
struct erhai_lens *erhai_lens_open(void);
void erhai_lens_close(struct erhai_lens *lens);
bool erhai_lens_set(struct erhai_lens *lens, int position);
int erhai_lens_position(const struct erhai_lens *lens);

/* Contrast autofocus: coarse 9-position Tenengrad sweep, +-64 fine sweep,
 * then a drop monitor.  Rear only (the lens is rear-only). */
enum erhai_af_mode {
	ERHAI_AF_IDLE,
	ERHAI_AF_SWEEP,
	ERHAI_AF_MONITOR,
};

struct erhai_af {
	bool enabled;
	enum erhai_af_mode mode;
	int positions[9];
	int n_positions;
	int idx;
	int settle;
	double score;
	int best_pos;
	double best_score;
	double best_min;
	int prev_pos;
	bool fine;
	int stride_count;
	double check[3];
	int n_check;
	int low_checks;
	double locked;
	int64_t hold_until_us;
	bool one_shot;
	int frames;
	/* Fast variant: 5-position coarse sweep + 3-position +-128 fine sweep
	 * (the app's full 9-position +-64 sweep is the default). */
	bool fast;
	int fine_step;
};

void erhai_af_init(struct erhai_af *af);
void erhai_af_start(struct erhai_af *af, struct erhai_lens *lens);
void erhai_af_start_fast(struct erhai_af *af, struct erhai_lens *lens);
/* Returns 1 when the lens moved, 0 otherwise. */
int erhai_af_step(struct erhai_af *af, struct erhai_lens *lens, double sharp,
		  int64_t now_us);

#endif /* ERHAI_CAM_CORE_H */
