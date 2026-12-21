// SPDX-License-Identifier: GPL-2.0-only
//
// pipa-speakersafetyd - speaker protection for Xiaomi Pad 6 (pipa).
//
// Android AW88261 speaker protection (Awinic smart-PA algorithm) calibrates
// the voice-coil resistance R25 with a 46.875 Hz / 0.1 Vrms pilot, then uses
// R/R25 and the copper temperature coefficient to estimate coil temperature:
//     T = T_ref + (R/R25 - 1) / T_coef
// and turns the speaker down before the coil overheats.
//
// This daemon implements that scheme in userspace:
//  - a 46.875 Hz pilot is generated inside the PipeWire DSP graph
//  - ISNDAT/VSNDAT (AW88261 I2C sense registers) are sampled and the complex
//    pilot amplitudes are extracted by least-squares DFT
//  - --calibrate stores R25 per speaker; runtime estimates T and applies
//    hardware-volume attenuation
//  - an RMS-current cap remains as a fast backstop for loud transients
//  - temperature updates only when total current is low enough that the
//    pilot dominates; loud music is still bounded by the current cap

#include <alsa/asoundlib.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CONFIG_PATH "/etc/pipa-speakersafetyd.conf"
#define CAL_DIR "/var/lib/pipa-speakersafetyd"
#define CAL_PATH CAL_DIR "/r25.conf"
#define CARD_NAME "hw:X6"
#define VOLUME_MAX 360
#define VOLUME_STEP_DB 0.25
#define CONTROL_INTERVAL_S 0.15
#define CURRENT_HYSTERESIS 1.02
#define M_PI_D 3.14159265358979323846

struct config {
	double i_limit_a;
	double release_db_per_s;
	double rms_tau;
	double t_coef;
	double t_ref_c;
	double t_limit_c;
	double t_gain_db_per_c;
	double t_max_atten_db;
	double pilot_hz;
	double pilot_window_s;
	double pilot_max_irms_a;
	double pilot_min_amp;
};

struct dft_acc {
	bool initialized;
	double start;
	double omega;
	double s, c, ss, cc, sc;
	double si, ci, isum;
	double sv, cv, vsum;
	double i2;
	unsigned int n;
};

struct speaker {
	const char *name;
	const char *i2c_path;
	int i2c_addr;
	int alsa_chan;
	int fd;
	double mean_sq_a2;
	double irms_a;
	double i_atten_db;
	double temp_atten_db;
	double atten_db;
	double r25;
	double r_ratio;
	double temp_c;
	bool temp_valid;
	double next_control;
	int last_ctl;
	double last_write;
	double last_attack_log;
	bool limited;
	struct dft_acc acc;
};

static struct config cfg = {
	.i_limit_a = 0.65,
	.release_db_per_s = 2.0,
	.rms_tau = 0.15,
	.t_coef = 0.00393,
	.t_ref_c = 25.0,
	.t_limit_c = 105.0,
	.t_gain_db_per_c = 2.0,
	.t_max_atten_db = 24.0,
	.pilot_hz = 46.875,
	.pilot_window_s = 2.0,
	.pilot_max_irms_a = 0.06,
	.pilot_min_amp = 3.0,
};

// Output channel/slot order is the DT order: slot 0 = @34 (bottom-left),
// slot 1 = @35 (top-left), slot 2 = @36 (top-right),
// slot 3 = @37 (bottom-right). ALSA channel suffix comes from
// awinic,audio-channel in the DTS.
static struct speaker speakers[] = {
	{ .name = "bottom-left", .i2c_path = "/dev/i2c-3", .i2c_addr = 0x34, .alsa_chan = 2, .fd = -1, .last_ctl = -1 },
	{ .name = "top-left", .i2c_path = "/dev/i2c-3", .i2c_addr = 0x35, .alsa_chan = 3, .fd = -1, .last_ctl = -1 },
	{ .name = "top-right", .i2c_path = "/dev/i2c-1", .i2c_addr = 0x36, .alsa_chan = 0, .fd = -1, .last_ctl = -1 },
	{ .name = "bottom-right", .i2c_path = "/dev/i2c-1", .i2c_addr = 0x37, .alsa_chan = 1, .fd = -1, .last_ctl = -1 },
};

static const double i_adc_full_scale_a = 3.3 / 2048.0;
static volatile sig_atomic_t stop_requested;
static snd_ctl_t *ctl;

static double monotonic_seconds(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void on_signal(int sig)
{
	(void)sig;
	stop_requested = 1;
}

static double clampd(double v, double lo, double hi)
{
	if (v < lo)
		return lo;
	if (v > hi)
		return hi;
	return v;
}

static void load_config(const char *path)
{
	FILE *fp = fopen(path, "r");
	char line[256];

	if (!fp) {
		if (errno != ENOENT)
			fprintf(stderr, "pipa-speakersafetyd: cannot open %s: %s\n",
				path, strerror(errno));
		return;
	}
	while (fgets(line, sizeof(line), fp)) {
		char *key = line;
		char *val;
		char *end;
		double v;

		while (*key == ' ' || *key == '\t')
			key++;
		if (*key == '#' || *key == '\n' || *key == '\0')
			continue;
		val = strchr(key, '=');
		if (!val)
			continue;
		*val++ = '\0';
		while (*val == ' ' || *val == '\t')
			val++;
		end = key + strlen(key);
		while (end > key && (end[-1] == ' ' || end[-1] == '\t'))
			end--;
		*end = '\0';
		v = strtod(val, NULL);
		if (v <= 0.0) {
			fprintf(stderr, "pipa-speakersafetyd: ignoring invalid %s=%s\n",
				key, val);
			continue;
		}
		if (!strcmp(key, "i_limit_a")) cfg.i_limit_a = v;
		else if (!strcmp(key, "release_db_per_s")) cfg.release_db_per_s = v;
		else if (!strcmp(key, "rms_tau")) cfg.rms_tau = v;
		else if (!strcmp(key, "t_coef")) cfg.t_coef = v;
		else if (!strcmp(key, "t_ref_c")) cfg.t_ref_c = v;
		else if (!strcmp(key, "t_limit_c")) cfg.t_limit_c = v;
		else if (!strcmp(key, "t_gain_db_per_c")) cfg.t_gain_db_per_c = v;
		else if (!strcmp(key, "t_max_atten_db")) cfg.t_max_atten_db = v;
		else if (!strcmp(key, "pilot_hz")) cfg.pilot_hz = v;
		else if (!strcmp(key, "pilot_window_s")) cfg.pilot_window_s = v;
		else if (!strcmp(key, "pilot_max_irms_a")) cfg.pilot_max_irms_a = v;
		else if (!strcmp(key, "pilot_min_amp")) cfg.pilot_min_amp = v;
		else fprintf(stderr, "pipa-speakersafetyd: unknown config key %s\n", key);
	}
	fclose(fp);
}

static bool config_valid(void)
{
	if (cfg.i_limit_a <= 0.0 || cfg.release_db_per_s <= 0.0 || cfg.rms_tau <= 0.0)
		return false;
	if (cfg.t_coef <= 0.0 || cfg.t_ref_c <= 0.0 || cfg.t_limit_c <= 0.0)
		return false;
	if (cfg.t_gain_db_per_c <= 0.0 || cfg.t_max_atten_db <= 0.0)
		return false;
	if (cfg.pilot_hz <= 0.0 || cfg.pilot_window_s <= 0.0)
		return false;
	if (cfg.pilot_max_irms_a <= 0.0 || cfg.pilot_min_amp <= 0.0)
		return false;
	return true;
}

static int open_i2c(const char *path)
{
	int fd = open(path, O_RDWR);

	if (fd < 0)
		fprintf(stderr, "pipa-speakersafetyd: open %s failed: %s\n",
			path, strerror(errno));
	return fd;
}

static int read_sense(struct speaker *sp, int16_t *isense, int16_t *vsense)
{
	uint8_t reg = 0x24;
	uint8_t buf[4];
	struct i2c_msg msgs[2] = {
		{ .addr = sp->i2c_addr, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = sp->i2c_addr, .flags = I2C_M_RD, .len = sizeof(buf), .buf = buf },
	};
	struct i2c_rdwr_ioctl_data rdwr = { .msgs = msgs, .nmsgs = 2 };

	if (ioctl(sp->fd, I2C_RDWR, &rdwr) != 2) {
		errno = EIO;
		return -1;
	}
	*isense = (int16_t)((buf[0] << 8) | buf[1]);
	*vsense = (int16_t)((buf[2] << 8) | buf[3]);
	return 0;
}

static int set_hw_volume(int chan, int value)
{
	char name[64];
	snd_ctl_elem_value_t *ev;
	int err;

	if (value < 0)
		value = 0;
	if (value > VOLUME_MAX)
		value = VOLUME_MAX;
	snprintf(name, sizeof(name), "PCM Playback Volume-ch%d", chan);
	snd_ctl_elem_value_alloca(&ev);
	snd_ctl_elem_value_set_interface(ev, SND_CTL_ELEM_IFACE_MIXER);
	snd_ctl_elem_value_set_name(ev, name);
	snd_ctl_elem_value_set_integer(ev, 0, value);
	err = snd_ctl_elem_write(ctl, ev);
	if (err < 0)
		fprintf(stderr, "pipa-speakersafetyd: ALSA write %s=%d failed: %s\n",
			name, value, snd_strerror(err));
	return err;
}

static int open_ctl(void)
{
	int err = snd_ctl_open(&ctl, CARD_NAME, 0);

	if (err < 0)
		err = snd_ctl_open(&ctl, "hw:0", 0);
	if (err < 0) {
		fprintf(stderr, "pipa-speakersafetyd: ALSA control open failed: %s\n",
			snd_strerror(err));
		return -1;
	}
	return 0;
}

static void dft_reset(struct dft_acc *acc, double now)
{
	memset(acc, 0, sizeof(*acc));
	acc->initialized = true;
	acc->start = now;
	acc->omega = 2.0 * M_PI_D * cfg.pilot_hz;
}

static void dft_sample(struct dft_acc *acc, double now, double i, double v)
{
	double ph, s, c;

	if (!acc->initialized)
		dft_reset(acc, now);
	ph = acc->omega * (now - acc->start);
	s = sin(ph);
	c = cos(ph);
	acc->ss += s * s;
	acc->cc += c * c;
	acc->sc += s * c;
	acc->s += s;
	acc->c += c;
	acc->si += i * s;
	acc->ci += i * c;
	acc->isum += i;
	acc->sv += v * s;
	acc->cv += v * c;
	acc->vsum += v;
	acc->i2 += i * i;
	acc->n++;
}

// Compute |V(46.875 Hz)| / |I(46.875 Hz)| from the least-squares fit. Returns
// false if the pilot current is too small or the fit is degenerate.
static bool dft_ratio(const struct dft_acc *acc, double *ratio, double *iamp,
		      double *vamp)
{
	double n, ms, mc, mi, mv;
	double css, ccc, csc, csi, cci, csv, ccv;
	double det, ais, aic, avs, avc, ai, av;

	if (acc->n < 32)
		return false;
	n = (double)acc->n;
	ms = acc->s / n;
	mc = acc->c / n;
	mi = acc->isum / n;
	mv = acc->vsum / n;
	css = acc->ss - n * ms * ms;
	ccc = acc->cc - n * mc * mc;
	csc = acc->sc - n * ms * mc;
	csi = acc->si - n * ms * mi;
	cci = acc->ci - n * mc * mi;
	csv = acc->sv - n * ms * mv;
	ccv = acc->cv - n * mc * mv;
	det = css * ccc - csc * csc;
	if (fabs(det) < 1e-9)
		return false;
	ais = (csi * ccc - cci * csc) / det;
	aic = (cci * css - csi * csc) / det;
	avs = (csv * ccc - ccv * csc) / det;
	avc = (ccv * css - csv * csc) / det;
	ai = hypot(ais, aic);
	av = hypot(avs, avc);
	if (iamp)
		*iamp = ai;
	if (vamp)
		*vamp = av;
	if (ai < cfg.pilot_min_amp || av <= 0.0)
		return false;
	*ratio = av / ai;
	return *ratio > 0.2 && *ratio < 20.0;
}

static bool load_calibration(void)
{
	FILE *fp = fopen(CAL_PATH, "r");
	char line[128];
	bool found = false;

	if (!fp)
		return false;
	while (fgets(line, sizeof(line), fp)) {
		char name[64];
		double ratio;

		if (line[0] == '#')
			continue;
		if (sscanf(line, "%63s %lf", name, &ratio) != 2 || ratio <= 0.0)
			continue;
		for (size_t i = 0; i < sizeof(speakers) / sizeof(speakers[0]); i++) {
			if (!strcmp(speakers[i].name, name)) {
				speakers[i].r25 = ratio;
				found = true;
			}
		}
	}
	fclose(fp);
	return found;
}

static int save_calibration(void)
{
	FILE *fp;

	if (mkdir(CAL_DIR, 0755) < 0 && errno != EEXIST)
		return -1;
	fp = fopen(CAL_PATH, "w");
	if (!fp)
		return -1;
	fprintf(fp, "# pipa-speakersafetyd R25 calibration\n");
	fprintf(fp, "# raw Vsense/Isense amplitude ratio at %.3f Hz\n", cfg.pilot_hz);
	for (size_t i = 0; i < sizeof(speakers) / sizeof(speakers[0]); i++)
		fprintf(fp, "%s %.6f\n", speakers[i].name, speakers[i].r25);
	fclose(fp);
	return 0;
}

static void update_current(struct speaker *sp, int16_t isense, double dt)
{
	double amp, alpha;

	if (isense > 2047 || isense < -2048)
		isense = 0;
	amp = (double)isense * i_adc_full_scale_a;
	alpha = 1.0 - exp(-dt / cfg.rms_tau);
	sp->mean_sq_a2 += alpha * (amp * amp - sp->mean_sq_a2);
	sp->irms_a = sqrt(sp->mean_sq_a2);
}

static void update_temperature(struct speaker *sp, const struct dft_acc *acc)
{
	double ratio, temp;

	if (!dft_ratio(acc, &ratio, NULL, NULL))
		return;
	if (sp->r25 <= 0.0)
		return;
	temp = cfg.t_ref_c + (ratio / sp->r25 - 1.0) / cfg.t_coef;
	if (temp < -20.0 || temp > 250.0)
		return;
	sp->r_ratio = ratio;
	sp->temp_c = temp;
	sp->temp_valid = true;
}

static void sample_speaker(struct speaker *sp, double now, double dt)
{
	int16_t isense = 0, vsense = 0;

	if (read_sense(sp, &isense, &vsense) < 0) {
		isense = 0;
		vsense = 0;
	}
	update_current(sp, isense, dt);
	if (isense >= -2048 && isense <= 2047 &&
	    vsense >= -2048 && vsense <= 2047)
		dft_sample(&sp->acc, now, (double)isense, (double)vsense);
	if (sp->acc.n && now - sp->acc.start >= cfg.pilot_window_s) {
		double block_irms_a = sqrt(sp->acc.i2 / sp->acc.n) *
			i_adc_full_scale_a;

		if (block_irms_a <= cfg.pilot_max_irms_a && !stop_requested)
			update_temperature(sp, &sp->acc);
		dft_reset(&sp->acc, now);
	}
}

static int calibrate_mode(double seconds)
{
	const size_t nsp = sizeof(speakers) / sizeof(speakers[0]);
	double sum[sizeof(speakers) / sizeof(speakers[0])] = { 0 };
	unsigned int count[sizeof(speakers) / sizeof(speakers[0])] = { 0 };
	double end = monotonic_seconds() + seconds;

	for (size_t i = 0; i < nsp; i++) {
		speakers[i].fd = open_i2c(speakers[i].i2c_path);
		if (speakers[i].fd < 0)
			return 1;
		dft_reset(&speakers[i].acc, monotonic_seconds());
	}
	fprintf(stderr, "pipa-speakersafetyd: calibrating R25 for %.1f s "
		"(play a silent stream through the DSP sink)\n", seconds);
	while (monotonic_seconds() < end && !stop_requested) {
		double now = monotonic_seconds();

		for (size_t i = 0; i < nsp; i++) {
			struct speaker *sp = &speakers[i];
			int16_t isense = 0, vsense = 0;

			if (read_sense(sp, &isense, &vsense) < 0)
				continue;
			if (isense < -2048 || isense > 2047 ||
			    vsense < -2048 || vsense > 2047)
				continue;
			dft_sample(&sp->acc, now, (double)isense, (double)vsense);
			if (now - sp->acc.start < cfg.pilot_window_s)
				continue;
			double irms_raw = sqrt(sp->acc.i2 / sp->acc.n);
			double ratio, iamp, vamp;

			if (irms_raw * i_adc_full_scale_a <= cfg.pilot_max_irms_a &&
			    dft_ratio(&sp->acc, &ratio, &iamp, &vamp)) {
				sum[i] += ratio;
				count[i]++;
				fprintf(stderr, "pipa-speakersafetyd: calib %s "
					"block ratio=%.4f iamp=%.1f vamp=%.1f\n",
					sp->name, ratio, iamp, vamp);
			}
			dft_reset(&sp->acc, now);
		}
		usleep(500);
	}
	bool ok = true;

	for (size_t i = 0; i < nsp; i++) {
		if (speakers[i].fd >= 0)
			close(speakers[i].fd);
		speakers[i].fd = -1;
		if (!count[i]) {
			fprintf(stderr, "pipa-speakersafetyd: calibration failed for %s\n",
				speakers[i].name);
			ok = false;
			continue;
		}
		speakers[i].r25 = sum[i] / count[i];
		fprintf(stderr, "pipa-speakersafetyd: %s R25=%.6f (%u blocks)\n",
			speakers[i].name, speakers[i].r25, count[i]);
	}
	if (!ok || save_calibration() < 0) {
		fprintf(stderr, "pipa-speakersafetyd: calibration not saved\n");
		return 1;
	}
	fprintf(stderr, "pipa-speakersafetyd: saved %s\n", CAL_PATH);
	return 0;
}

int main(int argc, char **argv)
{
	const char *config_path = CONFIG_PATH;
	bool calibrate = false;
	double last_time = 0.0;
	double next_log;
	int read_errors = 0;

	if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
		printf("usage: %s [--config PATH] [--calibrate]\n", argv[0]);
		return 0;
	}
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--calibrate"))
			calibrate = true;
		else if (!strcmp(argv[i], "--config") && i + 1 < argc)
			config_path = argv[++i];
		else {
			fprintf(stderr, "usage: %s [--config PATH] [--calibrate]\n", argv[0]);
			return 2;
		}
	}
	setvbuf(stderr, NULL, _IOLBF, 0);
	load_config(config_path);
	if (!config_valid()) {
		fprintf(stderr, "pipa-speakersafetyd: invalid config values\n");
		return 2;
	}
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	if (calibrate)
		return calibrate_mode(6.0);

	if (!load_calibration())
		fprintf(stderr, "pipa-speakersafetyd: warning: no R25 calibration "
			"(%s); temperature protection disabled, run --calibrate\n",
			CAL_PATH);
	if (open_ctl() < 0)
		return 1;

	for (size_t i = 0; i < sizeof(speakers) / sizeof(speakers[0]); i++) {
		struct speaker *sp = &speakers[i];

		sp->fd = open_i2c(sp->i2c_path);
		if (sp->fd < 0)
			return 1;
		sp->temp_c = cfg.t_ref_c;
		sp->atten_db = 6.0;
		sp->next_control = last_time;
		sp->acc.initialized = false;
	}

	fprintf(stderr, "pipa-speakersafetyd: started: I_limit=%.3fA "
		"t_limit=%.1fC pilot=%.3fHz win=%.1fs\n",
		cfg.i_limit_a, cfg.t_limit_c, cfg.pilot_hz, cfg.pilot_window_s);

	last_time = monotonic_seconds();
	next_log = last_time + 1.0;
	while (!stop_requested) {
		double now = monotonic_seconds();
		double dt = clampd(now - last_time, 0.0001, 0.25);

		last_time = now;
		for (size_t i = 0; i < sizeof(speakers) / sizeof(speakers[0]); i++) {
			struct speaker *sp = &speakers[i];
			double target, ctl_db;
			int ctl_value;

			sample_speaker(sp, now, dt);
			if (now < sp->next_control) {
				// temperature attenuation stays until the next control tick
			} else {
				if (sp->irms_a > cfg.i_limit_a * CURRENT_HYSTERESIS) {
					sp->i_atten_db = clampd(sp->i_atten_db +
						20.0 * log10(sp->irms_a / cfg.i_limit_a),
						0.0, 60.0);
					if (!sp->limited || now - sp->last_attack_log >= 2.0) {
						fprintf(stderr,
							"pipa-speakersafetyd: limiting %s I=%.3fA limit=%.3fA atten=%.2fdB\n",
							sp->name, sp->irms_a, cfg.i_limit_a,
							sp->i_atten_db);
						sp->last_attack_log = now;
					}
					sp->limited = true;
				} else {
					sp->i_atten_db = clampd(sp->i_atten_db -
						cfg.release_db_per_s * CONTROL_INTERVAL_S,
						0.0, 60.0);
				}
				if (sp->temp_valid && sp->temp_c > cfg.t_limit_c) {
					target = (sp->temp_c - cfg.t_limit_c) *
						cfg.t_gain_db_per_c;
					target = clampd(target, 0.0, cfg.t_max_atten_db);
					if (target > sp->temp_atten_db)
						sp->temp_atten_db = target;
					else
						sp->temp_atten_db = clampd(
							sp->temp_atten_db -
							cfg.release_db_per_s *
							CONTROL_INTERVAL_S,
							0.0, cfg.t_max_atten_db);
				} else {
					sp->temp_atten_db = clampd(sp->temp_atten_db -
						cfg.release_db_per_s * CONTROL_INTERVAL_S,
						0.0, cfg.t_max_atten_db);
				}
				sp->next_control = now + CONTROL_INTERVAL_S;
			}
			sp->atten_db = fmax(sp->i_atten_db, sp->temp_atten_db);
			ctl_db = sp->atten_db;
			ctl_value = VOLUME_MAX - (int)lround(ctl_db / VOLUME_STEP_DB);
			if (ctl_value != sp->last_ctl || now - sp->last_write >= 0.25) {
				if (set_hw_volume(sp->alsa_chan, ctl_value) == 0) {
					sp->last_ctl = ctl_value;
					sp->last_write = now;
				}
			}
		}

		if (now >= next_log) {
			bool active = false;

			for (size_t i = 0; i < sizeof(speakers) / sizeof(speakers[0]); i++) {
				struct speaker *sp = &speakers[i];

				if (sp->irms_a > 0.03)
					active = true;
				if (sp->atten_db < 0.25 && sp->limited) {
					fprintf(stderr, "pipa-speakersafetyd: %s recovered\n",
						sp->name);
					sp->limited = false;
				}
			}
			if (active) {
				for (size_t i = 0; i < sizeof(speakers) / sizeof(speakers[0]); i++) {
					struct speaker *sp = &speakers[i];
					fprintf(stderr,
						"pipa-speakersafetyd: %s I=%.3fA R=%.3f T=%.1fC atten=%.1fdB\n",
						sp->name, sp->irms_a, sp->r_ratio,
						sp->temp_c, sp->atten_db);
				}
			}
			next_log = now + 2.0;
		}
		usleep(200);
	}

	fprintf(stderr, "pipa-speakersafetyd: stopping\n");
	for (size_t i = 0; i < sizeof(speakers) / sizeof(speakers[0]); i++) {
		if (speakers[i].fd >= 0)
			close(speakers[i].fd);
	}
	snd_ctl_close(ctl);
	return 0;
}
