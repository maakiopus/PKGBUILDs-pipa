// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * pipa-camera-app: camera client for Xiaomi Pad 6 with a full-bleed
 * GNOME-Camera-like UI, rotary dials, zoom, orientation and manual controls.
 *
 * Validation / test env hooks (all optional):
 *   PIPA_CAMERA_SMOKE=1                 existing controls/4K/60fps smoke + zoom/image checks
 *   PIPA_CAMERA_FORCE_WL_TRANSFORM=0..3 override Wayland output transform
 *   PIPA_CAMERA_UI_SNAPSHOT_DIR=<dir>   render in-app UI PNGs (panel closed/open)
 *   PIPA_CAMERA_UI_SNAPSHOT_SIZE=WxH    window size before snapshotting
 *   PIPA_CAMERA_UI_SNAPSHOT_FORCE=1     allow snapshots together with SMOKE
 *   PIPA_CAMERA_TEST_SHOT_DIR=<dir>     wait 2 s, capture deterministic PNG, exit
 *     PIPA_CAMERA_TEST_CAMERA=front|back  PIPA_CAMERA_TEST_RES=720p|1080p|1440p|4K
 *     PIPA_CAMERA_TEST_ZOOM=1.0..4.0
 *   PIPA_CAMERA_PERF_SCROLL=closed|open|scroll  scroll the panel 4 s, log preview fps, exit
 *   PIPA_CAMERA_TEST_RECORD_MS=2000      record video silently for N ms, log path, exit
 *   PIPA_CAMERA_TEST_TORCH=1            toggle torch for 1 s, log result, exit 0/2
 *   PIPA_CAMERA_TEST_FLASH_MODE=mode    off|auto|on|torch LED check, log result, exit 0/2
 */

#include <cairo.h>
#include <gtk/gtk.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <wayland-client.h>
#include <libcamera/libcamera.h>
#include <libcamera/control_ids.h>
#include <libcamera/formats.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <poll.h>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

using namespace libcamera;

namespace {

struct Resolution {
	const char *label;
	const char *shortLabel;
	unsigned int width;
	unsigned int height;
};

const Resolution kResolutions[] = {
	{ "720p · 1280×720", "720p", 1280, 720 },
	{ "1080p · 1920×1080", "1080p", 1920, 1080 },
	{ "1440p · 2560×1440", "1440p", 2560, 1440 },
	{ "4K · 3840×2160", "4K", 3840, 2160 },
};

constexpr int kDefaultResolution = 1;
constexpr int kDefaultCamera = 0;

const int kFpsOptions[] = { 30, 60, 120 };
constexpr int kDefaultFps = 1;

enum class FocusMode {
	Continuous,
	Manual,
	TriggerPending,
	Triggered,
};

enum class DialKind {
	Focus = 0,
	Exposure = 1,
	Zoom = 2,
};

enum class FlashMode {
	Off = 0,
	Auto = 1,
	On = 2,
	Torch = 3,
};

enum class UiMode {
	Starting,
	Streaming,
	SwitchingCamera,
	SwitchingResolution,
	Error,
};

struct FrameData {
	std::vector<uint8_t> pixels;
	GdkTexture *dmabufTex = nullptr;
	const void *mappedPtr = nullptr;
	int stride = 0;
	int width = 0;
	int height = 0;
	uint64_t sequence = 0;
	int afState = -1;
	int focusFom = -1;
	float lensPosition = 0.0f;
	int exposureTime = 0;
	float analogueGain = 0.0f;
	float contrast = -1.0f;
	float gamma = -1.0f;
};

/* Pure rotation helper: visual clockwise 90-degree steps for a wl_output
 * transform value (0..3), matching pipa-orientation's calibrated tables. */
int rotationStepsForWl(int wlTransform, bool isFront)
{
	const int wl = ((wlTransform % 4) + 4) % 4;
	/* Front calibrated on device (wl2 -> 270 CW, wl3 -> 180 CW). */
	int steps = isFront ? ((9 - wl) % 4) : ((wl + 1) % 4);
	/* Runtime trim for device verification without rebuilding:
	 * PIPA_CAMERA_ROT_FRONT / PIPA_CAMERA_ROT_BACK = absolute 90-degree
	 * clockwise steps (0..3). */
	const char *override = g_getenv(isFront ? "PIPA_CAMERA_ROT_FRONT" : "PIPA_CAMERA_ROT_BACK");
	if (override && *override) {
		const int value = atoi(override);
		if (value >= 0 && value <= 3)
			steps = value;
	}
	return ((steps % 4) + 4) % 4;
}

double clampD(double v, double lo, double hi)
{
	return std::max(lo, std::min(hi, v));
}

float clampF(float v, float lo, float hi)
{
	return std::max(lo, std::min(hi, v));
}

float quantizeZoom(float z)
{
	z = clampF(z, 1.0f, 4.0f);
	return std::round(z * 10.0f) / 10.0f;
}

void setLabelIfChanged(GtkWidget *label, const char *text)
{
	if (!label || !text)
		return;
	if (g_strcmp0(gtk_label_get_text(GTK_LABEL(label)), text) != 0)
		gtk_label_set_text(GTK_LABEL(label), text);
}

std::string formatTimeShort(int us)
{
	if (us <= 0)
		return "—";
	if (us < 1000) {
		char buf[32];
		snprintf(buf, sizeof(buf), "%.2f", us / 1000.0);
		std::string s = buf;
		while (s.size() > 1 && s.back() == '0')
			s.pop_back();
		if (s.back() == '.')
			s.pop_back();
		return s + "ms";
	}
	char buf[32];
	snprintf(buf, sizeof(buf), "%dms", static_cast<int>(std::lround(us / 1000.0)));
	return buf;
}

std::string formatTimePanel(int us)
{
	if (us <= 0)
		return "—";
	std::string s = formatTimeShort(us);
	size_t pos = s.find("ms");
	if (pos != std::string::npos)
		s.insert(pos, " ");
	return s;
}

std::string formatLimit(int us)
{
	if (us < 1000) {
		char buf[32];
		snprintf(buf, sizeof(buf), "%d µs", us);
		return buf;
	}
	return formatTimePanel(us);
}

std::string formatZoom(float z)
{
	char buf[32];
	snprintf(buf, sizeof(buf), "%.1f×", z);
	return buf;
}

const char *flashModeName(FlashMode mode)
{
	switch (mode) {
	case FlashMode::Off: return "Off";
	case FlashMode::Auto: return "Auto";
	case FlashMode::On: return "On";
	case FlashMode::Torch: return "Torch";
	}
	return "Off";
}

double exposureNorm(int us, int minUs, int maxUs)
{
	if (minUs <= 0 || maxUs <= minUs)
		return 0.0;
	return std::log(static_cast<double>(us) / minUs) / std::log(static_cast<double>(maxUs) / minUs);
}

int exposureFromNorm(double t, int minUs, int maxUs)
{
	t = clampD(t, 0.0, 1.0);
	if (minUs <= 0 || maxUs <= minUs)
		return minUs;
	const double us = minUs * std::pow(static_cast<double>(maxUs) / minUs, t);
	return static_cast<int>(std::lround(us));
}

static const char *kCss = R"CSS(
window { background-color: #000; }
window.pipa-window { background-color: transparent; }
.pipa-root { background-color: #000; }
.pipa-scrim-top { background: linear-gradient(to bottom, rgba(0,0,0,0.42), rgba(0,0,0,0)); }
.pipa-scrim-bottom { background: linear-gradient(to top, rgba(0,0,0,0.48), rgba(0,0,0,0)); }
.pipa-pill { background-color: rgba(0,0,0,0.45); border-radius: 999px; }
.pipa-status-pill { min-height: 36px; padding: 0 14px; }
.pipa-status-pill.compact { padding: 0 12px; }
.pipa-status-label { color: #fff; font-weight: 600; font-size: 12px; font-feature-settings: "tnum" 1; }
.pipa-dot { min-width: 8px; min-height: 8px; border-radius: 999px; background-color: #fff; }
.pipa-dot.error { background-color: #ff7a66; }
.pipa-dot.warn { background-color: #f5c84c; }
.pipa-dot.rec { background-color: #ff453a; }
.pipa-spinner { color: #fff; }
.pipa-controls-pill { min-height: 48px; padding: 0 4px 0 2px; }
.pipa-mode-row { padding: 0 2px; }
.pipa-mode-icon { color: #fff; }
button.pipa-mode-toggle { min-height: 28px; padding: 0 10px 0 8px; border: none; box-shadow: none; border-radius: 999px; background-color: rgba(255,255,255,0.18); color: #fff; }
button.pipa-mode-toggle:hover { background-color: rgba(255,255,255,0.26); }
button.pipa-mode-toggle:checked { background-color: rgba(255,69,58,0.75); }
button.pipa-mode-toggle:disabled { opacity: 0.35; }
.pipa-mode-label { font-size: 12px; font-weight: 600; color: #fff; }
button.pipa-gallery-button { min-width: 48px; min-height: 48px; padding: 0; border: none; box-shadow: none; background-color: rgba(0,0,0,0.45); color: #fff; border-radius: 999px; }
button.pipa-gallery-button:hover { background-color: rgba(0,0,0,0.62); }
button.pipa-gallery-button:disabled { opacity: 0.35; }
.pipa-controls-button { min-width: 44px; min-height: 44px; padding: 0; border: none; box-shadow: none; background: transparent; color: #fff; border-radius: 999px; }
.pipa-controls-button:hover { background-color: rgba(255,255,255,0.14); }
.pipa-controls-button.open { background-color: rgba(255,255,255,0.22); }
button.pipa-switch-button { min-width: 48px; min-height: 48px; padding: 0; border: none; box-shadow: none; background-color: rgba(0,0,0,0.45); color: #fff; border-radius: 999px; }
button.pipa-switch-button:hover { background-color: rgba(0,0,0,0.62); }
button.pipa-switch-button.open { background-color: rgba(255,255,255,0.32); }
button.pipa-switch-button:disabled { opacity: 0.35; }
.pipa-dial-cluster { background-color: rgba(0,0,0,0.45); border-radius: 22px; padding: 6px; }
.pipa-dial-cluster.compact { border-radius: 16px; padding: 4px; }
button.pipa-shutter { min-width: 0; min-height: 0; padding: 0; margin: 0; border: none; box-shadow: none; background: transparent; outline: none; }
button.pipa-shutter:hover, button.pipa-shutter:active, button.pipa-shutter:checked { background: transparent; }
.pipa-panel { background-color: #1c1c1e; border: none; border-radius: 0; color: #fff; }
.pipa-panel-header { min-height: 56px; padding: 6px 16px 6px 16px; }
.pipa-panel-title { font-size: 17px; font-weight: 700; color: #fff; }
.pipa-close-button { min-width: 44px; min-height: 44px; padding: 0; border: none; box-shadow: none; background: transparent; color: #fff; border-radius: 999px; }
.pipa-close-button:hover { background-color: rgba(255,255,255,0.14); }
.pipa-panel-scroll { background: transparent; border: none; }
.pipa-card { background-color: rgba(255,255,255,0.055); border-radius: 14px; padding: 12px; }
.pipa-section-title { font-size: 13px; font-weight: 700; color: #fff; }
.pipa-row-label { font-size: 13px; font-weight: 500; color: #fff; }
.pipa-value { font-size: 12px; font-weight: 600; color: #fff; font-feature-settings: "tnum" 1; }
.pipa-helper { font-size: 11.5px; color: rgba(255,255,255,0.62); }
.pipa-summary { font-size: 11.5px; color: rgba(255,255,255,0.62); }
.pipa-panel-title { font-size: 17px; font-weight: 700; color: #fff; }
.pipa-text-button { min-height: 36px; padding: 4px 12px; border: none; box-shadow: none; background-color: rgba(255,255,255,0.08); color: #fff; font-weight: 600; font-size: 12px; border-radius: 10px; }
.pipa-text-button:hover { background-color: rgba(255,255,255,0.16); }
.pipa-text-button:disabled { background-color: rgba(255,255,255,0.03); color: rgba(255,255,255,0.30); }
.pipa-toast { background-color: rgba(0,0,0,0.66); border-radius: 17px; padding: 8px 16px; color: #fff; font-size: 12px; font-weight: 600; }
.pipa-error { background-color: rgba(0,0,0,0.80); border-radius: 16px; padding: 10px 16px; color: #fff; font-size: 13px; font-weight: 500; }
.pipa-error-label { color: #fff; font-size: 13px; font-weight: 500; }
.pipa-once-button { min-height: 44px; padding: 0 16px; border-radius: 999px; background-color: rgba(255,255,255,0.14); border: none; box-shadow: none; color: #fff; font-weight: 600; font-size: 13px; }
.pipa-once-button:hover { background-color: rgba(255,255,255,0.22); }
.pipa-once-button:disabled { background-color: rgba(255,255,255,0.06); color: rgba(255,255,255,0.34); }
.pipa-segment { min-width: 52px; min-height: 44px; padding: 0; border: none; box-shadow: none; font-weight: 600; font-size: 13px; background-color: rgba(255,255,255,0.06); color: #fff; border-radius: 10px; }
.pipa-segment:checked { background-color: rgba(255,255,255,0.22); color: #fff; }
.pipa-segment:disabled { color: rgba(255,255,255,0.34); }
.pipa-dropdown { min-height: 44px; }
.pipa-scale { min-height: 44px; }
.pipa-banner { border-radius: 17px; }
)CSS";

/* ------------------------------------------------------------------ */
/* Press-in scale shared by the animation and the drawing margin. */
constexpr double kDialPressScale = 1.12;

/* Custom rotary dial widget (GtkWidget subclass, accessible SLIDER)  */

class CameraApp;

struct PipaDialState {
	CameraApp *app = nullptr;
	GtkWidget *widget = nullptr;
	int kind = 0;
	bool compact = false;
	bool hover = false;

	/* pointer / touch / wheel state */
	bool pressed = false;
	bool dragging = false;
	double startNorm = 0.0;
	double startDist = 0.0;
	double pressX = 0.0;
	double pressY = 0.0;
	double scrollAccum = 0.0;
	GdkTexture *cachedTex = nullptr;
	std::string cachedKey;

	/* press scale + center-tap flash animation (tick-driven) */
	double animScale = 1.0;
	double animScaleFrom = 1.0;
	double animScaleTo = 1.0;
	gint64 animScaleStartUs = 0;
	double animFlash = 0.0;
	gint64 animFlashStartUs = 0;
	guint animTickId = 0;
};

} /* namespace */

struct _PipaDial {
	GtkWidget parent_instance;
	PipaDialState *state;
};

struct _PipaDialClass {
	GtkWidgetClass parent_class;
};

G_DECLARE_FINAL_TYPE(PipaDial, pipa_dial, PIPA, DIAL, GtkWidget)

namespace {

static void pipa_dial_measure(GtkWidget *widget, GtkOrientation orientation,
			      int for_size, int *minimum, int *natural,
			      int *minimum_baseline, int *natural_baseline);
static void pipa_dial_snapshot(GtkWidget *widget, GtkSnapshot *snapshot);
static void pipa_dial_finalize(GObject *object);

static void pipa_dial_class_init(PipaDialClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

	object_class->finalize = pipa_dial_finalize;
	widget_class->measure = pipa_dial_measure;
	widget_class->snapshot = pipa_dial_snapshot;
	gtk_widget_class_set_accessible_role(widget_class, GTK_ACCESSIBLE_ROLE_SLIDER);
}

static void pipa_dial_init(PipaDial *self)
{
	self->state = new PipaDialState();
	GtkWidget *widget = GTK_WIDGET(self);
	gtk_widget_set_focusable(widget, TRUE);
	gtk_widget_set_halign(widget, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(widget, GTK_ALIGN_CENTER);
	gtk_widget_set_cursor_from_name(widget, "pointer");
}

G_DEFINE_TYPE(PipaDial, pipa_dial, GTK_TYPE_WIDGET)

struct PipaPreviewState {
	CameraApp *app = nullptr;
};

} /* namespace */

struct _PipaPreview {
	GtkWidget parent_instance;
	PipaPreviewState *state;
};

struct _PipaPreviewClass {
	GtkWidgetClass parent_class;
};

G_DECLARE_FINAL_TYPE(PipaPreview, pipa_preview, PIPA, PREVIEW, GtkWidget)

namespace {

static void pipa_preview_snapshot(GtkWidget *widget, GtkSnapshot *snapshot);
static void pipa_preview_finalize(GObject *object);

static void pipa_preview_class_init(PipaPreviewClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);
	object_class->finalize = pipa_preview_finalize;
	widget_class->snapshot = pipa_preview_snapshot;
}

static void pipa_preview_init(PipaPreview *self)
{
	self->state = new PipaPreviewState();
}

G_DEFINE_TYPE(PipaPreview, pipa_preview, GTK_TYPE_WIDGET)

struct PipaShutterState {
	CameraApp *app = nullptr;
	GdkTexture *cachedTex = nullptr;
	std::string cachedKey;
};

} /* namespace */

struct _PipaShutter {
	GtkWidget parent_instance;
	PipaShutterState *state;
};

struct _PipaShutterClass {
	GtkWidgetClass parent_class;
};

G_DECLARE_FINAL_TYPE(PipaShutter, pipa_shutter, PIPA, SHUTTER, GtkWidget)

namespace {

static void pipa_shutter_snapshot(GtkWidget *widget, GtkSnapshot *snapshot);
static void pipa_shutter_finalize(GObject *object);

static void pipa_shutter_class_init(PipaShutterClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);
	object_class->finalize = pipa_shutter_finalize;
	widget_class->snapshot = pipa_shutter_snapshot;
}

static void pipa_shutter_init(PipaShutter *self)
{
	self->state = new PipaShutterState();
}

G_DEFINE_TYPE(PipaShutter, pipa_shutter, GTK_TYPE_WIDGET)

} /* namespace */

struct _PipaRoundBox {
	GtkBox parent_instance;
	int radius;
};

struct _PipaRoundBoxClass {
	GtkBoxClass parent_class;
};

G_DECLARE_FINAL_TYPE(PipaRoundBox, pipa_round_box, PIPA, ROUND_BOX, GtkBox)

static void pipa_round_box_class_init(PipaRoundBoxClass *klass);
static void pipa_round_box_init(PipaRoundBox *self);

G_DEFINE_TYPE(PipaRoundBox, pipa_round_box, GTK_TYPE_BOX)

static void pipa_round_box_snapshot(GtkWidget *widget, GtkSnapshot *snapshot)
{
	PipaRoundBox *self = PIPA_ROUND_BOX(widget);
	const int w = gtk_widget_get_width(widget);
	const int h = gtk_widget_get_height(widget);
	const int radius = self->radius;
	if (radius > 0 && w > radius * 2 && h > radius * 2) {
		const graphene_rect_t rect =
			GRAPHENE_RECT_INIT(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h));
		GskRoundedRect rounded;
		gsk_rounded_rect_init_from_rect(&rounded, &rect, radius);
		gtk_snapshot_push_rounded_clip(snapshot, &rounded);
		GTK_WIDGET_CLASS(pipa_round_box_parent_class)->snapshot(widget, snapshot);
		gtk_snapshot_pop(snapshot);
		return;
	}
	GTK_WIDGET_CLASS(pipa_round_box_parent_class)->snapshot(widget, snapshot);
}

static void pipa_round_box_class_init(PipaRoundBoxClass *klass)
{
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);
	widget_class->snapshot = pipa_round_box_snapshot;
}

static void pipa_round_box_init(PipaRoundBox *self)
{
	self->radius = 0;
	gtk_orientable_set_orientation(GTK_ORIENTABLE(self), GTK_ORIENTATION_HORIZONTAL);
}

namespace {

/* ------------------------------------------------------------------ */
/* Wayland output transform watcher                                    */

class WlOutputWatcher;

struct WlOutputInfo {
	WlOutputWatcher *watcher = nullptr;
	uint32_t globalName = 0;
	uint32_t version = 0;
	wl_output *output = nullptr;
	std::string name;
	std::string pendingName;
	int transform = -1;
	int pendingTransform = -1;
	bool hasPendingTransform = false;
};

class WlOutputWatcher {
public:
	explicit WlOutputWatcher(CameraApp *app) : app_(app) {}
	~WlOutputWatcher();
	void start();

	static void onRegistryGlobal(void *data, wl_registry *registry, uint32_t name,
				     const char *interface, uint32_t version);
	static void onRegistryGlobalRemove(void *data, wl_registry *registry, uint32_t name);
	static void onOutputGeometry(void *data, wl_output *output, int32_t x, int32_t y,
				     int32_t physWidth, int32_t physHeight, int32_t subpixel,
				     const char *make, const char *model, int32_t transform);
	static void onOutputMode(void *data, wl_output *output, uint32_t flags,
				 int32_t width, int32_t height, int32_t refresh);
	static void onOutputDone(void *data, wl_output *output);
	static void onOutputScale(void *data, wl_output *output, int32_t factor);
	static void onOutputName(void *data, wl_output *output, const char *name);
	static void onOutputDescription(void *data, wl_output *output, const char *description);

private:
	void handleGlobal(wl_registry *registry, uint32_t name, const char *interface, uint32_t version);
	void handleGlobalRemove(uint32_t name);
	void handleGeometry(WlOutputInfo *info, int32_t transform);
	void handleName(WlOutputInfo *info, const char *name);
	void handleDone(WlOutputInfo *info);
	void emitIfChanged();
	void run();

	CameraApp *app_;
	std::map<uint32_t, std::unique_ptr<WlOutputInfo>> outputs_;
	std::string lastSelectedName_;
	int lastTransform_ = -2;
	std::thread thread_;
	std::atomic<bool> stop_{ false };
	wl_display *display_ = nullptr;
	wl_registry *registry_ = nullptr;
};

static const wl_registry_listener kRegistryListener = {
	WlOutputWatcher::onRegistryGlobal,
	WlOutputWatcher::onRegistryGlobalRemove,
};

static const wl_output_listener kOutputListener = {
	WlOutputWatcher::onOutputGeometry,
	WlOutputWatcher::onOutputMode,
	WlOutputWatcher::onOutputDone,
	WlOutputWatcher::onOutputScale,
	WlOutputWatcher::onOutputName,
	WlOutputWatcher::onOutputDescription,
};

class CameraApp {
public:
	CameraApp() = default;
	~CameraApp();

	int run(int argc, char **argv);

	struct DialView {
		bool enabled = false;
		bool autoMode = false;
		double norm = 0.0;
		std::string badge;
		std::string value;
		std::string tooltip;
		double now = 0.0;
		double min = 0.0;
		double max = 1.0;
	};

	struct CaptureResult {
		bool ok = false;
		int srcW = 0;
		int srcH = 0;
		int outW = 0;
		int outH = 0;
	};

	struct DialCache {
		std::string badge;
		std::string value;
		std::string tooltip;
		bool enabled = false;
		bool autoMode = false;
		bool valid = false;
	};

	struct ShutterAnim {
		double cur = 4.0;
		double from = 4.0;
		double to = 4.0;
		gint64 startUs = 0;
		bool active = false;
	};

	/* libcamera state */
	CameraManager manager_;
	std::vector<std::shared_ptr<Camera>> cameras_;
	std::vector<bool> cameraFront_;
	std::shared_ptr<Camera> camera_;
	std::unique_ptr<CameraConfiguration> config_;
	std::unique_ptr<FrameBufferAllocator> allocator_;
	std::vector<std::unique_ptr<Request>> requests_;
	Stream *stream_ = nullptr;
	int frameWidth_ = 0;
	int frameHeight_ = 0;
	int frameStride_ = 0;
	bool acquired_ = false;
	bool streaming_ = false;
	bool hasFocus_ = false;
	bool hasExposure_ = false;
	bool hasFrameDuration_ = false;
	bool hasContrast_ = false;
	bool hasGamma_ = false;
	int selectedFpsIndex_ = kDefaultFps;
	std::mutex callbackMutex_;
	std::condition_variable callbackCv_;
	int callbacksInFlight_ = 0;
	bool acceptingCallbacks_ = false;
	bool fps120Blocked_[4] = { false, false, false, false };
	int fps120ProbePrev_ = kDefaultFps;
	uint64_t fps120ProbeSeq_ = 0;
	gint64 fps120ProbeStartUs_ = 0;
	bool fps120ProbeActive_ = false;

	struct BufferMap {
		FrameBuffer *buffer;
		void *data;
		size_t length;
		GdkTexture *dmabufTex;
	};
	std::vector<BufferMap> mappings_;

	/* Shared UI/camera state (mutex_) */
	mutable std::mutex mutex_;
	FrameData frameSlots_[3];
	Request *heldRequest_ = nullptr;
	const BufferMap *heldMap_ = nullptr;
	int activeSlot_ = 0;
	int displaySlot_ = 0;
	uint64_t displayedSequence_ = 0;
	FocusMode focusMode_ = FocusMode::Continuous;
	bool focusOncePending_ = false;
	gint64 focusOnceStartUs_ = 0;
	float manualLensPosition_ = 512.0f;
	bool autoExposure_ = true;
	int manualExposureTime_ = 10000;
	float manualAnalogueGain_ = 1.0f;
	float zoom_ = 1.0f;
	float contrast_ = 1.0f;
	float contrastDefault_ = 1.0f;
	float contrastMin_ = 0.0f;
	float contrastMax_ = 2.0f;
	float gamma_ = 2.2f;
	float gammaDefault_ = 2.2f;
	float gammaMin_ = 0.1f;
	float gammaMax_ = 10.0f;
	bool contrastInitialized_ = false;
	bool gammaInitialized_ = false;
	int exposureMinUs_ = 42;
	int exposureMaxUs_ = 343969;
	float gainMin_ = 1.0f;
	float gainMax_ = 15.5f;
	float lensMin_ = 0.0f;
	float lensMax_ = 1023.0f;
	bool frontCamera_ = false;
	int rotationSteps_ = 0;
	int selectedCamera_ = kDefaultCamera;
	int selectedResolution_ = kDefaultResolution;

	/* Wayland / orientation */
	int wlTransform_ = 0;
	int forcedWlTransform_ = -1;
	WlOutputWatcher wlWatcher_{ this };

	/* UI state (main thread) */
	UiMode uiMode_ = UiMode::Starting;
	bool panelOpen_ = false;
	bool shiftHeld_ = false;
	bool suppressUi_ = false;
	bool saving_ = false;
	bool destroyed_ = true;
	bool compact_ = false;
	bool portrait_ = false;
	int layoutW_ = 0;
	int layoutH_ = 0;
	double measuredFps_ = 0.0;
	bool measuredValid_ = false;
	DialCache dialCache_[3];

	/* GTK state */
	GtkApplication *app_ = nullptr;
	GtkWidget *window_ = nullptr;
	GtkWidget *windowHandle_ = nullptr;
	GtkWidget *roundBox_ = nullptr;
	GtkWidget *rootOverlay_ = nullptr;
	GtkWidget *viewfinder_ = nullptr;
	GtkWidget *scrimTop_ = nullptr;
	GtkWidget *scrimBottom_ = nullptr;
	GtkWidget *topBar_ = nullptr;
	GtkWidget *statusPill_ = nullptr;
	GtkWidget *statusDot_ = nullptr;
	GtkWidget *statusSpinner_ = nullptr;
	GtkWidget *statusLabel_ = nullptr;
	GtkWidget *controlsPill_ = nullptr;
	GtkWidget *controlsButton_ = nullptr;
	GtkWidget *flashButton_ = nullptr;
	GtkWidget *flashIcon_ = nullptr;
	GtkWidget *flashDrop_ = nullptr;
	FlashMode flashMode_ = FlashMode::Off;
	bool torchOn_ = false;
	GtkWidget *windowControls_ = nullptr;
	GtkWidget *modeRow_ = nullptr;
	GtkWidget *modeToggle_ = nullptr;
	GtkWidget *modeIcon_ = nullptr;
	GtkWidget *modeRecDot_ = nullptr;
	GtkWidget *modeLabel_ = nullptr;

	GtkWidget *bannerBox_ = nullptr;
	GtkWidget *bannerLabel_ = nullptr;
	GtkWidget *bannerRetry_ = nullptr;
	guint bannerTimeoutId_ = 0;

	GtkWidget *dockBox_ = nullptr;
	GtkWidget *galleryButton_ = nullptr;
	GtkWidget *galleryGap_ = nullptr;
	GtkWidget *dialCluster_ = nullptr;
	PipaDial *dialWidgets_[3] = { nullptr, nullptr, nullptr };
	PipaDialState *dialStates_[3] = { nullptr, nullptr, nullptr };
	GtkWidget *gapA_ = nullptr;
	GtkWidget *gapB_ = nullptr;
	GtkWidget *gapC_ = nullptr;
	GtkWidget *shutterButton_ = nullptr;
	GtkWidget *shutterArea_ = nullptr;
	GtkWidget *switchButton_ = nullptr;
	GtkWidget *balanceSpacer_ = nullptr;
	ShutterAnim shutterAnimGap_;
	ShutterAnim shutterAnimHover_;
	guint shutterTickId_ = 0;
	int shutterD_ = 84;
	bool videoMode_ = false;
	bool modeSync_ = false;
	std::atomic<bool> recording_{ false };
	bool recordingBusy_ = false;
	std::string lastSavedPath_;

	/* Video recorder */
	int recInputFd_ = -1;
	GPid recPid_ = -1;
	std::thread recThread_;
	std::mutex recMutex_;
	std::condition_variable recCv_;
	std::deque<std::vector<uint8_t>> recQueue_;
	std::atomic<bool> recThreadRunning_{ false };
	std::atomic<bool> recWriteFailed_{ false };
	std::atomic<uint64_t> recFramesWritten_{ 0 };
	uint64_t recGen_ = 0;
	int recInFlightCallbacks_ = 0;
	std::condition_variable recCallbackCv_;
	std::string recPath_;
	int recWidth_ = 0;
	int recHeight_ = 0;
	int recEveryN_ = 1;
	int recFrameCounter_ = 0;
	int recFps_ = 30;
	int recRotSteps_ = 0;
	gint64 recStartUs_ = 0;
	int testRecordMs_ = 0;
	guint testRecordStartId_ = 0;
	guint testRecordStopId_ = 0;

	GtkWidget *panelRevealer_ = nullptr;
	GtkWidget *panelScroll_ = nullptr;
	GtkWidget *panelBox_ = nullptr;
	GtkWidget *panelCloseButton_ = nullptr;

	GtkWidget *cameraDrop_ = nullptr;
	GtkWidget *resolutionDrop_ = nullptr;
	GtkWidget *fpsButtons_[3] = { nullptr, nullptr, nullptr };
	GtkWidget *fillButton_ = nullptr;
	GtkWidget *fitButton_ = nullptr;
	GtkWidget *dockRightButton_ = nullptr;
	GtkWidget *dockLeftButton_ = nullptr;
	bool dockRight_ = true;
	bool dockSync_ = false;
	bool fitPreview_ = false;
	bool fillSync_ = false;
	std::string cameraReq_ = "back";

	GtkWidget *zoomScale_ = nullptr;
	GtkWidget *zoomValueLabel_ = nullptr;
	GtkWidget *zoomSummaryLabel_ = nullptr;
	GtkWidget *resetZoomButton_ = nullptr;

	GtkWidget *afSwitch_ = nullptr;
	GtkWidget *focusOnceButton_ = nullptr;
	GtkWidget *lensScale_ = nullptr;
	GtkWidget *lensValueLabel_ = nullptr;
	GtkWidget *lensHelperLabel_ = nullptr;
	GtkWidget *focusSummaryLabel_ = nullptr;
	GtkWidget *focusHelperLabel_ = nullptr;

	GtkWidget *autoExposureSwitch_ = nullptr;
	GtkWidget *exposureScale_ = nullptr;
	GtkWidget *exposureValueLabel_ = nullptr;
	GtkWidget *exposureHelperLabel_ = nullptr;
	GtkWidget *exposureRangeLabel_ = nullptr;
	GtkWidget *gainScale_ = nullptr;
	GtkWidget *gainValueLabel_ = nullptr;
	GtkWidget *exposureSummaryLabel_ = nullptr;

	GtkWidget *imageCard_ = nullptr;
	GtkWidget *contrastBlock_ = nullptr;
	GtkWidget *contrastScale_ = nullptr;
	GtkWidget *contrastValueLabel_ = nullptr;
	GtkWidget *gammaBlock_ = nullptr;
	GtkWidget *gammaScale_ = nullptr;
	GtkWidget *gammaValueLabel_ = nullptr;
	GtkWidget *resetImageButton_ = nullptr;

	std::string lastCapsKey_;
	gint64 lastMetaUiUs_ = 0;
	gint64 panelScrollQuietUntilUs_ = 0;
	double pinchStartZoom_ = 1.0;
	uint64_t viewfinderDraws_ = 0;
	bool perfScrollRequested_ = false;
	int perfScrollMode_ = 2;
	bool perfScrollActive_ = false;
	guint perfScrollStartId_ = 0;
	guint perfScrollTimerId_ = 0;
	gint64 perfScrollStartUs_ = 0;
	uint64_t perfScrollStartDraws_ = 0;
	double perfScrollValue_ = 0.0;
	int perfScrollDir_ = 1;
	gint64 fpsLastTime_ = 0;
	uint64_t fpsLastSequence_ = 0;
	guint timerId_ = 0;

	/* Smoke state */
	bool smokeTest_ = false;
	bool smokeOk_ = false;
	int smokeStep_ = 0;
	guint smokeTimerId_ = 0;
	uint64_t smokeStartSeq_ = 0;
	gint64 smokeStartTime_ = 0;
	CaptureResult lastCapture_;
	int lastCaptureRotationSteps_ = 0;

	/* Snapshot / test-shot helpers */
	std::string snapshotDir_;
	std::string snapshotState_;
	bool snapshotActive_ = false;
	bool cssLoaded_ = false;
	GdkPaintable *snapshotPaintable_ = nullptr;
	int snapshotReqW_ = 0;
	int snapshotReqH_ = 0;
	int snapshotPolls_ = 0;
	guint snapshotPollId_ = 0;
	guint snapshotTimerId_ = 0;
	std::string testShotDir_;
	std::string testCameraReq_ = "back";
	int testResIndex_ = kDefaultResolution;
	float testZoom_ = 1.0f;
	bool testShotActive_ = false;
	guint testShotTimerId_ = 0;

	/* env / setup */
	void parseEnv();
	void loadCss();

	/* camera pipeline */
	static bool cameraIsFront(const std::shared_ptr<Camera> &cam);
	static std::string cameraFullName(const std::shared_ptr<Camera> &cam);
	static std::string cameraShortName(const std::shared_ptr<Camera> &cam);
	static std::string afStateName(int state);
	bool hasControl(const ControlId &id) const;
	void applyControls(Request *req);
	void onRequestComplete(Request *req);
	bool startStream();
	void stopStream(bool releaseCamera);
	void beginStart(UiMode mode);
	void selectCamera(int index);
	void selectResolution(int index);
	void setFpsIndex(int index);
	void retryLastAction();

	/* shared-state helpers (Locked = mutex_ held) */
	float effectiveLensLocked() const;
	void seedFocusLocked();
	void seedExposureLocked();
	void clampManualLocked();
	DialView dialViewLocked(DialKind kind) const;
	DialView dialView(DialKind kind) const;
	void dialEnsureManualLocked(DialKind kind);
	void dialSetNormalizedLocked(DialKind kind, double norm);
	double dialDragStartNorm(DialKind kind);
	void dialEnsureManual(DialKind kind);
	void dialSetNormalized(DialKind kind, double norm, bool announce);
	void dialScroll(DialKind kind, double dy);
	void dialStepBy(DialKind kind, double deltaNorm, bool announce);
	void dialCenterTap(DialKind kind);
	bool handleDialKey(DialKind kind, guint keyval, GdkModifierType state);
	void onDialChanged(DialKind kind, bool announce);
	void updateFocusOnceLocked();

	/* panel handlers */
	void setZoom(float z);
	void userToggleAutofocus(bool on);
	void userFocusOnce();
	void userToggleAutoExposure(bool on);
	void userLensSlider(double v);
	void userExposureSlider(double norm);
	void userGainSlider(double g);
	void userContrastSlider(double v);
	void userGammaSlider(double v);
	void resetImage();
	void resetZoom();

	/* capture */
	CaptureResult capturePhoto(const std::string &overridePath = std::string());
	std::string picturesCameraDir() const;
	void startVideoRecording();
	void stopVideoRecording(bool announce);
	void recordingWriterLoop();
	void setVideoMode(bool on);
	void syncModeButtons();
	void openGallery();
	static gboolean onTestRecordStart(gpointer data);
	static gboolean onTestRecordStop(gpointer data);
	void startTestRecordIfRequested();

	/* orientation */
	void onWlTransformFromThread(int transform);
	static gboolean onWlTransformIdle(gpointer data);
	void applyWlTransform(int transform);

	/* layout + UI refresh */
	void applyLayout(int W, int H);
	void setPanelOpen(bool open, bool viaKeyboard);
	void togglePanel(bool viaKeyboard);
	void updateControlSensitivity();
	void refreshStatusPill();
	void refreshUiFromState(bool fromTimer = false);
	void updateDialWidget(DialKind kind, const DialView &view);
	void setUiMode(UiMode mode);
	void queueDialDraws();
	bool animationsEnabled() const;
	void showBanner(const std::string &text, bool error, bool retry);
	void showToast(const std::string &text);
	void showError(const std::string &text, bool retry);
	void hideBanner();
	void announce(const std::string &text);

	/* shutter drawing */
	void startShutterAnim(ShutterAnim &anim, double target);
	void onShutterStateChanged();
	static gboolean onShutterTick(GtkWidget *widget, GdkFrameClock *clock, gpointer data);
	static void drawShutter(GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer data);
	void drawDialCairo(PipaDialState *st, cairo_t *cr, int W, int H);
	void snapshotPreview(GtkSnapshot *snapshot, int width, int height);
	void queueViewfinderDraw();
	void toggleZoomDoubleTap();
	void snapshotShutter(GtkWidget *widget, PipaShutterState *st,
			     GtkSnapshot *snapshot, int width, int height);
	static gboolean onPreviewTick(GtkWidget *widget, GdkFrameClock *clock, gpointer data);
	static gboolean onRecorderErrorIdle(gpointer data);

	/* GTK construction */
	GtkWidget *makeIconButton(const char *icon, const char *fallback, int iconSize,
				  const char *cssClass, const char *tooltip,
				  const char *accessibleLabel);
	GtkWidget *makeCard(const char *title, GtkWidget **summaryOut, GtkWidget *action = nullptr);
	GtkWidget *makeSliderBlock(const char *label, double min, double max, double step,
				   int digits, const char *initialValue,
				   GtkWidget **scaleOut, GtkWidget **valueOut,
				   GtkWidget **helperOut);
	void createDial(DialKind kind);
	void createPanel();
	void createWindow(GtkApplication *app);

	/* callbacks + timers */
	static void onActivate(GtkApplication *app, gpointer data);
	static void onWindowDestroy(GtkWidget *widget, gpointer data);
	static gboolean onTimer(gpointer data);
	static gboolean onBannerTimeout(gpointer data);
	void updateUi();
	static gboolean onKeyPressed(GtkEventControllerKey *ctrl, guint keyval,
				     guint keycode, GdkModifierType state, gpointer data);
	static gboolean onKeyReleased(GtkEventControllerKey *ctrl, guint keyval,
				      guint keycode, GdkModifierType state, gpointer data);
	static void onControlsClicked(GtkButton *button, gpointer data);
	static void onFlashClicked(GtkButton *button, gpointer data);
	void setTorch(bool on);
	void cycleFlashMode();
	void setFlashMode(FlashMode mode, bool announce);
	void updateFlashUi();
	bool stillFlashDark(const FrameData &frame) const;
	void triggerStillFlash(const FrameData &frame);
	static void drawFlashBolt(GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer data);
	static void onFlashModeDropChanged(GObject *obj, GParamSpec *pspec, gpointer data);
	static gboolean onPanelScrollCapture(GtkEventControllerScroll *ctrl, double dx, double dy, gpointer data);
	void updateWindowCorners();
	static void onMaximizedChanged(GObject *obj, GParamSpec *pspec, gpointer data);
	static void onPanelCloseClicked(GtkButton *button, gpointer data);
	static void onPanelScrollChanged(GtkAdjustment *adjustment, gpointer data);
	static void onCameraChanged(GObject *obj, GParamSpec *pspec, gpointer data);
	static void onResolutionChanged(GObject *obj, GParamSpec *pspec, gpointer data);
	static void onFpsButtonToggled(GtkToggleButton *button, gpointer data);
	static void onFillModeToggled(GtkToggleButton *button, gpointer data);
	static void onDockSideToggled(GtkToggleButton *button, gpointer data);
	void setFitPreview(bool fit);
	static void onZoomScaleChanged(GtkRange *range, gpointer data);
	static void onResetZoomClicked(GtkButton *button, gpointer data);
	static void onViewfinderZoomBegin(GtkGestureZoom *gesture, GdkEventSequence *sequence, gpointer data);
	static void onViewfinderZoomChanged(GtkGestureZoom *gesture, double scale, gpointer data);
	static void onViewfinderDoubleTap(GtkGestureClick *gesture, int n_press, double x, double y, gpointer data);
	static void onAfSwitchChanged(GObject *obj, GParamSpec *pspec, gpointer data);
	static void onFocusOnceClicked(GtkButton *button, gpointer data);
	static void onLensScaleChanged(GtkRange *range, gpointer data);
	static void onAutoExposureSwitchChanged(GObject *obj, GParamSpec *pspec, gpointer data);
	static void onExposureScaleChanged(GtkRange *range, gpointer data);
	static void onGainScaleChanged(GtkRange *range, gpointer data);
	static void onContrastScaleChanged(GtkRange *range, gpointer data);
	static void onGammaScaleChanged(GtkRange *range, gpointer data);
	static void onResetImageClicked(GtkButton *button, gpointer data);
	static void onShutterClicked(GtkButton *button, gpointer data);
	static void onSwitchCameraClicked(GtkButton *button, gpointer data);
	static void onModeToggleToggled(GtkToggleButton *button, gpointer data);
	static void drawModeRecDot(GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer data);
	static void onGalleryClicked(GtkButton *button, gpointer data);
	static void onBannerRetryClicked(GtkButton *button, gpointer data);
	static void onWindowStateFlagsChanged(GtkWidget *widget, GtkStateFlags oldFlags, gpointer data);
	static void onShutterFocusNotify(GObject *obj, GParamSpec *pspec, gpointer data);
	static void onFullscreenedChanged(GObject *obj, GParamSpec *pspec, gpointer data);

	/* smoke */
	static gboolean onSmokeTimeout(gpointer data);
	void scheduleSmokeStep(guint delayMs);
	void runSmokeStep();

	/* snapshot / test shot / perf */
	void startPerfScrollIfRequested();
	static gboolean onPerfScrollStart(gpointer data);
	static gboolean onPerfScrollTick(gpointer data);
	void startSnapshotHookIfRequested();
	static gboolean onSnapshotPoll(gpointer data);
	static gboolean onSnapshotStep1(gpointer data);
	static gboolean onSnapshotStep2(gpointer data);
	void renderSnapshot(const char *stateName);
	void startTestShotIfRequested();
	static gboolean onTestShotTimeout(gpointer data);
	static gboolean onTestShotExit(gpointer data);
};

CameraApp::~CameraApp() = default;

void CameraApp::parseEnv()
{
	smokeTest_ = g_getenv("PIPA_CAMERA_SMOKE") != nullptr;

	const char *force = g_getenv("PIPA_CAMERA_FORCE_WL_TRANSFORM");
	if (force && *force) {
		char *end = nullptr;
		long value = strtol(force, &end, 10);
		if (end && *end == '\0' && value >= 0 && value <= 3) {
			forcedWlTransform_ = static_cast<int>(value);
			wlTransform_ = forcedWlTransform_;
		} else {
			g_printerr("pipa-camera-app: ignoring invalid PIPA_CAMERA_FORCE_WL_TRANSFORM=%s\n", force);
		}
	}

	const char *snapDir = g_getenv("PIPA_CAMERA_UI_SNAPSHOT_DIR");
	if (snapDir && *snapDir && (!smokeTest_ || g_getenv("PIPA_CAMERA_UI_SNAPSHOT_FORCE"))) {
		snapshotDir_ = snapDir;
		const char *size = g_getenv("PIPA_CAMERA_UI_SNAPSHOT_SIZE");
		if (size && *size) {
			int w = 0;
			int h = 0;
			if (sscanf(size, "%dx%d", &w, &h) == 2 && w >= 160 && h >= 160 &&
			    w <= 8192 && h <= 8192) {
				snapshotReqW_ = w;
				snapshotReqH_ = h;
			} else {
				g_printerr("pipa-camera-app: ignoring invalid PIPA_CAMERA_UI_SNAPSHOT_SIZE=%s\n", size);
			}
		}
	}

	const char *perfEnv = g_getenv("PIPA_CAMERA_PERF_SCROLL");
	if (perfEnv) {
		perfScrollRequested_ = true;
		if (g_strcmp0(perfEnv, "closed") == 0)
			perfScrollMode_ = 0;
		else if (g_strcmp0(perfEnv, "open") == 0)
			perfScrollMode_ = 1;
		else
			perfScrollMode_ = 2;
	}
	const char *camReq = g_getenv("PIPA_CAMERA_CAMERA");
	if (camReq && (g_strcmp0(camReq, "front") == 0 || g_strcmp0(camReq, "back") == 0))
		cameraReq_ = camReq;

	const char *testRec = g_getenv("PIPA_CAMERA_TEST_RECORD_MS");
	if (testRec && *testRec) {
		const int ms = atoi(testRec);
		if (ms >= 250 && ms <= 30000)
			testRecordMs_ = ms;
	}

	const char *shotDir = g_getenv("PIPA_CAMERA_TEST_SHOT_DIR");
	if (shotDir && *shotDir) {
		testShotDir_ = shotDir;
		testShotActive_ = true;
		const char *cam = g_getenv("PIPA_CAMERA_TEST_CAMERA");
		if (cam && (g_strcmp0(cam, "front") == 0 || g_strcmp0(cam, "back") == 0))
			testCameraReq_ = cam;
		const char *res = g_getenv("PIPA_CAMERA_TEST_RES");
		if (res && *res) {
			for (size_t i = 0; i < G_N_ELEMENTS(kResolutions); i++) {
				if (g_strcmp0(res, kResolutions[i].shortLabel) == 0 ||
				    g_strcmp0(res, std::to_string(kResolutions[i].height).c_str()) == 0) {
					testResIndex_ = static_cast<int>(i);
					break;
				}
			}
		}
		const char *zoom = g_getenv("PIPA_CAMERA_TEST_ZOOM");
		if (zoom && *zoom) {
			char *end = nullptr;
			double z = g_ascii_strtod(zoom, &end);
			if (end && end != zoom)
				testZoom_ = quantizeZoom(static_cast<float>(z));
		}
	}
}

void CameraApp::loadCss()
{
	GtkCssProvider *provider = gtk_css_provider_new();
	gtk_css_provider_load_from_string(provider, kCss);
	gtk_style_context_add_provider_for_display(gdk_display_get_default(),
						   GTK_STYLE_PROVIDER(provider),
						   GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
	g_object_unref(provider);
}

int CameraApp::run(int argc, char **argv)
{
	signal(SIGPIPE, SIG_IGN);
	parseEnv();

	app_ = gtk_application_new("org.pipa.CameraApp", G_APPLICATION_DEFAULT_FLAGS);
	g_signal_connect(app_, "activate", G_CALLBACK(onActivate), this);

	if (forcedWlTransform_ < 0)
		wlWatcher_.start();

	int status = g_application_run(G_APPLICATION(app_), argc, argv);
	g_object_unref(app_);
	app_ = nullptr;
	if ((smokeTest_ || testRecordMs_ > 0) && status == 0)
		return smokeOk_ ? 0 : 2;
	return status;
}

/* ---------- camera helpers ---------- */

bool CameraApp::cameraIsFront(const std::shared_ptr<Camera> &cam)
{
	const auto location = cam->properties().get(properties::Location);
	if (location)
		return *location == properties::LocationFront;
	return cam->id().find("camera@20") != std::string::npos;
}

std::string CameraApp::cameraFullName(const std::shared_ptr<Camera> &cam)
{
	if (cam->id().find("camera@10") != std::string::npos)
		return "Back camera (OV13B10)";
	if (cam->id().find("camera@20") != std::string::npos)
		return "Front camera (HI846)";
	return cam->id();
}

std::string CameraApp::cameraShortName(const std::shared_ptr<Camera> &cam)
{
	if (cameraIsFront(cam))
		return "Front camera";
	if (cam->id().find("camera@10") != std::string::npos)
		return "Back camera";
	return cameraFullName(cam);
}

std::string CameraApp::afStateName(int state)
{
	switch (state) {
	case 0:
		return "Idle";
	case 1:
		return "Scanning";
	case 2:
		return "Focused";
	case 3:
		return "Failed";
	default:
		return "-";
	}
}

bool CameraApp::hasControl(const ControlId &id) const
{
	return camera_ && camera_->controls().count(id.id()) > 0;
}

void CameraApp::applyControls(Request *req)
{
	req->controls().clear();

	FocusMode focusMode;
	float lensPosition;
	bool autoExposure;
	int exposureTime;
	float analogueGain;
	float contrast;
	float gamma;
	int fps;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		focusMode = focusMode_;
		lensPosition = manualLensPosition_;
		autoExposure = autoExposure_;
		exposureTime = manualExposureTime_;
		analogueGain = manualAnalogueGain_;
		contrast = contrast_;
		gamma = gamma_;
		fps = kFpsOptions[selectedFpsIndex_];
		if (focusMode_ == FocusMode::TriggerPending)
			focusMode_ = FocusMode::Triggered;
	}
	if (hasFrameDuration_ && fps > 0) {
		std::array<int64_t, 2> limits{ 1000000 / fps, 1000000 / fps };
		req->controls().set(controls::FrameDurationLimits,
				    std::span<const int64_t, 2>(limits));
	}

	if (hasFocus_) {
		switch (focusMode) {
		case FocusMode::Continuous:
			req->controls().set(controls::AfMode, controls::AfModeContinuous);
			req->controls().set(controls::AfPause, controls::AfPauseResume);
			break;
		case FocusMode::Manual:
			req->controls().set(controls::AfMode, controls::AfModeManual);
			req->controls().set(controls::LensPosition, lensPosition);
			break;
		case FocusMode::TriggerPending:
			req->controls().set(controls::AfMode, controls::AfModeAuto);
			req->controls().set(controls::AfTrigger, controls::AfTriggerStart);
			break;
		case FocusMode::Triggered:
			break;
		}
	}

	if (hasContrast_)
		req->controls().set(controls::Contrast, contrast);
	if (hasGamma_)
		req->controls().set(controls::Gamma, gamma);

	if (!hasExposure_)
		return;
	if (autoExposure) {
		req->controls().set(controls::ExposureTimeMode, controls::ExposureTimeModeAuto);
		req->controls().set(controls::AnalogueGainMode, controls::AnalogueGainModeAuto);
		return;
	}
	req->controls().set(controls::ExposureTimeMode, controls::ExposureTimeModeManual);
	req->controls().set(controls::AnalogueGainMode, controls::AnalogueGainModeManual);
	req->controls().set(controls::ExposureTime, exposureTime);
	req->controls().set(controls::AnalogueGain, analogueGain);
}

void CameraApp::onRequestComplete(Request *req)
{
	{
		std::lock_guard<std::mutex> lock(callbackMutex_);
		if (!acceptingCallbacks_)
			return;
		callbacksInFlight_++;
	}

	struct InFlightGuard {
		CameraApp *self;
		~InFlightGuard()
		{
			std::lock_guard<std::mutex> lock(self->callbackMutex_);
			self->callbacksInFlight_--;
			self->callbackCv_.notify_all();
		}
	} guard{ this };

	const BufferMap *map = nullptr;
	if (req->status() == Request::RequestComplete) {
		FrameBuffer *fb = req->findBuffer(stream_);
		for (const BufferMap &candidate : mappings_) {
			if (candidate.buffer == fb) {
				map = &candidate;
				break;
			}
		}
		if (map && frameWidth_ > 0 && frameHeight_ > 0) {
			int writeSlot = -1;
			{
				std::lock_guard<std::mutex> lock(mutex_);
				for (int slot = 0; slot < 3; slot++) {
					if (slot != activeSlot_ && slot != displaySlot_) {
						writeSlot = slot;
						break;
					}
				}
			}
			if (writeSlot < 0)
				writeSlot = (activeSlot_ + 1) % 3;
			FrameData &next = frameSlots_[writeSlot];
			next.width = frameWidth_;
			next.height = frameHeight_;
			next.stride = frameStride_;
			next.mappedPtr = map->data;
			next.dmabufTex = map->dmabufTex;
			next.afState = -1;
			next.focusFom = -1;
			next.lensPosition = 0.0f;
			next.exposureTime = 0;
			next.analogueGain = 0.0f;
			next.contrast = -1.0f;
			next.gamma = -1.0f;

			/* Only copy into CPU pixels when DMABUF texture is unavailable;
			 * otherwise hold the Request buffer until a newer frame arrives. */
			if (!map->dmabufTex) {
				const size_t needed = static_cast<size_t>(frameWidth_) * frameHeight_ * 4;
				if (next.pixels.size() != needed)
					next.pixels.resize(needed);
				const uint8_t *src = static_cast<const uint8_t *>(map->data);
				for (int y = 0; y < frameHeight_; y++) {
					memcpy(next.pixels.data() + static_cast<size_t>(y) * frameWidth_ * 4,
					       src + static_cast<size_t>(y) * frameStride_,
					       static_cast<size_t>(frameWidth_) * 4);
				}
			}

			const ControlList &meta = req->metadata();
			if (auto value = meta.get(controls::AfState))
				next.afState = *value;
			if (auto value = meta.get(controls::FocusFoM))
				next.focusFom = *value;
			if (auto value = meta.get(controls::LensPosition))
				next.lensPosition = *value;
			if (auto value = meta.get(controls::ExposureTime))
				next.exposureTime = *value;
			if (auto value = meta.get(controls::AnalogueGain))
				next.analogueGain = *value;
			if (auto value = meta.get(controls::Contrast))
				next.contrast = *value;
			if (auto value = meta.get(controls::Gamma))
				next.gamma = *value;

			std::lock_guard<std::mutex> lock(mutex_);
			next.sequence = frameSlots_[activeSlot_].sequence + 1;
			activeSlot_ = writeSlot;
		}
		if (map && frameWidth_ > 0 && frameHeight_ > 0 &&
		    recording_.load(std::memory_order_acquire) &&
		    recThreadRunning_.load(std::memory_order_acquire)) {
			uint64_t copyGen = 0;
			bool take = false;
			{
				std::lock_guard<std::mutex> lock(recMutex_);
				if (recThreadRunning_.load(std::memory_order_relaxed)) {
					recInFlightCallbacks_++;
					copyGen = recGen_;
					take = recQueue_.size() < 3 &&
					       (recFrameCounter_ % std::max(1, recEveryN_)) == 0;
					recFrameCounter_++;
				}
			}
			if (copyGen != 0) {
				if (take) {
					std::vector<uint8_t> frame(static_cast<size_t>(frameWidth_) *
								   frameHeight_ * 4);
					const uint8_t *src = static_cast<const uint8_t *>(map->data);
					for (int y = 0; y < frameHeight_; y++)
						memcpy(frame.data() + static_cast<size_t>(y) * frameWidth_ * 4,
						       src + static_cast<size_t>(y) * frameStride_,
						       static_cast<size_t>(frameWidth_) * 4);
					std::lock_guard<std::mutex> lock(recMutex_);
					if (recThreadRunning_.load() && recGen_ == copyGen &&
					    recQueue_.size() < 3) {
						recQueue_.push_back(std::move(frame));
						recCv_.notify_one();
					}
				}
				std::lock_guard<std::mutex> lock(recMutex_);
				recInFlightCallbacks_--;
				recCallbackCv_.notify_all();
			}
		}
	}

	Request *toQueue = req;
	if (req->status() == Request::RequestComplete && map && map->dmabufTex &&
	    requests_.size() >= 3) {
		std::lock_guard<std::mutex> lock(mutex_);
		toQueue = heldRequest_;
		heldRequest_ = req;
		heldMap_ = map;
	}
	if (!toQueue)
		return;
	{
		std::lock_guard<std::mutex> lock(callbackMutex_);
		if (!acceptingCallbacks_)
			return;
	}
	toQueue->reuse(Request::ReuseBuffers);
	applyControls(toQueue);
	std::lock_guard<std::mutex> lock(callbackMutex_);
	if (!acceptingCallbacks_)
		return;
	if (camera_->queueRequest(toQueue) < 0)
		g_printerr("pipa-camera-app: queueRequest failed\n");
}
bool CameraApp::startStream()
{
	stopStream(false);
	if (!camera_) {
		setUiMode(UiMode::Error);
		return false;
	}
	if (!acquired_) {
		if (camera_->acquire() < 0) {
			setUiMode(UiMode::Error);
			return false;
		}
		acquired_ = true;
	}

	config_ = camera_->generateConfiguration({ StreamRole::Viewfinder });
	if (!config_ || config_->empty()) {
		setUiMode(UiMode::Error);
		return false;
	}

	StreamConfiguration &cfg = config_->at(0);
	const Resolution &res = kResolutions[selectedResolution_];
	cfg.size = { res.width, res.height };
	cfg.pixelFormat = formats::XRGB8888;
	if (config_->validate() == CameraConfiguration::Invalid) {
		setUiMode(UiMode::Error);
		return false;
	}
	if (cfg.pixelFormat != formats::XRGB8888) {
		setUiMode(UiMode::Error);
		return false;
	}
	if (camera_->configure(config_.get()) < 0) {
		setUiMode(UiMode::Error);
		return false;
	}

	hasFocus_ = hasControl(controls::AfMode);
	hasExposure_ = hasControl(controls::ExposureTime) &&
		       hasControl(controls::ExposureTimeMode) &&
		       hasControl(controls::AnalogueGainMode);
	hasFrameDuration_ = hasControl(controls::FrameDurationLimits);
	hasContrast_ = hasControl(controls::Contrast);
	hasGamma_ = hasControl(controls::Gamma);

	const ControlInfoMap &infos = camera_->controls();
	auto readFloatRange = [&](const ControlId &id, float &mn, float &mx, float &def,
				  bool &hasDef) {
		hasDef = false;
		if (infos.count(id.id()) == 0)
			return;
		const ControlInfo &info = infos.at(id.id());
		if (!info.min().isNone())
			mn = info.min().get<float>();
		if (!info.max().isNone())
			mx = info.max().get<float>();
		if (!info.def().isNone()) {
			def = info.def().get<float>();
			hasDef = true;
		}
	};
	{
		std::lock_guard<std::mutex> lock(mutex_);
		bool hasDef = false;
		if (hasContrast_) {
			readFloatRange(controls::Contrast, contrastMin_, contrastMax_, contrastDefault_, hasDef);
			if (!hasDef)
				contrastDefault_ = 1.0f;
			if (!contrastInitialized_) {
				contrast_ = contrastDefault_;
				contrastInitialized_ = true;
			}
		}
		hasDef = false;
		if (hasGamma_) {
			readFloatRange(controls::Gamma, gammaMin_, gammaMax_, gammaDefault_, hasDef);
			if (!hasDef)
				gammaDefault_ = 2.2f;
			if (!gammaInitialized_) {
				gamma_ = gammaDefault_;
				gammaInitialized_ = true;
			}
		}
		if (hasExposure_) {
			if (infos.count(controls::ExposureTime.id()) > 0) {
				const ControlInfo &info = infos.at(controls::ExposureTime.id());
				int mn = (!info.min().isNone()) ? info.min().get<int32_t>() : 42;
				int mx = (!info.max().isNone()) ? info.max().get<int32_t>() : 343969;
				if (mx > mn && mn > 0) {
					exposureMinUs_ = mn;
					exposureMaxUs_ = mx;
				}
			}
			if (infos.count(controls::AnalogueGain.id()) > 0) {
				const ControlInfo &info = infos.at(controls::AnalogueGain.id());
				float mn = 1.0f;
				float mx = 15.5f;
				float def = 1.0f;
				bool defSet = false;
				if (!info.min().isNone())
					mn = info.min().get<float>();
				if (!info.max().isNone())
					mx = info.max().get<float>();
				(void)def;
				(void)defSet;
				if (mx > mn && mn > 0.0f) {
					gainMin_ = mn;
					gainMax_ = mx;
				}
			}
		}
		if (hasFocus_ && infos.count(controls::LensPosition.id()) > 0) {
			const ControlInfo &info = infos.at(controls::LensPosition.id());
			if (!info.min().isNone() && !info.max().isNone()) {
				float mn = info.min().get<float>();
				float mx = info.max().get<float>();
				if (mx > mn) {
					lensMin_ = mn;
					lensMax_ = mx;
				}
			}
		}

		frontCamera_ = cameraIsFront(camera_);
		rotationSteps_ = rotationStepsForWl(wlTransform_, frontCamera_);
		clampManualLocked();
	}

	stream_ = cfg.stream();
	frameWidth_ = cfg.size.width;
	frameHeight_ = cfg.size.height;
	frameStride_ = cfg.stride;
	allocator_ = std::make_unique<FrameBufferAllocator>(camera_);
	if (allocator_->allocate(stream_) < 0) {
		setUiMode(UiMode::Error);
		return false;
	}

	mappings_.clear();
	GdkDisplay *display = gdk_display_get_default();
	for (const auto &buffer : allocator_->buffers(stream_)) {
		const auto &plane = buffer->planes()[0];
		void *data = mmap(nullptr, plane.length, PROT_READ, MAP_SHARED, plane.fd.get(), 0);
		if (data == MAP_FAILED) {
			stopStream(false);
			setUiMode(UiMode::Error);
			return false;
		}
		GdkTexture *dtex = nullptr;
		if (display && plane.fd.get() >= 0) {
			GdkDmabufTextureBuilder *builder = gdk_dmabuf_texture_builder_new();
			gdk_dmabuf_texture_builder_set_display(builder, display);
			gdk_dmabuf_texture_builder_set_width(builder, frameWidth_);
			gdk_dmabuf_texture_builder_set_height(builder, frameHeight_);
			gdk_dmabuf_texture_builder_set_fourcc(builder, ((static_cast<guint32>('X')) | (static_cast<guint32>('R') << 8) | (static_cast<guint32>('2') << 16) | (static_cast<guint32>('4') << 24)));
			gdk_dmabuf_texture_builder_set_modifier(builder, 0);
			gdk_dmabuf_texture_builder_set_premultiplied(builder, TRUE);
			gdk_dmabuf_texture_builder_set_n_planes(builder, 1);
			gdk_dmabuf_texture_builder_set_fd(builder, 0, plane.fd.get());
			gdk_dmabuf_texture_builder_set_stride(builder, 0, frameStride_);
			gdk_dmabuf_texture_builder_set_offset(builder, 0, plane.offset);
			GError *derr = nullptr;
			dtex = gdk_dmabuf_texture_builder_build(builder, nullptr, nullptr, &derr);
			g_object_unref(builder);
			g_clear_error(&derr);
		}
		mappings_.push_back({ buffer.get(), data, plane.length, dtex });
	}

	for (const auto &buffer : allocator_->buffers(stream_)) {
		std::unique_ptr<Request> req = camera_->createRequest();
		if (!req || req->addBuffer(stream_, buffer.get())) {
			stopStream(false);
			setUiMode(UiMode::Error);
			return false;
		}
		requests_.push_back(std::move(req));
	}

	{
		std::lock_guard<std::mutex> lock(mutex_);
		const bool haveDmabuf = !mappings_.empty() && mappings_[0].dmabufTex != nullptr;
		const size_t needed = haveDmabuf ? 0 : static_cast<size_t>(frameWidth_) * frameHeight_ * 4;
		for (FrameData &slot : frameSlots_) {
			slot.width = frameWidth_;
			slot.height = frameHeight_;
			slot.stride = frameStride_;
			slot.mappedPtr = nullptr;
			slot.dmabufTex = nullptr;
			slot.sequence = 0;
			slot.afState = -1;
			slot.focusFom = -1;
			slot.lensPosition = 0.0f;
			slot.exposureTime = 0;
			slot.analogueGain = 0.0f;
			slot.contrast = -1.0f;
			slot.gamma = -1.0f;
			if (slot.pixels.size() != needed)
				slot.pixels.resize(needed);
		}
		heldRequest_ = nullptr;
		heldMap_ = nullptr;
		activeSlot_ = 0;
		displaySlot_ = 0;
		displayedSequence_ = 0;
	}

	{
		std::lock_guard<std::mutex> lock(callbackMutex_);
		acceptingCallbacks_ = true;
	}
	camera_->requestCompleted.connect(this, &CameraApp::onRequestComplete);
	if (camera_->start() < 0) {
		camera_->requestCompleted.disconnect(this);
		{
			std::unique_lock<std::mutex> lock(callbackMutex_);
			acceptingCallbacks_ = false;
			callbackCv_.wait(lock, [this] { return callbacksInFlight_ == 0; });
		}
		stopStream(false);
		setUiMode(UiMode::Error);
		return false;
	}
	streaming_ = true;
	fpsLastTime_ = 0;
	fpsLastSequence_ = 0;
	measuredValid_ = false;
	measuredFps_ = 0.0;
	for (auto &req : requests_) {
		applyControls(req.get());
		if (camera_->queueRequest(req.get()) < 0)
			g_printerr("pipa-camera-app: initial queueRequest failed\n");
	}

	char text[160];
	snprintf(text, sizeof(text), "pipa-camera-app: streaming %ux%u %s%s", cfg.size.width,
		 cfg.size.height, cfg.pixelFormat.toString().c_str(), hasFocus_ ? " / focus" : "");
	g_printerr("%s\n", text);
	setUiMode(UiMode::Streaming);
	return true;
}

void CameraApp::stopStream(bool releaseCamera)
{
	{
		std::lock_guard<std::mutex> lock(callbackMutex_);
		acceptingCallbacks_ = false;
	}
	if (camera_ && streaming_) {
		camera_->stop();
		streaming_ = false;
	}
	if (camera_)
		camera_->requestCompleted.disconnect(this);
	{
		std::unique_lock<std::mutex> lock(callbackMutex_);
		callbackCv_.wait(lock, [this] { return callbacksInFlight_ == 0; });
	}
	{
		std::lock_guard<std::mutex> lock(mutex_);
		heldRequest_ = nullptr;
		heldMap_ = nullptr;
		for (FrameData &slot : frameSlots_) {
			slot.dmabufTex = nullptr;
			slot.mappedPtr = nullptr;
		}
	}
	requests_.clear();
	for (const BufferMap &map : mappings_) {
		if (map.dmabufTex)
			g_object_unref(map.dmabufTex);
		munmap(map.data, map.length);
	}
	mappings_.clear();
	allocator_.reset();
	config_.reset();
	stream_ = nullptr;
	frameWidth_ = 0;
	frameHeight_ = 0;
	frameStride_ = 0;
	hasFocus_ = false;
	hasExposure_ = false;
	hasFrameDuration_ = false;
	hasContrast_ = false;
	hasGamma_ = false;
	if (releaseCamera && camera_ && acquired_) {
		camera_->release();
		acquired_ = false;
	}
}

void CameraApp::setUiMode(UiMode mode)
{
	uiMode_ = mode;
	refreshStatusPill();
}

void CameraApp::beginStart(UiMode mode)
{
	if (cameras_.empty()) {
		setUiMode(UiMode::Error);
		showError("No camera available", false);
		refreshUiFromState();
		return;
	}
	setUiMode(mode);
	setPanelOpen(false, false);
	if (startStream()) {
		hideBanner();
	} else {
		showError("Failed to start camera", true);
	}
	refreshUiFromState();
}

void CameraApp::selectCamera(int index)
{
	if (recording_.load())
		return;
	if (index < 0 || static_cast<size_t>(index) >= cameras_.size())
		return;
	if (index == selectedCamera_ && streaming_)
		return;
	const int prev = selectedCamera_;
	fps120ProbeActive_ = false;
	setUiMode(UiMode::SwitchingCamera);
	stopStream(true);
	selectedCamera_ = index;
	camera_ = cameras_[index];
	if (!startStream()) {
		/* Release the failed camera before restoring the previous one. */
		stopStream(true);
		selectedCamera_ = prev;
		camera_ = cameras_[prev];
		if (startStream()) {
			showError("Failed to switch camera", false);
		} else {
			showError("Failed to start camera", true);
		}
	} else {
		hideBanner();
	}
	refreshUiFromState();
}

void CameraApp::selectResolution(int index)
{
	if (recording_.load())
		return;
	if (index < 0 || static_cast<size_t>(index) >= G_N_ELEMENTS(kResolutions))
		return;
	if (index == selectedResolution_ && streaming_)
		return;
	const int prevRes = selectedResolution_;
	const int prevFps = selectedFpsIndex_;
	fps120ProbeActive_ = false;
	if (index >= 2 && selectedFpsIndex_ != 0)
		selectedFpsIndex_ = 0;
	selectedResolution_ = index;
	stopStream(false);
	setUiMode(UiMode::SwitchingResolution);
	if (startStream()) {
		hideBanner();
	} else if (selectedFpsIndex_ == 2 && index < 2) {
		fps120Blocked_[index] = true;
		selectedFpsIndex_ = (prevFps != 2) ? prevFps : 0;
		if (startStream()) {
			showError("120 fps is not supported at this resolution", false);
		} else {
			selectedResolution_ = prevRes;
			selectedFpsIndex_ = prevFps;
			if (!startStream())
				showError("Failed to start camera", true);
			else
				showError("Resolution is not supported at this frame rate", false);
		}
	} else {
		selectedResolution_ = prevRes;
		selectedFpsIndex_ = prevFps;
		if (!startStream()) {
			showError("Failed to start camera", true);
		} else {
			showError("Resolution is not supported at this frame rate", false);
		}
	}
	refreshUiFromState();
}

void CameraApp::setFpsIndex(int index)
{
	if (recording_.load())
		return;
	if (index < 0 || index >= 3 || index == selectedFpsIndex_)
		return;
	if (selectedResolution_ >= 2 && index != 0) {
		refreshUiFromState();
		return;
	}
	if (index == 2 && fps120Blocked_[selectedResolution_]) {
		refreshUiFromState();
		return;
	}
	const int prev = selectedFpsIndex_;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		selectedFpsIndex_ = index;
		if (index == 2) {
			fps120ProbePrev_ = prev == 2 ? 0 : prev;
			fps120ProbeSeq_ = frameSlots_[activeSlot_].sequence;
			fps120ProbeStartUs_ = g_get_monotonic_time();
			fps120ProbeActive_ = true;
		} else {
			fps120ProbeActive_ = false;
		}
	}
	hideBanner();
	refreshUiFromState();
	refreshStatusPill();
}

void CameraApp::retryLastAction()
{
	hideBanner();
	if (cameras_.empty()) {
		setUiMode(UiMode::Error);
		showError("No camera available", false);
		refreshUiFromState();
		return;
	}
	if (!camera_)
		camera_ = cameras_[std::min(selectedCamera_, static_cast<int>(cameras_.size()) - 1)];
	setUiMode(UiMode::SwitchingCamera);
	if (startStream()) {
		hideBanner();
	} else {
		showError("Failed to start camera", true);
	}
	refreshUiFromState();
}

/* ---------- shared-state & dial helpers ---------- */

float CameraApp::effectiveLensLocked() const
{
	const FrameData &frame = frameSlots_[activeSlot_];
	if (frame.lensPosition > 0.5f)
		return clampF(frame.lensPosition, lensMin_, lensMax_);
	return clampF(512.0f, lensMin_, lensMax_);
}

void CameraApp::seedFocusLocked()
{
	manualLensPosition_ = effectiveLensLocked();
}

void CameraApp::seedExposureLocked()
{
	const FrameData &frame = frameSlots_[activeSlot_];
	const int exposure = frame.exposureTime > 0 ? frame.exposureTime : 10000;
	manualExposureTime_ = std::max(exposureMinUs_, std::min(exposureMaxUs_, exposure));
	const float gain = frame.analogueGain > 0.0f ? frame.analogueGain : 1.0f;
	manualAnalogueGain_ = clampF(gain, gainMin_, gainMax_);
}

void CameraApp::clampManualLocked()
{
	manualLensPosition_ = clampF(manualLensPosition_, lensMin_, lensMax_);
	manualExposureTime_ = std::max(exposureMinUs_, std::min(exposureMaxUs_, manualExposureTime_));
	manualAnalogueGain_ = clampF(manualAnalogueGain_, gainMin_, gainMax_);
	contrast_ = clampF(contrast_, contrastMin_, contrastMax_);
	gamma_ = clampF(gamma_, gammaMin_, gammaMax_);
	zoom_ = quantizeZoom(zoom_);
}

CameraApp::DialView CameraApp::dialViewLocked(DialKind kind) const
{
	DialView v;
	const FrameData &frame = frameSlots_[activeSlot_];
	const bool streamingNow = streaming_ && uiMode_ == UiMode::Streaming;
	if (kind == DialKind::Focus) {
		v.enabled = hasFocus_ && streamingNow;
		v.autoMode = focusMode_ != FocusMode::Manual;
		v.min = lensMin_;
		v.max = lensMax_;
		if (v.autoMode) {
			const float eff = effectiveLensLocked();
			v.norm = (eff - lensMin_) / std::max(1.0f, lensMax_ - lensMin_);
			v.now = eff;
			v.badge = "AF";
			v.value = frame.lensPosition > 0.5f
				? std::to_string(static_cast<int>(std::lround(eff)))
				: "—";
		} else {
			v.norm = (manualLensPosition_ - lensMin_) / std::max(1.0f, lensMax_ - lensMin_);
			v.now = manualLensPosition_;
			v.badge = "MF";
			v.value = std::to_string(static_cast<int>(std::lround(manualLensPosition_)));
		}
		if (!hasFocus_)
			v.tooltip = "Focus is not available on this camera.";
		else if (!streamingNow)
			v.tooltip = "Focus is not available right now.";
		else
			v.tooltip = v.autoMode
				? "Focus: AF. Drag outward or inward to focus manually, scroll to fine-tune, tap center for MF."
				: "Focus: MF. Drag outward or inward to focus, scroll to fine-tune, tap center for AF.";
	} else if (kind == DialKind::Exposure) {
		v.enabled = hasExposure_ && streamingNow;
		v.autoMode = autoExposure_;
		v.min = exposureMinUs_;
		v.max = exposureMaxUs_;
		if (v.autoMode) {
			const int raw = frame.exposureTime;
			const int us = raw > 0
				? std::max(exposureMinUs_, std::min(exposureMaxUs_, raw))
				: std::max(exposureMinUs_, std::min(exposureMaxUs_, 10000));
			v.norm = exposureNorm(us, exposureMinUs_, exposureMaxUs_);
			v.now = us;
			v.badge = "AUTO";
			v.value = raw > 0 ? formatTimeShort(us) : "—";
		} else {
			const int us = std::max(exposureMinUs_, std::min(exposureMaxUs_, manualExposureTime_));
			v.norm = exposureNorm(us, exposureMinUs_, exposureMaxUs_);
			v.now = us;
			v.badge = "MAN";
			v.value = formatTimeShort(us);
		}
		if (!hasExposure_)
			v.tooltip = "Exposure controls are not supported on this camera.";
		else if (!streamingNow)
			v.tooltip = "Exposure is not available right now.";
		else
			v.tooltip = v.autoMode
				? "Exposure: Auto. Drag outward or inward or scroll to set manually, tap center for Manual."
				: "Exposure: Manual. Drag outward or inward or scroll to adjust, tap center for Auto.";
	} else {
		const bool locked = recording_.load();
		v.enabled = streamingNow && !locked;
		v.autoMode = false;
		v.min = 1.0;
		v.max = 4.0;
		v.now = zoom_;
		v.norm = (zoom_ - 1.0f) / 3.0f;
		v.badge = "ZOOM";
		v.value = formatZoom(zoom_);
		v.tooltip = !streamingNow ? "Zoom is not available right now." :
			    locked ? "Zoom is locked while recording." :
			    "Zoom. Drag outward or inward or scroll to zoom, tap center to reset to 1.0×.";
	}
	v.norm = clampD(v.norm, 0.0, 1.0);
	return v;
}

CameraApp::DialView CameraApp::dialView(DialKind kind) const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return dialViewLocked(kind);
}

void CameraApp::dialEnsureManualLocked(DialKind kind)
{
	if (kind == DialKind::Focus) {
		if (focusMode_ != FocusMode::Manual) {
			seedFocusLocked();
			focusMode_ = FocusMode::Manual;
			focusOncePending_ = false;
		}
	} else if (kind == DialKind::Exposure) {
		if (autoExposure_) {
			seedExposureLocked();
			autoExposure_ = false;
		}
	}
}

void CameraApp::dialSetNormalizedLocked(DialKind kind, double norm)
{
	norm = clampD(norm, 0.0, 1.0);
	if (kind == DialKind::Focus) {
		const int v = static_cast<int>(std::lround(lensMin_ + norm * (lensMax_ - lensMin_)));
		manualLensPosition_ = clampF(static_cast<float>(v), lensMin_, lensMax_);
		focusMode_ = FocusMode::Manual;
		focusOncePending_ = false;
	} else if (kind == DialKind::Exposure) {
		manualExposureTime_ = exposureFromNorm(norm, exposureMinUs_, exposureMaxUs_);
		autoExposure_ = false;
	} else {
		zoom_ = quantizeZoom(static_cast<float>(1.0 + norm * 3.0));
	}
}

double CameraApp::dialDragStartNorm(DialKind kind)
{
	std::lock_guard<std::mutex> lock(mutex_);
	return dialViewLocked(kind).norm;
}

void CameraApp::dialEnsureManual(DialKind kind)
{
	std::lock_guard<std::mutex> lock(mutex_);
	dialEnsureManualLocked(kind);
}

void CameraApp::dialSetNormalized(DialKind kind, double norm, bool announce)
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		dialSetNormalizedLocked(kind, norm);
	}
	onDialChanged(kind, announce);
}

void CameraApp::dialStepBy(DialKind kind, double deltaNorm, bool announce)
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		const double base = dialViewLocked(kind).norm;
		dialEnsureManualLocked(kind);
		dialSetNormalizedLocked(kind, base + deltaNorm);
	}
	onDialChanged(kind, announce);
}

void CameraApp::dialScroll(DialKind kind, double dy)
{
	if (dy == 0.0)
		return;
	const double notches = -dy; /* wheel down = decrease */
	double deltaNorm = 0.0;
	if (kind == DialKind::Focus) {
		const double unit = shiftHeld_ ? 2.0 : 10.0;
		deltaNorm = notches * unit / std::max(1.0f, lensMax_ - lensMin_);
	} else if (kind == DialKind::Exposure) {
		deltaNorm = notches * (shiftHeld_ ? 0.005 : 0.02);
	} else {
		deltaNorm = notches * 0.1 / 3.0;
	}
	dialStepBy(kind, deltaNorm, false);
}

void CameraApp::dialCenterTap(DialKind kind)
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (kind == DialKind::Focus) {
			if (focusMode_ == FocusMode::Manual) {
				focusMode_ = FocusMode::Continuous;
				focusOncePending_ = false;
			} else {
				seedFocusLocked();
				focusMode_ = FocusMode::Manual;
				focusOncePending_ = false;
			}
		} else if (kind == DialKind::Exposure) {
			if (autoExposure_) {
				seedExposureLocked();
				autoExposure_ = false;
			} else {
				autoExposure_ = true;
			}
		} else {
			zoom_ = 1.0f;
		}
	}
	onDialChanged(kind, true);
}

bool CameraApp::handleDialKey(DialKind kind, guint keyval, GdkModifierType state)
{
	const bool shift = (state & GDK_SHIFT_MASK) != 0;
	if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter || keyval == GDK_KEY_space) {
		dialCenterTap(kind);
		return true;
	}
	double delta = 0.0;
	bool isStep = false;
	bool isEdge = false;
	double edgeNorm = 0.0;
	if (kind == DialKind::Focus) {
		const double unit = shift ? 2.0 : 10.0;
		if (keyval == GDK_KEY_Left || keyval == GDK_KEY_Down) { delta = -unit / (lensMax_ - lensMin_); isStep = true; }
		else if (keyval == GDK_KEY_Right || keyval == GDK_KEY_Up) { delta = unit / (lensMax_ - lensMin_); isStep = true; }
		else if (keyval == GDK_KEY_Page_Down) { delta = -100.0 / (lensMax_ - lensMin_); isStep = true; }
		else if (keyval == GDK_KEY_Page_Up) { delta = 100.0 / (lensMax_ - lensMin_); isStep = true; }
		else if (keyval == GDK_KEY_Home) { isEdge = true; edgeNorm = 0.0; }
		else if (keyval == GDK_KEY_End) { isEdge = true; edgeNorm = 1.0; }
	} else if (kind == DialKind::Exposure) {
		const double unit = shift ? 0.002 : 0.01;
		if (keyval == GDK_KEY_Left || keyval == GDK_KEY_Down) { delta = -unit; isStep = true; }
		else if (keyval == GDK_KEY_Right || keyval == GDK_KEY_Up) { delta = unit; isStep = true; }
		else if (keyval == GDK_KEY_Page_Down) { delta = -0.10; isStep = true; }
		else if (keyval == GDK_KEY_Page_Up) { delta = 0.10; isStep = true; }
		else if (keyval == GDK_KEY_Home) { isEdge = true; edgeNorm = 0.0; }
		else if (keyval == GDK_KEY_End) { isEdge = true; edgeNorm = 1.0; }
	} else {
		if (keyval == GDK_KEY_Left || keyval == GDK_KEY_Down) { delta = -0.1 / 3.0; isStep = true; }
		else if (keyval == GDK_KEY_Right || keyval == GDK_KEY_Up) { delta = 0.1 / 3.0; isStep = true; }
		else if (keyval == GDK_KEY_Page_Down) { delta = -0.5 / 3.0; isStep = true; }
		else if (keyval == GDK_KEY_Page_Up) { delta = 0.5 / 3.0; isStep = true; }
		else if (keyval == GDK_KEY_Home) { isEdge = true; edgeNorm = 0.0; }
		else if (keyval == GDK_KEY_End) { isEdge = true; edgeNorm = 1.0; }
	}
	if (isEdge) {
		{
			std::lock_guard<std::mutex> lock(mutex_);
			dialEnsureManualLocked(kind);
			dialSetNormalizedLocked(kind, edgeNorm);
		}
		onDialChanged(kind, true);
		return true;
	}
	if (isStep) {
		dialStepBy(kind, delta, true);
		return true;
	}
	return false;
}

void CameraApp::onDialChanged(DialKind kind, bool announce)
{
	queueViewfinderDraw();
	refreshUiFromState();
	if (announce) {
		const DialView view = dialView(kind);
		const char *name = kind == DialKind::Focus ? "Focus" :
				   kind == DialKind::Exposure ? "Exposure time" : "Zoom";
		this->announce(std::string(name) + " " + view.value);
	}
}

void CameraApp::updateFocusOnceLocked()
{
	if (!focusOncePending_)
		return;
	const gint64 now = g_get_monotonic_time();
	bool done = now - focusOnceStartUs_ >= 2000000;
	const int afState = frameSlots_[activeSlot_].afState;
	if (now - focusOnceStartUs_ >= 300000 && (afState == 2 || afState == 3))
		done = true;
	if (done) {
		focusOncePending_ = false;
		if (focusMode_ != FocusMode::Manual)
			focusMode_ = FocusMode::Continuous;
	}
}

/* ---------- panel handlers ---------- */

void CameraApp::queueViewfinderDraw()
{
	if (!viewfinder_)
		return;
	/* Freeze the last preview frame while the settings panel scrolls. */
	if (g_get_monotonic_time() < panelScrollQuietUntilUs_)
		return;
	gtk_widget_queue_draw(viewfinder_);
}

void CameraApp::toggleZoomDoubleTap()
{
	float current = 1.0f;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		current = zoom_;
	}
	setZoom(current > 1.05f ? 1.0f : 2.0f);
}

void CameraApp::setZoom(float z)
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		zoom_ = quantizeZoom(z);
	}
	queueViewfinderDraw();
	refreshUiFromState();
}

void CameraApp::resetZoom()
{
	setZoom(1.0f);
}

void CameraApp::userToggleAutofocus(bool on)
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (hasFocus_) {
			if (on) {
				focusMode_ = FocusMode::Continuous;
				focusOncePending_ = false;
			} else {
				if (focusMode_ != FocusMode::Manual)
					seedFocusLocked();
				focusMode_ = FocusMode::Manual;
				focusOncePending_ = false;
			}
		}
	}
	refreshUiFromState();
}

void CameraApp::userFocusOnce()
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (!hasFocus_ || !streaming_)
			return;
		focusOncePending_ = true;
		focusOnceStartUs_ = g_get_monotonic_time();
		focusMode_ = FocusMode::TriggerPending;
	}
	refreshUiFromState();
}

void CameraApp::userToggleAutoExposure(bool on)
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (hasExposure_) {
			if (on) {
				autoExposure_ = true;
			} else if (autoExposure_) {
				seedExposureLocked();
				autoExposure_ = false;
			}
		}
	}
	refreshUiFromState();
}

void CameraApp::userLensSlider(double v)
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		focusMode_ = FocusMode::Manual;
		focusOncePending_ = false;
		manualLensPosition_ = clampF(static_cast<float>(v), lensMin_, lensMax_);
	}
	refreshUiFromState();
}

void CameraApp::userExposureSlider(double norm)
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		autoExposure_ = false;
		manualExposureTime_ = exposureFromNorm(norm, exposureMinUs_, exposureMaxUs_);
	}
	refreshUiFromState();
}

void CameraApp::userGainSlider(double g)
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		autoExposure_ = false;
		manualAnalogueGain_ = clampF(static_cast<float>(g), gainMin_, gainMax_);
	}
	refreshUiFromState();
}

void CameraApp::userContrastSlider(double v)
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		contrast_ = clampF(static_cast<float>(v), contrastMin_, contrastMax_);
	}
	refreshUiFromState();
}

void CameraApp::userGammaSlider(double v)
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		gamma_ = clampF(static_cast<float>(v), gammaMin_, gammaMax_);
	}
	refreshUiFromState();
}

void CameraApp::resetImage()
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		contrast_ = contrastDefault_;
		gamma_ = gammaDefault_;
	}
	refreshUiFromState();
}

/* ---------- layout ---------- */

void CameraApp::applyLayout(int W, int H)
{
	if (!rootOverlay_ || W <= 0 || H <= 0)
		return;
	const bool portrait = W < H;
	/* Short landscape windows (e.g. 800x600) use the compact metrics too so
	 * the vertically centered dock never clips. 710 leaves room for the
	 * taller dock plus the top bar at the 68px dial allocation. */
	const bool compact = W < 760 || H < 710;
	portrait_ = portrait;
	compact_ = compact;
	layoutW_ = W;
	layoutH_ = H;
	const int clusterGap = compact ? 3 : 6;
	/* 4px transparent inset on each shutter edge is part of the visible gap. */
	const int gap = compact ? 6 : 16;
	/* Dial allocation at rest; drawDialCairo reserves the margin for the
	 * 1.12x press scale inside this box. */
	const int dialD = compact ? 56 : 68;
	const int shutterD = compact ? 72 : 84;
	/* Keep in sync with the .pipa-dial-cluster padding in kCss. */
	const int dialPad = compact ? 4 : 6;
	/* The icon buttons keep their 48px CSS minimum in every layout. */
	const int iconD = 48;
	int visibleDials = 0;
	for (int i = 0; i < 3; i++) {
		if (dialWidgets_[i] && gtk_widget_get_visible(GTK_WIDGET(dialWidgets_[i])))
			visibleDials++;
	}

	for (int i = 0; i < 3; i++) {
		if (!dialWidgets_[i])
			continue;
		dialStates_[i]->compact = compact;
		gtk_widget_set_size_request(GTK_WIDGET(dialWidgets_[i]), dialD, dialD);
		gtk_widget_set_halign(GTK_WIDGET(dialWidgets_[i]), GTK_ALIGN_CENTER);
		gtk_widget_queue_draw(GTK_WIDGET(dialWidgets_[i]));
	}

	/* Size the pill from what the dials actually request, not from a guess:
	 * a widget's CSS minimum can be larger than the value passed above. */
	int dialMeasured = dialD;
	for (int i = 0; i < 3; i++) {
		if (!dialWidgets_[i] || !gtk_widget_get_visible(GTK_WIDGET(dialWidgets_[i])))
			continue;
		int minSize = 0;
		int natSize = 0;
		gtk_widget_measure(GTK_WIDGET(dialWidgets_[i]), GTK_ORIENTATION_VERTICAL, -1,
				   &minSize, &natSize, nullptr, nullptr);
		dialMeasured = std::max(dialMeasured, minSize);
	}
	const int dialSpan = visibleDials * dialMeasured +
			     std::max(0, visibleDials - 1) * clusterGap;
	/* CSS padding is part of the pill allocation, so add it to the content. */
	const int dialClusterSpan = dialSpan + dialPad * 2;
	const int modeGap = compact ? 4 : 10;
	const int galleryGapH = compact ? 4 : 12;
	const bool showSwitch = cameras_.size() > 1;
	const int topMargin = compact ? 10 : 12;
	const int sideMargin = compact ? 12 : 16;
	const int panelTop = compact ? 64 : 68;

	if (dialCluster_) {
		gtk_orientable_set_orientation(GTK_ORIENTABLE(dialCluster_),
					       GTK_ORIENTATION_VERTICAL);
		gtk_box_set_spacing(GTK_BOX(dialCluster_), clusterGap);
		gtk_widget_set_margin_top(dialCluster_, 0);
		gtk_widget_set_margin_bottom(dialCluster_, 0);
		gtk_widget_set_margin_start(dialCluster_, 0);
		gtk_widget_set_margin_end(dialCluster_, 0);
		gtk_widget_set_size_request(dialCluster_,
					    dialMeasured + dialPad * 2, dialClusterSpan);
		gtk_widget_set_halign(dialCluster_, GTK_ALIGN_CENTER);
		/* Never clip the dial rings (or their press-scale animation) to the
		 * pill's rounded background. */
		gtk_widget_set_overflow(dialCluster_, GTK_OVERFLOW_VISIBLE);
		if (compact)
			gtk_widget_add_css_class(dialCluster_, "compact");
		else
			gtk_widget_remove_css_class(dialCluster_, "compact");
	}
	if (galleryGap_)
		gtk_widget_set_size_request(galleryGap_, 1, galleryGapH);
	if (galleryButton_) {
		gtk_widget_set_size_request(galleryButton_, iconD, iconD);
		gtk_widget_set_halign(galleryButton_, GTK_ALIGN_CENTER);
		gtk_widget_set_margin_bottom(galleryButton_, 0);
	}
	if (gapA_)
		gtk_widget_set_size_request(gapA_, 1, gap);
	if (gapB_)
		gtk_widget_set_size_request(gapB_, 1, gap);
	if (gapC_) {
		gtk_widget_set_size_request(gapC_, 1, gap);
		gtk_widget_set_visible(gapC_, showSwitch);
	}
	if (shutterButton_) {
		shutterD_ = shutterD;
		/* 4px transparent padding per side lets hover scale and focus ring fit. */
		gtk_widget_set_size_request(shutterButton_, shutterD + 8, shutterD + 8);
		gtk_widget_set_halign(shutterButton_, GTK_ALIGN_CENTER);
		gtk_widget_queue_draw(shutterArea_);
	}
	if (switchButton_) {
		gtk_widget_set_visible(switchButton_, showSwitch);
		gtk_widget_set_size_request(switchButton_, iconD, iconD);
		gtk_widget_set_halign(switchButton_, GTK_ALIGN_CENTER);
		gtk_widget_set_margin_bottom(switchButton_, 0);
	}
	if (flashButton_) {
		gtk_widget_set_size_request(flashButton_, iconD, iconD);
		gtk_widget_set_halign(flashButton_, GTK_ALIGN_CENTER);
	}
	if (balanceSpacer_) {
		/* The vertical dock is centered, so nothing needs balancing vertically. */
		gtk_widget_set_size_request(balanceSpacer_, 1, 0);
	}
	if (dockBox_) {
		/* Center the whole right-edge column; horizontal margin keeps it
		 * hugging the edge (mirrored when the controls side is Left). */
		gtk_widget_set_margin_top(dockBox_, 0);
		gtk_widget_set_margin_bottom(dockBox_, 0);
		gtk_widget_set_valign(dockBox_, GTK_ALIGN_CENTER);
		gtk_widget_set_halign(dockBox_, dockRight_ ? GTK_ALIGN_END : GTK_ALIGN_START);
		gtk_widget_set_margin_start(dockBox_, dockRight_ ? 0 : sideMargin);
		gtk_widget_set_margin_end(dockBox_, dockRight_ ? sideMargin : 0);
	}
	if (topBar_) {
		gtk_widget_set_margin_top(topBar_, topMargin);
		gtk_widget_set_margin_start(topBar_, sideMargin);
		gtk_widget_set_margin_end(topBar_, sideMargin);
	}
	if (modeRow_) {
		/* Compact Photo/Video row: press-to-toggle mode pill. */
		gtk_widget_set_size_request(modeRow_, -1, compact ? 32 : 36);
		gtk_widget_set_margin_top(modeRow_, 0);
		gtk_widget_set_margin_bottom(modeRow_, modeGap);
		gtk_widget_set_halign(modeRow_, GTK_ALIGN_CENTER);
		gtk_widget_set_valign(modeRow_, GTK_ALIGN_CENTER);
	}
	if (modeToggle_) {
		gtk_widget_set_size_request(modeToggle_, -1, compact ? 30 : 32);
		gtk_widget_set_halign(modeToggle_, GTK_ALIGN_CENTER);
		gtk_widget_set_valign(modeToggle_, GTK_ALIGN_CENTER);
	}
	if (statusPill_) {
		if (compact)
			gtk_widget_add_css_class(statusPill_, "compact");
		else
			gtk_widget_remove_css_class(statusPill_, "compact");
	}
	if (panelRevealer_) {
		const int panelW = portrait
			? W
			: (compact ? std::min(360, std::max(120, W - 24)) : 360);
		/* Full-height sheet: a side sheet in landscape, a bottom sheet in
		 * portrait. No margins, so it reaches every window edge. */
		gtk_widget_set_margin_top(panelRevealer_, 0);
		gtk_widget_set_margin_bottom(panelRevealer_, 0);
		gtk_widget_set_valign(panelRevealer_, GTK_ALIGN_FILL);
		gtk_widget_set_vexpand(panelRevealer_, TRUE);
		if (portrait) {
			gtk_widget_set_halign(panelRevealer_, GTK_ALIGN_FILL);
			gtk_widget_set_margin_start(panelRevealer_, 0);
			gtk_widget_set_margin_end(panelRevealer_, 0);
		} else {
			gtk_widget_set_halign(panelRevealer_, GTK_ALIGN_END);
			gtk_widget_set_margin_start(panelRevealer_, 0);
			gtk_widget_set_margin_end(panelRevealer_, 0);
		}
		gtk_widget_set_size_request(panelBox_, panelW, -1);
		gtk_revealer_set_transition_type(GTK_REVEALER(panelRevealer_),
						 portrait ? GTK_REVEALER_TRANSITION_TYPE_SLIDE_UP
							  : GTK_REVEALER_TRANSITION_TYPE_SLIDE_LEFT);
		gtk_revealer_set_transition_duration(GTK_REVEALER(panelRevealer_),
						     animationsEnabled() ? 180 : 0);
	}
	if (bannerBox_) {
		gtk_widget_set_margin_top(bannerBox_, panelTop);
		gtk_widget_set_margin_start(bannerBox_, 16);
		gtk_widget_set_margin_end(bannerBox_, 16);
	}
	queueViewfinderDraw();
	refreshStatusPill();
	refreshUiFromState();
}

void CameraApp::setPanelOpen(bool open, bool viaKeyboard)
{
	if (panelOpen_ == open)
		return;
	panelOpen_ = open;
	if (panelRevealer_) {
		if (animationsEnabled())
			gtk_revealer_set_transition_duration(GTK_REVEALER(panelRevealer_), 180);
		else
			gtk_revealer_set_transition_duration(GTK_REVEALER(panelRevealer_), 0);
		panelScrollQuietUntilUs_ = 0;
		gtk_revealer_set_reveal_child(GTK_REVEALER(panelRevealer_), open);
	}
	if (open)
		refreshUiFromState();
	if (controlsButton_) {
		if (open)
			gtk_widget_add_css_class(controlsButton_, "open");
		else
			gtk_widget_remove_css_class(controlsButton_, "open");
		gtk_accessible_update_state(GTK_ACCESSIBLE(controlsButton_),
					    GTK_ACCESSIBLE_STATE_EXPANDED, open, -1);
	}
	if (viaKeyboard) {
		if (open && panelCloseButton_)
			gtk_widget_grab_focus(panelCloseButton_);
		else if (!open && controlsButton_)
			gtk_widget_grab_focus(controlsButton_);
	}
}

void CameraApp::togglePanel(bool viaKeyboard)
{
	setPanelOpen(!panelOpen_, viaKeyboard);
}

void CameraApp::updateControlSensitivity()
{
	const bool live = streaming_ && uiMode_ == UiMode::Streaming;
	const bool editable = !recording_.load();
	if (shutterButton_)
		gtk_widget_set_sensitive(shutterButton_, live);
	if (switchButton_)
		gtk_widget_set_sensitive(switchButton_, live && editable && cameras_.size() > 1);
	if (cameraDrop_)
		gtk_widget_set_sensitive(cameraDrop_, live && editable && cameras_.size() > 1);
	if (resolutionDrop_)
		gtk_widget_set_sensitive(resolutionDrop_, live && editable);
	if (galleryButton_)
		gtk_widget_set_sensitive(galleryButton_, editable);
	syncModeButtons();
	onShutterStateChanged();
}

void CameraApp::refreshStatusPill()
{
	if (!statusLabel_ || !statusDot_ || !statusSpinner_)
		return;
	std::string text;
	bool spinner = false;
	bool dotError = false;
	bool dotRec = false;
	bool dotVisible = true;
	if (uiMode_ == UiMode::Streaming && recording_.load()) {
		const gint64 elapsedUs = std::max<gint64>(0, g_get_monotonic_time() - recStartUs_);
		const int secs = static_cast<int>(elapsedUs / 1000000);
		char buf[48];
		snprintf(buf, sizeof(buf), "REC %02d:%02d", secs / 60, secs % 60);
		text = buf;
		dotRec = true;
	} else if (uiMode_ == UiMode::Streaming) {
		const std::string res = kResolutions[selectedResolution_].shortLabel;
		const int fps = kFpsOptions[selectedFpsIndex_];
		if (compact_) {
			text = res + " · " + std::to_string(fps);
		} else {
			text = res + " · " + std::to_string(fps);
			if (measuredValid_) {
				char buf[32];
				snprintf(buf, sizeof(buf), " · %.1f", measuredFps_);
				text += buf;
			}
		}
	} else if (uiMode_ == UiMode::Starting) {
		spinner = true;
		dotVisible = false;
		text = compact_ ? "Starting…" : "Starting camera…";
	} else if (uiMode_ == UiMode::SwitchingCamera) {
		spinner = true;
		dotVisible = false;
		text = compact_ ? "Switching…" : "Switching camera…";
	} else if (uiMode_ == UiMode::SwitchingResolution) {
		spinner = true;
		dotVisible = false;
		text = compact_ ? "Switching…" : "Switching resolution…";
	} else {
		dotError = true;
		text = cameras_.empty() ? "No camera" : "Camera error";
	}
	if (g_strcmp0(gtk_label_get_text(GTK_LABEL(statusLabel_)), text.c_str()) != 0)
		gtk_label_set_text(GTK_LABEL(statusLabel_), text.c_str());
	gtk_widget_set_visible(statusDot_, dotVisible);
	if (dotError)
		gtk_widget_add_css_class(statusDot_, "error");
	else
		gtk_widget_remove_css_class(statusDot_, "error");
	if (dotRec)
		gtk_widget_add_css_class(statusDot_, "rec");
	else
		gtk_widget_remove_css_class(statusDot_, "rec");
	gtk_widget_set_visible(statusSpinner_, spinner);
	if (spinner)
		gtk_spinner_start(GTK_SPINNER(statusSpinner_));
	else
		gtk_spinner_stop(GTK_SPINNER(statusSpinner_));
}

void CameraApp::updateDialWidget(DialKind kind, const DialView &view)
{
	const int idx = static_cast<int>(kind);
	DialCache &cache = dialCache_[idx];
	if (cache.valid && cache.badge == view.badge && cache.value == view.value &&
	    cache.tooltip == view.tooltip && cache.enabled == view.enabled &&
	    cache.autoMode == view.autoMode)
		return;
	const bool tooltipChanged = !cache.valid || cache.tooltip != view.tooltip;
	const bool enabledChanged = !cache.valid || cache.enabled != view.enabled;
	cache.badge = view.badge;
	cache.value = view.value;
	cache.tooltip = view.tooltip;
	cache.enabled = view.enabled;
	cache.autoMode = view.autoMode;
	cache.valid = true;
	GtkWidget *widget = GTK_WIDGET(dialWidgets_[idx]);
	if (!widget)
		return;
	if (enabledChanged)
		gtk_widget_set_sensitive(widget, view.enabled);
	if (tooltipChanged)
		gtk_widget_set_tooltip_text(widget, view.tooltip.c_str());
	gtk_widget_queue_draw(widget);
	const char *name = kind == DialKind::Focus ? "Focus" :
			   kind == DialKind::Exposure ? "Exposure time" : "Zoom";
	gtk_accessible_update_property(GTK_ACCESSIBLE(widget),
				       GTK_ACCESSIBLE_PROPERTY_LABEL, name,
				       GTK_ACCESSIBLE_PROPERTY_VALUE_TEXT, view.value.c_str(),
				       GTK_ACCESSIBLE_PROPERTY_VALUE_NOW, view.now,
				       GTK_ACCESSIBLE_PROPERTY_VALUE_MIN, view.min,
				       GTK_ACCESSIBLE_PROPERTY_VALUE_MAX, view.max,
				       GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, view.tooltip.c_str(),
				       -1);
	gtk_accessible_update_state(GTK_ACCESSIBLE(widget),
				    GTK_ACCESSIBLE_STATE_DISABLED, !view.enabled, -1);
}

void CameraApp::refreshUiFromState(bool fromTimer)
{
	if (!panelBox_ || !shutterButton_)
		return;

	bool hasFocus, hasExposure, hasContrast, hasGamma;
	FocusMode focusMode;
	bool autoExposure, focusOncePending;
	float manualLens, lensMeta, manualGain, gainMeta;
	int manualExposure, exposureMeta, afState;
	int exposureMin, exposureMax;
	float gainMin, gainMax;
	float contrast, contrastDefault;
	float gamma, gammaDefault;
	float zoom;
	bool frontCam;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		updateFocusOnceLocked();
		const FrameData &frame = frameSlots_[activeSlot_];
		hasFocus = hasFocus_;
		hasExposure = hasExposure_;
		hasContrast = hasContrast_;
		hasGamma = hasGamma_;
		focusMode = focusMode_;
		autoExposure = autoExposure_;
		focusOncePending = focusOncePending_;
		manualLens = manualLensPosition_;
		lensMeta = frame.lensPosition;
		manualExposure = manualExposureTime_;
		exposureMeta = frame.exposureTime;
		afState = frame.afState;
		manualGain = manualAnalogueGain_;
		gainMeta = frame.analogueGain;
		exposureMin = exposureMinUs_;
		exposureMax = exposureMaxUs_;
		gainMin = gainMin_;
		gainMax = gainMax_;
		contrast = contrast_;
		contrastDefault = contrastDefault_;
		gamma = gamma_;
		gammaDefault = gammaDefault_;
		zoom = zoom_;
		frontCam = frontCamera_;
	}

	const bool live = streaming_ && uiMode_ == UiMode::Streaming;

	/* Dock shows only supported dials; the panel still explains the rest. */
	if (dialWidgets_[static_cast<int>(DialKind::Focus)]) {
		GtkWidget *focusDial =
			GTK_WIDGET(dialWidgets_[static_cast<int>(DialKind::Focus)]);
		if (gtk_widget_get_visible(focusDial) != hasFocus) {
			gtk_widget_set_visible(focusDial, hasFocus);
			applyLayout(layoutW_, layoutH_);
		}
	}

	/* dials */
	for (int i = 0; i < 3; i++) {
		if (dialWidgets_[i])
			updateDialWidget(static_cast<DialKind>(i), dialView(static_cast<DialKind>(i)));
	}

	/* Dock state that must stay fresh even with the panel closed. */
	if (shutterButton_) {
		const std::string label = recording_ ? "Stop recording" :
					  videoMode_ ? "Record video" : "Take photo";
		if (g_strcmp0(gtk_widget_get_tooltip_text(shutterButton_), label.c_str()) != 0) {
			gtk_widget_set_tooltip_text(shutterButton_, label.c_str());
			gtk_accessible_update_property(GTK_ACCESSIBLE(shutterButton_),
						       GTK_ACCESSIBLE_PROPERTY_LABEL, label.c_str(), -1);
		}
	}
	if (switchButton_) {
		const std::string label = frontCam ? "Switch to back camera" : "Switch to front camera";
		if (g_strcmp0(gtk_widget_get_tooltip_text(switchButton_), label.c_str()) != 0) {
			gtk_widget_set_tooltip_text(switchButton_, label.c_str());
			gtk_accessible_update_property(GTK_ACCESSIBLE(switchButton_),
						       GTK_ACCESSIBLE_PROPERTY_LABEL, label.c_str(), -1);
		}
	}
	updateControlSensitivity();

	/* Hidden panel widgets need no updates; pause panel churn while scrolling. */
	if (!panelOpen_)
		return;
	if (fromTimer && g_get_monotonic_time() < panelScrollQuietUntilUs_)
		return;

	const bool prevSuppress = suppressUi_;
	suppressUi_ = true;

	/* camera card */
	if (cameraDrop_ && cameras_.size() > 0 &&
	    gtk_drop_down_get_selected(GTK_DROP_DOWN(cameraDrop_)) != static_cast<guint>(selectedCamera_))
		gtk_drop_down_set_selected(GTK_DROP_DOWN(cameraDrop_), selectedCamera_);
	if (resolutionDrop_ &&
	    gtk_drop_down_get_selected(GTK_DROP_DOWN(resolutionDrop_)) != static_cast<guint>(selectedResolution_))
		gtk_drop_down_set_selected(GTK_DROP_DOWN(resolutionDrop_), selectedResolution_);
	if (flashDrop_) {
		const guint wanted = static_cast<guint>(flashMode_);
		if (gtk_drop_down_get_selected(GTK_DROP_DOWN(flashDrop_)) != wanted)
			gtk_drop_down_set_selected(GTK_DROP_DOWN(flashDrop_), wanted);
	}
	for (int i = 0; i < 3; i++) {
		GtkWidget *btn = fpsButtons_[i];
		if (!btn)
			continue;
		const bool active = i == selectedFpsIndex_;
		if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(btn)) != active)
			gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(btn), active);
		bool enabled = live && !recording_.load();
		if (selectedResolution_ >= 2 && i != 0)
			enabled = false;
		if (i == 2 && fps120Blocked_[selectedResolution_])
			enabled = false;
		gtk_widget_set_sensitive(btn, enabled);
	}

	/* zoom card */
	if (zoomScale_) {
		if (std::abs(gtk_range_get_value(GTK_RANGE(zoomScale_)) - zoom) > 0.001)
			gtk_range_set_value(GTK_RANGE(zoomScale_), zoom);
		gtk_widget_set_sensitive(zoomScale_, live && !recording_.load());
	}
	if (zoomValueLabel_)
		setLabelIfChanged(zoomValueLabel_, formatZoom(zoom).c_str());
	if (zoomSummaryLabel_)
		setLabelIfChanged(zoomSummaryLabel_, formatZoom(zoom).c_str());
	if (resetZoomButton_)
		gtk_widget_set_sensitive(resetZoomButton_, live && !recording_.load() && zoom > 1.001f);

	/* focus card */
	if (afSwitch_) {
		const bool on = focusMode != FocusMode::Manual;
		if (gtk_switch_get_active(GTK_SWITCH(afSwitch_)) != on)
			gtk_switch_set_active(GTK_SWITCH(afSwitch_), on);
		gtk_widget_set_sensitive(afSwitch_, live && hasFocus);
	}
	if (focusOnceButton_)
		gtk_widget_set_sensitive(focusOnceButton_, live && hasFocus);
	if (lensScale_) {
		const bool manual = focusMode == FocusMode::Manual;
		const float shown = manual ? manualLens : (lensMeta > 0.5f ? lensMeta : manualLens);
		if (std::abs(gtk_range_get_value(GTK_RANGE(lensScale_)) - shown) > 0.5)
			gtk_range_set_value(GTK_RANGE(lensScale_), shown);
		gtk_widget_set_sensitive(lensScale_, live && hasFocus && manual);
		if (lensValueLabel_) {
			if (manual) {
				const std::string s = std::to_string(static_cast<int>(std::lround(manualLens)));
				setLabelIfChanged(lensValueLabel_, s.c_str());
			} else if (lensMeta > 0.5f) {
				const std::string s = std::to_string(static_cast<int>(std::lround(lensMeta)));
				setLabelIfChanged(lensValueLabel_, s.c_str());
			} else {
				setLabelIfChanged(lensValueLabel_, "—");
			}
		}
	}
	if (focusSummaryLabel_) {
		const std::string s = !hasFocus ? "Not supported" :
				      focusMode == FocusMode::Manual ? "Manual" : "Continuous";
		setLabelIfChanged(focusSummaryLabel_, s.c_str());
	}
	if (lensHelperLabel_)
		setLabelIfChanged(lensHelperLabel_,
				  focusMode == FocusMode::Manual ? "Raw lens DAC · 0–1023"
								 : "Current lens position · 0–1023");
	if (focusHelperLabel_) {
		std::string s;
		if (!hasFocus) {
			s = "Focus is not supported on this camera";
		} else if (focusMode == FocusMode::Manual) {
			s = "Manual focus";
		} else {
			std::string state;
			if (focusOncePending || focusMode == FocusMode::TriggerPending ||
			    focusMode == FocusMode::Triggered || afState == 1)
				state = "Scanning…";
			else if (afState == 0 || afState == 2 || afState == 3)
				state = afStateName(afState);
			s = state.empty() ? "Continuous" : "Continuous · " + state;
		}
		setLabelIfChanged(focusHelperLabel_, s.c_str());
	}

	/* exposure card */
	if (autoExposureSwitch_) {
		if (gtk_switch_get_active(GTK_SWITCH(autoExposureSwitch_)) != autoExposure)
			gtk_switch_set_active(GTK_SWITCH(autoExposureSwitch_), autoExposure);
		gtk_widget_set_sensitive(autoExposureSwitch_, live && hasExposure);
	}
	if (exposureSummaryLabel_) {
		const std::string s = !hasExposure ? "Not supported" :
				      autoExposure ? "Auto" : "Manual";
		setLabelIfChanged(exposureSummaryLabel_, s.c_str());
	}
	if (exposureHelperLabel_) {
		std::string s;
		if (!hasExposure) {
			s = "Exposure controls are not supported on this camera";
		} else if (autoExposure) {
			if (exposureMeta > 0) {
				char buf[64];
				snprintf(buf, sizeof(buf), "Auto · %s · %.1f× gain",
					 formatTimePanel(exposureMeta).c_str(),
					 gainMeta > 0.0f ? gainMeta : 1.0f);
				s = buf;
			} else {
				s = "Auto";
			}
		} else {
			s = "Manual";
		}
		setLabelIfChanged(exposureHelperLabel_, s.c_str());
	}
	if (exposureRangeLabel_) {
		const std::string s = "Log scale · " + formatLimit(exposureMin) + " – " +
				      formatLimit(exposureMax);
		setLabelIfChanged(exposureRangeLabel_, s.c_str());
	}
	if (exposureScale_) {
		const int shownUs = autoExposure
			? (exposureMeta > 0 ? std::max(exposureMin, std::min(exposureMax, exposureMeta))
					    : std::max(exposureMin, std::min(exposureMax, 10000)))
			: std::max(exposureMin, std::min(exposureMax, manualExposure));
		const double norm = exposureNorm(shownUs, exposureMin, exposureMax);
		if (std::abs(gtk_range_get_value(GTK_RANGE(exposureScale_)) - norm) > 0.0005)
			gtk_range_set_value(GTK_RANGE(exposureScale_), norm);
		gtk_widget_set_sensitive(exposureScale_, live && hasExposure && !autoExposure);
		if (exposureValueLabel_) {
			const std::string s = (autoExposure && exposureMeta <= 0)
				? "—" : formatTimePanel(shownUs);
			setLabelIfChanged(exposureValueLabel_, s.c_str());
		}
	}
	if (gainScale_) {
		const float shownGain = autoExposure
			? clampF(gainMeta > 0.0f ? gainMeta : 1.0f, gainMin, gainMax)
			: clampF(manualGain, gainMin, gainMax);
		if (std::abs(gtk_range_get_value(GTK_RANGE(gainScale_)) - shownGain) > 0.005)
			gtk_range_set_value(GTK_RANGE(gainScale_), shownGain);
		gtk_widget_set_sensitive(gainScale_, live && hasExposure && !autoExposure);
		if (gainValueLabel_) {
			char buf[32];
			snprintf(buf, sizeof(buf), "%.1f×", shownGain);
			setLabelIfChanged(gainValueLabel_, buf);
		}
	}

	/* image card */
	const std::string capsKey = std::string(hasContrast ? "1" : "0") + (hasGamma ? "1" : "0");
	if (capsKey != lastCapsKey_) {
		lastCapsKey_ = capsKey;
		if (contrastBlock_)
			gtk_widget_set_visible(contrastBlock_, hasContrast);
		if (gammaBlock_)
			gtk_widget_set_visible(gammaBlock_, hasGamma);
		if (imageCard_)
			gtk_widget_set_visible(imageCard_, hasContrast || hasGamma);
	}
	if (contrastScale_) {
		if (std::abs(gtk_range_get_value(GTK_RANGE(contrastScale_)) - contrast) > 0.0005)
			gtk_range_set_value(GTK_RANGE(contrastScale_), contrast);
		gtk_widget_set_sensitive(contrastScale_, live && hasContrast);
		if (contrastValueLabel_) {
			char buf[32];
			snprintf(buf, sizeof(buf), "%.2f", contrast);
			setLabelIfChanged(contrastValueLabel_, buf);
		}
	}
	if (gammaScale_) {
		if (std::abs(gtk_range_get_value(GTK_RANGE(gammaScale_)) - gamma) > 0.0005)
			gtk_range_set_value(GTK_RANGE(gammaScale_), gamma);
		gtk_widget_set_sensitive(gammaScale_, live && hasGamma);
		if (gammaValueLabel_) {
			char buf[32];
			snprintf(buf, sizeof(buf), "%.2f", gamma);
			setLabelIfChanged(gammaValueLabel_, buf);
		}
	}
	if (resetImageButton_) {
		const bool dirty = (hasContrast && std::abs(contrast - contrastDefault) > 0.0005f) ||
				   (hasGamma && std::abs(gamma - gammaDefault) > 0.0005f);
		gtk_widget_set_sensitive(resetImageButton_, live && dirty);
	}

	suppressUi_ = prevSuppress;
}

void CameraApp::showBanner(const std::string &text, bool error, bool retry)
{
	if (!bannerBox_)
		return;
	gtk_widget_remove_css_class(bannerBox_, "pipa-error");
	gtk_widget_remove_css_class(bannerBox_, "pipa-toast");
	gtk_widget_add_css_class(bannerBox_, error ? "pipa-error" : "pipa-toast");
	if (error)
		gtk_widget_add_css_class(bannerLabel_, "pipa-error-label");
	else
		gtk_widget_remove_css_class(bannerLabel_, "pipa-error-label");
	gtk_label_set_text(GTK_LABEL(bannerLabel_), text.c_str());
	gtk_widget_set_visible(bannerRetry_, error && retry);
	gtk_widget_set_visible(bannerBox_, TRUE);
}

void CameraApp::showToast(const std::string &text)
{
	if (bannerTimeoutId_) {
		g_source_remove(bannerTimeoutId_);
		bannerTimeoutId_ = 0;
	}
	showBanner(text, false, false);
	announce(text);
	bannerTimeoutId_ = g_timeout_add(1800, onBannerTimeout, this);
}

void CameraApp::showError(const std::string &text, bool retry)
{
	if (bannerTimeoutId_) {
		g_source_remove(bannerTimeoutId_);
		bannerTimeoutId_ = 0;
	}
	showBanner(text, true, retry);
	announce(text);
}

void CameraApp::hideBanner()
{
	if (bannerTimeoutId_) {
		g_source_remove(bannerTimeoutId_);
		bannerTimeoutId_ = 0;
	}
	if (bannerBox_)
		gtk_widget_set_visible(bannerBox_, FALSE);
}

gboolean CameraApp::onBannerTimeout(gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	self->bannerTimeoutId_ = 0;
	if (!self->destroyed_ && self->bannerBox_)
		gtk_widget_set_visible(self->bannerBox_, FALSE);
	return G_SOURCE_REMOVE;
}

void CameraApp::announce(const std::string &text)
{
	if (window_ && !destroyed_)
		gtk_accessible_announce(GTK_ACCESSIBLE(window_), text.c_str(),
					GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
}

void CameraApp::queueDialDraws()
{
	for (int i = 0; i < 3; i++)
		if (dialWidgets_[i])
			gtk_widget_queue_draw(GTK_WIDGET(dialWidgets_[i]));
}

bool CameraApp::animationsEnabled() const
{
	GtkWidget *w = window_;
	if (!w && app_)
		w = GTK_WIDGET(gtk_application_get_active_window(app_));
	GtkSettings *settings = w ? gtk_widget_get_settings(w) : gtk_settings_get_default();
	if (!settings)
		settings = gtk_settings_get_default();
	gboolean enabled = TRUE;
	if (settings)
		g_object_get(settings, "gtk-enable-animations", &enabled, NULL);
	return enabled != FALSE;
}

/* ---------- shutter drawing ---------- */

void CameraApp::startShutterAnim(ShutterAnim &anim, double target)
{
	if (std::abs(anim.to - target) < 0.001 && !anim.active) {
		anim.cur = target;
		anim.to = target;
		return;
	}
	anim.from = anim.cur;
	anim.to = target;
	if (!animationsEnabled()) {
		anim.cur = target;
		anim.active = false;
	} else {
		anim.startUs = g_get_monotonic_time();
		anim.active = true;
	}
	if (shutterArea_) {
		if (!shutterTickId_)
			shutterTickId_ = gtk_widget_add_tick_callback(shutterArea_, onShutterTick, this, nullptr);
		gtk_widget_queue_draw(shutterArea_);
	}
}

void CameraApp::onShutterStateChanged()
{
	if (!shutterButton_ || !shutterArea_)
		return;
	const bool enabled = gtk_widget_get_sensitive(shutterButton_);
	const GtkStateFlags flags = gtk_widget_get_state_flags(shutterButton_);
	const bool active = enabled && (flags & GTK_STATE_FLAG_ACTIVE);
	const bool prelight = enabled && (flags & GTK_STATE_FLAG_PRELIGHT);
	startShutterAnim(shutterAnimGap_, active ? 8.0 : 4.0);
	startShutterAnim(shutterAnimHover_, prelight ? 1.05 : 1.0);
	gtk_widget_queue_draw(shutterArea_);
}

gboolean CameraApp::onShutterTick(GtkWidget *widget, GdkFrameClock *clock, gpointer data)
{
	(void)clock;
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->destroyed_ || !self->shutterArea_) {
		self->shutterTickId_ = 0;
		return G_SOURCE_REMOVE;
	}
	const gint64 now = g_get_monotonic_time();
	bool any = false;
	ShutterAnim *anims[2] = { &self->shutterAnimGap_, &self->shutterAnimHover_ };
	for (ShutterAnim *anim : anims) {
		if (!anim->active)
			continue;
		const double t = clampD((now - anim->startUs) / 125000.0, 0.0, 1.0);
		const double ease = 1.0 - (1.0 - t) * (1.0 - t);
		anim->cur = anim->from + (anim->to - anim->from) * ease;
		if (t >= 1.0) {
			anim->cur = anim->to;
			anim->active = false;
		} else {
			any = true;
		}
	}
	gtk_widget_queue_draw(widget);
	if (!any) {
		self->shutterTickId_ = 0;
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

void CameraApp::snapshotShutter(GtkWidget *widget, PipaShutterState *st,
			      GtkSnapshot *snapshot, int width, int height)
{
	if (!shutterButton_ || !window_)
		return;
	const int sf = std::max(1, gtk_widget_get_scale_factor(widget));
	const bool enabled = gtk_widget_get_sensitive(shutterButton_);
	const bool focusVisible = gtk_widget_has_focus(shutterButton_) &&
				  gtk_window_get_focus_visible(GTK_WINDOW(window_));
	const int gapI = static_cast<int>(std::lround((enabled ? shutterAnimGap_.cur : 4.0) * 100.0));
	const int scaleI = static_cast<int>(std::lround((enabled ? shutterAnimHover_.cur : 1.0) * 1000.0));
	const std::string key = std::to_string(width) + "x" + std::to_string(height) + "@" +
		std::to_string(sf) + ":" + (enabled ? "1" : "0") + (focusVisible ? "1" : "0") +
		(videoMode_ ? "1" : "0") + (recording_.load() ? "1" : "0") + ":" +
		std::to_string(gapI) + ":" + std::to_string(scaleI);
	if (!st->cachedTex || st->cachedKey != key) {
		g_clear_object(&st->cachedTex);
		const int pw = width * sf;
		const int ph = height * sf;
		cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
		cairo_surface_set_device_scale(surf, sf, sf);
		cairo_t *cr = cairo_create(surf);
		drawShutter(nullptr, cr, width, height, this);
		cairo_destroy(cr);
		cairo_surface_flush(surf);
		const int stride = cairo_image_surface_get_stride(surf);
		const unsigned char *data = cairo_image_surface_get_data(surf);
		GBytes *bytes = g_bytes_new(data, static_cast<gsize>(stride) * ph);
		st->cachedTex = gdk_memory_texture_new(pw, ph, GDK_MEMORY_B8G8R8A8_PREMULTIPLIED, bytes, stride);
		g_bytes_unref(bytes);
		cairo_surface_destroy(surf);
		st->cachedKey = key;
	}
	if (st->cachedTex) {
		const graphene_rect_t bounds = GRAPHENE_RECT_INIT(0.0f, 0.0f,
			static_cast<float>(width), static_cast<float>(height));
		gtk_snapshot_append_texture(snapshot, st->cachedTex, &bounds);
	}
}

void CameraApp::drawShutter(GtkDrawingArea *, cairo_t *cr, int width, int height, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (!self->shutterButton_ || !self->window_)
		return;
	const double fullD = std::min(width, height);
	if (fullD <= 12.0)
		return;
	/* 4px transparent inset per side leaves room for hover and focus ring. */
	const double D = fullD - 8.0;
	const bool enabled = gtk_widget_get_sensitive(self->shutterButton_);
	const double cx = width / 2.0;
	const double cy = height / 2.0;
	const bool focusVisible = gtk_widget_has_focus(self->shutterButton_) &&
				  gtk_window_get_focus_visible(GTK_WINDOW(self->window_));
	const double border = std::min(D / 8.0, 4.0);
	const double scale = enabled ? self->shutterAnimHover_.cur : 1.0;
	const double gap = enabled ? self->shutterAnimGap_.cur : 4.0;
	const double alpha = enabled ? 1.0 : 0.35;

	cairo_save(cr);
	cairo_translate(cr, cx, cy);
	if (focusVisible) {
		cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.95);
		cairo_set_line_width(cr, 2.0);
		cairo_arc(cr, 0.0, 0.0, D / 2.0 + 3.0, 0.0, 2.0 * M_PI);
		cairo_stroke(cr);
	}
	cairo_scale(cr, scale, scale);
	cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, alpha);
	cairo_set_line_width(cr, border);
	cairo_arc(cr, 0.0, 0.0, D / 2.0 - border / 2.0, 0.0, 2.0 * M_PI);
	cairo_stroke(cr);
	const double innerR = D / 2.0 - border - gap;
	if (innerR > 0.0) {
		const bool video = self->videoMode_;
		const bool rec = self->recording_.load();
		if (!video) {
			cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, alpha);
			cairo_arc(cr, 0.0, 0.0, innerR, 0.0, 2.0 * M_PI);
			cairo_fill(cr);
		} else {
			cairo_set_source_rgba(cr, 1.0, 0.27, 0.23, alpha);
			if (!rec) {
				cairo_arc(cr, 0.0, 0.0, innerR, 0.0, 2.0 * M_PI);
				cairo_fill(cr);
			} else {
				const double side = innerR * 1.05;
				const double half = side / 2.0;
				const double r = side * 0.26;
				cairo_new_sub_path(cr);
				cairo_arc(cr, half - r, -half + r, r, -M_PI / 2.0, 0.0);
				cairo_arc(cr, half - r, half - r, r, 0.0, M_PI / 2.0);
				cairo_arc(cr, -half + r, half - r, r, M_PI / 2.0, M_PI);
				cairo_arc(cr, -half + r, -half + r, r, M_PI, 3.0 * M_PI / 2.0);
				cairo_close_path(cr);
				cairo_fill(cr);
			}
		}
	}
	cairo_restore(cr);
}

/* ---------- dial drawing ---------- */

void CameraApp::drawDialCairo(PipaDialState *st, cairo_t *cr, int W, int H)
{
	CameraApp *app = st->app;
	if (!app)
		return;
	const DialKind kind = static_cast<DialKind>(st->kind);
	const DialView view = app->dialView(kind);
	const bool compact = st->compact;
	const bool active = st->dragging;
	const double D = std::min(W, H);
	const double cx = W / 2.0;
	const double cy = H / 2.0;
	const double R = compact ? 22.0 : 27.0;
	const double trackW = compact ? 2.5 : 3.0;
	const double activeW = active ? (compact ? 4.5 : 5.0) : 3.0;
	const double knobR = (compact ? 3.5 : 4.2) * (active ? 1.28 : 1.0);
	const double flashExtra = compact ? 5.0 : 7.0;
	const double labelPx = compact ? 7.0 : 8.0;
	/* Reserve margin for the press animation: the ring group is drawn at
	 * animScale * fit so even the 1.12x press scale (with the enlarged knob
	 * and active stroke) stays inside the allocation. */
	const double knobMax = (compact ? 3.5 : 4.2) * 1.28;
	const double strokeMax = compact ? 4.5 : 5.0;
	const double maxOuter = R + std::max(knobMax, strokeMax / 2.0);
	const double avail = D / 2.0 - 0.5;
	const double fit = std::min(1.0, avail / (kDialPressScale * maxOuter));
	const double drawScale = std::max(1.0, st->animScale) * fit;

	PangoLayout *layout = pango_cairo_create_layout(cr);
	PangoFontDescription *fd = pango_font_description_from_string("Sans");
	PangoAttrList *attrs = pango_attr_list_new();
	pango_attr_list_insert(attrs, pango_attr_font_features_new("tnum 1"));

	cairo_save(cr);
	cairo_translate(cr, cx, cy);
	cairo_scale(cr, drawScale, drawScale);

	if (!view.enabled) {
		cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.14);
		cairo_set_line_width(cr, trackW);
		cairo_arc(cr, 0.0, 0.0, R, 0.0, 2.0 * M_PI);
		cairo_stroke(cr);
		cairo_save(cr);
		cairo_translate(cr, -cx, -cy);
		const double npx = compact ? 10.0 : 11.0;
		pango_font_description_set_absolute_size(fd, npx * PANGO_SCALE);
		pango_font_description_set_weight(fd, PANGO_WEIGHT_SEMIBOLD);
		pango_layout_set_font_description(layout, fd);
		pango_layout_set_attributes(layout, attrs);
		pango_layout_set_text(layout, "N/A", -1);
		int lw = 0, lh = 0;
		pango_layout_get_pixel_size(layout, &lw, &lh);
		cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.34);
		cairo_move_to(cr, cx - lw / 2.0, cy - lh / 2.0);
		pango_cairo_show_layout(cr, layout);
		cairo_restore(cr);
	} else {
		/* Center button disc: makes the tap-for-auto target visible. */
		cairo_arc(cr, 0.0, 0.0, R - 5.0, 0.0, 2.0 * M_PI);
		const double discAlpha = ((st->pressed && !st->dragging) ? 0.42 : 0.26) +
					 0.22 * st->animFlash;
		cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, std::min(0.7, discAlpha));
		cairo_fill(cr);
		/* track */
		const double trackAlpha = st->hover ? 0.36 : 0.28;
		cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, trackAlpha);
		cairo_set_line_width(cr, trackW);
		cairo_arc(cr, 0.0, 0.0, R, 0.0, 2.0 * M_PI);
		cairo_stroke(cr);
		/* active arc + knob; dragging brightens and thickens both */
		const double arcAlpha = active ? 1.0 : (view.autoMode ? 0.55 : 1.0);
		const double startAngle = 135.0 * M_PI / 180.0;
		const double sweep = 270.0 * M_PI / 180.0 * view.norm;
		cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, arcAlpha);
		cairo_set_line_width(cr, activeW);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		if (sweep > 0.0001) {
			cairo_arc(cr, 0.0, 0.0, R, startAngle, startAngle + sweep);
			cairo_stroke(cr);
		}
		const double knobAngle = startAngle + sweep;
		const double kx = R * std::cos(knobAngle);
		const double ky = R * std::sin(knobAngle);
		cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, active ? 1.0 : arcAlpha);
		cairo_arc(cr, kx, ky, knobR, 0.0, 2.0 * M_PI);
		cairo_fill(cr);

		/* center-tap flash: expanding ring that fades out */
		if (st->animFlash > 0.01) {
			const double f = st->animFlash;
			const double ringR = std::min(R + (1.0 - f) * flashExtra,
						      avail / drawScale - 1.0);
			cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.55 * f);
			cairo_set_line_width(cr, 2.0);
			cairo_arc(cr, 0.0, 0.0, ringR, 0.0, 2.0 * M_PI);
			cairo_stroke(cr);
		}

		/* center text (badge + value) */
		cairo_save(cr);
		cairo_translate(cr, -cx, -cy);
		const double badgePx = compact ? 7.0 : 8.0;
		const double valuePx = compact ? 12.0 : 14.0;
		PangoLayout *bl = pango_cairo_create_layout(cr);
		pango_font_description_set_absolute_size(fd, badgePx * PANGO_SCALE);
		pango_font_description_set_weight(fd, PANGO_WEIGHT_BOLD);
		pango_layout_set_font_description(bl, fd);
		pango_layout_set_attributes(bl, attrs);
		pango_layout_set_text(bl, view.badge.c_str(), -1);
		int bw = 0, bh = 0;
		pango_layout_get_pixel_size(bl, &bw, &bh);
		PangoLayout *vl = pango_cairo_create_layout(cr);
		pango_font_description_set_absolute_size(fd, valuePx * PANGO_SCALE);
		pango_font_description_set_weight(fd, PANGO_WEIGHT_SEMIBOLD);
		pango_layout_set_font_description(vl, fd);
		pango_layout_set_attributes(vl, attrs);
		pango_layout_set_text(vl, view.value.c_str(), -1);
		int vw = 0, vh = 0;
		pango_layout_get_pixel_size(vl, &vw, &vh);
		const double total = bh + 1.0 + vh;
		const double top = cy - total / 2.0;
		cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 1.0);
		cairo_move_to(cr, cx - bw / 2.0, top);
		pango_cairo_show_layout(cr, bl);
		cairo_move_to(cr, cx - vw / 2.0, top + bh + 1.0);
		pango_cairo_show_layout(cr, vl);
		g_object_unref(bl);
		g_object_unref(vl);
		cairo_restore(cr);
	}

	cairo_restore(cr);

	/* Always-visible ring name so each dial is identifiable at a glance.
	 * Caption and focus ring stay outside the press scale so neither can
	 * clip at 1.12x. */
	const char *caption = kind == DialKind::Focus ? "Focus" :
			      kind == DialKind::Exposure ? "Exposure" : "Zoom";
	pango_font_description_set_absolute_size(fd, labelPx * PANGO_SCALE);
	pango_font_description_set_weight(fd, PANGO_WEIGHT_MEDIUM);
	pango_layout_set_font_description(layout, fd);
	pango_layout_set_attributes(layout, attrs);
	pango_layout_set_text(layout, caption, -1);
	int cw = 0, ch = 0;
	pango_layout_get_pixel_size(layout, &cw, &ch);
	cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.62);
	cairo_move_to(cr, cx - cw / 2.0, H - ch - 1.0);
	pango_cairo_show_layout(cr, layout);

	/* keyboard focus-visible ring */
	if (st->widget && gtk_widget_has_focus(st->widget) && app->window_ &&
	    gtk_window_get_focus_visible(GTK_WINDOW(app->window_))) {
		cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.95);
		cairo_set_line_width(cr, 2.0);
		cairo_arc(cr, cx, cy, D / 2.0 - 2.0, 0.0, 2.0 * M_PI);
		cairo_stroke(cr);
	}
	pango_attr_list_unref(attrs);
	pango_font_description_free(fd);
	g_object_unref(layout);
}

void CameraApp::snapshotPreview(GtkSnapshot *snapshot, int width, int height)
{
	const graphene_rect_t viewport = GRAPHENE_RECT_INIT(0.0f, 0.0f,
							   static_cast<float>(width),
							   static_cast<float>(height));
	const GdkRGBA black = { 0.0f, 0.0f, 0.0f, 1.0f };
	gtk_snapshot_append_color(snapshot, &black, &viewport);
	if (width <= 0 || height <= 0)
		return;

	int frameWidth = 0;
	int frameHeight = 0;
	uint8_t *pixels = nullptr;
	GdkTexture *texture = nullptr;
	int steps = 0;
	bool mirror = false;
	float zoom = 1.0f;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		displaySlot_ = activeSlot_;
		FrameData &frame = frameSlots_[displaySlot_];
		frameWidth = frame.width;
		frameHeight = frame.height;
		if (frame.dmabufTex)
			texture = GDK_TEXTURE(g_object_ref(frame.dmabufTex));
		else
			pixels = frame.pixels.empty() ? nullptr : frame.pixels.data();
		steps = ((rotationSteps_ % 4) + 4) % 4;
		mirror = frontCamera_;
		zoom = zoom_;
	}
	if ((!texture && !pixels) || frameWidth <= 0 || frameHeight <= 0) {
		if (texture)
			g_object_unref(texture);
		return;
	}
	viewfinderDraws_++;

	if (!texture) {
		const gsize bytesSize = static_cast<gsize>(frameWidth) * frameHeight * 4;
		GBytes *bytes = g_bytes_new_static(pixels, bytesSize);
		texture = gdk_memory_texture_new(frameWidth, frameHeight,
						 GDK_MEMORY_B8G8R8X8, bytes,
						 frameWidth * 4);
		g_bytes_unref(bytes);
		if (!texture)
			return;
	}

	const double rotW = (steps & 1) ? frameHeight : frameWidth;
	const double rotH = (steps & 1) ? frameWidth : frameHeight;
	const double baseScale = fitPreview_ ? std::min(width / rotW, height / rotH)
					     : std::max(width / rotW, height / rotH);
	const double scale = baseScale * zoom;

	gtk_snapshot_save(snapshot);
	gtk_snapshot_push_clip(snapshot, &viewport);
	const graphene_point_t center = GRAPHENE_POINT_INIT(width / 2.0f, height / 2.0f);
	gtk_snapshot_translate(snapshot, &center);
	if (mirror)
		gtk_snapshot_scale(snapshot, -1.0f, 1.0f);
	gtk_snapshot_scale(snapshot, static_cast<float>(scale), static_cast<float>(scale));
	if (steps != 0)
		gtk_snapshot_rotate(snapshot, 90.0f * steps);
	const graphene_rect_t bounds = GRAPHENE_RECT_INIT(
		-frameWidth / 2.0f, -frameHeight / 2.0f,
		static_cast<float>(frameWidth), static_cast<float>(frameHeight));
	gtk_snapshot_append_texture(snapshot, texture, &bounds);
	gtk_snapshot_pop(snapshot);
	gtk_snapshot_restore(snapshot);
	g_object_unref(texture);
}
gboolean CameraApp::onPreviewTick(GtkWidget *, GdkFrameClock *, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->destroyed_ || !self->viewfinder_)
		return G_SOURCE_CONTINUE;
	const bool frozen = g_get_monotonic_time() < self->panelScrollQuietUntilUs_;
	bool newFrame = false;
	{
		std::lock_guard<std::mutex> lock(self->mutex_);
		const uint64_t seq = self->frameSlots_[self->activeSlot_].sequence;
		/* Leave displayedSequence_ untouched while frozen so the newest
		 * frame is drawn as soon as scrolling stops. */
		if (!frozen && seq != 0 && seq != self->displayedSequence_) {
			self->displayedSequence_ = seq;
			newFrame = true;
		}
	}
	if (newFrame)
		gtk_widget_queue_draw(self->viewfinder_);
	return G_SOURCE_CONTINUE;
}

/* ---------- capture ---------- */

CameraApp::CaptureResult CameraApp::capturePhoto(const std::string &overridePath)
{
	CaptureResult result;
	if (!streaming_ || saving_) {
		g_printerr("pipa-camera-app: capture ignored (not streaming or busy)\n");
		return result;
	}
	FrameData snapshot;
	int rotSteps = 0;
	float zoom = 1.0f;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		const FrameData &frame = frameSlots_[activeSlot_];
		if (frame.sequence == 0 || (frame.pixels.empty() && !frame.mappedPtr)) {
			showError("No frame to capture", false);
			return result;
		}
		snapshot = frame;
		if (snapshot.pixels.empty() && frame.mappedPtr) {
			snapshot.pixels.resize(static_cast<size_t>(frame.width) * frame.height * 4);
			const uint8_t *msrc = static_cast<const uint8_t *>(frame.mappedPtr);
			for (int y = 0; y < frame.height; y++)
				memcpy(snapshot.pixels.data() + static_cast<size_t>(y) * frame.width * 4,
				       msrc + static_cast<size_t>(y) * frame.stride,
				       static_cast<size_t>(frame.width) * 4);
		}
		rotSteps = ((rotationSteps_ % 4) + 4) % 4;
		zoom = quantizeZoom(zoom_);
	}
	triggerStillFlash(snapshot);
	saving_ = true;
	updateControlSensitivity();

	const int W = snapshot.width;
	const int H = snapshot.height;
	const int rotW = (rotSteps & 1) ? H : W;
	const int rotH = (rotSteps & 1) ? W : H;
	auto clampEven = [](int value, int limit) {
		value = std::max(1, std::min(limit, value));
		if (value > 1 && (value & 1) && (limit % 2 == 0))
			value--;
		return value;
	};
	const int srcW = clampEven(static_cast<int>(std::lround(rotW / zoom)), rotW);
	const int srcH = clampEven(static_cast<int>(std::lround(rotH / zoom)), rotH);
	const int outW = rotW;
	const int outH = rotH;

	GdkPixbuf *pixbuf = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, outW, outH);
	if (!pixbuf) {
		saving_ = false;
		updateControlSensitivity();
		showError("Failed to allocate image", false);
		return result;
	}
	const int rowstride = gdk_pixbuf_get_rowstride(pixbuf);
	guchar *dst = gdk_pixbuf_get_pixels(pixbuf);
	const uint8_t *src = snapshot.pixels.data();
	const int srcStride = W * 4;
	const double cropX0 = (rotW - srcW) / 2.0;
	const double cropY0 = (rotH - srcH) / 2.0;
	const double scaleX = static_cast<double>(srcW) / outW;
	const double scaleY = static_cast<double>(srcH) / outH;

	auto sample = [&](double fx, double fy, double &r, double &g, double &b) {
		fx = clampD(fx, 0.0, W - 1.0);
		fy = clampD(fy, 0.0, H - 1.0);
		const int x0 = static_cast<int>(std::floor(fx));
		const int y0 = static_cast<int>(std::floor(fy));
		const int x1 = std::min(x0 + 1, W - 1);
		const int y1 = std::min(y0 + 1, H - 1);
		const double tx = fx - x0;
		const double ty = fy - y0;
		const uint8_t *p00 = src + static_cast<size_t>(y0) * srcStride + x0 * 4;
		const uint8_t *p10 = src + static_cast<size_t>(y0) * srcStride + x1 * 4;
		const uint8_t *p01 = src + static_cast<size_t>(y1) * srcStride + x0 * 4;
		const uint8_t *p11 = src + static_cast<size_t>(y1) * srcStride + x1 * 4;
		const double w00 = (1.0 - tx) * (1.0 - ty);
		const double w10 = tx * (1.0 - ty);
		const double w01 = (1.0 - tx) * ty;
		const double w11 = tx * ty;
		/* XRGB8888 little-endian: B,G,R,X */
		r = w00 * p00[2] + w10 * p10[2] + w01 * p01[2] + w11 * p11[2];
		g = w00 * p00[1] + w10 * p10[1] + w01 * p01[1] + w11 * p11[1];
		b = w00 * p00[0] + w10 * p10[0] + w01 * p01[0] + w11 * p11[0];
	};

	if (rotSteps == 0 && srcW == outW && srcH == outH) {
		/* exact 1:1 copy at zoom 1.0, no rotation */
		for (int y = 0; y < outH; y++) {
			const uint8_t *rowSrc = src + static_cast<size_t>(y) * srcStride;
			guchar *row = dst + static_cast<size_t>(y) * rowstride;
			for (int x = 0; x < outW; x++) {
				row[x * 3 + 0] = rowSrc[x * 4 + 2];
				row[x * 3 + 1] = rowSrc[x * 4 + 1];
				row[x * 3 + 2] = rowSrc[x * 4 + 0];
			}
		}
	} else {
		for (int oy = 0; oy < outH; oy++) {
			const double cy = cropY0 + (oy + 0.5) * scaleY - 0.5;
			guchar *row = dst + static_cast<size_t>(oy) * rowstride;
			for (int ox = 0; ox < outW; ox++) {
				const double cx = cropX0 + (ox + 0.5) * scaleX - 0.5;
				double sx = 0.0, sy = 0.0;
				switch (rotSteps) {
				case 0: sx = cx; sy = cy; break;
				case 1: sx = cy; sy = (H - 1) - cx; break;       /* 90 CW */
				case 2: sx = (W - 1) - cx; sy = (H - 1) - cy; break;
				default: sx = (W - 1) - cy; sy = cx; break;     /* 270 CW */
				}
				double r = 0.0, g = 0.0, b = 0.0;
				sample(sx, sy, r, g, b);
				row[ox * 3 + 0] = static_cast<guchar>(clampD(std::lround(r), 0, 255));
				row[ox * 3 + 1] = static_cast<guchar>(clampD(std::lround(g), 0, 255));
				row[ox * 3 + 2] = static_cast<guchar>(clampD(std::lround(b), 0, 255));
			}
		}
	}

	std::string path;
	if (!overridePath.empty()) {
		path = overridePath;
		char *dir = g_path_get_dirname(path.c_str());
		g_mkdir_with_parents(dir, 0755);
		g_free(dir);
	} else {
		const char *pictures = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
		std::string dir = pictures ? pictures : (std::string(g_get_home_dir()) + "/Pictures");
		dir += "/Camera";
		g_mkdir_with_parents(dir.c_str(), 0755);
		struct timespec now;
		clock_gettime(CLOCK_REALTIME, &now);
		struct tm tm;
		localtime_r(&now.tv_sec, &tm);
		char stamp[48];
		strftime(stamp, sizeof(stamp), "%Y-%m-%d %H-%M-%S", &tm);
		snprintf(stamp + strlen(stamp), sizeof(stamp) - strlen(stamp), ".%03ld",
			 now.tv_nsec / 1000000);
		char settings[128];
		snprintf(settings, sizeof(settings), "%s %ux%u e%.1fms g%.2fx z%.1fx",
			 frontCamera_ ? "front" : "back",
			 frameWidth_ > 0 ? static_cast<unsigned>(frameWidth_) : 0u,
			 frameHeight_ > 0 ? static_cast<unsigned>(frameHeight_) : 0u,
			 snapshot.exposureTime / 1000.0,
			 snapshot.analogueGain, zoom);
		std::string base = dir + "/Pipa Camera " + stamp + " " + settings;
		path = base + ".png";
		for (int suffix = 1; g_file_test(path.c_str(), G_FILE_TEST_EXISTS); suffix++)
			path = base + "-" + std::to_string(suffix) + ".png";
	}

	GError *error = nullptr;
	char expBuf[32], gainBuf[32], lensBuf[32], zoomBuf[32], resBuf[48];
	snprintf(expBuf, sizeof(expBuf), "%d", snapshot.exposureTime);
	snprintf(gainBuf, sizeof(gainBuf), "%.3f", snapshot.analogueGain);
	snprintf(lensBuf, sizeof(lensBuf), "%.1f", snapshot.lensPosition);
	snprintf(zoomBuf, sizeof(zoomBuf), "%.1f", zoom);
	snprintf(resBuf, sizeof(resBuf), "%dx%d", W, H);
	char *metaKeys[] = { const_cast<char *>("tEXt::ExposureTime"),
			     const_cast<char *>("tEXt::AnalogueGain"),
			     const_cast<char *>("tEXt::LensPosition"),
			     const_cast<char *>("tEXt::Zoom"),
			     const_cast<char *>("tEXt::Camera"),
			     const_cast<char *>("tEXt::Resolution"),
			     nullptr };
	char *metaVals[] = { expBuf, gainBuf, lensBuf, zoomBuf,
			     const_cast<char *>(frontCamera_ ? "front" : "back"),
			     resBuf, nullptr };
	bool saved = gdk_pixbuf_savev(pixbuf, path.c_str(), "png", metaKeys, metaVals, &error);
	if (!saved) {
		/* Some gdk-pixbuf builds reject unknown save options; retry bare. */
		g_clear_error(&error);
		saved = gdk_pixbuf_save(pixbuf, path.c_str(), "png", &error, NULL);
	}
	if (!saved) {
		const std::string message = std::string("Save failed: ") +
					    (error ? error->message : "unknown");
		g_clear_error(&error);
		g_object_unref(pixbuf);
		saving_ = false;
		updateControlSensitivity();
		showError(message, false);
		g_printerr("pipa-camera-app: capture failed: %s\n", message.c_str());
		return result;
	}
	g_object_unref(pixbuf);
	result.ok = true;
	result.srcW = srcW;
	result.srcH = srcH;
	result.outW = outW;
	result.outH = outH;
	lastCapture_ = result;
	lastCaptureRotationSteps_ = rotSteps;
	lastSavedPath_ = path;
	saving_ = false;
	updateControlSensitivity();
	g_printerr("pipa-camera-app: capture zoom=%.1f src=%dx%d out=%dx%d saved=%s\n",
		   zoom, srcW, srcH, outW, outH, path.c_str());
	showToast("Photo saved");
	return result;
}

/* ---------- video recording ---------- */

std::string CameraApp::picturesCameraDir() const
{
	const char *pictures = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
	std::string dir = pictures ? pictures : (std::string(g_get_home_dir()) + "/Pictures");
	dir += "/Camera";
	return dir;
}

void CameraApp::startVideoRecording()
{
	if (!streaming_ || recording_.load() || recordingBusy_ || uiMode_ != UiMode::Streaming)
		return;
	int W = 0;
	int H = 0;
	int steps = 0;
	float zoom = 1.0f;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		const FrameData &frame = frameSlots_[activeSlot_];
		W = frame.width > 0 ? frame.width : frameWidth_;
		H = frame.height > 0 ? frame.height : frameHeight_;
		steps = ((rotationSteps_ % 4) + 4) % 4;
		zoom = quantizeZoom(zoom_);
	}
	if (W <= 0 || H <= 0)
		return;
	const int fpsOpt = kFpsOptions[selectedFpsIndex_];
	const int recFps = std::max(1, std::min(fpsOpt, 30));
	const int recEveryN = std::max(1, fpsOpt / recFps);

	const std::string dir = picturesCameraDir();
	g_mkdir_with_parents(dir.c_str(), 0755);
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	struct tm tm;
	localtime_r(&now.tv_sec, &tm);
	char stamp[64];
	strftime(stamp, sizeof(stamp), "%Y-%m-%d %H-%M-%S", &tm);
	snprintf(stamp + strlen(stamp), sizeof(stamp) - strlen(stamp), ".%03ld",
		 now.tv_nsec / 1000000);
	const std::string base = dir + "/Pipa Video " + stamp;
	std::string path = base + ".mp4";
	for (int suffix = 1; g_file_test(path.c_str(), G_FILE_TEST_EXISTS); suffix++)
		path = base + "-" + std::to_string(suffix) + ".mp4";

	const int rotW = (steps & 1) ? H : W;
	const int rotH = (steps & 1) ? W : H;
	std::string filters;
	if (steps == 1)
		filters = "transpose=1";
	else if (steps == 2)
		filters = "hflip,vflip";
	else if (steps == 3)
		filters = "transpose=2";
	if (zoom > 1.001f) {
		int cropW = static_cast<int>(std::lround(rotW / zoom));
		int cropH = static_cast<int>(std::lround(rotH / zoom));
		cropW = std::max(2, cropW & ~1);
		cropH = std::max(2, cropH & ~1);
		if (!filters.empty())
			filters += ",";
		filters += "crop=" + std::to_string(cropW) + ":" + std::to_string(cropH) +
			   ",scale=" + std::to_string(rotW) + ":" + std::to_string(rotH) +
			   ":flags=bilinear";
	}
	std::vector<std::string> args = {
		"ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
		"-f", "rawvideo", "-pixel_format", "bgra",
		"-video_size", std::to_string(W) + "x" + std::to_string(H),
		"-framerate", std::to_string(recFps), "-i", "pipe:0",
	};
	if (!filters.empty()) {
		args.push_back("-vf");
		args.push_back(filters);
	}
	for (const char *arg : { "-an", "-c:v", "libx264", "-preset", "ultrafast",
				 "-crf", "23", "-pix_fmt", "yuv420p", "-movflags", "+faststart" })
		args.emplace_back(arg);
	args.push_back(path);
	std::vector<char *> argv;
	for (std::string &arg : args)
		argv.push_back(arg.data());
	argv.push_back(nullptr);

	GError *error = nullptr;
	GPid pid = -1;
	gint inFd = -1;
	const gboolean spawned = g_spawn_async_with_pipes(
		nullptr, argv.data(), nullptr,
		static_cast<GSpawnFlags>(G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD),
		nullptr, nullptr, &pid, &inFd, nullptr, nullptr, &error);
	if (!spawned || inFd < 0) {
		const std::string msg = std::string("Failed to start video recorder") +
					(error ? std::string(": ") + error->message : "");
		g_clear_error(&error);
		showError(msg, false);
		g_printerr("pipa-camera-app: %s\n", msg.c_str());
		if (pid > 0)
			waitpid(pid, nullptr, WNOHANG);
		return;
	}
	const int fdFlags = fcntl(inFd, F_GETFL, 0);
	if (fdFlags >= 0)
		fcntl(inFd, F_SETFL, fdFlags | O_NONBLOCK);

	recPid_ = pid;
	recInputFd_ = inFd;
	recPath_ = path;
	recWidth_ = W;
	recHeight_ = H;
	recFps_ = recFps;
	recRotSteps_ = steps;
	recFramesWritten_.store(0);
	recWriteFailed_.store(false);
	recStartUs_ = g_get_monotonic_time();
	{
		std::lock_guard<std::mutex> lock(recMutex_);
		recQueue_.clear();
		recEveryN_ = recEveryN;
		recFrameCounter_ = 0;
		recGen_++;
		recThreadRunning_.store(true);
	}
	recordingBusy_ = false;
	recording_.store(true);
	recThread_ = std::thread(&CameraApp::recordingWriterLoop, this);
	if (!destroyed_) {
		updateControlSensitivity();
		refreshStatusPill();
		refreshUiFromState();
		onShutterStateChanged();
	}
	g_printerr("pipa-camera-app: video start path=%s input=%dx%d fps=%d filter=%s\n",
		   path.c_str(), W, H, recFps_, filters.c_str());
}

struct RecorderErrorPayload {
	CameraApp *app;
	uint64_t gen;
};

static void freeRecorderErrorPayload(gpointer data)
{
	delete static_cast<RecorderErrorPayload *>(data);
}

gboolean CameraApp::onRecorderErrorIdle(gpointer data)
{
	RecorderErrorPayload *payload = static_cast<RecorderErrorPayload *>(data);
	CameraApp *self = payload->app;
	bool current = false;
	{
		std::lock_guard<std::mutex> lock(self->recMutex_);
		current = payload->gen == self->recGen_;
	}
	if (!self->destroyed_ && self->recording_.load() && current)
		self->stopVideoRecording(true);
	return G_SOURCE_REMOVE;
}

void CameraApp::recordingWriterLoop()
{
	bool writeFailed = false;
	while (true) {
		std::vector<uint8_t> frame;
		{
			std::unique_lock<std::mutex> lock(recMutex_);
			recCv_.wait(lock, [this] {
				return !recQueue_.empty() || !recThreadRunning_.load();
			});
			if (recQueue_.empty()) {
				if (!recThreadRunning_.load())
					break;
				continue;
			}
			frame = std::move(recQueue_.front());
			recQueue_.pop_front();
		}
		/* Always finish writing the whole frame so ffmpeg never sees a truncated packet. */
		const uint8_t *ptr = frame.data();
		size_t left = frame.size();
		while (left > 0) {
			const ssize_t n = write(recInputFd_, ptr, left);
			if (n > 0) {
				ptr += n;
				left -= static_cast<size_t>(n);
				continue;
			}
			if (n < 0 && errno == EINTR)
				continue;
			if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
				struct pollfd pfd = { recInputFd_, POLLOUT, 0 };
				poll(&pfd, 1, 50);
				continue;
			}
			writeFailed = true;
			recThreadRunning_.store(false);
			break;
		}
		if (left == 0)
			recFramesWritten_.fetch_add(1);
		if (writeFailed)
			break;
	}
	if (recInputFd_ >= 0) {
		close(recInputFd_);
		recInputFd_ = -1;
	}
	if (writeFailed) {
		recWriteFailed_.store(true);
		uint64_t gen = 0;
		{
			std::lock_guard<std::mutex> lock(recMutex_);
			gen = recGen_;
		}
		GSource *src = g_idle_source_new();
		g_source_set_callback(src, onRecorderErrorIdle,
				      new RecorderErrorPayload{ this, gen },
				      freeRecorderErrorPayload);
		g_source_attach(src, nullptr);
		g_source_unref(src);
	}
}

void CameraApp::stopVideoRecording(bool announce)
{
	const bool wasActive = recording_.load() || recThread_.joinable() || recPid_ > 0;
	if (!wasActive) {
		recordingBusy_ = false;
		return;
	}
	recordingBusy_ = true;
	recording_.store(false);
	{
		std::unique_lock<std::mutex> lock(recMutex_);
		recThreadRunning_.store(false);
		recQueue_.clear();
		recCallbackCv_.wait(lock, [this] { return recInFlightCallbacks_ == 0; });
	}
	recCv_.notify_all();
	if (recThread_.joinable())
		recThread_.join();
	bool exited = false;
	int status = 0;
	if (recPid_ > 0) {
		for (int i = 0; i < 800; i++) {
			const pid_t r = waitpid(recPid_, &status, WNOHANG);
			if (r == recPid_) {
				exited = true;
				break;
			}
			if (r < 0)
				break;
			usleep(10000);
		}
		if (!exited) {
			kill(recPid_, SIGTERM);
			for (int i = 0; i < 100; i++) {
				const pid_t r = waitpid(recPid_, &status, WNOHANG);
				if (r == recPid_) {
					exited = true;
					break;
				}
				usleep(10000);
			}
			if (!exited) {
				kill(recPid_, SIGKILL);
				waitpid(recPid_, &status, 0);
			}
		}
		recPid_ = -1;
	}
	struct stat st;
	const bool ok = !recWriteFailed_.load() && exited && WIFEXITED(status) &&
			WEXITSTATUS(status) == 0 && stat(recPath_.c_str(), &st) == 0 && st.st_size > 0;
	const std::string path = recPath_;
	const uint64_t frames = recFramesWritten_.load();
	recPath_.clear();
	{
		std::lock_guard<std::mutex> lock(mutex_);
		rotationSteps_ = rotationStepsForWl(wlTransform_, frontCamera_);
	}
	recordingBusy_ = false;
	if (!destroyed_) {
		if (ok)
			lastSavedPath_ = path;
		if (announce) {
			if (ok)
				showToast("Video saved");
			else
				showError("Video save failed", false);
		}
		refreshStatusPill();
		refreshUiFromState();
		onShutterStateChanged();
	}
	g_printerr("pipa-camera-app: video stop path=%s frames=%llu ok=%d\n",
		   path.c_str(), static_cast<unsigned long long>(frames), ok ? 1 : 0);
}

void CameraApp::openGallery()
{
	if (recording_.load())
		return;
	const std::string dir = picturesCameraDir();
	g_mkdir_with_parents(dir.c_str(), 0755);
	std::string target = lastSavedPath_;
	if (target.empty() || !g_file_test(target.c_str(), G_FILE_TEST_IS_REGULAR)) {
		target.clear();
		time_t newest = 0;
		GDir *d = g_dir_open(dir.c_str(), 0, nullptr);
		if (d) {
			const char *name = nullptr;
			while ((name = g_dir_read_name(d)) != nullptr) {
				const std::string p = dir + "/" + name;
				if (!recPath_.empty() && p == recPath_)
					continue;
				struct stat st;
				if (stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
				    st.st_mtime > newest) {
					newest = st.st_mtime;
					target = p;
				}
			}
			g_dir_close(d);
		}
	}
	const std::string launchPath = target.empty() ? dir : target;
	GFile *file = g_file_new_for_path(launchPath.c_str());
	char *uri = g_file_get_uri(file);
	GError *error = nullptr;
	const gboolean ok = g_app_info_launch_default_for_uri(uri, nullptr, &error);
	if (!ok) {
		const std::string msg = std::string("Could not open gallery") +
					(error ? std::string(": ") + error->message : "");
		g_clear_error(&error);
		showError(msg, false);
	}
	g_free(uri);
	g_object_unref(file);
	g_printerr("pipa-camera-app: gallery open path=%s ok=%d\n", launchPath.c_str(), ok ? 1 : 0);
}
void CameraApp::syncModeButtons()
{
	if (!modeToggle_)
		return;
	modeSync_ = true;
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(modeToggle_), videoMode_);
	modeSync_ = false;
	const bool enabled = streaming_ && uiMode_ == UiMode::Streaming && !recording_.load();
	gtk_widget_set_sensitive(modeToggle_, enabled);
	if (modeIcon_)
		gtk_image_set_from_icon_name(GTK_IMAGE(modeIcon_),
					     videoMode_ ? "camera-video-symbolic"
							: "camera-photo-symbolic");
	if (modeLabel_)
		gtk_label_set_text(GTK_LABEL(modeLabel_), videoMode_ ? "Video" : "Photo");
	if (modeRecDot_)
		gtk_widget_set_visible(modeRecDot_, videoMode_);
	const char *label = videoMode_ ? "Video mode" : "Photo mode";
	const char *tooltip = videoMode_ ? "Switch to Photo mode" : "Switch to Video mode";
	gtk_widget_set_tooltip_text(modeToggle_, tooltip);
	gtk_accessible_update_property(GTK_ACCESSIBLE(modeToggle_),
				       GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
}

void CameraApp::setVideoMode(bool on)
{
	if (recording_.load())
		return;
	if (videoMode_ == on) {
		syncModeButtons();
		return;
	}
	videoMode_ = on;
	syncModeButtons();
	if (!destroyed_) {
		onShutterStateChanged();
		refreshStatusPill();
		refreshUiFromState();
	}
}

void CameraApp::startTestRecordIfRequested()
{
	if (testRecordMs_ > 0)
		testRecordStartId_ = g_timeout_add(1500, onTestRecordStart, this);
}

gboolean CameraApp::onTestRecordStart(gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	self->testRecordStartId_ = 0;
	if (self->destroyed_)
		return G_SOURCE_REMOVE;
	self->videoMode_ = true;
	self->syncModeButtons();
	self->startVideoRecording();
	if (!self->recording_.load()) {
		g_printerr("pipa-camera-app: test record failed to start\n");
		if (self->window_)
			gtk_window_close(GTK_WINDOW(self->window_));
		return G_SOURCE_REMOVE;
	}
	self->testRecordStopId_ = g_timeout_add(self->testRecordMs_, onTestRecordStop, self);
	return G_SOURCE_REMOVE;
}

gboolean CameraApp::onTestRecordStop(gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	self->testRecordStopId_ = 0;
	if (self->destroyed_)
		return G_SOURCE_REMOVE;
	self->stopVideoRecording(true);
	if (self->recWriteFailed_.load())
		self->smokeOk_ = false;
	if (self->window_)
		gtk_window_close(GTK_WINDOW(self->window_));
	return G_SOURCE_REMOVE;
}

/* ---------- orientation ---------- */

struct WlTransformPayload {
	CameraApp *app;
	int transform;
};

static void freeWlTransformPayload(gpointer data)
{
	delete static_cast<WlTransformPayload *>(data);
}

gboolean CameraApp::onWlTransformIdle(gpointer data)
{
	WlTransformPayload *payload = static_cast<WlTransformPayload *>(data);
	CameraApp *app = payload->app;
	const int transform = payload->transform;
	if (app && !app->destroyed_)
		app->applyWlTransform(transform);
	return G_SOURCE_REMOVE;
}

void CameraApp::onWlTransformFromThread(int transform)
{
	GSource *source = g_idle_source_new();
	g_source_set_callback(source, onWlTransformIdle,
			      new WlTransformPayload{ this, transform },
			      freeWlTransformPayload);
	g_source_attach(source, nullptr);
	g_source_unref(source);
}

void CameraApp::applyWlTransform(int transform)
{
	bool front = false;
	int steps = 0;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		wlTransform_ = transform;
		if (!recording_.load(std::memory_order_relaxed))
			rotationSteps_ = rotationStepsForWl(wlTransform_, frontCamera_);
		front = frontCamera_;
		steps = rotationSteps_;
	}
	queueViewfinderDraw();
	g_printerr("pipa-camera-app: wl_output transform=%d front=%d rotationSteps=%d\n",
		   transform, front ? 1 : 0, steps);
}

/* ---------- dial signal callbacks (defined after CameraApp) ---------- */

static void onDialStylusDown(GtkGestureStylus *gesture, double x, double y, gpointer data);
static void onDialStylusMotion(GtkGestureStylus *gesture, double x, double y, gpointer data);
static void onDialStylusUp(GtkGestureStylus *gesture, double x, double y, gpointer data);
static void onDialGestureCancel(GtkGesture *gesture, GdkEventSequence *sequence, gpointer data);
static void onDialScrollReset(GtkEventControllerScroll *ctrl, gpointer data);
static gboolean onDialScroll(GtkEventControllerScroll *ctrl, double dx, double dy, gpointer data);
static gboolean onDialKeyPressed(GtkEventControllerKey *ctrl, guint keyval, guint keycode, GdkModifierType state, gpointer data);
static void onDialMotionEnter(GtkEventControllerMotion *ctrl, double x, double y, gpointer data);
static void onDialMotionLeave(GtkEventControllerMotion *ctrl, gpointer data);
static void onDialFocusChanged(GtkEventControllerFocus *ctrl, gpointer data);

/* ---------- GTK construction ---------- */

GtkWidget *CameraApp::makeIconButton(const char *icon, const char *fallback, int iconSize,
				     const char *cssClass, const char *tooltip,
				     const char *accessibleLabel)
{
	GtkWidget *button = gtk_button_new();
	gtk_widget_add_css_class(button, cssClass);
	GtkIconTheme *theme = gtk_icon_theme_get_for_display(gdk_display_get_default());
	const char *chosen = nullptr;
	if (theme && icon && gtk_icon_theme_has_icon(theme, icon))
		chosen = icon;
	else if (theme && fallback && gtk_icon_theme_has_icon(theme, fallback))
		chosen = fallback;
	if (chosen) {
		GtkWidget *image = gtk_image_new_from_icon_name(chosen);
		gtk_image_set_pixel_size(GTK_IMAGE(image), iconSize);
		gtk_button_set_child(GTK_BUTTON(button), image);
	} else {
		const bool isClose = cssClass && strstr(cssClass, "close");
		GtkWidget *label = gtk_label_new(isClose ? "Close" : "⋯");
		gtk_button_set_child(GTK_BUTTON(button), label);
	}
	if (tooltip)
		gtk_widget_set_tooltip_text(button, tooltip);
	if (accessibleLabel)
		gtk_accessible_update_property(GTK_ACCESSIBLE(button),
					       GTK_ACCESSIBLE_PROPERTY_LABEL, accessibleLabel, -1);
	return button;
}

GtkWidget *CameraApp::makeCard(const char *title, GtkWidget **summaryOut, GtkWidget *action)
{
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_widget_add_css_class(card, "pipa-card");
	GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *titleLabel = gtk_label_new(title);
	gtk_widget_add_css_class(titleLabel, "pipa-section-title");
	gtk_label_set_xalign(GTK_LABEL(titleLabel), 0.0f);
	gtk_widget_set_valign(titleLabel, GTK_ALIGN_CENTER);
	gtk_widget_set_hexpand(titleLabel, TRUE);
	GtkWidget *summary = gtk_label_new("");
	gtk_widget_add_css_class(summary, "pipa-summary");
	gtk_widget_set_halign(summary, GTK_ALIGN_END);
	gtk_widget_set_valign(summary, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(header), titleLabel);
	gtk_box_append(GTK_BOX(header), summary);
	if (action) {
		gtk_widget_set_valign(action, GTK_ALIGN_CENTER);
		gtk_box_append(GTK_BOX(header), action);
	}
	gtk_box_append(GTK_BOX(card), header);
	if (summaryOut)
		*summaryOut = summary;
	return card;
}

GtkWidget *CameraApp::makeSliderBlock(const char *label, double min, double max, double step,
				      int digits, const char *initialValue,
				      GtkWidget **scaleOut, GtkWidget **valueOut,
				      GtkWidget **helperOut)
{
	GtkWidget *block = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *valueWidget = nullptr;
	if (label && *label) {
		GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		GtkWidget *labelWidget = gtk_label_new(label);
		gtk_widget_add_css_class(labelWidget, "pipa-row-label");
		gtk_label_set_xalign(GTK_LABEL(labelWidget), 0.0f);
		gtk_widget_set_hexpand(labelWidget, TRUE);
		valueWidget = gtk_label_new(initialValue ? initialValue : "");
		gtk_widget_add_css_class(valueWidget, "pipa-value");
		gtk_widget_set_halign(valueWidget, GTK_ALIGN_END);
		gtk_box_append(GTK_BOX(top), labelWidget);
		gtk_box_append(GTK_BOX(top), valueWidget);
		gtk_box_append(GTK_BOX(block), top);
	}

	GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, min, max, step);
	gtk_scale_set_digits(GTK_SCALE(scale), digits);
	gtk_scale_set_draw_value(GTK_SCALE(scale), FALSE);
	gtk_widget_add_css_class(scale, "pipa-scale");
	gtk_widget_set_hexpand(scale, TRUE);
	gtk_widget_set_size_request(scale, -1, 44);
	gtk_box_append(GTK_BOX(block), scale);

	if (helperOut) {
		GtkWidget *helper = gtk_label_new("");
		gtk_widget_add_css_class(helper, "pipa-helper");
		gtk_label_set_xalign(GTK_LABEL(helper), 0.0f);
		gtk_label_set_wrap(GTK_LABEL(helper), TRUE);
		gtk_label_set_wrap_mode(GTK_LABEL(helper), PANGO_WRAP_WORD_CHAR);
		gtk_box_append(GTK_BOX(block), helper);
		*helperOut = helper;
	}

	*scaleOut = scale;
	if (valueOut)
		*valueOut = valueWidget;
	return block;
}

void CameraApp::createDial(DialKind kind)
{
	PipaDial *dial = PIPA_DIAL(g_object_new(pipa_dial_get_type(), NULL));
	PipaDialState *st = dial->state;
	st->app = this;
	st->widget = GTK_WIDGET(dial);
	st->kind = static_cast<int>(kind);
	dialWidgets_[static_cast<int>(kind)] = dial;
	dialStates_[static_cast<int>(kind)] = st;
	GtkWidget *widget = GTK_WIDGET(dial);

	/* One stylus/pointer controller owns press, drag and release so touch
	 * drag never competes with a click gesture for the same sequence. */
	GtkGesture *stylus = gtk_gesture_stylus_new();
	gtk_gesture_stylus_set_stylus_only(GTK_GESTURE_STYLUS(stylus), FALSE);
	gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(stylus));
	g_signal_connect(stylus, "down", G_CALLBACK(onDialStylusDown), st);
	g_signal_connect(stylus, "motion", G_CALLBACK(onDialStylusMotion), st);
	g_signal_connect(stylus, "up", G_CALLBACK(onDialStylusUp), st);
	g_signal_connect(stylus, "cancel", G_CALLBACK(onDialGestureCancel), st);

	GtkEventControllerScroll *scroll = GTK_EVENT_CONTROLLER_SCROLL(gtk_event_controller_scroll_new(
		GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES));
	gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(scroll));
	g_signal_connect(scroll, "scroll", G_CALLBACK(onDialScroll), st);
	g_signal_connect(scroll, "scroll-begin", G_CALLBACK(onDialScrollReset), st);
	g_signal_connect(scroll, "scroll-end", G_CALLBACK(onDialScrollReset), st);

	GtkEventControllerKey *key = GTK_EVENT_CONTROLLER_KEY(gtk_event_controller_key_new());
	gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(key));
	g_signal_connect(key, "key-pressed", G_CALLBACK(onDialKeyPressed), st);

	GtkEventControllerMotion *motion = GTK_EVENT_CONTROLLER_MOTION(gtk_event_controller_motion_new());
	gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(motion));
	g_signal_connect(motion, "enter", G_CALLBACK(onDialMotionEnter), st);
	g_signal_connect(motion, "leave", G_CALLBACK(onDialMotionLeave), st);

	GtkEventControllerFocus *focus = GTK_EVENT_CONTROLLER_FOCUS(gtk_event_controller_focus_new());
	gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(focus));
	g_signal_connect(focus, "enter", G_CALLBACK(onDialFocusChanged), st);
	g_signal_connect(focus, "leave", G_CALLBACK(onDialFocusChanged), st);
}

void CameraApp::createPanel()
{
	panelRevealer_ = gtk_revealer_new();
	gtk_revealer_set_reveal_child(GTK_REVEALER(panelRevealer_), FALSE);
	gtk_revealer_set_transition_type(GTK_REVEALER(panelRevealer_),
					 GTK_REVEALER_TRANSITION_TYPE_SLIDE_LEFT);
	gtk_widget_set_halign(panelRevealer_, GTK_ALIGN_END);
	gtk_widget_set_valign(panelRevealer_, GTK_ALIGN_FILL);
	gtk_widget_set_vexpand(panelRevealer_, TRUE);

	panelBox_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_add_css_class(panelBox_, "pipa-panel");
	gtk_widget_set_overflow(panelBox_, GTK_OVERFLOW_HIDDEN);
	gtk_revealer_set_child(GTK_REVEALER(panelRevealer_), panelBox_);

	GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_add_css_class(header, "pipa-panel-header");
	GtkWidget *title = gtk_label_new("Camera controls");
	gtk_widget_add_css_class(title, "pipa-panel-title");
	gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
	gtk_widget_set_hexpand(title, TRUE);
	panelCloseButton_ = makeIconButton("window-close-symbolic", nullptr, 16,
					   "pipa-close-button", "Close controls", "Close controls");
	g_signal_connect(panelCloseButton_, "clicked", G_CALLBACK(onPanelCloseClicked), this);
	gtk_box_append(GTK_BOX(header), title);
	gtk_box_append(GTK_BOX(header), panelCloseButton_);
	gtk_box_append(GTK_BOX(panelBox_), header);

	GtkWidget *scroll = gtk_scrolled_window_new();
	gtk_widget_add_css_class(scroll, "pipa-panel-scroll");
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER,
				       GTK_POLICY_ALWAYS);
	/* Reserve the scrollbar width so content does not reflow mid-scroll. */
	gtk_scrolled_window_set_overlay_scrolling(GTK_SCROLLED_WINDOW(scroll), FALSE);
	gtk_widget_set_hexpand(scroll, TRUE);
	gtk_widget_set_vexpand(scroll, TRUE);
	panelScroll_ = scroll;
	gtk_box_append(GTK_BOX(panelBox_), scroll);
	GtkAdjustment *panelVadj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
	g_signal_connect(panelVadj, "value-changed", G_CALLBACK(onPanelScrollChanged), this);
	GtkEventController *scrollCapture = gtk_event_controller_scroll_new(
		GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
	gtk_event_controller_set_propagation_phase(scrollCapture, GTK_PHASE_CAPTURE);
	g_signal_connect(scrollCapture, "scroll", G_CALLBACK(onPanelScrollCapture), this);
	gtk_widget_add_controller(scroll, scrollCapture);

	GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_widget_set_margin_top(body, 14);
	gtk_widget_set_margin_bottom(body, 14);
	gtk_widget_set_margin_start(body, 14);
	gtk_widget_set_margin_end(body, 14);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), body);

	auto addRow = [&](GtkWidget *card, const char *label, GtkWidget *control) {
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		gtk_widget_set_size_request(row, -1, 44);
		GtkWidget *l = gtk_label_new(label);
		gtk_widget_add_css_class(l, "pipa-row-label");
		gtk_label_set_xalign(GTK_LABEL(l), 0.0f);
		gtk_widget_set_hexpand(l, TRUE);
		gtk_box_append(GTK_BOX(row), l);
		gtk_widget_set_valign(control, GTK_ALIGN_CENTER);
		gtk_box_append(GTK_BOX(row), control);
		gtk_box_append(GTK_BOX(card), row);
	};
	auto makeHelper = [&](const char *text) {
		GtkWidget *label = gtk_label_new(text);
		gtk_widget_add_css_class(label, "pipa-helper");
		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_label_set_wrap(GTK_LABEL(label), TRUE);
		gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
		return label;
	};
	auto makeTextButton = [&](const char *text, const char *tooltip) {
		GtkWidget *button = gtk_button_new_with_label(text);
		gtk_widget_add_css_class(button, "pipa-text-button");
		gtk_widget_set_halign(button, GTK_ALIGN_END);
		if (tooltip)
			gtk_widget_set_tooltip_text(button, tooltip);
		return button;
	};

	/* Camera card */
	GtkWidget *cameraCard = makeCard("Camera", nullptr);
	GtkStringList *cameraList = gtk_string_list_new(nullptr);
	for (const auto &cam : cameras_) {
		const std::string shortName = cameraShortName(cam);
		gtk_string_list_append(cameraList, shortName.c_str());
	}
	cameraDrop_ = gtk_drop_down_new(G_LIST_MODEL(cameraList), nullptr);
	gtk_widget_add_css_class(cameraDrop_, "pipa-dropdown");
	gtk_widget_set_size_request(cameraDrop_, 188, 44);
	gtk_widget_set_halign(cameraDrop_, GTK_ALIGN_END);
	g_signal_connect(cameraDrop_, "notify::selected", G_CALLBACK(onCameraChanged), this);
	addRow(cameraCard, "Camera", cameraDrop_);

	GtkStringList *resList = gtk_string_list_new(nullptr);
	for (const Resolution &res : kResolutions)
		gtk_string_list_append(resList, res.label);
	resolutionDrop_ = gtk_drop_down_new(G_LIST_MODEL(resList), nullptr);
	gtk_widget_add_css_class(resolutionDrop_, "pipa-dropdown");
	gtk_widget_set_size_request(resolutionDrop_, 188, 44);
	gtk_widget_set_halign(resolutionDrop_, GTK_ALIGN_END);
	g_signal_connect(resolutionDrop_, "notify::selected", G_CALLBACK(onResolutionChanged), this);
	addRow(cameraCard, "Resolution", resolutionDrop_);

	GtkWidget *fpsRow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	for (int i = 0; i < 3; i++) {
		char label[16];
		snprintf(label, sizeof(label), "%d", kFpsOptions[i]);
		fpsButtons_[i] = gtk_toggle_button_new_with_label(label);
		gtk_widget_add_css_class(fpsButtons_[i], "pipa-segment");
		gtk_widget_set_size_request(fpsButtons_[i], 52, 44);
		char a11y[48];
		snprintf(a11y, sizeof(a11y), "%d frames per second", kFpsOptions[i]);
		gtk_accessible_update_property(GTK_ACCESSIBLE(fpsButtons_[i]),
					       GTK_ACCESSIBLE_PROPERTY_LABEL, a11y, -1);
		if (i == 0)
			gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(fpsButtons_[i]), TRUE);
		else
			gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(fpsButtons_[i]),
						    GTK_TOGGLE_BUTTON(fpsButtons_[0]));
		g_signal_connect(fpsButtons_[i], "toggled", G_CALLBACK(onFpsButtonToggled), this);
		gtk_box_append(GTK_BOX(fpsRow), fpsButtons_[i]);
	}
	addRow(cameraCard, "Frame rate", fpsRow);
	GtkWidget *fillRow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	fillButton_ = gtk_toggle_button_new_with_label("Fill");
	fitButton_ = gtk_toggle_button_new_with_label("Fit");
	gtk_widget_add_css_class(fillButton_, "pipa-segment");
	gtk_widget_add_css_class(fitButton_, "pipa-segment");
	gtk_widget_set_size_request(fillButton_, 64, 44);
	gtk_widget_set_size_request(fitButton_, 64, 44);
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(fillButton_), TRUE);
	gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(fitButton_),
				    GTK_TOGGLE_BUTTON(fillButton_));
	gtk_widget_set_tooltip_text(fillButton_, "Fill viewfinder (crop edges)");
	gtk_widget_set_tooltip_text(fitButton_, "Fit full preview with black bars");
	g_signal_connect(fillButton_, "toggled", G_CALLBACK(onFillModeToggled), this);
	g_signal_connect(fitButton_, "toggled", G_CALLBACK(onFillModeToggled), this);
	gtk_box_append(GTK_BOX(fillRow), fillButton_);
	gtk_box_append(GTK_BOX(fillRow), fitButton_);
	addRow(cameraCard, "Viewfinder", fillRow);
	GtkWidget *dockRow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	dockRightButton_ = gtk_toggle_button_new_with_label("Right");
	dockLeftButton_ = gtk_toggle_button_new_with_label("Left");
	gtk_widget_add_css_class(dockRightButton_, "pipa-segment");
	gtk_widget_add_css_class(dockLeftButton_, "pipa-segment");
	gtk_widget_set_size_request(dockRightButton_, 64, 44);
	gtk_widget_set_size_request(dockLeftButton_, 64, 44);
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(dockRightButton_), TRUE);
	gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(dockLeftButton_),
				    GTK_TOGGLE_BUTTON(dockRightButton_));
	gtk_widget_set_tooltip_text(dockRightButton_, "Controls on the right side");
	gtk_widget_set_tooltip_text(dockLeftButton_, "Controls on the left side");
	g_signal_connect(dockRightButton_, "toggled", G_CALLBACK(onDockSideToggled), this);
	g_signal_connect(dockLeftButton_, "toggled", G_CALLBACK(onDockSideToggled), this);
	gtk_box_append(GTK_BOX(dockRow), dockRightButton_);
	gtk_box_append(GTK_BOX(dockRow), dockLeftButton_);
	addRow(cameraCard, "Controls side", dockRow);
	GtkStringList *flashList = gtk_string_list_new(nullptr);
	gtk_string_list_append(flashList, "Off");
	gtk_string_list_append(flashList, "Auto");
	gtk_string_list_append(flashList, "On");
	gtk_string_list_append(flashList, "Torch");
	flashDrop_ = gtk_drop_down_new(G_LIST_MODEL(flashList), nullptr);
	gtk_widget_add_css_class(flashDrop_, "pipa-dropdown");
	gtk_widget_set_size_request(flashDrop_, 188, 44);
	gtk_widget_set_halign(flashDrop_, GTK_ALIGN_END);
	g_signal_connect(flashDrop_, "notify::selected",
			 G_CALLBACK(onFlashModeDropChanged), this);
	addRow(cameraCard, "Flash", flashDrop_);
	gtk_box_append(GTK_BOX(body), cameraCard);

	/* Zoom card: single slider, value lives in the header. */
	resetZoomButton_ = makeTextButton("Reset", "Reset zoom to 1.0×");
	g_signal_connect(resetZoomButton_, "clicked", G_CALLBACK(onResetZoomClicked), this);
	GtkWidget *zoomCard = makeCard("Zoom", &zoomSummaryLabel_, resetZoomButton_);
	GtkWidget *zoomBlock = makeSliderBlock("", 1.0, 4.0, 0.1, 1, nullptr,
					       &zoomScale_, nullptr, nullptr);
	g_signal_connect(zoomScale_, "value-changed", G_CALLBACK(onZoomScaleChanged), this);
	gtk_box_append(GTK_BOX(zoomCard), zoomBlock);
	gtk_box_append(GTK_BOX(body), zoomCard);

	/* Focus card */
	GtkWidget *focusCard = makeCard("Focus", &focusSummaryLabel_);
	afSwitch_ = gtk_switch_new();
	gtk_widget_set_halign(afSwitch_, GTK_ALIGN_END);
	gtk_widget_set_valign(afSwitch_, GTK_ALIGN_CENTER);
	gtk_accessible_update_property(GTK_ACCESSIBLE(afSwitch_),
				       GTK_ACCESSIBLE_PROPERTY_LABEL, "Autofocus", -1);
	g_signal_connect(afSwitch_, "notify::active", G_CALLBACK(onAfSwitchChanged), this);
	addRow(focusCard, "Autofocus", afSwitch_);
	GtkWidget *focusStatusRow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_set_size_request(focusStatusRow, -1, 44);
	focusHelperLabel_ = makeHelper("Continuous");
	gtk_widget_set_hexpand(focusHelperLabel_, TRUE);
	gtk_widget_set_valign(focusHelperLabel_, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(focusStatusRow), focusHelperLabel_);
	focusOnceButton_ = gtk_button_new_with_label("Focus once");
	gtk_widget_add_css_class(focusOnceButton_, "pipa-once-button");
	gtk_widget_set_halign(focusOnceButton_, GTK_ALIGN_END);
	gtk_widget_set_valign(focusOnceButton_, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(focusOnceButton_, "Focus once");
	g_signal_connect(focusOnceButton_, "clicked", G_CALLBACK(onFocusOnceClicked), this);
	gtk_box_append(GTK_BOX(focusStatusRow), focusOnceButton_);
	gtk_box_append(GTK_BOX(focusCard), focusStatusRow);
	GtkWidget *lensBlock = makeSliderBlock("Lens position", 0.0, 1023.0, 1.0, 0, "—",
					       &lensScale_, &lensValueLabel_, &lensHelperLabel_);
	g_signal_connect(lensScale_, "value-changed", G_CALLBACK(onLensScaleChanged), this);
	gtk_box_append(GTK_BOX(focusCard), lensBlock);
	gtk_box_append(GTK_BOX(body), focusCard);

	/* Exposure card */
	GtkWidget *exposureCard = makeCard("Exposure", &exposureSummaryLabel_);
	autoExposureSwitch_ = gtk_switch_new();
	gtk_widget_set_halign(autoExposureSwitch_, GTK_ALIGN_END);
	gtk_widget_set_valign(autoExposureSwitch_, GTK_ALIGN_CENTER);
	gtk_accessible_update_property(GTK_ACCESSIBLE(autoExposureSwitch_),
				       GTK_ACCESSIBLE_PROPERTY_LABEL, "Auto exposure", -1);
	g_signal_connect(autoExposureSwitch_, "notify::active",
			 G_CALLBACK(onAutoExposureSwitchChanged), this);
	addRow(exposureCard, "Auto exposure", autoExposureSwitch_);
	exposureHelperLabel_ = makeHelper("Auto");
	gtk_box_append(GTK_BOX(exposureCard), exposureHelperLabel_);
	GtkWidget *exposureBlock = makeSliderBlock("Exposure time", 0.0, 1.0, 0.005, 3, "—",
						   &exposureScale_, &exposureValueLabel_,
						   &exposureRangeLabel_);
	g_signal_connect(exposureScale_, "value-changed", G_CALLBACK(onExposureScaleChanged), this);
	gtk_box_append(GTK_BOX(exposureCard), exposureBlock);
	GtkWidget *gainBlock = makeSliderBlock("Gain", 1.0, 15.5, 0.1, 1, "1.0×",
					       &gainScale_, &gainValueLabel_, nullptr);
	g_signal_connect(gainScale_, "value-changed", G_CALLBACK(onGainScaleChanged), this);
	gtk_box_append(GTK_BOX(exposureCard), gainBlock);
	gtk_box_append(GTK_BOX(body), exposureCard);

	/* Image card */
	resetImageButton_ = makeTextButton("Reset", "Reset contrast and gamma");
	g_signal_connect(resetImageButton_, "clicked", G_CALLBACK(onResetImageClicked), this);
	imageCard_ = makeCard("Image", nullptr, resetImageButton_);
	contrastBlock_ = makeSliderBlock("Contrast", 0.0, 2.0, 0.01, 2, "1.00",
					 &contrastScale_, &contrastValueLabel_, nullptr);
	g_signal_connect(contrastScale_, "value-changed", G_CALLBACK(onContrastScaleChanged), this);
	gtk_box_append(GTK_BOX(imageCard_), contrastBlock_);
	gammaBlock_ = makeSliderBlock("Gamma", 0.1, 10.0, 0.05, 2, "2.20",
				      &gammaScale_, &gammaValueLabel_, nullptr);
	g_signal_connect(gammaScale_, "value-changed", G_CALLBACK(onGammaScaleChanged), this);
	gtk_box_append(GTK_BOX(imageCard_), gammaBlock_);
	gtk_widget_set_visible(imageCard_, FALSE);
	gtk_box_append(GTK_BOX(body), imageCard_);
}

void CameraApp::createWindow(GtkApplication *app)
{
	manager_.start();
	cameras_ = manager_.cameras();
	cameraFront_.clear();
	for (const auto &cam : cameras_)
		cameraFront_.push_back(cameraIsFront(cam));

	int defaultCameraIndex = 0;
	bool foundCamera = false;
	{
		const bool wantFront = (testShotActive_ ? testCameraReq_ : cameraReq_) == "front";
		for (size_t i = 0; i < cameras_.size(); i++) {
			if (cameraFront_[i] == wantFront) {
				defaultCameraIndex = static_cast<int>(i);
				foundCamera = true;
				break;
			}
		}
	}
	if (!foundCamera) {
		for (size_t i = 0; i < cameras_.size(); i++) {
			if (!cameraFront_[i]) {
				defaultCameraIndex = static_cast<int>(i);
				break;
			}
		}
	}
	selectedCamera_ = defaultCameraIndex;
	selectedResolution_ = testShotActive_ ? testResIndex_ : kDefaultResolution;
	selectedFpsIndex_ = selectedResolution_ >= 2 ? 0 : kDefaultFps;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		zoom_ = testShotActive_ ? testZoom_ : 1.0f;
	}
	if (cameras_.size() > static_cast<size_t>(selectedCamera_))
		camera_ = cameras_[selectedCamera_];

	window_ = gtk_application_window_new(app);
	gtk_window_set_title(GTK_WINDOW(window_), "Pipa Camera");
	gtk_window_set_decorated(GTK_WINDOW(window_), FALSE);
	gtk_widget_add_css_class(window_, "pipa-window");
	if (snapshotReqW_ > 0 && snapshotReqH_ > 0)
		gtk_window_set_default_size(GTK_WINDOW(window_), snapshotReqW_, snapshotReqH_);
	else
		gtk_window_set_default_size(GTK_WINDOW(window_), 1280, 800);

	windowHandle_ = gtk_window_handle_new();
	rootOverlay_ = gtk_overlay_new();
	gtk_widget_add_css_class(rootOverlay_, "pipa-root");
	gtk_widget_set_hexpand(rootOverlay_, TRUE);
	gtk_widget_set_vexpand(rootOverlay_, TRUE);
	roundBox_ = GTK_WIDGET(g_object_new(pipa_round_box_get_type(), NULL));
	gtk_widget_set_hexpand(roundBox_, TRUE);
	gtk_widget_set_vexpand(roundBox_, TRUE);
	/* The round box is a GtkBox wrapper, so its only child must expand:
	 * a non-expanding child is allocated its natural width (1 px, from the
	 * viewfinder's 1x1 request) instead of the full window width. */
	gtk_widget_set_hexpand(windowHandle_, TRUE);
	gtk_widget_set_vexpand(windowHandle_, TRUE);
	gtk_window_handle_set_child(GTK_WINDOW_HANDLE(windowHandle_), rootOverlay_);
	gtk_box_append(GTK_BOX(roundBox_), windowHandle_);
	gtk_window_set_child(GTK_WINDOW(window_), roundBox_);

	/* main child: GPU-composited DMABUF viewfinder */
	viewfinder_ = GTK_WIDGET(g_object_new(pipa_preview_get_type(), NULL));
	PIPA_PREVIEW(viewfinder_)->state->app = this;
	gtk_widget_add_css_class(viewfinder_, "pipa-viewfinder");
	gtk_widget_set_hexpand(viewfinder_, TRUE);
	gtk_widget_set_vexpand(viewfinder_, TRUE);
	gtk_widget_set_size_request(viewfinder_, 1, 1);
	gtk_overlay_set_child(GTK_OVERLAY(rootOverlay_), viewfinder_);

	/* Pinch-to-zoom and double-tap 1×/2× on the viewfinder. */
	GtkGesture *pinch = gtk_gesture_zoom_new();
	gtk_widget_add_controller(viewfinder_, GTK_EVENT_CONTROLLER(pinch));
	g_signal_connect(pinch, "begin", G_CALLBACK(onViewfinderZoomBegin), this);
	g_signal_connect(pinch, "scale-changed", G_CALLBACK(onViewfinderZoomChanged), this);
	GtkGesture *doubleTap = gtk_gesture_click_new();
	gtk_widget_add_controller(viewfinder_, GTK_EVENT_CONTROLLER(doubleTap));
	g_signal_connect(doubleTap, "pressed", G_CALLBACK(onViewfinderDoubleTap), this);

	/* CSS scrims (composited without full-window Cairo surfaces) */
	scrimTop_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(scrimTop_, "pipa-scrim-top");
	gtk_widget_set_can_target(scrimTop_, FALSE);
	gtk_widget_set_hexpand(scrimTop_, TRUE);
	gtk_widget_set_valign(scrimTop_, GTK_ALIGN_START);
	gtk_widget_set_size_request(scrimTop_, -1, 112);
	gtk_overlay_add_overlay(GTK_OVERLAY(rootOverlay_), scrimTop_);

	scrimBottom_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(scrimBottom_, "pipa-scrim-bottom");
	gtk_widget_set_can_target(scrimBottom_, FALSE);
	gtk_widget_set_hexpand(scrimBottom_, TRUE);
	gtk_widget_set_valign(scrimBottom_, GTK_ALIGN_END);
	gtk_widget_set_size_request(scrimBottom_, -1, 220);
	gtk_overlay_add_overlay(GTK_OVERLAY(rootOverlay_), scrimBottom_);

	/* top bar */
	topBar_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_set_halign(topBar_, GTK_ALIGN_FILL);
	gtk_widget_set_valign(topBar_, GTK_ALIGN_START);
	gtk_widget_set_size_request(topBar_, -1, 48);

	statusPill_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_add_css_class(statusPill_, "pipa-pill");
	gtk_widget_add_css_class(statusPill_, "pipa-status-pill");
	gtk_widget_set_valign(statusPill_, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request(statusPill_, -1, 36);
	statusDot_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(statusDot_, "pipa-dot");
	gtk_widget_set_valign(statusDot_, GTK_ALIGN_CENTER);
	gtk_accessible_update_property(GTK_ACCESSIBLE(statusDot_),
				       GTK_ACCESSIBLE_PROPERTY_LABEL, "Status", -1);
	statusSpinner_ = gtk_spinner_new();
	gtk_widget_add_css_class(statusSpinner_, "pipa-spinner");
	gtk_widget_set_valign(statusSpinner_, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request(statusSpinner_, 14, 14);
	gtk_widget_set_visible(statusSpinner_, FALSE);
	statusLabel_ = gtk_label_new("Starting camera…");
	gtk_widget_add_css_class(statusLabel_, "pipa-status-label");
	gtk_label_set_xalign(GTK_LABEL(statusLabel_), 0.0f);
	gtk_box_append(GTK_BOX(statusPill_), statusDot_);
	gtk_box_append(GTK_BOX(statusPill_), statusSpinner_);
	gtk_box_append(GTK_BOX(statusPill_), statusLabel_);
	gtk_box_append(GTK_BOX(topBar_), statusPill_);

	GtkWidget *spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_set_hexpand(spacer, TRUE);
	gtk_box_append(GTK_BOX(topBar_), spacer);

	controlsPill_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	gtk_widget_add_css_class(controlsPill_, "pipa-pill");
	gtk_widget_add_css_class(controlsPill_, "pipa-controls-pill");
	gtk_widget_set_valign(controlsPill_, GTK_ALIGN_CENTER);
	controlsButton_ = makeIconButton("emblem-system-symbolic", "open-menu-symbolic", 18,
					 "pipa-controls-button", "Camera controls", "Camera controls");
	gtk_widget_set_valign(controlsButton_, GTK_ALIGN_CENTER);
	g_signal_connect(controlsButton_, "clicked", G_CALLBACK(onControlsClicked), this);
	gtk_box_append(GTK_BOX(controlsPill_), controlsButton_);
	windowControls_ = gtk_window_controls_new(GTK_PACK_END);
	gtk_widget_set_valign(windowControls_, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(controlsPill_), windowControls_);
	gtk_box_append(GTK_BOX(topBar_), controlsPill_);
	gtk_overlay_add_overlay(GTK_OVERLAY(rootOverlay_), topBar_);

	/* compact Photo/Video toggle pill, kept next to the shutter:
	 * press toggles the mode (off = Photo, on = Video) */
	modeRow_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	gtk_widget_add_css_class(modeRow_, "pipa-mode-row");
	gtk_widget_set_halign(modeRow_, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(modeRow_, GTK_ALIGN_CENTER);

	modeToggle_ = gtk_toggle_button_new();
	gtk_widget_add_css_class(modeToggle_, "pipa-mode-toggle");
	gtk_widget_set_halign(modeToggle_, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(modeToggle_, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(modeToggle_, "Switch to Video mode");
	gtk_accessible_update_property(GTK_ACCESSIBLE(modeToggle_),
				       GTK_ACCESSIBLE_PROPERTY_LABEL, "Photo mode", -1);
	g_signal_connect(modeToggle_, "toggled",
			 G_CALLBACK(onModeToggleToggled), this);

	GtkWidget *modeContent = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_set_halign(modeContent, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(modeContent, GTK_ALIGN_CENTER);

	GtkWidget *modeIconBox = gtk_overlay_new();
	gtk_widget_set_size_request(modeIconBox, 20, 20);
	gtk_widget_set_halign(modeIconBox, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(modeIconBox, GTK_ALIGN_CENTER);
	modeIcon_ = gtk_image_new_from_icon_name("camera-photo-symbolic");
	gtk_widget_add_css_class(modeIcon_, "pipa-mode-icon");
	gtk_widget_set_halign(modeIcon_, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(modeIcon_, GTK_ALIGN_CENTER);
	gtk_overlay_set_child(GTK_OVERLAY(modeIconBox), modeIcon_);
	modeRecDot_ = gtk_drawing_area_new();
	gtk_widget_set_size_request(modeRecDot_, 8, 8);
	gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(modeRecDot_), 8);
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(modeRecDot_), 8);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(modeRecDot_), drawModeRecDot, this, nullptr);
	gtk_widget_set_can_target(modeRecDot_, FALSE);
	gtk_widget_set_halign(modeRecDot_, GTK_ALIGN_END);
	gtk_widget_set_valign(modeRecDot_, GTK_ALIGN_END);
	gtk_widget_set_visible(modeRecDot_, FALSE);
	gtk_overlay_add_overlay(GTK_OVERLAY(modeIconBox), modeRecDot_);
	gtk_box_append(GTK_BOX(modeContent), modeIconBox);

	modeLabel_ = gtk_label_new("Photo");
	gtk_widget_add_css_class(modeLabel_, "pipa-mode-label");
	gtk_box_append(GTK_BOX(modeContent), modeLabel_);
	gtk_button_set_child(GTK_BUTTON(modeToggle_), modeContent);
	gtk_box_append(GTK_BOX(modeRow_), modeToggle_);

	/* controls panel: created here, but added to the overlay after the dock
	 * so the full-height sheet stays above it in z-order. */
	createPanel();

	/* right-edge dock: vertical thumb column, vertically centered and
	 * mirrored to the left edge on demand */
	dockBox_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_halign(dockBox_, GTK_ALIGN_END);
	gtk_widget_set_valign(dockBox_, GTK_ALIGN_CENTER);

	dialCluster_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	gtk_widget_add_css_class(dialCluster_, "pipa-dial-cluster");
	/* dials stay inside pill, stacked in one column */
	gtk_widget_set_halign(dialCluster_, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(dialCluster_, GTK_ALIGN_CENTER);
	createDial(DialKind::Focus);
	createDial(DialKind::Exposure);
	createDial(DialKind::Zoom);
	for (int i = 0; i < 3; i++)
		gtk_box_append(GTK_BOX(dialCluster_), GTK_WIDGET(dialWidgets_[i]));
	gtk_box_append(GTK_BOX(dockBox_), dialCluster_);

	galleryGap_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_size_request(galleryGap_, 1, 12);
	gtk_box_append(GTK_BOX(dockBox_), galleryGap_);

	galleryButton_ = makeIconButton("folder-pictures-symbolic", "folder-open-symbolic", 20,
					"pipa-gallery-button", "Open gallery", "Open gallery");
	gtk_widget_set_size_request(galleryButton_, 48, 48);
	gtk_widget_set_halign(galleryButton_, GTK_ALIGN_CENTER);
	g_signal_connect(galleryButton_, "clicked", G_CALLBACK(onGalleryClicked), this);
	gtk_box_append(GTK_BOX(dockBox_), galleryButton_);

	gapA_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_size_request(gapA_, 1, 16);
	gtk_box_append(GTK_BOX(dockBox_), gapA_);

	gtk_box_append(GTK_BOX(dockBox_), modeRow_);

	shutterButton_ = gtk_button_new();
	gtk_widget_add_css_class(shutterButton_, "pipa-shutter");
	gtk_widget_set_tooltip_text(shutterButton_, "Take photo");
	gtk_accessible_update_property(GTK_ACCESSIBLE(shutterButton_),
				       GTK_ACCESSIBLE_PROPERTY_LABEL, "Take photo", -1);
	shutterArea_ = GTK_WIDGET(g_object_new(pipa_shutter_get_type(), NULL));
	PIPA_SHUTTER(shutterArea_)->state->app = this;
	gtk_widget_set_can_target(shutterArea_, FALSE);
	gtk_widget_set_hexpand(shutterArea_, TRUE);
	gtk_widget_set_vexpand(shutterArea_, TRUE);
	gtk_button_set_child(GTK_BUTTON(shutterButton_), shutterArea_);
	g_signal_connect(shutterButton_, "clicked", G_CALLBACK(onShutterClicked), this);
	g_signal_connect(shutterButton_, "state-flags-changed",
			 G_CALLBACK(onWindowStateFlagsChanged), this);
	g_signal_connect(shutterButton_, "notify::has-focus",
			 G_CALLBACK(onShutterFocusNotify), this);
	gtk_widget_set_halign(shutterButton_, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(dockBox_), shutterButton_);

	gapB_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_size_request(gapB_, 1, 16);
	gtk_box_append(GTK_BOX(dockBox_), gapB_);

	switchButton_ = makeIconButton("camera-switch-symbolic", "view-refresh-symbolic", 20,
				       "pipa-switch-button", "Switch to front camera",
				       "Switch to front camera");
	gtk_widget_set_size_request(switchButton_, 48, 48);
	gtk_widget_set_halign(switchButton_, GTK_ALIGN_CENTER);
	g_signal_connect(switchButton_, "clicked", G_CALLBACK(onSwitchCameraClicked), this);
	gtk_box_append(GTK_BOX(dockBox_), switchButton_);

	gapC_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_size_request(gapC_, 1, 16);
	gtk_box_append(GTK_BOX(dockBox_), gapC_);

	flashButton_ = gtk_button_new();
	gtk_widget_add_css_class(flashButton_, "pipa-switch-button");
	gtk_widget_set_size_request(flashButton_, 48, 48);
	gtk_widget_set_halign(flashButton_, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(flashButton_, GTK_ALIGN_CENTER);
	flashIcon_ = gtk_drawing_area_new();
	gtk_widget_set_halign(flashIcon_, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(flashIcon_, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request(flashIcon_, 22, 22);
	gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(flashIcon_), 22);
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(flashIcon_), 22);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(flashIcon_), drawFlashBolt, this, nullptr);
	gtk_widget_set_can_target(flashIcon_, FALSE);
	gtk_button_set_child(GTK_BUTTON(flashButton_), flashIcon_);
	g_signal_connect(flashButton_, "clicked", G_CALLBACK(onFlashClicked), this);
	gtk_box_append(GTK_BOX(dockBox_), flashButton_);

	balanceSpacer_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_size_request(balanceSpacer_, 1, 0);
	gtk_box_append(GTK_BOX(dockBox_), balanceSpacer_);
	gtk_overlay_add_overlay(GTK_OVERLAY(rootOverlay_), dockBox_);

	/* Added last so the settings sheet is above the dock (GTK overlay stacks
	 * children in insertion order). The sheet is full-height, so it covers
	 * the dock while open; closing it restores the dock untouched. */
	gtk_overlay_add_overlay(GTK_OVERLAY(rootOverlay_), panelRevealer_);

	/* banner / toast */
	bannerBox_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_add_css_class(bannerBox_, "pipa-banner");
	gtk_widget_set_halign(bannerBox_, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(bannerBox_, GTK_ALIGN_START);
	bannerLabel_ = gtk_label_new("");
	gtk_label_set_wrap(GTK_LABEL(bannerLabel_), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(bannerLabel_), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_justify(GTK_LABEL(bannerLabel_), GTK_JUSTIFY_CENTER);
	gtk_label_set_max_width_chars(GTK_LABEL(bannerLabel_), 52);
	gtk_label_set_xalign(GTK_LABEL(bannerLabel_), 0.0f);
	bannerRetry_ = gtk_button_new_with_label("Try again");
	gtk_widget_add_css_class(bannerRetry_, "pipa-text-button");
	gtk_widget_set_valign(bannerRetry_, GTK_ALIGN_CENTER);
	gtk_widget_set_visible(bannerRetry_, FALSE);
	g_signal_connect(bannerRetry_, "clicked", G_CALLBACK(onBannerRetryClicked), this);
	gtk_box_append(GTK_BOX(bannerBox_), bannerLabel_);
	gtk_box_append(GTK_BOX(bannerBox_), bannerRetry_);
	gtk_widget_set_visible(bannerBox_, FALSE);
	gtk_overlay_add_overlay(GTK_OVERLAY(rootOverlay_), bannerBox_);

	/* window signals & key controller */
	g_signal_connect(window_, "destroy", G_CALLBACK(onWindowDestroy), this);
	g_signal_connect(window_, "notify::fullscreened", G_CALLBACK(onFullscreenedChanged), this);
	g_signal_connect(window_, "notify::maximized", G_CALLBACK(onMaximizedChanged), this);
	GtkEventController *keyCtrl = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keyCtrl, GTK_PHASE_CAPTURE);
	g_signal_connect(keyCtrl, "key-pressed", G_CALLBACK(onKeyPressed), this);
	g_signal_connect(keyCtrl, "key-released", G_CALLBACK(onKeyReleased), this);
	gtk_widget_add_controller(window_, keyCtrl);

	/* initial selections in panel */
	suppressUi_ = true;
	if (cameraDrop_ && cameras_.size() > 0)
		gtk_drop_down_set_selected(GTK_DROP_DOWN(cameraDrop_), selectedCamera_);
	if (resolutionDrop_)
		gtk_drop_down_set_selected(GTK_DROP_DOWN(resolutionDrop_), selectedResolution_);
	for (int i = 0; i < 3; i++) {
		if (fpsButtons_[i])
			gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(fpsButtons_[i]),
						     i == selectedFpsIndex_);
	}
	suppressUi_ = false;

	gtk_window_present(GTK_WINDOW(window_));
	if (viewfinder_)
		gtk_widget_add_tick_callback(viewfinder_, onPreviewTick, this, nullptr);
	if (!snapshotDir_.empty())
		snapshotPaintable_ = gtk_widget_paintable_new(rootOverlay_);
	timerId_ = g_timeout_add(16, onTimer, this);
	refreshStatusPill();
	refreshUiFromState();
	updateFlashUi();
	updateWindowCorners();

	if (cameras_.empty()) {
		setUiMode(UiMode::Error);
		showError("No camera available", false);
		refreshUiFromState();
	} else {
		beginStart(UiMode::Starting);
	}

	if (smokeTest_)
		scheduleSmokeStep(1000);
	startSnapshotHookIfRequested();
	startTestShotIfRequested();
	startPerfScrollIfRequested();
	startTestRecordIfRequested();
}

/* ---------- callbacks ---------- */

void CameraApp::onActivate(GtkApplication *app, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->window_) {
		gtk_window_present(GTK_WINDOW(self->window_));
		return;
	}
	self->destroyed_ = false;
	if (!self->cssLoaded_) {
		g_object_set(gtk_settings_get_default(), "gtk-interface-color-scheme",
			     GTK_INTERFACE_COLOR_SCHEME_DARK, NULL);
		self->loadCss();
		self->cssLoaded_ = true;
	}
	self->createWindow(app);
}

void CameraApp::onWindowDestroy(GtkWidget *, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	self->destroyed_ = true;
	if (self->torchOn_)
		self->setTorch(false);
	self->flashMode_ = FlashMode::Off;
	self->stopVideoRecording(false);
	guint *ids[] = { &self->timerId_, &self->smokeTimerId_, &self->bannerTimeoutId_,
			 &self->snapshotPollId_, &self->snapshotTimerId_, &self->testShotTimerId_,
			 &self->perfScrollStartId_, &self->perfScrollTimerId_,
			 &self->testRecordStartId_, &self->testRecordStopId_ };
	for (guint *id : ids) {
		if (*id) {
			g_source_remove(*id);
			*id = 0;
		}
	}
	self->shutterTickId_ = 0;
	g_clear_object(&self->snapshotPaintable_);
	self->stopStream(true);
	self->manager_.stop();
	self->viewfinder_ = nullptr;
	self->scrimTop_ = nullptr;
	self->scrimBottom_ = nullptr;
	self->panelScroll_ = nullptr;
	self->topBar_ = nullptr;
	self->statusPill_ = nullptr;
	self->statusDot_ = nullptr;
	self->statusSpinner_ = nullptr;
	self->statusLabel_ = nullptr;
	self->controlsPill_ = nullptr;
	self->controlsButton_ = nullptr;
	self->flashButton_ = nullptr;
	self->flashIcon_ = nullptr;
	self->flashDrop_ = nullptr;
	self->windowControls_ = nullptr;
	self->modeRow_ = nullptr;
	self->modeToggle_ = nullptr;
	self->modeIcon_ = nullptr;
	self->modeRecDot_ = nullptr;
	self->modeLabel_ = nullptr;
	self->bannerBox_ = nullptr;
	self->bannerLabel_ = nullptr;
	self->bannerRetry_ = nullptr;
	self->dockBox_ = nullptr;
	self->galleryButton_ = nullptr;
	self->galleryGap_ = nullptr;
	self->dialCluster_ = nullptr;
	for (int i = 0; i < 3; i++) {
		self->dialWidgets_[i] = nullptr;
		self->dialStates_[i] = nullptr;
	}
	self->gapA_ = nullptr;
	self->gapB_ = nullptr;
	self->gapC_ = nullptr;
	self->shutterButton_ = nullptr;
	self->shutterArea_ = nullptr;
	self->switchButton_ = nullptr;
	self->balanceSpacer_ = nullptr;
	self->panelRevealer_ = nullptr;
	self->panelBox_ = nullptr;
	self->panelCloseButton_ = nullptr;
	self->cameraDrop_ = nullptr;
	self->resolutionDrop_ = nullptr;
	for (int i = 0; i < 3; i++)
		self->fpsButtons_[i] = nullptr;
	self->fillButton_ = nullptr;
	self->fitButton_ = nullptr;
	self->dockRightButton_ = nullptr;
	self->dockLeftButton_ = nullptr;
	self->zoomScale_ = nullptr;
	self->zoomValueLabel_ = nullptr;
	self->zoomSummaryLabel_ = nullptr;
	self->resetZoomButton_ = nullptr;
	self->afSwitch_ = nullptr;
	self->focusOnceButton_ = nullptr;
	self->lensScale_ = nullptr;
	self->lensValueLabel_ = nullptr;
	self->lensHelperLabel_ = nullptr;
	self->focusSummaryLabel_ = nullptr;
	self->focusHelperLabel_ = nullptr;
	self->autoExposureSwitch_ = nullptr;
	self->exposureScale_ = nullptr;
	self->exposureValueLabel_ = nullptr;
	self->exposureHelperLabel_ = nullptr;
	self->exposureRangeLabel_ = nullptr;
	self->gainScale_ = nullptr;
	self->gainValueLabel_ = nullptr;
	self->exposureSummaryLabel_ = nullptr;
	self->imageCard_ = nullptr;
	self->contrastBlock_ = nullptr;
	self->contrastScale_ = nullptr;
	self->contrastValueLabel_ = nullptr;
	self->gammaBlock_ = nullptr;
	self->gammaScale_ = nullptr;
	self->gammaValueLabel_ = nullptr;
	self->resetImageButton_ = nullptr;
	self->rootOverlay_ = nullptr;
	self->windowHandle_ = nullptr;
	self->roundBox_ = nullptr;
	self->window_ = nullptr;
}

void CameraApp::onControlsClicked(GtkButton *, gpointer data)
{
	static_cast<CameraApp *>(data)->togglePanel(false);
}

constexpr const char *kFlashLedDir = "/sys/class/leds/white:flash";

std::string ledPath(const char *leaf)
{
	return std::string(kFlashLedDir) + "/" + leaf;
}

bool writeLedFile(const char *leaf, const char *value, std::string *detailOut)
{
	const std::string path = ledPath(leaf);
	const int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
	if (fd < 0) {
		const int err = errno;
		if (detailOut)
			*detailOut = path + ": " + strerror(err) +
				     " (errno " + std::to_string(err) + ")";
		return false;
	}
	const size_t len = strlen(value);
	const ssize_t written = write(fd, value, len);
	const int err = errno;
	close(fd);
	if (written == static_cast<ssize_t>(len))
		return true;
	if (detailOut) {
		*detailOut = path + ": write failed";
		if (written < 0)
			*detailOut += std::string(": ") + strerror(err) +
				      " (errno " + std::to_string(err) + ")";
	}
	return false;
}

/* Steady torch is a brightness level; a stills flash is a strobe pulse
 * bounded by flash_timeout (milliseconds). */
bool setTorchHardware(bool on, std::string *detailOut)
{
	return writeLedFile("brightness", on ? "255\n" : "0\n", detailOut);
}

bool pulseFlashHardware(int timeoutMs, std::string *detailOut)
{
	const std::string timeout = std::to_string(std::max(1, timeoutMs)) + "\n";
	if (!writeLedFile("flash_timeout", timeout.c_str(), detailOut))
		return false;
	return writeLedFile("flash_strobe", "1\n", detailOut);
}

void CameraApp::drawFlashBolt(GtkDrawingArea *, cairo_t *cr, int width, int height, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (width <= 0 || height <= 0)
		return;
	double alpha = 1.0;
	if (self) {
		switch (self->flashMode_) {
		case FlashMode::Off: alpha = 0.38; break;
		case FlashMode::Auto: alpha = 0.72; break;
		case FlashMode::On:
		case FlashMode::Torch: alpha = 1.0; break;
		}
	}
	const double s = std::min(width, height) / 24.0;
	cairo_save(cr);
	cairo_translate(cr, (width - 24.0 * s) / 2.0, (height - 24.0 * s) / 2.0);
	cairo_scale(cr, s, s);
	cairo_move_to(cr, 13.4, 1.6);
	cairo_line_to(cr, 3.6, 13.6);
	cairo_line_to(cr, 10.2, 13.6);
	cairo_line_to(cr, 8.9, 22.4);
	cairo_line_to(cr, 20.4, 9.6);
	cairo_line_to(cr, 13.4, 9.6);
	cairo_close_path(cr);
	cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, alpha);
	cairo_fill(cr);
	cairo_restore(cr);
}

bool CameraApp::stillFlashDark(const FrameData &frame) const
{
	int exposureUs = frame.exposureTime;
	float gain = frame.analogueGain;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (exposureUs <= 0)
			exposureUs = manualExposureTime_;
		if (gain <= 0.0f)
			gain = manualAnalogueGain_;
	}
	if (exposureUs <= 0)
		return false;
	if (gain <= 0.0f)
		gain = 1.0f;
	/* Brightness proxy from the latest AE result: exposure (ms) x gain.
	 * A dim scene pushes AE toward long exposures and high gain. */
	const double score = (exposureUs / 1000.0) * gain;
	const bool dark = score >= 20.0;
	g_printerr("pipa-camera-app: flash auto probe exp=%dus gain=%.2fx score=%.1f dark=%d\n",
		   exposureUs, gain, score, dark ? 1 : 0);
	return dark;
}

void CameraApp::triggerStillFlash(const FrameData &frame)
{
	if (flashMode_ == FlashMode::Off || flashMode_ == FlashMode::Torch)
		return;
	if (flashMode_ == FlashMode::Auto && !stillFlashDark(frame))
		return;
	std::string detail;
	if (!pulseFlashHardware(80, &detail))
		g_printerr("pipa-camera-app: still flash failed: %s\n", detail.c_str());
}

void CameraApp::updateFlashUi()
{
	if (!flashButton_)
		return;
	const char *name = flashModeName(flashMode_);
	std::string tip = std::string("Flash: ") + name;
	if (flashMode_ == FlashMode::Torch)
		tip += " (LED on)";
	tip += " - tap to cycle";
	gtk_widget_set_tooltip_text(flashButton_, tip.c_str());
	const std::string a11y = std::string("Flash mode: ") + name;
	gtk_accessible_update_property(GTK_ACCESSIBLE(flashButton_),
		GTK_ACCESSIBLE_PROPERTY_LABEL, a11y.c_str(), -1);
	if (flashMode_ == FlashMode::Torch)
		gtk_widget_add_css_class(flashButton_, "open");
	else
		gtk_widget_remove_css_class(flashButton_, "open");
	if (flashIcon_)
		gtk_widget_queue_draw(flashIcon_);
	if (flashDrop_) {
		const guint wanted = static_cast<guint>(flashMode_);
		if (gtk_drop_down_get_selected(GTK_DROP_DOWN(flashDrop_)) != wanted)
			gtk_drop_down_set_selected(GTK_DROP_DOWN(flashDrop_), wanted);
	}
}

void CameraApp::setFlashMode(FlashMode mode, bool announce)
{
	if (mode == FlashMode::Torch) {
		if (!torchOn_)
			setTorch(true);
	} else if (torchOn_) {
		setTorch(false);
	}
	flashMode_ = mode;
	updateFlashUi();
	if (announce)
		showToast(std::string("Flash: ") + flashModeName(mode));
}

void CameraApp::cycleFlashMode()
{
	FlashMode next = FlashMode::Off;
	switch (flashMode_) {
	case FlashMode::Off: next = FlashMode::Auto; break;
	case FlashMode::Auto: next = FlashMode::On; break;
	case FlashMode::On: next = FlashMode::Torch; break;
	case FlashMode::Torch: next = FlashMode::Off; break;
	}
	setFlashMode(next, true);
}

void CameraApp::onFlashModeDropChanged(GObject *obj, GParamSpec *, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->suppressUi_)
		return;
	const guint selected = gtk_drop_down_get_selected(GTK_DROP_DOWN(obj));
	if (selected == GTK_INVALID_LIST_POSITION || selected > 3)
		return;
	if (static_cast<FlashMode>(selected) == self->flashMode_)
		return;
	self->setFlashMode(static_cast<FlashMode>(selected), true);
}


void CameraApp::setTorch(bool on)
{
	std::string detail;
	if (!setTorchHardware(on, &detail)) {
		g_printerr("pipa-camera-app: torch %s failed: %s\n", on ? "on" : "off",
			   detail.c_str());
		struct stat sb;
		const std::string path = ledPath("brightness");
		if (stat(path.c_str(), &sb) == 0)
			g_printerr("pipa-camera-app: %s mode=%04o uid=%d gid=%d euid=%d egid=%d\n",
				   path.c_str(), sb.st_mode & 07777, sb.st_uid, sb.st_gid,
				   static_cast<int>(geteuid()), static_cast<int>(getegid()));
		showError("Cannot control the flash LED: " + detail, false);
		return;
	}
	torchOn_ = on;
	if (!flashButton_)
		return;
	gtk_widget_set_tooltip_text(flashButton_, on ? "Turn torch off" : "Turn torch on");
	if (on)
		gtk_widget_add_css_class(flashButton_, "open");
	else
		gtk_widget_remove_css_class(flashButton_, "open");
}

void CameraApp::onFlashClicked(GtkButton *, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	self->cycleFlashMode();
}

void CameraApp::onPanelCloseClicked(GtkButton *, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	self->setPanelOpen(false, true);
}

gboolean CameraApp::onPanelScrollCapture(GtkEventControllerScroll *ctrl, double dx, double dy, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (!self->panelScroll_)
		return FALSE;
	GdkEvent *event = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(ctrl));
	if (!event)
		return FALSE;
	double x = 0.0;
	double y = 0.0;
	if (!gdk_event_get_position(event, &x, &y))
		return FALSE;
	GtkWidget *widget = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(ctrl));
	GtkNative *native = gtk_widget_get_native(widget);
	graphene_point_t surfacePoint =
		GRAPHENE_POINT_INIT(static_cast<float>(x), static_cast<float>(y));
	graphene_point_t localPoint;
	if (!native ||
		!gtk_widget_compute_point(GTK_WIDGET(native), widget, &surfacePoint, &localPoint))
		return FALSE;
	GtkWidget *target = gtk_widget_pick(widget, localPoint.x, localPoint.y, GTK_PICK_DEFAULT);
	bool overSlider = false;
	for (GtkWidget *w = target; w; w = gtk_widget_get_parent(w)) {
		if (GTK_IS_RANGE(w)) {
			overSlider = true;
			break;
		}
	}
	/* Not over a slider: let GtkScrolledWindow keep its normal (kinetic) scroll. */
	if (!overSlider)
		return FALSE;
	GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(
		GTK_SCROLLED_WINDOW(self->panelScroll_));
	if (!adj)
		return FALSE;
	const double page = gtk_adjustment_get_page_size(adj);
	const double step = std::max(40.0, page * 0.12);
	const double delta = (std::abs(dy) >= std::abs(dx) ? dy : dx) * step;
	const double lower = gtk_adjustment_get_lower(adj);
	const double upper = std::max(lower, gtk_adjustment_get_upper(adj) - page);
	const double value = clampD(gtk_adjustment_get_value(adj) + delta, lower, upper);
	gtk_adjustment_set_value(adj, value);
	return TRUE;
}

void CameraApp::onPanelScrollChanged(GtkAdjustment *, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	/* Debounce: while the panel adjustment moves, freeze preview redraws and
	 * timer-driven panel updates. One refresh follows 220 ms after it stops. */
	self->panelScrollQuietUntilUs_ = g_get_monotonic_time() + 220000;
}

void CameraApp::onCameraChanged(GObject *obj, GParamSpec *, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->suppressUi_)
		return;
	const guint selected = gtk_drop_down_get_selected(GTK_DROP_DOWN(obj));
	if (selected == GTK_INVALID_LIST_POSITION)
		return;
	if (static_cast<int>(selected) != self->selectedCamera_)
		self->selectCamera(static_cast<int>(selected));
}

void CameraApp::onResolutionChanged(GObject *obj, GParamSpec *, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->suppressUi_)
		return;
	const guint selected = gtk_drop_down_get_selected(GTK_DROP_DOWN(obj));
	if (selected == GTK_INVALID_LIST_POSITION)
		return;
	if (static_cast<int>(selected) != self->selectedResolution_)
		self->selectResolution(static_cast<int>(selected));
}

void CameraApp::onFpsButtonToggled(GtkToggleButton *button, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->suppressUi_)
		return;
	if (!gtk_toggle_button_get_active(button))
		return;
	for (int i = 0; i < 3; i++) {
		if (self->fpsButtons_[i] == GTK_WIDGET(button)) {
			self->setFpsIndex(i);
			return;
		}
	}
}

void CameraApp::onZoomScaleChanged(GtkRange *range, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->suppressUi_)
		return;
	self->setZoom(static_cast<float>(gtk_range_get_value(range)));
}

void CameraApp::onResetZoomClicked(GtkButton *, gpointer data)
{
	static_cast<CameraApp *>(data)->resetZoom();
}

void CameraApp::onViewfinderZoomBegin(GtkGestureZoom *, GdkEventSequence *, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	std::lock_guard<std::mutex> lock(self->mutex_);
	self->pinchStartZoom_ = self->zoom_;
}

void CameraApp::onViewfinderZoomChanged(GtkGestureZoom *, double scale, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->recording_.load())
		return;
	double start = 1.0;
	float current = 1.0f;
	{
		std::lock_guard<std::mutex> lock(self->mutex_);
		start = self->pinchStartZoom_;
		current = self->zoom_;
	}
	const float target = quantizeZoom(clampF(static_cast<float>(start * scale), 1.0f, 4.0f));
	if (std::abs(target - current) < 0.001f)
		return;
	self->setZoom(target);
}

void CameraApp::onViewfinderDoubleTap(GtkGestureClick *, int n_press, double, double, gpointer data)
{
	if (n_press != 2)
		return;
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->recording_.load())
		return;
	self->toggleZoomDoubleTap();
}

void CameraApp::onAfSwitchChanged(GObject *obj, GParamSpec *, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->suppressUi_)
		return;
	self->userToggleAutofocus(gtk_switch_get_active(GTK_SWITCH(obj)));
}

void CameraApp::onFocusOnceClicked(GtkButton *, gpointer data)
{
	static_cast<CameraApp *>(data)->userFocusOnce();
}

void CameraApp::onLensScaleChanged(GtkRange *range, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->suppressUi_)
		return;
	self->userLensSlider(gtk_range_get_value(range));
}

void CameraApp::onAutoExposureSwitchChanged(GObject *obj, GParamSpec *, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->suppressUi_)
		return;
	self->userToggleAutoExposure(gtk_switch_get_active(GTK_SWITCH(obj)));
}

void CameraApp::onExposureScaleChanged(GtkRange *range, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->suppressUi_)
		return;
	self->userExposureSlider(gtk_range_get_value(range));
}

void CameraApp::onGainScaleChanged(GtkRange *range, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->suppressUi_)
		return;
	self->userGainSlider(gtk_range_get_value(range));
}

void CameraApp::onContrastScaleChanged(GtkRange *range, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->suppressUi_)
		return;
	self->userContrastSlider(gtk_range_get_value(range));
}

void CameraApp::onGammaScaleChanged(GtkRange *range, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->suppressUi_)
		return;
	self->userGammaSlider(gtk_range_get_value(range));
}

void CameraApp::onResetImageClicked(GtkButton *, gpointer data)
{
	static_cast<CameraApp *>(data)->resetImage();
}

void CameraApp::onShutterClicked(GtkButton *, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->videoMode_) {
		if (self->recording_.load())
			self->stopVideoRecording(true);
		else
			self->startVideoRecording();
		return;
	}
	self->capturePhoto();
}

void CameraApp::onModeToggleToggled(GtkToggleButton *button, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->modeSync_)
		return;
	self->setVideoMode(gtk_toggle_button_get_active(button));
	/* setVideoMode()/syncModeButtons() keeps the button state in sync. */
}

void CameraApp::drawModeRecDot(GtkDrawingArea *, cairo_t *cr, int width, int height, gpointer)
{
	const double cx = width / 2.0;
	const double cy = height / 2.0;
	const double r = std::max(1.0, std::min(width, height) / 2.0 - 1.0);
	cairo_set_source_rgba(cr, 1.0, 0.27, 0.23, 1.0);
	cairo_arc(cr, cx, cy, r, 0.0, 2.0 * M_PI);
	cairo_fill(cr);
}

void CameraApp::onGalleryClicked(GtkButton *, gpointer data)
{
	static_cast<CameraApp *>(data)->openGallery();
}

void CameraApp::onFillModeToggled(GtkToggleButton *button, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->fillSync_ || !gtk_toggle_button_get_active(button))
		return;
	self->setFitPreview(button == GTK_TOGGLE_BUTTON(self->fitButton_));
}

void CameraApp::onDockSideToggled(GtkToggleButton *button, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->dockSync_ || !gtk_toggle_button_get_active(button))
		return;
	self->dockRight_ = button == GTK_TOGGLE_BUTTON(self->dockRightButton_);
	self->applyLayout(self->layoutW_, self->layoutH_);
}

void CameraApp::setFitPreview(bool fit)
{
	if (fitPreview_ == fit) {
		fillSync_ = true;
		if (fillButton_)
			gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(fillButton_), !fit);
		if (fitButton_)
			gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(fitButton_), fit);
		fillSync_ = false;
		return;
	}
	fitPreview_ = fit;
	fillSync_ = true;
	if (fillButton_)
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(fillButton_), !fit);
	if (fitButton_)
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(fitButton_), fit);
	fillSync_ = false;
	if (!destroyed_)
		queueViewfinderDraw();
}

void CameraApp::onSwitchCameraClicked(GtkButton *, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->cameras_.size() < 2)
		return;
	const int next = (self->selectedCamera_ + 1) % static_cast<int>(self->cameras_.size());
	self->selectCamera(next);
}

void CameraApp::onBannerRetryClicked(GtkButton *, gpointer data)
{
	static_cast<CameraApp *>(data)->retryLastAction();
}

void CameraApp::onWindowStateFlagsChanged(GtkWidget *widget, GtkStateFlags, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (widget == self->shutterButton_)
		self->onShutterStateChanged();
}

void CameraApp::onShutterFocusNotify(GObject *, GParamSpec *, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->shutterArea_)
		gtk_widget_queue_draw(self->shutterArea_);
}

void CameraApp::onFullscreenedChanged(GObject *obj, GParamSpec *, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->windowControls_)
		gtk_widget_set_visible(self->windowControls_,
				       !gtk_window_is_fullscreen(GTK_WINDOW(obj)));
	self->updateWindowCorners();
}

void CameraApp::updateWindowCorners()
{
	if (!window_ || !roundBox_)
		return;
	const bool rounded = !gtk_window_is_maximized(GTK_WINDOW(window_)) &&
			     !gtk_window_is_fullscreen(GTK_WINDOW(window_));
	PIPA_ROUND_BOX(roundBox_)->radius = rounded ? 14 : 0;
	gtk_widget_queue_draw(roundBox_);
}

void CameraApp::onMaximizedChanged(GObject *, GParamSpec *, gpointer data)
{
	static_cast<CameraApp *>(data)->updateWindowCorners();
}

gboolean CameraApp::onKeyPressed(GtkEventControllerKey *, guint keyval, guint, GdkModifierType state, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (keyval == GDK_KEY_Shift_L || keyval == GDK_KEY_Shift_R) {
		self->shiftHeld_ = true;
		return FALSE;
	}
	if (self->window_)
		gtk_window_set_focus_visible(GTK_WINDOW(self->window_), TRUE);
	self->queueDialDraws();
	if (self->shutterArea_)
		gtk_widget_queue_draw(self->shutterArea_);
	if (keyval == GDK_KEY_F11) {
		if (self->window_) {
			if (gtk_window_is_fullscreen(GTK_WINDOW(self->window_)))
				gtk_window_unfullscreen(GTK_WINDOW(self->window_));
			else
				gtk_window_fullscreen(GTK_WINDOW(self->window_));
		}
		return TRUE;
	}
	if ((state & GDK_CONTROL_MASK) && keyval == GDK_KEY_comma) {
		self->togglePanel(true);
		return TRUE;
	}
	if (keyval == GDK_KEY_Escape) {
		if (self->panelOpen_) {
			self->setPanelOpen(false, true);
			return TRUE;
		}
		return FALSE;
	}
	return FALSE;
}

gboolean CameraApp::onKeyReleased(GtkEventControllerKey *, guint keyval, guint, GdkModifierType, gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (keyval == GDK_KEY_Shift_L || keyval == GDK_KEY_Shift_R)
		self->shiftHeld_ = false;
	return FALSE;
}

/* ---------- timers / periodic UI ---------- */

gboolean CameraApp::onTimer(gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->destroyed_) {
		self->timerId_ = 0;
		return G_SOURCE_REMOVE;
	}
	self->updateUi();
	return G_SOURCE_CONTINUE;
}

void CameraApp::updateUi()
{
	if (rootOverlay_) {
		const int w = gtk_widget_get_width(rootOverlay_);
		const int h = gtk_widget_get_height(rootOverlay_);
		if (w > 0 && h > 0 && (w != layoutW_ || h != layoutH_))
			applyLayout(w, h);
	}

	uint64_t seq = 0;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		seq = frameSlots_[activeSlot_].sequence;
	}

	const gint64 now = g_get_monotonic_time();
	if (fpsLastTime_ == 0 || seq < fpsLastSequence_) {
		fpsLastTime_ = now;
		fpsLastSequence_ = seq;
		measuredValid_ = false;
	} else if (now - fpsLastTime_ >= 500000) {
		const double elapsed = (now - fpsLastTime_) / 1000000.0;
		const double fps = elapsed > 0.0 ? (seq - fpsLastSequence_) / elapsed : 0.0;
		fpsLastTime_ = now;
		fpsLastSequence_ = seq;
		if (streaming_ && uiMode_ == UiMode::Streaming && elapsed > 0.1) {
			measuredFps_ = fps;
			measuredValid_ = true;
		}
		refreshStatusPill();
	}

	if (fps120ProbeActive_ && now - fps120ProbeStartUs_ >= 1200000) {
		fps120ProbeActive_ = false;
		const uint64_t delta = seq >= fps120ProbeSeq_ ? seq - fps120ProbeSeq_ : 0;
		const double elapsed = (now - fps120ProbeStartUs_) / 1000000.0;
		const double fps = elapsed > 0.1 ? delta / elapsed : 0.0;
		if (selectedFpsIndex_ == 2 && fps < 90.0) {
			fps120Blocked_[selectedResolution_] = true;
			selectedFpsIndex_ = fps120ProbePrev_ == 2 ? 0 : fps120ProbePrev_;
			showError("120 fps is not supported at this resolution", false);
			refreshStatusPill();
			refreshUiFromState();
		}
	}

	if (now - lastMetaUiUs_ >= 100000) {
		lastMetaUiUs_ = now;
		refreshUiFromState(true);
	}
}

/* ---------- smoke ---------- */

gboolean CameraApp::onSmokeTimeout(gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	self->smokeTimerId_ = 0;
	self->runSmokeStep();
	return G_SOURCE_REMOVE;
}

void CameraApp::scheduleSmokeStep(guint delayMs)
{
	smokeTimerId_ = g_timeout_add(delayMs, onSmokeTimeout, this);
}

void CameraApp::runSmokeStep()
{
	smokeTimerId_ = 0;
	if (destroyed_)
		return;
	if (smokeStep_ == 0) {
		smokeStep_ = 1;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			focusMode_ = FocusMode::Manual;
			manualLensPosition_ = 300.0f;
			autoExposure_ = false;
			manualExposureTime_ = 30000;
			manualAnalogueGain_ = 10.0f;
			zoom_ = 1.0f;
			if (hasContrast_)
				contrast_ = 1.5f;
			if (hasGamma_)
				gamma_ = 3.0f;
			selectedFpsIndex_ = 0;
		}
		scheduleSmokeStep(1500);
		return;
	}
	if (smokeStep_ == 1) {
		smokeStep_ = 2;
		capturePhoto();
		scheduleSmokeStep(500);
		return;
	}
	if (smokeStep_ == 2) {
		int lens = -1;
		int exposure = -1;
		float gain = -1.0f;
		int afState = -1;
		float contrastMeta = -1.0f;
		float gammaMeta = -1.0f;
		int frameW = 0;
		int frameH = 0;
		int rotSteps = 0;
		int wl = 0;
		bool front = false;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			const FrameData &frame = frameSlots_[activeSlot_];
			lens = static_cast<int>(std::lround(frame.lensPosition));
			exposure = frame.exposureTime;
			gain = frame.analogueGain;
			afState = frame.afState;
			contrastMeta = frame.contrast;
			gammaMeta = frame.gamma;
			frameW = frame.width;
			frameH = frame.height;
			rotSteps = rotationSteps_;
			wl = wlTransform_;
			front = frontCamera_;
		}
		const bool controlsOk = hasFocus_ && std::abs(lens - 300) <= 3 &&
					std::abs(exposure - 30000) <= 2500 &&
					std::abs(gain - 10.0f) <= 0.5f;
		g_printerr("smoke controls: focus=%d lens=%d exposure=%d gain=%.2f afState=%d result=%s\n",
			   hasFocus_ ? 1 : 0, lens, exposure, gain, afState,
			   controlsOk ? "PASS" : "FAIL");

		bool imageOk = true;
		if (hasContrast_)
			imageOk = imageOk && (contrastMeta <= 0.0f || std::abs(contrastMeta - 1.5f) <= 0.25f);
		if (hasGamma_)
			imageOk = imageOk && (gammaMeta <= 0.0f || std::abs(gammaMeta - 3.0f) <= 0.5f);
		g_printerr("smoke image: contrast=%s meta=%.2f gamma=%s meta=%.2f result=%s\n",
			   hasContrast_ ? "1.50" : "n/a", contrastMeta,
			   hasGamma_ ? "3.00" : "n/a", gammaMeta,
			   imageOk ? "PASS" : "FAIL");

		const bool orientationOk =
			rotationStepsForWl(0, false) == 1 && rotationStepsForWl(0, true) == 1 &&
			rotationStepsForWl(1, false) == 2 && rotationStepsForWl(1, true) == 0 &&
			rotationStepsForWl(2, false) == 3 && rotationStepsForWl(2, true) == 3 &&
			rotationStepsForWl(3, false) == 0 && rotationStepsForWl(3, true) == 2 &&
			rotSteps == rotationStepsForWl(wl, front);
		g_printerr("smoke orientation: wl=%d front=%d rotSteps=%d result=%s\n",
			   wl, front ? 1 : 0, rotSteps, orientationOk ? "PASS" : "FAIL");

		/* zoom 2.0 capture check */
		{
			std::lock_guard<std::mutex> lock(mutex_);
			zoom_ = 2.0f;
		}
		const CaptureResult zr = capturePhoto();
		{
			std::lock_guard<std::mutex> lock(mutex_);
			zoom_ = 1.0f;
		}
		const int rotW = (rotSteps & 1) ? frameH : frameW;
		const int rotH = (rotSteps & 1) ? frameW : frameH;
		auto expectedEven = [](int value, int limit) {
			value = std::max(1, std::min(limit, value));
			if (value > 1 && (value & 1) && (limit % 2 == 0))
				value--;
			return value;
		};
		const int expSrcW = expectedEven(static_cast<int>(std::lround(rotW / 2.0)), rotW);
		const int expSrcH = expectedEven(static_cast<int>(std::lround(rotH / 2.0)), rotH);
		const bool zoomOk = zr.ok && zr.outW == rotW && zr.outH == rotH &&
				    zr.srcW == expSrcW && zr.srcH == expSrcH;
		g_printerr("smoke zoom: zoom=2.0 src=%dx%d out=%dx%d result=%s\n",
			   zr.srcW, zr.srcH, zr.outW, zr.outH, zoomOk ? "PASS" : "FAIL");

		smokeOk_ = controlsOk && imageOk && orientationOk && zoomOk;
		if (!smokeOk_) {
			gtk_window_close(GTK_WINDOW(window_));
			return;
		}
		smokeStep_ = 3;
		selectResolution(3);
		scheduleSmokeStep(1500);
		return;
	}
	if (smokeStep_ == 3) {
		int width = 0;
		int height = 0;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			const FrameData &frame = frameSlots_[activeSlot_];
			width = frame.width;
			height = frame.height;
		}
		const bool resOk = width == 3840 && height == 2160;
		smokeOk_ = smokeOk_ && resOk;
		g_printerr("smoke 4k: width=%d height=%d result=%s\n", width, height,
			   resOk ? "PASS" : "FAIL");
		if (!resOk) {
			gtk_window_close(GTK_WINDOW(window_));
			return;
		}
		{
			std::lock_guard<std::mutex> lock(mutex_);
			autoExposure_ = true;
			selectedFpsIndex_ = 1;
		}
		smokeStep_ = 4;
		selectResolution(1);
		scheduleSmokeStep(1500);
		return;
	}
	if (smokeStep_ == 4) {
		std::lock_guard<std::mutex> lock(mutex_);
		smokeStartSeq_ = frameSlots_[activeSlot_].sequence;
		smokeStartTime_ = g_get_monotonic_time();
		smokeStep_ = 5;
		scheduleSmokeStep(1000);
		return;
	}

	uint64_t endSeq;
	gint64 now = g_get_monotonic_time();
	{
		std::lock_guard<std::mutex> lock(mutex_);
		endSeq = frameSlots_[activeSlot_].sequence;
	}
	const double elapsed = (now - smokeStartTime_) / 1000000.0;
	const double fps = elapsed > 0.0 ?
		(static_cast<double>(endSeq - smokeStartSeq_) / elapsed) : 0.0;
	const bool fpsOk = fps >= 50.0;
	smokeOk_ = smokeOk_ && fpsOk;
	g_printerr("smoke 60fps: frames=%llu elapsed=%.2f fps=%.1f result=%s\n",
		   static_cast<unsigned long long>(endSeq - smokeStartSeq_),
		   elapsed, fps, fpsOk ? "PASS" : "FAIL");
	g_printerr("smoke: result=%s\n", smokeOk_ ? "PASS" : "FAIL");
	gtk_window_close(GTK_WINDOW(window_));
}

/* ---------- panel-scroll performance probe ---------- */

void CameraApp::startPerfScrollIfRequested()
{
	if (!perfScrollRequested_)
		return;
	perfScrollStartId_ = g_timeout_add(800, onPerfScrollStart, this);
}

gboolean CameraApp::onPerfScrollStart(gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	self->perfScrollStartId_ = 0;
	if (self->destroyed_)
		return G_SOURCE_REMOVE;
	if (self->perfScrollMode_ != 0)
		self->setPanelOpen(true, false);
	self->perfScrollActive_ = true;
	self->perfScrollStartUs_ = g_get_monotonic_time();
	self->perfScrollStartDraws_ = self->viewfinderDraws_;
	self->perfScrollValue_ = 0.0;
	self->perfScrollDir_ = 1;
	self->perfScrollTimerId_ = g_timeout_add(16, onPerfScrollTick, self);
	return G_SOURCE_REMOVE;
}

gboolean CameraApp::onPerfScrollTick(gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->destroyed_ || !self->perfScrollActive_) {
		self->perfScrollTimerId_ = 0;
		return G_SOURCE_REMOVE;
	}
	const gint64 now = g_get_monotonic_time();
	const double elapsed = (now - self->perfScrollStartUs_) / 1000000.0;
	if (elapsed >= 4.0) {
		const double fps = elapsed > 0.0 ?
			(static_cast<double>(self->viewfinderDraws_ - self->perfScrollStartDraws_) / elapsed) : 0.0;
		g_printerr("perf scroll: elapsed=%.2f preview_draws=%llu preview_fps=%.1f\n",
			   elapsed,
			   static_cast<unsigned long long>(self->viewfinderDraws_ - self->perfScrollStartDraws_),
			   fps);
		self->perfScrollActive_ = false;
		self->perfScrollTimerId_ = 0;
		gtk_window_close(GTK_WINDOW(self->window_));
		return G_SOURCE_REMOVE;
	}
	if (self->perfScrollMode_ == 2 && self->panelScroll_) {
		GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(
			GTK_SCROLLED_WINDOW(self->panelScroll_));
		const double maxVal = std::max(0.0, gtk_adjustment_get_upper(adj) -
						gtk_adjustment_get_page_size(adj));
		if (maxVal > 1.0) {
			self->perfScrollValue_ += self->perfScrollDir_ * maxVal / 120.0;
			if (self->perfScrollValue_ >= maxVal) {
				self->perfScrollValue_ = maxVal;
				self->perfScrollDir_ = -1;
			} else if (self->perfScrollValue_ <= 0.0) {
				self->perfScrollValue_ = 0.0;
				self->perfScrollDir_ = 1;
			}
			gtk_adjustment_set_value(adj, self->perfScrollValue_);
		}
	}
	return G_SOURCE_CONTINUE;
}

/* ---------- in-app UI snapshot hook ---------- */

void CameraApp::startSnapshotHookIfRequested()
{
	if (snapshotDir_.empty())
		return;
	g_mkdir_with_parents(snapshotDir_.c_str(), 0755);
	snapshotActive_ = true;
	snapshotPolls_ = 0;
	snapshotPollId_ = g_timeout_add(50, onSnapshotPoll, this);
}

gboolean CameraApp::onSnapshotPoll(gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	if (self->destroyed_) {
		self->snapshotPollId_ = 0;
		return G_SOURCE_REMOVE;
	}
	bool haveFrame = false;
	{
		std::lock_guard<std::mutex> lock(self->mutex_);
		haveFrame = self->displayedSequence_ != 0;
	}
	self->snapshotPolls_++;
	if (!haveFrame && self->snapshotPolls_ < 100)
		return G_SOURCE_CONTINUE;
	self->snapshotPollId_ = 0;
	self->snapshotTimerId_ = g_timeout_add(500, onSnapshotStep1, self);
	return G_SOURCE_REMOVE;
}

gboolean CameraApp::onSnapshotStep1(gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	self->snapshotTimerId_ = 0;
	if (self->destroyed_)
		return G_SOURCE_REMOVE;
	self->renderSnapshot("closed");
	self->setPanelOpen(true, false);
	self->snapshotTimerId_ = g_timeout_add(350, onSnapshotStep2, self);
	return G_SOURCE_REMOVE;
}

gboolean CameraApp::onSnapshotStep2(gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	self->snapshotTimerId_ = 0;
	if (self->destroyed_)
		return G_SOURCE_REMOVE;
	self->renderSnapshot("open");
	self->setPanelOpen(false, false);
	if (self->window_)
		gtk_window_close(GTK_WINDOW(self->window_));
	return G_SOURCE_REMOVE;
}

void CameraApp::renderSnapshot(const char *stateName)
{
	if (!rootOverlay_ || !window_ || snapshotDir_.empty() || destroyed_)
		return;
	if (!gtk_widget_get_realized(rootOverlay_))
		return;
	const int w = gtk_widget_get_width(rootOverlay_);
	const int h = gtk_widget_get_height(rootOverlay_);
	if (w <= 0 || h <= 0)
		return;
	if (!snapshotPaintable_) {
		g_printerr("pipa-camera-app: snapshot failed (no paintable)\n");
		return;
	}
	GtkSnapshot *snapshot = gtk_snapshot_new();
	gdk_paintable_snapshot(snapshotPaintable_, snapshot, w, h);
	GskRenderNode *node = gtk_snapshot_free_to_node(snapshot);
	if (!node) {
		g_printerr("pipa-camera-app: snapshot failed (no render node)\n");
		return;
	}
	GskRenderer *renderer = gtk_native_get_renderer(GTK_NATIVE(window_));
	if (!renderer) {
		gsk_render_node_unref(node);
		g_printerr("pipa-camera-app: snapshot failed (no renderer)\n");
		return;
	}
	const graphene_rect_t viewport = GRAPHENE_RECT_INIT(0.0f, 0.0f, static_cast<float>(w),
							    static_cast<float>(h));
	GdkTexture *texture = gsk_renderer_render_texture(renderer, node, &viewport);
	gsk_render_node_unref(node);
	if (!texture) {
		g_printerr("pipa-camera-app: snapshot failed (render_texture returned null)\n");
		return;
	}
	const std::string path = snapshotDir_ + "/ui-" + std::to_string(w) + "x" +
				 std::to_string(h) + "-panel-" + stateName + ".png";
	const int tw = gdk_texture_get_width(texture);
	const int th = gdk_texture_get_height(texture);
	gboolean ok = FALSE;
	if (tw == w && th == h) {
		ok = gdk_texture_save_to_png(texture, path.c_str());
	} else {
		/* Renderer may bake its scale factor into the texture; resize to logical size. */
		GBytes *bytes = gdk_texture_save_to_png_bytes(texture);
		if (bytes) {
			gsize size = 0;
			const guint8 *data = static_cast<const guint8 *>(g_bytes_get_data(bytes, &size));
			GdkPixbufLoader *loader = gdk_pixbuf_loader_new();
			if (gdk_pixbuf_loader_write(loader, data, size, nullptr) &&
			    gdk_pixbuf_loader_close(loader, nullptr)) {
				GdkPixbuf *pb = gdk_pixbuf_loader_get_pixbuf(loader);
				if (pb) {
					GdkPixbuf *scaled = gdk_pixbuf_scale_simple(pb, w, h,
										    GDK_INTERP_BILINEAR);
					if (scaled) {
						ok = gdk_pixbuf_save(scaled, path.c_str(), "png",
								     nullptr, NULL);
						g_object_unref(scaled);
					}
				}
			}
			g_object_unref(loader);
			g_bytes_unref(bytes);
		}
	}
	g_object_unref(texture);
	if (!ok)
		g_printerr("pipa-camera-app: snapshot save failed path=%s\n", path.c_str());
	else
		g_printerr("pipa-camera-app: snapshot saved %s (logical %dx%d texture %dx%d)\n",
			   path.c_str(), w, h, tw, th);
}

/* ---------- deterministic test shot hook ---------- */

void CameraApp::startTestShotIfRequested()
{
	if (!testShotActive_)
		return;
	g_mkdir_with_parents(testShotDir_.c_str(), 0755);
	testShotTimerId_ = g_timeout_add(2000, onTestShotTimeout, this);
}

gboolean CameraApp::onTestShotTimeout(gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	self->testShotTimerId_ = 0;
	if (self->destroyed_)
		return G_SOURCE_REMOVE;
	float zoom = 1.0f;
	{
		std::lock_guard<std::mutex> lock(self->mutex_);
		zoom = self->zoom_;
	}
	const bool front = self->camera_ && cameraIsFront(self->camera_);
	char name[128];
	snprintf(name, sizeof(name), "test-%s-%s-zoom%.1f.png",
		 front ? "front" : "back",
		 kResolutions[self->selectedResolution_].shortLabel, zoom);
	const std::string path = self->testShotDir_ + "/" + name;
	self->capturePhoto(path);
	self->testShotTimerId_ = g_timeout_add(150, onTestShotExit, self);
	return G_SOURCE_REMOVE;
}

gboolean CameraApp::onTestShotExit(gpointer data)
{
	CameraApp *self = static_cast<CameraApp *>(data);
	self->testShotTimerId_ = 0;
	if (!self->destroyed_ && self->window_)
		gtk_window_close(GTK_WINDOW(self->window_));
	return G_SOURCE_REMOVE;
}

/* ---------- PipaDial vfuncs + signal handlers ---------- */

static void pipa_dial_measure(GtkWidget *widget, GtkOrientation, int, int *minimum,
			      int *natural, int *minimum_baseline, int *natural_baseline)
{
	PipaDial *self = PIPA_DIAL(widget);
	/* Matches applyLayout; drawDialCairo fits the press scale inside. */
	const int size = (self->state && self->state->compact) ? 56 : 68;
	*minimum = size;
	*natural = size;
	if (minimum_baseline)
		*minimum_baseline = -1;
	if (natural_baseline)
		*natural_baseline = -1;
}

static void pipa_dial_snapshot(GtkWidget *widget, GtkSnapshot *snapshot)
{
	PipaDial *self = PIPA_DIAL(widget);
	if (!self->state || !self->state->app)
		return;
	const int w = gtk_widget_get_width(widget);
	const int h = gtk_widget_get_height(widget);
	if (w <= 0 || h <= 0)
		return;
	const graphene_rect_t bounds = GRAPHENE_RECT_INIT(0.0f, 0.0f, static_cast<float>(w),
							 static_cast<float>(h));
	PipaDialState *st = self->state;
	const int sf = std::max(1, gtk_widget_get_scale_factor(widget));
	const CameraApp::DialView view = st->app->dialView(static_cast<DialKind>(st->kind));
	const std::string key = std::to_string(w) + "x" + std::to_string(h) + "@" + std::to_string(sf) + ":" +
		(st->hover ? "1" : "0") + (st->pressed ? "1" : "0") + (st->dragging ? "1" : "0") +
		(gtk_widget_has_focus(widget) &&
		 st->app->window_ && gtk_window_get_focus_visible(GTK_WINDOW(st->app->window_)) ? "1" : "0") + ":" +
		(view.enabled ? "1" : "0") + (view.autoMode ? "1" : "0") + ":" +
		view.badge + ":" + view.value + ":" + std::to_string(std::lround(view.norm * 1000.0)) + ":" +
		std::to_string(std::lround(st->animScale * 100.0)) + ":" +
		std::to_string(std::lround(st->animFlash * 100.0));
	if (!st->cachedTex || st->cachedKey != key) {
		g_clear_object(&st->cachedTex);
		const int pw = w * sf;
		const int ph = h * sf;
		cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
		cairo_surface_set_device_scale(surf, sf, sf);
		cairo_t *cr = cairo_create(surf);
		st->app->drawDialCairo(st, cr, w, h);
		cairo_destroy(cr);
		cairo_surface_flush(surf);
		const int stride = cairo_image_surface_get_stride(surf);
		const unsigned char *data = cairo_image_surface_get_data(surf);
		GBytes *bytes = g_bytes_new(data, static_cast<gsize>(stride) * ph);
		st->cachedTex = gdk_memory_texture_new(pw, ph, GDK_MEMORY_B8G8R8A8_PREMULTIPLIED, bytes, stride);
		g_bytes_unref(bytes);
		cairo_surface_destroy(surf);
		st->cachedKey = key;
	}
	if (st->cachedTex)
		gtk_snapshot_append_texture(snapshot, st->cachedTex, &bounds);
}

static void pipa_dial_finalize(GObject *object)
{
	PipaDial *self = PIPA_DIAL(object);
	if (self->state->animTickId) {
		gtk_widget_remove_tick_callback(GTK_WIDGET(self), self->state->animTickId);
		self->state->animTickId = 0;
	}
	g_clear_object(&self->state->cachedTex);
	delete self->state;
	self->state = nullptr;
	G_OBJECT_CLASS(pipa_dial_parent_class)->finalize(object);
}

static void pipa_preview_snapshot(GtkWidget *widget, GtkSnapshot *snapshot)
{
	PipaPreview *self = PIPA_PREVIEW(widget);
	const int w = gtk_widget_get_width(widget);
	const int h = gtk_widget_get_height(widget);
	if (!self->state || !self->state->app)
		return;
	self->state->app->snapshotPreview(snapshot, w, h);
}

static void pipa_preview_finalize(GObject *object)
{
	PipaPreview *self = PIPA_PREVIEW(object);
	delete self->state;
	self->state = nullptr;
	G_OBJECT_CLASS(pipa_preview_parent_class)->finalize(object);
}

static void pipa_shutter_snapshot(GtkWidget *widget, GtkSnapshot *snapshot)
{
	PipaShutter *self = PIPA_SHUTTER(widget);
	const int w = gtk_widget_get_width(widget);
	const int h = gtk_widget_get_height(widget);
	if (!self->state || !self->state->app || w <= 0 || h <= 0)
		return;
	self->state->app->snapshotShutter(widget, self->state, snapshot, w, h);
}

static void pipa_shutter_finalize(GObject *object)
{
	PipaShutter *self = PIPA_SHUTTER(object);
	g_clear_object(&self->state->cachedTex);
	delete self->state;
	self->state = nullptr;
	G_OBJECT_CLASS(pipa_shutter_parent_class)->finalize(object);
}

static PipaDialState *dialStateForPointer(PipaDialState *st, DialKind *kindOut)
{
	if (!st || !st->widget || !st->app)
		return nullptr;
	const DialKind kind = static_cast<DialKind>(st->kind);
	if (!st->app->dialView(kind).enabled)
		return nullptr;
	if (kindOut)
		*kindOut = kind;
	return st;
}

static void dialResetPointerState(PipaDialState *st)
{
	st->pressed = false;
	st->dragging = false;
	st->startDist = 0.0;
}

static gboolean onDialAnimTick(GtkWidget *widget, GdkFrameClock *, gpointer data)
{
	PipaDialState *st = static_cast<PipaDialState *>(data);
	const gint64 now = g_get_monotonic_time();
	bool running = false;
	if (st->animScaleStartUs) {
		const double t = clampD((now - st->animScaleStartUs) / 120000.0, 0.0, 1.0);
		const double eased = 1.0 - std::pow(1.0 - t, 3.0); /* ease-out cubic */
		st->animScale = st->animScaleFrom + (st->animScaleTo - st->animScaleFrom) * eased;
		if (t >= 1.0)
			st->animScaleStartUs = 0;
		else
			running = true;
	}
	if (st->animFlashStartUs) {
		const double t = clampD((now - st->animFlashStartUs) / 220000.0, 0.0, 1.0);
		st->animFlash = 1.0 - t;
		if (t >= 1.0) {
			st->animFlash = 0.0;
			st->animFlashStartUs = 0;
		} else {
			running = true;
		}
	}
	gtk_widget_queue_draw(widget);
	if (!running) {
		st->animTickId = 0;
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void dialAnimStartTick(PipaDialState *st)
{
	if (!st->widget || st->animTickId)
		return;
	st->animTickId = gtk_widget_add_tick_callback(st->widget, onDialAnimTick, st, nullptr);
}

static void dialAnimPress(PipaDialState *st, bool down)
{
	if (!st->widget)
		return;
	const double target = down ? kDialPressScale : 1.0;
	if (st->app && !st->app->animationsEnabled()) {
		st->animScale = target;
		st->animScaleStartUs = 0;
		gtk_widget_queue_draw(st->widget);
		return;
	}
	st->animScaleFrom = st->animScale;
	st->animScaleTo = target;
	st->animScaleStartUs = g_get_monotonic_time();
	dialAnimStartTick(st);
}

static void dialAnimFlash(PipaDialState *st)
{
	if (!st->widget || (st->app && !st->app->animationsEnabled()))
		return;
	st->animFlash = 1.0;
	st->animFlashStartUs = g_get_monotonic_time();
	dialAnimStartTick(st);
}

static void onDialStylusDown(GtkGestureStylus *gesture, double x, double y, gpointer data)
{
	PipaDialState *st = static_cast<PipaDialState *>(data);
	if (!dialStateForPointer(st, nullptr))
		return;
	GdkEvent *event = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(gesture));
	if (event && gdk_event_get_event_type(event) == GDK_BUTTON_PRESS &&
	    gdk_button_event_get_button(event) != GDK_BUTTON_PRIMARY)
		return;
	/* GtkGestureStylus emits raw signals without claiming the sequence;
	 * claim it so motion/release keep arriving while outside the dial. */
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	st->pressed = true;
	st->dragging = false;
	st->startDist = 0.0;
	st->pressX = x;
	st->pressY = y;
	dialAnimPress(st, true);
	gtk_widget_grab_focus(st->widget);
	gtk_widget_queue_draw(st->widget);
}

static void onDialStylusMotion(GtkGestureStylus *, double x, double y, gpointer data)
{
	PipaDialState *st = static_cast<PipaDialState *>(data);
	DialKind kind;
	if (!st || !st->pressed || !dialStateForPointer(st, &kind))
		return;
	const double W = gtk_widget_get_width(st->widget);
	const double H = gtk_widget_get_height(st->widget);
	const double cx = W / 2.0;
	const double cy = H / 2.0;
	const double travel = std::hypot(x - st->pressX, y - st->pressY);
	if (!st->dragging) {
		if (travel < 6.0)
			return;
		st->startNorm = st->app->dialDragStartNorm(kind);
		st->startDist = std::hypot(st->pressX - cx, st->pressY - cy);
		st->app->dialEnsureManual(kind);
		st->dragging = true;
	}
	/* Radial drag: signed distance along the press direction. Dragging out
	 * increases, dragging back past the knob/centre keeps decreasing. A
	 * small dead zone kills jitter, then the result is clamped. */
	double delta;
	if (st->startDist >= 4.0) {
		const double dirX = (st->pressX - cx) / st->startDist;
		const double dirY = (st->pressY - cy) / st->startDist;
		delta = (x - cx) * dirX + (y - cy) * dirY - st->startDist;
	} else {
		delta = std::hypot(x - cx, y - cy);
	}
	const double deadZone = 4.0;
	if (std::abs(delta) <= deadZone)
		return;
	delta -= std::copysign(deadZone, delta);
	const double spanPx = st->app->shiftHeld_ ? 260.0 : 130.0;
	const double norm = clampD(st->startNorm + delta / spanPx, 0.0, 1.0);
	st->app->dialSetNormalized(kind, norm, false);
}

static void onDialStylusUp(GtkGestureStylus *, double x, double y, gpointer data)
{
	PipaDialState *st = static_cast<PipaDialState *>(data);
	DialKind kind;
	if (!st || !st->pressed)
		return;
	const bool wasDragging = st->dragging;
	dialResetPointerState(st);
	dialAnimPress(st, false);
	if (st->widget)
		gtk_widget_queue_draw(st->widget);
	if (wasDragging || !dialStateForPointer(st, &kind))
		return;
	const double W = gtk_widget_get_width(st->widget);
	const double H = gtk_widget_get_height(st->widget);
	const double cx = W / 2.0;
	const double cy = H / 2.0;
	const double pressDist = std::hypot(st->pressX - cx, st->pressY - cy);
	const double travel = std::hypot(x - st->pressX, y - st->pressY);
	const double centerRadius = 0.32 * std::min(W, H);
	if (pressDist <= centerRadius && travel < 6.0) {
		dialAnimFlash(st);
		st->app->dialCenterTap(kind);
	}
}

static void onDialGestureCancel(GtkGesture *, GdkEventSequence *, gpointer data)
{
	PipaDialState *st = static_cast<PipaDialState *>(data);
	if (!st)
		return;
	dialResetPointerState(st);
	dialAnimPress(st, false);
	if (st->widget)
		gtk_widget_queue_draw(st->widget);
}

static void onDialScrollReset(GtkEventControllerScroll *, gpointer data)
{
	PipaDialState *st = static_cast<PipaDialState *>(data);
	if (st)
		st->scrollAccum = 0.0;
}

static gboolean onDialScroll(GtkEventControllerScroll *ctrl, double dx, double dy, gpointer data)
{
	PipaDialState *st = static_cast<PipaDialState *>(data);
	DialKind kind;
	if (!dialStateForPointer(st, &kind))
		return FALSE;
	if (std::abs(dx) > std::abs(dy))
		dy = dx;
	if (dy == 0.0)
		return FALSE;
	/* Accept discrete wheel notches and smooth touchpad surface deltas. */
	const GdkScrollUnit unit = gtk_event_controller_scroll_get_unit(ctrl);
	const double threshold = unit == GDK_SCROLL_UNIT_WHEEL ? 1.0 : 10.0;
	st->scrollAccum += dy;
	int steps = 0;
	while (st->scrollAccum >= threshold && steps < 2) {
		st->scrollAccum -= threshold;
		steps++;
	}
	while (st->scrollAccum <= -threshold && steps > -2) {
		st->scrollAccum += threshold;
		steps--;
	}
	st->scrollAccum = clampD(st->scrollAccum, -threshold, threshold);
	for (int i = 0; i < std::abs(steps); i++)
		st->app->dialScroll(kind, steps > 0 ? 1.0 : -1.0);
	return TRUE;
}

static gboolean onDialKeyPressed(GtkEventControllerKey *, guint keyval, guint,
				 GdkModifierType state, gpointer data)
{
	PipaDialState *st = static_cast<PipaDialState *>(data);
	if (!st || !st->app)
		return FALSE;
	return st->app->handleDialKey(static_cast<DialKind>(st->kind), keyval, state) ? TRUE : FALSE;
}

static void onDialMotionEnter(GtkEventControllerMotion *, double, double, gpointer data)
{
	PipaDialState *st = static_cast<PipaDialState *>(data);
	if (!st || !st->widget)
		return;
	st->hover = true;
	gtk_widget_queue_draw(st->widget);
}

static void onDialMotionLeave(GtkEventControllerMotion *, gpointer data)
{
	PipaDialState *st = static_cast<PipaDialState *>(data);
	if (!st || !st->widget)
		return;
	st->hover = false;
	gtk_widget_queue_draw(st->widget);
}

static void onDialFocusChanged(GtkEventControllerFocus *, gpointer data)
{
	PipaDialState *st = static_cast<PipaDialState *>(data);
	if (st && st->widget)
		gtk_widget_queue_draw(st->widget);
}

/* ---------- Wayland output watcher ---------- */

WlOutputWatcher::~WlOutputWatcher()
{
	stop_.store(true);
	if (thread_.joinable())
		thread_.join();
	for (auto &entry : outputs_) {
		if (entry.second->output)
			wl_output_destroy(entry.second->output);
	}
	if (registry_)
		wl_registry_destroy(registry_);
	if (display_)
		wl_display_disconnect(display_);
}

void WlOutputWatcher::start()
{
	thread_ = std::thread([this]() { run(); });
}

void WlOutputWatcher::run()
{
	display_ = wl_display_connect(nullptr);
	if (!display_) {
		g_printerr("pipa-camera-app: Wayland output listener unavailable (%s); using wl transform 0\n",
			   strerror(errno));
		return;
	}
	registry_ = wl_display_get_registry(display_);
	if (!registry_) {
		g_printerr("pipa-camera-app: Wayland registry unavailable; using wl transform 0\n");
		return;
	}
	wl_registry_add_listener(registry_, &kRegistryListener, this);
	if (wl_display_roundtrip(display_) < 0 || wl_display_roundtrip(display_) < 0) {
		g_printerr("pipa-camera-app: Wayland roundtrip failed; using wl transform 0\n");
		return;
	}
	emitIfChanged();
	while (!stop_.load()) {
		while (wl_display_prepare_read(display_) != 0) {
			if (wl_display_dispatch_pending(display_) < 0)
				return;
		}
		if (wl_display_flush(display_) < 0 && errno != EAGAIN) {
			wl_display_cancel_read(display_);
			break;
		}
		struct pollfd pfd;
		pfd.fd = wl_display_get_fd(display_);
		pfd.events = POLLIN;
		pfd.revents = 0;
		const int ret = poll(&pfd, 1, 100);
		if (ret > 0) {
			if (pfd.revents & (POLLIN | POLLERR | POLLHUP)) {
				if (wl_display_read_events(display_) < 0)
					break;
			} else {
				wl_display_cancel_read(display_);
			}
		} else {
			wl_display_cancel_read(display_);
			if (ret < 0 && errno != EINTR)
				break;
		}
		if (wl_display_dispatch_pending(display_) < 0)
			break;
	}
}

void WlOutputWatcher::onRegistryGlobal(void *data, wl_registry *registry, uint32_t name,
				       const char *interface, uint32_t version)
{
	static_cast<WlOutputWatcher *>(data)->handleGlobal(registry, name, interface, version);
}

void WlOutputWatcher::onRegistryGlobalRemove(void *data, wl_registry *, uint32_t name)
{
	static_cast<WlOutputWatcher *>(data)->handleGlobalRemove(name);
}

void WlOutputWatcher::handleGlobal(wl_registry *registry, uint32_t name,
				   const char *interface, uint32_t version)
{
	if (g_strcmp0(interface, "wl_output") != 0)
		return;
	const uint32_t bindVersion = std::min<uint32_t>(version, 4);
	auto info = std::make_unique<WlOutputInfo>();
	info->watcher = this;
	info->globalName = name;
	info->version = bindVersion;
	info->output = static_cast<wl_output *>(wl_registry_bind(registry, name,
								  &wl_output_interface, bindVersion));
	if (!info->output)
		return;
	wl_output_add_listener(info->output, &kOutputListener, info.get());
	outputs_[name] = std::move(info);
}

void WlOutputWatcher::handleGlobalRemove(uint32_t name)
{
	auto it = outputs_.find(name);
	if (it == outputs_.end())
		return;
	if (it->second->output)
		wl_output_destroy(it->second->output);
	outputs_.erase(it);
	emitIfChanged();
}

void WlOutputWatcher::onOutputGeometry(void *data, wl_output *, int32_t, int32_t, int32_t,
				       int32_t, int32_t, const char *, const char *, int32_t transform)
{
	WlOutputInfo *info = static_cast<WlOutputInfo *>(data);
	if (info && info->watcher)
		info->watcher->handleGeometry(info, transform);
}

void WlOutputWatcher::onOutputMode(void *data, wl_output *, uint32_t, int32_t, int32_t, int32_t)
{
	(void)data;
}

void WlOutputWatcher::onOutputDone(void *data, wl_output *)
{
	WlOutputInfo *info = static_cast<WlOutputInfo *>(data);
	if (info && info->watcher)
		info->watcher->handleDone(info);
}

void WlOutputWatcher::onOutputScale(void *data, wl_output *, int32_t)
{
	(void)data;
}

void WlOutputWatcher::onOutputName(void *data, wl_output *, const char *name)
{
	WlOutputInfo *info = static_cast<WlOutputInfo *>(data);
	if (info && info->watcher)
		info->watcher->handleName(info, name);
}

void WlOutputWatcher::onOutputDescription(void *data, wl_output *, const char *)
{
	(void)data;
}

void WlOutputWatcher::handleGeometry(WlOutputInfo *info, int32_t transform)
{
	int value = -1;
	switch (transform) {
	case WL_OUTPUT_TRANSFORM_NORMAL:
		value = 0;
		break;
	case WL_OUTPUT_TRANSFORM_90:
		value = 1;
		break;
	case WL_OUTPUT_TRANSFORM_180:
		value = 2;
		break;
	case WL_OUTPUT_TRANSFORM_270:
		value = 3;
		break;
	default:
		return;
	}
	info->pendingTransform = value;
	info->hasPendingTransform = true;
	if (info->version < 2) {
		info->transform = value;
		info->hasPendingTransform = false;
		emitIfChanged();
	}
}

void WlOutputWatcher::handleName(WlOutputInfo *info, const char *name)
{
	if (!info)
		return;
	info->pendingName = name ? name : "";
}

void WlOutputWatcher::handleDone(WlOutputInfo *info)
{
	if (!info)
		return;
	if (info->hasPendingTransform) {
		info->transform = info->pendingTransform;
		info->hasPendingTransform = false;
	}
	if (!info->pendingName.empty()) {
		info->name = info->pendingName;
		info->pendingName.clear();
	}
	emitIfChanged();
}

void WlOutputWatcher::emitIfChanged()
{
	const WlOutputInfo *selected = nullptr;
	for (const auto &entry : outputs_) {
		const WlOutputInfo *info = entry.second.get();
		if (info->transform < 0)
			continue;
		if (!selected || info->name == "DSI-1")
			selected = info;
		if (selected->name == "DSI-1")
			break;
	}
	if (!selected)
		return;
	if (selected->name == lastSelectedName_ && selected->transform == lastTransform_)
		return;
	lastSelectedName_ = selected->name;
	lastTransform_ = selected->transform;
	if (app_)
		app_->onWlTransformFromThread(selected->transform);
}

} /* namespace */

int main(int argc, char **argv)
{
	if (g_getenv("PIPA_CAMERA_TEST_TORCH")) {
		std::string detail;
		bool ok = setTorchHardware(true, &detail);
		g_printerr("torch test: on %s%s%s\n", ok ? "ok" : "FAILED",
			   ok ? "" : ": ", ok ? "" : detail.c_str());
		if (ok) {
			g_usleep(1000000);
			ok = setTorchHardware(false, &detail);
			g_printerr("torch test: off %s%s%s\n", ok ? "ok" : "FAILED",
				   ok ? "" : ": ", ok ? "" : detail.c_str());
		}
		if (!ok)
			return 2;
		std::string strobeDetail;
		if (pulseFlashHardware(50, &strobeDetail))
			g_printerr("torch test: strobe pulse ok\n");
		else
			g_printerr("torch test: strobe pulse skipped: %s\n", strobeDetail.c_str());
		return 0;
	}
	const char *flashTest = g_getenv("PIPA_CAMERA_TEST_FLASH_MODE");
	if (flashTest && *flashTest) {
		const std::string mode = flashTest;
		std::string detail;
		bool ok = false;
		if (mode == "off") {
			ok = setTorchHardware(false, &detail);
		} else if (mode == "torch") {
			ok = setTorchHardware(true, &detail);
			if (ok) {
				g_usleep(1000000);
				ok = setTorchHardware(false, &detail);
			}
		} else if (mode == "on" || mode == "auto") {
			ok = pulseFlashHardware(50, &detail);
		} else {
			g_printerr("flash test: invalid mode '%s' (want off|auto|on|torch)\n",
			   flashTest);
			return 2;
		}
		g_printerr("flash test: mode=%s %s%s%s\n", mode.c_str(), ok ? "ok" : "FAILED",
		   ok ? "" : ": ", ok ? "" : detail.c_str());
		return ok ? 0 : 2;
	}

	CameraApp app;
	return app.run(argc, argv);
}
