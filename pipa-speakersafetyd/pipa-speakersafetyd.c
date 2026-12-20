// SPDX-License-Identifier: GPL-2.0-only
//
// pipa-speakersafetyd - speaker protection for Xiaomi Pad 6 (pipa).
//
// Reads the four AW88261 current-sense ADC samples over I2C and applies
// per-speaker attenuation through the amp hardware volume controls. The
// model follows speakersafetyd: instantaneous coil heating is integrated
// through voice-coil and magnet thermal time constants. A fast RMS current
// cap runs in parallel so a hot note cannot exceed the safe electrical
// limit before the thermal nodes catch up.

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
#include <time.h>
#include <unistd.h>

#define CONFIG_PATH "/etc/pipa-speakersafetyd.conf"
#define CARD_NAME "hw:X6"
#define VOLUME_MAX 360
#define VOLUME_STEP_DB 0.25
#define CONTROL_INTERVAL_S 0.15
#define CURRENT_HYSTERESIS 1.02

struct config {
	double i_limit_a;
	double release_db_per_s;
	double r_e;
	double t_ambient;
	double t_limit_coil;
	double t_limit_magnet;
	double t_window;
	double tau_coil;
	double tau_magnet;
	double rth_coil;
	double rth_magnet;
	double rms_tau;
};

struct speaker {
	const char *name;
	const char *i2c_path;
	int i2c_addr;
	int alsa_chan;
	int fd;
	double mean_sq_a2;
	double irms_a;
	double coil_c;
	double magnet_c;
	double i_atten_db;
	double atten_db;
	double next_control;
	int last_ctl;
	double last_write;
	double last_attack_log;
	bool limited;
};

static struct config cfg = {
	.i_limit_a = 0.65,
	.release_db_per_s = 2.0,
	.r_e = 6.0,
	.t_ambient = 35.0,
	.t_limit_coil = 130.0,
	.t_limit_magnet = 110.0,
	.t_window = 20.0,
	.tau_coil = 8.0,
	.tau_magnet = 60.0,
	.rth_coil = 8.0,
	.rth_magnet = 20.0,
	.rms_tau = 0.15,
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
		double v = strtod(val, NULL);
		if (v <= 0.0 && strcmp(key, "t_ambient") != 0) {
			fprintf(stderr, "pipa-speakersafetyd: ignoring invalid %s=%s\n", key, val);
			continue;
		}
		if (!strcmp(key, "i_limit_a")) cfg.i_limit_a = v;
		else if (!strcmp(key, "release_db_per_s")) cfg.release_db_per_s = v;
		else if (!strcmp(key, "r_e")) cfg.r_e = v;
		else if (!strcmp(key, "t_ambient")) cfg.t_ambient = v;
		else if (!strcmp(key, "t_limit_coil")) cfg.t_limit_coil = v;
		else if (!strcmp(key, "t_limit_magnet")) cfg.t_limit_magnet = v;
		else if (!strcmp(key, "t_window")) cfg.t_window = v;
		else if (!strcmp(key, "tau_coil")) cfg.tau_coil = v;
		else if (!strcmp(key, "tau_magnet")) cfg.tau_magnet = v;
		else if (!strcmp(key, "rth_coil")) cfg.rth_coil = v;
		else if (!strcmp(key, "rth_magnet")) cfg.rth_magnet = v;
		else if (!strcmp(key, "rms_tau")) cfg.rms_tau = v;
		else fprintf(stderr, "pipa-speakersafetyd: unknown config key %s\n", key);
	}
	fclose(fp);
}

static int open_i2c(const char *path)
{
	int fd = open(path, O_RDWR);

	if (fd < 0)
		fprintf(stderr, "pipa-speakersafetyd: open %s failed: %s\n", path, strerror(errno));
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

static double clampd(double v, double lo, double hi)
{
	if (v < lo)
		return lo;
	if (v > hi)
		return hi;
	return v;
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

int main(int argc, char **argv)
{
	const char *config_path = CONFIG_PATH;
	double last_time = 0.0;
	double next_log;
	int read_errors = 0;

	if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
		printf("usage: %s [--config PATH]\n", argv[0]);
		return 0;
	}
	if (argc == 3 && !strcmp(argv[1], "--config"))
		config_path = argv[2];
	else if (argc != 1) {
		fprintf(stderr, "usage: %s [--config PATH]\n", argv[0]);
		return 2;
	}

	setvbuf(stderr, NULL, _IOLBF, 0);
	load_config(config_path);
	if (cfg.t_window <= 0.0 || cfg.rms_tau <= 0.0 || cfg.tau_coil <= 0.0 ||
	    cfg.tau_magnet <= 0.0 || cfg.i_limit_a <= 0.0 || cfg.r_e <= 0.0) {
		fprintf(stderr, "pipa-speakersafetyd: invalid config values\n");
		return 2;
	}
	if (open_ctl() < 0)
		return 1;
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	for (size_t i = 0; i < sizeof(speakers) / sizeof(speakers[0]); i++) {
		struct speaker *sp = &speakers[i];

		sp->fd = open_i2c(sp->i2c_path);
		if (sp->fd < 0)
			return 1;
		sp->coil_c = cfg.t_ambient;
		sp->magnet_c = cfg.t_ambient;
		// Start slightly attenuated and release gradually on startup.
		sp->i_atten_db = 6.0;
		sp->atten_db = 6.0;
		sp->next_control = last_time;
	}

	fprintf(stderr,
		"pipa-speakersafetyd: started: I_limit=%.3fA Re=%.1fohm "
		"coil_limit=%.1fC magnet_limit=%.1fC ambient=%.1fC\n",
		cfg.i_limit_a, cfg.r_e, cfg.t_limit_coil, cfg.t_limit_magnet, cfg.t_ambient);

	last_time = monotonic_seconds();
	next_log = last_time + 1.0;
	while (!stop_requested) {
		double now = monotonic_seconds();
		double dt = clampd(now - last_time, 0.0001, 0.25);
		double alpha = 1.0 - exp(-dt / cfg.rms_tau);

		last_time = now;
		for (size_t i = 0; i < sizeof(speakers) / sizeof(speakers[0]); i++) {
			struct speaker *sp = &speakers[i];
			int16_t isense = 0, vsense = 0;
			(void)vsense;
			double old_coil = sp->coil_c, old_magnet = sp->magnet_c;
			double pwr, over_c, over_m, target, ctl_db;
			int ctl_value;

			if (read_sense(sp, &isense, &vsense) < 0) {
				if (read_errors++ % 500 == 0)
					fprintf(stderr, "pipa-speakersafetyd: %s sense read failed: %s\n",
						sp->name, strerror(errno));
				isense = 0;
			}
			/* The AW88261 sense ADC is 12-bit signed. Reject out-of-range
			 * values seen while the amp powers down and its clocks stop. */
			if (isense > 2047 || isense < -2048)
				isense = 0;
			double amp = (double)isense * i_adc_full_scale_a;
			sp->mean_sq_a2 += alpha * (amp * amp - sp->mean_sq_a2);
			sp->irms_a = sqrt(sp->mean_sq_a2);

			pwr = sp->irms_a * sp->irms_a * cfg.r_e;
			sp->magnet_c +=
				((cfg.t_ambient + pwr * cfg.rth_magnet) - old_magnet) *
				(1.0 - exp(-dt / cfg.tau_magnet));
			sp->coil_c +=
				((old_magnet + pwr * cfg.rth_coil) - old_coil) *
				(1.0 - exp(-dt / cfg.tau_coil));

			if (now >= sp->next_control) {
				// Closed-loop current cap: add the attenuation needed for the
				// measured RMS current. Wait one control period for the RMS
				// filter to settle before correcting again.
				if (sp->irms_a > cfg.i_limit_a * CURRENT_HYSTERESIS) {
					sp->i_atten_db = clampd(sp->i_atten_db +
						20.0 * log10(sp->irms_a / cfg.i_limit_a), 0.0, 60.0);
					if (!sp->limited || now - sp->last_attack_log >= 2.0) {
						fprintf(stderr,
							"pipa-speakersafetyd: limiting %s I=%.3fA limit=%.3fA atten=%.2fdB\n",
							sp->name, sp->irms_a, cfg.i_limit_a, sp->i_atten_db);
						sp->last_attack_log = now;
					}
					sp->limited = true;
				} else {
					sp->i_atten_db = clampd(sp->i_atten_db -
						cfg.release_db_per_s * CONTROL_INTERVAL_S, 0.0, 60.0);
				}
				sp->next_control = now + CONTROL_INTERVAL_S;
			}
			over_c = (sp->coil_c - (cfg.t_limit_coil - cfg.t_window)) / cfg.t_window;
			over_m = (sp->magnet_c - (cfg.t_limit_magnet - cfg.t_window)) / cfg.t_window;
			if (over_c > 0.0 || over_m > 0.0)
				target = fmax(over_c, over_m) * 30.0;
			else
				target = 0.0;
			target = clampd(target, 0.0, 60.0);
			sp->atten_db = fmax(sp->i_atten_db, target);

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

				if (sp->irms_a > 0.02)
					active = true;
				if (sp->atten_db < 0.25 && sp->limited) {
					fprintf(stderr, "pipa-speakersafetyd: %s recovered\n", sp->name);
					sp->limited = false;
				}
			}
			if (active) {
				for (size_t i = 0; i < sizeof(speakers) / sizeof(speakers[0]); i++) {
					struct speaker *sp = &speakers[i];
					fprintf(stderr,
						"pipa-speakersafetyd: %s I=%.3fA P=%.2fW coil=%.1fC magnet=%.1fC atten=%.1fdB\n",
						sp->name, sp->irms_a,
						sp->irms_a * sp->irms_a * cfg.r_e,
						sp->coil_c, sp->magnet_c, sp->atten_db);
				}
				next_log = now + 2.0;
			} else {
				next_log = now + 2.0;
			}
		}
		usleep(2000);
	}

	fprintf(stderr, "pipa-speakersafetyd: stopping\n");
	for (size_t i = 0; i < sizeof(speakers) / sizeof(speakers[0]); i++) {
		if (speakers[i].fd >= 0)
			close(speakers[i].fd);
	}
	snd_ctl_close(ctl);
	return 0;
}
