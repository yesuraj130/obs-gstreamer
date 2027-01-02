/*
 * obs-gstreamer: Independent Branch Management (v4.4 Pub-Sub Hub)
 *
 * Every output owns its own GstPipeline, GstBus, and appsrc(s).
 * NO branch element is ever added to any master pipeline.
 */

#include "gstreamer-rtspserver.h"
#include "gstreamer-helper.h"

#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <gst/rtsp-server/rtsp-server.h>
#include <obs-module.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Shared RTSP Server Port Pool
 * ========================================================================= */

typedef struct {
	char          *service;
	GstRTSPServer *server;
	guint          attach_id;
	int            mount_count;
} rtsp_server_entry_t;

static GMutex         g_rtsp_pool_mutex;
static GPtrArray     *g_rtsp_servers = NULL;
static GMainContext  *g_rtsp_ctx = NULL;
static GMainLoop     *g_rtsp_loop = NULL;
static GThread       *g_rtsp_thread = NULL;

static gpointer rtsp_loop_thread(gpointer data)
{
	UNUSED_PARAMETER(data);
	g_main_context_push_thread_default(g_rtsp_ctx);
	g_main_loop_run(g_rtsp_loop);
	g_main_context_pop_thread_default(g_rtsp_ctx);
	return NULL;
}

static void ensure_rtsp_main_loop_locked(void)
{
	if (!g_rtsp_ctx) {
		g_rtsp_ctx = g_main_context_new();
		g_rtsp_loop = g_main_loop_new(g_rtsp_ctx, FALSE);
		g_rtsp_thread = g_thread_new("hub-rtsp-srv", rtsp_loop_thread, NULL);
	}
}

static GstRTSPServer *get_or_create_rtsp_server(const char *service)
{
	const char *svc = (service && service[0]) ? service : "8554";
	g_mutex_lock(&g_rtsp_pool_mutex);
	ensure_rtsp_main_loop_locked();
	if (!g_rtsp_servers)
		g_rtsp_servers = g_ptr_array_new();

	for (guint i = 0; i < g_rtsp_servers->len; i++) {
		rtsp_server_entry_t *e = g_ptr_array_index(g_rtsp_servers, i);
		if (g_strcmp0(e->service, svc) == 0) {
			e->mount_count++;
			GstRTSPServer *srv = g_object_ref(e->server);
			g_mutex_unlock(&g_rtsp_pool_mutex);
			return srv;
		}
	}

	GstRTSPServer *srv = gst_rtsp_server_new();
	gst_rtsp_server_set_service(srv, svc);
	guint aid = gst_rtsp_server_attach(srv, g_rtsp_ctx);
	if (aid == 0) {
		blog(LOG_ERROR, "[obs-gstreamer-hub] Failed to bind RTSP server on port '%s'", svc);
		g_object_unref(srv);
		g_mutex_unlock(&g_rtsp_pool_mutex);
		return NULL;
	}

	rtsp_server_entry_t *e = g_new0(rtsp_server_entry_t, 1);
	e->service = g_strdup(svc);
	e->server = g_object_ref(srv);
	e->attach_id = aid;
	e->mount_count = 1;
	g_ptr_array_add(g_rtsp_servers, e);
	g_mutex_unlock(&g_rtsp_pool_mutex);

	blog(LOG_INFO, "[obs-gstreamer-hub] RTSP server listening on port '%s' (idle until client connects)", svc);
	return srv;
}

static void release_rtsp_server_mount(const char *service, const char *mount)
{
	const char *svc = (service && service[0]) ? service : "8554";
	g_mutex_lock(&g_rtsp_pool_mutex);
	if (!g_rtsp_servers) {
		g_mutex_unlock(&g_rtsp_pool_mutex);
		return;
	}
	for (guint i = 0; i < g_rtsp_servers->len; i++) {
		rtsp_server_entry_t *e = g_ptr_array_index(g_rtsp_servers, i);
		if (g_strcmp0(e->service, svc) == 0) {
			GstRTSPMountPoints *mounts = gst_rtsp_server_get_mount_points(e->server);
			if (mounts && mount && mount[0])
				gst_rtsp_mount_points_remove_factory(mounts, mount);
			if (mounts)
				g_object_unref(mounts);
			e->mount_count--;
			break;
		}
	}
	g_mutex_unlock(&g_rtsp_pool_mutex);
}

/* =========================================================================
 * Common Branch Struct & Lifetime-Typed Callback Accounting
 * ========================================================================= */

struct gst_hub_branch {
	gatomicrefcount        refcount;
	GMutex                 lock;
	GCond                  cb_drain_cond;
	hub_cb_acct_t          cb_acct;

	hub_branch_type_t      type;
	char                  *name;
	bool                   active;
	bool                   destroy_started;
	bool                   finalize_eos;
	bool                   reconnect_enabled;
	bool                   srt_on_client;
	bool                   is_h265;
	hub_pts_mode_t         pts_mode;
	hub_sub_audio_mode_t   audio_mode;
	hub_reconn_t           reconn;

	gst_master_pipeline_t *master_pipe;
	gst_hub_subscriber_t  *hub_sub;
	GstElement            *pipe;
	GstElement            *video_appsrc;
	GstElement            *audio_appsrc;
	GstElement            *sink_elem;
	GSource               *bus_source;
	GSource               *reconn_source;
	gulong                 sig_added_id;
	gulong                 sig_removed_id;
	int                    client_count;

	/* Branch config retained for reconnect */
	char                  *uri;
	char                  *host;
	char                  *service;
	char                  *mount;
	char                  *format;
	char                  *custom_pipe;
	char                  *protocols;
	int                    port;
	int                    latency_ms;
	bool                   decode_video;
	GstRTSPServer         *rtsp_server;
	GstRTSPMediaFactory   *rtsp_factory;
	GPtrArray             *rtsp_sessions; /* active gst_hub_subscriber_t* */
};

static gst_hub_branch_t *branch_ref(gst_hub_branch_t *b)
{
	if (b) g_atomic_ref_count_inc(&b->refcount);
	return b;
}

static void branch_unref(gpointer data)
{
	gst_hub_branch_t *b = (gst_hub_branch_t *)data;
	if (!b || !g_atomic_ref_count_dec(&b->refcount))
		return;
	if (b->rtsp_sessions)
		g_ptr_array_free(b->rtsp_sessions, TRUE);
	g_free(b->name);
	g_free(b->uri);
	g_free(b->host);
	g_free(b->service);
	g_free(b->mount);
	g_free(b->format);
	g_free(b->custom_pipe);
	g_free(b->protocols);
	g_cond_clear(&b->cb_drain_cond);
	g_mutex_clear(&b->lock);
	g_free(b);
}

static void branch_source_destroy(gpointer data)
{
	gst_hub_branch_t *b = (gst_hub_branch_t *)data;
	if (!b) return;
	g_mutex_lock(&b->lock);
	if (hub_cb_acct_destroy_source(&b->cb_acct))
		g_cond_broadcast(&b->cb_drain_cond);
	g_mutex_unlock(&b->lock);
	branch_unref(b);
}

static void branch_closure_notify(gpointer data, GClosure *closure)
{
	UNUSED_PARAMETER(closure);
	branch_source_destroy(data);
}

static void configure_branch_appsrc(GstElement *appsrc, const char *caps_str, guint64 max_buffers)
{
	g_object_set(appsrc,
		"is-live", TRUE,
		"format", GST_FORMAT_TIME,
		"do-timestamp", FALSE,
		"block", FALSE,
		"min-latency", (gint64)0,
		"max-bytes", (guint64)0,
		"max-time", (guint64)0,
		"max-buffers", max_buffers,
		NULL);
	gst_util_set_object_arg(G_OBJECT(appsrc), "leaky-type", "downstream");
	if (caps_str && caps_str[0]) {
		GstCaps *caps = gst_caps_from_string(caps_str);
		if (caps) {
			g_object_set(appsrc, "caps", caps, NULL);
			gst_caps_unref(caps);
		}
	}
}

static const char *branch_video_caps_str(const gst_hub_branch_t *b)
{
	return b->is_h265
		? "video/x-h265,stream-format=byte-stream,alignment=au"
		: "video/x-h264,stream-format=byte-stream,alignment=au";
}

static const char *branch_audio_caps_str(hub_sub_audio_mode_t m)
{
	if (m == HUB_SUB_AUDIO_OPUS)
		return "audio/x-opus";
	if (m == HUB_SUB_AUDIO_AAC)
		return "audio/mpeg,mpegversion=4,stream-format=raw";
	return NULL;
}

static void branch_schedule_reconnect(gst_hub_branch_t *b, const char *reason);
static bool branch_launch_push_pipeline(gst_hub_branch_t *b);

/* --- Bus Watch & Hub Error Callback --- */

static gboolean branch_bus_cb(GstBus *bus, GstMessage *msg, gpointer user_data)
{
	UNUSED_PARAMETER(bus);
	gst_hub_branch_t *b = (gst_hub_branch_t *)user_data;
	if (!b) return G_SOURCE_REMOVE;

	g_mutex_lock(&b->lock);
	if (!hub_cb_acct_enter_cb(&b->cb_acct)) {
		g_mutex_unlock(&b->lock);
		return G_SOURCE_REMOVE;
	}
	g_mutex_unlock(&b->lock);

	GstMessageType t = GST_MESSAGE_TYPE(msg);
	if (t == GST_MESSAGE_ERROR) {
		GError *err = NULL;
		gchar *dbg = NULL;
		gst_message_parse_error(msg, &err, &dbg);
		blog(LOG_ERROR, "[obs-gstreamer-hub] Branch '%s' ERROR: %s (debug: %s)",
			b->name ? b->name : "branch",
			err ? err->message : "unknown", dbg ? dbg : "none");
		if (b->reconnect_enabled)
			branch_schedule_reconnect(b, err ? err->message : "bus error");
		else {
			g_mutex_lock(&b->lock);
			b->active = false;
			g_mutex_unlock(&b->lock);
		}
		g_clear_error(&err);
		g_free(dbg);
	} else if (t == GST_MESSAGE_STATE_CHANGED) {
		g_mutex_lock(&b->lock);
		bool is_pipe = (b->pipe && GST_MESSAGE_SRC(msg) == GST_OBJECT(b->pipe));
		g_mutex_unlock(&b->lock);
		if (is_pipe) {
			GstState old_s, new_s, pend_s;
			gst_message_parse_state_changed(msg, &old_s, &new_s, &pend_s);
			if (new_s == GST_STATE_PLAYING) {
				g_mutex_lock(&b->lock);
				hub_reconn_on_streaming(&b->reconn, (uint64_t)g_get_monotonic_time() * 1000ULL);
				g_mutex_unlock(&b->lock);
			}
		}
	}

	g_mutex_lock(&b->lock);
	if (hub_cb_acct_leave_cb(&b->cb_acct))
		g_cond_broadcast(&b->cb_drain_cond);
	g_mutex_unlock(&b->lock);
	return G_SOURCE_CONTINUE;
}

static void branch_sub_error_cb(gst_hub_subscriber_t *sub, const char *error_msg, bool fatal_not_linked, gpointer user_data)
{
	UNUSED_PARAMETER(sub);
	UNUSED_PARAMETER(fatal_not_linked);
	gst_hub_branch_t *b = (gst_hub_branch_t *)user_data;
	if (!b) return;
	blog(LOG_WARNING, "[obs-gstreamer-hub] Branch '%s' isolated by hub: %s",
		b->name ? b->name : "branch", error_msg ? error_msg : "error");
	if (b->reconnect_enabled) {
		branch_schedule_reconnect(b, error_msg);
	} else {
		g_mutex_lock(&b->lock);
		b->active = false;
		g_mutex_unlock(&b->lock);
	}
}

static void branch_attach_bus_watch(gst_hub_branch_t *b, GstElement *pipe)
{
	GMainContext *ctx = gst_master_pipeline_get_main_context(b->master_pipe);
	GstBus *bus = gst_element_get_bus(pipe);
	if (!bus) return;
	GSource *bsrc = gst_bus_create_watch(bus);
	g_mutex_lock(&b->lock);
	hub_cb_acct_attach_source(&b->cb_acct);
	b->bus_source = bsrc;
	g_mutex_unlock(&b->lock);
	g_source_set_callback(bsrc, (GSourceFunc)branch_bus_cb, branch_ref(b), branch_source_destroy);
	g_source_attach(bsrc, ctx);
	gst_object_unref(bus);
}

/* --- Auto-Reconnect Backoff (RTMP & SRT Caller: idle encoder during backoff) --- */

static gboolean branch_reconnect_timer_cb(gpointer user_data)
{
	gst_hub_branch_t *b = (gst_hub_branch_t *)user_data;
	if (!b) return G_SOURCE_REMOVE;

	g_mutex_lock(&b->lock);
	if (!hub_cb_acct_enter_cb(&b->cb_acct) || b->destroy_started) {
		b->reconn_source = NULL;
		g_mutex_unlock(&b->lock);
		return G_SOURCE_REMOVE;
	}
	b->reconn_source = NULL;
	g_mutex_unlock(&b->lock);

	blog(LOG_INFO, "[obs-gstreamer-hub] Reconnecting branch '%s'...", b->name ? b->name : "branch");
	if (!branch_launch_push_pipeline(b))
		branch_schedule_reconnect(b, "reconnect attempt failed");

	g_mutex_lock(&b->lock);
	if (hub_cb_acct_leave_cb(&b->cb_acct))
		g_cond_broadcast(&b->cb_drain_cond);
	g_mutex_unlock(&b->lock);
	return G_SOURCE_REMOVE;
}

static void branch_schedule_reconnect(gst_hub_branch_t *b, const char *reason)
{
	if (!b) return;
	uint64_t now_ns = (uint64_t)g_get_monotonic_time() * 1000ULL;

	g_mutex_lock(&b->lock);
	if (b->destroy_started || !b->reconnect_enabled || b->reconn_source) {
		g_mutex_unlock(&b->lock);
		return;
	}
	uint32_t delay_ms = hub_reconn_on_disconnect(&b->reconn, now_ns);
	gst_hub_subscriber_t *sub = b->hub_sub;
	b->hub_sub = NULL;
	GstElement *pipe = b->pipe;
	b->pipe = NULL;
	GstElement *vsrc = b->video_appsrc;
	b->video_appsrc = NULL;
	GstElement *asrc = b->audio_appsrc;
	b->audio_appsrc = NULL;
	GstElement *sink = b->sink_elem;
	b->sink_elem = NULL;
	gulong aid = b->sig_added_id;
	b->sig_added_id = 0;
	gulong rid = b->sig_removed_id;
	b->sig_removed_id = 0;
	GSource *bsrc = b->bus_source;
	b->bus_source = NULL;
	g_mutex_unlock(&b->lock);

	blog(LOG_WARNING, "[obs-gstreamer-hub] Branch '%s' disconnected (%s); backing off %u ms (encoder idle if no other subs)",
		b->name ? b->name : "branch", reason ? reason : "error", delay_ms);

	if (bsrc) {
		g_source_destroy(bsrc);
		g_source_unref(bsrc);
	}
	if (sink) {
		if (aid) g_signal_handler_disconnect(sink, aid);
		if (rid) g_signal_handler_disconnect(sink, rid);
		gst_object_unref(sink);
	}
	/* Detach subscriber FIRST so master encoder pauses during backoff */
	if (sub && b->master_pipe)
		gst_master_pipeline_detach_subscriber(b->master_pipe, sub);
	else if (sub)
		gst_hub_subscriber_unref(sub);

	if (pipe && b->master_pipe)
		gst_master_pipeline_submit_teardown(b->master_pipe, b->name, pipe, vsrc, asrc, NULL, false);

	GMainContext *ctx = gst_master_pipeline_get_main_context(b->master_pipe);
	if (!ctx) return;

	g_mutex_lock(&b->lock);
	if (b->destroy_started) {
		g_mutex_unlock(&b->lock);
		return;
	}
	GSource *tsrc = g_timeout_source_new(delay_ms);
	hub_cb_acct_attach_source(&b->cb_acct);
	b->reconn_source = tsrc;
	g_mutex_unlock(&b->lock);
	g_source_set_callback(tsrc, branch_reconnect_timer_cb, branch_ref(b), branch_source_destroy);
	g_source_attach(tsrc, ctx);
}

/* --- ON_CLIENT Signal Handlers (TCP Server & SRT Listener) --- */

static void listener_handle_client_added(gst_hub_branch_t *b)
{
	if (!b) return;
	g_mutex_lock(&b->lock);
	if (!hub_cb_acct_enter_cb(&b->cb_acct)) {
		g_mutex_unlock(&b->lock);
		return;
	}
	int c = ++b->client_count;
	bool first = (c == 1);
	gst_hub_subscriber_t *sub = b->hub_sub ? gst_hub_subscriber_ref(b->hub_sub) : NULL;
	g_mutex_unlock(&b->lock);

	blog(LOG_INFO, "[obs-gstreamer-hub] Listener branch '%s' client connected (clients=%d)",
		b->name ? b->name : "branch", c);
	if (sub) {
		if (first)
			gst_master_pipeline_set_subscriber_active(b->master_pipe, sub, true);
		else
			gst_master_pipeline_request_keyframe(b->master_pipe);
		gst_hub_subscriber_unref(sub);
	}

	g_mutex_lock(&b->lock);
	if (hub_cb_acct_leave_cb(&b->cb_acct))
		g_cond_broadcast(&b->cb_drain_cond);
	g_mutex_unlock(&b->lock);
}

static void listener_handle_client_removed(gst_hub_branch_t *b)
{
	if (!b) return;
	g_mutex_lock(&b->lock);
	if (!hub_cb_acct_enter_cb(&b->cb_acct)) {
		g_mutex_unlock(&b->lock);
		return;
	}
	if (b->client_count > 0)
		b->client_count--;
	int c = b->client_count;
	gst_hub_subscriber_t *sub = b->hub_sub ? gst_hub_subscriber_ref(b->hub_sub) : NULL;
	g_mutex_unlock(&b->lock);

	blog(LOG_INFO, "[obs-gstreamer-hub] Listener branch '%s' client disconnected (clients=%d)",
		b->name ? b->name : "branch", c);
	if (c == 0 && sub)
		gst_master_pipeline_set_subscriber_active(b->master_pipe, sub, false);
	if (sub)
		gst_hub_subscriber_unref(sub);

	g_mutex_lock(&b->lock);
	if (hub_cb_acct_leave_cb(&b->cb_acct))
		g_cond_broadcast(&b->cb_drain_cond);
	g_mutex_unlock(&b->lock);
}

static void on_tcp_client_added(GstElement *elem, GObject *obj, gpointer user_data)
{
	UNUSED_PARAMETER(elem);
	UNUSED_PARAMETER(obj);
	listener_handle_client_added((gst_hub_branch_t *)user_data);
}

static void on_tcp_client_removed(GstElement *elem, GObject *obj, gint status, gpointer user_data)
{
	UNUSED_PARAMETER(elem);
	UNUSED_PARAMETER(obj);
	UNUSED_PARAMETER(status);
	listener_handle_client_removed((gst_hub_branch_t *)user_data);
}

static void on_srt_caller_added(GstElement *elem, gint id, GObject *addr, gpointer user_data)
{
	UNUSED_PARAMETER(elem);
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(addr);
	listener_handle_client_added((gst_hub_branch_t *)user_data);
}

static void on_srt_caller_removed(GstElement *elem, gint id, GObject *addr, gpointer user_data)
{
	UNUSED_PARAMETER(elem);
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(addr);
	listener_handle_client_removed((gst_hub_branch_t *)user_data);
}

/* --- Independent Pipeline Builder for Push / Listener / File / Custom --- */

static bool branch_launch_push_pipeline(gst_hub_branch_t *b)
{
	if (!b || !b->master_pipe) return false;

	const char *vparse = b->is_h265 ? "h265parse config-interval=-1" : "h264parse config-interval=-1";
	gchar *desc = NULL;
	bool need_audio = (b->audio_mode != HUB_SUB_AUDIO_NONE);

	switch (b->type) {
	case HUB_BRANCH_TYPE_TCP: {
		const char *fmt = (b->format && b->format[0]) ? b->format : "mpegts";
		const char *host = (b->host && b->host[0]) ? b->host : "0.0.0.0";
		int port = (b->service && b->service[0]) ? atoi(b->service) : 5000;
		if (g_ascii_strcasecmp(fmt, "gdp") == 0) {
			if (need_audio)
				desc = g_strdup_printf(
					"appsrc name=vsrc ! %s ! mux. "
					"appsrc name=asrc ! aacparse ! mux. "
					"mpegtsmux name=mux alignment=7 ! gdppay ! tcpserversink name=sink host=%s port=%d sync=false recover-policy=keyframe sync-method=latest-keyframe",
					vparse, host, port);
			else
				desc = g_strdup_printf(
					"appsrc name=vsrc ! %s ! gdppay ! tcpserversink name=sink host=%s port=%d sync=false recover-policy=keyframe sync-method=latest-keyframe",
					vparse, host, port);
		} else if (g_ascii_strcasecmp(fmt, "raw") == 0) {
			need_audio = false;
			desc = g_strdup_printf(
				"appsrc name=vsrc ! %s ! tcpserversink name=sink host=%s port=%d sync=false recover-policy=keyframe sync-method=latest-keyframe",
				vparse, host, port);
		} else {
			if (need_audio)
				desc = g_strdup_printf(
					"appsrc name=vsrc ! %s ! mux. "
					"appsrc name=asrc ! aacparse ! mux. "
					"mpegtsmux name=mux alignment=7 ! tcpserversink name=sink host=%s port=%d sync=false recover-policy=keyframe sync-method=latest-keyframe",
					vparse, host, port);
			else
				desc = g_strdup_printf(
					"appsrc name=vsrc ! %s ! mpegtsmux alignment=7 ! tcpserversink name=sink host=%s port=%d sync=false recover-policy=keyframe sync-method=latest-keyframe",
					vparse, host, port);
		}
		break;
	}
	case HUB_BRANCH_TYPE_RTMP:
		/* H.264 ONLY (already validated in gst_rtmp_branch_start) */
		if (need_audio)
			desc = g_strdup_printf(
				"appsrc name=vsrc ! h264parse config-interval=-1 ! video/x-h264,stream-format=avc,alignment=au ! mux. "
				"appsrc name=asrc ! aacparse ! audio/mpeg,mpegversion=4,stream-format=raw ! mux. "
				"flvmux name=mux streamable=true ! rtmpsink name=sink location=\"%s\" sync=false",
				b->uri ? b->uri : "");
		else
			desc = g_strdup_printf(
				"appsrc name=vsrc ! h264parse config-interval=-1 ! video/x-h264,stream-format=avc,alignment=au ! "
				"flvmux name=mux streamable=true ! rtmpsink name=sink location=\"%s\" sync=false",
				b->uri ? b->uri : "");
		break;
	case HUB_BRANCH_TYPE_SRT_LISTENER:
		if (need_audio)
			desc = g_strdup_printf(
				"appsrc name=vsrc ! %s ! mux. "
				"appsrc name=asrc ! aacparse ! mux. "
				"mpegtsmux name=mux alignment=7 ! srtsink name=sink uri=\"%s\" mode=listener latency=%d wait-for-connection=false sync=false",
				vparse, b->uri ? b->uri : "srt://:9000", b->latency_ms > 0 ? b->latency_ms : 120);
		else
			desc = g_strdup_printf(
				"appsrc name=vsrc ! %s ! mpegtsmux alignment=7 ! srtsink name=sink uri=\"%s\" mode=listener latency=%d wait-for-connection=false sync=false",
				vparse, b->uri ? b->uri : "srt://:9000", b->latency_ms > 0 ? b->latency_ms : 120);
		break;
	case HUB_BRANCH_TYPE_SRT_CALLER:
		if (need_audio)
			desc = g_strdup_printf(
				"appsrc name=vsrc ! %s ! mux. "
				"appsrc name=asrc ! aacparse ! mux. "
				"mpegtsmux name=mux alignment=7 ! srtsink name=sink uri=\"%s\" mode=caller latency=%d sync=false",
				vparse, b->uri ? b->uri : "", b->latency_ms > 0 ? b->latency_ms : 120);
		else
			desc = g_strdup_printf(
				"appsrc name=vsrc ! %s ! mpegtsmux alignment=7 ! srtsink name=sink uri=\"%s\" mode=caller latency=%d sync=false",
				vparse, b->uri ? b->uri : "", b->latency_ms > 0 ? b->latency_ms : 120);
		break;
	case HUB_BRANCH_TYPE_UDP_TS:
		if (need_audio)
			desc = g_strdup_printf(
				"appsrc name=vsrc ! %s ! mux. "
				"appsrc name=asrc ! aacparse ! mux. "
				"mpegtsmux name=mux alignment=7 ! udpsink name=sink host=%s port=%d sync=false auto-multicast=true",
				vparse, b->host ? b->host : "127.0.0.1", b->port > 0 ? b->port : 5004);
		else
			desc = g_strdup_printf(
				"appsrc name=vsrc ! %s ! mpegtsmux alignment=7 ! udpsink name=sink host=%s port=%d sync=false auto-multicast=true",
				vparse, b->host ? b->host : "127.0.0.1", b->port > 0 ? b->port : 5004);
		break;
	case HUB_BRANCH_TYPE_RECORD_MKV:
		if (need_audio)
			desc = g_strdup_printf(
				"appsrc name=vsrc ! %s ! mux. "
				"appsrc name=asrc ! %s ! mux. "
				"matroskamux name=mux ! filesink name=sink location=\"%s\"",
				vparse,
				(b->audio_mode == HUB_SUB_AUDIO_OPUS) ? "opusparse" : "aacparse",
				b->uri ? b->uri : "");
		else
			desc = g_strdup_printf(
				"appsrc name=vsrc ! %s ! matroskamux ! filesink name=sink location=\"%s\"",
				vparse, b->uri ? b->uri : "");
		break;
	case HUB_BRANCH_TYPE_CUSTOM:
		need_audio = false; /* video-only contract */
		if (b->decode_video)
			desc = g_strdup_printf(
				"appsrc name=vsrc ! %s ! decodebin ! videoconvert ! %s",
				vparse, b->custom_pipe ? b->custom_pipe : "fakesink sync=false");
		else
			desc = g_strdup_printf(
				"appsrc name=vsrc ! %s ! %s",
				vparse, b->custom_pipe ? b->custom_pipe : "fakesink sync=false");
		break;
	default:
		return false;
	}

	GError *err = NULL;
	GstElement *pipe = gstreamer_parse_launch_checked(desc, &err);
	g_free(desc);
	if (err || !pipe) {
		blog(LOG_ERROR, "[obs-gstreamer-hub] Failed to parse branch '%s': %s",
			b->name ? b->name : "branch", err ? err->message : "parse error");
		g_clear_error(&err);
		if (pipe) gst_object_unref(pipe);
		return false;
	}

	GstElement *vsrc = gst_bin_get_by_name(GST_BIN(pipe), "vsrc");
	GstElement *asrc = need_audio ? gst_bin_get_by_name(GST_BIN(pipe), "asrc") : NULL;
	GstElement *sink = gst_bin_get_by_name(GST_BIN(pipe), "sink");
	if (!vsrc) {
		if (asrc) gst_object_unref(asrc);
		if (sink) gst_object_unref(sink);
		gst_object_unref(pipe);
		return false;
	}

	configure_branch_appsrc(vsrc, branch_video_caps_str(b), 4);
	if (asrc)
		configure_branch_appsrc(asrc, branch_audio_caps_str(b->audio_mode), 8);

	GstClock *clk = gst_master_pipeline_ref_clock(b->master_pipe);
	if (clk) {
		gst_pipeline_use_clock(GST_PIPELINE(pipe), clk);
		gst_object_unref(clk);
	}

	/* Probe ON_CLIENT signals for TCP Server and SRT Listener */
	bool start_active = true;
	gulong added_id = 0, removed_id = 0;
	if (b->type == HUB_BRANCH_TYPE_TCP && sink) {
		start_active = false;
		g_mutex_lock(&b->lock);
		hub_cb_acct_attach_source(&b->cb_acct);
		added_id = g_signal_connect_data(sink, "client-added",
			G_CALLBACK(on_tcp_client_added), branch_ref(b), branch_closure_notify, 0);
		hub_cb_acct_attach_source(&b->cb_acct);
		removed_id = g_signal_connect_data(sink, "client-removed",
			G_CALLBACK(on_tcp_client_removed), branch_ref(b), branch_closure_notify, 0);
		g_mutex_unlock(&b->lock);
	} else if (b->type == HUB_BRANCH_TYPE_SRT_LISTENER && sink) {
		GType stype = G_OBJECT_TYPE(sink);
		if (g_signal_lookup("caller-added", stype) && g_signal_lookup("caller-removed", stype)) {
			b->srt_on_client = true;
			start_active = false;
			g_mutex_lock(&b->lock);
			hub_cb_acct_attach_source(&b->cb_acct);
			added_id = g_signal_connect_data(sink, "caller-added",
				G_CALLBACK(on_srt_caller_added), branch_ref(b), branch_closure_notify, 0);
			hub_cb_acct_attach_source(&b->cb_acct);
			removed_id = g_signal_connect_data(sink, "caller-removed",
				G_CALLBACK(on_srt_caller_removed), branch_ref(b), branch_closure_notify, 0);
			g_mutex_unlock(&b->lock);
		} else {
			b->srt_on_client = false;
			start_active = true;
			blog(LOG_WARNING, "[obs-gstreamer-hub] srtsink lacks caller-added/caller-removed signals; SRT Listener '%s' running ALWAYS_ON",
				b->name ? b->name : "srt-listener");
		}
	}

	g_mutex_lock(&b->lock);
	b->pipe = pipe;
	b->video_appsrc = vsrc;
	b->audio_appsrc = asrc;
	b->sink_elem = sink;
	b->sig_added_id = added_id;
	b->sig_removed_id = removed_id;
	hub_reconn_on_connecting(&b->reconn);
	g_mutex_unlock(&b->lock);

	branch_attach_bus_watch(b, pipe);

	if (gst_element_set_state(pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
		blog(LOG_ERROR, "[obs-gstreamer-hub] Failed to set PLAYING on branch '%s'", b->name ? b->name : "branch");
		return false;
	}

	gst_hub_subscriber_t *sub = gst_master_pipeline_attach_subscriber(
		b->master_pipe,
		b->name,
		vsrc,
		asrc,
		b->pts_mode,
		need_audio ? b->audio_mode : HUB_SUB_AUDIO_NONE,
		start_active,
		branch_sub_error_cb,
		branch_ref(b),
		branch_unref);
	if (!sub)
		return false;

	g_mutex_lock(&b->lock);
	b->hub_sub = sub;
	b->active = true;
	g_mutex_unlock(&b->lock);
	return true;
}

static gst_hub_branch_t *create_branch_base(gst_master_pipeline_t *pipeline,
                                            hub_branch_type_t type,
                                            const char *name,
                                            hub_pts_mode_t pts_mode,
                                            hub_sub_audio_mode_t audio_mode,
                                            bool finalize_eos,
                                            bool reconnect_enabled)
{
	gst_hub_branch_t *b = g_new0(gst_hub_branch_t, 1);
	g_atomic_ref_count_init(&b->refcount);
	g_mutex_init(&b->lock);
	g_cond_init(&b->cb_drain_cond);
	hub_cb_acct_init(&b->cb_acct);
	hub_reconn_init(&b->reconn);
	b->type = type;
	b->name = g_strdup((name && name[0]) ? name : "branch");
	b->pts_mode = pts_mode;
	b->audio_mode = audio_mode;
	b->finalize_eos = finalize_eos;
	b->reconnect_enabled = reconnect_enabled;
	b->is_h265 = gst_master_pipeline_is_h265(pipeline);
	b->master_pipe = gst_master_pipeline_ref(pipeline);
	return b;
}

/* =========================================================================
 * RTSP Server Session Callbacks (fresh GstRTSPMedia per client, REBASE_ZERO)
 * ========================================================================= */

typedef struct {
	gst_hub_branch_t     *branch;
	gst_hub_subscriber_t *sub;
} rtsp_session_ctx_t;

static void rtsp_session_unprepared(GstRTSPMedia *media, gpointer user_data)
{
	UNUSED_PARAMETER(media);
	rtsp_session_ctx_t *sctx = (rtsp_session_ctx_t *)user_data;
	if (!sctx) return;
	gst_hub_branch_t *b = sctx->branch;
	gst_hub_subscriber_t *sub = sctx->sub;
	sctx->sub = NULL;

	if (b) {
		bool owned_by_session = false;
		gst_master_pipeline_t *mp = NULL;
		g_mutex_lock(&b->lock);
		if (b->rtsp_sessions && sub)
			owned_by_session = (g_ptr_array_remove(b->rtsp_sessions, sub) == TRUE);
		if (b->master_pipe)
			mp = gst_master_pipeline_ref(b->master_pipe);
		if (b->client_count > 0)
			b->client_count--;
		g_mutex_unlock(&b->lock);
		if (owned_by_session && sub) {
			if (mp)
				gst_master_pipeline_detach_subscriber(mp, sub);
			else
				gst_hub_subscriber_unref(sub);
		}
		if (mp)
			gst_master_pipeline_unref(mp);
		if (sub)
			gst_hub_subscriber_unref(sub); /* drop sctx extra ref */
		branch_unref(b);
	} else if (sub) {
		gst_hub_subscriber_unref(sub);
	}
	g_free(sctx);
}

static void rtsp_media_configure(GstRTSPMediaFactory *factory, GstRTSPMedia *media, gpointer user_data)
{
	UNUSED_PARAMETER(factory);
	gst_hub_branch_t *b = (gst_hub_branch_t *)user_data;
	if (!b || !media) return;

	gst_master_pipeline_t *mp = NULL;
	hub_sub_audio_mode_t audio_mode = HUB_SUB_AUDIO_NONE;
	g_mutex_lock(&b->lock);
	if (b->destroy_started || !b->master_pipe) {
		g_mutex_unlock(&b->lock);
		return;
	}
	mp = gst_master_pipeline_ref(b->master_pipe);
	audio_mode = b->audio_mode;
	g_mutex_unlock(&b->lock);

	GstElement *elem = gst_rtsp_media_get_element(media);
	if (!elem) {
		gst_master_pipeline_unref(mp);
		return;
	}
	GstElement *vsrc = gst_bin_get_by_name(GST_BIN(elem), "rtsp_vsrc");
	GstElement *asrc = (audio_mode != HUB_SUB_AUDIO_NONE)
		? gst_bin_get_by_name(GST_BIN(elem), "rtsp_asrc") : NULL;
	gst_object_unref(elem);

	if (!vsrc) {
		if (asrc) gst_object_unref(asrc);
		gst_master_pipeline_unref(mp);
		return;
	}

	configure_branch_appsrc(vsrc, branch_video_caps_str(b), 4);
	if (asrc)
		configure_branch_appsrc(asrc, branch_audio_caps_str(audio_mode), 8);

	gst_hub_subscriber_t *sub = gst_master_pipeline_attach_subscriber(
		mp,
		b->name,
		vsrc,
		asrc,
		HUB_PTS_REBASE_ZERO, /* Fresh GstRTSPMedia pipeline per client! */
		asrc ? audio_mode : HUB_SUB_AUDIO_NONE,
		true,
		NULL, NULL, NULL);

	gst_object_unref(vsrc);
	if (asrc) gst_object_unref(asrc);
	if (!sub) {
		gst_master_pipeline_unref(mp);
		return;
	}

	g_mutex_lock(&b->lock);
	if (b->destroy_started) {
		g_mutex_unlock(&b->lock);
		gst_master_pipeline_detach_subscriber(mp, sub);
		gst_master_pipeline_unref(mp);
		return;
	}
	b->client_count++;
	if (!b->rtsp_sessions)
		b->rtsp_sessions = g_ptr_array_new();
	g_ptr_array_add(b->rtsp_sessions, sub); /* list owns caller-detach ref */
	g_mutex_unlock(&b->lock);

	gst_master_pipeline_unref(mp);

	rtsp_session_ctx_t *sctx = g_new0(rtsp_session_ctx_t, 1);
	sctx->branch = branch_ref(b);
	sctx->sub = gst_hub_subscriber_ref(sub); /* sctx owns extra ref */
	g_signal_connect(media, "unprepared", G_CALLBACK(rtsp_session_unprepared), sctx);
}

/* =========================================================================
 * Public Branch Start APIs (All 8 Types)
 * ========================================================================= */

gst_hub_branch_t *gst_rtsp_branch_start_ex(gst_master_pipeline_t *pipeline,
                                           const char *name,
                                           const char *service,
                                           const char *mount,
                                           const char *encoder_type,
                                           const char *rtsp_pipeline,
                                           const char *protocols,
                                           hub_sub_audio_mode_t audio_mode)
{
	UNUSED_PARAMETER(encoder_type);
	if (!pipeline) return NULL;

	const char *svc = (service && service[0]) ? service : "8554";
	const char *mnt = (mount && mount[0]) ? mount : "/live";
	GstRTSPServer *srv = get_or_create_rtsp_server(svc);
	if (!srv) return NULL;

	gst_hub_branch_t *b = create_branch_base(pipeline, HUB_BRANCH_TYPE_RTSP, name,
		HUB_PTS_REBASE_ZERO, audio_mode, false, false);
	b->service = g_strdup(svc);
	b->mount = g_strdup(mnt);
	b->protocols = g_strdup(protocols ? protocols : "all");
	b->rtsp_server = srv;

	const char *default_vpay = b->is_h265
		? "h265parse config-interval=-1 ! rtph265pay name=pay0 pt=96 config-interval=1"
		: "h264parse config-interval=-1 ! rtph264pay name=pay0 pt=96 config-interval=1";
	const char *vpay = default_vpay;
	if (rtsp_pipeline && rtsp_pipeline[0] && strstr(rtsp_pipeline, "pay0") != NULL &&
	    (!b->is_h265 || strstr(rtsp_pipeline, "265") != NULL)) {
		vpay = rtsp_pipeline;
	}
	gchar *launch = NULL;
	if (audio_mode == HUB_SUB_AUDIO_OPUS &&
	    gst_master_pipeline_element_available("rtpopuspay") &&
	    gst_master_pipeline_element_available("opusenc")) {
		launch = g_strdup_printf(
			"( appsrc name=rtsp_vsrc ! %s  appsrc name=rtsp_asrc ! rtpopuspay name=pay1 pt=97 )", vpay);
	} else if (audio_mode == HUB_SUB_AUDIO_AAC &&
	           gst_master_pipeline_element_available("rtpmp4gpay") &&
	           gst_master_pipeline_element_available("aacparse") &&
	           gst_master_pipeline_select_aac_encoder() != NULL) {
		launch = g_strdup_printf(
			"( appsrc name=rtsp_vsrc ! %s  appsrc name=rtsp_asrc ! aacparse ! rtpmp4gpay name=pay1 pt=97 )", vpay);
	} else {
		if (audio_mode != HUB_SUB_AUDIO_NONE) {
			blog(LOG_WARNING, "[obs-gstreamer-hub] RTSP branch '%s' requested audio mode %d, but required encoder/parser/payloader is unavailable; falling back to video-only",
				b->name, (int)audio_mode);
		}
		b->audio_mode = HUB_SUB_AUDIO_NONE;
		launch = g_strdup_printf("( appsrc name=rtsp_vsrc ! %s )", vpay);
	}

	GstRTSPMediaFactory *fac = gst_rtsp_media_factory_new();
	gst_rtsp_media_factory_set_launch(fac, launch);
	g_free(launch);
	gst_rtsp_media_factory_set_shared(fac, FALSE); /* independent session pipeline -> REBASE_ZERO legal */
	gst_rtsp_media_factory_set_eos_shutdown(fac, FALSE);

	if (protocols && g_ascii_strcasecmp(protocols, "tcp") == 0)
		gst_rtsp_media_factory_set_protocols(fac, GST_RTSP_LOWER_TRANS_TCP);
	else if (protocols && g_ascii_strcasecmp(protocols, "udp") == 0)
		gst_rtsp_media_factory_set_protocols(fac, GST_RTSP_LOWER_TRANS_UDP | GST_RTSP_LOWER_TRANS_UDP_MCAST);

	g_signal_connect_data(fac, "media-configure",
		G_CALLBACK(rtsp_media_configure), branch_ref(b), branch_closure_notify, 0);

	GstRTSPMountPoints *mounts = gst_rtsp_server_get_mount_points(srv);
	gst_rtsp_mount_points_add_factory(mounts, mnt, g_object_ref(fac));
	g_object_unref(mounts);

	b->rtsp_factory = fac;
	b->active = true;
	blog(LOG_INFO, "[obs-gstreamer-hub] RTSP branch '%s' mounted at rtsp://0.0.0.0:%s%s (ON_CLIENT, REBASE_ZERO, audio=%d)",
		b->name, svc, mnt, (int)b->audio_mode);
	return b;
}

gst_hub_branch_t *gst_tcp_branch_start(gst_master_pipeline_t *pipeline,
                                       const char *name,
                                       const char *host,
                                       const char *service,
                                       const char *encoder_type,
                                       const char *format)
{
	UNUSED_PARAMETER(encoder_type);
	if (!pipeline) return NULL;
	const char *fmt = (format && format[0]) ? format : "mpegts";
	hub_sub_audio_mode_t amode = (g_ascii_strcasecmp(fmt, "raw") == 0)
		? HUB_SUB_AUDIO_NONE : HUB_SUB_AUDIO_AAC;
	gst_hub_branch_t *b = create_branch_base(pipeline, HUB_BRANCH_TYPE_TCP, name,
		HUB_PTS_REBASE_BRANCH_RT, amode, false, false);
	b->host = g_strdup((host && host[0]) ? host : "0.0.0.0");
	b->service = g_strdup((service && service[0]) ? service : "5000");
	b->format = g_strdup(fmt);
	if (!branch_launch_push_pipeline(b)) {
		gst_render_hub_stop_branch(b);
		return NULL;
	}
	return b;
}

gst_hub_branch_t *gst_custom_branch_start_ex(gst_master_pipeline_t *pipeline,
                                             const char *name,
                                             const char *encoder_type,
                                             const char *custom_pipeline,
                                             bool decode_video)
{
	UNUSED_PARAMETER(encoder_type);
	if (!pipeline || !custom_pipeline || !custom_pipeline[0]) return NULL;
	gst_hub_branch_t *b = create_branch_base(pipeline, HUB_BRANCH_TYPE_CUSTOM, name,
		HUB_PTS_REBASE_ZERO, HUB_SUB_AUDIO_NONE, false, false);
	b->custom_pipe = g_strdup(custom_pipeline);
	b->decode_video = decode_video;
	if (!branch_launch_push_pipeline(b)) {
		gst_render_hub_stop_branch(b);
		return NULL;
	}
	return b;
}

gst_hub_branch_t *gst_rtmp_branch_start(gst_master_pipeline_t *pipeline,
                                        const char *name,
                                        const char *url,
                                        bool enable_audio)
{
	if (!pipeline || !url || !url[0]) return NULL;
	/* v4.4 Matrix: RTMP strictly rejects H.265 */
	if (gst_master_pipeline_is_h265(pipeline)) {
		blog(LOG_ERROR, "[obs-gstreamer-hub] RTMP Push '%s' rejected: H.265 is unsupported over FLV/RTMP (switch master codec to H.264)",
			name ? name : "RTMP");
		return NULL;
	}
	if (!gst_master_pipeline_element_available("flvmux") || !gst_master_pipeline_element_available("rtmpsink")) {
		blog(LOG_ERROR, "[obs-gstreamer-hub] RTMP Push '%s' failed: missing flvmux or rtmpsink plugin", name ? name : "RTMP");
		return NULL;
	}
	gst_hub_branch_t *b = create_branch_base(pipeline, HUB_BRANCH_TYPE_RTMP, name,
		HUB_PTS_REBASE_ZERO, enable_audio ? HUB_SUB_AUDIO_AAC : HUB_SUB_AUDIO_NONE, false, true);
	b->uri = g_strdup(url);
	if (!branch_launch_push_pipeline(b))
		branch_schedule_reconnect(b, "initial connect failed");
	return b;
}

gst_hub_branch_t *gst_srt_listener_branch_start(gst_master_pipeline_t *pipeline,
                                                const char *name,
                                                const char *uri,
                                                int latency_ms,
                                                bool enable_audio)
{
	if (!pipeline) return NULL;
	if (!gst_master_pipeline_element_available("srtsink") || !gst_master_pipeline_element_available("mpegtsmux")) {
		blog(LOG_ERROR, "[obs-gstreamer-hub] SRT Listener '%s' failed: missing srtsink or mpegtsmux plugin",
			name ? name : "SRT-Listener");
		return NULL;
	}
	gst_hub_branch_t *b = create_branch_base(pipeline, HUB_BRANCH_TYPE_SRT_LISTENER, name,
		HUB_PTS_REBASE_BRANCH_RT, enable_audio ? HUB_SUB_AUDIO_AAC : HUB_SUB_AUDIO_NONE, false, false);
	b->uri = g_strdup((uri && uri[0]) ? uri : "srt://:9000");
	b->latency_ms = latency_ms > 0 ? latency_ms : 120;
	if (!branch_launch_push_pipeline(b)) {
		gst_render_hub_stop_branch(b);
		return NULL;
	}
	return b;
}

gst_hub_branch_t *gst_srt_caller_branch_start(gst_master_pipeline_t *pipeline,
                                              const char *name,
                                              const char *uri,
                                              int latency_ms,
                                              bool enable_audio)
{
	if (!pipeline || !uri || !uri[0]) return NULL;
	if (!gst_master_pipeline_element_available("srtsink") || !gst_master_pipeline_element_available("mpegtsmux")) {
		blog(LOG_ERROR, "[obs-gstreamer-hub] SRT Caller '%s' failed: missing srtsink or mpegtsmux plugin",
			name ? name : "SRT-Caller");
		return NULL;
	}
	gst_hub_branch_t *b = create_branch_base(pipeline, HUB_BRANCH_TYPE_SRT_CALLER, name,
		HUB_PTS_REBASE_ZERO, enable_audio ? HUB_SUB_AUDIO_AAC : HUB_SUB_AUDIO_NONE, false, true);
	b->uri = g_strdup(uri);
	b->latency_ms = latency_ms > 0 ? latency_ms : 120;
	if (!branch_launch_push_pipeline(b))
		branch_schedule_reconnect(b, "initial connect failed");
	return b;
}

gst_hub_branch_t *gst_udp_ts_branch_start(gst_master_pipeline_t *pipeline,
                                          const char *name,
                                          const char *host,
                                          int port,
                                          bool enable_audio)
{
	if (!pipeline) return NULL;
	if (!gst_master_pipeline_element_available("udpsink") || !gst_master_pipeline_element_available("mpegtsmux")) {
		blog(LOG_ERROR, "[obs-gstreamer-hub] UDP TS '%s' failed: missing udpsink or mpegtsmux plugin",
			name ? name : "UDP-TS");
		return NULL;
	}
	gst_hub_branch_t *b = create_branch_base(pipeline, HUB_BRANCH_TYPE_UDP_TS, name,
		HUB_PTS_REBASE_ZERO, enable_audio ? HUB_SUB_AUDIO_AAC : HUB_SUB_AUDIO_NONE, false, false);
	b->host = g_strdup((host && host[0]) ? host : "127.0.0.1");
	b->port = port > 0 ? port : 5004;
	if (!branch_launch_push_pipeline(b)) {
		gst_render_hub_stop_branch(b);
		return NULL;
	}
	return b;
}

gst_hub_branch_t *gst_record_mkv_branch_start(gst_master_pipeline_t *pipeline,
                                              const char *name,
                                              const char *file_path,
                                              hub_sub_audio_mode_t audio_mode)
{
	if (!pipeline || !file_path || !file_path[0]) return NULL;
	if (!gst_master_pipeline_element_available("matroskamux") || !gst_master_pipeline_element_available("filesink")) {
		blog(LOG_ERROR, "[obs-gstreamer-hub] MKV Record '%s' failed: missing matroskamux or filesink plugin",
			name ? name : "Record-MKV");
		return NULL;
	}
	gst_hub_branch_t *b = create_branch_base(pipeline, HUB_BRANCH_TYPE_RECORD_MKV, name,
		HUB_PTS_REBASE_ZERO, audio_mode, true /* single-owner EOS finalize */, false);
	b->uri = g_strdup(file_path);
	if (!branch_launch_push_pipeline(b)) {
		gst_render_hub_stop_branch(b);
		return NULL;
	}
	return b;
}

/* =========================================================================
 * Stop, Status, Telemetry & Legacy Entrypoints
 * ========================================================================= */

void gst_render_hub_stop_branch(gst_hub_branch_t *b)
{
	if (!b) return;

	g_mutex_lock(&b->lock);
	if (b->destroy_started) {
		g_mutex_unlock(&b->lock);
		return;
	}
	b->destroy_started = true;
	b->active = false;
	hub_cb_acct_begin_close(&b->cb_acct);
	hub_reconn_on_stop(&b->reconn);

	GSource *rsrc = b->reconn_source;
	b->reconn_source = NULL;
	GSource *bsrc = b->bus_source;
	b->bus_source = NULL;
	GstElement *sink = b->sink_elem;
	b->sink_elem = NULL;
	gulong aid = b->sig_added_id;
	b->sig_added_id = 0;
	gulong rid = b->sig_removed_id;
	b->sig_removed_id = 0;
	gst_hub_subscriber_t *sub = b->hub_sub;
	b->hub_sub = NULL;
	GstElement *pipe = b->pipe;
	b->pipe = NULL;
	GstElement *vsrc = b->video_appsrc;
	b->video_appsrc = NULL;
	GstElement *asrc = b->audio_appsrc;
	b->audio_appsrc = NULL;
	bool is_rtsp = (b->type == HUB_BRANCH_TYPE_RTSP);
	bool finalize_eos = b->finalize_eos;
	GPtrArray *rsess = b->rtsp_sessions;
	b->rtsp_sessions = NULL;
	gst_master_pipeline_t *mp = b->master_pipe;
	b->master_pipe = NULL;
	g_mutex_unlock(&b->lock);

	if (rsrc) { g_source_destroy(rsrc); g_source_unref(rsrc); }
	if (bsrc) { g_source_destroy(bsrc); g_source_unref(bsrc); }
	if (sink) {
		if (aid) g_signal_handler_disconnect(sink, aid);
		if (rid) g_signal_handler_disconnect(sink, rid);
		gst_object_unref(sink);
	}

	if (is_rtsp) {
		release_rtsp_server_mount(b->service, b->mount);
		if (rsess) {
			for (guint i = 0; i < rsess->len; i++) {
				gst_hub_subscriber_t *s = g_ptr_array_index(rsess, i);
				if (s && mp)
					gst_master_pipeline_detach_subscriber(mp, s);
				else if (s)
					gst_hub_subscriber_unref(s);
			}
			g_ptr_array_free(rsess, TRUE);
		}
		if (b->rtsp_factory) { g_object_unref(b->rtsp_factory); b->rtsp_factory = NULL; }
		if (b->rtsp_server) { g_object_unref(b->rtsp_server); b->rtsp_server = NULL; }
	}

	/* Step 2: Drain callbacks */
	g_mutex_lock(&b->lock);
	gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
	while (!hub_cb_acct_is_drained(&b->cb_acct) && g_get_monotonic_time() < deadline)
		g_cond_wait_until(&b->cb_drain_cond, &b->lock, deadline);
	g_mutex_unlock(&b->lock);

	if (sub && mp)
		gst_master_pipeline_detach_subscriber(mp, sub);
	else if (sub)
		gst_hub_subscriber_unref(sub);

	if (pipe && mp)
		gst_master_pipeline_submit_teardown(mp, b->name, pipe, vsrc, asrc, NULL, finalize_eos);
	else {
		if (pipe) {
			gst_element_set_state(pipe, GST_STATE_NULL);
			gst_object_unref(pipe);
		}
		if (vsrc) gst_object_unref(vsrc);
		if (asrc) gst_object_unref(asrc);
	}

	if (mp)
		gst_master_pipeline_unref(mp);
	branch_unref(b);
}

bool gst_render_hub_is_branch_active(const gst_hub_branch_t *branch)
{
	if (!branch) return false;
	gst_hub_branch_t *m = (gst_hub_branch_t *)branch;
	g_mutex_lock(&m->lock);
	bool a = m->active && !m->destroy_started;
	g_mutex_unlock(&m->lock);
	return a;
}

int gst_render_hub_get_branch_client_count(const gst_hub_branch_t *branch)
{
	if (!branch) return 0;
	gst_hub_branch_t *m = (gst_hub_branch_t *)branch;
	g_mutex_lock(&m->lock);
	int c = m->client_count;
	g_mutex_unlock(&m->lock);
	return c;
}

const char *gst_render_hub_get_branch_state_name(const gst_hub_branch_t *branch)
{
	if (!branch) return "STOPPED";
	gst_hub_branch_t *m = (gst_hub_branch_t *)branch;
	g_mutex_lock(&m->lock);
	const char *s = "STOPPED";
	if (m->destroy_started) s = "STOPPED";
	else if (m->reconnect_enabled) {
		switch (m->reconn.state) {
		case HUB_RECONN_CONNECTING: s = "CONNECTING"; break;
		case HUB_RECONN_STREAMING:  s = "STREAMING"; break;
		case HUB_RECONN_BACKOFF:    s = "BACKOFF"; break;
		default:                    s = "STOPPED"; break;
		}
	} else if (m->active) {
		s = (m->client_count > 0) ? "STREAMING" : "LISTENING";
	}
	g_mutex_unlock(&m->lock);
	return s;
}

uint32_t gst_render_hub_get_branch_reconnect_delay_ms(const gst_hub_branch_t *branch)
{
	if (!branch) return 0;
	gst_hub_branch_t *m = (gst_hub_branch_t *)branch;
	g_mutex_lock(&m->lock);
	uint32_t d = m->reconn.last_delay_ms;
	g_mutex_unlock(&m->lock);
	return d;
}

void gst_render_hub_shutdown(void)
{
	g_mutex_lock(&g_rtsp_pool_mutex);
	if (g_rtsp_servers) {
		for (guint i = 0; i < g_rtsp_servers->len; i++) {
			rtsp_server_entry_t *e = g_ptr_array_index(g_rtsp_servers, i);
			if (e->attach_id)
				g_source_remove(e->attach_id);
			if (e->server)
				g_object_unref(e->server);
			g_free(e->service);
			g_free(e);
		}
		g_ptr_array_free(g_rtsp_servers, TRUE);
		g_rtsp_servers = NULL;
	}
	if (g_rtsp_loop)
		g_main_loop_quit(g_rtsp_loop);
	GThread *t = g_rtsp_thread;
	g_rtsp_thread = NULL;
	GMainLoop *lp = g_rtsp_loop;
	g_rtsp_loop = NULL;
	GMainContext *ctx = g_rtsp_ctx;
	g_rtsp_ctx = NULL;
	g_mutex_unlock(&g_rtsp_pool_mutex);

	if (t) g_thread_join(t);
	if (lp) g_main_loop_unref(lp);
	if (ctx) g_main_context_unref(ctx);
}
