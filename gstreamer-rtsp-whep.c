/*
 * obs-gstreamer. OBS Studio plugin.
 * Standalone zero-reencode RTSP-to-WebRTC (WHEP) relay powered by
 * GStreamer rswebrtc (whepserversink) and OBS WebSocket v5 vendor API.
 *
 * Completely independent from gstreamer-source.c, master pipelines, and tee.
 */

#include "gstreamer-rtsp-whep.h"
#include "obs-websocket-api.h"

#include <obs-module.h>
#include <plugin-support.h>
#include <gst/gst.h>
#include <glib.h>

#include <stdio.h>
#include <string.h>
#include <stdbool.h>

#define RTSP_WHEP_VENDOR_NAME "obs-gstreamer"
#define RTSP_WHEP_PORT_START 8890
#define RTSP_WHEP_PORT_END 8921
#define RTSP_WHEP_PORT_COUNT (RTSP_WHEP_PORT_END - RTSP_WHEP_PORT_START + 1)

#define RTSP_WHEP_DEFAULT_MAX_VIEWERS 4
#define RTSP_WHEP_MAX_STREAMS 8
#define RTSP_WHEP_INITIAL_CONNECT_TIMEOUT_SEC 20
#define RTSP_WHEP_DISCONNECT_GRACE_SEC 10
#define RTSP_WHEP_DEFAULT_PATH "/whep/endpoint"

enum rtsp_whep_state {
	RTSP_WHEP_STATE_STARTING = 0,
	RTSP_WHEP_STATE_READY,
	RTSP_WHEP_STATE_STREAMING,
	RTSP_WHEP_STATE_IDLE,
	RTSP_WHEP_STATE_STOPPING,
	RTSP_WHEP_STATE_STOPPED,
	RTSP_WHEP_STATE_FAILED,
};

struct rtsp_whep_stream {
	gatomicrefcount ref_count;
	guint64 generation;

	char *stream_id;
	char *rtsp_url;
	char *rtsp_url_redacted;
	char *protocol;
	char *stun_server;
	char *turn_server;
	char *public_host;
	char *whep_url;
	char *path;
	char codec[16];
	char error_msg[256];

	int port;
	int max_viewers;
	int latency_ms;
	enum rtsp_whep_state state;

	volatile gint video_linked;
	volatile gint stopping;

	GstElement *pipeline;
	GstElement *rtspsrc;
	GstElement *whepsink;
	gulong pad_added_id;
	gulong consumer_added_id;
	gulong consumer_removed_id;
	guint bus_watch_id;
	guint grace_timer_id;

	GHashTable *consumers; /* consumer_id -> GINT_TO_POINTER(1) */
};

struct rtsp_whep_manager {
	GMutex lock;
	bool initialized;
	bool shutting_down;
	obs_websocket_vendor vendor;

	GHashTable *streams_by_url; /* rtsp_url -> struct rtsp_whep_stream * */
	GHashTable *streams_by_id;  /* stream_id -> struct rtsp_whep_stream * (borrowed) */
	bool port_in_use[RTSP_WHEP_PORT_COUNT];
	guint64 next_generation;

	GMainContext *loop_ctx;
	GMainLoop *loop;
	GThread *loop_thread;
};

static struct rtsp_whep_manager g_mgr;

/* ------------------------------------------------------------------------- */
/* Utility helpers                                                           */
/* ------------------------------------------------------------------------- */

static const char *state_to_string(enum rtsp_whep_state state)
{
	switch (state) {
	case RTSP_WHEP_STATE_STARTING:
		return "starting";
	case RTSP_WHEP_STATE_READY:
		return "ready";
	case RTSP_WHEP_STATE_STREAMING:
		return "streaming";
	case RTSP_WHEP_STATE_IDLE:
		return "idle";
	case RTSP_WHEP_STATE_STOPPING:
		return "stopping";
	case RTSP_WHEP_STATE_STOPPED:
		return "stopped";
	case RTSP_WHEP_STATE_FAILED:
		return "failed";
	default:
		return "unknown";
	}
}

static bool is_valid_rtsp_url(const char *url)
{
	if (!url || !*url)
		return false;
	return g_ascii_strncasecmp(url, "rtsp://", 7) == 0 ||
	       g_ascii_strncasecmp(url, "rtsps://", 8) == 0;
}

static char *redact_rtsp_url(const char *url)
{
	if (!url)
		return g_strdup("");

	const char *scheme_end = strstr(url, "://");
	if (!scheme_end)
		return g_strdup(url);

	const char *authority_start = scheme_end + 3;
	const char *path_start = strchr(authority_start, '/');
	const char *at = strchr(authority_start, '@');
	if (!at || (path_start && at > path_start))
		return g_strdup(url);

	return g_strdup_printf("%.*s***%s",
			       (int)(authority_start - url),
			       url,
			       at);
}

static bool check_plugin_element(const char *factory_name, GString *missing)
{
	GstElementFactory *f = gst_element_factory_find(factory_name);
	if (!f) {
		if (missing->len > 0)
			g_string_append(missing, ", ");
		g_string_append(missing, factory_name);
		return false;
	}
	gst_object_unref(f);
	return true;
}

static bool verify_runtime_elements(char *err_buf, size_t err_size)
{
	GString *missing = g_string_new(NULL);
	const char *required[] = {
		"whepserversink",
		"rtspsrc",
		"rtph264depay",
		"rtph265depay",
		"h264parse",
		"h265parse",
		"capsfilter",
		"queue",
		"webrtcbin",
		"nicesrc",
		"dtlsenc",
		"srtpenc",
		"sctpenc",
	};

	for (size_t i = 0; i < G_N_ELEMENTS(required); i++)
		check_plugin_element(required[i], missing);

	if (missing->len > 0) {
		g_snprintf(err_buf, err_size,
			   "Missing GStreamer runtime element(s): %s. "
			   "Ensure GStreamer 1.28+ with rswebrtc, nice, dtls, srtp, and sctp plugins is installed.",
			   missing->str);
		g_string_free(missing, TRUE);
		return false;
	}

	g_string_free(missing, TRUE);
	return true;
}

static void set_error_response(obs_data_t *response_data, const char *code, const char *message)
{
	obs_data_set_string(response_data, "error", code ? code : "internal_error");
	obs_data_set_string(response_data, "message", message ? message : "");
}

static struct rtsp_whep_stream *stream_ref(struct rtsp_whep_stream *s)
{
	if (s)
		g_atomic_ref_count_inc(&s->ref_count);
	return s;
}

static void stream_unref(gpointer data)
{
	struct rtsp_whep_stream *s = data;
	if (!s || !g_atomic_ref_count_dec(&s->ref_count))
		return;

	if (s->consumers)
		g_hash_table_destroy(s->consumers);
	g_free(s->stream_id);
	g_free(s->rtsp_url);
	g_free(s->rtsp_url_redacted);
	g_free(s->protocol);
	g_free(s->stun_server);
	g_free(s->turn_server);
	g_free(s->public_host);
	g_free(s->whep_url);
	g_free(s->path);
	g_free(s);
}

static void stream_closure_unref(gpointer data, GClosure *closure)
{
	UNUSED_PARAMETER(closure);
	stream_unref(data);
}

static int alloc_port_locked(void)
{
	for (int i = 0; i < RTSP_WHEP_PORT_COUNT; i++) {
		if (!g_mgr.port_in_use[i]) {
			g_mgr.port_in_use[i] = true;
			return RTSP_WHEP_PORT_START + i;
		}
	}
	return 0;
}

static void release_port_locked(int port)
{
	int idx = port - RTSP_WHEP_PORT_START;
	if (idx >= 0 && idx < RTSP_WHEP_PORT_COUNT)
		g_mgr.port_in_use[idx] = false;
}

static obs_data_t *build_stream_status_locked(const struct rtsp_whep_stream *s)
{
	obs_data_t *obj = obs_data_create();
	obs_data_set_string(obj, "stream_id", s->stream_id ? s->stream_id : "");
	obs_data_set_string(obj, "rtsp_url_redacted", s->rtsp_url_redacted ? s->rtsp_url_redacted : "");
	obs_data_set_string(obj, "whep_url", s->whep_url ? s->whep_url : "");
	obs_data_set_string(obj, "path", s->path ? s->path : RTSP_WHEP_DEFAULT_PATH);
	obs_data_set_int(obj, "port", s->port);
	obs_data_set_string(obj, "codec", s->codec[0] ? s->codec : "unknown");
	obs_data_set_string(obj, "state", state_to_string(s->state));
	obs_data_set_int(obj, "viewers", s->consumers ? (int64_t)g_hash_table_size(s->consumers) : 0);
	obs_data_set_int(obj, "max_viewers", s->max_viewers);
	obs_data_set_string(obj, "error", s->error_msg);
	return obj;
}

static void emit_stream_state_event(struct rtsp_whep_stream *s)
{
	obs_websocket_vendor vendor = NULL;
	obs_data_t *ev = NULL;

	g_mutex_lock(&g_mgr.lock);
	vendor = g_mgr.vendor;
	if (vendor && !g_mgr.shutting_down) {
		ev = obs_data_create();
		obs_data_set_string(ev, "stream_id", s->stream_id ? s->stream_id : "");
		obs_data_set_string(ev, "whep_url", s->whep_url ? s->whep_url : "");
		obs_data_set_string(ev, "codec", s->codec[0] ? s->codec : "unknown");
		obs_data_set_string(ev, "state", state_to_string(s->state));
		obs_data_set_int(ev, "viewers", s->consumers ? (int64_t)g_hash_table_size(s->consumers) : 0);
		obs_data_set_string(ev, "error", s->error_msg);
	}
	g_mutex_unlock(&g_mgr.lock);

	if (vendor && ev) {
		obs_websocket_vendor_emit_event(vendor, "webrtc_stream_state", ev);
		obs_data_release(ev);
	}
}

static void emit_viewer_event(struct rtsp_whep_stream *s, const char *consumer_id,
			      const char *event_name, guint viewers)
{
	obs_websocket_vendor vendor = NULL;
	obs_data_t *ev = NULL;

	g_mutex_lock(&g_mgr.lock);
	vendor = g_mgr.vendor;
	if (vendor && !g_mgr.shutting_down) {
		ev = obs_data_create();
		obs_data_set_string(ev, "stream_id", s->stream_id ? s->stream_id : "");
		obs_data_set_string(ev, "consumer_id", consumer_id ? consumer_id : "");
		obs_data_set_string(ev, "event", event_name ? event_name : "");
		obs_data_set_int(ev, "viewers", (int64_t)viewers);
	}
	g_mutex_unlock(&g_mgr.lock);

	if (vendor && ev) {
		obs_websocket_vendor_emit_event(vendor, "webrtc_viewer_event", ev);
		obs_data_release(ev);
	}
}

/* ------------------------------------------------------------------------- */
/* Worker loop scheduling helpers                                            */
/* ------------------------------------------------------------------------- */

static guint schedule_idle(GSourceFunc fn, gpointer data, GDestroyNotify notify)
{
	GSource *src = g_idle_source_new();
	g_source_set_callback(src, fn, data, notify);

	g_mutex_lock(&g_mgr.lock);
	GMainContext *ctx = g_mgr.loop_ctx ? g_main_context_ref(g_mgr.loop_ctx) : NULL;
	g_mutex_unlock(&g_mgr.lock);

	if (!ctx) {
		g_source_destroy(src);
		g_source_unref(src);
		return 0;
	}

	guint id = g_source_attach(src, ctx);
	g_main_context_unref(ctx);
	g_source_unref(src);
	return id;
}

static void cancel_timer_id(guint id)
{
	if (!id)
		return;
	g_mutex_lock(&g_mgr.lock);
	GMainContext *ctx = g_mgr.loop_ctx ? g_main_context_ref(g_mgr.loop_ctx) : NULL;
	g_mutex_unlock(&g_mgr.lock);
	if (!ctx)
		return;
	GSource *src = g_main_context_find_source_by_id(ctx, id);
	if (src)
		g_source_destroy(src);
	g_main_context_unref(ctx);
}

static void cancel_stream_grace_timer_locked(struct rtsp_whep_stream *s)
{
	if (s->grace_timer_id) {
		guint id = s->grace_timer_id;
		s->grace_timer_id = 0;
		GMainContext *ctx = g_mgr.loop_ctx;
		if (ctx) {
			GSource *src = g_main_context_find_source_by_id(ctx, id);
			if (src)
				g_source_destroy(src);
		}
	}
}

/* ------------------------------------------------------------------------- */
/* Stream start / teardown on worker thread                                  */
/* ------------------------------------------------------------------------- */

struct stream_task {
	struct rtsp_whep_stream *stream;
	guint64 generation;
	bool failed;
	char reason[256];
};

static void stream_task_free(gpointer data)
{
	struct stream_task *task = data;
	if (task) {
		stream_unref(task->stream);
		g_free(task);
	}
}

static void teardown_stream_elements(struct rtsp_whep_stream *s)
{
	GstElement *pipeline = NULL;
	GstElement *rtspsrc = NULL;
	GstElement *whepsink = NULL;
	gulong pad_added_id = 0;
	gulong consumer_added_id = 0;
	gulong consumer_removed_id = 0;
	guint bus_watch_id = 0;

	g_mutex_lock(&g_mgr.lock);
	cancel_stream_grace_timer_locked(s);
	bus_watch_id = s->bus_watch_id;
	s->bus_watch_id = 0;
	pad_added_id = s->pad_added_id;
	s->pad_added_id = 0;
	consumer_added_id = s->consumer_added_id;
	s->consumer_added_id = 0;
	consumer_removed_id = s->consumer_removed_id;
	s->consumer_removed_id = 0;
	rtspsrc = s->rtspsrc;
	s->rtspsrc = NULL;
	whepsink = s->whepsink;
	s->whepsink = NULL;
	pipeline = s->pipeline;
	s->pipeline = NULL;
	g_mutex_unlock(&g_mgr.lock);

	cancel_timer_id(bus_watch_id);

	if (rtspsrc) {
		if (pad_added_id)
			g_signal_handler_disconnect(rtspsrc, pad_added_id);
		gst_object_unref(rtspsrc);
	}
	if (whepsink) {
		if (consumer_added_id)
			g_signal_handler_disconnect(whepsink, consumer_added_id);
		if (consumer_removed_id)
			g_signal_handler_disconnect(whepsink, consumer_removed_id);
		gst_object_unref(whepsink);
	}
	if (pipeline) {
		gst_element_set_state(pipeline, GST_STATE_NULL);
		gst_object_unref(pipeline);
	}
}

static gboolean stop_stream_worker(gpointer user_data)
{
	struct stream_task *task = user_data;
	struct rtsp_whep_stream *s = task->stream;

	g_mutex_lock(&g_mgr.lock);
	bool removed = false;
	if (s->generation == task->generation) {
		if (task->failed) {
			s->state = RTSP_WHEP_STATE_FAILED;
			if (task->reason[0])
				g_strlcpy(s->error_msg, task->reason, sizeof(s->error_msg));
		} else {
			s->state = RTSP_WHEP_STATE_STOPPED;
		}
		if (g_hash_table_lookup(g_mgr.streams_by_url, s->rtsp_url) == s) {
			g_hash_table_remove(g_mgr.streams_by_url, s->rtsp_url);
			g_hash_table_remove(g_mgr.streams_by_id, s->stream_id);
			release_port_locked(s->port);
			removed = true;
		}
	}
	g_mutex_unlock(&g_mgr.lock);

	teardown_stream_elements(s);

	if (removed) {
		blog(LOG_INFO, "[obs-gstreamer][rtsp-whep] Stream %s (%s) stopped (state=%s)",
		     s->stream_id, s->rtsp_url_redacted, state_to_string(s->state));
		emit_stream_state_event(s);
		stream_unref(s); /* drop table ownership ref */
	}

	return G_SOURCE_REMOVE;
}

static void request_stream_stop(struct rtsp_whep_stream *s, bool failed, const char *reason)
{
	if (!s || !g_atomic_int_compare_and_exchange(&s->stopping, 0, 1))
		return;

	g_mutex_lock(&g_mgr.lock);
	if (!failed && s->state != RTSP_WHEP_STATE_FAILED)
		s->state = RTSP_WHEP_STATE_STOPPING;
	if (reason && reason[0])
		g_strlcpy(s->error_msg, reason, sizeof(s->error_msg));
	g_mutex_unlock(&g_mgr.lock);

	struct stream_task *task = g_new0(struct stream_task, 1);
	task->stream = stream_ref(s);
	task->generation = s->generation;
	task->failed = failed;
	if (reason && reason[0])
		g_strlcpy(task->reason, reason, sizeof(task->reason));

	if (schedule_idle(stop_stream_worker, task, stream_task_free) == 0)
		stream_task_free(task);
}

static gboolean on_grace_timeout(gpointer user_data)
{
	struct rtsp_whep_stream *s = user_data;
	bool should_stop = false;

	g_mutex_lock(&g_mgr.lock);
	s->grace_timer_id = 0;
	if (g_atomic_int_get(&s->stopping) == 0 &&
	    g_hash_table_size(s->consumers) == 0) {
		should_stop = true;
	}
	g_mutex_unlock(&g_mgr.lock);

	if (should_stop) {
		blog(LOG_INFO, "[obs-gstreamer][rtsp-whep] Stream %s idle with 0 viewers, stopping",
		     s->stream_id);
		request_stream_stop(s, false, NULL);
	}
	return G_SOURCE_REMOVE;
}

static void arm_grace_timer_locked(struct rtsp_whep_stream *s, guint seconds)
{
	cancel_stream_grace_timer_locked(s);
	if (g_atomic_int_get(&s->stopping) != 0 || g_mgr.shutting_down)
		return;

	GSource *src = g_timeout_source_new_seconds(seconds);
	g_source_set_callback(src, on_grace_timeout, stream_ref(s), stream_unref);
	if (g_mgr.loop_ctx)
		s->grace_timer_id = g_source_attach(src, g_mgr.loop_ctx);
	else
		g_source_destroy(src);
	g_source_unref(src);
}

static gboolean on_bus_message(GstBus *bus, GstMessage *msg, gpointer user_data)
{
	UNUSED_PARAMETER(bus);
	struct rtsp_whep_stream *s = user_data;

	if (g_atomic_int_get(&s->stopping) != 0)
		return G_SOURCE_CONTINUE;

	switch (GST_MESSAGE_TYPE(msg)) {
	case GST_MESSAGE_ERROR: {
		GError *err = NULL;
		gchar *dbg = NULL;
		gst_message_parse_error(msg, &err, &dbg);
		char reason[256];
		g_snprintf(reason, sizeof(reason), "%s",
			   (err && err->message) ? err->message : "GStreamer pipeline error");
		blog(LOG_ERROR, "[obs-gstreamer][rtsp-whep] Stream %s error: %s (debug: %s)",
		     s->stream_id, reason, dbg ? dbg : "none");
		if (err)
			g_error_free(err);
		g_free(dbg);
		request_stream_stop(s, true, reason);
		break;
	}
	case GST_MESSAGE_EOS:
		blog(LOG_INFO, "[obs-gstreamer][rtsp-whep] Stream %s reached EOS", s->stream_id);
		request_stream_stop(s, false, NULL);
		break;
	case GST_MESSAGE_WARNING: {
		GError *err = NULL;
		gchar *dbg = NULL;
		gst_message_parse_warning(msg, &err, &dbg);
		blog(LOG_WARNING, "[obs-gstreamer][rtsp-whep] Stream %s warning: %s (debug: %s)",
		     s->stream_id, (err && err->message) ? err->message : "warning",
		     dbg ? dbg : "none");
		if (err)
			g_error_free(err);
		g_free(dbg);
		break;
	}
	default:
		break;
	}

	return G_SOURCE_CONTINUE;
}

static void on_consumer_added(GstElement *sink, gchar *consumer_id,
			      GstElement *webrtcbin, gpointer user_data)
{
	UNUSED_PARAMETER(sink);
	struct rtsp_whep_stream *s = user_data;
	if (!s || g_atomic_int_get(&s->stopping) != 0)
		return;

	/* Tune viewer webrtcbin for fast LAN connect if supported */
	if (webrtcbin) {
		GObjectClass *klass = G_OBJECT_GET_CLASS(webrtcbin);
		if (g_object_class_find_property(klass, "latency"))
			g_object_set(webrtcbin, "latency", (guint)0, NULL);
		if (g_object_class_find_property(klass, "bundle-policy"))
			gst_util_set_object_arg(G_OBJECT(webrtcbin), "bundle-policy", "max-bundle");
	}

	guint viewers = 0;
	bool over_limit = false;
	g_mutex_lock(&g_mgr.lock);
	if (consumer_id && consumer_id[0])
		g_hash_table_insert(s->consumers, g_strdup(consumer_id), GINT_TO_POINTER(1));
	viewers = g_hash_table_size(s->consumers);
	over_limit = (s->max_viewers > 0 && (int)viewers > s->max_viewers);
	cancel_stream_grace_timer_locked(s);
	s->state = RTSP_WHEP_STATE_STREAMING;
	g_mutex_unlock(&g_mgr.lock);

	if (over_limit) {
		blog(LOG_WARNING, "[obs-gstreamer][rtsp-whep] Stream %s viewer count (%u) exceeds max_viewers (%d)",
		     s->stream_id, viewers, s->max_viewers);
	} else {
		blog(LOG_INFO, "[obs-gstreamer][rtsp-whep] Stream %s viewer added: %s (viewers=%u)",
		     s->stream_id, consumer_id ? consumer_id : "unknown", viewers);
	}

	emit_viewer_event(s, consumer_id, "added", viewers);
	emit_stream_state_event(s);
}

static void on_consumer_removed(GstElement *sink, gchar *consumer_id,
				GstElement *webrtcbin, gpointer user_data)
{
	UNUSED_PARAMETER(sink);
	UNUSED_PARAMETER(webrtcbin);
	struct rtsp_whep_stream *s = user_data;
	if (!s)
		return;

	guint viewers = 0;
	bool became_idle = false;
	g_mutex_lock(&g_mgr.lock);
	if (consumer_id && consumer_id[0])
		g_hash_table_remove(s->consumers, consumer_id);
	viewers = g_hash_table_size(s->consumers);
	if (viewers == 0 && g_atomic_int_get(&s->stopping) == 0) {
		s->state = RTSP_WHEP_STATE_IDLE;
		arm_grace_timer_locked(s, RTSP_WHEP_DISCONNECT_GRACE_SEC);
		became_idle = true;
	}
	g_mutex_unlock(&g_mgr.lock);

	blog(LOG_INFO, "[obs-gstreamer][rtsp-whep] Stream %s viewer removed: %s (viewers=%u)",
	     s->stream_id, consumer_id ? consumer_id : "unknown", viewers);

	emit_viewer_event(s, consumer_id, "removed", viewers);
	if (became_idle) {
		blog(LOG_INFO, "[obs-gstreamer][rtsp-whep] Stream %s idle; will stop in %ds if no viewer reconnects",
		     s->stream_id, RTSP_WHEP_DISCONNECT_GRACE_SEC);
	}
	emit_stream_state_event(s);
}

static void on_rtspsrc_pad_added(GstElement *src, GstPad *new_pad, gpointer user_data)
{
	UNUSED_PARAMETER(src);
	struct rtsp_whep_stream *s = user_data;
	if (!s || g_atomic_int_get(&s->stopping) != 0)
		return;

	GstCaps *caps = gst_pad_get_current_caps(new_pad);
	if (!caps)
		caps = gst_pad_query_caps(new_pad, NULL);
	if (!caps || gst_caps_get_size(caps) == 0) {
		if (caps)
			gst_caps_unref(caps);
		return;
	}

	const GstStructure *st = gst_caps_get_structure(caps, 0);
	const char *media = gst_structure_get_string(st, "media");
	const char *enc = gst_structure_get_string(st, "encoding-name");

	if (!media || g_ascii_strcasecmp(media, "video") != 0) {
		gst_caps_unref(caps);
		return;
	}

	bool is_h264 = enc && g_ascii_strcasecmp(enc, "H264") == 0;
	bool is_h265 = enc && (g_ascii_strcasecmp(enc, "H265") == 0 ||
			       g_ascii_strcasecmp(enc, "HEVC") == 0);
	if (!is_h264 && !is_h265) {
		char msg[256];
		g_snprintf(msg, sizeof(msg),
			   "Unsupported RTSP video codec '%s' (only H264 and H265/HEVC pass-through supported)",
			   enc ? enc : "unknown");
		blog(LOG_WARNING, "[obs-gstreamer][rtsp-whep] Stream %s: %s", s->stream_id, msg);
		g_mutex_lock(&g_mgr.lock);
		g_strlcpy(s->error_msg, msg, sizeof(s->error_msg));
		g_mutex_unlock(&g_mgr.lock);
		gst_caps_unref(caps);
		request_stream_stop(s, true, msg);
		return;
	}
	gst_caps_unref(caps);

	if (!g_atomic_int_compare_and_exchange(&s->video_linked, 0, 1))
		return;

	g_mutex_lock(&g_mgr.lock);
	GstElement *pipeline = s->pipeline ? gst_object_ref(s->pipeline) : NULL;
	GstElement *whepsink = s->whepsink ? gst_object_ref(s->whepsink) : NULL;
	g_mutex_unlock(&g_mgr.lock);

	if (!pipeline || !whepsink) {
		if (pipeline)
			gst_object_unref(pipeline);
		if (whepsink)
			gst_object_unref(whepsink);
		return;
	}

	GstElement *depay = gst_element_factory_make(is_h265 ? "rtph265depay" : "rtph264depay", NULL);
	GstElement *parse = gst_element_factory_make(is_h265 ? "h265parse" : "h264parse", NULL);
	GstElement *capsf = gst_element_factory_make("capsfilter", NULL);
	GstElement *queue = gst_element_factory_make("queue", NULL);

	if (!depay || !parse || !capsf || !queue) {
		if (depay) gst_object_unref(depay);
		if (parse) gst_object_unref(parse);
		if (capsf) gst_object_unref(capsf);
		if (queue) gst_object_unref(queue);
		gst_object_unref(pipeline);
		gst_object_unref(whepsink);
		request_stream_stop(s, true, "Failed to create depay/parse/capsfilter/queue elements");
		return;
	}

	g_object_set(parse, "config-interval", -1, NULL);

	GstCaps *out_caps = gst_caps_from_string(
		is_h265 ? "video/x-h265,stream-format=byte-stream,alignment=au"
			: "video/x-h264,stream-format=byte-stream,alignment=au");
	g_object_set(capsf, "caps", out_caps, NULL);
	gst_caps_unref(out_caps);

	g_object_set(queue,
		     "leaky", 2 /* downstream */,
		     "max-size-buffers", (guint)2,
		     "max-size-time", (guint64)0,
		     "max-size-bytes", (guint)0,
		     NULL);

	gst_bin_add_many(GST_BIN(pipeline), depay, parse, capsf, queue, NULL);

	bool linked = gst_element_link_many(depay, parse, capsf, queue, NULL);
	GstPad *depay_sink = gst_element_get_static_pad(depay, "sink");
	GstPad *queue_src = gst_element_get_static_pad(queue, "src");
	GstPad *whep_sink = gst_element_request_pad_simple(whepsink, "video_%u");
	if (!whep_sink && queue_src)
		whep_sink = gst_element_get_compatible_pad(whepsink, queue_src, NULL);

	if (!linked || !depay_sink || !queue_src || !whep_sink ||
	    gst_pad_link(new_pad, depay_sink) != GST_PAD_LINK_OK ||
	    gst_pad_link(queue_src, whep_sink) != GST_PAD_LINK_OK) {
		if (depay_sink) gst_object_unref(depay_sink);
		if (queue_src) gst_object_unref(queue_src);
		if (whep_sink) gst_object_unref(whep_sink);
		gst_object_unref(pipeline);
		gst_object_unref(whepsink);
		request_stream_stop(s, true, "Failed to link RTSP video stream to whepserversink");
		return;
	}

	gst_object_unref(depay_sink);
	gst_object_unref(queue_src);
	gst_object_unref(whep_sink);

	gst_element_sync_state_with_parent(queue);
	gst_element_sync_state_with_parent(capsf);
	gst_element_sync_state_with_parent(parse);
	gst_element_sync_state_with_parent(depay);

	g_mutex_lock(&g_mgr.lock);
	g_strlcpy(s->codec, is_h265 ? "H265" : "H264", sizeof(s->codec));
	if (g_hash_table_size(s->consumers) == 0 && g_atomic_int_get(&s->stopping) == 0)
		s->state = RTSP_WHEP_STATE_READY;
	g_mutex_unlock(&g_mgr.lock);

	blog(LOG_INFO, "[obs-gstreamer][rtsp-whep] Stream %s linked zero-reencode %s -> whepserversink (%s)",
	     s->stream_id, is_h265 ? "H265" : "H264", s->whep_url);
	emit_stream_state_event(s);

	gst_object_unref(pipeline);
	gst_object_unref(whepsink);
}

static void configure_whep_sink(struct rtsp_whep_stream *s, GstElement *whepsink)
{
	GObjectClass *sink_cls = G_OBJECT_GET_CLASS(whepsink);
	char host_addr[128];
	g_snprintf(host_addr, sizeof(host_addr), "http://0.0.0.0:%d", s->port);

	/* Pass-through streams cannot dynamically adapt camera bitrate */
	if (g_object_class_find_property(sink_cls, "congestion-control"))
		gst_util_set_object_arg(G_OBJECT(whepsink), "congestion-control", "disabled");

	if (s->stun_server && s->stun_server[0] &&
	    g_object_class_find_property(sink_cls, "stun-server")) {
		g_object_set(whepsink, "stun-server", s->stun_server, NULL);
	}

	if (s->turn_server && s->turn_server[0] &&
	    g_object_class_find_property(sink_cls, "turn-servers")) {
		GValue arr = G_VALUE_INIT;
		GValue item = G_VALUE_INIT;
		g_value_init(&arr, GST_TYPE_ARRAY);
		g_value_init(&item, G_TYPE_STRING);
		g_value_set_string(&item, s->turn_server);
		gst_value_array_append_value(&arr, &item);
		g_value_unset(&item);
		g_object_set_property(G_OBJECT(whepsink), "turn-servers", &arr);
		g_value_unset(&arr);
	} else if (s->turn_server && s->turn_server[0] &&
		   g_object_class_find_property(sink_cls, "turn-server")) {
		g_object_set(whepsink, "turn-server", s->turn_server, NULL);
	}

	bool host_configured = false;
	if (g_object_class_find_property(sink_cls, "signaller")) {
		GObject *signaller = NULL;
		g_object_get(whepsink, "signaller", &signaller, NULL);
		if (signaller) {
			GObjectClass *sig_cls = G_OBJECT_GET_CLASS(signaller);
			if (g_object_class_find_property(sig_cls, "host-addr")) {
				g_object_set(signaller, "host-addr", host_addr, NULL);
				host_configured = true;
			}
			g_object_unref(signaller);
		}
	}

	if (!host_configured) {
		if (g_object_class_find_property(sink_cls, "host-addr")) {
			g_object_set(whepsink, "host-addr", host_addr, NULL);
		} else {
			blog(LOG_WARNING, "[obs-gstreamer][rtsp-whep] Could not find host-addr property on whepserversink");
		}
	}
}

static gboolean start_stream_worker(gpointer user_data)
{
	struct stream_task *task = user_data;
	struct rtsp_whep_stream *s = task->stream;

	if (g_atomic_int_get(&s->stopping) != 0)
		return G_SOURCE_REMOVE;

	char pipe_name[96];
	g_snprintf(pipe_name, sizeof(pipe_name), "rtsp_whep_%s", s->stream_id);
	GstElement *pipeline = gst_pipeline_new(pipe_name);
	GstElement *rtspsrc = gst_element_factory_make("rtspsrc", "rtspsrc");
	GstElement *whepsink = gst_element_factory_make("whepserversink", "whepsink");

	if (!pipeline || !rtspsrc || !whepsink) {
		if (pipeline) gst_object_unref(pipeline);
		if (rtspsrc) gst_object_unref(rtspsrc);
		if (whepsink) gst_object_unref(whepsink);
		request_stream_stop(s, true, "Failed to instantiate pipeline, rtspsrc, or whepserversink");
		return G_SOURCE_REMOVE;
	}

	GObjectClass *src_cls = G_OBJECT_GET_CLASS(rtspsrc);
	g_object_set(rtspsrc,
		     "location", s->rtsp_url,
		     "latency", (guint)(s->latency_ms >= 0 ? s->latency_ms : 0),
		     NULL);

	if (s->protocol && g_ascii_strcasecmp(s->protocol, "udp") == 0)
		gst_util_set_object_arg(G_OBJECT(rtspsrc), "protocols", "udp");
	else if (s->protocol && g_ascii_strcasecmp(s->protocol, "auto") == 0)
		gst_util_set_object_arg(G_OBJECT(rtspsrc), "protocols", "udp+udp-mcast+tcp");
	else
		gst_util_set_object_arg(G_OBJECT(rtspsrc), "protocols", "tcp");

	if (g_object_class_find_property(src_cls, "drop-on-latency"))
		g_object_set(rtspsrc, "drop-on-latency", TRUE, NULL);
	if (g_object_class_find_property(src_cls, "tcp-timeout"))
		g_object_set(rtspsrc, "tcp-timeout", (guint64)5000000, NULL);

	configure_whep_sink(s, whepsink);

	gst_bin_add_many(GST_BIN(pipeline), rtspsrc, whepsink, NULL);

	gulong pad_added_id = g_signal_connect_data(
		rtspsrc, "pad-added",
		G_CALLBACK(on_rtspsrc_pad_added),
		stream_ref(s), stream_closure_unref, 0);

	gulong consumer_added_id = g_signal_connect_data(
		whepsink, "consumer-added",
		G_CALLBACK(on_consumer_added),
		stream_ref(s), stream_closure_unref, 0);

	gulong consumer_removed_id = g_signal_connect_data(
		whepsink, "consumer-removed",
		G_CALLBACK(on_consumer_removed),
		stream_ref(s), stream_closure_unref, 0);

	GstBus *bus = gst_element_get_bus(pipeline);
	GSource *bus_src = gst_bus_create_watch(bus);
	g_source_set_callback(bus_src, (GSourceFunc)on_bus_message, stream_ref(s), stream_unref);
	guint bus_watch_id = g_source_attach(bus_src, g_mgr.loop_ctx);
	g_source_unref(bus_src);
	gst_object_unref(bus);

	g_mutex_lock(&g_mgr.lock);
	if (g_atomic_int_get(&s->stopping) != 0 || g_mgr.shutting_down) {
		g_mutex_unlock(&g_mgr.lock);
		cancel_timer_id(bus_watch_id);
		g_signal_handler_disconnect(rtspsrc, pad_added_id);
		g_signal_handler_disconnect(whepsink, consumer_added_id);
		g_signal_handler_disconnect(whepsink, consumer_removed_id);
		gst_object_unref(pipeline);
		return G_SOURCE_REMOVE;
	}
	s->pipeline = gst_object_ref(pipeline);
	s->rtspsrc = gst_object_ref(rtspsrc);
	s->whepsink = gst_object_ref(whepsink);
	s->pad_added_id = pad_added_id;
	s->consumer_added_id = consumer_added_id;
	s->consumer_removed_id = consumer_removed_id;
	s->bus_watch_id = bus_watch_id;
	arm_grace_timer_locked(s, RTSP_WHEP_INITIAL_CONNECT_TIMEOUT_SEC);
	g_mutex_unlock(&g_mgr.lock);

	GstStateChangeReturn ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
	gst_object_unref(pipeline);
	if (ret == GST_STATE_CHANGE_FAILURE) {
		request_stream_stop(s, true, "Failed to transition RTSP-WHEP pipeline to PLAYING");
		return G_SOURCE_REMOVE;
	}

	blog(LOG_INFO, "[obs-gstreamer][rtsp-whep] Started stream %s for %s -> %s",
	     s->stream_id, s->rtsp_url_redacted, s->whep_url);
	emit_stream_state_event(s);
	return G_SOURCE_REMOVE;
}

static gpointer worker_thread_func(gpointer data)
{
	UNUSED_PARAMETER(data);
	g_main_context_push_thread_default(g_mgr.loop_ctx);
	g_main_loop_run(g_mgr.loop);
	g_main_context_pop_thread_default(g_mgr.loop_ctx);
	return NULL;
}

/* ------------------------------------------------------------------------- */
/* OBS WebSocket v5 vendor request callbacks (non-blocking)                  */
/* ------------------------------------------------------------------------- */

static void ws_webrtc_start_rtsp(obs_data_t *request_data,
				 obs_data_t *response_data,
				 void *priv_data)
{
	UNUSED_PARAMETER(priv_data);

	const char *rtsp_url = obs_data_get_string(request_data, "rtsp_url");
	if (!is_valid_rtsp_url(rtsp_url)) {
		set_error_response(response_data, "invalid_request",
				   "Field 'rtsp_url' is required and must start with rtsp:// or rtsps://");
		return;
	}

	char err_buf[512] = {0};
	if (!verify_runtime_elements(err_buf, sizeof(err_buf))) {
		set_error_response(response_data, "missing_plugin", err_buf);
		return;
	}

	const char *protocol = obs_data_get_string(request_data, "protocol");
	const char *stun_server = obs_data_get_string(request_data, "stun_server");
	const char *turn_server = obs_data_get_string(request_data, "turn_server");
	const char *public_host = obs_data_get_string(request_data, "public_host");
	int max_viewers = (int)obs_data_get_int(request_data, "max_viewers");
	int latency_ms = (int)obs_data_get_int(request_data, "latency_ms");

	if (max_viewers <= 0)
		max_viewers = RTSP_WHEP_DEFAULT_MAX_VIEWERS;
	if (latency_ms < 0)
		latency_ms = 0;

	if (!public_host || !public_host[0])
		public_host = "127.0.0.1";

	g_mutex_lock(&g_mgr.lock);
	if (g_mgr.shutting_down) {
		g_mutex_unlock(&g_mgr.lock);
		set_error_response(response_data, "shutting_down", "Plugin is shutting down");
		return;
	}

	struct rtsp_whep_stream *existing = g_hash_table_lookup(g_mgr.streams_by_url, rtsp_url);
	if (existing && g_atomic_int_get(&existing->stopping) == 0 &&
	    existing->state != RTSP_WHEP_STATE_FAILED) {
		if (g_hash_table_size(existing->consumers) == 0)
			arm_grace_timer_locked(existing, RTSP_WHEP_INITIAL_CONNECT_TIMEOUT_SEC);
		obs_data_t *status = build_stream_status_locked(existing);
		g_mutex_unlock(&g_mgr.lock);

		obs_data_apply(response_data, status);
		obs_data_set_bool(response_data, "shared", true);
		obs_data_release(status);
		return;
	}

	if (g_hash_table_size(g_mgr.streams_by_url) >= RTSP_WHEP_MAX_STREAMS) {
		g_mutex_unlock(&g_mgr.lock);
		set_error_response(response_data, "limit_reached",
				   "Maximum concurrent RTSP-to-WebRTC streams reached");
		return;
	}

	int port = alloc_port_locked();
	if (port == 0) {
		g_mutex_unlock(&g_mgr.lock);
		set_error_response(response_data, "no_ports",
				   "No free ports available in RTSP-WHEP port range");
		return;
	}

	struct rtsp_whep_stream *s = g_new0(struct rtsp_whep_stream, 1);
	g_atomic_ref_count_init(&s->ref_count);
	s->generation = ++g_mgr.next_generation;
	s->stream_id = g_strdup_printf("rtsp-%04" G_GUINT64_FORMAT "-%06x",
				       s->generation,
				       (unsigned int)(g_random_int() & 0xffffff));
	s->rtsp_url = g_strdup(rtsp_url);
	s->rtsp_url_redacted = redact_rtsp_url(rtsp_url);
	s->protocol = g_strdup((protocol && protocol[0]) ? protocol : "tcp");
	s->stun_server = (stun_server && stun_server[0]) ? g_strdup(stun_server) : NULL;
	s->turn_server = (turn_server && turn_server[0]) ? g_strdup(turn_server) : NULL;
	s->public_host = g_strdup(public_host);
	s->port = port;
	s->path = g_strdup(RTSP_WHEP_DEFAULT_PATH);
	s->whep_url = g_strdup_printf("http://%s:%d%s", s->public_host, s->port, s->path);
	s->max_viewers = max_viewers;
	s->latency_ms = latency_ms;
	s->state = RTSP_WHEP_STATE_STARTING;
	g_strlcpy(s->codec, "unknown", sizeof(s->codec));
	s->consumers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	g_hash_table_insert(g_mgr.streams_by_url, g_strdup(s->rtsp_url), s);
	g_hash_table_insert(g_mgr.streams_by_id, g_strdup(s->stream_id), s);

	obs_data_t *status = build_stream_status_locked(s);

	struct stream_task *task = g_new0(struct stream_task, 1);
	task->stream = stream_ref(s);
	task->generation = s->generation;
	g_mutex_unlock(&g_mgr.lock);

	if (schedule_idle(start_stream_worker, task, stream_task_free) == 0) {
		stream_task_free(task);
		g_mutex_lock(&g_mgr.lock);
		if (g_hash_table_lookup(g_mgr.streams_by_url, s->rtsp_url) == s) {
			g_hash_table_remove(g_mgr.streams_by_url, s->rtsp_url);
			g_hash_table_remove(g_mgr.streams_by_id, s->stream_id);
			release_port_locked(s->port);
		}
		g_mutex_unlock(&g_mgr.lock);
		stream_unref(s);
		obs_data_release(status);
		set_error_response(response_data, "internal_error", "Failed to schedule stream start");
		return;
	}

	obs_data_apply(response_data, status);
	obs_data_set_bool(response_data, "shared", false);
	obs_data_release(status);
}

static void ws_webrtc_list_streams(obs_data_t *request_data,
				   obs_data_t *response_data,
				   void *priv_data)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv_data);

	obs_data_array_t *arr = obs_data_array_create();
	g_mutex_lock(&g_mgr.lock);
	GHashTableIter iter;
	gpointer key, value;
	g_hash_table_iter_init(&iter, g_mgr.streams_by_id);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		obs_data_t *item = build_stream_status_locked((const struct rtsp_whep_stream *)value);
		obs_data_array_push_back(arr, item);
		obs_data_release(item);
	}
	g_mutex_unlock(&g_mgr.lock);

	obs_data_set_array(response_data, "streams", arr);
	obs_data_array_release(arr);
}

static struct rtsp_whep_stream *find_stream_locked(obs_data_t *request_data)
{
	const char *stream_id = obs_data_get_string(request_data, "stream_id");
	const char *rtsp_url = obs_data_get_string(request_data, "rtsp_url");

	if (stream_id && stream_id[0])
		return g_hash_table_lookup(g_mgr.streams_by_id, stream_id);
	if (rtsp_url && rtsp_url[0])
		return g_hash_table_lookup(g_mgr.streams_by_url, rtsp_url);
	return NULL;
}

static void ws_webrtc_get_status(obs_data_t *request_data,
				 obs_data_t *response_data,
				 void *priv_data)
{
	UNUSED_PARAMETER(priv_data);

	const char *stream_id = obs_data_get_string(request_data, "stream_id");
	const char *rtsp_url = obs_data_get_string(request_data, "rtsp_url");
	if ((!stream_id || !stream_id[0]) && (!rtsp_url || !rtsp_url[0])) {
		set_error_response(response_data, "invalid_request",
				   "Provide 'stream_id' or 'rtsp_url'");
		return;
	}

	g_mutex_lock(&g_mgr.lock);
	struct rtsp_whep_stream *s = find_stream_locked(request_data);
	if (!s) {
		g_mutex_unlock(&g_mgr.lock);
		set_error_response(response_data, "not_found", "Stream not found");
		return;
	}
	obs_data_t *status = build_stream_status_locked(s);
	g_mutex_unlock(&g_mgr.lock);

	obs_data_apply(response_data, status);
	obs_data_release(status);
}

static void ws_webrtc_stop_stream(obs_data_t *request_data,
				  obs_data_t *response_data,
				  void *priv_data)
{
	UNUSED_PARAMETER(priv_data);

	const char *stream_id = obs_data_get_string(request_data, "stream_id");
	const char *rtsp_url = obs_data_get_string(request_data, "rtsp_url");
	if ((!stream_id || !stream_id[0]) && (!rtsp_url || !rtsp_url[0])) {
		set_error_response(response_data, "invalid_request",
				   "Provide 'stream_id' or 'rtsp_url'");
		return;
	}

	g_mutex_lock(&g_mgr.lock);
	struct rtsp_whep_stream *s = find_stream_locked(request_data);
	if (!s) {
		g_mutex_unlock(&g_mgr.lock);
		set_error_response(response_data, "not_found", "Stream not found");
		return;
	}
	char *id_copy = g_strdup(s->stream_id);
	stream_ref(s);
	g_mutex_unlock(&g_mgr.lock);

	request_stream_stop(s, false, NULL);
	stream_unref(s);

	obs_data_set_string(response_data, "stream_id", id_copy);
	obs_data_set_string(response_data, "state", "stopping");
	g_free(id_copy);
}

/* ------------------------------------------------------------------------- */
/* Plugin lifecycle                                                          */
/* ------------------------------------------------------------------------- */

void gstreamer_rtsp_whep_register(void)
{
	if (g_mgr.initialized)
		return;

	g_mutex_init(&g_mgr.lock);
	g_mgr.streams_by_url = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_mgr.streams_by_id = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_mgr.shutting_down = false;
	g_mgr.initialized = true;

	obs_websocket_vendor vendor = obs_websocket_register_vendor(RTSP_WHEP_VENDOR_NAME);
	if (!vendor) {
		blog(LOG_INFO, "[obs-gstreamer][rtsp-whep] obs-websocket not available; vendor API disabled");
		return;
	}

	g_mgr.loop_ctx = g_main_context_new();
	g_mgr.loop = g_main_loop_new(g_mgr.loop_ctx, FALSE);
	GError *err = NULL;
	g_mgr.loop_thread = g_thread_try_new("gst-rtsp-whep", worker_thread_func, NULL, &err);
	if (!g_mgr.loop_thread) {
		blog(LOG_ERROR, "[obs-gstreamer][rtsp-whep] Failed to start worker thread: %s",
		     (err && err->message) ? err->message : "unknown");
		if (err)
			g_error_free(err);
		g_main_loop_unref(g_mgr.loop);
		g_mgr.loop = NULL;
		g_main_context_unref(g_mgr.loop_ctx);
		g_mgr.loop_ctx = NULL;
		return;
	}

	g_mutex_lock(&g_mgr.lock);
	g_mgr.vendor = vendor;
	g_mutex_unlock(&g_mgr.lock);

	obs_websocket_vendor_register_request(vendor, "webrtc_start_rtsp", ws_webrtc_start_rtsp, NULL);
	obs_websocket_vendor_register_request(vendor, "webrtc_list_streams", ws_webrtc_list_streams, NULL);
	obs_websocket_vendor_register_request(vendor, "webrtc_get_status", ws_webrtc_get_status, NULL);
	obs_websocket_vendor_register_request(vendor, "webrtc_stop_stream", ws_webrtc_stop_stream, NULL);

	blog(LOG_INFO, "[obs-gstreamer][rtsp-whep] Registered OBS WebSocket v5 vendor '%s'",
	     RTSP_WHEP_VENDOR_NAME);
}

void gstreamer_rtsp_whep_shutdown(void)
{
	if (!g_mgr.initialized)
		return;

	GPtrArray *to_stop = g_ptr_array_new_with_free_func(stream_unref);

	g_mutex_lock(&g_mgr.lock);
	g_mgr.shutting_down = true;
	g_mgr.vendor = NULL;
	GHashTableIter iter;
	gpointer key, value;
	g_hash_table_iter_init(&iter, g_mgr.streams_by_url);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		struct rtsp_whep_stream *s = value;
		g_ptr_array_add(to_stop, stream_ref(s));
	}
	g_hash_table_remove_all(g_mgr.streams_by_url);
	g_hash_table_remove_all(g_mgr.streams_by_id);
	memset(g_mgr.port_in_use, 0, sizeof(g_mgr.port_in_use));
	g_mutex_unlock(&g_mgr.lock);

	for (guint i = 0; i < to_stop->len; i++) {
		struct rtsp_whep_stream *s = g_ptr_array_index(to_stop, i);
		g_atomic_int_set(&s->stopping, 1);
		teardown_stream_elements(s);
		stream_unref(s); /* drop table ownership ref */
	}
	g_ptr_array_unref(to_stop);

	if (g_mgr.loop)
		g_main_loop_quit(g_mgr.loop);
	if (g_mgr.loop_thread) {
		g_thread_join(g_mgr.loop_thread);
		g_mgr.loop_thread = NULL;
	}
	if (g_mgr.loop) {
		g_main_loop_unref(g_mgr.loop);
		g_mgr.loop = NULL;
	}
	if (g_mgr.loop_ctx) {
		g_main_context_unref(g_mgr.loop_ctx);
		g_mgr.loop_ctx = NULL;
	}

	g_hash_table_destroy(g_mgr.streams_by_url);
	g_mgr.streams_by_url = NULL;
	g_hash_table_destroy(g_mgr.streams_by_id);
	g_mgr.streams_by_id = NULL;
	g_mutex_clear(&g_mgr.lock);
	g_mgr.initialized = false;
}
