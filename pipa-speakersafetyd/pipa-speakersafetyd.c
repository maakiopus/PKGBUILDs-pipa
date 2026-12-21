// SPDX-License-Identifier: GPL-2.0-only
//
// pipa-speakersafetyd - speaker protection for Xiaomi Pad 6 (pipa).
//
// AW88261 IV2CH special mode outputs speaker current and voltage in
// consecutive TDM slots.  The TERT TDM capture path records eight 16-bit
// channels at 48 kHz:
//   ch 2*n     = current  for speaker n
//   ch 2*n + 1 = voltage  for speaker n
//
// Android/Awinic-style coil protection:
//  - a 46.875 Hz pilot is injected by the PipeWire DSP graph
//  - current/voltage pilot amplitudes are extracted at full rate with a
//    windowed DFT, then R/R25 is converted to coil temperature:
//        T = t_ref_c + (R / R25 - 1) / t_coef
//  - --calibrate stores R25 per speaker
//  - loud playback can bias the pilot slightly (large voice-coil excursion),
//    so a current-dependent safety margin is added to the estimate
//  - full-rate RMS current limiting remains as a fast transient backstop

#include <alsa/asoundlib.h>
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CONFIG_PATH "/etc/pipa-speakersafetyd.conf"
#define CAL_DIR "/var/lib/pipa-speakersafetyd"
#define CAL_PATH CAL_DIR "/r25.conf"
#define CARD_NAME "hw:X6"
#define CAPTURE_DEV "hw:X6,1"
#define CAPTURE_FALLBACK "hw:0,1"
#define CAPTURE_RATE 48000
#define CAPTURE_CHANNELS 8
#define CAPTURE_MAX_BLOCK 2048
#define DFT_HOP_FRAMES 16384
#define VOLUME_MAX 360
#define VOLUME_STEP_DB 0.25
#define CONTROL_INTERVAL_S 0.15
#define CURRENT_HYSTERESIS 1.02
#define M_PI_D 3.14159265358979323846
#define NUM_SPEAKERS 4
#define DFT_CHANNELS (NUM_SPEAKERS * 2)
/*
 * AW88261 current sense: 16-bit two's complement, ISNS = DOUT/(2^15 - 1)
 * x 3.3 A, so full scale is 3.3 A at 32767 counts (Awinic datasheet).
 * The voltage sense is undocumented for this part; Awinic's internal-sense
 * rule (Vcalb = analog gain / ISNS_FS = 12 / 3.3) suggests ~12 V full scale,
 * which the daemon does not need because temperature uses the V/I ratio.
 *
 * TODO: confirm the voltage scale (12 V vs the AW88263's external 18 V) with
 * a known load. Absolute current is now datasheet-based and cross-checks the
 * battery coulomb counter within ~2x.
 */
#define TDM_CURRENT_SCALE_A (3.3 / 32767.0)
#define TDM_MIXER "MultiMedia2 Mixer TERT_TDM_TX_0"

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
	double pilot_min_amp;
	double t_bias_margin_c;
	double i_bias_ref_a;
	double t_bias_margin_max_c;
	double t_filter_tau_s;
	double i_peak_a;
	double i_peak_budget_s;
	double i_peak_temp_c;
	double ex_ratio_thr;
	double ex_gain_db;
	double ex_min_irms_a;
};

struct speaker {
	const char *name;
	int alsa_chan;
	double mean_sq_a2;
	double irms_a;
	double i_atten_db;
	double i2_budget;
	double i_cap_a;
	double r_fast;
	double r_slow;
	double ex_atten_db;
	bool r_track_valid;
	double temp_atten_db;
	double atten_db;
	double r25;
	double r_ratio;
	double temp_c;
	double raw_temp_c;
	bool temp_valid;
	double next_control;
	int last_ctl;
	double last_write;
	double last_attack_log;
	bool limited;
};

static struct config cfg = {
	.i_limit_a = 0.85,
	.release_db_per_s = 2.0,
	.rms_tau = 0.15,
	.t_coef = 0.00393,
	.t_ref_c = 25.0,
	.t_limit_c = 120.0,
	.t_gain_db_per_c = 2.0,
	.t_max_atten_db = 10.0,
	.pilot_hz = 46.875,
	.pilot_window_s = 2.56,
	.pilot_min_amp = 1.0,
	.t_bias_margin_c = 20.0,
	.i_bias_ref_a = 0.445,
	.t_bias_margin_max_c = 30.0,
	.t_filter_tau_s = 1.0,
	.i_peak_a = 1.1,
	.i_peak_budget_s = 0.75,
	.i_peak_temp_c = 90.0,
	.ex_ratio_thr = 0.12,
	.ex_gain_db = 30.0,
	.ex_min_irms_a = 0.10,
};

// Capture channel pairs are ordered by TDM TX slot pairs: slot 0/1 (@34),
// slot 2/3 (@35), slot 4/5 (@36), slot 6/7 (@37).
static struct speaker speakers[NUM_SPEAKERS] = {
	{ .name = "bottom-left", .alsa_chan = 2, .last_ctl = -1 },
	{ .name = "top-left", .alsa_chan = 3, .last_ctl = -1 },
	{ .name = "top-right", .alsa_chan = 0, .last_ctl = -1 },
	{ .name = "bottom-right", .alsa_chan = 1, .last_ctl = -1 },
};

static volatile sig_atomic_t stop_requested;
static snd_ctl_t *ctl;
static snd_pcm_t *pcm;
static const char *capture_opened = CAPTURE_DEV;

static int16_t *capture_ring;
static double *win_cos;
static double *win_sin;
static size_t window_frames;
static size_t window_fill;
static size_t ring_pos;
static uint64_t frames_since_dft;
static double window_sum;
static double last_dft_time;
static unsigned int capture_period_frames = 1024;
static bool capture_logged;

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

static void parse_config_value(const char *key, const char *val)
{
	char *end;
	double v = strtod(val, &end);
	bool zero_ok = !strcmp(key, "t_bias_margin_c") ||
		!strcmp(key, "t_bias_margin_max_c") ||
		!strcmp(key, "i_peak_a");

	while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r')
		end++;
	if (end == val || *end != '\0' || !isfinite(v)) {
		fprintf(stderr, "pipa-speakersafetyd: ignoring invalid %s=%s\n",
			key, val);
		return;
	}
	if ((!zero_ok && v <= 0.0) || (zero_ok && v < 0.0)) {
		fprintf(stderr, "pipa-speakersafetyd: ignoring invalid %s=%s\n",
			key, val);
		return;
	}
	if (!strcmp(key, "i_limit_a"))
		cfg.i_limit_a = v;
	else if (!strcmp(key, "release_db_per_s"))
		cfg.release_db_per_s = v;
	else if (!strcmp(key, "rms_tau"))
		cfg.rms_tau = v;
	else if (!strcmp(key, "t_coef"))
		cfg.t_coef = v;
	else if (!strcmp(key, "t_ref_c"))
		cfg.t_ref_c = v;
	else if (!strcmp(key, "t_limit_c"))
		cfg.t_limit_c = v;
	else if (!strcmp(key, "t_gain_db_per_c"))
		cfg.t_gain_db_per_c = v;
	else if (!strcmp(key, "t_max_atten_db"))
		cfg.t_max_atten_db = v;
	else if (!strcmp(key, "pilot_hz"))
		cfg.pilot_hz = v;
	else if (!strcmp(key, "pilot_window_s"))
		cfg.pilot_window_s = v;
	else if (!strcmp(key, "pilot_min_amp"))
		cfg.pilot_min_amp = v;
	else if (!strcmp(key, "t_bias_margin_c"))
		cfg.t_bias_margin_c = v;
	else if (!strcmp(key, "i_bias_ref_a"))
		cfg.i_bias_ref_a = v;
	else if (!strcmp(key, "t_bias_margin_max_c"))
		cfg.t_bias_margin_max_c = v;
	else if (!strcmp(key, "t_filter_tau_s"))
		cfg.t_filter_tau_s = v;
	else if (!strcmp(key, "i_peak_a"))
		cfg.i_peak_a = v;
	else if (!strcmp(key, "i_peak_budget_s"))
		cfg.i_peak_budget_s = v;
	else if (!strcmp(key, "i_peak_temp_c"))
		cfg.i_peak_temp_c = v;
	else if (!strcmp(key, "ex_ratio_thr"))
		cfg.ex_ratio_thr = v;
	else if (!strcmp(key, "ex_gain_db"))
		cfg.ex_gain_db = v;
	else if (!strcmp(key, "ex_min_irms_a"))
		cfg.ex_min_irms_a = v;
	else if (!strcmp(key, "pilot_max_irms_a"))
		return; /* deprecated: temperature is no longer gated on loudness */
	else
		fprintf(stderr, "pipa-speakersafetyd: unknown config key %s\n", key);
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
		parse_config_value(key, val);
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
	if (cfg.pilot_min_amp <= 0.0 || cfg.t_filter_tau_s <= 0.0)
		return false;
	if (cfg.t_bias_margin_c < 0.0 || cfg.i_bias_ref_a <= 0.0 ||
	    cfg.t_bias_margin_max_c < 0.0)
		return false;
	if (cfg.i_peak_a < 0.0 || cfg.i_peak_budget_s <= 0.0 ||
	    cfg.i_peak_temp_c <= 0.0)
		return false;
	return true;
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

static int set_mixer_boolean(const char *name, int value)
{
	snd_ctl_elem_id_t *id;
	snd_ctl_elem_value_t *ev;
	int err;

	snd_ctl_elem_id_alloca(&id);
	snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_MIXER);
	snd_ctl_elem_id_set_name(id, name);
	snd_ctl_elem_id_set_index(id, 0);
	snd_ctl_elem_value_alloca(&ev);
	snd_ctl_elem_value_set_id(ev, id);
	snd_ctl_elem_value_set_integer(ev, 0, value);
	err = snd_ctl_elem_write(ctl, ev);
	if (err < 0)
		fprintf(stderr, "pipa-speakersafetyd: ALSA mixer %s=%d failed: %s\n",
			name, value, snd_strerror(err));
	return err;
}

static int set_hw_volume(int chan, int value)
{
	char name[64];
	snd_ctl_elem_value_t *ev;
	int err;

	value = clampd(value, 0, VOLUME_MAX);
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

static void reset_capture_window(void)
{
	if (capture_ring)
		memset(capture_ring, 0, window_frames * DFT_CHANNELS * sizeof(*capture_ring));
	window_fill = 0;
	ring_pos = 0;
	frames_since_dft = 0;
}

static int alloc_window(void)
{
	size_t n = (size_t)lround(cfg.pilot_window_s * CAPTURE_RATE);
	size_t i;

	n = (n / 1024) * 1024;
	if (n < 9600)
		n = 9600;
	window_frames = n;
	capture_ring = calloc(window_frames * DFT_CHANNELS, sizeof(*capture_ring));
	win_cos = calloc(window_frames, sizeof(*win_cos));
	win_sin = calloc(window_frames, sizeof(*win_sin));
	if (!capture_ring || !win_cos || !win_sin)
		return -1;
	window_sum = 0.0;
	for (i = 0; i < window_frames; i++) {
		double w = 0.5 * (1.0 - cos(2.0 * M_PI_D * (double)i /
					     (double)(window_frames - 1)));
		double ph = 2.0 * M_PI_D * cfg.pilot_hz * (double)i / CAPTURE_RATE;

		win_cos[i] = w * cos(ph);
		win_sin[i] = w * sin(ph);
		window_sum += w;
	}
	reset_capture_window();
	return 0;
}

static int open_capture(void)
{
	snd_pcm_hw_params_t *hw;
	unsigned int rate = CAPTURE_RATE;
	snd_pcm_uframes_t period = 1024;
	int err;

	err = snd_pcm_open(&pcm, CAPTURE_DEV, SND_PCM_STREAM_CAPTURE, 0);
	capture_opened = CAPTURE_DEV;
	if (err < 0) {
		err = snd_pcm_open(&pcm, CAPTURE_FALLBACK,
				   SND_PCM_STREAM_CAPTURE, 0);
		capture_opened = CAPTURE_FALLBACK;
	}
	if (err < 0) {
		fprintf(stderr, "pipa-speakersafetyd: capture open failed: %s\n",
			snd_strerror(err));
		return -1;
	}
	snd_pcm_hw_params_alloca(&hw);
	snd_pcm_hw_params_any(pcm, hw);
	err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
	if (!err)
		err = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE);
	if (!err)
		err = snd_pcm_hw_params_set_channels(pcm, hw, CAPTURE_CHANNELS);
	if (!err)
		err = snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, 0);
	if (!err)
		err = snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, 0);
	if (!err)
		err = snd_pcm_hw_params(pcm, hw);
	if (err < 0) {
		fprintf(stderr, "pipa-speakersafetyd: capture hw_params failed: %s\n",
			snd_strerror(err));
		snd_pcm_close(pcm);
		pcm = NULL;
		return -1;
	}
	if (rate != CAPTURE_RATE || period > CAPTURE_MAX_BLOCK) {
		fprintf(stderr, "pipa-speakersafetyd: unsupported capture "
			"rate=%u period=%lu\n", rate, (unsigned long)period);
		snd_pcm_close(pcm);
		pcm = NULL;
		return -1;
	}
	capture_period_frames = (unsigned int)period;
	if (!capture_logged) {
		fprintf(stderr, "pipa-speakersafetyd: capture %s 8ch S16 %u Hz "
			"period=%lu frames\n", capture_opened, rate,
			(unsigned long)period);
		capture_logged = true;
	}
	return 0;
}

static int recover_capture(int err)
{
	int rc;

	fprintf(stderr, "pipa-speakersafetyd: capture recover: %s\n",
		snd_strerror(err));
	rc = snd_pcm_prepare(pcm);
	reset_capture_window();
	if (rc < 0) {
		fprintf(stderr, "pipa-speakersafetyd: capture prepare failed: %s\n",
			snd_strerror(rc));
		return -1;
	}
	return 0;
}

static bool capture_block_valid(const int16_t *buf, int frames)
{
	bool nonzero = false;

	for (int i = 0; i < frames * DFT_CHANNELS; i++) {
		int16_t v = buf[i];

		if (v >= 30000 || v <= -30000)
			return false;
		if (v)
			nonzero = true;
	}
	return nonzero;
}

static void close_capture(void)
{
	if (!pcm)
		return;
	snd_pcm_close(pcm);
	pcm = NULL;
	reset_capture_window();
}

static void capture_insert_and_current(const int16_t *buf, int frames, double dt)
{
	double sumsq[NUM_SPEAKERS] = { 0 };
	double alpha = 1.0 - exp(-dt / cfg.rms_tau);
	int i, ch, sp;

	for (i = 0; i < frames; i++) {
		const int16_t *f = &buf[i * DFT_CHANNELS];

		for (ch = 0; ch < DFT_CHANNELS; ch++)
			capture_ring[ring_pos * DFT_CHANNELS + ch] = f[ch];
		ring_pos = (ring_pos + 1) % window_frames;
		if (window_fill < window_frames)
			window_fill++;
		for (sp = 0; sp < NUM_SPEAKERS; sp++) {
			double v = f[2 * sp];

			sumsq[sp] += v * v;
		}
	}
	for (sp = 0; sp < NUM_SPEAKERS; sp++) {
		double ms = sumsq[sp] / (double)frames;

		speakers[sp].mean_sq_a2 += alpha * (ms - speakers[sp].mean_sq_a2);
		speakers[sp].irms_a = sqrt(fmax(speakers[sp].mean_sq_a2, 0.0)) *
			TDM_CURRENT_SCALE_A;
	}
	frames_since_dft += (uint64_t)frames;
}

static void capture_dft(double amps[DFT_CHANNELS])
{
	double re[DFT_CHANNELS] = { 0 };
	double im[DFT_CHANNELS] = { 0 };
	size_t idx = ring_pos;
	size_t i;
	int ch;

	for (i = 0; i < window_frames; i++) {
		const int16_t *f = &capture_ring[idx * DFT_CHANNELS];
		double wc = win_cos[i];
		double ws = win_sin[i];

		for (ch = 0; ch < DFT_CHANNELS; ch++) {
			re[ch] += (double)f[ch] * wc;
			im[ch] += (double)f[ch] * ws;
		}
		idx++;
		if (idx == window_frames)
			idx = 0;
	}
	for (ch = 0; ch < DFT_CHANNELS; ch++)
		amps[ch] = 2.0 * hypot(re[ch], im[ch]) / window_sum;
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
		for (size_t i = 0; i < NUM_SPEAKERS; i++) {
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
	fprintf(fp, "# raw TDM voltage/current pilot ratio at %.3f Hz\n",
		cfg.pilot_hz);
	for (size_t i = 0; i < NUM_SPEAKERS; i++)
		fprintf(fp, "%s %.6f\n", speakers[i].name, speakers[i].r25);
	fclose(fp);
	return 0;
}

static double safety_margin_c(double irms_a)
{
	double ratio = irms_a / cfg.i_bias_ref_a;
	double margin = cfg.t_bias_margin_c * ratio * ratio;

	if (margin > cfg.t_bias_margin_max_c)
		margin = cfg.t_bias_margin_max_c;
	return margin;
}

static void update_temperatures(const double amps[DFT_CHANNELS], double now)
{
	double dt = last_dft_time > 0.0 ? clampd(now - last_dft_time, 0.01, 2.0) : 0.25;
	double filter_alpha = 1.0 - exp(-dt / cfg.t_filter_tau_s);

	last_dft_time = now;
	for (size_t i = 0; i < NUM_SPEAKERS; i++) {
		struct speaker *sp = &speakers[i];
		double iamp = amps[2 * i];
		double vamp = amps[2 * i + 1];
		double ratio, temp, margin;

		if (sp->r25 <= 0.0)
			continue;
		if (iamp < cfg.pilot_min_amp || vamp < cfg.pilot_min_amp)
			continue;
		ratio = vamp / iamp;
		if (!(ratio > 0.2 && ratio < 20.0))
			continue;
		temp = cfg.t_ref_c + (ratio / sp->r25 - 1.0) / cfg.t_coef;
		if (temp < -20.0 || temp > 250.0)
			continue;
		margin = safety_margin_c(sp->irms_a);
		sp->raw_temp_c = temp;
		temp += margin;
		if (!sp->temp_valid) {
			sp->temp_c = temp;
			sp->temp_valid = true;
		} else {
			sp->temp_c += filter_alpha * (temp - sp->temp_c);
		}
		sp->r_ratio = ratio;
		if (!sp->r_track_valid) {
			sp->r_fast = ratio;
			sp->r_slow = ratio;
			sp->r_track_valid = true;
		} else {
			double a_fast = 1.0 - exp(-dt / 0.3);
			double a_slow = 1.0 - exp(-dt / 10.0);

			sp->r_fast += a_fast * (ratio - sp->r_fast);
			sp->r_slow += a_slow * (ratio - sp->r_slow);
		}
		/* Excursion guard: a fast R rise over the slow baseline while the
		 * speaker is loud indicates cone-excursion (BL) nonlinearity, not
		 * slow coil heating. */
		{
			double excess = sp->r_slow > 0.0 ?
				sp->r_fast / sp->r_slow - 1.0 : 0.0;
			double ex_target = 0.0;

			if (excess > cfg.ex_ratio_thr &&
			    sp->irms_a > cfg.ex_min_irms_a)
				ex_target = clampd((excess - cfg.ex_ratio_thr) *
					cfg.ex_gain_db, 0.0, cfg.t_max_atten_db);
			if (ex_target > sp->ex_atten_db)
				sp->ex_atten_db = ex_target;
			else
				sp->ex_atten_db = clampd(sp->ex_atten_db -
					cfg.release_db_per_s * dt, 0.0,
					cfg.t_max_atten_db);
		}
	}
}

static int calibrate_mode(double seconds)
{
	const double warmup_s = cfg.pilot_window_s + 0.5;
	double sum[NUM_SPEAKERS] = { 0 };
	unsigned int count[NUM_SPEAKERS] = { 0 };
	double start = monotonic_seconds();
	double end = start + warmup_s + seconds;
	double last_print = start;

	if (open_ctl() < 0 || open_capture() < 0 || alloc_window() < 0)
		return 1;
	if (set_mixer_boolean(TDM_MIXER, 1) < 0)
		return 1;
	fprintf(stderr, "pipa-speakersafetyd: calibrating R25 for %.1f s "
		"(play a silent stream through the DSP sink)\n", seconds);
	int16_t buf[CAPTURE_MAX_BLOCK * DFT_CHANNELS];
	while (monotonic_seconds() < end && !stop_requested) {
		int n = snd_pcm_readi(pcm, buf, capture_period_frames);

		if (n < 0) {
			if (recover_capture(n) < 0)
				return 1;
			continue;
		}
		if (n == 0)
			continue;
		if (!capture_block_valid(buf, n)) {
			close_capture();
			usleep(300000);
			if (open_capture() < 0)
				return 1;
			set_mixer_boolean(TDM_MIXER, 1);
			continue;
		}
		capture_insert_and_current(buf, n, (double)n / CAPTURE_RATE);
		for (size_t i = 0; i < NUM_SPEAKERS; i++) {
			if (speakers[i].irms_a > 0.15) {
				fprintf(stderr, "pipa-speakersafetyd: loud playback "
					"detected during calibration (%s I=%.3fA); "
					"play a silent stream and retry\n",
					speakers[i].name, speakers[i].irms_a);
				return 1;
			}
		}
		if (monotonic_seconds() - last_print >= 1.0) {
			last_print = monotonic_seconds();
			fprintf(stderr, "pipa-speakersafetyd: calibrating... "
				"irms0=%.3fA\n", speakers[0].irms_a);
		}
		if (monotonic_seconds() - start < warmup_s)
			continue;
		if (window_fill < window_frames ||
		    frames_since_dft < DFT_HOP_FRAMES)
			continue;
		frames_since_dft = 0;
		double amps[DFT_CHANNELS];

		capture_dft(amps);
		for (size_t i = 0; i < NUM_SPEAKERS; i++) {
			double iamp = amps[2 * i];
			double vamp = amps[2 * i + 1];

			if (iamp < cfg.pilot_min_amp || vamp < cfg.pilot_min_amp)
				continue;
			double ratio = vamp / iamp;

			if (ratio > 0.2 && ratio < 20.0) {
				sum[i] += ratio;
				count[i]++;
			}
		}
	}
	bool ok = true;

	for (size_t i = 0; i < NUM_SPEAKERS; i++) {
		if (!count[i]) {
			fprintf(stderr, "pipa-speakersafetyd: calibration failed for %s\n",
				speakers[i].name);
			ok = false;
			continue;
		}
		speakers[i].r25 = sum[i] / count[i];
		fprintf(stderr, "pipa-speakersafetyd: %s R25=%.6f (%u samples)\n",
			speakers[i].name, speakers[i].r25, count[i]);
	}
	if (!ok || save_calibration() < 0) {
		fprintf(stderr, "pipa-speakersafetyd: calibration not saved\n");
		return 1;
	}
	fprintf(stderr, "pipa-speakersafetyd: saved %s\n", CAL_PATH);
	snd_pcm_close(pcm);
	snd_ctl_close(ctl);
	return 0;
}

// Short-term headroom: brief peaks (beat drops) may exceed the long-term RMS
// cap while a leaky energy budget lasts and the coil is still cool. The
// average energy still converges to i_limit_a once the budget is spent.
static double update_current_cap(struct speaker *sp)
{
	double cap = cfg.i_limit_a;
	double budget_max = cfg.i_limit_a * cfg.i_limit_a * cfg.i_peak_budget_s;

	if (cfg.i_peak_a > cfg.i_limit_a && sp->temp_valid &&
	    sp->temp_c < cfg.i_peak_temp_c) {
		double taper = clampd((cfg.i_peak_temp_c - sp->temp_c) /
				      (cfg.i_peak_temp_c - cfg.t_ref_c), 0.0, 1.0);

		cap += (cfg.i_peak_a - cfg.i_limit_a) * taper;
	}
	sp->i2_budget += (cfg.i_limit_a * cfg.i_limit_a -
			  sp->irms_a * sp->irms_a) * CONTROL_INTERVAL_S;
	sp->i2_budget = clampd(sp->i2_budget, 0.0, budget_max);
	/* fade the extra headroom out as the budget is spent */
	cap = cfg.i_limit_a + (cap - cfg.i_limit_a) *
		clampd(sp->i2_budget / (0.25 * budget_max), 0.0, 1.0);
	sp->i_cap_a = cap;
	return cap;
}

static void update_control(struct speaker *sp, double now)
{
	double target, ctl_db;
	int ctl_value;

	double cap;

	if (now < sp->next_control)
		return;
	cap = update_current_cap(sp);
	if (sp->irms_a > cap * CURRENT_HYSTERESIS) {
		sp->i_atten_db = clampd(sp->i_atten_db +
			20.0 * log10(sp->irms_a / cap), 0.0, cfg.t_max_atten_db);
		if (!sp->limited || now - sp->last_attack_log >= 2.0) {
			fprintf(stderr, "pipa-speakersafetyd: limiting %s "
				"I=%.3fA cap=%.3fA budget=%.2f atten=%.2fdB\n",
				sp->name, sp->irms_a, cap, sp->i2_budget,
				sp->i_atten_db);
			sp->last_attack_log = now;
		}
		sp->limited = true;
	} else {
		sp->i_atten_db = clampd(sp->i_atten_db -
			cfg.release_db_per_s * CONTROL_INTERVAL_S, 0.0,
			cfg.t_max_atten_db);
	}
	if (sp->temp_valid && sp->temp_c > cfg.t_limit_c) {
		target = clampd((sp->temp_c - cfg.t_limit_c) *
			cfg.t_gain_db_per_c, 0.0, cfg.t_max_atten_db);
		if (target >= sp->temp_atten_db)
			sp->temp_atten_db = target;
		else
			sp->temp_atten_db = clampd(sp->temp_atten_db -
				cfg.release_db_per_s * CONTROL_INTERVAL_S,
				0.0, cfg.t_max_atten_db);
	} else {
		sp->temp_atten_db = clampd(sp->temp_atten_db -
			cfg.release_db_per_s * CONTROL_INTERVAL_S,
			0.0, cfg.t_max_atten_db);
	}
	sp->atten_db = fmax(fmax(sp->temp_atten_db, sp->i_atten_db),
			     sp->ex_atten_db);
	ctl_db = sp->atten_db;
	ctl_value = VOLUME_MAX - (int)lround(ctl_db / VOLUME_STEP_DB);
	if (ctl_value == sp->last_ctl && now - sp->last_write < 0.25) {
		sp->next_control = now + CONTROL_INTERVAL_S;
		return;
	}
	if (set_hw_volume(sp->alsa_chan, ctl_value) == 0) {
		sp->last_ctl = ctl_value;
		sp->last_write = now;
	}
	sp->next_control = now + CONTROL_INTERVAL_S;
}

static int run_daemon(const char *config_path)
{
	int16_t buf[CAPTURE_MAX_BLOCK * DFT_CHANNELS];
	double next_log;
	double next_control = monotonic_seconds();
	int invalid_blocks = 0;

	(void)config_path;
	if (!load_calibration())
		fprintf(stderr, "pipa-speakersafetyd: warning: no R25 calibration "
			"(%s); temperature protection disabled, run --calibrate\n",
			CAL_PATH);
	if (open_ctl() < 0 || alloc_window() < 0)
		return 1;
	if (set_mixer_boolean(TDM_MIXER, 1) < 0)
		return 1;
	for (size_t i = 0; i < NUM_SPEAKERS; i++) {
		speakers[i].temp_c = cfg.t_ref_c;
		speakers[i].atten_db = 0.0;
		speakers[i].next_control = 0.0;
		speakers[i].i2_budget = cfg.i_limit_a * cfg.i_limit_a *
			cfg.i_peak_budget_s;
	}
	fprintf(stderr, "pipa-speakersafetyd: started: I_limit=%.3fA "
		"t_limit=%.1fC pilot=%.3fHz win=%.2fs margin=%.1fC "
		"peak=%.2fA/%.2fs below %.0fC\n",
		cfg.i_limit_a, cfg.t_limit_c, cfg.pilot_hz,
		cfg.pilot_window_s, cfg.t_bias_margin_c, cfg.i_peak_a,
		cfg.i_peak_budget_s, cfg.i_peak_temp_c);
	next_log = monotonic_seconds() + 1.0;
	while (!stop_requested) {
		if (!pcm) {
			if (open_capture() < 0) {
				usleep(500000);
				continue;
			}
			set_mixer_boolean(TDM_MIXER, 1);
			last_dft_time = 0.0;
			invalid_blocks = 0;
		}
		int n = snd_pcm_readi(pcm, buf, capture_period_frames);
		double now;

		if (n < 0) {
			if (recover_capture(n) < 0) {
				close_capture();
				usleep(500000);
			}
			continue;
		}
		if (n == 0)
			continue;
		now = monotonic_seconds();
		if (!capture_block_valid(buf, n)) {
			if (++invalid_blocks >= 5) {
				close_capture();
				usleep(300000);
				continue;
			}
			if (now >= next_control) {
				for (size_t i = 0; i < NUM_SPEAKERS; i++)
					update_control(&speakers[i], now);
				next_control = now + CONTROL_INTERVAL_S;
			}
			continue;
		}
		invalid_blocks = 0;
		capture_insert_and_current(buf, n, (double)n / CAPTURE_RATE);
		if (window_fill >= window_frames &&
		    frames_since_dft >= DFT_HOP_FRAMES) {
			double amps[DFT_CHANNELS];

			frames_since_dft = 0;
			capture_dft(amps);
			update_temperatures(amps, now);
		}
		if (now >= next_control) {
			for (size_t i = 0; i < NUM_SPEAKERS; i++)
				update_control(&speakers[i], now);
			next_control = now + CONTROL_INTERVAL_S;
		}
		if (now < next_log)
			continue;
		bool active = false;

		for (size_t i = 0; i < NUM_SPEAKERS; i++) {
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
			for (size_t i = 0; i < NUM_SPEAKERS; i++) {
				struct speaker *sp = &speakers[i];

				fprintf(stderr, "pipa-speakersafetyd: %s I=%.3fA "
					"cap=%.3fA budget=%.2f R=%.3f rawT=%.1fC "
					"T=%.1fC atten=%.1fdB ex=%.1fdB\n",
					sp->name, sp->irms_a, sp->i_cap_a,
					sp->i2_budget, sp->r_ratio, sp->raw_temp_c,
					sp->temp_c, sp->atten_db, sp->ex_atten_db);
			}
		}
		next_log = now + 2.0;
	}
	fprintf(stderr, "pipa-speakersafetyd: stopping\n");
	close_capture();
	if (ctl)
		snd_ctl_close(ctl);
	return 0;
}

int main(int argc, char **argv)
{
	const char *config_path = CONFIG_PATH;
	bool calibrate = false;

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
		return calibrate_mode(8.0);
	return run_daemon(config_path);
}
