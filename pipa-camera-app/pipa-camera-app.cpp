// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * pipa-camera-app: small libcamera client for Xiaomi Pad 6 with resolution
 * selection, manual focus and manual exposure controls.
 */

#include <cairo.h>
#include <gtk/gtk.h>
#include <gdk-pixbuf/gdk-pixbuf.h>

#include <libcamera/libcamera.h>
#include <libcamera/control_ids.h>
#include <libcamera/formats.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <vector>

using namespace libcamera;

namespace {

struct Resolution {
	const char *label;
	unsigned int width;
	unsigned int height;
};

const Resolution kResolutions[] = {
	{ "1280x720", 1280, 720 },
	{ "1920x1080", 1920, 1080 },
	{ "2560x1440", 2560, 1440 },
	{ "3840x2160", 3840, 2160 },
};

constexpr int kDefaultResolution = 2;
constexpr int kDefaultCamera = 0;

enum class FocusMode {
	Continuous,
	Manual,
	TriggerPending,
	Triggered,
};

struct FrameData {
	std::vector<uint8_t> pixels;
	int width = 0;
	int height = 0;
	uint64_t sequence = 0;
	int afState = -1;
	int focusFom = -1;
	float lensPosition = 0.0f;
	int exposureTime = 0;
	float analogueGain = 0.0f;
};

class CameraApp {
public:
	CameraApp() = default;
	~CameraApp() = default;

	int run(int argc, char **argv)
	{
		app_ = gtk_application_new("org.pipa.CameraApp",
					   G_APPLICATION_DEFAULT_FLAGS);
		g_signal_connect(app_, "activate", G_CALLBACK(onActivate), this);
		smokeTest_ = g_getenv("PIPA_CAMERA_SMOKE") != nullptr;
		int status = g_application_run(G_APPLICATION(app_), argc, argv);
		g_object_unref(app_);
		app_ = nullptr;
		if (smokeTest_ && status == 0)
			return smokeOk_ ? 0 : 2;
		return status;
	}

private:
	/* libcamera state */
	CameraManager manager_;
	std::vector<std::shared_ptr<Camera>> cameras_;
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
	std::atomic<bool> running_{ false };

	struct BufferMap {
		FrameBuffer *buffer;
		void *data;
		size_t length;
	};
	std::vector<BufferMap> mappings_;

	/* Shared UI/camera state */
	std::mutex mutex_;
	FrameData frame_;
	uint64_t displayedSequence_ = 0;
	FocusMode focusMode_ = FocusMode::Continuous;
	float manualLensPosition_ = 0.0f;
	bool autoExposure_ = true;
	int manualExposureTime_ = 10000;
	float manualAnalogueGain_ = 1.0f;
	int selectedCamera_ = kDefaultCamera;
	int selectedResolution_ = kDefaultResolution;
	bool suppressUi_ = false;

	/* GTK state */
	GtkApplication *app_ = nullptr;
	GtkWidget *window_ = nullptr;
	GtkWidget *cameraDrop_ = nullptr;
	GtkWidget *resolutionDrop_ = nullptr;
	GtkWidget *drawArea_ = nullptr;
	GtkWidget *statusLabel_ = nullptr;
	GtkWidget *afStateLabel_ = nullptr;
	GtkWidget *exposureLabel_ = nullptr;
	GtkWidget *focusScale_ = nullptr;
	GtkWidget *exposureScale_ = nullptr;
	GtkWidget *gainScale_ = nullptr;
	GtkWidget *autoExposureCheck_ = nullptr;
	guint timerId_ = 0;
	bool destroyed_ = false;
	bool smokeTest_ = false;
	bool smokeOk_ = false;
	int smokeStep_ = 0;
	guint smokeTimerId_ = 0;

	/* ---------- camera helpers ---------- */

	static std::string cameraName(const std::shared_ptr<Camera> &cam)
	{
		if (cam->id().find("camera@10") != std::string::npos)
			return "Back camera (OV13B10)";
		if (cam->id().find("camera@20") != std::string::npos)
			return "Front camera (HI846)";
		return cam->id();
	}

	static std::string afStateName(int state)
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

	bool hasControl(const ControlId &id) const
	{
		return camera_ && camera_->controls().count(id.id()) > 0;
	}

	void setStatus(const std::string &text)
	{
		if (statusLabel_)
			gtk_label_set_text(GTK_LABEL(statusLabel_), text.c_str());
	}

	void updateControlSensitivity()
	{
		if (destroyed_ || !focusScale_)
			return;
		const bool focus = hasFocus_ && streaming_;
		gtk_widget_set_sensitive(focusScale_, focus);
		gtk_widget_set_sensitive(autoExposureCheck_, hasExposure_ && streaming_);
		gtk_widget_set_sensitive(exposureScale_, hasExposure_ && streaming_ && !autoExposure_);
		gtk_widget_set_sensitive(gainScale_, hasExposure_ && streaming_ && !autoExposure_);
	}

	void applyControls(Request *req)
	{
		req->controls().clear();

		FocusMode focusMode;
		float lensPosition;
		bool autoExposure;
		int exposureTime;
		float analogueGain;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			focusMode = focusMode_;
			lensPosition = manualLensPosition_;
			autoExposure = autoExposure_;
			exposureTime = manualExposureTime_;
			analogueGain = manualAnalogueGain_;
			if (focusMode_ == FocusMode::TriggerPending)
				focusMode_ = FocusMode::Triggered;
		}

		if (hasFocus_) {
			switch (focusMode) {
			case FocusMode::Continuous:
				req->controls().set(controls::AfMode,
						    controls::AfModeContinuous);
				req->controls().set(controls::AfPause,
						    controls::AfPauseResume);
				break;
			case FocusMode::Manual:
				req->controls().set(controls::AfMode,
						    controls::AfModeManual);
				req->controls().set(controls::LensPosition,
						    lensPosition);
				break;
			case FocusMode::TriggerPending:
				req->controls().set(controls::AfMode,
						    controls::AfModeAuto);
				req->controls().set(controls::AfTrigger,
						    controls::AfTriggerStart);
				break;
			case FocusMode::Triggered:
				break;
			}
		}

		if (!hasExposure_)
			return;
		if (autoExposure) {
			req->controls().set(controls::ExposureTimeMode,
					    controls::ExposureTimeModeAuto);
			req->controls().set(controls::AnalogueGainMode,
					    controls::AnalogueGainModeAuto);
			return;
		}
		req->controls().set(controls::ExposureTimeMode,
				    controls::ExposureTimeModeManual);
		req->controls().set(controls::AnalogueGainMode,
				    controls::AnalogueGainModeManual);
		req->controls().set(controls::ExposureTime, exposureTime);
		req->controls().set(controls::AnalogueGain, analogueGain);
	}

	void onRequestComplete(Request *req)
	{
		if (!running_.load(std::memory_order_acquire))
			return;

		if (req->status() == Request::RequestComplete) {
			FrameBuffer *fb = req->findBuffer(stream_);
			const BufferMap *map = nullptr;
			for (const BufferMap &candidate : mappings_) {
				if (candidate.buffer == fb) {
					map = &candidate;
					break;
				}
			}
			if (map && frameWidth_ > 0 && frameHeight_ > 0) {
				FrameData next;
				next.width = frameWidth_;
				next.height = frameHeight_;
				next.pixels.resize(static_cast<size_t>(frameWidth_) * frameHeight_ * 4);
				const uint8_t *src = static_cast<const uint8_t *>(map->data);
				for (int y = 0; y < frameHeight_; y++) {
					memcpy(next.pixels.data() +
					       static_cast<size_t>(y) * frameWidth_ * 4,
					       src + static_cast<size_t>(y) * frameStride_,
					       static_cast<size_t>(frameWidth_) * 4);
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

				std::lock_guard<std::mutex> lock(mutex_);
				next.sequence = frame_.sequence + 1;
				frame_ = std::move(next);
			}
		}

		if (!running_.load(std::memory_order_acquire))
			return;
		req->reuse(Request::ReuseBuffers);
		applyControls(req);
		camera_->queueRequest(req);
	}

	bool startStream()
	{
		stopStream(false);
		if (!camera_) {
			setStatus("No camera available");
			return false;
		}
		if (!acquired_) {
			if (camera_->acquire() < 0) {
				setStatus("Failed to acquire camera");
				return false;
			}
			acquired_ = true;
		}

		config_ = camera_->generateConfiguration({ StreamRole::Viewfinder });
		if (!config_ || config_->empty()) {
			setStatus("Failed to create camera configuration");
			return false;
		}

		StreamConfiguration &cfg = config_->at(0);
		const Resolution &res = kResolutions[selectedResolution_];
		cfg.size = { res.width, res.height };
		cfg.pixelFormat = formats::XRGB8888;
		if (config_->validate() == CameraConfiguration::Invalid) {
			setStatus("Invalid camera configuration");
			return false;
		}
		if (cfg.pixelFormat != formats::XRGB8888) {
			setStatus("Camera does not support XRGB8888");
			return false;
		}
		if (camera_->configure(config_.get()) < 0) {
			setStatus("Failed to configure camera");
			return false;
		}

		hasFocus_ = hasControl(controls::AfMode);
		hasExposure_ = hasControl(controls::ExposureTime) &&
			       hasControl(controls::ExposureTimeMode) &&
			       hasControl(controls::AnalogueGainMode);
		updateControlSensitivity();

		stream_ = cfg.stream();
		frameWidth_ = cfg.size.width;
		frameHeight_ = cfg.size.height;
		frameStride_ = cfg.stride;
		allocator_ = std::make_unique<FrameBufferAllocator>(camera_);
		if (allocator_->allocate(stream_) < 0) {
			setStatus("Failed to allocate buffers");
			return false;
		}

		mappings_.clear();
		for (const auto &buffer : allocator_->buffers(stream_)) {
			const auto &plane = buffer->planes()[0];
			void *data = mmap(nullptr, plane.length, PROT_READ, MAP_SHARED,
					  plane.fd.get(), 0);
			if (data == MAP_FAILED) {
				setStatus("Failed to map camera buffer");
				stopStream(false);
				return false;
			}
			mappings_.push_back({ buffer.get(), data, plane.length });
		}

		for (const auto &buffer : allocator_->buffers(stream_)) {
			std::unique_ptr<Request> req = camera_->createRequest();
			if (!req || req->addBuffer(stream_, buffer.get())) {
				setStatus("Failed to create request");
				stopStream(false);
				return false;
			}
			requests_.push_back(std::move(req));
		}

		{
			std::lock_guard<std::mutex> lock(mutex_);
			frame_ = FrameData{};
			displayedSequence_ = 0;
		}

		running_.store(true, std::memory_order_release);
		camera_->requestCompleted.connect(this, &CameraApp::onRequestComplete);
		if (camera_->start() < 0) {
			running_.store(false, std::memory_order_release);
			camera_->requestCompleted.disconnect(this);
			setStatus("Failed to start camera");
			stopStream(false);
			return false;
		}
		streaming_ = true;
		for (auto &req : requests_) {
			applyControls(req.get());
			camera_->queueRequest(req.get());
		}

		char text[128];
		snprintf(text, sizeof(text), "Streaming %ux%u %s%s", cfg.size.width,
			 cfg.size.height, cfg.pixelFormat.toString().c_str(),
			 hasFocus_ ? " / focus" : "");
		setStatus(text);
		updateControlSensitivity();
		return true;
	}

	void stopStream(bool releaseCamera)
	{
		running_.store(false, std::memory_order_release);
		if (camera_ && streaming_) {
			camera_->stop();
			streaming_ = false;
		}
		if (camera_)
			camera_->requestCompleted.disconnect(this);
		requests_.clear();
		for (const BufferMap &map : mappings_)
			munmap(map.data, map.length);
		mappings_.clear();
		allocator_.reset();
		config_.reset();
		stream_ = nullptr;
		frameWidth_ = 0;
		frameHeight_ = 0;
		frameStride_ = 0;
		hasFocus_ = false;
		hasExposure_ = false;
		updateControlSensitivity();
		if (releaseCamera && camera_ && acquired_) {
			camera_->release();
			acquired_ = false;
		}
	}

	void selectCamera(int index)
	{
		if (index < 0 || static_cast<size_t>(index) >= cameras_.size())
			return;
		stopStream(true);
		selectedCamera_ = index;
		camera_ = cameras_[index];
		startStream();
	}

	void selectResolution(int index)
	{
		if (index < 0 || static_cast<size_t>(index) >= G_N_ELEMENTS(kResolutions))
			return;
		selectedResolution_ = index;
		startStream();
	}

	/* ---------- photo capture ---------- */

	void capturePhoto()
	{
		FrameData snapshot;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (frame_.pixels.empty()) {
				setStatus("No frame to capture");
				return;
			}
			snapshot = frame_;
		}

		GdkPixbuf *pixbuf = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8,
						   snapshot.width, snapshot.height);
		if (!pixbuf) {
			setStatus("Failed to allocate image");
			return;
		}
		const int rowstride = gdk_pixbuf_get_rowstride(pixbuf);
		guchar *dst = gdk_pixbuf_get_pixels(pixbuf);
		for (int y = 0; y < snapshot.height; y++) {
			const uint8_t *src = snapshot.pixels.data() +
					     static_cast<size_t>(y) * snapshot.width * 4;
			guchar *row = dst + static_cast<size_t>(y) * rowstride;
			for (int x = 0; x < snapshot.width; x++) {
				/* XRGB8888 is B,G,R,X in memory. */
				row[x * 3 + 0] = src[x * 4 + 2];
				row[x * 3 + 1] = src[x * 4 + 1];
				row[x * 3 + 2] = src[x * 4 + 0];
			}
		}

		const char *pictures = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
		std::string dir = pictures ? pictures : (std::string(g_get_home_dir()) + "/Pictures");
		dir += "/Camera";
		g_mkdir_with_parents(dir.c_str(), 0755);
		char stamp[32];
		time_t now = time(nullptr);
		struct tm tm;
		localtime_r(&now, &tm);
		strftime(stamp, sizeof(stamp), "%Y-%m-%d %H-%M-%S", &tm);
		std::string path = dir + "/Pipa Camera " + stamp + ".png";
		GError *error = nullptr;
		if (!gdk_pixbuf_save(pixbuf, path.c_str(), "png", &error, NULL)) {
			setStatus(std::string("Save failed: ") + (error ? error->message : "unknown"));
			g_clear_error(&error);
		} else {
			setStatus("Saved " + path);
		}
		g_object_unref(pixbuf);
	}

	/* ---------- GTK callbacks ---------- */

	static void onActivate(GtkApplication *app, gpointer data)
	{
		static_cast<CameraApp *>(data)->createWindow(app);
	}

	static void onWindowDestroy(GtkWidget *, gpointer data)
	{
		CameraApp *self = static_cast<CameraApp *>(data);
		self->destroyed_ = true;
		self->drawArea_ = nullptr;
		self->focusScale_ = nullptr;
		self->exposureScale_ = nullptr;
		self->gainScale_ = nullptr;
		self->autoExposureCheck_ = nullptr;
		self->statusLabel_ = nullptr;
		self->afStateLabel_ = nullptr;
		self->exposureLabel_ = nullptr;
		if (self->timerId_) {
			g_source_remove(self->timerId_);
			self->timerId_ = 0;
		}
		if (self->smokeTimerId_) {
			g_source_remove(self->smokeTimerId_);
			self->smokeTimerId_ = 0;
		}
		self->stopStream(true);
		self->manager_.stop();
	}

	static void onCameraChanged(GObject *obj, GParamSpec *, gpointer data)
	{
		CameraApp *self = static_cast<CameraApp *>(data);
		if (self->suppressUi_)
			return;
		guint selected = gtk_drop_down_get_selected(GTK_DROP_DOWN(obj));
		if (selected == GTK_INVALID_LIST_POSITION)
			return;
		self->selectCamera(static_cast<int>(selected));
	}

	static void onResolutionChanged(GObject *obj, GParamSpec *, gpointer data)
	{
		CameraApp *self = static_cast<CameraApp *>(data);
		if (self->suppressUi_)
			return;
		guint selected = gtk_drop_down_get_selected(GTK_DROP_DOWN(obj));
		if (selected == GTK_INVALID_LIST_POSITION)
			return;
		self->selectResolution(static_cast<int>(selected));
	}

	static void onAfOnceClicked(GtkButton *, gpointer data)
	{
		CameraApp *self = static_cast<CameraApp *>(data);
		std::lock_guard<std::mutex> lock(self->mutex_);
		self->focusMode_ = FocusMode::TriggerPending;
	}

	static void onContinuousAfClicked(GtkButton *, gpointer data)
	{
		CameraApp *self = static_cast<CameraApp *>(data);
		std::lock_guard<std::mutex> lock(self->mutex_);
		self->focusMode_ = FocusMode::Continuous;
	}

	static void onFocusScaleChanged(GtkRange *range, gpointer data)
	{
		CameraApp *self = static_cast<CameraApp *>(data);
		if (self->suppressUi_)
			return;
		std::lock_guard<std::mutex> lock(self->mutex_);
		self->focusMode_ = FocusMode::Manual;
		self->manualLensPosition_ = static_cast<float>(gtk_range_get_value(range));
	}

	static void onExposureScaleChanged(GtkRange *range, gpointer data)
	{
		CameraApp *self = static_cast<CameraApp *>(data);
		if (self->suppressUi_)
			return;
		std::lock_guard<std::mutex> lock(self->mutex_);
		self->manualExposureTime_ = static_cast<int>(std::lround(gtk_range_get_value(range)));
	}

	static void onGainScaleChanged(GtkRange *range, gpointer data)
	{
		CameraApp *self = static_cast<CameraApp *>(data);
		if (self->suppressUi_)
			return;
		std::lock_guard<std::mutex> lock(self->mutex_);
		self->manualAnalogueGain_ = static_cast<float>(gtk_range_get_value(range));
	}

	static void onAutoExposureToggled(GtkCheckButton *button, gpointer data)
	{
		CameraApp *self = static_cast<CameraApp *>(data);
		if (self->suppressUi_)
			return;
		const bool active = gtk_check_button_get_active(button);
		{
			std::lock_guard<std::mutex> lock(self->mutex_);
			self->autoExposure_ = active;
			if (!active) {
				if (self->frame_.exposureTime > 0)
					self->manualExposureTime_ = self->frame_.exposureTime;
				if (self->frame_.analogueGain > 0.0f)
					self->manualAnalogueGain_ = self->frame_.analogueGain;
			}
		}
		self->suppressUi_ = true;
		if (!active) {
			gtk_range_set_value(GTK_RANGE(self->exposureScale_),
					    self->manualExposureTime_);
			gtk_range_set_value(GTK_RANGE(self->gainScale_),
					    self->manualAnalogueGain_);
		}
		self->suppressUi_ = false;
		self->updateControlSensitivity();
	}

	static void onCaptureClicked(GtkButton *, gpointer data)
	{
		static_cast<CameraApp *>(data)->capturePhoto();
	}

	static void onDraw(GtkDrawingArea *, cairo_t *cr, int width, int height,
			   gpointer data)
	{
		CameraApp *self = static_cast<CameraApp *>(data);
		cairo_set_source_rgb(cr, 0.06, 0.06, 0.07);
		cairo_paint(cr);

		std::lock_guard<std::mutex> lock(self->mutex_);
		if (self->frame_.pixels.empty() || self->frame_.width <= 0)
			return;
		cairo_surface_t *surface = cairo_image_surface_create_for_data(
			self->frame_.pixels.data(), CAIRO_FORMAT_RGB24,
			self->frame_.width, self->frame_.height,
			self->frame_.width * 4);
		if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
			cairo_surface_destroy(surface);
			return;
		}
		const double scale = std::min(static_cast<double>(width) / self->frame_.width,
					      static_cast<double>(height) / self->frame_.height);
		const double drawW = self->frame_.width * scale;
		const double drawH = self->frame_.height * scale;
		cairo_translate(cr, (width - drawW) / 2.0, (height - drawH) / 2.0);
		cairo_scale(cr, scale, scale);
		cairo_set_source_surface(cr, surface, 0, 0);
		cairo_paint(cr);
		cairo_surface_destroy(surface);
	}

	static gboolean onTimer(gpointer data)
	{
		CameraApp *self = static_cast<CameraApp *>(data);
		self->updateUi();
		return G_SOURCE_CONTINUE;
	}

	void updateUi()
	{
		bool newFrame = false;
		uint64_t seq = 0;
		int afState = -1;
		float lens = 0.0f;
		int exposure = 0;
		float gain = 0.0f;
		bool hasFocus = false;
		bool autoExposure = true;
		int manualExposure = 0;
		float manualGain = 1.0f;
		FocusMode focusMode = FocusMode::Continuous;

		{
			std::lock_guard<std::mutex> lock(mutex_);
			hasFocus = hasFocus_;
			seq = frame_.sequence;
			if (seq != displayedSequence_ && seq != 0) {
				displayedSequence_ = seq;
				newFrame = true;
			}
			afState = frame_.afState;
			lens = frame_.lensPosition;
			exposure = frame_.exposureTime;
			gain = frame_.analogueGain;
			autoExposure = autoExposure_;
			manualExposure = manualExposureTime_;
			manualGain = manualAnalogueGain_;
			focusMode = focusMode_;
		}

		if (newFrame)
			gtk_widget_queue_draw(drawArea_);

		char text[128];
		if (hasFocus) {
			snprintf(text, sizeof(text), "AF: %s   Lens: %.0f",
				 afStateName(afState).c_str(), lens);
			gtk_label_set_text(GTK_LABEL(afStateLabel_), text);
			if (focusMode != FocusMode::Manual &&
			    gtk_range_get_value(GTK_RANGE(focusScale_)) != lens) {
				suppressUi_ = true;
				gtk_range_set_value(GTK_RANGE(focusScale_), lens);
				suppressUi_ = false;
			}
		} else {
			gtk_label_set_text(GTK_LABEL(afStateLabel_), "AF: not available");
		}

		if (exposure > 0) {
			snprintf(text, sizeof(text), "Exposure: %.1f ms   Gain: %.2fx",
				 exposure / 1000.0, gain);
			gtk_label_set_text(GTK_LABEL(exposureLabel_), text);
		}
		if (autoExposure) {
			if (exposure > 0 &&
			    std::abs(gtk_range_get_value(GTK_RANGE(exposureScale_)) - exposure) > 0.5) {
				suppressUi_ = true;
				gtk_range_set_value(GTK_RANGE(exposureScale_), exposure);
				suppressUi_ = false;
			}
			if (gain > 0.0f &&
			    std::abs(gtk_range_get_value(GTK_RANGE(gainScale_)) - gain) > 0.01) {
				suppressUi_ = true;
				gtk_range_set_value(GTK_RANGE(gainScale_), gain);
				suppressUi_ = false;
			}
		} else {
			(void)manualExposure;
			(void)manualGain;
		}
	}

	static gboolean onSmokeTimeout(gpointer data)
	{
		CameraApp *self = static_cast<CameraApp *>(data);
		self->runSmokeStep();
		return G_SOURCE_REMOVE;
	}

	void scheduleSmokeStep(guint delayMs)
	{
		smokeTimerId_ = g_timeout_add(delayMs, onSmokeTimeout, this);
	}

	void runSmokeStep()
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
				manualExposureTime_ = 60000;
				manualAnalogueGain_ = 10.0f;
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
			{
				std::lock_guard<std::mutex> lock(mutex_);
				lens = static_cast<int>(std::lround(frame_.lensPosition));
				exposure = frame_.exposureTime;
				gain = frame_.analogueGain;
				afState = frame_.afState;
			}
			smokeOk_ = hasFocus_ && std::abs(lens - 300) <= 3 &&
				   std::abs(exposure - 60000) <= 4000 &&
				   std::abs(gain - 10.0f) <= 0.5f;
			g_printerr("smoke controls: focus=%d lens=%d exposure=%d gain=%.2f afState=%d result=%s\n",
				   hasFocus_ ? 1 : 0, lens, exposure, gain, afState,
				   smokeOk_ ? "PASS" : "FAIL");
			if (!smokeOk_) {
				gtk_window_close(GTK_WINDOW(window_));
				return;
			}
			smokeStep_ = 3;
			selectResolution(3);
			scheduleSmokeStep(1500);
			return;
		}

		int width = 0;
		int height = 0;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			width = frame_.width;
			height = frame_.height;
		}
		const bool resOk = width == 3840 && height == 2160;
		smokeOk_ = smokeOk_ && resOk;
		g_printerr("smoke 4k: width=%d height=%d result=%s\n", width, height,
			   resOk ? "PASS" : "FAIL");
		g_printerr("smoke: result=%s\n", smokeOk_ ? "PASS" : "FAIL");
		gtk_window_close(GTK_WINDOW(window_));
	}

	/* ---------- GTK window ---------- */

	GtkWidget *makeLabel(const char *text)
	{
		GtkWidget *label = gtk_label_new(text);
		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		return label;
	}

	GtkWidget *makeButton(const char *text, GCallback cb)
	{
		GtkWidget *button = gtk_button_new_with_label(text);
		g_signal_connect(button, "clicked", cb, this);
		return button;
	}

	void createWindow(GtkApplication *app)
	{
		manager_.start();
		cameras_ = manager_.cameras();

		window_ = gtk_application_window_new(app);
		gtk_window_set_title(GTK_WINDOW(window_), "Pipa Camera");
		gtk_window_set_default_size(GTK_WINDOW(window_), 1280, 900);

		GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
		gtk_widget_set_margin_top(root, 8);
		gtk_widget_set_margin_bottom(root, 8);
		gtk_widget_set_margin_start(root, 8);
		gtk_widget_set_margin_end(root, 8);
		gtk_window_set_child(GTK_WINDOW(window_), root);

		/* Camera and resolution selectors */
		GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		gtk_box_append(GTK_BOX(root), top);

		GtkStringList *cameraList = gtk_string_list_new(nullptr);
		int defaultCameraIndex = 0;
		for (size_t i = 0; i < cameras_.size(); i++) {
			std::string name = cameraName(cameras_[i]);
			gtk_string_list_append(cameraList, name.c_str());
			if (cameras_[i]->id().find("camera@10") != std::string::npos)
				defaultCameraIndex = static_cast<int>(i);
		}
		if (cameras_.empty())
			gtk_string_list_append(cameraList, "No cameras");
		cameraDrop_ = gtk_drop_down_new(G_LIST_MODEL(cameraList), nullptr);
		gtk_widget_set_hexpand(cameraDrop_, TRUE);
		gtk_box_append(GTK_BOX(top), makeLabel("Camera:"));
		gtk_box_append(GTK_BOX(top), cameraDrop_);

		GtkStringList *resList = gtk_string_list_new(nullptr);
		for (const Resolution &res : kResolutions)
			gtk_string_list_append(resList, res.label);
		resolutionDrop_ = gtk_drop_down_new(G_LIST_MODEL(resList), nullptr);
		gtk_box_append(GTK_BOX(top), makeLabel("Resolution:"));
		gtk_box_append(GTK_BOX(top), resolutionDrop_);

		/* Viewfinder */
		drawArea_ = gtk_drawing_area_new();
		gtk_widget_set_vexpand(drawArea_, TRUE);
		gtk_widget_set_hexpand(drawArea_, TRUE);
		gtk_widget_set_size_request(drawArea_, 640, 360);
		gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(drawArea_), onDraw,
					       this, nullptr);
		gtk_box_append(GTK_BOX(root), drawArea_);

		/* Focus controls */
		GtkWidget *focusRow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		gtk_box_append(GTK_BOX(root), focusRow);
		gtk_box_append(GTK_BOX(focusRow), makeLabel("Focus:"));
		gtk_box_append(GTK_BOX(focusRow),
			       makeButton("AF Once", G_CALLBACK(onAfOnceClicked)));
		gtk_box_append(GTK_BOX(focusRow),
			       makeButton("Continuous", G_CALLBACK(onContinuousAfClicked)));
		focusScale_ = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL,
						       0.0, 1023.0, 1.0);
		gtk_widget_set_hexpand(focusScale_, TRUE);
		gtk_scale_set_digits(GTK_SCALE(focusScale_), 0);
		g_signal_connect(focusScale_, "value-changed",
				 G_CALLBACK(onFocusScaleChanged), this);
		gtk_box_append(GTK_BOX(focusRow), focusScale_);
		afStateLabel_ = makeLabel("AF: -");
		gtk_box_append(GTK_BOX(root), afStateLabel_);

		/* Exposure controls */
		GtkWidget *expRow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		gtk_box_append(GTK_BOX(root), expRow);
		gtk_box_append(GTK_BOX(expRow), makeLabel("Exposure:"));
		autoExposureCheck_ = gtk_check_button_new_with_label("Auto exposure");
		gtk_check_button_set_active(GTK_CHECK_BUTTON(autoExposureCheck_), TRUE);
		g_signal_connect(autoExposureCheck_, "toggled",
				 G_CALLBACK(onAutoExposureToggled), this);
		gtk_box_append(GTK_BOX(expRow), autoExposureCheck_);
		gtk_box_append(GTK_BOX(expRow), makeLabel("Time (us):"));
		exposureScale_ = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL,
							  42.0, 343969.0, 100.0);
		gtk_widget_set_hexpand(exposureScale_, TRUE);
		gtk_scale_set_digits(GTK_SCALE(exposureScale_), 0);
		g_signal_connect(exposureScale_, "value-changed",
				 G_CALLBACK(onExposureScaleChanged), this);
		gtk_box_append(GTK_BOX(expRow), exposureScale_);
		gtk_box_append(GTK_BOX(expRow), makeLabel("Gain:"));
		gainScale_ = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL,
						      1.0, 15.5, 0.1);
		gtk_widget_set_hexpand(gainScale_, TRUE);
		gtk_scale_set_digits(GTK_SCALE(gainScale_), 1);
		g_signal_connect(gainScale_, "value-changed",
				 G_CALLBACK(onGainScaleChanged), this);
		gtk_box_append(GTK_BOX(expRow), gainScale_);
		exposureLabel_ = makeLabel("Exposure: -");
		gtk_box_append(GTK_BOX(root), exposureLabel_);

		/* Capture/status */
		GtkWidget *bottom = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		gtk_box_append(GTK_BOX(root), bottom);
		gtk_box_append(GTK_BOX(bottom),
			       makeButton("Capture photo", G_CALLBACK(onCaptureClicked)));
		statusLabel_ = makeLabel("Starting camera...");
		gtk_widget_set_hexpand(statusLabel_, TRUE);
		gtk_box_append(GTK_BOX(bottom), statusLabel_);

		g_signal_connect(cameraDrop_, "notify::selected",
				 G_CALLBACK(onCameraChanged), this);
		g_signal_connect(resolutionDrop_, "notify::selected",
				 G_CALLBACK(onResolutionChanged), this);
		g_signal_connect(window_, "destroy", G_CALLBACK(onWindowDestroy), this);

		selectedCamera_ = defaultCameraIndex;
		if (!cameras_.empty()) {
			suppressUi_ = true;
			gtk_drop_down_set_selected(GTK_DROP_DOWN(cameraDrop_),
						   selectedCamera_);
			gtk_drop_down_set_selected(GTK_DROP_DOWN(resolutionDrop_),
						   selectedResolution_);
			suppressUi_ = false;
			camera_ = cameras_[selectedCamera_];
		}

		gtk_window_present(GTK_WINDOW(window_));
		timerId_ = g_timeout_add(16, onTimer, this);
		if (camera_)
			startStream();
		if (smokeTest_)
			scheduleSmokeStep(1000);
	}
};

} /* namespace */

int main(int argc, char **argv)
{
	CameraApp app;
	return app.run(argc, argv);
}
