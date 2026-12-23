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

#ifndef GST_USE_UNSTABLE_API
#define GST_USE_UNSTABLE_API
#endif

#include <stdio.h>
#include <stdlib.h>
#ifndef _WIN32
#include <limits.h>
#endif
#include <gst/app/app.h>
#include <gst/sdp/sdp.h>
#include <gst/video/video.h>
#include <gst/webrtc/webrtc.h>
#include <libsoup/soup.h>

#define MAX_SESSIONS 16
#define ANSWER_TIMEOUT_SECONDS 10

struct packet_counter {
	const char *label;
	uint64_t count;
	int target_pt;
	char profile_level_id[16];
};

static GstPadProbeReturn rtp_packet_probe(GstPad *pad, GstPadProbeInfo *info,
	gpointer user_data)
{
	UNUSED_PARAMETER(pad);
	struct packet_counter *counter = user_data;

	if ((GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) &&
	    counter->target_pt > 0) {
		GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
		if (ev && GST_EVENT_TYPE(ev) == GST_EVENT_CAPS) {
			GstCaps *caps = NULL;
			gst_event_parse_caps(ev, &caps);
			if (caps && gst_caps_get_size(caps) > 0) {
				GstCaps *new_caps = gst_caps_copy(caps);
				GstStructure *s = gst_caps_get_structure(new_caps, 0);
				gst_structure_set(s, "payload", G_TYPE_INT, counter->target_pt, NULL);
				gst_structure_remove_field(s, "profile-level-id");
				gst_structure_remove_field(s, "level-asymmetry-allowed");
				GstEvent *new_ev = gst_event_new_caps(new_caps);
				gst_caps_unref(new_caps);
				gst_event_unref(ev);
				GST_PAD_PROBE_INFO_DATA(info) = new_ev;
			}
		}
		return GST_PAD_PROBE_OK;
	}

	if (!(GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER))
		return GST_PAD_PROBE_OK;

	if (counter->target_pt > 0) {
		GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
		if (buf && gst_buffer_get_size(buf) >= 12) {
			bool need_rewrite = false;
			GstMapInfo rmap;
			if (gst_buffer_map(buf, &rmap, GST_MAP_READ)) {
				if (rmap.size >= 12 &&
				    (rmap.data[1] & 0x7F) != (guint8)(counter->target_pt & 0x7F)) {
					need_rewrite = true;
				}
				gst_buffer_unmap(buf, &rmap);
			}
			if (need_rewrite) {
				buf = gst_buffer_make_writable(buf);
				GST_PAD_PROBE_INFO_DATA(info) = buf;
				GstMapInfo wmap;
				if (gst_buffer_map(buf, &wmap, GST_MAP_READWRITE)) {
					if (wmap.size >= 12) {
						wmap.data[1] = (wmap.data[1] & 0x80) |
							       (guint8)(counter->target_pt & 0x7F);
					}
					gst_buffer_unmap(buf, &wmap);
				}
			}
		}
	}

	counter->count++;
	if (counter->target_pt <= 0) {
		blog(LOG_INFO, "[obs-gstreamer] WebRTC RTP %s first packet confirmed (pt=96)",
			counter->label);
		return GST_PAD_PROBE_REMOVE;
	}
	if (counter->count == 1 || counter->count % 300 == 0)
		blog(LOG_INFO, "[obs-gstreamer] WebRTC RTP %s packet %llu (pt=%d)",
			counter->label, (unsigned long long)counter->count,
			counter->target_pt);
	return GST_PAD_PROBE_OK;
}

struct gstreamer_webrtc;
struct answer_ctx;

struct whep_session {
	char *id;
	struct gstreamer_webrtc *webrtc;
	GstElement *queue;
	GstElement *errorignore;
	GstElement *webrtcbin;
	GstPad *tee_pad;
	GstPad *sinkpad;
	struct packet_counter rtp_counter;
	gulong rtp_probe_id;
	struct answer_ctx *answer_ctx;
	SoupServerMessage *pending_msg;
	guint timeout_id;
	bool replied;
};

struct answer_ctx {
	gatomicrefcount ref_count;
	struct gstreamer_webrtc *webrtc;
	char *session_id;
	volatile gint answer_started;
	gulong caps_notify_id;
	guint caps_timeout_id;
};

struct gstreamer_webrtc {
	gatomicrefcount ref_count;
	bool destroy_started;
	obs_output_t *output;
	obs_data_t *settings;
	struct obs_video_info ovi;

	char *name;
	char *stun_server;
	char *turn_server;
	gst_master_pipeline_t *master_pipe;
	gst_master_branch_t *master_branch;
	bool owns_pipeline;
	bool active;
	bool is_h265;

	GstElement *pipe;
	GstElement *appsrc;
	GstElement *tee;
	GstElement *pay0;

	char *web_root;
	SoupServer *server;
	GMainContext *loop_context;
	GMainLoop *loop;
	GThread *loop_thread;

	GMutex branch_lifecycle_mutex;
	GMutex sessions_lock;
	GMutex source_lock;
	GMutex teardown_mutex;
	GCond teardown_cond;
	gint pending_teardowns;
	GHashTable *sessions;
	guint session_counter;
	guint bus_watch_id;
	gulong pay_probe_id;
	struct packet_counter pay_counter;
};

static struct gstreamer_webrtc *gstreamer_webrtc_ref(struct gstreamer_webrtc *webrtc)
{
	g_atomic_ref_count_inc(&webrtc->ref_count);
	return webrtc;
}

static void gstreamer_webrtc_unref(gpointer data)
{
	struct gstreamer_webrtc *webrtc = data;
	if (!webrtc || !g_atomic_ref_count_dec(&webrtc->ref_count))
		return;

	if (webrtc->sessions)
		g_hash_table_destroy(webrtc->sessions);
	g_mutex_clear(&webrtc->sessions_lock);
	g_mutex_clear(&webrtc->source_lock);
	g_mutex_clear(&webrtc->branch_lifecycle_mutex);
	g_cond_clear(&webrtc->teardown_cond);
	g_mutex_clear(&webrtc->teardown_mutex);
	g_free(webrtc->name);
	g_free(webrtc->stun_server);
	g_free(webrtc->turn_server);
	g_free(webrtc->web_root);
	g_free(webrtc);
}

static void gstreamer_webrtc_closure_unref(gpointer data, GClosure *closure)
{
	UNUSED_PARAMETER(closure);
	gstreamer_webrtc_unref(data);
}

#ifndef SOUP_CHECK_VERSION
#define SOUP_CHECK_VERSION(major, minor, micro) \
    (SOUP_MAJOR_VERSION > (major) || \
     (SOUP_MAJOR_VERSION == (major) && SOUP_MINOR_VERSION > (minor)) || \
     (SOUP_MAJOR_VERSION == (major) && SOUP_MINOR_VERSION == (minor) && \
      SOUP_MICRO_VERSION >= (micro)))
#endif

static inline void compat_soup_server_message_pause(SoupServer *server, SoupServerMessage *msg)
{
#if SOUP_CHECK_VERSION(3, 2, 0)
	(void)server;
	soup_server_message_pause(msg);
#else
	soup_server_pause_message(server, msg);
#endif
}

static inline void compat_soup_server_message_unpause(SoupServer *server, SoupServerMessage *msg)
{
#if SOUP_CHECK_VERSION(3, 2, 0)
	(void)server;
	soup_server_message_unpause(msg);
#else
	soup_server_unpause_message(server, msg);
#endif
}

// ---------------------------------------------------------------------------
// Embedded default viewer assets (seeded into the user-editable web root)
// ---------------------------------------------------------------------------

static const char *default_index_html =
"<!DOCTYPE html>\n"
"<html>\n"
"<head>\n"
"  <meta charset=\"utf-8\">\n"
"  <meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
"  <title>OBS Stream</title>\n"
"  <link rel=\"stylesheet\" href=\"style.css\">\n"
"</head>\n"
"<body>\n"
"  <div id=\"player-wrap\">\n"
"    <video id=\"video\" autoplay playsinline muted></video>\n"
"    <pre id=\"status\">connecting&hellip;</pre>\n"
"  </div>\n"
"  <script src=\"app.js\"></script>\n"
"</body>\n"
"</html>\n";

static const char *default_style_css =
"html, body {\n"
"  margin: 0;\n"
"  height: 100%;\n"
"  background: #111;\n"
"  color: #eee;\n"
"  font-family: sans-serif;\n"
"}\n"
"#player-wrap {\n"
"  position: relative;\n"
"  height: 100%;\n"
"  display: flex;\n"
"  align-items: center;\n"
"  justify-content: center;\n"
"}\n"
"#video {\n"
"  max-width: 100%;\n"
"  max-height: 100%;\n"
"}\n"
"#status {\n"
"  position: absolute;\n"
"  top: 10px;\n"
"  left: 10px;\n"
"  margin: 0;\n"
"  white-space: pre-wrap;\n"
"  padding: 4px 10px;\n"
"  border-radius: 6px;\n"
"  background: rgba(0, 0, 0, 0.6);\n"
"  font-size: 13px;\n"
"}\n";

static const char *default_app_js =
"(function () {\n"
"  var video = document.getElementById('video');\n"
"  var status = document.getElementById('status');\n"
"  var pc = null;\n"
"  var whepResourceUrl = null;\n"
"  var attempts = 0;\n"
"  var reconnectTimer = null;\n"
"  var disconnectTimer = null;\n"
"  var manualClose = false;\n"
"\n"
"  function setStatus(text) {\n"
"    status.textContent = text;\n"
"    console.log('[obs-webrtc]', text);\n"
"  }\n"
"\n"
"  function deleteSession() {\n"
"    if (!whepResourceUrl) return;\n"
"    var url = whepResourceUrl;\n"
"    whepResourceUrl = null;\n"
"    try {\n"
"      fetch(url, { method: 'DELETE', keepalive: true }).catch(function () {});\n"
"    } catch (e) {}\n"
"  }\n"
"\n"
"  function resolveIceConfig() {\n"
"    var params = new URLSearchParams(window.location.search || '');\n"
"    var qTurn = params.get('turn');\n"
"    if (qTurn && qTurn.trim()) {\n"
"      var srv = { urls: qTurn.trim() };\n"
"      if (params.get('user')) srv.username = params.get('user');\n"
"      if (params.get('pass')) srv.credential = params.get('pass');\n"
"      return Promise.resolve({ iceServers: [srv], iceTransportPolicy: params.get('policy') || 'all' });\n"
"    }\n"
"    return fetch('/turn-config.json', { cache: 'no-store' })\n"
"      .then(function (r) { return r.ok ? r.json() : null; })\n"
"      .then(function (cfg) {\n"
"        if (cfg && Array.isArray(cfg.iceServers) && cfg.iceServers.length > 0) {\n"
"          return { iceServers: cfg.iceServers, iceTransportPolicy: cfg.iceTransportPolicy || 'all' };\n"
"        }\n"
"        return { iceServers: [], iceTransportPolicy: 'all' };\n"
"      })\n"
"      .catch(function () { return { iceServers: [], iceTransportPolicy: 'all' }; });\n"
"  }\n"
"\n"
"  function waitForIceGathering(peer, hasTurn, timeoutMs) {\n"
"    return new Promise(function (resolve) {\n"
"      if (peer.iceGatheringState === 'complete') {\n"
"        resolve();\n"
"        return;\n"
"      }\n"
"      var done = false;\n"
"      var settleTimer = null;\n"
"      var maxTimer = null;\n"
"      function finish() {\n"
"        if (done) return;\n"
"        done = true;\n"
"        if (settleTimer) clearTimeout(settleTimer);\n"
"        if (maxTimer) clearTimeout(maxTimer);\n"
"        peer.removeEventListener('icegatheringstatechange', onState);\n"
"        peer.removeEventListener('icecandidate', onCand);\n"
"        resolve();\n"
"      }\n"
"      function onState() {\n"
"        if (peer.iceGatheringState === 'complete') finish();\n"
"      }\n"
"      function onCand(ev) {\n"
"        if (!ev.candidate) {\n"
"          finish();\n"
"        } else if (hasTurn && ev.candidate.candidate && ev.candidate.candidate.indexOf(' typ relay') !== -1) {\n"
"          if (!settleTimer) settleTimer = setTimeout(finish, 150);\n"
"        }\n"
"      }\n"
"      maxTimer = setTimeout(finish, timeoutMs || (hasTurn ? 2000 : 300));\n"
"      peer.addEventListener('icegatheringstatechange', onState);\n"
"      peer.addEventListener('icecandidate', onCand);\n"
"    });\n"
"  }\n"
"\n"
"  function connect() {\n"
"    if (manualClose) return;\n"
"    clearTimeout(reconnectTimer);\n"
"    clearTimeout(disconnectTimer);\n"
"    deleteSession();\n"
"    if (pc) { try { pc.close(); } catch (e) {} pc = null; }\n"
"    setStatus('connecting\\u2026');\n"
"\n"
"    resolveIceConfig().then(function (rtcCfg) {\n"
"      if (manualClose) return;\n"
"      var hasTurn = rtcCfg.iceServers && rtcCfg.iceServers.length > 0;\n"
"      pc = new RTCPeerConnection({ iceServers: rtcCfg.iceServers || [], iceTransportPolicy: rtcCfg.iceTransportPolicy || 'all' });\n"
"      window.__obsWebRTCPeerConnection = pc;\n"
"\n"
"      pc.oniceconnectionstatechange = function () {\n"
"        setStatus('connection: ' + pc.connectionState + '\\nice: ' + pc.iceConnectionState +\n"
"          '\\nsignaling: ' + pc.signalingState + '\\ntrack: ' + (video.srcObject ? 'yes' : 'no') +\n"
"          '\\nvideo: ' + video.videoWidth + 'x' + video.videoHeight);\n"
"      };\n"
"      pc.onsignalingstatechange = function () {\n"
"        console.log('[obs-webrtc] signaling state:', pc.signalingState);\n"
"      };\n"
"\n"
"      var tc = pc.addTransceiver('video', { direction: 'recvonly' });\n"
"      if (typeof RTCRtpReceiver !== 'undefined' && RTCRtpReceiver.getCapabilities) {\n"
"        var caps = RTCRtpReceiver.getCapabilities('video');\n"
"        if (caps && caps.codecs) {\n"
"          var h264Pm1 = caps.codecs.filter(function (c) {\n"
"            var m = c.mimeType ? c.mimeType.toLowerCase() : '';\n"
"            var f = c.sdpFmtpLine ? c.sdpFmtpLine.toLowerCase() : '';\n"
"            return m === 'video/h264' && f.indexOf('packetization-mode=1') !== -1 &&\n"
"                   (f.indexOf('42e0') !== -1 || f.indexOf('4200') !== -1);\n"
"          });\n"
"          var h265Codecs = caps.codecs.filter(function (c) {\n"
"            var m = c.mimeType ? c.mimeType.toLowerCase() : '';\n"
"            return m === 'video/h265' || m === 'video/hevc';\n"
"          });\n"
"          var preferred = h264Pm1.concat(h265Codecs);\n"
"          if (preferred.length > 0) {\n"
"            var rest = caps.codecs.filter(function (c) {\n"
"              return preferred.indexOf(c) === -1;\n"
"            });\n"
"            try {\n"
"              tc.setCodecPreferences(preferred.concat(rest));\n"
"            } catch (e) {}\n"
"          }\n"
"        }\n"
"      }\n"
"\n"
"      pc.ontrack = function (event) {\n"
"        console.log('[obs-webrtc] ontrack', event.track.kind, event.track.readyState, event.streams);\n"
"        if (event.receiver) {\n"
"          try {\n"
"            if ('playoutDelayHint' in event.receiver) event.receiver.playoutDelayHint = 0;\n"
"            if ('jitterBufferTarget' in event.receiver) event.receiver.jitterBufferTarget = 0;\n"
"          } catch (e) {}\n"
"        }\n"
"        video.muted = true;\n"
"        video.srcObject = event.streams[0] || new MediaStream([event.track]);\n"
"        video.play().catch(function (err) {\n"
"          setStatus('playback error: ' + err.message);\n"
"        });\n"
"        setStatus('video track received');\n"
"      };\n"
"      video.onloadedmetadata = function () {\n"
"        video.muted = true;\n"
"        video.play().catch(function () {});\n"
"        setStatus('metadata: ' + video.videoWidth + 'x' + video.videoHeight);\n"
"      };\n"
"      video.onplaying = function () { setStatus('playing: ' + video.videoWidth + 'x' + video.videoHeight); };\n"
"      video.onerror = function () { console.error('[obs-webrtc] video error', video.error); };\n"
"\n"
"      pc.onconnectionstatechange = function () {\n"
"        setStatus('state: ' + pc.connectionState);\n"
"        if (pc.connectionState === 'connected') {\n"
"          attempts = 0;\n"
"          clearTimeout(disconnectTimer);\n"
"          disconnectTimer = null;\n"
"        } else if (pc.connectionState === 'disconnected') {\n"
"          if (!disconnectTimer) {\n"
"            disconnectTimer = setTimeout(function () {\n"
"              disconnectTimer = null;\n"
"              if (pc && pc.connectionState === 'disconnected') reconnect();\n"
"            }, 2000);\n"
"          }\n"
"        } else if (pc.connectionState === 'failed' ||\n"
"            pc.connectionState === 'closed') {\n"
"          clearTimeout(disconnectTimer);\n"
"          disconnectTimer = null;\n"
"          reconnect();\n"
"        }\n"
"      };\n"
"\n"
"      return pc.createOffer().then(function (offer) {\n"
"        return pc.setLocalDescription(offer);\n"
"      }).then(function () {\n"
"        return waitForIceGathering(pc, hasTurn, hasTurn ? 2000 : 300);\n"
"      }).then(function () {\n"
"        return fetch('/whep', {\n"
"          method: 'POST',\n"
"          headers: { 'Content-Type': 'application/sdp' },\n"
"          body: pc.localDescription.sdp\n"
"        });\n"
"      }).then(function (response) {\n"
"        console.log('[obs-webrtc] WHEP response:', response.status);\n"
"        var loc = response.headers.get('location');\n"
"        if (loc) whepResourceUrl = loc;\n"
"        if (!response.ok) {\n"
"          throw new Error('WHEP POST failed: ' + response.status);\n"
"        }\n"
"        return response.text();\n"
"      }).then(function (answerSdp) {\n"
"        var validSdp = (answerSdp || '').trim().replace(/\\r?\\n/g, '\\r\\n') + '\\r\\n';\n"
"        console.log('[obs-webrtc] answer SDP bytes:', validSdp.length);\n"
"        attempts = 0;\n"
"        return pc.setRemoteDescription({ type: 'answer', sdp: validSdp });\n"
"      });\n"
"    }).catch(function (err) {\n"
"      setStatus('error: ' + err.message);\n"
"      reconnect();\n"
"    });\n"
"  }\n"
"\n"
"  function reconnect() {\n"
"    if (manualClose) return;\n"
"    deleteSession();\n"
"    if (pc) {\n"
"      try { pc.close(); } catch (e) {}\n"
"      pc = null;\n"
"    }\n"
"    clearTimeout(reconnectTimer);\n"
"    clearTimeout(disconnectTimer);\n"
"    disconnectTimer = null;\n"
"    var delay = Math.min(1000 * Math.pow(2, attempts++), 10000);\n"
"    reconnectTimer = setTimeout(connect, delay);\n"
"  }\n"
"\n"
"  window.addEventListener('beforeunload', function () {\n"
"    manualClose = true;\n"
"    deleteSession();\n"
"    if (pc) { try { pc.close(); } catch (e) {} }\n"
"  });\n"
"\n"
"  connect();\n"
"})();\n";

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static gpointer webrtc_loop_thread_func(gpointer user_data)
{
	struct gstreamer_webrtc *webrtc = user_data;
	g_main_context_push_thread_default(webrtc->loop_context);
	g_main_loop_run(webrtc->loop);
	g_main_context_pop_thread_default(webrtc->loop_context);
	return NULL;
}

static guint webrtc_idle_add(struct gstreamer_webrtc *webrtc, GSourceFunc function, gpointer data,
	GDestroyNotify notify)
{
	GSource *source = g_idle_source_new();
	g_source_set_callback(source, function, data, notify);
	g_mutex_lock(&webrtc->source_lock);
	GMainContext *context = webrtc->loop_context
		? g_main_context_ref(webrtc->loop_context) : NULL;
	g_mutex_unlock(&webrtc->source_lock);
	if (!context) {
		g_source_destroy(source);
		g_source_unref(source);
		return 0;
	}
	guint id = g_source_attach(source, context);
	g_main_context_unref(context);
	g_source_unref(source);
	return id;
}

static guint webrtc_timeout_add_seconds(struct gstreamer_webrtc *webrtc, guint interval,
	GSourceFunc function, gpointer data, GDestroyNotify notify)
{
	GSource *source = g_timeout_source_new_seconds(interval);
	g_source_set_callback(source, function, data, notify);
	g_mutex_lock(&webrtc->source_lock);
	GMainContext *context = webrtc->loop_context
		? g_main_context_ref(webrtc->loop_context) : NULL;
	g_mutex_unlock(&webrtc->source_lock);
	if (!context) {
		g_source_destroy(source);
		g_source_unref(source);
		return 0;
	}
	guint id = g_source_attach(source, context);
	g_main_context_unref(context);
	g_source_unref(source);
	return id;
}

static void webrtc_source_remove(struct gstreamer_webrtc *webrtc, guint tag)
{
	if (!tag)
		return;
	if (webrtc) {
		g_mutex_lock(&webrtc->source_lock);
		GMainContext *context = webrtc->loop_context
			? g_main_context_ref(webrtc->loop_context) : NULL;
		g_mutex_unlock(&webrtc->source_lock);
		if (!context)
			return;
		GSource *source = g_main_context_find_source_by_id(context, tag);
		if (source)
			g_source_destroy(source);
		g_main_context_unref(context);
	}
}

static struct answer_ctx *answer_ctx_ref(struct answer_ctx *ctx)
{
	g_atomic_ref_count_inc(&ctx->ref_count);
	return ctx;
}

static void answer_ctx_unref(gpointer data)
{
	struct answer_ctx *ctx = data;
	if (ctx && g_atomic_ref_count_dec(&ctx->ref_count)) {
		g_free(ctx->session_id);
		gstreamer_webrtc_unref(ctx->webrtc);
		g_free(ctx);
	}
}

static void answer_ctx_closure_unref(gpointer data, GClosure *closure)
{
	UNUSED_PARAMETER(closure);
	answer_ctx_unref(data);
}

static struct whep_session *lookup_answer_session_locked(struct answer_ctx *ctx)
{
	return g_hash_table_lookup(ctx->webrtc->sessions, ctx->session_id);
}

static GstElement *answer_ctx_get_webrtcbin(struct answer_ctx *ctx)
{
	g_mutex_lock(&ctx->webrtc->sessions_lock);
	struct whep_session *session = lookup_answer_session_locked(ctx);
	GstElement *webrtcbin = session && session->webrtcbin
		? gst_object_ref(session->webrtcbin) : NULL;
	g_mutex_unlock(&ctx->webrtc->sessions_lock);
	return webrtcbin;
}

static void session_free(gpointer data)
{
	struct whep_session *session = data;

	if (session->timeout_id) {
		webrtc_source_remove(session->webrtc, session->timeout_id);
		session->timeout_id = 0;
	}
	if (session->sinkpad) {
		gst_object_unref(session->sinkpad);
		session->sinkpad = NULL;
	}
	answer_ctx_unref(session->answer_ctx);
	session->answer_ctx = NULL;
	if (session->pending_msg) {
		SoupServerMessage *msg = session->pending_msg;
		session->pending_msg = NULL;
		soup_server_message_set_status(msg, SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL);
		if (session->webrtc && session->webrtc->server)
			compat_soup_server_message_unpause(session->webrtc->server, msg);
		g_object_unref(msg);
	}
	g_free(session->id);
	g_free(session);
}

struct idle_teardown {
	struct gstreamer_webrtc *webrtc;
	char *id;
};

static void idle_teardown_free(gpointer data)
{
	struct idle_teardown *ctx = data;
	g_free(ctx->id);
	gstreamer_webrtc_unref(ctx->webrtc);
	g_free(ctx);
}

struct cleanup_elements_ctx;
static gpointer cleanup_elements_thread(gpointer data);
static SoupServerMessage *remove_session_locked(struct gstreamer_webrtc *webrtc, struct whep_session *session, struct cleanup_elements_ctx **out_cleanup);

static void reply_pending_msg_error(SoupServer *server, SoupServerMessage *msg)
{
	if (!msg)
		return;
	soup_server_message_set_status(msg, SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL);
	compat_soup_server_message_unpause(server, msg);
	g_object_unref(msg);
}

static void detach_master_branch_if_idle(struct gstreamer_webrtc *webrtc)
{
	if (!webrtc) return;
	g_mutex_lock(&webrtc->branch_lifecycle_mutex);
	g_mutex_lock(&webrtc->sessions_lock);
	gst_master_branch_t *branch_to_detach = NULL;
	gst_master_pipeline_t *master_pipe = NULL;
	if (g_hash_table_size(webrtc->sessions) == 0 && webrtc->master_branch && webrtc->master_pipe) {
		branch_to_detach = webrtc->master_branch;
		webrtc->master_branch = NULL;
		master_pipe = gst_master_pipeline_ref(webrtc->master_pipe);
	}
	g_mutex_unlock(&webrtc->sessions_lock);

	if (branch_to_detach && master_pipe) {
		blog(LOG_INFO, "[obs-gstreamer-webrtc] All WebRTC viewers disconnected: detaching '%s' from master hub_tee",
			webrtc->name ? webrtc->name : "WebRTC");
		gst_master_pipeline_detach_branch(master_pipe, branch_to_detach);
		gst_master_pipeline_unref(master_pipe);
	}
	g_mutex_unlock(&webrtc->branch_lifecycle_mutex);
}

static gboolean idle_teardown(gpointer user_data)
{
	struct idle_teardown *ctx = user_data;
	bool check_detach = false;
	SoupServerMessage *pending_msg = NULL;
	SoupServer *server = NULL;

	struct cleanup_elements_ctx *deferred_cleanup = NULL;
	g_mutex_lock(&ctx->webrtc->sessions_lock);
	struct whep_session *session = g_hash_table_lookup(ctx->webrtc->sessions, ctx->id);
	if (session) {
		pending_msg = remove_session_locked(ctx->webrtc, session, &deferred_cleanup);
		if (pending_msg && ctx->webrtc->server)
			server = g_object_ref(ctx->webrtc->server);
		guint remaining = g_hash_table_size(ctx->webrtc->sessions);
		blog(LOG_INFO, "[obs-gstreamer-webrtc] WebRTC viewer '%s' disconnected (remaining=%u)",
			ctx->id, remaining);
		check_detach = (remaining == 0 && ctx->webrtc->master_branch != NULL);
	}
	g_mutex_unlock(&ctx->webrtc->sessions_lock);

	if (deferred_cleanup)
		cleanup_elements_thread(deferred_cleanup);

	if (pending_msg) {
		reply_pending_msg_error(server, pending_msg);
		g_clear_object(&server);
	}

	if (check_detach)
		detach_master_branch_if_idle(ctx->webrtc);

	return G_SOURCE_REMOVE;
}

static void session_teardown_async(struct gstreamer_webrtc *webrtc, const char *id)
{
	struct idle_teardown *ctx = g_new0(struct idle_teardown, 1);
	ctx->webrtc = gstreamer_webrtc_ref(webrtc);
	ctx->id = g_strdup(id);
	webrtc_idle_add(webrtc, idle_teardown, ctx, idle_teardown_free);
}

static void webrtcbin_connection_state_changed(GstElement *webrtcbin, GParamSpec *pspec, gpointer user_data)
{
	UNUSED_PARAMETER(pspec);
	struct gstreamer_webrtc *webrtc = user_data;
	GstWebRTCPeerConnectionState state;

	g_object_get(webrtcbin, "connection-state", &state, NULL);
	blog(LOG_INFO, "[obs-gstreamer-webrtc] WHEP session %s: connection-state %d",
		GST_ELEMENT_NAME(webrtcbin), (int)state);
	if (state == GST_WEBRTC_PEER_CONNECTION_STATE_CONNECTED) {
		g_mutex_lock(&webrtc->sessions_lock);
		GstElement *pay0_ref = (webrtc->pay0 && !webrtc->destroy_started) ? gst_object_ref(webrtc->pay0) : NULL;
		gst_master_pipeline_t *mp_ref = (webrtc->master_pipe && !webrtc->destroy_started)
			? gst_master_pipeline_ref(webrtc->master_pipe)
			: NULL;
		g_mutex_unlock(&webrtc->sessions_lock);
		if (pay0_ref) {
			GstEvent *event = gst_video_event_new_upstream_force_key_unit(
				GST_CLOCK_TIME_NONE, TRUE, 0);
			gst_element_send_event(pay0_ref, event);
			gst_object_unref(pay0_ref);
		}
		if (mp_ref) {
			gst_master_pipeline_request_keyframe(mp_ref);
			gst_master_pipeline_unref(mp_ref);
		}
	} else if (state == GST_WEBRTC_PEER_CONNECTION_STATE_CLOSED ||
	           state == GST_WEBRTC_PEER_CONNECTION_STATE_FAILED ||
	           state == GST_WEBRTC_PEER_CONNECTION_STATE_DISCONNECTED) {
		session_teardown_async(webrtc, GST_ELEMENT_NAME(webrtcbin));
	}
}

struct viewer_unlink_sync {
	volatile gint refcount;
	GMutex lock;
	GCond cond;
	bool done;
	GstPad *tee_pad;
	GstPad *queue_sink;
};

static void viewer_unlink_sync_unref(gpointer data)
{
	struct viewer_unlink_sync *sync = data;
	if (!sync) return;
	if (g_atomic_int_dec_and_test(&sync->refcount)) {
		if (sync->tee_pad) gst_object_unref(sync->tee_pad);
		if (sync->queue_sink) gst_object_unref(sync->queue_sink);
		g_cond_clear(&sync->cond);
		g_mutex_clear(&sync->lock);
		g_free(sync);
	}
}

static GstPadProbeReturn viewer_unlink_idle_probe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
	UNUSED_PARAMETER(pad);
	UNUSED_PARAMETER(info);
	struct viewer_unlink_sync *sync = user_data;
	if (!sync) return GST_PAD_PROBE_REMOVE;

	if (sync->tee_pad && sync->queue_sink && gst_pad_is_linked(sync->tee_pad))
		gst_pad_unlink(sync->tee_pad, sync->queue_sink);

	g_mutex_lock(&sync->lock);
	sync->done = true;
	g_cond_signal(&sync->cond);
	g_mutex_unlock(&sync->lock);

	return GST_PAD_PROBE_REMOVE;
}

struct cleanup_elements_ctx {
	struct gstreamer_webrtc *owner;
	GstElement *pipe;
	GstElement *tee;
	GstPad *tee_pad;
	GstPad *sinkpad;
	GstElement *queue;
	GstElement *errorignore;
	GstElement *webrtcbin;
};

static gpointer cleanup_elements_thread(gpointer data)
{
	struct cleanup_elements_ctx *c = data;

	/* Unlink viewer from live tee inside an IDLE probe so neighbors never see GST_FLOW_NOT_LINKED */
	if (c->tee_pad) {
		GstPad *queue_sink = c->queue ? gst_element_get_static_pad(c->queue, "sink") : NULL;
		if (queue_sink && gst_pad_is_linked(c->tee_pad)) {
			GstState cur_state = GST_STATE_NULL;
			if (c->pipe)
				gst_element_get_state(c->pipe, &cur_state, NULL, 0);
			if (cur_state >= GST_STATE_PAUSED) {
				struct viewer_unlink_sync *sync = g_new0(struct viewer_unlink_sync, 1);
				g_atomic_int_set(&sync->refcount, 2);
				g_mutex_init(&sync->lock);
				g_cond_init(&sync->cond);
				sync->tee_pad = gst_object_ref(c->tee_pad);
				sync->queue_sink = gst_object_ref(queue_sink);

				gulong probe_id = gst_pad_add_probe(
					c->tee_pad,
					GST_PAD_PROBE_TYPE_IDLE,
					viewer_unlink_idle_probe,
					sync,
					viewer_unlink_sync_unref);

				g_mutex_lock(&sync->lock);
				gint64 deadline = g_get_monotonic_time() + 250 * G_TIME_SPAN_MILLISECOND;
				while (!sync->done) {
					if (!g_cond_wait_until(&sync->cond, &sync->lock, deadline))
						break;
				}
				bool was_done = sync->done;
				g_mutex_unlock(&sync->lock);

				if (!was_done) {
					if (probe_id)
						gst_pad_remove_probe(c->tee_pad, probe_id);
					if (gst_pad_is_linked(c->tee_pad))
						gst_pad_unlink(c->tee_pad, queue_sink);
				}
				viewer_unlink_sync_unref(sync);
			} else {
				gst_pad_unlink(c->tee_pad, queue_sink);
			}
		}
		if (queue_sink)
			gst_object_unref(queue_sink);
		if (c->owner)
			g_mutex_lock(&c->owner->branch_lifecycle_mutex);
		if (c->tee)
			gst_element_release_request_pad(c->tee, c->tee_pad);
		if (c->owner)
			g_mutex_unlock(&c->owner->branch_lifecycle_mutex);
		gst_object_unref(c->tee_pad);
	}

	if (c->sinkpad) {
		GstElement *upstream = c->errorignore ? c->errorignore : c->queue;
		GstPad *up_src = upstream ? gst_element_get_static_pad(upstream, "src") : NULL;
		if (up_src) {
			if (gst_pad_is_linked(up_src))
				gst_pad_unlink(up_src, c->sinkpad);
			gst_object_unref(up_src);
		}
		if (c->webrtcbin)
			gst_element_release_request_pad(c->webrtcbin, c->sinkpad);
		gst_object_unref(c->sinkpad);
	}

	if (c->owner)
		g_mutex_lock(&c->owner->branch_lifecycle_mutex);
	GstElement **elements[] = { &c->webrtcbin, &c->errorignore, &c->queue };
	for (guint i = 0; i < G_N_ELEMENTS(elements); i++) {
		GstElement *elem = *elements[i];
		if (!elem)
			continue;
		gst_element_set_state(elem, GST_STATE_NULL);
		if (c->pipe) {
			GstObject *parent = gst_object_get_parent(GST_OBJECT(elem));
			if (parent == GST_OBJECT(c->pipe))
				gst_bin_remove(GST_BIN(c->pipe), elem);
			if (parent)
				gst_object_unref(parent);
		}
		gst_object_unref(elem);
		*elements[i] = NULL;
	}
	if (c->owner)
		g_mutex_unlock(&c->owner->branch_lifecycle_mutex);
	if (c->tee)
		gst_object_unref(c->tee);
	if (c->pipe)
		gst_object_unref(c->pipe);
	if (c->owner) {
		g_mutex_lock(&c->owner->teardown_mutex);
		if (c->owner->pending_teardowns > 0)
			c->owner->pending_teardowns--;
		if (c->owner->pending_teardowns == 0)
			g_cond_broadcast(&c->owner->teardown_cond);
		g_mutex_unlock(&c->owner->teardown_mutex);
		gstreamer_webrtc_unref(c->owner);
	}
	g_free(c);
	return NULL;
}

static SoupServerMessage *remove_session_locked(struct gstreamer_webrtc *webrtc, struct whep_session *session, struct cleanup_elements_ctx **out_cleanup)
{
	if (out_cleanup)
		*out_cleanup = NULL;

	// 1. Disconnect any signal callbacks on webrtcbin / sinkpad
	if (session->answer_ctx) {
		if (session->answer_ctx->caps_timeout_id) {
			webrtc_source_remove(webrtc, session->answer_ctx->caps_timeout_id);
			session->answer_ctx->caps_timeout_id = 0;
		}
		if (session->sinkpad && session->answer_ctx->caps_notify_id) {
			g_signal_handler_disconnect(session->sinkpad, session->answer_ctx->caps_notify_id);
			session->answer_ctx->caps_notify_id = 0;
		}
	}
	if (session->webrtcbin) {
		g_signal_handlers_disconnect_by_data(session->webrtcbin, webrtc);
		if (session->answer_ctx)
			g_signal_handlers_disconnect_by_data(session->webrtcbin, session->answer_ctx);
	}

	// 2. Remove the queue probe before tearing down the branch.
	if (session->rtp_probe_id && session->queue) {
		GstPad *queue_src = gst_element_get_static_pad(session->queue, "src");
		if (queue_src) {
			gst_pad_remove_probe(queue_src, session->rtp_probe_id);
			gst_object_unref(queue_src);
		}
		session->rtp_probe_id = 0;
	}

	// 3. Hand off idle-probe unlink, pad release, bin removal, and NULL transition to helper thread
	// so neither sessions_lock nor the HTTP/GLib main loop ever blocks.
	struct cleanup_elements_ctx *c = g_new0(struct cleanup_elements_ctx, 1);
	c->owner = gstreamer_webrtc_ref(webrtc);
	if (webrtc->pipe)
		c->pipe = gst_object_ref(webrtc->pipe);
	if (webrtc->tee)
		c->tee = gst_object_ref(webrtc->tee);
	c->tee_pad = session->tee_pad;
	session->tee_pad = NULL;
	c->sinkpad = session->sinkpad;
	session->sinkpad = NULL;
	c->queue = session->queue;
	session->queue = NULL;
	c->errorignore = session->errorignore;
	session->errorignore = NULL;
	c->webrtcbin = session->webrtcbin;
	session->webrtcbin = NULL;

	g_mutex_lock(&webrtc->teardown_mutex);
	webrtc->pending_teardowns++;
	g_mutex_unlock(&webrtc->teardown_mutex);

	GError *thread_err = NULL;
	GThread *t = g_thread_try_new("webrtc-teardown", cleanup_elements_thread, c, &thread_err);
	if (t) {
		g_thread_unref(t);
	} else if (out_cleanup) {
		if (thread_err) {
			g_warning("[obs-gstreamer-webrtc] Failed to spawn teardown thread (%s); deferring cleanup",
				thread_err->message ? thread_err->message : "unknown");
			g_error_free(thread_err);
		}
		*out_cleanup = c; /* caller runs cleanup_elements_thread(c) after unlocking sessions_lock */
	} else {
		/* Avoid running blocking cleanup while holding sessions_lock */
		g_warning("[obs-gstreamer-webrtc] Failed to spawn teardown thread (%s) and no deferred slot supplied",
			(thread_err && thread_err->message) ? thread_err->message : "unknown");
		if (thread_err) g_error_free(thread_err);
		g_mutex_lock(&webrtc->teardown_mutex);
		if (webrtc->pending_teardowns > 0)
			webrtc->pending_teardowns--;
		if (webrtc->pending_teardowns == 0)
			g_cond_broadcast(&webrtc->teardown_cond);
		g_mutex_unlock(&webrtc->teardown_mutex);
		if (c->tee_pad) gst_object_unref(c->tee_pad);
		if (c->sinkpad) gst_object_unref(c->sinkpad);
		if (c->webrtcbin) gst_object_unref(c->webrtcbin);
		if (c->errorignore) gst_object_unref(c->errorignore);
		if (c->queue) gst_object_unref(c->queue);
		if (c->tee) gst_object_unref(c->tee);
		if (c->pipe) gst_object_unref(c->pipe);
		gstreamer_webrtc_unref(c->owner);
		g_free(c);
	}

	blog(LOG_INFO, "[obs-gstreamer] WebRTC session %s removed", session->id);
	g_hash_table_steal(webrtc->sessions, session->id);
	SoupServerMessage *pending_msg = session->pending_msg;
	session->pending_msg = NULL;
	session_free(session);
	return pending_msg;
}

static void discard_unregistered_session(struct gstreamer_webrtc *webrtc,
	struct whep_session *session)
{
	if (session->rtp_probe_id && session->queue) {
		GstPad *queue_src = gst_element_get_static_pad(session->queue, "src");
		if (queue_src) {
			gst_pad_remove_probe(queue_src, session->rtp_probe_id);
			gst_object_unref(queue_src);
		}
		session->rtp_probe_id = 0;
	}

	if (session->tee_pad) {
		GstPad *queue_sink = session->queue
			? gst_element_get_static_pad(session->queue, "sink") : NULL;
		if (queue_sink) {
			if (gst_pad_is_linked(session->tee_pad))
				gst_pad_unlink(session->tee_pad, queue_sink);
			gst_object_unref(queue_sink);
		}
		if (webrtc->tee)
			gst_element_release_request_pad(webrtc->tee, session->tee_pad);
		gst_object_unref(session->tee_pad);
		session->tee_pad = NULL;
	}

	if (session->sinkpad) {
		GstElement *upstream = session->errorignore ? session->errorignore : session->queue;
		GstPad *up_src = upstream ? gst_element_get_static_pad(upstream, "src") : NULL;
		if (up_src) {
			if (gst_pad_is_linked(up_src))
				gst_pad_unlink(up_src, session->sinkpad);
			gst_object_unref(up_src);
		}
		if (session->webrtcbin)
			gst_element_release_request_pad(session->webrtcbin, session->sinkpad);
		gst_object_unref(session->sinkpad);
		session->sinkpad = NULL;
	}

	GstElement **elements[] = { &session->webrtcbin, &session->errorignore, &session->queue };
	for (guint i = 0; i < G_N_ELEMENTS(elements); i++) {
		GstElement *element = *elements[i];
		if (!element)
			continue;
		gst_element_set_state(element, GST_STATE_NULL);
		GstObject *parent = gst_object_get_parent(GST_OBJECT(element));
		if (webrtc->pipe && parent == GST_OBJECT(webrtc->pipe))
			gst_bin_remove(GST_BIN(webrtc->pipe), element);
		else
			gst_object_unref(element);
		if (parent)
			gst_object_unref(parent);
		*elements[i] = NULL;
	}

	session_free(session);
}

struct reply_ctx {
	struct gstreamer_webrtc *webrtc;
	SoupServerMessage *msg;
	char *id;
	char *sdp;
	int status;
};

static void reply_ctx_free(gpointer data)
{
	struct reply_ctx *ctx = data;
	g_clear_object(&ctx->msg);
	g_free(ctx->id);
	g_free(ctx->sdp);
	gstreamer_webrtc_unref(ctx->webrtc);
	g_free(ctx);
}

static gboolean idle_reply(gpointer user_data)
{
	struct reply_ctx *ctx = user_data;

	g_mutex_lock(&ctx->webrtc->sessions_lock);
	struct whep_session *session = g_hash_table_lookup(ctx->webrtc->sessions, ctx->id);
	SoupServerMessage *old_pending = NULL;
	if (session) {
		session->replied = true;
		old_pending = session->pending_msg;
		session->pending_msg = NULL;
	}
	g_mutex_unlock(&ctx->webrtc->sessions_lock);
	g_clear_object(&old_pending);

	char *location = g_strdup_printf("/whep/%s", ctx->id);
	SoupMessageHeaders *headers = soup_server_message_get_response_headers(ctx->msg);
	soup_message_headers_append(headers, "Location", location);
	soup_message_headers_append(headers, "Access-Control-Allow-Origin", "*");
	soup_message_headers_append(headers, "Access-Control-Expose-Headers", "Location, Content-Type");
	soup_server_message_set_status(ctx->msg, ctx->status, NULL);
	soup_server_message_set_response(ctx->msg, "application/sdp", SOUP_MEMORY_COPY,
		ctx->sdp ? ctx->sdp : "", ctx->sdp ? strlen(ctx->sdp) : 0);
	if (ctx->webrtc->server)
		compat_soup_server_message_unpause(ctx->webrtc->server, ctx->msg);
	if (ctx->status == SOUP_STATUS_CREATED) {
		g_mutex_lock(&ctx->webrtc->sessions_lock);
		gst_master_pipeline_t *mp_ref = (ctx->webrtc->master_pipe && !ctx->webrtc->destroy_started)
			? gst_master_pipeline_ref(ctx->webrtc->master_pipe)
			: NULL;
		GstElement *pay0_ref = (ctx->webrtc->pay0 && !ctx->webrtc->destroy_started)
			? gst_object_ref(ctx->webrtc->pay0)
			: NULL;
		g_mutex_unlock(&ctx->webrtc->sessions_lock);
		if (mp_ref) {
			gst_master_pipeline_request_keyframe(mp_ref);
			gst_master_pipeline_unref(mp_ref);
		} else if (pay0_ref) {
			GstEvent *event = gst_video_event_new_upstream_force_key_unit(GST_CLOCK_TIME_NONE, TRUE, 0);
			gst_element_send_event(pay0_ref, event);
		}
		if (pay0_ref)
			gst_object_unref(pay0_ref);
	} else {
		session_teardown_async(ctx->webrtc, ctx->id);
	}
	g_free(location);

	return G_SOURCE_REMOVE;
}

struct timeout_ctx {
	struct gstreamer_webrtc *webrtc;
	char *id;
};

static void timeout_ctx_free(gpointer data)
{
	struct timeout_ctx *ctx = data;
	g_free(ctx->id);
	gstreamer_webrtc_unref(ctx->webrtc);
	g_free(ctx);
}

static gboolean answer_timeout(gpointer user_data)
{
	struct timeout_ctx *ctx = user_data;
	SoupServerMessage *msg_to_reply = NULL;
	SoupServer *server = NULL;
	bool need_teardown = false;

	g_mutex_lock(&ctx->webrtc->sessions_lock);
	struct whep_session *session = g_hash_table_lookup(ctx->webrtc->sessions, ctx->id);
	if (session) {
		session->timeout_id = 0;
		if (!session->replied) {
			session->replied = true;
			need_teardown = true;
			if (session->pending_msg) {
				msg_to_reply = session->pending_msg;
				session->pending_msg = NULL;
				server = ctx->webrtc->server;
			}
		}
	}
	g_mutex_unlock(&ctx->webrtc->sessions_lock);

	if (msg_to_reply) {
		blog(LOG_WARNING, "[obs-gstreamer] WHEP session %s: ICE gathering timed out -> 500",
			ctx->id);
		soup_server_message_set_status(msg_to_reply,
			SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL);
		compat_soup_server_message_unpause(server, msg_to_reply);
		g_object_unref(msg_to_reply);
	}
	if (need_teardown)
		session_teardown_async(ctx->webrtc, ctx->id);

	return G_SOURCE_REMOVE;
}

static void on_answer_created(GstPromise *promise, gpointer user_data);
static void on_local_description_set(GstPromise *promise, gpointer user_data);

static void on_gathering_complete(GstElement *webrtcbin, GParamSpec *pspec, gpointer user_data)
{
	struct answer_ctx *ctx = user_data;
	answer_ctx_ref(ctx);
	GstWebRTCICEGatheringState state;

	g_object_get(webrtcbin, "ice-gathering-state", &state, NULL);
	if (state != GST_WEBRTC_ICE_GATHERING_STATE_COMPLETE) {
		answer_ctx_unref(ctx);
		return;
	}

	g_signal_handlers_disconnect_by_func(webrtcbin, on_gathering_complete, user_data);

	GstWebRTCSessionDescription *local = NULL;
	g_object_get(webrtcbin, "local-description", &local, NULL);
	gchar *sdp_text = local ? gst_sdp_message_as_text(local->sdp) : NULL;
	if (local)
		gst_webrtc_session_description_free(local);

	g_mutex_lock(&ctx->webrtc->sessions_lock);
	struct whep_session *session = lookup_answer_session_locked(ctx);
	struct answer_ctx *session_ctx = NULL;
	if (!session || session->answer_ctx != ctx || session->replied || !session->pending_msg) {
		g_mutex_unlock(&ctx->webrtc->sessions_lock);
		blog(LOG_WARNING, "[obs-gstreamer] WHEP session %s: completed after timeout/cleanup",
			ctx->session_id);
		g_free(sdp_text);
		answer_ctx_unref(ctx);
		return;
	}

	blog(LOG_INFO, "[obs-gstreamer] WHEP session %s: ICE gathering complete, sending 201 answer (has_ssrc=%s, has_fmtp=%s)",
		session->id,
		(sdp_text && strstr(sdp_text, "a=ssrc:")) ? "yes" : "no",
		(sdp_text && strstr(sdp_text, "a=fmtp:")) ? "yes" : "no");
	session_ctx = session->answer_ctx;
	session->answer_ctx = NULL;

	struct reply_ctx *reply = g_new0(struct reply_ctx, 1);
	reply->webrtc = gstreamer_webrtc_ref(ctx->webrtc);
	reply->msg = g_object_ref(session->pending_msg);
	reply->id = g_strdup(session->id);
	reply->sdp = sdp_text;
	reply->status = SOUP_STATUS_CREATED;
	webrtc_idle_add(ctx->webrtc, idle_reply, reply, reply_ctx_free);
	g_mutex_unlock(&ctx->webrtc->sessions_lock);

	answer_ctx_unref(session_ctx);
	answer_ctx_unref(ctx);
}

static void on_local_description_set(GstPromise *promise, gpointer user_data)
{
	struct answer_ctx *ctx = user_data;
	answer_ctx_ref(ctx);
	gst_promise_unref(promise);

	blog(LOG_INFO, "[obs-gstreamer] WHEP session %s: local description set, waiting for ICE",
		ctx->session_id);
	g_mutex_lock(&ctx->webrtc->sessions_lock);
	struct whep_session *session = lookup_answer_session_locked(ctx);
	GstElement *webrtcbin = session && session->answer_ctx == ctx && session->webrtcbin
		? gst_object_ref(session->webrtcbin) : NULL;
	if (webrtcbin) {
		g_signal_connect_data(webrtcbin, "notify::ice-gathering-state",
			G_CALLBACK(on_gathering_complete), answer_ctx_ref(ctx),
			answer_ctx_closure_unref, 0);
	}
	g_mutex_unlock(&ctx->webrtc->sessions_lock);

	if (webrtcbin) {
		GstWebRTCICEGatheringState state;
		g_object_get(webrtcbin, "ice-gathering-state", &state, NULL);
		if (state == GST_WEBRTC_ICE_GATHERING_STATE_COMPLETE)
			on_gathering_complete(webrtcbin, NULL, ctx);
		gst_object_unref(webrtcbin);
	}
	answer_ctx_unref(ctx);
}

static void trigger_create_answer_once(struct answer_ctx *ctx, const char *reason)
{
	if (!g_atomic_int_compare_and_exchange(&ctx->answer_started, 0, 1))
		return;

	g_mutex_lock(&ctx->webrtc->sessions_lock);
	struct whep_session *session = lookup_answer_session_locked(ctx);
	if (ctx->caps_timeout_id) {
		webrtc_source_remove(ctx->webrtc, ctx->caps_timeout_id);
		ctx->caps_timeout_id = 0;
	}
	if (session && session->sinkpad && ctx->caps_notify_id) {
		g_signal_handler_disconnect(session->sinkpad, ctx->caps_notify_id);
		ctx->caps_notify_id = 0;
	}
	if (!session || session->answer_ctx != ctx || !session->webrtcbin) {
		g_mutex_unlock(&ctx->webrtc->sessions_lock);
		return;
	}
	GstElement *webrtcbin = gst_object_ref(session->webrtcbin);
	g_mutex_unlock(&ctx->webrtc->sessions_lock);

	blog(LOG_INFO, "[obs-gstreamer] WHEP session %s: creating answer (sinkpad_caps=%s)",
		ctx->session_id, reason);
	GstPromise *p = gst_promise_new_with_change_func(on_answer_created,
		answer_ctx_ref(ctx), answer_ctx_unref);
	g_signal_emit_by_name(webrtcbin, "create-answer", NULL, p);
	gst_object_unref(webrtcbin);
}

static void on_sinkpad_caps_notify(GObject *pad_obj, GParamSpec *pspec, gpointer user_data)
{
	UNUSED_PARAMETER(pspec);
	struct answer_ctx *ctx = user_data;
	if (pad_obj && gst_pad_has_current_caps(GST_PAD(pad_obj)))
		trigger_create_answer_once(ctx, "ready");
}

static gboolean on_sinkpad_caps_timeout(gpointer user_data)
{
	struct answer_ctx *ctx = user_data;
	g_mutex_lock(&ctx->webrtc->sessions_lock);
	ctx->caps_timeout_id = 0;
	g_mutex_unlock(&ctx->webrtc->sessions_lock);
	trigger_create_answer_once(ctx, "timeout");
	return G_SOURCE_REMOVE;
}

static void on_remote_description_set(GstPromise *promise, gpointer user_data)
{
	struct answer_ctx *ctx = user_data;
	answer_ctx_ref(ctx);
	const GstStructure *remote_reply = gst_promise_get_reply(promise);
	if (remote_reply) {
		gchar *reply_text = gst_structure_to_string(remote_reply);
		blog(LOG_INFO, "[obs-gstreamer] WHEP session %s: set-remote-description reply: %s",
			ctx->session_id, reply_text);
		g_free(reply_text);
	}
	gst_promise_unref(promise);

	g_mutex_lock(&ctx->webrtc->branch_lifecycle_mutex);
	g_mutex_lock(&ctx->webrtc->sessions_lock);
	struct whep_session *session = lookup_answer_session_locked(ctx);
	bool valid = !ctx->webrtc->destroy_started && session && session->answer_ctx == ctx && session->queue && session->webrtcbin;
	GstElement *queue = valid ? gst_object_ref(session->queue) : NULL;
	GstElement *errorignore = (valid && session->errorignore) ? gst_object_ref(session->errorignore) : NULL;
	GstElement *webrtcbin = valid ? gst_object_ref(session->webrtcbin) : NULL;
	bool has_caps = valid && session->sinkpad && gst_pad_has_current_caps(session->sinkpad);
	GstElement *pipe = (valid && ctx->webrtc->pipe) ? gst_object_ref(ctx->webrtc->pipe) : NULL;
	g_mutex_unlock(&ctx->webrtc->sessions_lock);
	if (!queue || !webrtcbin) {
		g_mutex_unlock(&ctx->webrtc->branch_lifecycle_mutex);
		if (queue) gst_object_unref(queue);
		if (errorignore) gst_object_unref(errorignore);
		if (webrtcbin) gst_object_unref(webrtcbin);
		if (pipe) gst_object_unref(pipe);
		answer_ctx_unref(ctx);
		return;
	}

	if (pipe) {
		GstObject *p = gst_object_get_parent(GST_OBJECT(queue));
		if (p == GST_OBJECT(pipe))
			gst_element_sync_state_with_parent(queue);
		if (p) gst_object_unref(p);
		if (errorignore) {
			p = gst_object_get_parent(GST_OBJECT(errorignore));
			if (p == GST_OBJECT(pipe))
				gst_element_sync_state_with_parent(errorignore);
			if (p) gst_object_unref(p);
		}
		p = gst_object_get_parent(GST_OBJECT(webrtcbin));
		if (p == GST_OBJECT(pipe))
			gst_element_sync_state_with_parent(webrtcbin);
		if (p) gst_object_unref(p);
	}
	g_mutex_unlock(&ctx->webrtc->branch_lifecycle_mutex);
	if (pipe) gst_object_unref(pipe);
	if (errorignore) gst_object_unref(errorignore);

	blog(LOG_INFO, "[obs-gstreamer] WHEP session %s: branch synced to PLAYING (sinkpad_caps=%s)",
		ctx->session_id, has_caps ? "ready" : "waiting");
	GArray *transceivers = NULL;
	g_signal_emit_by_name(webrtcbin, "get-transceivers", &transceivers);
	blog(LOG_INFO, "[obs-gstreamer] WHEP session %s: transceivers after offer: %u",
		ctx->session_id, transceivers ? transceivers->len : 0);
	if (transceivers)
		g_array_unref(transceivers);
	GstWebRTCSignalingState signaling_state;
	g_object_get(webrtcbin, "signaling-state", &signaling_state, NULL);
	blog(LOG_INFO, "[obs-gstreamer] WHEP session %s: signaling state before answer: %d",
		ctx->session_id, (int)signaling_state);

	if (has_caps) {
		trigger_create_answer_once(ctx, "ready");
	} else {
		g_mutex_lock(&ctx->webrtc->sessions_lock);
		session = lookup_answer_session_locked(ctx);
		GstPad *sinkpad_ref = (session && session->answer_ctx == ctx && session->sinkpad)
			? gst_object_ref(session->sinkpad) : NULL;
		if (sinkpad_ref) {
			ctx->caps_notify_id = g_signal_connect_data(
				sinkpad_ref, "notify::caps",
				G_CALLBACK(on_sinkpad_caps_notify),
				answer_ctx_ref(ctx), answer_ctx_closure_unref, 0);
		}
		g_mutex_unlock(&ctx->webrtc->sessions_lock);

		if (sinkpad_ref && gst_pad_has_current_caps(sinkpad_ref)) {
			trigger_create_answer_once(ctx, "ready");
		} else {
			GSource *source = g_timeout_source_new(400);
			g_source_set_callback(source, on_sinkpad_caps_timeout,
				answer_ctx_ref(ctx), answer_ctx_unref);
			g_mutex_lock(&ctx->webrtc->source_lock);
			GMainContext *context = ctx->webrtc->loop_context
				? g_main_context_ref(ctx->webrtc->loop_context) : NULL;
			g_mutex_unlock(&ctx->webrtc->source_lock);
			if (context) {
				g_mutex_lock(&ctx->webrtc->sessions_lock);
				if (g_atomic_int_get(&ctx->answer_started) == 0)
					ctx->caps_timeout_id = g_source_attach(source, context);
				else
					g_source_destroy(source);
				g_mutex_unlock(&ctx->webrtc->sessions_lock);
				g_main_context_unref(context);
			} else {
				g_source_destroy(source);
			}
			g_source_unref(source);
		}
		if (sinkpad_ref)
			gst_object_unref(sinkpad_ref);
	}
	gst_object_unref(queue);
	gst_object_unref(webrtcbin);
	answer_ctx_unref(ctx);
}

static void on_answer_created(GstPromise *promise, gpointer user_data)
{
	struct answer_ctx *ctx = user_data;
	answer_ctx_ref(ctx);

	const GstStructure *reply = gst_promise_get_reply(promise);
	GstWebRTCSessionDescription *answer = NULL;
	if (reply) {
		gchar *reply_text = gst_structure_to_string(reply);
		blog(LOG_DEBUG, "[obs-gstreamer] WHEP session %s: create-answer reply: %s",
			ctx->session_id, reply_text);
		g_free(reply_text);
		gst_structure_get(reply, "answer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION, &answer, NULL);
	}
	gst_promise_unref(promise);

	if (!answer) {
		blog(LOG_ERROR, "[obs-gstreamer] WHEP session %s: create-answer failed",
			ctx->session_id);
		g_mutex_lock(&ctx->webrtc->sessions_lock);
		struct whep_session *session = lookup_answer_session_locked(ctx);
		if (session && !session->replied && session->pending_msg) {
			struct reply_ctx *reply_ctx = g_new0(struct reply_ctx, 1);
			reply_ctx->webrtc = gstreamer_webrtc_ref(ctx->webrtc);
			reply_ctx->msg = g_object_ref(session->pending_msg);
			reply_ctx->id = g_strdup(session->id);
			reply_ctx->sdp = NULL;
			reply_ctx->status = SOUP_STATUS_INTERNAL_SERVER_ERROR;
			webrtc_idle_add(ctx->webrtc, idle_reply, reply_ctx, reply_ctx_free);
		}
		g_mutex_unlock(&ctx->webrtc->sessions_lock);
		answer_ctx_unref(ctx);
		return;
	}

	GstElement *webrtcbin = answer_ctx_get_webrtcbin(ctx);
	if (!webrtcbin) {
		gst_webrtc_session_description_free(answer);
		answer_ctx_unref(ctx);
		return;
	}
	GstPromise *p = gst_promise_new_with_change_func(on_local_description_set,
		answer_ctx_ref(ctx), answer_ctx_unref);
	g_signal_emit_by_name(webrtcbin, "set-local-description", answer, p);
	gst_webrtc_session_description_free(answer);
	gst_object_unref(webrtcbin);
	answer_ctx_unref(ctx);
}

// ---------------------------------------------------------------------------
// HTTP handlers
// ---------------------------------------------------------------------------

static void webrtc_branch_error_cb(gst_master_branch_t *branch, const char *error_msg, gpointer user_data);

static void whep_post(struct gstreamer_webrtc *webrtc, SoupServerMessage *msg)
{
	blog(LOG_INFO, "[obs-gstreamer] WHEP POST /whep: started");
	SoupMessageBody *body = soup_server_message_get_request_body(msg);
	gsize size = body ? body->length : 0;

	if (size == 0) {
		blog(LOG_WARNING, "[obs-gstreamer] WHEP POST: empty body -> 400");
		soup_server_message_set_status(msg, SOUP_STATUS_BAD_REQUEST, NULL);
		return;
	}

	g_mutex_lock(&webrtc->sessions_lock);
	guint count = g_hash_table_size(webrtc->sessions);
	if (count >= MAX_SESSIONS) {
		GPtrArray *snap_ids = g_ptr_array_new_with_free_func(g_free);
		GPtrArray *snap_bins = g_ptr_array_new_with_free_func(gst_object_unref);
		GHashTableIter iter;
		gpointer key, value;
		g_hash_table_iter_init(&iter, webrtc->sessions);
		while (g_hash_table_iter_next(&iter, &key, &value)) {
			struct whep_session *s = value;
			if (s->id && s->webrtcbin) {
				g_ptr_array_add(snap_ids, g_strdup(s->id));
				g_ptr_array_add(snap_bins, gst_object_ref(s->webrtcbin));
			}
		}
		g_mutex_unlock(&webrtc->sessions_lock);

		char *evict_id = NULL;
		for (guint i = 0; i < snap_ids->len; i++) {
			GstWebRTCPeerConnectionState st = GST_WEBRTC_PEER_CONNECTION_STATE_NEW;
			g_object_get((GstElement *)g_ptr_array_index(snap_bins, i), "connection-state", &st, NULL);
			if (st != GST_WEBRTC_PEER_CONNECTION_STATE_CONNECTED) {
				evict_id = g_strdup((const char *)g_ptr_array_index(snap_ids, i));
				break;
			}
		}
		if (!evict_id && snap_ids->len > 0)
			evict_id = g_strdup((const char *)g_ptr_array_index(snap_ids, 0));
		g_ptr_array_unref(snap_ids);
		g_ptr_array_unref(snap_bins);

		SoupServerMessage *evict_pending_msg = NULL;
		SoupServer *evict_server = NULL;
		struct cleanup_elements_ctx *evict_cleanup = NULL;
		g_mutex_lock(&webrtc->sessions_lock);
		struct whep_session *evict = evict_id ? g_hash_table_lookup(webrtc->sessions, evict_id) : NULL;
		if (evict) {
			blog(LOG_INFO, "[obs-gstreamer] WHEP POST: evicting stale session %s to free slot", evict->id);
			evict_pending_msg = remove_session_locked(webrtc, evict, &evict_cleanup);
			if (evict_pending_msg && webrtc->server)
				evict_server = g_object_ref(webrtc->server);
		}
		count = g_hash_table_size(webrtc->sessions);
		g_mutex_unlock(&webrtc->sessions_lock);
		g_free(evict_id);

		if (evict_cleanup)
			cleanup_elements_thread(evict_cleanup);

		if (evict_pending_msg) {
			reply_pending_msg_error(evict_server, evict_pending_msg);
			g_clear_object(&evict_server);
		}
	} else {
		g_mutex_unlock(&webrtc->sessions_lock);
	}
	if (count >= MAX_SESSIONS) {
		blog(LOG_WARNING, "[obs-gstreamer] WHEP POST: session limit reached (%d) -> 503", MAX_SESSIONS);
		soup_server_message_set_status(msg, SOUP_STATUS_SERVICE_UNAVAILABLE, NULL);
		return;
	}

	struct whep_session *session = g_new0(struct whep_session, 1);
	session->webrtc = webrtc;
	g_mutex_lock(&webrtc->sessions_lock);
	guint session_num = ++webrtc->session_counter;
	g_mutex_unlock(&webrtc->sessions_lock);
	session->id = g_strdup_printf("viewer%u", session_num);

	session->queue = gst_element_factory_make("queue", NULL);
	if (gst_master_pipeline_has_errorignore()) {
		session->errorignore = gst_element_factory_make("errorignore", NULL);
		if (session->errorignore) {
			g_object_set(session->errorignore,
				"ignore-error", TRUE,
				"ignore-notlinked", TRUE,
				"ignore-eos", TRUE,
				NULL);
		}
	}
	session->webrtcbin = gst_element_factory_make("webrtcbin", session->id);
	if (!session->queue || !session->webrtcbin) {
		blog(LOG_ERROR, "[obs-gstreamer] WHEP POST: failed to create queue/webrtcbin -> 500");
		discard_unregistered_session(webrtc, session);
		soup_server_message_set_status(msg, SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL);
		return;
	}

	g_object_set(session->queue, "leaky", 2 /* downstream */, "max-size-buffers", 64,
		"max-size-time", (guint64)(120 * GST_MSECOND), "max-size-bytes", (guint)0, NULL);
	g_object_set(session->webrtcbin, "bundle-policy", GST_WEBRTC_BUNDLE_POLICY_MAX_BUNDLE,
		"latency", (guint)0, NULL);

	const char *stun = webrtc->stun_server
		? webrtc->stun_server
		: (webrtc->settings ? obs_data_get_string(webrtc->settings, "webrtc_stun_server") : NULL);
	if (stun && stun[0])
		g_object_set(session->webrtcbin, "stun-server", stun, NULL);

	const char *turn = webrtc->turn_server
		? webrtc->turn_server
		: (webrtc->settings ? obs_data_get_string(webrtc->settings, "webrtc_turn_server") : NULL);
	if (!turn || !turn[0] || g_strcmp0(turn, "none") == 0) {
		const char *env_turn = g_getenv("OBS_WEBRTC_TURN_SERVER");
		if (env_turn && env_turn[0])
			turn = env_turn;
	}
	if (turn && turn[0] && g_strcmp0(turn, "none") != 0) {
		g_object_set(session->webrtcbin, "turn-server", turn, NULL);
		blog(LOG_INFO, "[obs-gstreamer-webrtc] WHEP session %s: configured TURN relay: %s",
			session->id, turn);
	}

	const char *ice_policy = g_getenv("OBS_WEBRTC_ICE_POLICY");
	if (ice_policy && g_ascii_strcasecmp(ice_policy, "relay") == 0) {
		g_object_set(session->webrtcbin, "ice-transport-policy",
			GST_WEBRTC_ICE_TRANSPORT_POLICY_RELAY, NULL);
		blog(LOG_INFO, "[obs-gstreamer-webrtc] WHEP session %s: ICE transport policy set to RELAY",
			session->id);
	}

	// Build the RTP branch under branch_lifecycle_mutex so webrtc->pipe cannot be detached/changed concurrently.
	g_mutex_lock(&webrtc->branch_lifecycle_mutex);
	if (!webrtc->pipe || !webrtc->tee) {
		blog(LOG_ERROR, "[obs-gstreamer] WHEP POST: pipeline/tee unavailable -> 500");
		discard_unregistered_session(webrtc, session);
		g_mutex_unlock(&webrtc->branch_lifecycle_mutex);
		soup_server_message_set_status(msg, SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL);
		return;
	}
	bool added = gst_bin_add(GST_BIN(webrtc->pipe), session->queue) &&
	             (!session->errorignore || gst_bin_add(GST_BIN(webrtc->pipe), session->errorignore)) &&
	             gst_bin_add(GST_BIN(webrtc->pipe), session->webrtcbin);
	if (!added) {
		blog(LOG_ERROR, "[obs-gstreamer] WHEP POST: failed to add viewer elements to pipeline -> 500");
		discard_unregistered_session(webrtc, session);
		g_mutex_unlock(&webrtc->branch_lifecycle_mutex);
		soup_server_message_set_status(msg, SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL);
		return;
	}

	gchar *offer_text = g_strndup(body->data, size);
	GstSDPMessage *offer_sdp = NULL;
	GstSDPResult sdp_result = gst_sdp_message_new_from_text(offer_text, &offer_sdp);
	g_free(offer_text);
	if (sdp_result != GST_SDP_OK || !offer_sdp) {
		blog(LOG_WARNING, "[obs-gstreamer] WHEP POST: invalid SDP offer -> 400");
		discard_unregistered_session(webrtc, session);
		g_mutex_unlock(&webrtc->branch_lifecycle_mutex);
		soup_server_message_set_status(msg, SOUP_STATUS_BAD_REQUEST, NULL);
		return;
	}
	// Find the viewer's offered RTP payload type and profile-level-id for H264 / H265
	int matched_pt = 96;
	char matched_profile_level_id[16] = {0};
	const char *want_enc = webrtc->is_h265 ? "H265" : "H264";
	guint n_medias = gst_sdp_message_medias_len(offer_sdp);
	for (guint mi = 0; mi < n_medias; mi++) {
		const GstSDPMedia *media = gst_sdp_message_get_media(offer_sdp, mi);
		if (!media || g_strcmp0(gst_sdp_media_get_media(media), "video") != 0)
			continue;
		int first_match_pt = 0;
		char first_plid[16] = {0};
		int pm1_match_pt = 0;
		char pm1_plid[16] = {0};
		int base_pm1_pt = 0;
		char base_pm1_plid[16] = {0};
		int cbase_pm1_pt = 0;
		char cbase_pm1_plid[16] = {0};

		guint n_attrs = gst_sdp_media_attributes_len(media);
		for (guint ai = 0; ai < n_attrs; ai++) {
			const GstSDPAttribute *attr = gst_sdp_media_get_attribute(media, ai);
			if (!attr || !attr->key || !attr->value)
				continue;
			if (g_ascii_strcasecmp(attr->key, "rtpmap") == 0) {
				int pt = 0;
				char codec_buf[64] = {0};
				if (sscanf(attr->value, "%d %63[^/]", &pt, codec_buf) == 2 &&
				    pt > 0 && g_ascii_strcasecmp(codec_buf, want_enc) == 0) {
					if (!first_match_pt)
						first_match_pt = pt;
					for (guint fi = 0; fi < n_attrs; fi++) {
						const GstSDPAttribute *fa = gst_sdp_media_get_attribute(media, fi);
						if (!fa || !fa->key || !fa->value ||
						    g_ascii_strcasecmp(fa->key, "fmtp") != 0)
							continue;
						int fmtp_pt = 0;
						if (sscanf(fa->value, "%d ", &fmtp_pt) == 1 && fmtp_pt == pt) {
							char plid[16] = {0};
							const char *plid_pos = strstr(fa->value, "profile-level-id=");
							if (plid_pos) {
								sscanf(plid_pos + 17, "%15[^; \r\n]", plid);
							}
							if (!first_plid[0] && plid[0])
								g_strlcpy(first_plid, plid, sizeof(first_plid));

							bool is_pm0 = strstr(fa->value, "packetization-mode=0") != NULL;
							if (!is_pm0) {
								if (!pm1_match_pt) {
									pm1_match_pt = pt;
									g_strlcpy(pm1_plid, plid, sizeof(pm1_plid));
								}
								if (g_ascii_strncasecmp(plid, "42e0", 4) == 0) {
									if (!cbase_pm1_pt) {
										cbase_pm1_pt = pt;
										g_strlcpy(cbase_pm1_plid, plid, sizeof(cbase_pm1_plid));
									}
								} else if (g_ascii_strncasecmp(plid, "4200", 4) == 0 ||
								           g_ascii_strncasecmp(plid, "42c0", 4) == 0) {
									if (!base_pm1_pt) {
										base_pm1_pt = pt;
										g_strlcpy(base_pm1_plid, plid, sizeof(base_pm1_plid));
									}
								}
							}
						}
					}
				}
			}
		}
		if (cbase_pm1_pt > 0) {
			matched_pt = cbase_pm1_pt;
			g_strlcpy(matched_profile_level_id, cbase_pm1_plid, sizeof(matched_profile_level_id));
		} else if (base_pm1_pt > 0) {
			matched_pt = base_pm1_pt;
			g_strlcpy(matched_profile_level_id, base_pm1_plid, sizeof(matched_profile_level_id));
		} else if (pm1_match_pt > 0) {
			matched_pt = pm1_match_pt;
			g_strlcpy(matched_profile_level_id, pm1_plid, sizeof(matched_profile_level_id));
		} else if (first_match_pt > 0) {
			matched_pt = first_match_pt;
			g_strlcpy(matched_profile_level_id, first_plid, sizeof(matched_profile_level_id));
		}
		break;
	}
	session->rtp_counter.label = session->id;
	session->rtp_counter.target_pt = matched_pt;
	g_strlcpy(session->rtp_counter.profile_level_id, matched_profile_level_id,
		sizeof(session->rtp_counter.profile_level_id));
	blog(LOG_INFO, "[obs-gstreamer-webrtc] WHEP session %s: matched %s RTP payload type pt=%d (profile-level-id=%s)",
		session->id, want_enc, matched_pt,
		matched_profile_level_id[0] ? matched_profile_level_id : "default");

	GstWebRTCSessionDescription *offer =
		gst_webrtc_session_description_new(GST_WEBRTC_SDP_TYPE_OFFER, offer_sdp);
	if (!offer) {
		gst_sdp_message_free(offer_sdp);
		discard_unregistered_session(webrtc, session);
		g_mutex_unlock(&webrtc->branch_lifecycle_mutex);
		soup_server_message_set_status(msg, SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL);
		return;
	}

	session->sinkpad = gst_element_request_pad_simple(session->webrtcbin, "sink_%u");
	if (!session->sinkpad) {
		blog(LOG_ERROR, "[obs-gstreamer] WHEP POST: failed to request webrtcbin sink pad -> 500");
		gst_webrtc_session_description_free(offer);
		discard_unregistered_session(webrtc, session);
		g_mutex_unlock(&webrtc->branch_lifecycle_mutex);
		soup_server_message_set_status(msg, SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL);
		return;
	}
	GstWebRTCRTPTransceiver *transceiver = NULL;
	g_object_get(session->sinkpad, "transceiver", &transceiver, NULL);
	if (transceiver) {
		gchar *rtp_caps_str = g_strdup_printf(
			"application/x-rtp,media=video,encoding-name=%s,clock-rate=90000,payload=%d",
			want_enc, matched_pt);
		GstCaps *codec_caps = gst_caps_from_string(rtp_caps_str);
		g_free(rtp_caps_str);
		g_object_set(transceiver, "direction",
			GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_SENDONLY,
			"codec-preferences", codec_caps, NULL);
		gst_caps_unref(codec_caps);
		gst_object_unref(transceiver);
	}
	GstPad *queue_src = gst_element_get_static_pad(session->queue, "src");
	if (queue_src) {
		session->rtp_probe_id = gst_pad_add_probe(queue_src,
			GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
			rtp_packet_probe, &session->rtp_counter, NULL);
	}
	bool inner_linked = false;
	if (queue_src) {
		if (session->errorignore) {
			GstPad *ei_sink = gst_element_get_static_pad(session->errorignore, "sink");
			GstPad *ei_src = gst_element_get_static_pad(session->errorignore, "src");
			if (ei_sink && ei_src &&
			    gst_pad_link(queue_src, ei_sink) == GST_PAD_LINK_OK &&
			    gst_pad_link(ei_src, session->sinkpad) == GST_PAD_LINK_OK) {
				inner_linked = true;
			}
			if (ei_sink) gst_object_unref(ei_sink);
			if (ei_src) gst_object_unref(ei_src);
		} else {
			inner_linked = (gst_pad_link(queue_src, session->sinkpad) == GST_PAD_LINK_OK);
		}
		gst_object_unref(queue_src);
	}
	if (!inner_linked) {
		blog(LOG_ERROR, "[obs-gstreamer] WHEP POST: failed to link viewer RTP branch -> 500");
		gst_webrtc_session_description_free(offer);
		discard_unregistered_session(webrtc, session);
		g_mutex_unlock(&webrtc->branch_lifecycle_mutex);
		soup_server_message_set_status(msg, SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL);
		return;
	}

	g_mutex_lock(&webrtc->sessions_lock);
	bool branch_live = webrtc->owns_pipeline || (webrtc->master_branch != NULL);
	g_mutex_unlock(&webrtc->sessions_lock);

	/* Sync viewer elements BEFORE linking to a live tee to avoid GST_FLOW_FLUSHING on neighbors */
	if (branch_live) {
		bool synced = gst_element_sync_state_with_parent(session->queue) &&
		              (!session->errorignore || gst_element_sync_state_with_parent(session->errorignore)) &&
		              gst_element_sync_state_with_parent(session->webrtcbin);
		if (!synced) {
			blog(LOG_ERROR, "[obs-gstreamer] WHEP POST: failed to sync viewer branch -> 500");
			gst_webrtc_session_description_free(offer);
			discard_unregistered_session(webrtc, session);
			g_mutex_unlock(&webrtc->branch_lifecycle_mutex);
			soup_server_message_set_status(msg, SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL);
			return;
		}
		blog(LOG_INFO, "[obs-gstreamer] WHEP POST %s: branch synced before linking to live tee", session->id);
	}

	session->tee_pad = gst_element_request_pad_simple(webrtc->tee, "src_%u");
	GstPad *queue_sink = gst_element_get_static_pad(session->queue, "sink");
	if (!session->tee_pad || !queue_sink ||
	    gst_pad_link(session->tee_pad, queue_sink) != GST_PAD_LINK_OK) {
		if (queue_sink) gst_object_unref(queue_sink);
		blog(LOG_ERROR, "[obs-gstreamer] WHEP POST: failed to link tee -> viewer queue -> 500");
		gst_webrtc_session_description_free(offer);
		discard_unregistered_session(webrtc, session);
		g_mutex_unlock(&webrtc->branch_lifecycle_mutex);
		soup_server_message_set_status(msg, SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL);
		return;
	}
	gst_object_unref(queue_sink);
	blog(LOG_INFO, "[obs-gstreamer] WHEP POST %s: RTP branch linked before offer", session->id);

	g_mutex_lock(&webrtc->sessions_lock);
	g_hash_table_insert(webrtc->sessions, g_strdup(session->id), session);
	guint new_count = g_hash_table_size(webrtc->sessions);
	bool need_attach = (webrtc->master_pipe != NULL && webrtc->master_branch == NULL && webrtc->active);
	gst_master_pipeline_t *master_pipe = webrtc->master_pipe;
	g_mutex_unlock(&webrtc->sessions_lock);

	g_signal_connect_data(session->webrtcbin, "notify::connection-state",
		G_CALLBACK(webrtcbin_connection_state_changed), gstreamer_webrtc_ref(webrtc),
		gstreamer_webrtc_closure_unref, 0);

	if (need_attach && master_pipe) {
		blog(LOG_INFO, "[obs-gstreamer-webrtc] WebRTC viewer '%s' connected (viewers=%u): attaching '%s' directly to master hub_tee",
			session->id, new_count, webrtc->name ? webrtc->name : "WebRTC");
		gst_master_branch_t *new_branch = gst_master_pipeline_attach_branch_with_error_cb(
			master_pipe, webrtc->pipe, webrtc->name ? webrtc->name : "WebRTC", true,
			webrtc_branch_error_cb, gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_unref);
		g_mutex_lock(&webrtc->sessions_lock);
		if (!new_branch) {
			g_hash_table_steal(webrtc->sessions, session->id);
			g_mutex_unlock(&webrtc->sessions_lock);
			blog(LOG_ERROR, "[obs-gstreamer-webrtc] WHEP POST %s: failed to attach branch to master hub_tee -> 500",
				session->id);
			if (session->webrtcbin)
				g_signal_handlers_disconnect_by_data(session->webrtcbin, webrtc);
			gst_webrtc_session_description_free(offer);
			discard_unregistered_session(webrtc, session);
			g_mutex_unlock(&webrtc->branch_lifecycle_mutex);
			soup_server_message_set_status(msg, SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL);
			return;
		}
		if (!webrtc->active || g_hash_table_size(webrtc->sessions) == 0 || webrtc->master_branch != NULL) {
			g_mutex_unlock(&webrtc->sessions_lock);
			gst_master_pipeline_detach_branch(master_pipe, new_branch);
		} else {
			webrtc->master_branch = new_branch;
			g_mutex_unlock(&webrtc->sessions_lock);
		}
	} else if (master_pipe) {
		blog(LOG_INFO, "[obs-gstreamer-webrtc] WebRTC viewer '%s' connected (total viewers=%u)",
			session->id, new_count);
		gst_master_pipeline_request_keyframe(master_pipe);
	} else if (webrtc->pay0) {
		// Ask the encoder for a keyframe so late joiners get picture quickly.
		GstEvent *event = gst_video_event_new_upstream_force_key_unit(
			GST_CLOCK_TIME_NONE, TRUE, 0);
		gst_element_send_event(webrtc->pay0, event);
	}

	g_mutex_unlock(&webrtc->branch_lifecycle_mutex);

	blog(LOG_INFO, "[obs-gstreamer] WHEP POST %s: branch added, negotiating", session->id);

	// Negotiate: offer -> answer.
	blog(LOG_INFO, "[obs-gstreamer] WHEP POST: offer parsed (%u bytes), starting negotiation", (guint)size);

	struct answer_ctx *ctx = g_new0(struct answer_ctx, 1);
	g_atomic_ref_count_init(&ctx->ref_count);
	ctx->webrtc = gstreamer_webrtc_ref(webrtc);
	ctx->session_id = g_strdup(session->id);

	struct timeout_ctx *tctx = g_new0(struct timeout_ctx, 1);
	tctx->webrtc = gstreamer_webrtc_ref(webrtc);
	tctx->id = g_strdup(ctx->session_id);
	g_mutex_lock(&webrtc->sessions_lock);
	session = g_hash_table_lookup(webrtc->sessions, ctx->session_id);
	GstElement *session_webrtcbin = session && session->webrtcbin
		? gst_object_ref(session->webrtcbin) : NULL;
	bool tctx_consumed = false;
	if (session_webrtcbin) {
		tctx_consumed = true;
		guint timeout_id = webrtc_timeout_add_seconds(
			webrtc, ANSWER_TIMEOUT_SECONDS, answer_timeout, tctx, timeout_ctx_free);
		if (timeout_id != 0) {
			session->answer_ctx = answer_ctx_ref(ctx);
			session->pending_msg = g_object_ref(msg);
			session->timeout_id = timeout_id;
			compat_soup_server_message_pause(webrtc->server, msg);
		} else {
			g_object_unref(session_webrtcbin);
			session_webrtcbin = NULL;
		}
	}
	g_mutex_unlock(&webrtc->sessions_lock);
	if (!session_webrtcbin) {
		if (!tctx_consumed)
			timeout_ctx_free(tctx);
		struct cleanup_elements_ctx *fail_cleanup = NULL;
		SoupServerMessage *fail_pending = NULL;
		SoupServer *fail_server = NULL;
		bool check_detach = false;
		g_mutex_lock(&webrtc->sessions_lock);
		struct whep_session *stale = g_hash_table_lookup(webrtc->sessions, ctx->session_id);
		if (stale) {
			fail_pending = remove_session_locked(webrtc, stale, &fail_cleanup);
			if (fail_pending && webrtc->server)
				fail_server = g_object_ref(webrtc->server);
			check_detach = (g_hash_table_size(webrtc->sessions) == 0 && webrtc->master_branch != NULL);
		}
		g_mutex_unlock(&webrtc->sessions_lock);
		if (fail_cleanup)
			cleanup_elements_thread(fail_cleanup);
		if (fail_pending) {
			reply_pending_msg_error(fail_server, fail_pending);
			g_clear_object(&fail_server);
		}
		if (check_detach)
			detach_master_branch_if_idle(webrtc);
		answer_ctx_unref(ctx);
		gst_webrtc_session_description_free(offer);
		soup_server_message_set_status(msg, SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL);
		return;
	}

	GstPromise *promise = gst_promise_new_with_change_func(on_remote_description_set,
		answer_ctx_ref(ctx), answer_ctx_unref);
	g_signal_emit_by_name(session_webrtcbin, "set-remote-description", offer, promise);
	gst_webrtc_session_description_free(offer);
	blog(LOG_INFO, "[obs-gstreamer] WebRTC session %s negotiating (%u active)",
		ctx->session_id, new_count);
	gst_object_unref(session_webrtcbin);
	answer_ctx_unref(ctx);
}

static void whep_delete(struct gstreamer_webrtc *webrtc, SoupServerMessage *msg, const char *path)
{
	blog(LOG_INFO, "[obs-gstreamer] WHEP DELETE %s: started", path);
	const char *id = path + strlen("/whep/");
	while (*id == '/')
		id++;

	bool check_detach = false;
	SoupServerMessage *pending_msg = NULL;
	SoupServer *server = NULL;

	struct cleanup_elements_ctx *deferred_cleanup = NULL;
	g_mutex_lock(&webrtc->sessions_lock);
	struct whep_session *session = g_hash_table_lookup(webrtc->sessions, id);
	if (!session) {
		g_mutex_unlock(&webrtc->sessions_lock);
		soup_server_message_set_status(msg, SOUP_STATUS_NOT_FOUND, NULL);
		return;
	}

	pending_msg = remove_session_locked(webrtc, session, &deferred_cleanup);
	if (pending_msg && webrtc->server)
		server = g_object_ref(webrtc->server);
	guint remaining = g_hash_table_size(webrtc->sessions);
	blog(LOG_INFO, "[obs-gstreamer-webrtc] WebRTC viewer '%s' disconnected (remaining=%u)",
		id, remaining);
	check_detach = (remaining == 0 && webrtc->master_branch != NULL);
	g_mutex_unlock(&webrtc->sessions_lock);

	if (deferred_cleanup)
		cleanup_elements_thread(deferred_cleanup);

	if (pending_msg) {
		reply_pending_msg_error(server, pending_msg);
		g_clear_object(&server);
	}

	if (check_detach)
		detach_master_branch_if_idle(webrtc);

	SoupMessageHeaders *headers = soup_server_message_get_response_headers(msg);
	soup_message_headers_append(headers, "Access-Control-Allow-Origin", "*");
	soup_server_message_set_status(msg, SOUP_STATUS_OK, NULL);
}

static void whep_handler(SoupServer *server, SoupServerMessage *msg, const char *path,
	GHashTable *query, gpointer user_data)
{
	struct gstreamer_webrtc *webrtc = user_data;

	if (g_strcmp0(soup_server_message_get_method(msg), "OPTIONS") == 0) {
		SoupMessageHeaders *headers = soup_server_message_get_response_headers(msg);
		soup_message_headers_append(headers, "Access-Control-Allow-Origin", "*");
		soup_message_headers_append(headers, "Access-Control-Allow-Methods", "POST, DELETE, OPTIONS");
		soup_message_headers_append(headers, "Access-Control-Allow-Headers", "Content-Type, Accept");
		soup_message_headers_append(headers, "Access-Control-Expose-Headers", "Location, Content-Type");
		soup_server_message_set_status(msg, SOUP_STATUS_NO_CONTENT, NULL);
	} else if (g_strcmp0(soup_server_message_get_method(msg), "POST") == 0) {
		whep_post(webrtc, msg);
	} else if (g_strcmp0(soup_server_message_get_method(msg), "DELETE") == 0) {
		whep_delete(webrtc, msg, path);
	} else {
		soup_server_message_set_status(msg, SOUP_STATUS_METHOD_NOT_ALLOWED, NULL);
	}
}

static void static_file_handler(SoupServer *server, SoupServerMessage *msg, const char *path,
	GHashTable *query, gpointer user_data)
{
	struct gstreamer_webrtc *webrtc = user_data;
	blog(LOG_INFO, "[obs-gstreamer-webrtc] HTTP %s %s", soup_server_message_get_method(msg), path);

	const char *method = soup_server_message_get_method(msg);
	if (g_strcmp0(method, "GET") != 0 && g_strcmp0(method, "HEAD") != 0) {
		soup_server_message_set_status(msg, SOUP_STATUS_METHOD_NOT_ALLOWED, NULL);
		return;
	}

	const char *rel = path;
	while (*rel == '/')
		rel++;
	if (!rel[0])
		rel = "index.html";

	char *file = g_build_filename(webrtc->web_root, rel, NULL);
	char *canonical = NULL;
	char *real_root = NULL;
#ifdef _WIN32
	char full_file[MAX_PATH];
	char full_root[MAX_PATH];
	if (_fullpath(full_file, file, sizeof(full_file)))
		canonical = g_strdup(full_file);
	if (_fullpath(full_root, webrtc->web_root, sizeof(full_root)))
		real_root = g_strdup(full_root);
#else
	char *rp_file = realpath(file, NULL);
	if (rp_file) {
		canonical = g_strdup(rp_file);
		free(rp_file);
	}
	char *rp_root = realpath(webrtc->web_root, NULL);
	if (rp_root) {
		real_root = g_strdup(rp_root);
		free(rp_root);
	}
#endif
	if (!canonical)
		canonical = g_canonicalize_filename(file, webrtc->web_root);
	if (!real_root)
		real_root = g_canonicalize_filename(webrtc->web_root, NULL);
	g_free(file);

	gboolean ok = FALSE;
	char *contents = NULL;
	gsize length = 0;
	GError *err = NULL;

	size_t root_len = strlen(real_root);
	while (root_len > 1 && (real_root[root_len - 1] == '/' || real_root[root_len - 1] == '\\'))
		root_len--;
#ifdef _WIN32
	bool prefix_match = (g_ascii_strncasecmp(canonical, real_root, root_len) == 0);
#else
	bool prefix_match = (strncmp(canonical, real_root, root_len) == 0);
#endif
	bool in_root = prefix_match &&
		(canonical[root_len] == '\0' || canonical[root_len] == '/' || canonical[root_len] == '\\');
	g_free(real_root);
	if (in_root && g_file_test(canonical, G_FILE_TEST_IS_REGULAR)) {
		ok = g_file_get_contents(canonical, &contents, &length, &err);
	}

	if (!ok) {
		soup_server_message_set_status(msg, SOUP_STATUS_NOT_FOUND, NULL);
		if (err)
			g_error_free(err);
		g_free(canonical);
		return;
	}

	char *basename = g_path_get_basename(canonical);
	char *content_type = g_content_type_guess(basename, NULL, 0, NULL);
	char *mime = content_type ? g_content_type_get_mime_type(content_type) : NULL;
	soup_server_message_set_response(msg, mime ? mime : "application/octet-stream",
		SOUP_MEMORY_TAKE, contents, length);
	soup_server_message_set_status(msg, SOUP_STATUS_OK, NULL);

	g_free(mime);
	g_free(content_type);
	g_free(basename);
	g_free(canonical);
}

// ---------------------------------------------------------------------------
// Web root seeding
// ---------------------------------------------------------------------------

static void seed_web_root(const char *root)
{
	if (g_mkdir_with_parents(root, 0755) != 0) {
		blog(LOG_WARNING, "[obs-gstreamer] failed to create web root %s", root);
		return;
	}

	const char *seed_ver = "4";
	char *ver_file = g_build_filename(root, ".seed_version", NULL);
	char *cur_ver = NULL;
	gboolean need_upgrade = TRUE;
	if (g_file_get_contents(ver_file, &cur_ver, NULL, NULL)) {
		if (cur_ver && g_str_has_prefix(cur_ver, seed_ver))
			need_upgrade = FALSE;
		g_free(cur_ver);
	}

	const char *names[] = { "index.html", "style.css", "app.js" };
	const char *bodies[] = { default_index_html, default_style_css, default_app_js };

	for (int i = 0; i < (int)G_N_ELEMENTS(names); i++) {
		char *file = g_build_filename(root, names[i], NULL);
		if (need_upgrade || !g_file_test(file, G_FILE_TEST_EXISTS)) {
			GError *e = NULL;
			g_file_set_contents(file, bodies[i], -1, &e);
			if (e) {
				blog(LOG_WARNING, "[obs-gstreamer] failed to seed %s: %s",
					file, e->message);
				g_error_free(e);
			}
		}
		g_free(file);
	}

	if (need_upgrade) {
		g_file_set_contents(ver_file, seed_ver, -1, NULL);
	}
	g_free(ver_file);
}

// ---------------------------------------------------------------------------
// Bus callback
// ---------------------------------------------------------------------------

static gboolean bus_callback(GstBus *bus, GstMessage *message, gpointer user_data)
{
	const char *src_name = GST_MESSAGE_SRC_NAME(message);

	switch (GST_MESSAGE_TYPE(message)) {
	case GST_MESSAGE_ERROR: {
		GError *err = NULL;
		gchar *debug = NULL;
		gst_message_parse_error(message, &err, &debug);
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] [%s] ERROR: %s (debug: %s)",
			src_name ? src_name : "pipeline",
			err ? err->message : "unknown error",
			debug ? debug : "none");
		if (err) g_error_free(err);
		g_free(debug);
		break;
	}
	case GST_MESSAGE_WARNING: {
		GError *err = NULL;
		gchar *debug = NULL;
		gst_message_parse_warning(message, &err, &debug);
		blog(LOG_WARNING, "[obs-gstreamer-webrtc] [%s] WARNING: %s (debug: %s)",
			src_name ? src_name : "pipeline",
			err ? err->message : "unknown warning",
			debug ? debug : "none");
		if (err) g_error_free(err);
		g_free(debug);
		break;
	}
	default:
		break;
	}
	return TRUE;
}

// ---------------------------------------------------------------------------
// Public interface
// ---------------------------------------------------------------------------

static gint g_webrtc_bin_seq = 0;

static void webrtc_branch_error_cb(gst_master_branch_t *branch, const char *error_msg, gpointer user_data)
{
	struct gstreamer_webrtc *webrtc = user_data;
	if (!webrtc || !branch) return;

	blog(LOG_ERROR, "[obs-gstreamer-webrtc] Branch '%s' isolated after error: %s (master unaffected)",
		webrtc->name ? webrtc->name : "WebRTC",
		error_msg ? error_msg : "unknown error");

	g_mutex_lock(&webrtc->branch_lifecycle_mutex);
	g_mutex_lock(&webrtc->sessions_lock);
	gst_master_branch_t *to_drop = NULL;
	GPtrArray *pending_msgs = g_ptr_array_new();
	GPtrArray *deferred_cleanups = g_ptr_array_new();
	SoupServer *server_ref = NULL;
	if (webrtc->master_branch == branch) {
		to_drop = webrtc->master_branch;
		webrtc->master_branch = NULL;
		if (webrtc->server)
			server_ref = g_object_ref(webrtc->server);
		while (webrtc->sessions && g_hash_table_size(webrtc->sessions) > 0) {
			GHashTableIter iter;
			gpointer key, value;
			g_hash_table_iter_init(&iter, webrtc->sessions);
			if (!g_hash_table_iter_next(&iter, &key, &value))
				break;
			struct cleanup_elements_ctx *dc = NULL;
			SoupServerMessage *pmsg = remove_session_locked(webrtc, value, &dc);
			if (pmsg)
				g_ptr_array_add(pending_msgs, pmsg);
			if (dc)
				g_ptr_array_add(deferred_cleanups, dc);
		}
	}
	g_mutex_unlock(&webrtc->sessions_lock);
	g_mutex_unlock(&webrtc->branch_lifecycle_mutex);

	for (guint i = 0; i < deferred_cleanups->len; i++)
		cleanup_elements_thread(g_ptr_array_index(deferred_cleanups, i));
	g_ptr_array_unref(deferred_cleanups);

	for (guint i = 0; i < pending_msgs->len; i++)
		reply_pending_msg_error(server_ref, (SoupServerMessage *)g_ptr_array_index(pending_msgs, i));
	g_ptr_array_unref(pending_msgs);
	g_clear_object(&server_ref);

	if (to_drop)
		gst_master_pipeline_detach_branch(NULL, to_drop);
}

struct gstreamer_webrtc *gst_webrtc_branch_start(gst_master_pipeline_t *master_pipe,
						 const char *name,
						 const char *http_port,
						 const char *stun_server,
						 const char *turn_server,
						 const char *web_root,
						 const char *encoder_type)
{
	UNUSED_PARAMETER(encoder_type);
	if (!master_pipe) {
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] Cannot start WebRTC branch '%s': master_pipe is NULL",
			name ? name : "unnamed");
		return NULL;
	}

	struct gstreamer_webrtc *webrtc = g_new0(struct gstreamer_webrtc, 1);
	g_atomic_ref_count_init(&webrtc->ref_count);
	webrtc->name = g_strdup(name && name[0] ? name : "WebRTC");
	webrtc->stun_server = (stun_server && stun_server[0]) ? g_strdup(stun_server) : NULL;
	webrtc->turn_server = (turn_server && turn_server[0]) ? g_strdup(turn_server) : NULL;
	webrtc->master_pipe = gst_master_pipeline_ref(master_pipe);
	webrtc->master_branch = NULL;
	webrtc->owns_pipeline = false;
	webrtc->active = true;
	webrtc->sessions = g_hash_table_new(g_str_hash, g_str_equal);
	g_mutex_init(&webrtc->branch_lifecycle_mutex);
	g_mutex_init(&webrtc->teardown_mutex);
	g_cond_init(&webrtc->teardown_cond);
	g_mutex_init(&webrtc->sessions_lock);
	g_mutex_init(&webrtc->source_lock);

	const char *port = (http_port && http_port[0]) ? http_port : "8888";

	if (!web_root || !web_root[0]) {
		webrtc->web_root = g_build_filename(g_get_user_data_dir(), "obs-gstreamer",
			"webrtc", NULL);
	} else {
		webrtc->web_root = g_strdup(web_root);
	}
	seed_web_root(webrtc->web_root);
	blog(LOG_INFO, "[obs-gstreamer-webrtc] WebRTC web root: %s", webrtc->web_root);

	const char *pipe_codec = gst_master_pipeline_get_codec(master_pipe);
	webrtc->is_h265 = (pipe_codec && g_strcmp0(pipe_codec, "h265") == 0) ||
	                  (encoder_type && (strstr(encoder_type, "h265") || strstr(encoder_type, "hevc")));

	const char *ei_frag = gst_master_pipeline_has_errorignore()
		? "errorignore ignore-error=true ignore-notlinked=true ignore-eos=true ! "
		: "";
	gchar *launch = webrtc->is_h265
		? g_strdup_printf(
			"queue name=webrtc_in_q leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=0 "
			"! %svideo/x-h265, stream-format=byte-stream, alignment=au "
			"! rtph265pay name=pay0 config-interval=-1 mtu=1200 aggregate-mode=zero-latency "
			"! tee name=t allow-not-linked=true "
			"t. ! queue leaky=downstream max-size-buffers=1 ! fakesink sync=false async=false",
			ei_frag)
		: g_strdup_printf(
			"queue name=webrtc_in_q leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=0 "
			"! %svideo/x-h264, stream-format=byte-stream, alignment=au "
			"! rtph264pay name=pay0 config-interval=-1 mtu=1200 aggregate-mode=zero-latency "
			"! tee name=t allow-not-linked=true "
			"t. ! queue leaky=downstream max-size-buffers=1 ! fakesink sync=false async=false",
			ei_frag);

	GError *err = NULL;
	webrtc->pipe = gst_parse_bin_from_description(launch, TRUE, &err);
	g_free(launch);
	if (err || !webrtc->pipe) {
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] Failed to create WebRTC branch bin for '%s': %s",
			webrtc->name, err ? err->message : "unknown error");
		if (err)
			g_error_free(err);
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}
	gchar *bin_name = g_strdup_printf("hub_webrtc_bin_%d", g_atomic_int_add(&g_webrtc_bin_seq, 1) + 1);
	gst_element_set_name(webrtc->pipe, bin_name);
	g_free(bin_name);
	gst_object_ref_sink(webrtc->pipe);

	webrtc->tee = gst_bin_get_by_name(GST_BIN(webrtc->pipe), "t");
	webrtc->pay0 = gst_bin_get_by_name(GST_BIN(webrtc->pipe), "pay0");
	webrtc->pay_counter.label = "payloader";
	if (webrtc->pay0) {
		GstPad *pay_src = gst_element_get_static_pad(webrtc->pay0, "src");
		if (pay_src) {
			webrtc->pay_probe_id = gst_pad_add_probe(pay_src, GST_PAD_PROBE_TYPE_BUFFER, rtp_packet_probe,
				&webrtc->pay_counter, NULL);
			gst_object_unref(pay_src);
		}
	}

	webrtc->loop_context = g_main_context_new();
	webrtc->loop = g_main_loop_new(webrtc->loop_context, FALSE);

	g_main_context_push_thread_default(webrtc->loop_context);
#if !SOUP_CHECK_VERSION(3, 0, 0)
	webrtc->server = soup_server_new(SOUP_SERVER_ASYNC_CONTEXT, webrtc->loop_context, NULL);
#else
	webrtc->server = soup_server_new(NULL, NULL);
#endif
	GError *listen_err = NULL;
	int port_num = port ? atoi(port) : 8888;
	if (port_num <= 0 || port_num > 65535)
		port_num = 8888;
	if (!soup_server_listen_all(webrtc->server, port_num, 0, &listen_err)) {
		g_clear_error(&listen_err);
		if (!soup_server_listen_local(webrtc->server, port_num, 0, &listen_err)) {
			g_main_context_pop_thread_default(webrtc->loop_context);
			blog(LOG_ERROR, "[obs-gstreamer-webrtc] Failed to listen on HTTP port %s: %s",
				port, listen_err ? listen_err->message : "unknown error");
			if (listen_err)
				g_error_free(listen_err);
			gstreamer_webrtc_destroy(webrtc);
			return NULL;
		}
	}

	soup_server_add_handler(webrtc->server, "/whep", whep_handler,
		gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_unref);
	soup_server_add_handler(webrtc->server, NULL, static_file_handler,
		gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_unref);
	g_main_context_pop_thread_default(webrtc->loop_context);

	GError *thread_err = NULL;
	webrtc->loop_thread = g_thread_try_new("obs_gst_webrtc_loop", webrtc_loop_thread_func, webrtc, &thread_err);
	if (!webrtc->loop_thread) {
		blog(LOG_ERROR, "[obs-gstreamer-webrtc] Failed to spawn WebRTC event loop thread for '%s': %s",
			webrtc->name, (thread_err && thread_err->message) ? thread_err->message : "unknown");
		if (thread_err) g_error_free(thread_err);
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}

	blog(LOG_INFO, "[obs-gstreamer-webrtc] WebRTC branch ready on http://0.0.0.0:%s/ (name='%s', single pipeline hub_tee, waiting for viewer connection)",
		port, webrtc->name);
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

	struct gstreamer_webrtc *webrtc = g_new0(struct gstreamer_webrtc, 1);
	g_atomic_ref_count_init(&webrtc->ref_count);
	webrtc->output = output;
	webrtc->settings = settings;
	webrtc->ovi = *ovi;
	webrtc->name = g_strdup(output ? obs_output_get_name(output) : "WebRTC");
	const char *stun = settings ? obs_data_get_string(settings, "webrtc_stun_server") : NULL;
	webrtc->stun_server = (stun && stun[0]) ? g_strdup(stun) : NULL;
	const char *turn = settings ? obs_data_get_string(settings, "webrtc_turn_server") : NULL;
	webrtc->turn_server = (turn && turn[0]) ? g_strdup(turn) : NULL;
	webrtc->active = true;
	webrtc->owns_pipeline = true;
	webrtc->sessions = g_hash_table_new(g_str_hash, g_str_equal);
	g_mutex_init(&webrtc->branch_lifecycle_mutex);
	g_mutex_init(&webrtc->teardown_mutex);
	g_cond_init(&webrtc->teardown_cond);
	g_mutex_init(&webrtc->sessions_lock);
	g_mutex_init(&webrtc->source_lock);

	const char *port = obs_data_get_string(settings, "webrtc_http_port");
	if (!port || !port[0])
		port = "8888";

	const char *root = obs_data_get_string(settings, "webrtc_web_root");
	if (!root || !root[0]) {
		webrtc->web_root = g_build_filename(g_get_user_data_dir(), "obs-gstreamer",
			"webrtc", NULL);
	} else {
		webrtc->web_root = g_strdup(root);
	}
	seed_web_root(webrtc->web_root);
	blog(LOG_INFO, "[obs-gstreamer] WebRTC web root: %s", webrtc->web_root);

	int fps = ovi->fps_den > 0 ? ovi->fps_num / ovi->fps_den : 30;
	if (fps <= 0)
		fps = 30;

	char *launch = g_strdup_printf(
		"appsrc name=appsrc_video is-live=true format=GST_FORMAT_TIME do-timestamp=true block=false max-buffers=1 leaky-type=downstream "
		"! queue leaky=downstream max-size-buffers=2 max-size-bytes=0 max-size-time=0 "
		"! video/x-raw, format=%s, width=%d, height=%d, framerate=%d/%d "
		"! videoconvert ! x264enc tune=zerolatency speed-preset=veryfast bitrate=3000 "
		"bframes=0 cabac=false key-int-max=%d "
		"! video/x-h264, profile=constrained-baseline, stream-format=byte-stream, alignment=au "
		"! h264parse "
		"! rtph264pay name=pay0 config-interval=-1 "
		"! tee name=t "
		// keep-alive branch: guarantees flow OK even with zero viewers
		"t. ! queue leaky=downstream max-size-buffers=30 ! fakesink sync=false",
		gst_format, ovi->output_width, ovi->output_height, ovi->fps_num, ovi->fps_den, fps);

	GError *err = NULL;
	webrtc->pipe = gstreamer_parse_launch_checked(launch, &err);
	g_free(launch);

	if (err || !webrtc->pipe) {
		if (error)
			*error = g_strdup(err ? err->message : "failed to create WebRTC pipeline");
		if (err)
			g_error_free(err);
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}

	webrtc->appsrc = gst_bin_get_by_name(GST_BIN(webrtc->pipe), "appsrc_video");
	webrtc->tee = gst_bin_get_by_name(GST_BIN(webrtc->pipe), "t");
	webrtc->pay0 = gst_bin_get_by_name(GST_BIN(webrtc->pipe), "pay0");
	webrtc->pay_counter.label = "payloader";
	if (webrtc->pay0) {
		GstPad *pay_src = gst_element_get_static_pad(webrtc->pay0, "src");
		if (pay_src) {
			webrtc->pay_probe_id = gst_pad_add_probe(pay_src, GST_PAD_PROBE_TYPE_BUFFER, rtp_packet_probe,
				&webrtc->pay_counter, NULL);
			gst_object_unref(pay_src);
		}
	}

	webrtc->loop_context = g_main_context_new();
	webrtc->loop = g_main_loop_new(webrtc->loop_context, FALSE);

	GstBus *bus = gst_element_get_bus(webrtc->pipe);
	GSource *bus_source = gst_bus_create_watch(bus);
	g_source_set_callback(bus_source, (GSourceFunc)bus_callback, webrtc, NULL);
	webrtc->bus_watch_id = g_source_attach(bus_source, webrtc->loop_context);
	g_source_unref(bus_source);
	gst_object_unref(bus);

	g_main_context_push_thread_default(webrtc->loop_context);
#if !SOUP_CHECK_VERSION(3, 0, 0)
	webrtc->server = soup_server_new(SOUP_SERVER_ASYNC_CONTEXT, webrtc->loop_context, NULL);
#else
	webrtc->server = soup_server_new(NULL, NULL);
#endif
	GError *listen_err = NULL;
	int port_num = port ? atoi(port) : 8888;
	if (port_num <= 0 || port_num > 65535)
		port_num = 8888;
	if (!soup_server_listen_all(webrtc->server, port_num, 0, &listen_err)) {
		g_clear_error(&listen_err);
		if (!soup_server_listen_local(webrtc->server, port_num, 0, &listen_err)) {
			g_main_context_pop_thread_default(webrtc->loop_context);
			if (error)
				*error = g_strdup_printf("failed to listen on HTTP port %s: %s", port,
					listen_err ? listen_err->message : "unknown error");
			if (listen_err)
				g_error_free(listen_err);
			gstreamer_webrtc_destroy(webrtc);
			return NULL;
		}
	}

	soup_server_add_handler(webrtc->server, "/whep", whep_handler,
		gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_unref);
	soup_server_add_handler(webrtc->server, NULL, static_file_handler,
		gstreamer_webrtc_ref(webrtc), gstreamer_webrtc_unref);
	g_main_context_pop_thread_default(webrtc->loop_context);

	GError *thread_err = NULL;
	webrtc->loop_thread = g_thread_try_new("obs_gst_webrtc_loop", webrtc_loop_thread_func, webrtc, &thread_err);
	if (!webrtc->loop_thread) {
		if (error)
			*error = g_strdup_printf("failed to start WebRTC event loop thread: %s",
				(thread_err && thread_err->message) ? thread_err->message : "unknown");
		if (thread_err) g_error_free(thread_err);
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}

	if (gst_element_set_state(webrtc->pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
		if (error)
			*error = g_strdup("failed to start WebRTC pipeline");
		gstreamer_webrtc_destroy(webrtc);
		return NULL;
	}

	blog(LOG_INFO, "[obs-gstreamer] WebRTC output started, HTTP port %s, viewers: http://<host>:%s/",
		port, port);
	return webrtc;
}

void gstreamer_webrtc_destroy(struct gstreamer_webrtc *webrtc)
{
	if (!webrtc)
		return;

	g_mutex_lock(&webrtc->branch_lifecycle_mutex);
	g_mutex_lock(&webrtc->sessions_lock);
	if (webrtc->destroy_started) {
		g_mutex_unlock(&webrtc->sessions_lock);
		g_mutex_unlock(&webrtc->branch_lifecycle_mutex);
		return;
	}
	webrtc->destroy_started = true;
	webrtc->active = false;
	gst_master_branch_t *branch_to_detach = webrtc->master_branch;
	webrtc->master_branch = NULL;
	gst_master_pipeline_t *master_pipe = webrtc->master_pipe;
	webrtc->master_pipe = NULL;
	g_mutex_unlock(&webrtc->sessions_lock);

	if (branch_to_detach && master_pipe) {
		gst_master_pipeline_detach_branch(master_pipe, branch_to_detach);
	}
	g_mutex_unlock(&webrtc->branch_lifecycle_mutex);

	if (webrtc->bus_watch_id) {
		webrtc_source_remove(webrtc, webrtc->bus_watch_id);
		webrtc->bus_watch_id = 0;
	}

	if (webrtc->server) {
		soup_server_disconnect(webrtc->server);
	}

	if (webrtc->loop) {
		g_main_loop_quit(webrtc->loop);
	}
	if (webrtc->loop_thread) {
		g_thread_join(webrtc->loop_thread);
		webrtc->loop_thread = NULL;
	}

	/* Loop thread has exited and server is disconnected: release pending SoupServerMessage refs directly */
	GPtrArray *deferred_cleanups = g_ptr_array_new();
	g_mutex_lock(&webrtc->sessions_lock);
	while (g_hash_table_size(webrtc->sessions) > 0) {
		GHashTableIter iter;
		gpointer key, value;
		g_hash_table_iter_init(&iter, webrtc->sessions);
		if (!g_hash_table_iter_next(&iter, &key, &value))
			break;
		struct cleanup_elements_ctx *dc = NULL;
		SoupServerMessage *pmsg = remove_session_locked(webrtc, value, &dc);
		g_clear_object(&pmsg);
		if (dc)
			g_ptr_array_add(deferred_cleanups, dc);
	}
	g_mutex_unlock(&webrtc->sessions_lock);
	for (guint i = 0; i < deferred_cleanups->len; i++)
		cleanup_elements_thread(g_ptr_array_index(deferred_cleanups, i));
	g_ptr_array_unref(deferred_cleanups);

	/* Wait for any in-flight viewer teardown threads before clearing pipe/tee references */
	g_mutex_lock(&webrtc->teardown_mutex);
	while (webrtc->pending_teardowns > 0)
		g_cond_wait(&webrtc->teardown_cond, &webrtc->teardown_mutex);
	g_mutex_unlock(&webrtc->teardown_mutex);

	g_clear_object(&webrtc->server);

	if (webrtc->loop) {
		g_main_loop_unref(webrtc->loop);
		webrtc->loop = NULL;
	}
	g_mutex_lock(&webrtc->source_lock);
	GMainContext *loop_context = webrtc->loop_context;
	webrtc->loop_context = NULL;
	g_mutex_unlock(&webrtc->source_lock);
	if (loop_context)
		g_main_context_unref(loop_context);

	g_mutex_lock(&webrtc->branch_lifecycle_mutex);
	g_mutex_lock(&webrtc->sessions_lock);
	GstElement *pipe_to_free = webrtc->pipe;
	webrtc->pipe = NULL;
	GstElement *appsrc_to_free = webrtc->appsrc;
	webrtc->appsrc = NULL;
	GstElement *tee_to_free = webrtc->tee;
	webrtc->tee = NULL;
	GstElement *pay0_to_free = webrtc->pay0;
	webrtc->pay0 = NULL;
	gulong pay_probe_id = webrtc->pay_probe_id;
	webrtc->pay_probe_id = 0;
	g_mutex_unlock(&webrtc->sessions_lock);
	g_mutex_unlock(&webrtc->branch_lifecycle_mutex);

	if (pay_probe_id && pay0_to_free) {
		GstPad *pay_src = gst_element_get_static_pad(pay0_to_free, "src");
		if (pay_src) {
			gst_pad_remove_probe(pay_src, pay_probe_id);
			gst_object_unref(pay_src);
		}
	}

	if (pipe_to_free) {
		if (webrtc->owns_pipeline)
			gst_element_set_state(pipe_to_free, GST_STATE_NULL);
		gst_object_unref(pipe_to_free);
	}

	g_clear_object(&appsrc_to_free);
	g_clear_object(&tee_to_free);
	g_clear_object(&pay0_to_free);
	if (master_pipe)
		gst_master_pipeline_unref(master_pipe);

	gstreamer_webrtc_unref(webrtc);
}

bool gst_webrtc_branch_is_active(const struct gstreamer_webrtc *webrtc)
{
	if (!webrtc)
		return false;
	struct gstreamer_webrtc *mutable_webrtc = (struct gstreamer_webrtc *)webrtc;
	g_mutex_lock(&mutable_webrtc->sessions_lock);
	bool active = mutable_webrtc->active && !mutable_webrtc->destroy_started;
	g_mutex_unlock(&mutable_webrtc->sessions_lock);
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
						 const char *web_root,
						 const char *encoder_type)
{
	(void)master_pipe;
	(void)name;
	(void)http_port;
	(void)stun_server;
	(void)turn_server;
	(void)web_root;
	(void)encoder_type;
	blog(LOG_WARNING, "[obs-gstreamer] WebRTC WHEP branch is disabled in this build");
	return NULL;
}

void gst_webrtc_branch_stop(struct gstreamer_webrtc *webrtc)
{
	(void)webrtc;
}

bool gst_webrtc_branch_is_active(const struct gstreamer_webrtc *webrtc)
{
	(void)webrtc;
	return false;
}

struct gstreamer_webrtc *gstreamer_webrtc_create(obs_output_t *output, obs_data_t *settings,
						 struct obs_video_info *ovi, char **error)
{
	(void)output;
	(void)settings;
	(void)ovi;
	blog(LOG_WARNING, "[obs-gstreamer] WebRTC WHEP output is disabled in this build");
	if (error)
		*error = g_strdup("WebRTC output is not supported in this build (compiled without libsoup-3.0 / WebRTC)");
	return NULL;
}

void gstreamer_webrtc_destroy(struct gstreamer_webrtc *webrtc)
{
	(void)webrtc;
}

GstElement *gstreamer_webrtc_appsrc(struct gstreamer_webrtc *webrtc)
{
	(void)webrtc;
	return NULL;
}

#endif /* ENABLE_WEBRTC */
