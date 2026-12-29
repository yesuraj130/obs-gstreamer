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
	bool destroy_started;
	bool active;
	bool owns_pipeline;
	bool is_h265;
	int port;
	guint viewer_count;

	char *name;
	char *stun_server;
	char *turn_server;

	gst_master_pipeline_t *master_pipe;
	gst_master_branch_t *master_branch;

	GstElement *pipe;
	GstElement *proxy_sink;
	GstElement *appsrc;
	GstElement *whepsink;
	gulong consumer_added_id;
	gulong consumer_removed_id;
	guint bus_watch_id;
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

	g_mutex_clear(&webrtc->lock);
	g_free(webrtc->name);
	g_free(webrtc->stun_server);
	g_free(webrtc->turn_server);
	g_free(webrtc);
}

static void gstreamer_webrtc_closure_unref(gpointer data, GClosure *closure)
{
	UNUSED_PARAMETER(closure);
	gstreamer_webrtc_unref(data);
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

static void on_consumer_added(GstElement *sink, gchar *consumer_id,
			      GstElement *webrtcbin, gpointer user_data)
{
	UNUSED_PARAMETER(sink);
	struct gstreamer_webrtc *webrtc = user_data;
	if (!webrtc)
		return;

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
	gst_master_branch_t *branch_ref = NULL;
	guint viewers = 0;
	bool first_viewer = false;
	g_mutex_lock(&webrtc->lock);
	if (webrtc->destroy_started) {
		g_mutex_unlock(&webrtc->lock);
		return;
	}
	viewers = ++webrtc->viewer_count;
	first_viewer = (viewers == 1);
	if (webrtc->master_pipe)
		mp_ref = gst_master_pipeline_ref(webrtc->master_pipe);
	if (first_viewer && webrtc->master_branch)
		branch_ref = gst_master_branch_ref(webrtc->master_branch);
	g_mutex_unlock(&webrtc->lock);

	blog(LOG_INFO, "[obs-gstreamer-webrtc] '%s': viewer connected (%s, viewers=%u)",
	     webrtc->name ? webrtc->name : "WebRTC",
	     consumer_id ? consumer_id : "unknown",
	     viewers);

	if (mp_ref) {
		if (branch_ref)
			gst_master_pipeline_set_branch_active(mp_ref, branch_ref, true);
		gst_master_pipeline_request_keyframe(mp_ref);
		gst_master_pipeline_unref(mp_ref);
	}
	if (branch_ref)
		gst_master_branch_unref(branch_ref);
}

static void on_consumer_removed(GstElement *sink, gchar *consumer_id,
				GstElement *webrtcbin, gpointer user_data)
{
	UNUSED_PARAMETER(sink);
	UNUSED_PARAMETER(webrtcbin);
	struct gstreamer_webrtc *webrtc = user_data;
	if (!webrtc)
		return;

	guint viewers = 0;
	gst_master_pipeline_t *mp_ref = NULL;
	gst_master_branch_t *branch_ref = NULL;
	g_mutex_lock(&webrtc->lock);
	if (webrtc->viewer_count > 0)
		webrtc->viewer_count--;
	viewers = webrtc->viewer_count;
	if (viewers == 0 && webrtc->master_pipe)
		mp_ref = gst_master_pipeline_ref(webrtc->master_pipe);
	if (viewers == 0 && webrtc->master_branch)
		branch_ref = gst_master_branch_ref(webrtc->master_branch);
	g_mutex_unlock(&webrtc->lock);

	blog(LOG_INFO, "[obs-gstreamer-webrtc] '%s': viewer disconnected (%s, viewers=%u)",
	     webrtc->name ? webrtc->name : "WebRTC",
	     consumer_id ? consumer_id : "unknown",
	     viewers);
	if (mp_ref && branch_ref)
		gst_master_pipeline_set_branch_active(mp_ref, branch_ref, false);
	if (branch_ref)
		gst_master_branch_unref(branch_ref);
	if (mp_ref)
		gst_master_pipeline_unref(mp_ref);
}

static gboolean bus_callback(GstBus *bus, GstMessage *message, gpointer user_data)
{
	UNUSED_PARAMETER(bus);
	struct gstreamer_webrtc *webrtc = user_data;
	const char *src_name = GST_MESSAGE_SRC_NAME(message);

	switch (GST_MESSAGE_TYPE(message)) {
	case GST_MESSAGE_ERROR: {
		GError *err = NULL;
		gchar *debug = NULL;
		gst_message_parse_error(message, &err, &debug);
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] '%s' [%s] ERROR: %s (debug: %s)",
		     (webrtc && webrtc->name) ? webrtc->name : "WebRTC",
		     src_name ? src_name : "pipeline",
		     err ? err->message : "unknown error",
		     debug ? debug : "none");
		if (err)
			g_error_free(err);
		g_free(debug);
		if (webrtc) {
			gst_master_pipeline_t *master_pipe = NULL;
			gst_master_branch_t *master_branch = NULL;
			g_mutex_lock(&webrtc->lock);
			webrtc->active = false;
			webrtc->viewer_count = 0;
			if (webrtc->master_pipe)
				master_pipe = gst_master_pipeline_ref(webrtc->master_pipe);
			if (webrtc->master_branch)
				master_branch = gst_master_branch_ref(webrtc->master_branch);
			g_mutex_unlock(&webrtc->lock);
			if (master_pipe && master_branch)
				gst_master_pipeline_set_branch_active(master_pipe, master_branch, false);
			if (master_branch)
				gst_master_branch_unref(master_branch);
			if (master_pipe)
				gst_master_pipeline_unref(master_pipe);
		}
		break;
	}
	case GST_MESSAGE_WARNING: {
		GError *err = NULL;
		gchar *debug = NULL;
		gst_message_parse_warning(message, &err, &debug);
		blog(LOG_WARNING, "[obs-gstreamer-webrtc] '%s' [%s] WARNING: %s (debug: %s)",
		     (webrtc && webrtc->name) ? webrtc->name : "WebRTC",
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
	return TRUE;
}

static void webrtc_branch_error_cb(gst_master_branch_t *branch, const char *error_msg, gpointer user_data)
{
	struct gstreamer_webrtc *webrtc = user_data;
	if (!webrtc || !branch)
		return;

	blog(LOG_ERROR, "[obs-gstreamer-webrtc] Branch '%s' isolated after error: %s (master unaffected)",
	     webrtc->name ? webrtc->name : "WebRTC",
	     error_msg ? error_msg : "unknown error");

	gst_master_branch_t *to_drop = NULL;
	g_mutex_lock(&webrtc->lock);
	webrtc->active = false;
	if (webrtc->master_branch == branch) {
		to_drop = webrtc->master_branch;
		webrtc->master_branch = NULL;
	}
	g_mutex_unlock(&webrtc->lock);

	if (to_drop)
		gst_master_pipeline_detach_branch(NULL, to_drop);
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
	webrtc->name = g_strdup((name && name[0]) ? name : "WebRTC");
	webrtc->stun_server = (stun_server && stun_server[0]) ? g_strdup(stun_server) : NULL;
	webrtc->turn_server = (turn_server && turn_server[0]) ? g_strdup(turn_server) : NULL;
	webrtc->port = parse_port(http_port);
	webrtc->master_pipe = gst_master_pipeline_ref(master_pipe);
	webrtc->owns_pipeline = true;
	webrtc->active = true;

	const char *pipe_codec = gst_master_pipeline_get_codec(master_pipe);
	webrtc->is_h265 = (pipe_codec && g_strcmp0(pipe_codec, "h265") == 0) ||
			  (encoder_type && (strstr(encoder_type, "h265") || strstr(encoder_type, "hevc")));

	const char *ei_frag = gst_master_pipeline_has_errorignore()
		? "errorignore ignore-error=true ignore-notlinked=true ignore-eos=true ! "
		: "";
	gchar *launch = g_strdup_printf(
		"proxysrc name=hub_proxy_src ! "
		"queue name=webrtc_in_q leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=0 "
		"! %svideo/x-%s, stream-format=byte-stream, alignment=au "
		"! whepserversink name=whepsink",
		ei_frag,
		webrtc->is_h265 ? "h265" : "h264");

	GError *err = NULL;
	webrtc->pipe = gst_parse_launch(launch, &err);
	g_free(launch);
	if (err || !webrtc->pipe) {
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] Failed to create WHEP output pipeline for '%s': %s",
		     webrtc->name, err ? err->message : "unknown error");
		g_clear_error(&err);
		if (webrtc->pipe) {
			gst_object_unref(webrtc->pipe);
			webrtc->pipe = NULL;
		}
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}

	webrtc->whepsink = gst_bin_get_by_name(GST_BIN(webrtc->pipe), "whepsink");
	GstElement *proxy_src = gst_bin_get_by_name(GST_BIN(webrtc->pipe), "hub_proxy_src");
	if (!webrtc->whepsink || !proxy_src) {
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] WHEP output pipeline '%s' is missing whepserversink or proxysrc",
		     webrtc->name);
		if (proxy_src)
			gst_object_unref(proxy_src);
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}

	GstElement *proxy_bin = gst_parse_bin_from_description(
		"queue name=webrtc_proxy_q leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=0 ! "
		"proxysink name=webrtc_proxy_sink",
		TRUE, &err);
	if (err || !proxy_bin) {
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] Failed to create WHEP master proxy branch '%s': %s",
		     webrtc->name, err ? err->message : "unknown error");
		g_clear_error(&err);
		if (proxy_bin)
			gst_object_unref(proxy_bin);
		gst_object_unref(proxy_src);
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}
	webrtc->proxy_sink = gst_bin_get_by_name_recurse_up(GST_BIN(proxy_bin), "webrtc_proxy_sink");
	if (!webrtc->proxy_sink) {
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] WHEP master proxy branch '%s' has no proxysink",
		     webrtc->name);
		gst_object_unref(proxy_bin);
		gst_object_unref(proxy_src);
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}
	g_object_set(proxy_src, "proxysink", webrtc->proxy_sink, NULL);
	gst_object_unref(proxy_src);

	configure_whep_sink(webrtc, webrtc->whepsink, webrtc->stun_server, webrtc->turn_server);

	webrtc->consumer_added_id = g_signal_connect_data(
		webrtc->whepsink, "consumer-added",
		G_CALLBACK(on_consumer_added),
		gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_closure_unref, 0);
	webrtc->consumer_removed_id = g_signal_connect_data(
		webrtc->whepsink, "consumer-removed",
		G_CALLBACK(on_consumer_removed),
		gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_closure_unref, 0);

	gst_master_branch_t *branch = gst_master_pipeline_attach_branch_deferred_with_error_cb(
		master_pipe, proxy_bin, webrtc->name, true,
		webrtc_branch_error_cb, gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_unref);
	gst_object_unref(proxy_bin);
	if (!branch) {
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] Failed to attach WHEP proxy branch '%s' to master pipeline",
		     webrtc->name);
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}

	g_mutex_lock(&webrtc->lock);
	webrtc->master_branch = branch;
	g_mutex_unlock(&webrtc->lock);

	GstBus *bus = gst_element_get_bus(webrtc->pipe);
	webrtc->bus_watch_id = gst_bus_add_watch(bus, bus_callback, webrtc);
	gst_object_unref(bus);
	if (gst_element_set_state(webrtc->pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] Failed to start WHEP output pipeline '%s'", webrtc->name);
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}

	blog(LOG_INFO, "[obs-gstreamer-webrtc] WHEP branch '%s' ready at http://<host>:%d%s (rswebrtc whepserversink, codec=%s)",
	     webrtc->name, webrtc->port, DEFAULT_WHEP_PATH,
	     webrtc->is_h265 ? "H265" : "H264");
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

	webrtc->consumer_added_id = g_signal_connect_data(
		webrtc->whepsink, "consumer-added",
		G_CALLBACK(on_consumer_added),
		gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_closure_unref, 0);
	webrtc->consumer_removed_id = g_signal_connect_data(
		webrtc->whepsink, "consumer-removed",
		G_CALLBACK(on_consumer_removed),
		gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_closure_unref, 0);

	GstBus *bus = gst_element_get_bus(webrtc->pipe);
	webrtc->bus_watch_id = gst_bus_add_watch(bus, bus_callback, webrtc);
	gst_object_unref(bus);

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

	g_mutex_lock(&webrtc->lock);
	if (webrtc->destroy_started) {
		g_mutex_unlock(&webrtc->lock);
		return;
	}
	webrtc->destroy_started = true;
	webrtc->active = false;
	webrtc->viewer_count = 0;
	gst_master_branch_t *branch_to_detach = webrtc->master_branch;
	webrtc->master_branch = NULL;
	gst_master_pipeline_t *master_pipe = webrtc->master_pipe;
	webrtc->master_pipe = NULL;
	GstElement *whepsink = webrtc->whepsink;
	webrtc->whepsink = NULL;
	GstElement *proxy_sink = webrtc->proxy_sink;
	webrtc->proxy_sink = NULL;
	gulong added_id = webrtc->consumer_added_id;
	webrtc->consumer_added_id = 0;
	gulong removed_id = webrtc->consumer_removed_id;
	webrtc->consumer_removed_id = 0;
	guint bus_watch_id = webrtc->bus_watch_id;
	webrtc->bus_watch_id = 0;
	GstElement *appsrc = webrtc->appsrc;
	webrtc->appsrc = NULL;
	GstElement *pipe = webrtc->pipe;
	webrtc->pipe = NULL;
	g_mutex_unlock(&webrtc->lock);

	if (bus_watch_id)
		g_source_remove(bus_watch_id);

	if (whepsink) {
		if (added_id)
			g_signal_handler_disconnect(whepsink, added_id);
		if (removed_id)
			g_signal_handler_disconnect(whepsink, removed_id);
	}

	if (pipe) {
		if (webrtc->owns_pipeline)
			gst_element_set_state(pipe, GST_STATE_NULL);
		gst_object_unref(pipe);
	}

	if (branch_to_detach && master_pipe)
		gst_master_pipeline_detach_branch(master_pipe, branch_to_detach);

	g_clear_object(&whepsink);
	g_clear_object(&proxy_sink);
	g_clear_object(&appsrc);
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
