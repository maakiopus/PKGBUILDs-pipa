// SPDX-License-Identifier: MIT
// Upright camera bridge for pipa.
//
// Captures one PipeWire camera, applies a single combined videoflip direction
// and exposes the result as a virtual Video/Source. The direction is updated
// at runtime by writing one 0..7 GstVideoOrientationMethod value per line to
// stdin. pipa-orientation owns the display/sensor/mirror math and sends those
// lines whenever the display transform changes.
//
// Output caps are pinned to RGBA with the source width/height/framerate so the
// link does not renegotiate on every rotation or frame. videorate keeps the
// framerate fixed and a leaky queue bounds latency if a consumer is slow.

#include <glib-unix.h>
#include <gst/gst.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
  GstElement *pipeline;
  GstElement *source;
  GstElement *capsfilter;
  GstElement *flip;
  GstElement *v4l2sink;
  GMainLoop *loop;
  GstCaps *filter_caps;
  GIOChannel *stdin_channel;
  guint bus_watch;
  guint stdin_watch;
  guint sigint_watch;
  guint sigterm_watch;
} App;

typedef struct {
  App *app;
  GstCaps *caps;
} CapsUpdate;

static void quit_loop(App *app) {
  if (app->loop != NULL)
    g_main_loop_quit(app->loop);
}

static gboolean on_signal(gpointer data) {
  App *app = data;
  // The signal source is removed by GLib after this callback; do not try to
  // remove it again during shutdown.
  app->sigint_watch = 0;
  app->sigterm_watch = 0;
  quit_loop(app);
  return G_SOURCE_REMOVE;
}

static gboolean on_bus(GstBus *bus, GstMessage *msg, gpointer data) {
  App *app = data;
  (void)bus;

  switch (GST_MESSAGE_TYPE(msg)) {
  case GST_MESSAGE_ERROR: {
    GError *error = NULL;
    gchar *debug = NULL;
    gst_message_parse_error(msg, &error, &debug);
    g_printerr("pipa-camera-upright: error from %s: %s (%s)\n",
               GST_MESSAGE_SRC_NAME(msg), error->message,
               debug != NULL ? debug : "no debug");
    g_error_free(error);
    g_free(debug);
    if (app->v4l2sink != NULL &&
        GST_MESSAGE_SRC(msg) == GST_OBJECT_CAST(app->v4l2sink)) {
      // The loopback device can disappear while the app runs. Keep the
      // PipeWire output alive instead of tearing down the whole bridge.
      g_printerr("pipa-camera-upright: v4l2 branch failed, "
                 "continuing with the PipeWire camera\n");
    } else {
      quit_loop(app);
    }
    break;
  }
  case GST_MESSAGE_WARNING: {
    GError *error = NULL;
    gchar *debug = NULL;
    gst_message_parse_warning(msg, &error, &debug);
    g_printerr("pipa-camera-upright: warning from %s: %s (%s)\n",
               GST_MESSAGE_SRC_NAME(msg), error->message,
               debug != NULL ? debug : "no debug");
    g_error_free(error);
    g_free(debug);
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

static void apply_filter_caps(App *app, GstCaps *caps) {
  const GstStructure *s = gst_caps_get_structure(caps, 0);
  gint width = 0, height = 0, fps_n = 0, fps_d = 1;
  gchar *text;

  if (s != NULL) {
    gst_structure_get_int(s, "width", &width);
    gst_structure_get_int(s, "height", &height);
    gst_structure_get_fraction(s, "framerate", &fps_n, &fps_d);
  }

  if (width > 0 && height > 0) {
    if (fps_n <= 0 || fps_d <= 0) {
      fps_n = 30;
      fps_d = 1;
    }
    text = g_strdup_printf("video/x-raw,format=RGBA,width=%d,height=%d,"
                          "framerate=%d/%d",
                          width, height, fps_n, fps_d);
  } else {
    // Source caps are not available yet; notify::caps will set them later.
    text = g_strdup("video/x-raw,format=RGBA");
  }

  GstCaps *new_caps = gst_caps_from_string(text);
  g_free(text);
  if (app->filter_caps != NULL && gst_caps_is_equal(app->filter_caps, new_caps)) {
    gst_caps_unref(new_caps);
    return;
  }

  g_object_set(app->capsfilter, "caps", new_caps, NULL);
  if (app->filter_caps != NULL)
    gst_caps_unref(app->filter_caps);
  app->filter_caps = gst_caps_ref(new_caps);

  gchar *caps_text = gst_caps_to_string(new_caps);
  g_printerr("pipa-camera-upright: output caps %s\n", caps_text);
  g_free(caps_text);
  gst_caps_unref(new_caps);
}

static gboolean caps_update_idle(gpointer data) {
  CapsUpdate *update = data;
  if (update->caps != NULL)
    apply_filter_caps(update->app, update->caps);
  if (update->caps != NULL)
    gst_caps_unref(update->caps);
  g_free(update);
  return G_SOURCE_REMOVE;
}

static void on_source_caps(GstPad *pad, GParamSpec *pspec, gpointer data) {
  (void)pspec;
  GstCaps *caps = gst_pad_get_current_caps(pad);
  if (caps == NULL)
    return;
  CapsUpdate *update = g_new0(CapsUpdate, 1);
  update->app = data;
  update->caps = caps;
  g_idle_add(caps_update_idle, update);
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
    gchar *end = NULL;
    long value = strtol(line, &end, 10);
    if (end != line && *end == '\0' && value >= 0 && value <= 7) {
      g_object_set(app->flip, "video-direction", (gint)value, NULL);
      g_printerr("pipa-camera-upright: direction %ld\n", value);
    } else {
      g_printerr("pipa-camera-upright: ignoring direction '%s'\n", line);
    }
    g_free(line);
  }
  if (error != NULL)
    g_error_free(error);
  return G_SOURCE_CONTINUE;
}

int main(int argc, char **argv) {
  gchar *target = NULL;
  gchar *node_name = NULL;
  gchar *description = NULL;
  gchar *v4l2_device = NULL;
  gint direction = 0;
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

  App app = {0};
  app.pipeline = gst_pipeline_new("pipa-camera-upright");
  app.source = gst_element_factory_make("pipewiresrc", "source");
  GstElement *convert_in = gst_element_factory_make("videoconvert", NULL);
  app.capsfilter = gst_element_factory_make("capsfilter", NULL);
  GstElement *videorate = gst_element_factory_make("videorate", NULL);
  app.flip = gst_element_factory_make("videoflip", NULL);
  GstElement *queue = gst_element_factory_make("queue", NULL);
  GstElement *convert_out = gst_element_factory_make("videoconvert", NULL);
  GstElement *sink = gst_element_factory_make("pipewiresink", NULL);

  if (app.pipeline == NULL || app.source == NULL || convert_in == NULL ||
      app.capsfilter == NULL || videorate == NULL || app.flip == NULL ||
      queue == NULL || convert_out == NULL || sink == NULL) {
    g_printerr("pipa-camera-upright: missing GStreamer element "
               "(pipewiresrc/videoconvert/capsfilter/videorate/videoflip/"
               "queue/pipewiresink)\n");
    return 1;
  }

  GstStructure *source_props = gst_structure_new(
      "props", "node.dont-fallback", G_TYPE_BOOLEAN, TRUE, NULL);
  g_object_set(app.source, "target-object", target, "client-name",
               "pipa-camera-upright", "stream-properties", source_props, NULL);
  gst_structure_free(source_props);

  GstStructure *stream_props =
      gst_structure_new("props", "media.class", G_TYPE_STRING, "Video/Source",
                        "node.name", G_TYPE_STRING, node_name,
                        "node.description", G_TYPE_STRING, description,
                        "media.role", G_TYPE_STRING, "Camera",
                        "priority.session", G_TYPE_INT, 2000, NULL);
  g_object_set(sink, "mode", 2 /* provide */, "stream-properties",
               stream_props, "async", FALSE, "sync", FALSE, NULL);
  gst_structure_free(stream_props);

  g_object_set(app.flip, "video-direction", direction, NULL);
  configure_queue(queue);

  GstElement *tee = gst_element_factory_make("tee", NULL);
  GstElement *keep_queue = gst_element_factory_make("queue", NULL);
  GstElement *keep_sink = gst_element_factory_make("fakesink", NULL);
  GstElement *queue_v4l2 = NULL;
  GstElement *convert_v4l2 = NULL;
  if (tee == NULL || keep_queue == NULL || keep_sink == NULL) {
    g_printerr("pipa-camera-upright: missing tee/queue/fakesink\n");
    gst_object_unref(app.pipeline);
    return 1;
  }
  configure_queue(keep_queue);
  g_object_set(keep_sink, "sync", FALSE, "async", FALSE, NULL);

  gboolean use_v4l2 = v4l2_device != NULL;
  if (use_v4l2 && access(v4l2_device, W_OK) != 0) {
    g_printerr("pipa-camera-upright: %s is not writable, "
               "skipping the V4L2 output\n",
               v4l2_device);
    use_v4l2 = FALSE;
  }
  if (use_v4l2) {
    queue_v4l2 = gst_element_factory_make("queue", NULL);
    convert_v4l2 = gst_element_factory_make("videoconvert", NULL);
    app.v4l2sink = gst_element_factory_make("v4l2sink", NULL);
    if (queue_v4l2 == NULL || convert_v4l2 == NULL || app.v4l2sink == NULL) {
      g_printerr("pipa-camera-upright: v4l2sink unavailable, "
                 "skipping the V4L2 output\n");
      if (queue_v4l2 != NULL)
        gst_object_unref(queue_v4l2);
      if (convert_v4l2 != NULL)
        gst_object_unref(convert_v4l2);
      if (app.v4l2sink != NULL)
        gst_object_unref(app.v4l2sink);
      queue_v4l2 = NULL;
      convert_v4l2 = NULL;
      app.v4l2sink = NULL;
      use_v4l2 = FALSE;
    } else {
      configure_queue(queue_v4l2);
      g_object_set(app.v4l2sink, "device", v4l2_device, "sync", FALSE, NULL);
    }
  }

  GstCaps *initial_caps = gst_caps_from_string("video/x-raw,format=RGBA");
  g_object_set(app.capsfilter, "caps", initial_caps, NULL);
  app.filter_caps = gst_caps_ref(initial_caps);
  gst_caps_unref(initial_caps);

  gst_bin_add_many(GST_BIN(app.pipeline), app.source, convert_in,
                   app.capsfilter, videorate, app.flip, tee, queue,
                   convert_out, sink, keep_queue, keep_sink, NULL);
  if (use_v4l2)
    gst_bin_add_many(GST_BIN(app.pipeline), queue_v4l2, convert_v4l2,
                     app.v4l2sink, NULL);

  gboolean linked =
      gst_element_link_many(app.source, convert_in, app.capsfilter, videorate,
                            app.flip, tee, NULL) &&
      link_tee_branch(tee, queue) &&
      gst_element_link_many(queue, convert_out, sink, NULL) &&
      link_tee_branch(tee, keep_queue) &&
      gst_element_link_many(keep_queue, keep_sink, NULL);
  // Keep one always-linked branch: without a consumer, pipewiresink can
  // return not-linked and stop the whole capture.
  if (linked && use_v4l2) {
    linked = link_tee_branch(tee, queue_v4l2) &&
             gst_element_link_many(queue_v4l2, convert_v4l2, app.v4l2sink, NULL);
    if (linked)
      g_printerr("pipa-camera-upright: V4L2 output on %s\n", v4l2_device);
  }
  if (!linked) {
    g_printerr("pipa-camera-upright: failed to link pipeline\n");
    gst_object_unref(app.pipeline);
    return 1;
  }

  app.loop = g_main_loop_new(NULL, FALSE);
  GstBus *bus = gst_element_get_bus(app.pipeline);
  app.bus_watch = gst_bus_add_watch(bus, on_bus, &app);
  gst_object_unref(bus);
  app.sigint_watch = g_unix_signal_add(SIGINT, on_signal, &app);
  app.sigterm_watch = g_unix_signal_add(SIGTERM, on_signal, &app);

  // Connect before going to PLAYING: a PAUSED->PLAYING transition on a live
  // source can race the first buffer and make pipewiresrc report not-linked.
  GstPad *source_pad = gst_element_get_static_pad(app.source, "src");
  g_signal_connect(source_pad, "notify::caps", G_CALLBACK(on_source_caps),
                   &app);
  gst_object_unref(source_pad);

  if (gst_element_set_state(app.pipeline, GST_STATE_PLAYING) ==
      GST_STATE_CHANGE_FAILURE) {
    g_printerr("pipa-camera-upright: failed to play pipeline\n");
    g_main_loop_unref(app.loop);
    gst_object_unref(app.pipeline);
    return 1;
  }

  app.stdin_channel = g_io_channel_unix_new(STDIN_FILENO);
  g_io_channel_set_encoding(app.stdin_channel, NULL, NULL);
  app.stdin_watch =
      g_io_add_watch(app.stdin_channel, G_IO_IN | G_IO_HUP | G_IO_ERR,
                     on_stdin, &app);

  g_main_loop_run(app.loop);

  if (app.stdin_watch != 0)
    g_source_remove(app.stdin_watch);
  g_io_channel_unref(app.stdin_channel);
  if (app.bus_watch != 0)
    g_source_remove(app.bus_watch);
  if (app.sigint_watch != 0)
    g_source_remove(app.sigint_watch);
  if (app.sigterm_watch != 0)
    g_source_remove(app.sigterm_watch);
  gst_element_set_state(app.pipeline, GST_STATE_NULL);
  gst_object_unref(app.pipeline);
  g_main_loop_unref(app.loop);
  if (app.filter_caps != NULL)
    gst_caps_unref(app.filter_caps);
  g_free(target);
  g_free(node_name);
  g_free(description);
  g_free(v4l2_device);
  return 0;
}
