// SPDX-License-Identifier: MIT
// Upright camera bridge for pipa.
//
// A persistent, cheap provider pipeline exposes the virtual PipeWire camera
// (and optional v4l2loopback device). It is fed by appsrc and does not touch
// the physical camera while idle.
//
// A separate capture pipeline (pipewiresrc -> ... -> appsink) is created only
// when pipa-orientation says the virtual node has a consumer (or the V4L2
// device has a reader). Starting/stopping it opens/closes the camera, so the
// privacy indicator is off and no CPU is spent when nobody is using it.
//
// Direction updates arrive on stdin as one 0..7 GstVideoOrientationMethod
// value per line. "start" and "stop" control the capture pipeline.

#include <glib-unix.h>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
  GstElement *provider;
  GstElement *appsrc;
  GstElement *v4l2sink;

  GstElement *capture;
  GstElement *capture_flip;

  GMainLoop *loop;
  GIOChannel *stdin_channel;
  guint provider_bus_watch;
  guint capture_bus_watch;
  guint stdin_watch;
  guint sigint_watch;
  guint sigterm_watch;

  GstCaps *appsrc_caps;
  gint direction;
  gboolean capture_active;
  gboolean capture_failed;
} App;

static void quit_loop(App *app) {
  if (app->loop != NULL)
    g_main_loop_quit(app->loop);
}

static gboolean on_signal(gpointer data) {
  App *app = data;
  // The signal source is removed by GLib after this callback.
  app->sigint_watch = 0;
  app->sigterm_watch = 0;
  quit_loop(app);
  return G_SOURCE_REMOVE;
}

static void configure_queue(GstElement *queue) {
  // Drop old frames instead of growing latency when a consumer stalls.
  g_object_set(queue, "max-size-buffers", 3, "max-size-bytes", 0,
               "max-size-time", (guint64)0, "leaky", 2 /* downstream */, NULL);
}

static gboolean link_tee_branch(GstElement *tee, GstElement *branch) {
  GstPad *tee_pad = gst_element_request_pad_simple(tee, "src_%u");
  GstPad *branch_pad = gst_element_get_static_pad(branch, "sink");
  gboolean linked = tee_pad != NULL && branch_pad != NULL &&
                   gst_pad_link(tee_pad, branch_pad) == GST_PAD_LINK_OK;
  if (tee_pad != NULL)
    gst_object_unref(tee_pad);
  if (branch_pad != NULL)
    gst_object_unref(branch_pad);
  return linked;
}

static void push_black_frame(App *app) {
  const gint width = 1280, height = 720;
  GstBuffer *buffer = gst_buffer_new_allocate(NULL, width * height * 4, NULL);
  gst_buffer_memset(buffer, 0, 0, width * height * 4);
  GST_BUFFER_PTS(buffer) = 0;
  GST_BUFFER_DURATION(buffer) = GST_SECOND / 30;
  GstFlowReturn ret = GST_FLOW_ERROR;
  g_signal_emit_by_name(app->appsrc, "push-buffer", buffer, &ret);
  gst_buffer_unref(buffer);
  if (ret != GST_FLOW_OK)
    g_printerr("pipa-camera-upright: initial frame push failed: %s\n",
               gst_flow_get_name(ret));
}

static GstFlowReturn on_new_sample(GstAppSink *sink, gpointer data) {
  App *app = data;
  GstSample *sample = gst_app_sink_pull_sample(sink);
  if (sample == NULL)
    return GST_FLOW_EOS;

  GstBuffer *buffer = gst_sample_get_buffer(sample);
  if (buffer != NULL) {
    GstFlowReturn ret = GST_FLOW_ERROR;
    g_signal_emit_by_name(app->appsrc, "push-buffer", buffer, &ret);
    if (ret != GST_FLOW_OK)
      g_printerr("pipa-camera-upright: push-buffer failed: %s\n",
                 gst_flow_get_name(ret));
  }
  gst_sample_unref(sample);
  return GST_FLOW_OK;
}

static void set_capture_active(App *app, gboolean active) {
  if (app->capture == NULL || app->capture_active == active ||
      app->capture_failed)
    return;

  g_printerr("pipa-camera-upright: capture %s requested\n",
             active ? "start" : "stop");
  GstStateChangeReturn ret =
      gst_element_set_state(app->capture, active ? GST_STATE_PLAYING
                                                : GST_STATE_NULL);
  if (ret == GST_STATE_CHANGE_FAILURE) {
    g_printerr("pipa-camera-upright: capture %s failed\n",
               active ? "start" : "stop");
    app->capture_failed = TRUE;
    return;
  }
  app->capture_active = active;
  g_printerr("pipa-camera-upright: capture %s (%s)\n",
             active ? "started" : "stopped",
             gst_element_state_change_return_get_name(ret));
}

static gboolean on_provider_bus(GstBus *bus, GstMessage *msg, gpointer data) {
  App *app = data;
  (void)bus;
  switch (GST_MESSAGE_TYPE(msg)) {
  case GST_MESSAGE_ERROR: {
    GError *error = NULL;
    gchar *debug = NULL;
    gst_message_parse_error(msg, &error, &debug);
    g_printerr("pipa-camera-upright: provider error from %s: %s (%s)\n",
               GST_MESSAGE_SRC_NAME(msg), error->message,
               debug != NULL ? debug : "no debug");
    g_error_free(error);
    g_free(debug);
    if (app->v4l2sink != NULL &&
        GST_MESSAGE_SRC(msg) == GST_OBJECT_CAST(app->v4l2sink)) {
      g_printerr("pipa-camera-upright: v4l2 branch failed, "
                 "continuing with the PipeWire camera\n");
    } else {
      quit_loop(app);
    }
    break;
  }
  case GST_MESSAGE_EOS:
    quit_loop(app);
    break;
  default:
    break;
  }
  return G_SOURCE_CONTINUE;
}

static gboolean on_capture_bus(GstBus *bus, GstMessage *msg, gpointer data) {
  App *app = data;
  (void)bus;
  switch (GST_MESSAGE_TYPE(msg)) {
  case GST_MESSAGE_ERROR: {
    GError *error = NULL;
    gchar *debug = NULL;
    gst_message_parse_error(msg, &error, &debug);
    g_printerr("pipa-camera-upright: capture error from %s: %s (%s)\n",
               GST_MESSAGE_SRC_NAME(msg), error->message,
               debug != NULL ? debug : "no debug");
    g_error_free(error);
    g_free(debug);
    // Do not kill the provider: apps can keep the virtual node and the
    // daemon can tear this capture pipeline down.
    app->capture_active = FALSE;
    app->capture_failed = TRUE;
    gst_element_set_state(app->capture, GST_STATE_NULL);
    break;
  }
  case GST_MESSAGE_EOS:
    break;
  default:
    break;
  }
  return G_SOURCE_CONTINUE;
}

static gboolean on_stdin(GIOChannel *channel, GIOCondition condition,
                         gpointer data) {
  App *app = data;
  gchar *line = NULL;
  gsize length = 0, terminator = 0;
  GError *error = NULL;

  if ((condition & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)) != 0) {
    app->stdin_watch = 0;
    return G_SOURCE_REMOVE;
  }

  GIOStatus status =
      g_io_channel_read_line(channel, &line, &length, &terminator, &error);
  if (status == G_IO_STATUS_EOF) {
    app->stdin_watch = 0;
    if (error != NULL)
      g_error_free(error);
    return G_SOURCE_REMOVE;
  }
  if (status == G_IO_STATUS_NORMAL && line != NULL) {
    g_strchomp(line);
    if (g_strcmp0(line, "start") == 0) {
      set_capture_active(app, TRUE);
    } else if (g_strcmp0(line, "stop") == 0) {
      set_capture_active(app, FALSE);
    } else {
      gchar *end = NULL;
      long value = strtol(line, &end, 10);
      if (end != line && *end == '\0' && value >= 0 && value <= 7) {
        app->direction = (gint)value;
        if (app->capture_flip != NULL)
          g_object_set(app->capture_flip, "video-direction", (gint)value,
                       NULL);
        g_printerr("pipa-camera-upright: direction %ld\n", value);
      } else {
        g_printerr("pipa-camera-upright: ignoring command '%s'\n", line);
      }
    }
    g_free(line);
  }
  if (error != NULL)
    g_error_free(error);
  return G_SOURCE_CONTINUE;
}

static gboolean build_provider(App *app, const gchar *node_name,
                               const gchar *description,
                               const gchar *v4l2_device) {
  app->provider = gst_pipeline_new("pipa-camera-upright-provider");
  app->appsrc = gst_element_factory_make("appsrc", "src");
  GstElement *queue = gst_element_factory_make("queue", NULL);
  GstElement *tee = gst_element_factory_make("tee", NULL);
  GstElement *pw_queue = gst_element_factory_make("queue", NULL);
  GstElement *pw_convert = gst_element_factory_make("videoconvert", NULL);
  GstElement *sink = gst_element_factory_make("pipewiresink", NULL);
  GstElement *keep_queue = gst_element_factory_make("queue", NULL);
  GstElement *keep_sink = gst_element_factory_make("fakesink", NULL);

  if (app->provider == NULL || app->appsrc == NULL || queue == NULL ||
      tee == NULL || pw_queue == NULL || pw_convert == NULL || sink == NULL ||
      keep_queue == NULL || keep_sink == NULL) {
    g_printerr("pipa-camera-upright: missing provider element\n");
    return FALSE;
  }

  // Fixed provider format: consumers negotiate once and never see a caps
  // change when capture starts or the camera renegotiates.
  GstCaps *initial_caps = gst_caps_from_string(
      "video/x-raw,format=RGBA,width=1280,height=720,framerate=30/1");
  g_object_set(app->appsrc, "is-live", TRUE, "format", GST_FORMAT_TIME,
               "block", TRUE, "caps", initial_caps, NULL);
  app->appsrc_caps = initial_caps;

  configure_queue(queue);
  configure_queue(pw_queue);
  configure_queue(keep_queue);
  g_object_set(keep_sink, "sync", FALSE, "async", FALSE, NULL);

  GstStructure *stream_props =
      gst_structure_new("props", "media.class", G_TYPE_STRING, "Video/Source",
                        "node.name", G_TYPE_STRING, node_name,
                        "node.description", G_TYPE_STRING, description,
                        "media.role", G_TYPE_STRING, "Camera",
                        "priority.session", G_TYPE_INT, 2000, NULL);
  g_object_set(sink, "mode", 2 /* provide */, "stream-properties",
               stream_props, "async", FALSE, "sync", FALSE, NULL);
  gst_structure_free(stream_props);

  gst_bin_add_many(GST_BIN(app->provider), app->appsrc, queue, tee, pw_queue,
                   pw_convert, sink, keep_queue, keep_sink, NULL);
  gboolean linked = gst_element_link_many(app->appsrc, queue, tee, NULL) &&
                    link_tee_branch(tee, pw_queue) &&
                    gst_element_link_many(pw_queue, pw_convert, sink, NULL) &&
                    link_tee_branch(tee, keep_queue) &&
                    gst_element_link_many(keep_queue, keep_sink, NULL);

  if (linked && v4l2_device != NULL) {
    GstElement *v4l2_queue = gst_element_factory_make("queue", NULL);
    GstElement *v4l2_convert = gst_element_factory_make("videoconvert", NULL);
    app->v4l2sink = gst_element_factory_make("v4l2sink", NULL);
    if (v4l2_queue == NULL || v4l2_convert == NULL || app->v4l2sink == NULL) {
      g_printerr("pipa-camera-upright: v4l2sink unavailable, "
                 "skipping the V4L2 output\n");
      if (v4l2_queue != NULL)
        gst_object_unref(v4l2_queue);
      if (v4l2_convert != NULL)
        gst_object_unref(v4l2_convert);
      if (app->v4l2sink != NULL)
        gst_object_unref(app->v4l2sink);
      app->v4l2sink = NULL;
    } else {
      configure_queue(v4l2_queue);
      g_object_set(app->v4l2sink, "device", v4l2_device, "sync", FALSE, NULL);
      gst_bin_add_many(GST_BIN(app->provider), v4l2_queue, v4l2_convert,
                       app->v4l2sink, NULL);
      linked = link_tee_branch(tee, v4l2_queue) &&
               gst_element_link_many(v4l2_queue, v4l2_convert, app->v4l2sink,
                                     NULL);
      if (linked)
        g_printerr("pipa-camera-upright: V4L2 output on %s\n", v4l2_device);
    }
  }

  if (!linked) {
    g_printerr("pipa-camera-upright: failed to link provider\n");
    return FALSE;
  }
  return TRUE;
}

static gboolean build_capture(App *app, const gchar *target) {
  app->capture = gst_pipeline_new("pipa-camera-upright-capture");
  GstElement *source = gst_element_factory_make("pipewiresrc", "source");
  GstElement *convert = gst_element_factory_make("videoconvert", NULL);
  GstElement *capsfilter = gst_element_factory_make("capsfilter", NULL);
  GstElement *videorate = gst_element_factory_make("videorate", NULL);
  app->capture_flip = gst_element_factory_make("videoflip", "flip");
  GstElement *videoscale = gst_element_factory_make("videoscale", NULL);
  GstElement *out_capsfilter = gst_element_factory_make("capsfilter", NULL);
  GstElement *appsink = gst_element_factory_make("appsink", "sink");

  if (app->capture == NULL || source == NULL || convert == NULL ||
      capsfilter == NULL || videorate == NULL || app->capture_flip == NULL ||
      videoscale == NULL || out_capsfilter == NULL || appsink == NULL) {
    g_printerr("pipa-camera-upright: missing capture element\n");
    return FALSE;
  }

  GstStructure *source_props = gst_structure_new(
      "props", "node.dont-fallback", G_TYPE_BOOLEAN, TRUE, NULL);
  g_object_set(source, "target-object", target, "client-name",
               "pipa-camera-upright-capture", "stream-properties",
               source_props, NULL);
  gst_structure_free(source_props);

  GstCaps *caps = gst_caps_from_string("video/x-raw,format=RGBA");
  g_object_set(capsfilter, "caps", caps, NULL);
  gst_caps_unref(caps);
  GstCaps *out_caps = gst_caps_from_string(
      "video/x-raw,format=RGBA,width=1280,height=720,framerate=30/1");
  g_object_set(out_capsfilter, "caps", out_caps, NULL);
  gst_caps_unref(out_caps);

  g_object_set(app->capture_flip, "video-direction", app->direction, NULL);
  g_object_set(appsink, "emit-signals", TRUE, "max-buffers", 2, "drop", TRUE,
               "sync", FALSE, NULL);
  g_signal_connect(appsink, "new-sample", G_CALLBACK(on_new_sample), app);

  gst_bin_add_many(GST_BIN(app->capture), source, convert, capsfilter, videorate,
                   app->capture_flip, videoscale, out_capsfilter, appsink, NULL);
  if (!gst_element_link_many(source, convert, capsfilter, videorate,
                            app->capture_flip, videoscale, out_capsfilter,
                            appsink, NULL)) {
    g_printerr("pipa-camera-upright: failed to link capture\n");
    return FALSE;
  }
  return TRUE;
}

int main(int argc, char **argv) {
  gchar *target = NULL;
  gchar *node_name = NULL;
  gchar *description = NULL;
  gchar *v4l2_device = NULL;
  gint direction = 0;
  gboolean start_idle = FALSE;
  GError *error = NULL;

  GOptionEntry entries[] = {
      {"target", 't', 0, G_OPTION_ARG_STRING, &target,
       "PipeWire camera node name or serial", "OBJECT"},
      {"node-name", 0, 0, G_OPTION_ARG_STRING, &node_name,
       "Virtual camera node name", "NAME"},
      {"description", 0, 0, G_OPTION_ARG_STRING, &description,
       "Virtual camera description", "DESC"},
      {"direction", 0, 0, G_OPTION_ARG_INT, &direction,
       "Initial GstVideoOrientationMethod value (0..7)", "N"},
      {"v4l2-device", 0, 0, G_OPTION_ARG_STRING, &v4l2_device,
       "Optional v4l2loopback device for V4L2-only apps", "/dev/videoN"},
      {"start-idle", 0, 0, G_OPTION_ARG_NONE, &start_idle,
       "Do not start camera capture until told to", NULL},
      {NULL}};

  GOptionContext *context = g_option_context_new("- pipa upright camera");
  g_option_context_add_main_entries(context, entries, NULL);
  g_option_context_add_group(context, gst_init_get_option_group());
  if (!g_option_context_parse(context, &argc, &argv, &error)) {
    g_printerr("pipa-camera-upright: %s\n", error->message);
    g_error_free(error);
    g_option_context_free(context);
    return 1;
  }
  g_option_context_free(context);

  if (target == NULL || node_name == NULL || description == NULL ||
      direction < 0 || direction > 7) {
    g_printerr("pipa-camera-upright: --target, --node-name, --description and "
               "--direction 0..7 are required\n");
    g_free(target);
    g_free(node_name);
    g_free(description);
    g_free(v4l2_device);
    return 1;
  }

  if (v4l2_device != NULL && access(v4l2_device, W_OK) != 0) {
    g_printerr("pipa-camera-upright: %s is not writable, "
               "skipping the V4L2 output\n",
               v4l2_device);
    g_free(v4l2_device);
    v4l2_device = NULL;
  }

  App app = {0};
  app.direction = direction;
  app.loop = g_main_loop_new(NULL, FALSE);

  if (!build_provider(&app, node_name, description, v4l2_device)) {
    g_main_loop_unref(app.loop);
    return 1;
  }
  if (!build_capture(&app, target)) {
    gst_object_unref(app.provider);
    g_main_loop_unref(app.loop);
    return 1;
  }

  GstBus *provider_bus = gst_element_get_bus(app.provider);
  app.provider_bus_watch = gst_bus_add_watch(provider_bus, on_provider_bus, &app);
  gst_object_unref(provider_bus);
  GstBus *capture_bus = gst_element_get_bus(app.capture);
  app.capture_bus_watch = gst_bus_add_watch(capture_bus, on_capture_bus, &app);
  gst_object_unref(capture_bus);
  app.sigint_watch = g_unix_signal_add(SIGINT, on_signal, &app);
  app.sigterm_watch = g_unix_signal_add(SIGTERM, on_signal, &app);

  if (gst_element_set_state(app.provider, GST_STATE_PLAYING) ==
      GST_STATE_CHANGE_FAILURE) {
    g_printerr("pipa-camera-upright: failed to play provider\n");
    g_main_loop_unref(app.loop);
    gst_object_unref(app.provider);
    gst_object_unref(app.capture);
    return 1;
  }
  // Give the virtual node a first frame so v4l2loopback with exclusive_caps=1
  // advertises capture and consumers can negotiate.
  push_black_frame(&app);

  app.stdin_channel = g_io_channel_unix_new(STDIN_FILENO);
  g_io_channel_set_encoding(app.stdin_channel, NULL, NULL);
  app.stdin_watch =
      g_io_add_watch(app.stdin_channel, G_IO_IN | G_IO_HUP | G_IO_ERR,
                     on_stdin, &app);

  if (start_idle)
    g_printerr("pipa-camera-upright: capture idle\n");
  else
    set_capture_active(&app, TRUE);

  g_main_loop_run(app.loop);

  set_capture_active(&app, FALSE);
  if (app.stdin_watch != 0)
    g_source_remove(app.stdin_watch);
  g_io_channel_unref(app.stdin_channel);
  if (app.provider_bus_watch != 0)
    g_source_remove(app.provider_bus_watch);
  if (app.capture_bus_watch != 0)
    g_source_remove(app.capture_bus_watch);
  if (app.sigint_watch != 0)
    g_source_remove(app.sigint_watch);
  if (app.sigterm_watch != 0)
    g_source_remove(app.sigterm_watch);
  gst_element_set_state(app.provider, GST_STATE_NULL);
  gst_element_set_state(app.capture, GST_STATE_NULL);
  gst_object_unref(app.provider);
  gst_object_unref(app.capture);
  g_main_loop_unref(app.loop);
  if (app.appsrc_caps != NULL)
    gst_caps_unref(app.appsrc_caps);
  g_free(target);
  g_free(node_name);
  g_free(description);
  g_free(v4l2_device);
  return 0;
}
