/*
 * obs-gstreamer. OBS Studio plugin.
 * Copyright (C) 2018-2021 Florian Zwoch <fzwoch@gmail.com>
 *
 * This file is part of obs-gstreamer.
 *
 * obs-gstreamer is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * obs-gstreamer is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with obs-gstreamer. If not, see <http://www.gnu.org/licenses/>.
 */

#include "gstreamer-webrtc.h"
#include "gstreamer-helper.h"
#include <plugin-support.h>

#ifndef ENABLE_WEBRTC
#define ENABLE_WEBRTC 1
#endif

#if ENABLE_WEBRTC

#include <stdlib.h>
#include <string.h>
#include <glib.h>

#define DEFAULT_WHEP_PORT 8888
#define DEFAULT_WHEP_PATH "/whep/endpoint"

struct gstreamer_webrtc {
	gatomicrefcount ref_count;
	GMutex lock;
	GCond cb_drain_cond;
	hub_cb_acct_t cb_acct;
	bool destroy_started;
	bool active;
	bool owns_pipeline;
	bool is_hub_branch;
	bool is_h265;
	bool has_opus_audio;
	int port;
	guint viewer_count;

	char *name;
	char *stun_server;
	char *turn_server;

	gst_master_pipeline_t *master_pipe;
	gst_hub_subscriber_t *hub_sub;

	GstElement *pipe;
	GstElement *appsrc;
	GstElement *audio_appsrc;
	GstElement *whepsink;
	gulong consumer_added_id;
	gulong consumer_removed_id;
	guint bus_watch_id;
	GSource *bus_source;
};

static struct gstreamer_webrtc *gstreamer_webrtc_ref(struct gstreamer_webrtc *webrtc)
{
	if (webrtc)
		g_atomic_ref_count_inc(&webrtc->ref_count);
	return webrtc;
}

static void gstreamer_webrtc_unref(gpointer data)
{
	struct gstreamer_webrtc *webrtc = data;
	if (!webrtc || !g_atomic_ref_count_dec(&webrtc->ref_count))
		return;

	g_cond_clear(&webrtc->cb_drain_cond);
	g_mutex_clear(&webrtc->lock);
	g_free(webrtc->name);
	g_free(webrtc->stun_server);
	g_free(webrtc->turn_server);
	g_free(webrtc);
}

static void gstreamer_webrtc_closure_unref(gpointer data, GClosure *closure)
{
	UNUSED_PARAMETER(closure);
	struct gstreamer_webrtc *webrtc = data;
	if (!webrtc) return;
	g_mutex_lock(&webrtc->lock);
	if (hub_cb_acct_destroy_source(&webrtc->cb_acct))
		g_cond_broadcast(&webrtc->cb_drain_cond);
	g_mutex_unlock(&webrtc->lock);
	gstreamer_webrtc_unref(webrtc);
}

static void gstreamer_webrtc_bus_destroy(gpointer data)
{
	struct gstreamer_webrtc *webrtc = data;
	if (!webrtc) return;
	g_mutex_lock(&webrtc->lock);
	if (hub_cb_acct_destroy_source(&webrtc->cb_acct))
		g_cond_broadcast(&webrtc->cb_drain_cond);
	g_mutex_unlock(&webrtc->lock);
	gstreamer_webrtc_unref(webrtc);
}

static bool check_element_available(const char *factory_name, GString *missing)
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

static bool verify_whep_elements(bool include_output_enc, char **error_out)
{
	GString *missing = g_string_new(NULL);
	check_element_available("whepserversink", missing);
	check_element_available("queue", missing);
	if (include_output_enc) {
		check_element_available("appsrc", missing);
		check_element_available("videoconvert", missing);
		check_element_available("x264enc", missing);
		check_element_available("h264parse", missing);
	}

	if (missing->len > 0) {
		if (error_out) {
			*error_out = g_strdup_printf(
				"Missing GStreamer runtime element(s): %s. "
				"Ensure GStreamer 1.28+ with rswebrtc (whepserversink) is installed.",
				missing->str);
		}
		g_string_free(missing, TRUE);
		return false;
	}

	g_string_free(missing, TRUE);
	return true;
}

static int parse_port(const char *port_str)
{
	int port = (port_str && port_str[0]) ? atoi(port_str) : DEFAULT_WHEP_PORT;
	if (port <= 0 || port > 65535)
		port = DEFAULT_WHEP_PORT;
	return port;
}

static void configure_whep_sink(struct gstreamer_webrtc *webrtc, GstElement *whepsink,
				const char *stun, const char *turn)
{
	GObjectClass *sink_cls = G_OBJECT_GET_CLASS(whepsink);
	char host_addr[128];
	g_snprintf(host_addr, sizeof(host_addr), "http://0.0.0.0:%d", webrtc->port);

	/* Fixed upstream bitrate (master hub or x264enc): disable GCC rate adaptation */
	if (g_object_class_find_property(sink_cls, "congestion-control"))
		gst_util_set_object_arg(G_OBJECT(whepsink), "congestion-control", "disabled");

	if (stun && stun[0] && g_object_class_find_property(sink_cls, "stun-server"))
		g_object_set(whepsink, "stun-server", stun, NULL);

	if (!turn || !turn[0] || g_strcmp0(turn, "none") == 0) {
		const char *env_turn = g_getenv("OBS_WEBRTC_TURN_SERVER");
		if (env_turn && env_turn[0])
			turn = env_turn;
	}
	if (turn && turn[0] && g_strcmp0(turn, "none") != 0) {
		if (g_object_class_find_property(sink_cls, "turn-servers")) {
			GValue arr = G_VALUE_INIT;
			GValue item = G_VALUE_INIT;
			g_value_init(&arr, GST_TYPE_ARRAY);
			g_value_init(&item, G_TYPE_STRING);
			g_value_set_string(&item, turn);
			gst_value_array_append_value(&arr, &item);
			g_value_unset(&item);
			g_object_set_property(G_OBJECT(whepsink), "turn-servers", &arr);
			g_value_unset(&arr);
			blog(LOG_INFO, "[obs-gstreamer-webrtc] '%s': configured TURN relay: %s",
			     webrtc->name ? webrtc->name : "WebRTC", turn);
		} else if (g_object_class_find_property(sink_cls, "turn-server")) {
			g_object_set(whepsink, "turn-server", turn, NULL);
			blog(LOG_INFO, "[obs-gstreamer-webrtc] '%s': configured TURN relay: %s",
			     webrtc->name ? webrtc->name : "WebRTC", turn);
		}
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
			blog(LOG_WARNING, "[obs-gstreamer-webrtc] '%s': could not find host-addr property on whepserversink",
			     webrtc->name ? webrtc->name : "WebRTC");
		}
	}
}

static bool whep_probe_opus_audio_support(GstElement *whepsink)
{
	if (!whepsink || !gst_master_pipeline_element_available("opusenc"))
		return false;
	GstElementFactory *fac = gst_element_get_factory(whepsink);
	if (!fac) return false;
	const GList *templates = gst_element_factory_get_static_pad_templates(fac);
	GstCaps *opus_caps = gst_caps_from_string("audio/x-opus");
	bool supported = false;
	for (const GList *l = templates; l != NULL; l = l->next) {
		GstStaticPadTemplate *t = (GstStaticPadTemplate *)l->data;
		if (!t || t->direction != GST_PAD_SINK)
			continue;
		if (t->presence != GST_PAD_REQUEST && t->presence != GST_PAD_ALWAYS)
			continue;
		GstCaps *tcaps = gst_static_caps_get(&t->static_caps);
		if (tcaps && gst_caps_can_intersect(tcaps, opus_caps))
			supported = true;
		if (tcaps) gst_caps_unref(tcaps);
		if (supported) break;
	}
	gst_caps_unref(opus_caps);
	return supported;
}

static void on_consumer_added(GstElement *sink, gchar *consumer_id,
			      GstElement *webrtcbin, gpointer user_data)
{
	UNUSED_PARAMETER(sink);
	struct gstreamer_webrtc *webrtc = user_data;
	if (!webrtc)
		return;

	g_mutex_lock(&webrtc->lock);
	if (!hub_cb_acct_enter_cb(&webrtc->cb_acct)) {
		g_mutex_unlock(&webrtc->lock);
		return;
	}
	g_mutex_unlock(&webrtc->lock);

	if (webrtcbin) {
		GObjectClass *klass = G_OBJECT_GET_CLASS(webrtcbin);
		if (g_object_class_find_property(klass, "latency"))
			g_object_set(webrtcbin, "latency", (guint)0, NULL);
		if (g_object_class_find_property(klass, "bundle-policy"))
			gst_util_set_object_arg(G_OBJECT(webrtcbin), "bundle-policy", "max-bundle");

		const char *ice_policy = g_getenv("OBS_WEBRTC_ICE_POLICY");
		if (ice_policy && g_ascii_strcasecmp(ice_policy, "relay") == 0 &&
		    g_object_class_find_property(klass, "ice-transport-policy")) {
			gst_util_set_object_arg(G_OBJECT(webrtcbin), "ice-transport-policy", "relay");
		}
	}

	gst_master_pipeline_t *mp_ref = NULL;
	gst_hub_subscriber_t *sub_ref = NULL;
	guint viewers = 0;
	bool first_viewer = false;
	g_mutex_lock(&webrtc->lock);
	if (!webrtc->destroy_started) {
		viewers = ++webrtc->viewer_count;
		first_viewer = (viewers == 1);
		if (webrtc->master_pipe)
			mp_ref = gst_master_pipeline_ref(webrtc->master_pipe);
		if (webrtc->hub_sub)
			sub_ref = gst_hub_subscriber_ref(webrtc->hub_sub);
	}
	g_mutex_unlock(&webrtc->lock);

	if (viewers > 0) {
		blog(LOG_INFO, "[obs-gstreamer-webrtc] '%s': viewer connected (%s, viewers=%u)",
		     webrtc->name ? webrtc->name : "WebRTC",
		     consumer_id ? consumer_id : "unknown",
		     viewers);
	}

	if (mp_ref) {
		if (first_viewer && sub_ref)
			gst_master_pipeline_set_subscriber_active(mp_ref, sub_ref, true);
		else
			gst_master_pipeline_request_keyframe(mp_ref);
		gst_master_pipeline_unref(mp_ref);
	}
	if (sub_ref)
		gst_hub_subscriber_unref(sub_ref);

	g_mutex_lock(&webrtc->lock);
	if (hub_cb_acct_leave_cb(&webrtc->cb_acct))
		g_cond_broadcast(&webrtc->cb_drain_cond);
	g_mutex_unlock(&webrtc->lock);
}

static void on_consumer_removed(GstElement *sink, gchar *consumer_id,
				GstElement *webrtcbin, gpointer user_data)
{
	UNUSED_PARAMETER(sink);
	UNUSED_PARAMETER(webrtcbin);
	struct gstreamer_webrtc *webrtc = user_data;
	if (!webrtc)
		return;

	g_mutex_lock(&webrtc->lock);
	if (!hub_cb_acct_enter_cb(&webrtc->cb_acct)) {
		g_mutex_unlock(&webrtc->lock);
		return;
	}
	guint viewers = 0;
	if (webrtc->viewer_count > 0)
		webrtc->viewer_count--;
	viewers = webrtc->viewer_count;
	gst_master_pipeline_t *mp_ref = (webrtc->master_pipe && !webrtc->destroy_started)
		? gst_master_pipeline_ref(webrtc->master_pipe) : NULL;
	gst_hub_subscriber_t *sub_ref = (webrtc->hub_sub && !webrtc->destroy_started)
		? gst_hub_subscriber_ref(webrtc->hub_sub) : NULL;
	g_mutex_unlock(&webrtc->lock);

	blog(LOG_INFO, "[obs-gstreamer-webrtc] '%s': viewer disconnected (%s, viewers=%u)",
	     webrtc->name ? webrtc->name : "WebRTC",
	     consumer_id ? consumer_id : "unknown",
	     viewers);

	if (viewers == 0 && mp_ref && sub_ref)
		gst_master_pipeline_set_subscriber_active(mp_ref, sub_ref, false);

	if (sub_ref) gst_hub_subscriber_unref(sub_ref);
	if (mp_ref) gst_master_pipeline_unref(mp_ref);

	g_mutex_lock(&webrtc->lock);
	if (hub_cb_acct_leave_cb(&webrtc->cb_acct))
		g_cond_broadcast(&webrtc->cb_drain_cond);
	g_mutex_unlock(&webrtc->lock);
}

static gboolean bus_callback(GstBus *bus, GstMessage *message, gpointer user_data)
{
	UNUSED_PARAMETER(bus);
	struct gstreamer_webrtc *webrtc = user_data;
	if (!webrtc) return G_SOURCE_REMOVE;

	g_mutex_lock(&webrtc->lock);
	if (!hub_cb_acct_enter_cb(&webrtc->cb_acct)) {
		g_mutex_unlock(&webrtc->lock);
		return G_SOURCE_REMOVE;
	}
	g_mutex_unlock(&webrtc->lock);

	const char *src_name = GST_MESSAGE_SRC_NAME(message);

	switch (GST_MESSAGE_TYPE(message)) {
	case GST_MESSAGE_ERROR: {
		GError *err = NULL;
		gchar *debug = NULL;
		gst_message_parse_error(message, &err, &debug);
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] '%s' [%s] ERROR: %s (debug: %s)",
		     webrtc->name ? webrtc->name : "WebRTC",
		     src_name ? src_name : "pipeline",
		     err ? err->message : "unknown error",
		     debug ? debug : "none");
		if (err)
			g_error_free(err);
		g_free(debug);
		g_mutex_lock(&webrtc->lock);
		webrtc->active = false;
		g_mutex_unlock(&webrtc->lock);
		break;
	}
	case GST_MESSAGE_WARNING: {
		GError *err = NULL;
		gchar *debug = NULL;
		gst_message_parse_warning(message, &err, &debug);
		blog(LOG_WARNING, "[obs-gstreamer-webrtc] '%s' [%s] WARNING: %s (debug: %s)",
		     webrtc->name ? webrtc->name : "WebRTC",
		     src_name ? src_name : "pipeline",
		     err ? err->message : "unknown warning",
		     debug ? debug : "none");
		if (err)
			g_error_free(err);
		g_free(debug);
		break;
	}
	default:
		break;
	}

	g_mutex_lock(&webrtc->lock);
	if (hub_cb_acct_leave_cb(&webrtc->cb_acct))
		g_cond_broadcast(&webrtc->cb_drain_cond);
	g_mutex_unlock(&webrtc->lock);
	return G_SOURCE_CONTINUE;
}

static void webrtc_sub_error_cb(gst_hub_subscriber_t *sub, const char *error_msg, bool fatal_not_linked, gpointer user_data)
{
	UNUSED_PARAMETER(sub);
	UNUSED_PARAMETER(fatal_not_linked);
	struct gstreamer_webrtc *webrtc = user_data;
	if (!webrtc) return;
	blog(LOG_ERROR, "[obs-gstreamer-webrtc] Branch '%s' isolated after hub push error: %s (master unaffected)",
	     webrtc->name ? webrtc->name : "WebRTC",
	     error_msg ? error_msg : "unknown error");
	g_mutex_lock(&webrtc->lock);
	webrtc->active = false;
	g_mutex_unlock(&webrtc->lock);
}

struct gstreamer_webrtc *gst_webrtc_branch_start(gst_master_pipeline_t *master_pipe,
						 const char *name,
						 const char *http_port,
						 const char *stun_server,
						 const char *turn_server,
						 const char *encoder_type)
{
	if (!master_pipe) {
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] Cannot start WebRTC branch '%s': master_pipe is NULL",
		     name ? name : "unnamed");
		return NULL;
	}

	char *err_msg = NULL;
	if (!verify_whep_elements(false, &err_msg)) {
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] %s", err_msg ? err_msg : "missing whepserversink");
		g_free(err_msg);
		return NULL;
	}

	struct gstreamer_webrtc *webrtc = g_new0(struct gstreamer_webrtc, 1);
	g_atomic_ref_count_init(&webrtc->ref_count);
	g_mutex_init(&webrtc->lock);
	g_cond_init(&webrtc->cb_drain_cond);
	hub_cb_acct_init(&webrtc->cb_acct);
	webrtc->name = g_strdup((name && name[0]) ? name : "WebRTC");
	webrtc->stun_server = (stun_server && stun_server[0]) ? g_strdup(stun_server) : NULL;
	webrtc->turn_server = (turn_server && turn_server[0]) ? g_strdup(turn_server) : NULL;
	webrtc->port = parse_port(http_port);
	webrtc->master_pipe = gst_master_pipeline_ref(master_pipe);
	webrtc->owns_pipeline = true;
	webrtc->is_hub_branch = true;
	webrtc->active = true;

	const char *pipe_codec = gst_master_pipeline_get_codec(master_pipe);
	webrtc->is_h265 = (pipe_codec && g_strcmp0(pipe_codec, "h265") == 0) ||
			  (encoder_type && (strstr(encoder_type, "h265") || strstr(encoder_type, "hevc")));

	/* Build independent GstPipeline (NEVER attached to master pipeline!) */
	GstElement *pipe = gst_pipeline_new(webrtc->name);
	GstElement *vsrc = gst_element_factory_make("appsrc", "whep_video_appsrc");
	GstElement *whepsink = gst_element_factory_make("whepserversink", "whepsink");
	if (!pipe || !vsrc || !whepsink) {
		if (vsrc) gst_object_unref(vsrc);
		if (whepsink) gst_object_unref(whepsink);
		if (pipe) gst_object_unref(pipe);
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}

	g_object_set(vsrc,
		"is-live", TRUE,
		"format", GST_FORMAT_TIME,
		"do-timestamp", FALSE,
		"block", FALSE,
		"min-latency", (gint64)0,
		"max-bytes", (guint64)0,
		"max-time", (guint64)0,
		"max-buffers", (guint64)4,
		NULL);
	gst_util_set_object_arg(G_OBJECT(vsrc), "leaky-type", "downstream");

	GstCaps *vcaps = gst_caps_from_string(webrtc->is_h265
		? "video/x-h265,stream-format=byte-stream,alignment=au"
		: "video/x-h264,stream-format=byte-stream,alignment=au");
	g_object_set(vsrc, "caps", vcaps, NULL);
	gst_caps_unref(vcaps);

	gst_bin_add_many(GST_BIN(pipe), vsrc, whepsink, NULL);
	if (!gst_element_link(vsrc, whepsink)) {
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] Failed to link video appsrc -> whepserversink for '%s'",
		     webrtc->name);
		gst_object_unref(pipe);
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}

	/* Phase 3b: Probe whepserversink for gated Opus audio support */
	GstElement *asrc = NULL;
	if (whep_probe_opus_audio_support(whepsink)) {
		asrc = gst_element_factory_make("appsrc", "whep_audio_appsrc");
		if (asrc) {
			g_object_set(asrc,
				"is-live", TRUE,
				"format", GST_FORMAT_TIME,
				"do-timestamp", FALSE,
				"block", FALSE,
				"min-latency", (gint64)0,
				"max-bytes", (guint64)0,
				"max-time", (guint64)0,
				"max-buffers", (guint64)8,
				NULL);
			gst_util_set_object_arg(G_OBJECT(asrc), "leaky-type", "downstream");
			GstCaps *acaps = gst_caps_from_string("audio/x-opus");
			g_object_set(asrc, "caps", acaps, NULL);
			gst_caps_unref(acaps);
			gst_bin_add(GST_BIN(pipe), asrc);
			if (gst_element_link(asrc, whepsink)) {
				webrtc->has_opus_audio = true;
				blog(LOG_INFO, "[obs-gstreamer-webrtc] '%s': Opus audio pad linked on whepserversink (RFC 7587)",
				     webrtc->name);
			} else {
				gst_bin_remove(GST_BIN(pipe), asrc);
				asrc = NULL;
				blog(LOG_WARNING, "[obs-gstreamer-webrtc] '%s': whepserversink Opus pad rejected link; running video-only",
				     webrtc->name);
			}
		}
	}

	GstClock *clock = gst_master_pipeline_ref_clock(master_pipe);
	if (clock) {
		gst_pipeline_use_clock(GST_PIPELINE(pipe), clock);
		gst_object_unref(clock);
	}

	webrtc->pipe = pipe;
	webrtc->appsrc = gst_object_ref(vsrc);
	webrtc->audio_appsrc = asrc ? gst_object_ref(asrc) : NULL;
	webrtc->whepsink = gst_object_ref(whepsink);

	configure_whep_sink(webrtc, webrtc->whepsink, webrtc->stun_server, webrtc->turn_server);

	g_mutex_lock(&webrtc->lock);
	hub_cb_acct_attach_source(&webrtc->cb_acct);
	webrtc->consumer_added_id = g_signal_connect_data(
		webrtc->whepsink, "consumer-added",
		G_CALLBACK(on_consumer_added),
		gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_closure_unref, 0);
	hub_cb_acct_attach_source(&webrtc->cb_acct);
	webrtc->consumer_removed_id = g_signal_connect_data(
		webrtc->whepsink, "consumer-removed",
		G_CALLBACK(on_consumer_removed),
		gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_closure_unref, 0);
	g_mutex_unlock(&webrtc->lock);

	GMainContext *hub_ctx = gst_master_pipeline_get_main_context(master_pipe);
	GstBus *bus = gst_element_get_bus(pipe);
	if (bus) {
		GSource *bsrc = gst_bus_create_watch(bus);
		g_mutex_lock(&webrtc->lock);
		hub_cb_acct_attach_source(&webrtc->cb_acct);
		webrtc->bus_source = bsrc;
		g_mutex_unlock(&webrtc->lock);
		g_source_set_callback(bsrc, (GSourceFunc)bus_callback, gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_bus_destroy);
		g_source_attach(bsrc, hub_ctx);
		gst_object_unref(bus);
	}

	/* Keep whepserversink listening while master stays PAUSED (deferred activation!) */
	if (gst_element_set_state(pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] Failed to start independent WHEP pipeline for '%s'", webrtc->name);
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}

	gst_hub_subscriber_t *sub = gst_master_pipeline_attach_subscriber(
		master_pipe,
		webrtc->name,
		webrtc->appsrc,
		webrtc->audio_appsrc,
		HUB_PTS_REBASE_BRANCH_RT,
		webrtc->has_opus_audio ? HUB_SUB_AUDIO_OPUS : HUB_SUB_AUDIO_NONE,
		false, /* deferred: activates on first consumer-added */
		webrtc_sub_error_cb,
		gstreamer_webrtc_ref(webrtc),
		gstreamer_webrtc_unref);
	if (!sub) {
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}

	g_mutex_lock(&webrtc->lock);
	webrtc->hub_sub = sub;
	g_mutex_unlock(&webrtc->lock);

	blog(LOG_INFO, "[obs-gstreamer-webrtc] Independent WHEP branch '%s' listening at http://<host>:%d%s (ON_CLIENT, REBASE_BRANCH_RT, codec=%s, opus=%s)",
	     webrtc->name, webrtc->port, DEFAULT_WHEP_PATH,
	     webrtc->is_h265 ? "H265" : "H264",
	     webrtc->has_opus_audio ? "yes" : "no");
	return webrtc;
}

void gst_webrtc_branch_stop(struct gstreamer_webrtc *webrtc)
{
	gstreamer_webrtc_destroy(webrtc);
}

struct gstreamer_webrtc *gstreamer_webrtc_create(obs_output_t *output, obs_data_t *settings,
						 struct obs_video_info *ovi, char **error)
{
	const char *gst_format = obs_to_gst_video_format_str(ovi->output_format);
	if (!gst_format) {
		if (error)
			*error = g_strdup("unhandled output pixel format");
		return NULL;
	}

	if (!verify_whep_elements(true, error))
		return NULL;

	struct gstreamer_webrtc *webrtc = g_new0(struct gstreamer_webrtc, 1);
	g_atomic_ref_count_init(&webrtc->ref_count);
	g_mutex_init(&webrtc->lock);
	g_cond_init(&webrtc->cb_drain_cond);
	hub_cb_acct_init(&webrtc->cb_acct);
	webrtc->name = g_strdup(output ? obs_output_get_name(output) : "WebRTC");
	const char *stun = settings ? obs_data_get_string(settings, "webrtc_stun_server") : NULL;
	const char *turn = settings ? obs_data_get_string(settings, "webrtc_turn_server") : NULL;
	const char *port = settings ? obs_data_get_string(settings, "webrtc_http_port") : NULL;
	webrtc->stun_server = (stun && stun[0]) ? g_strdup(stun) : NULL;
	webrtc->turn_server = (turn && turn[0]) ? g_strdup(turn) : NULL;
	webrtc->port = parse_port(port);
	webrtc->owns_pipeline = true;
	webrtc->active = true;

	int fps = ovi->fps_den > 0 ? (int)(ovi->fps_num / ovi->fps_den) : 30;
	if (fps <= 0)
		fps = 30;

	char *launch = g_strdup_printf(
		"appsrc name=appsrc_video is-live=true format=GST_FORMAT_TIME do-timestamp=true block=false max-buffers=1 leaky-type=downstream "
		"! queue leaky=downstream max-size-buffers=2 max-size-bytes=0 max-size-time=0 "
		"! video/x-raw, format=%s, width=%d, height=%d, framerate=%d/%d "
		"! videoconvert ! x264enc tune=zerolatency speed-preset=veryfast bitrate=3000 "
		"bframes=0 cabac=false key-int-max=%d "
		"! video/x-h264, profile=constrained-baseline, stream-format=byte-stream, alignment=au "
		"! h264parse config-interval=-1 "
		"! whepserversink name=whepsink",
		gst_format, ovi->output_width, ovi->output_height, ovi->fps_num, ovi->fps_den, fps);

	GError *err = NULL;
	webrtc->pipe = gstreamer_parse_launch_checked(launch, &err);
	g_free(launch);

	if (err || !webrtc->pipe) {
		if (error)
			*error = g_strdup(err ? err->message : "failed to create WebRTC WHEP pipeline");
		if (err)
			g_error_free(err);
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}

	webrtc->appsrc = gst_bin_get_by_name(GST_BIN(webrtc->pipe), "appsrc_video");
	webrtc->whepsink = gst_bin_get_by_name(GST_BIN(webrtc->pipe), "whepsink");
	if (!webrtc->appsrc || !webrtc->whepsink) {
		if (error)
			*error = g_strdup("failed to locate appsrc or whepserversink in WebRTC pipeline");
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}

	configure_whep_sink(webrtc, webrtc->whepsink, webrtc->stun_server, webrtc->turn_server);

	g_mutex_lock(&webrtc->lock);
	hub_cb_acct_attach_source(&webrtc->cb_acct);
	webrtc->consumer_added_id = g_signal_connect_data(
		webrtc->whepsink, "consumer-added",
		G_CALLBACK(on_consumer_added),
		gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_closure_unref, 0);
	hub_cb_acct_attach_source(&webrtc->cb_acct);
	webrtc->consumer_removed_id = g_signal_connect_data(
		webrtc->whepsink, "consumer-removed",
		G_CALLBACK(on_consumer_removed),
		gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_closure_unref, 0);
	g_mutex_unlock(&webrtc->lock);

	GstBus *bus = gst_element_get_bus(webrtc->pipe);
	if (bus) {
		GSource *bsrc = gst_bus_create_watch(bus);
		g_mutex_lock(&webrtc->lock);
		hub_cb_acct_attach_source(&webrtc->cb_acct);
		webrtc->bus_source = bsrc;
		g_mutex_unlock(&webrtc->lock);
		g_source_set_callback(bsrc, (GSourceFunc)bus_callback, gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_bus_destroy);
		g_source_attach(bsrc, NULL);
		gst_object_unref(bus);
	}

	if (gst_element_set_state(webrtc->pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
		if (error)
			*error = g_strdup("failed to start WebRTC WHEP pipeline");
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}

	blog(LOG_INFO, "[obs-gstreamer-webrtc] WebRTC output ready at http://<host>:%d%s (rswebrtc whepserversink)",
	     webrtc->port, DEFAULT_WHEP_PATH);
	return webrtc;
}

void gstreamer_webrtc_destroy(struct gstreamer_webrtc *webrtc)
{
	if (!webrtc)
		return;

	/* Step 1: Under branch lock, mark closing=true and bump generation */
	g_mutex_lock(&webrtc->lock);
	if (webrtc->destroy_started) {
		g_mutex_unlock(&webrtc->lock);
		return;
	}
	webrtc->destroy_started = true;
	webrtc->active = false;
	hub_cb_acct_begin_close(&webrtc->cb_acct);
	bool is_hub = webrtc->is_hub_branch;
	gst_hub_subscriber_t *sub_to_detach = webrtc->hub_sub;
	webrtc->hub_sub = NULL;
	gst_master_pipeline_t *master_pipe = webrtc->master_pipe;
	webrtc->master_pipe = NULL;
	GstElement *whepsink = webrtc->whepsink;
	webrtc->whepsink = NULL;
	gulong added_id = webrtc->consumer_added_id;
	webrtc->consumer_added_id = 0;
	gulong removed_id = webrtc->consumer_removed_id;
	webrtc->consumer_removed_id = 0;
	guint bus_watch_id = webrtc->bus_watch_id;
	webrtc->bus_watch_id = 0;
	GSource *bus_source = webrtc->bus_source;
	webrtc->bus_source = NULL;
	GstElement *appsrc = webrtc->appsrc;
	webrtc->appsrc = NULL;
	GstElement *audio_appsrc = webrtc->audio_appsrc;
	webrtc->audio_appsrc = NULL;
	GstElement *pipe = webrtc->pipe;
	webrtc->pipe = NULL;
	char *bname = g_strdup(webrtc->name ? webrtc->name : "WebRTC");
	g_mutex_unlock(&webrtc->lock);

	if (bus_watch_id)
		g_source_remove(bus_watch_id);
	if (bus_source) {
		g_source_destroy(bus_source);
		g_source_unref(bus_source);
	}
	if (whepsink) {
		if (added_id)
			g_signal_handler_disconnect(whepsink, added_id);
		if (removed_id)
			g_signal_handler_disconnect(whepsink, removed_id);
	}

	/* Step 2: Drain all lifetime-typed callbacks to 0 */
	g_mutex_lock(&webrtc->lock);
	gint64 drain_deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
	while (!hub_cb_acct_is_drained(&webrtc->cb_acct) && g_get_monotonic_time() < drain_deadline)
		g_cond_wait_until(&webrtc->cb_drain_cond, &webrtc->lock, drain_deadline);
	g_mutex_unlock(&webrtc->lock);

	g_clear_object(&whepsink);

	/* Steps 3-4: Detach subscriber & wait for in_flight == 0 */
	if (sub_to_detach && master_pipe)
		gst_master_pipeline_detach_subscriber(master_pipe, sub_to_detach);
	else if (sub_to_detach)
		gst_hub_subscriber_unref(sub_to_detach);

	/* Steps 5-8: Submit branch pipeline bundle to teardown worker pool */
	if (is_hub && master_pipe && pipe) {
		gst_master_pipeline_submit_teardown(master_pipe, bname, pipe, appsrc, audio_appsrc, NULL, false);
	} else {
		if (pipe) {
			if (webrtc->owns_pipeline)
				gst_element_set_state(pipe, GST_STATE_NULL);
			gst_object_unref(pipe);
		}
		g_clear_object(&appsrc);
		g_clear_object(&audio_appsrc);
	}

	g_free(bname);
	if (master_pipe)
		gst_master_pipeline_unref(master_pipe);

	gstreamer_webrtc_unref(webrtc);
}

bool gst_webrtc_branch_is_active(const struct gstreamer_webrtc *webrtc)
{
	if (!webrtc)
		return false;
	struct gstreamer_webrtc *mutable_webrtc = (struct gstreamer_webrtc *)webrtc;
	g_mutex_lock(&mutable_webrtc->lock);
	bool active = mutable_webrtc->active && !mutable_webrtc->destroy_started;
	g_mutex_unlock(&mutable_webrtc->lock);
	return active;
}

int gst_webrtc_branch_get_viewer_count(const struct gstreamer_webrtc *webrtc)
{
	if (!webrtc) return 0;
	struct gstreamer_webrtc *m = (struct gstreamer_webrtc *)webrtc;
	g_mutex_lock(&m->lock);
	int c = (int)m->viewer_count;
	g_mutex_unlock(&m->lock);
	return c;
}

GstElement *gstreamer_webrtc_appsrc(struct gstreamer_webrtc *webrtc)
{
	return webrtc ? webrtc->appsrc : NULL;
}

#else /* !ENABLE_WEBRTC */

#include <glib.h>

struct gstreamer_webrtc *gst_webrtc_branch_start(gst_master_pipeline_t *master_pipe,
						 const char *name,
						 const char *http_port,
						 const char *stun_server,
						 const char *turn_server,
						 const char *encoder_type)
{
	UNUSED_PARAMETER(master_pipe);
	UNUSED_PARAMETER(name);
	UNUSED_PARAMETER(http_port);
	UNUSED_PARAMETER(stun_server);
	UNUSED_PARAMETER(turn_server);
	UNUSED_PARAMETER(encoder_type);
	blog(LOG_WARNING, "[obs-gstreamer] WebRTC WHEP branch is disabled in this build");
	return NULL;
}

void gst_webrtc_branch_stop(struct gstreamer_webrtc *webrtc)
{
	UNUSED_PARAMETER(webrtc);
}

bool gst_webrtc_branch_is_active(const struct gstreamer_webrtc *webrtc)
{
	UNUSED_PARAMETER(webrtc);
	return false;
}

int gst_webrtc_branch_get_viewer_count(const struct gstreamer_webrtc *webrtc)
{
	UNUSED_PARAMETER(webrtc);
	return 0;
}

struct gstreamer_webrtc *gstreamer_webrtc_create(obs_output_t *output, obs_data_t *settings,
						 struct obs_video_info *ovi, char **error)
{
	UNUSED_PARAMETER(output);
	UNUSED_PARAMETER(settings);
	UNUSED_PARAMETER(ovi);
	blog(LOG_WARNING, "[obs-gstreamer] WebRTC WHEP output is disabled in this build");
	if (error)
		*error = g_strdup("WebRTC output is disabled in this build (-Dwebrtc=disabled)");
	return NULL;
}

void gstreamer_webrtc_destroy(struct gstreamer_webrtc *webrtc)
{
	UNUSED_PARAMETER(webrtc);
}

GstElement *gstreamer_webrtc_appsrc(struct gstreamer_webrtc *webrtc)
{
	UNUSED_PARAMETER(webrtc);
	return NULL;
}

#endif /* ENABLE_WEBRTC */
