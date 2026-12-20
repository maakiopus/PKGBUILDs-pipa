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
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iostream>
#include <memory>
#include <span>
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
	bool hasFrameDuration_ = false;
	int rotation_ = 0;
	bool mirror_ = false;
	int selectedFpsIndex_ = kDefaultFps;
	std::mutex callbackMutex_;
	std::condition_variable callbackCv_;
	int callbacksInFlight_ = 0;
	bool acceptingCallbacks_ = false;

	struct BufferMap {
		FrameBuffer *buffer;
		void *data;
		size_t length;
	};
	std::vector<BufferMap> mappings_;

	/* Shared UI/camera state */
	std::mutex mutex_;
	FrameData frameSlots_[3];
	int activeSlot_ = 0;
	int displaySlot_ = 0;
	uint64_t displayedSequence_ = 0;
	FocusMode focusMode_ = FocusMode::Continuous;
	float manualLensPosition_ = 0.0f;
	bool autoExposure_ = true;
	int manualExposureTime_ = 10000;
	float manualAnalogueGain_ = 1.0f;
	int selectedCamera_ = kDefaultCamera;
	int selectedResolution_ = kDefaultResolution;
	bool suppressUi_ = false;
	gint64 fpsLastTime_ = 0;
	uint64_t fpsLastSequence_ = 0;

	/* GTK state */
	GtkApplication *app_ = nullptr;
	GtkWidget *window_ = nullptr;
	GtkWidget *cameraDrop_ = nullptr;
	GtkWidget *resolutionDrop_ = nullptr;
	GtkWidget *fpsDrop_ = nullptr;
	GtkWidget *fpsLabel_ = nullptr;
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
	uint64_t smokeStartSeq_ = 0;
	gint64 smokeStartTime_ = 0;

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
		int fps;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			focusMode = focusMode_;
			lensPosition = manualLensPosition_;
			autoExposure = autoExposure_;
			exposureTime = manualExposureTime_;
			analogueGain = manualAnalogueGain_;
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
				const size_t needed = static_cast<size_t>(frameWidth_) *
						      frameHeight_ * 4;
				if (next.pixels.size() != needed)
					next.pixels.resize(needed);
				next.width = frameWidth_;
				next.height = frameHeight_;
				next.afState = -1;
				next.focusFom = -1;
				next.lensPosition = 0.0f;
				next.exposureTime = 0;
				next.analogueGain = 0.0f;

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
				next.sequence = frameSlots_[activeSlot_].sequence + 1;
				activeSlot_ = writeSlot;
			}
		}

		{
			std::lock_guard<std::mutex> lock(callbackMutex_);
			if (!acceptingCallbacks_)
				return;
		}
		req->reuse(Request::ReuseBuffers);
		applyControls(req);
		std::lock_guard<std::mutex> lock(callbackMutex_);
		if (!acceptingCallbacks_)
			return;
		if (camera_->queueRequest(req) < 0)
			g_printerr("pipa-camera-app: queueRequest failed\n");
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
		hasFrameDuration_ = hasControl(controls::FrameDurationLimits);
		const auto location = camera_->properties().get(properties::Location);
		const bool frontCamera = location &&
					 *location == properties::LocationFront;
		rotation_ = frontCamera ? 180 : 0;
		mirror_ = frontCamera;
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
			const size_t needed = static_cast<size_t>(frameWidth_) *
					      frameHeight_ * 4;
			for (FrameData &slot : frameSlots_) {
				slot.width = frameWidth_;
				slot.height = frameHeight_;
				slot.sequence = 0;
				slot.afState = -1;
				slot.focusFom = -1;
				slot.lensPosition = 0.0f;
				slot.exposureTime = 0;
				slot.analogueGain = 0.0f;
				if (slot.pixels.size() != needed)
					slot.pixels.resize(needed);
			}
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
				callbackCv_.wait(lock, [this] {
					return callbacksInFlight_ == 0;
				});
			}
			setStatus("Failed to start camera");
			stopStream(false);
			return false;
		}
		streaming_ = true;
		for (auto &req : requests_) {
			applyControls(req.get());
			if (camera_->queueRequest(req.get()) < 0)
				g_printerr("pipa-camera-app: initial queueRequest failed\n");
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
			callbackCv_.wait(lock, [this] {
				return callbacksInFlight_ == 0;
			});
		}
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
		hasFrameDuration_ = false;
		rotation_ = 0;
		mirror_ = false;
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
			const FrameData &frame = frameSlots_[activeSlot_];
			if (frame.pixels.empty() || frame.sequence == 0) {
				setStatus("No frame to capture");
				return;
			}
			snapshot = frame;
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
			const int sy = rotation_ == 180 ?
				       snapshot.height - 1 - y : y;
			const uint8_t *src = snapshot.pixels.data() +
					     static_cast<size_t>(sy) * snapshot.width * 4;
			guchar *row = dst + static_cast<size_t>(y) * rowstride;
			for (int x = 0; x < snapshot.width; x++) {
				/* XRGB8888 is B,G,R,X in memory. */
				const int sx = rotation_ == 180 ?
					       snapshot.width - 1 - x : x;
				row[x * 3 + 0] = src[sx * 4 + 2];
				row[x * 3 + 1] = src[sx * 4 + 1];
				row[x * 3 + 2] = src[sx * 4 + 0];
			}
		}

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
		snprintf(stamp + strlen(stamp), sizeof(stamp) - strlen(stamp),
			 ".%03ld", now.tv_nsec / 1000000);
		std::string base = dir + "/Pipa Camera " + stamp;
		std::string path = base + ".png";
		for (int suffix = 1; g_file_test(path.c_str(), G_FILE_TEST_EXISTS);
		     suffix++)
			path = base + "-" + std::to_string(suffix) + ".png";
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
		CameraApp *self = static_cast<CameraApp *>(data);
		if (self->window_) {
			gtk_window_present(GTK_WINDOW(self->window_));
			return;
		}
		self->destroyed_ = false;
		self->createWindow(app);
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
		self->window_ = nullptr;
		self->cameraDrop_ = nullptr;
		self->resolutionDrop_ = nullptr;
		self->fpsDrop_ = nullptr;
		self->fpsLabel_ = nullptr;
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

	static void onFpsChanged(GObject *obj, GParamSpec *, gpointer data)
	{
		CameraApp *self = static_cast<CameraApp *>(data);
		if (self->suppressUi_)
			return;
		guint selected = gtk_drop_down_get_selected(GTK_DROP_DOWN(obj));
		if (selected == GTK_INVALID_LIST_POSITION ||
		    selected >= G_N_ELEMENTS(kFpsOptions))
			return;
		std::lock_guard<std::mutex> lock(self->mutex_);
		self->selectedFpsIndex_ = static_cast<int>(selected);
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
				const FrameData &frame = self->frameSlots_[self->activeSlot_];
				if (frame.exposureTime > 0)
					self->manualExposureTime_ = frame.exposureTime;
				if (frame.analogueGain > 0.0f)
					self->manualAnalogueGain_ = frame.analogueGain;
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

		int frameWidth = 0;
		int frameHeight = 0;
		uint8_t *pixels = nullptr;
		int rotation = 0;
		bool mirror = false;
		{
			std::lock_guard<std::mutex> lock(self->mutex_);
			self->displaySlot_ = self->activeSlot_;
			FrameData &frame = self->frameSlots_[self->displaySlot_];
			frameWidth = frame.width;
			frameHeight = frame.height;
			pixels = frame.pixels.empty() ? nullptr : frame.pixels.data();
			rotation = self->rotation_;
			mirror = self->mirror_;
		}
		if (!pixels || frameWidth <= 0 || frameHeight <= 0)
			return;

		/* Callback slots never overwrite displaySlot_, so paint unlocked. */
		cairo_surface_t *surface = cairo_image_surface_create_for_data(
			pixels, CAIRO_FORMAT_RGB24, frameWidth, frameHeight,
			frameWidth * 4);
		if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
			cairo_surface_destroy(surface);
			return;
		}
		const double scale = std::min(static_cast<double>(width) / frameWidth,
					      static_cast<double>(height) / frameHeight);
		cairo_translate(cr, width / 2.0, height / 2.0);
		cairo_scale(cr, scale, scale);
		if (rotation == 180)
			cairo_scale(cr, -1.0, -1.0);
		if (mirror)
			cairo_scale(cr, -1.0, 1.0);
		cairo_translate(cr, -frameWidth / 2.0, -frameHeight / 2.0);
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
			const FrameData &frame = frameSlots_[activeSlot_];
			hasFocus = hasFocus_;
			seq = frame.sequence;
			if (seq != displayedSequence_ && seq != 0) {
				displayedSequence_ = seq;
				newFrame = true;
			}
			afState = frame.afState;
			lens = frame.lensPosition;
			exposure = frame.exposureTime;
			gain = frame.analogueGain;
			autoExposure = autoExposure_;
			manualExposure = manualExposureTime_;
			manualGain = manualAnalogueGain_;
			focusMode = focusMode_;
		}

		if (newFrame)
			gtk_widget_queue_draw(drawArea_);

		gint64 now = g_get_monotonic_time();
		if (fpsLastTime_ == 0 || seq < fpsLastSequence_) {
			fpsLastTime_ = now;
			fpsLastSequence_ = seq;
		} else if (now - fpsLastTime_ >= 500000) {
			const double elapsed = (now - fpsLastTime_) / 1000000.0;
			const double fps = (seq - fpsLastSequence_) / elapsed;
			char fpsText[64];
			snprintf(fpsText, sizeof(fpsText), "FPS: %.1f", fps);
			gtk_label_set_text(GTK_LABEL(fpsLabel_), fpsText);
			fpsLastTime_ = now;
			fpsLastSequence_ = seq;
		}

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
				manualExposureTime_ = 30000;
				manualAnalogueGain_ = 10.0f;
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
			{
				std::lock_guard<std::mutex> lock(mutex_);
				const FrameData &frame = frameSlots_[activeSlot_];
				lens = static_cast<int>(std::lround(frame.lensPosition));
				exposure = frame.exposureTime;
				gain = frame.analogueGain;
				afState = frame.afState;
			}
			smokeOk_ = hasFocus_ && std::abs(lens - 300) <= 3 &&
				   std::abs(exposure - 30000) <= 2500 &&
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

		GtkStringList *fpsList = gtk_string_list_new(nullptr);
		for (int fpsOption : kFpsOptions) {
			char label[16];
			snprintf(label, sizeof(label), "%d fps", fpsOption);
			gtk_string_list_append(fpsList, label);
		}
		fpsDrop_ = gtk_drop_down_new(G_LIST_MODEL(fpsList), nullptr);
		gtk_box_append(GTK_BOX(top), makeLabel("FPS:"));
		gtk_box_append(GTK_BOX(top), fpsDrop_);
		fpsLabel_ = makeLabel("FPS: -");
		gtk_box_append(GTK_BOX(top), fpsLabel_);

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
		g_signal_connect(fpsDrop_, "notify::selected",
				 G_CALLBACK(onFpsChanged), this);
		g_signal_connect(window_, "destroy", G_CALLBACK(onWindowDestroy), this);

		selectedCamera_ = defaultCameraIndex;
		if (!cameras_.empty()) {
			suppressUi_ = true;
			gtk_drop_down_set_selected(GTK_DROP_DOWN(cameraDrop_),
						   selectedCamera_);
			gtk_drop_down_set_selected(GTK_DROP_DOWN(resolutionDrop_),
						   selectedResolution_);
			gtk_drop_down_set_selected(GTK_DROP_DOWN(fpsDrop_),
						   selectedFpsIndex_);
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
