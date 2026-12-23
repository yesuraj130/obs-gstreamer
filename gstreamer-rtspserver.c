/*
 * obs-gstreamer: RTSP Server and Branch Management
 *
 * Dedicated RTSP streaming sink:
 * - Manages RTSP server ports, socket pooling, and mount points
 * - Manages client lifecycle (connect/disconnect, appsrc feed)
 * - Communicates with master pipeline for immediate keyframe delivery
 */

#include "gstreamer-rtspserver.h"
#include "gstreamer-helper.h"
#include <obs-module.h>
#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>
#include <gst/rtsp-server/rtsp-server.h>
#include <stdio.h>
#include <string.h>

struct gst_hub_server_entry {
	char *service;
	GstRTSPServer *server;
	GstRTSPMountPoints *mounts;
	guint source_id;
	int ref_count;
	struct gst_hub_server_entry *next;
};

struct gst_hub_branch {
	char *name;
	char *host;
	char *service;
	char *mount_point;
	bool active;
	bool is_pipeline;
	bool is_tcp;
	bool has_first_pts;
	GstClockTime first_pts;
	int client_count;
	GstElement *appsrc;
	GstElement *tcp_sink;
	GstElement *pipe;
	GMutex lock;

	gst_master_pipeline_t *pipeline;
	gst_pipeline_subscriber_t *sub;

	struct gst_hub_server_entry *server_entry;
	GstRTSPMediaFactory *factory;
	GstRTSPMedia *media;

	struct gst_hub_branch *next;
};

static struct gst_hub_server_entry *g_server_entries = NULL;
static struct gst_hub_branch *g_branches = NULL;
static GMainContext *g_rtsp_context = NULL;
static GMainLoop *g_rtsp_loop = NULL;
static GThread *g_rtsp_thread = NULL;
static GMutex g_hub_mutex;

static void media_configure_cb(GstRTSPMediaFactory *factory, GstRTSPMedia *media, gpointer user_data);
static void media_unprepared_cb(GstRTSPMedia *media, gpointer user_data);
static void stop_branch_internal(struct gst_hub_branch *branch);

static struct gst_hub_server_entry *get_or_create_rtsp_server(const char *service)
{
	const char *srv = (service && *service) ? service : "8554";
	for (struct gst_hub_server_entry *s = g_server_entries; s; s = s->next)
	{
		if (g_strcmp0(s->service, srv) == 0)
		{
			s->ref_count++;
			blog(LOG_INFO, "[obs-gstreamer-rtspserver] Reusing RTSP server on port %s (refcount=%d)", srv, s->ref_count);
			return s;
		}
	}

	GstRTSPServer *server = gst_rtsp_server_new();
	if (!server) return NULL;

	gst_rtsp_server_set_address(server, "0.0.0.0");
	gst_rtsp_server_set_service(server, srv);

	GstRTSPMountPoints *mounts = gst_rtsp_server_get_mount_points(server);
	guint source_id = gst_rtsp_server_attach(server, g_rtsp_context);
	if (source_id == 0) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to attach RTSP server on port %s", srv);
		gst_object_unref(mounts);
		gst_object_unref(server);
		return NULL;
	}

	struct gst_hub_server_entry *entry = bzalloc(sizeof(struct gst_hub_server_entry));
	entry->service = bstrdup(srv);
	entry->server = server;
	entry->mounts = mounts;
	entry->source_id = source_id;
	entry->ref_count = 1;
	entry->next = g_server_entries;
	g_server_entries = entry;

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] Bound new RTSP server listening on port %s", srv);
	return entry;
}

static void release_rtsp_server(struct gst_hub_server_entry *entry)
{
	if (!entry) return;
	entry->ref_count--;
	if (entry->ref_count > 0) {
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] RTSP server on port %s dereferenced (refcount=%d)",
			entry->service, entry->ref_count);
		return;
	}

	if (g_server_entries == entry) {
		g_server_entries = entry->next;
	} else {
		struct gst_hub_server_entry *prev = g_server_entries;
		while (prev && prev->next != entry) prev = prev->next;
		if (prev) prev->next = entry->next;
	}

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] Stopping RTSP server on port %s", entry->service);

	if (entry->source_id > 0) {
		if (g_rtsp_context) {
			GSource *source = g_main_context_find_source_by_id(g_rtsp_context, entry->source_id);
			if (source) g_source_destroy(source);
		} else {
			g_source_remove(entry->source_id);
		}
		entry->source_id = 0;
	}

	if (entry->mounts) {
		gst_object_unref(entry->mounts);
		entry->mounts = NULL;
	}
	if (entry->server) {
		gst_object_unref(entry->server);
		entry->server = NULL;
	}

	bfree(entry->service);
	bfree(entry);
}

static void rtsp_frame_cb(GstBuffer *buf, bool is_keyframe, gpointer user_data)
{
	struct gst_hub_branch *branch = (struct gst_hub_branch *)user_data;
	if (!branch || !buf) return;

	g_mutex_lock(&branch->lock);
	if (!branch->active || !branch->appsrc) {
		g_mutex_unlock(&branch->lock);
		return;
	}

	if (!branch->has_first_pts) {
		if (!is_keyframe) {
			g_mutex_unlock(&branch->lock);
			return;
		}
		branch->first_pts = GST_BUFFER_PTS_IS_VALID(buf) ? GST_BUFFER_PTS(buf) : 0;
		branch->has_first_pts = true;
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] Keyframe delivered to '%s' (first_pts=%" GST_TIME_FORMAT "), client playback starting",
			branch->name ? branch->name : "branch", GST_TIME_ARGS(branch->first_pts));
	}

	GstBuffer *out_buf = gst_buffer_copy(buf);
	if (GST_BUFFER_PTS_IS_VALID(out_buf) && GST_BUFFER_PTS(out_buf) >= branch->first_pts) {
		GST_BUFFER_PTS(out_buf) -= branch->first_pts;
	} else {
		GST_BUFFER_PTS(out_buf) = 0;
	}

	if (GST_BUFFER_DTS_IS_VALID(out_buf) && GST_BUFFER_DTS(out_buf) >= branch->first_pts) {
		GST_BUFFER_DTS(out_buf) -= branch->first_pts;
	} else if (GST_BUFFER_DTS_IS_VALID(out_buf)) {
		GST_BUFFER_DTS(out_buf) = 0;
	}

	GstElement *appsrc = gst_object_ref(branch->appsrc);
	g_mutex_unlock(&branch->lock);

	GstFlowReturn ret = gst_app_src_push_buffer(GST_APP_SRC(appsrc), out_buf);
	if (ret != GST_FLOW_OK && ret != GST_FLOW_FLUSHING) {
		// Non-fatal flow status
	}
	gst_object_unref(appsrc);
}

struct gst_hub_branch *gst_rtsp_branch_start(gst_master_pipeline_t *pipeline,
                                             const char *name,
                                             const char *service,
                                             const char *mount,
                                             const char *encoder_type,
                                             const char *rtsp_pipeline,
                                             const char *protocols)
{
	if (!pipeline) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Cannot start RTSP branch '%s': master_pipe is NULL",
			name ? name : "unnamed");
		return NULL;
	}

	g_mutex_lock(&g_hub_mutex);

	if (!g_rtsp_context) {
		g_rtsp_context = g_main_context_new();
		g_rtsp_loop = g_main_loop_new(g_rtsp_context, FALSE);
		g_rtsp_thread = g_thread_new("gst_hub_rtsp_loop", (GThreadFunc)g_main_loop_run, g_rtsp_loop);
	}

	const char *requested_service = "8554";
	char service_buf[64] = {0};
	if (service) {
		const char *s = service;
		while (*s == ' ' || *s == '\t') s++;
		if (*s != '\0') {
			g_strlcpy(service_buf, s, sizeof(service_buf));
			g_strchomp(service_buf);
			if (service_buf[0] != '\0') requested_service = service_buf;
		}
	}

	const char *requested_mount = "/live";
	char mount_buf[256] = {0};
	if (mount) {
		const char *m = mount;
		while (*m == ' ' || *m == '\t') m++;
		if (*m != '\0') {
			if (*m != '/') {
				snprintf(mount_buf, sizeof(mount_buf), "/%s", m);
			} else {
				g_strlcpy(mount_buf, m, sizeof(mount_buf));
			}
			g_strchomp(mount_buf);
			if (mount_buf[0] != '\0') requested_mount = mount_buf;
		}
	}

	/* Collision check: ensure another active branch isn't already using the same port and mount */
	for (struct gst_hub_branch *b = g_branches; b; b = b->next) {
		if (b->active && g_strcmp0(b->service, requested_service) == 0 &&
		    g_strcmp0(b->mount_point, requested_mount) == 0) {
			blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Cannot start RTSP branch '%s': Mount point '%s' on port %s is already in use by active branch '%s'!",
				name ? name : "Output", requested_mount, requested_service, b->name ? b->name : "Unknown");
			g_mutex_unlock(&g_hub_mutex);
			return NULL;
		}
	}

	struct gst_hub_server_entry *server_entry = get_or_create_rtsp_server(requested_service);
	if (!server_entry) {
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}

	struct gst_hub_branch *branch = bzalloc(sizeof(struct gst_hub_branch));
	branch->name = bstrdup(name ? name : "Output");
	branch->service = bstrdup(requested_service);
	branch->mount_point = bstrdup(requested_mount);
	branch->pipeline = pipeline;
	branch->server_entry = server_entry;
	g_mutex_init(&branch->lock);

	GstRTSPMediaFactory *factory = gst_rtsp_media_factory_new();
	gst_rtsp_media_factory_set_shared(factory, TRUE);

	GstRTSPLowerTrans proto_mask = GST_RTSP_LOWER_TRANS_UDP | GST_RTSP_LOWER_TRANS_UDP_MCAST | GST_RTSP_LOWER_TRANS_TCP;
	if (protocols && g_strcmp0(protocols, "tcp") == 0) {
		proto_mask = GST_RTSP_LOWER_TRANS_TCP;
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] RTSP branch '%s': Forcing TCP transport exclusively",
			branch->name);
	} else if (protocols && g_strcmp0(protocols, "udp") == 0) {
		proto_mask = GST_RTSP_LOWER_TRANS_UDP | GST_RTSP_LOWER_TRANS_UDP_MCAST;
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] RTSP branch '%s': Forcing UDP transport exclusively",
			branch->name);
	}
	gst_rtsp_media_factory_set_protocols(factory, proto_mask);

	const char *pipe_codec = gst_master_pipeline_get_codec(pipeline);
	bool is_hevc = (pipe_codec && g_strcmp0(pipe_codec, "h265") == 0) ||
	               (encoder_type && (strstr(encoder_type, "h265") || strstr(encoder_type, "hevc")));

	const char *launch_str = NULL;
	if (rtsp_pipeline && rtsp_pipeline[0] &&
	    !(is_hevc && strstr(rtsp_pipeline, "rtph264pay") != NULL)) {
		launch_str = rtsp_pipeline;
	} else if (is_hevc) {
		launch_str = "( appsrc name=appsrc_video is-live=true format=GST_FORMAT_TIME do-timestamp=false "
		             "caps=\"video/x-h265, stream-format=byte-stream, alignment=au\" ! "
		             "h265parse ! rtph265pay name=pay0 pt=96 config-interval=-1 aggregate-mode=zero-latency )";
	} else {
		launch_str = "( appsrc name=appsrc_video is-live=true format=GST_FORMAT_TIME do-timestamp=false "
		             "caps=\"video/x-h264, stream-format=byte-stream, alignment=au\" ! "
		             "h264parse ! rtph264pay name=pay0 pt=96 config-interval=-1 aggregate-mode=zero-latency )";
	}

	gst_rtsp_media_factory_set_launch(factory, launch_str);
	g_signal_connect(factory, "media-configure", G_CALLBACK(media_configure_cb), branch);
	/* gst_rtsp_mount_points_add_factory takes ownership of one ref; ref it so branch->factory owns a second ref */
	gst_rtsp_mount_points_add_factory(server_entry->mounts, branch->mount_point, (GstRTSPMediaFactory *)g_object_ref(factory));

	branch->factory = factory;
	branch->active = true;
	branch->sub = NULL;

	branch->next = g_branches;
	g_branches = branch;

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] Launching RTSP Media Pipeline for '%s' (url=rtsp://0.0.0.0:%s%s, codec=%s): %s",
		branch->name ? branch->name : "branch",
		branch->service ? branch->service : "8554",
		branch->mount_point ? branch->mount_point : "/live",
		is_hevc ? "h265" : "h264",
		launch_str);

	g_mutex_unlock(&g_hub_mutex);
	return branch;
}

static bool custom_pipe_needs_decoder(const char *user_pipe)
{
	if (!user_pipe) return false;
	if (strstr(user_pipe, "decodebin") ||
	    strstr(user_pipe, "avdec_") ||
	    strstr(user_pipe, "openh264dec") ||
	    strstr(user_pipe, "nvh264dec") ||
	    strstr(user_pipe, "vaapih264dec") ||
	    strstr(user_pipe, "vah264dec") ||
	    strstr(user_pipe, "d3d11h264dec") ||
	    strstr(user_pipe, "v4l2h264dec") ||
	    strstr(user_pipe, "vtdec")) {
		return false;
	}
	return strstr(user_pipe, "autovideosink") != NULL ||
	       strstr(user_pipe, "videoconvert") != NULL ||
	       strstr(user_pipe, "videoscale") != NULL ||
	       strstr(user_pipe, "glimagesink") != NULL ||
	       strstr(user_pipe, "d3d11videosink") != NULL ||
	       strstr(user_pipe, "xvimagesink") != NULL ||
	       strstr(user_pipe, "ximagesink") != NULL ||
	       strstr(user_pipe, "fpsdisplaysink") != NULL;
}

struct gst_hub_branch *gst_custom_branch_start(gst_master_pipeline_t *pipeline,
                                               const char *name,
                                               const char *encoder_type,
                                               const char *custom_pipeline)
{
	if (!pipeline) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Cannot start custom pipeline branch '%s': master_pipe is NULL",
			name ? name : "unnamed");
		return NULL;
	}

	g_mutex_lock(&g_hub_mutex);

	const char *user_pipe = (custom_pipeline && custom_pipeline[0])
		? custom_pipeline
		: "autovideosink sync=false";

	const char *pipe_codec = gst_master_pipeline_get_codec(pipeline);
	bool is_hevc = (pipe_codec && g_strcmp0(pipe_codec, "h265") == 0) ||
	               (encoder_type && (strstr(encoder_type, "h265") != NULL || strstr(encoder_type, "hevc") != NULL));
	const char *caps_str = is_hevc
		? "video/x-h265, stream-format=byte-stream, alignment=au"
		: "video/x-h264, stream-format=byte-stream, alignment=au";
	const char *parser_str = is_hevc ? "h265parse" : "h264parse";

	char *launch_str = NULL;
	GError *err = NULL;
	GstElement *pipe = NULL;

	if (strstr(user_pipe, "appsrc") != NULL) {
		launch_str = g_strdup(user_pipe);
		pipe = gstreamer_parse_launch_checked(launch_str, &err);
	} else if (custom_pipe_needs_decoder(user_pipe)) {
		launch_str = g_strdup_printf(
			"appsrc name=appsrc_video is-live=true format=GST_FORMAT_TIME do-timestamp=true "
			"caps=\"%s\" ! %s ! decodebin ! videoconvert ! %s",
			caps_str, parser_str, user_pipe);
		pipe = gstreamer_parse_launch_checked(launch_str, &err);
	} else {
		launch_str = g_strdup_printf(
			"appsrc name=appsrc_video is-live=true format=GST_FORMAT_TIME do-timestamp=true "
			"caps=\"%s\" ! %s",
			caps_str, user_pipe);
		pipe = gstreamer_parse_launch_checked(launch_str, &err);
		if (err || !pipe) {
			if (err) g_clear_error(&err);
			if (pipe) {
				gst_object_unref(pipe);
				pipe = NULL;
			}
			g_free(launch_str);
			launch_str = g_strdup_printf(
				"appsrc name=appsrc_video is-live=true format=GST_FORMAT_TIME do-timestamp=true "
				"caps=\"%s\" ! %s ! decodebin ! videoconvert ! %s",
				caps_str, parser_str, user_pipe);
			pipe = gstreamer_parse_launch_checked(launch_str, &err);
		}
	}

	if (err || !pipe) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to parse custom branch pipeline '%s' (%s): %s",
			name ? name : "Custom", launch_str ? launch_str : "", err ? err->message : "unknown error");
		if (err) g_error_free(err);
		if (pipe) gst_object_unref(pipe);
		g_free(launch_str);
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}

	GstElement *appsrc = gst_bin_get_by_name(GST_BIN(pipe), "appsrc_video");
	if (!appsrc) {
		appsrc = gst_bin_get_by_name(GST_BIN(pipe), "hub_appsrc");
	}
	if (!appsrc) {
		GstIterator *it = gst_bin_iterate_elements(GST_BIN(pipe));
		GValue item = G_VALUE_INIT;
		while (it && gst_iterator_next(it, &item) == GST_ITERATOR_OK) {
			GstElement *elem = GST_ELEMENT(g_value_get_object(&item));
			if (elem && GST_IS_APP_SRC(elem)) {
				appsrc = GST_ELEMENT(gst_object_ref(elem));
				g_value_unset(&item);
				break;
			}
			g_value_unset(&item);
		}
		if (it) gst_iterator_free(it);
	}

	if (!appsrc) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Custom branch pipeline '%s' has no appsrc element",
			name ? name : "Custom");
		gst_object_unref(pipe);
		g_free(launch_str);
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}

	gst_app_src_set_stream_type(GST_APP_SRC(appsrc), GST_APP_STREAM_TYPE_STREAM);
	gst_app_src_set_latency(GST_APP_SRC(appsrc), 0, 0);

	struct gst_hub_branch *branch = bzalloc(sizeof(struct gst_hub_branch));
	branch->name = bstrdup(name ? name : "Custom Pipeline");
	branch->is_pipeline = true;
	branch->pipeline = pipeline;
	branch->pipe = pipe;
	branch->appsrc = appsrc;
	branch->active = true;
	g_mutex_init(&branch->lock);

	if (gst_element_set_state(branch->pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Custom branch pipeline '%s' failed to enter PLAYING state",
			branch->name);
		gst_object_unref(branch->appsrc);
		gst_element_set_state(branch->pipe, GST_STATE_NULL);
		gst_object_unref(branch->pipe);
		bfree(branch->name);
		g_mutex_clear(&branch->lock);
		bfree(branch);
		g_free(launch_str);
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}

	branch->next = g_branches;
	g_branches = branch;

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] Custom pipeline branch '%s' started (%s): subscribing to master pipeline",
		branch->name, launch_str);
	g_free(launch_str);

	g_mutex_unlock(&g_hub_mutex);

	gst_pipeline_subscriber_t *new_sub = gst_master_pipeline_subscribe(pipeline, rtsp_frame_cb, branch, branch->name);
	g_mutex_lock(&branch->lock);
	if (!branch->active) {
		g_mutex_unlock(&branch->lock);
		if (new_sub) gst_master_pipeline_unsubscribe(pipeline, new_sub);
	} else {
		branch->sub = new_sub;
		g_mutex_unlock(&branch->lock);
	}

	return branch;
}

static void tcp_client_added_cb(GstElement *sink, GObject *socket, gpointer user_data)
{
	UNUSED_PARAMETER(sink);
	UNUSED_PARAMETER(socket);
	struct gst_hub_branch *branch = (struct gst_hub_branch *)user_data;
	if (!branch) return;

	g_mutex_lock(&branch->lock);
	if (!branch->active) {
		g_mutex_unlock(&branch->lock);
		return;
	}

	branch->client_count++;
	int current_clients = branch->client_count;
	if (current_clients == 1) {
		branch->has_first_pts = false;
	}
	bool need_subscribe = (branch->sub == NULL && branch->pipeline != NULL);
	gst_master_pipeline_t *pipeline = branch->pipeline;
	g_mutex_unlock(&branch->lock);

	if (need_subscribe && pipeline) {
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] TCP client connected on %s:%s (clients=%d): subscribing '%s' to master pipeline",
			branch->host ? branch->host : "0.0.0.0", branch->service ? branch->service : "5000",
			current_clients, branch->name ? branch->name : "TCP");
		gst_pipeline_subscriber_t *new_sub = gst_master_pipeline_subscribe(pipeline, rtsp_frame_cb, branch, branch->name);
		g_mutex_lock(&branch->lock);
		if (!branch->active || branch->client_count <= 0 || branch->sub != NULL) {
			g_mutex_unlock(&branch->lock);
			if (new_sub) {
				gst_master_pipeline_unsubscribe(pipeline, new_sub);
			}
		} else {
			branch->sub = new_sub;
			g_mutex_unlock(&branch->lock);
		}
	} else {
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] TCP client connected on %s:%s (total clients=%d)",
			branch->host ? branch->host : "0.0.0.0", branch->service ? branch->service : "5000",
			current_clients);
	}

	if (pipeline) {
		gst_master_pipeline_request_keyframe(pipeline);
	}
}

static void tcp_client_removed_cb(GstElement *sink, GObject *socket, gint status, gpointer user_data)
{
	UNUSED_PARAMETER(sink);
	UNUSED_PARAMETER(socket);
	UNUSED_PARAMETER(status);
	struct gst_hub_branch *branch = (struct gst_hub_branch *)user_data;
	if (!branch) return;

	g_mutex_lock(&branch->lock);
	if (!branch->active) {
		g_mutex_unlock(&branch->lock);
		return;
	}

	if (branch->client_count > 0) branch->client_count--;
	int remaining = branch->client_count;
	gst_pipeline_subscriber_t *sub_to_unsub = NULL;
	gst_master_pipeline_t *pipeline = branch->pipeline;

	if (remaining == 0) {
		branch->has_first_pts = false;
		sub_to_unsub = branch->sub;
		branch->sub = NULL;
	}
	g_mutex_unlock(&branch->lock);

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] TCP client disconnected on %s:%s (remaining=%d)",
		branch->host ? branch->host : "0.0.0.0", branch->service ? branch->service : "5000",
		remaining);

	if (sub_to_unsub && pipeline) {
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] All TCP clients disconnected on %s:%s: unsubscribing '%s' from master pipeline",
			branch->host ? branch->host : "0.0.0.0", branch->service ? branch->service : "5000",
			branch->name ? branch->name : "TCP");
		gst_master_pipeline_unsubscribe(pipeline, sub_to_unsub);
	}
}

struct gst_hub_branch *gst_tcp_branch_start(gst_master_pipeline_t *pipeline,
                                            const char *name,
                                            const char *host,
                                            const char *service,
                                            const char *encoder_type,
                                            const char *format)
{
	if (!pipeline) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Cannot start TCP server branch '%s': master_pipe is NULL",
			name ? name : "unnamed");
		return NULL;
	}

	const char *requested_host = "0.0.0.0";
	char host_buf[256] = {0};
	if (host) {
		const char *h = host;
		while (*h == ' ' || *h == '\t') h++;
		if (*h != '\0') {
			g_strlcpy(host_buf, h, sizeof(host_buf));
			g_strchomp(host_buf);
			if (host_buf[0] != '\0') requested_host = host_buf;
		}
	}

	int port_num = 5000;
	if (service) {
		const char *s = service;
		while (*s == ' ' || *s == '\t') s++;
		if (*s != '\0') {
			char *endptr = NULL;
			gint64 parsed = g_ascii_strtoll(s, &endptr, 10);
			if (parsed >= 1 && parsed <= 65535 && endptr != s &&
			    (*endptr == '\0' || *endptr == ' ' || *endptr == '\t')) {
				port_num = (int)parsed;
			} else {
				blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Invalid TCP port '%s' for branch '%s'",
					service, name ? name : "TCP Server");
				return NULL;
			}
		}
	}
	char port_str[16] = {0};
	g_snprintf(port_str, sizeof(port_str), "%d", port_num);

	const char *fmt = (format && format[0]) ? format : "gdp";

	g_mutex_lock(&g_hub_mutex);

	/* Collision check: ensure another active TCP server branch isn't already bound to the same port */
	for (struct gst_hub_branch *b = g_branches; b; b = b->next) {
		if (b->active && b->is_tcp && g_strcmp0(b->service, port_str) == 0 &&
		    (g_strcmp0(b->host, requested_host) == 0 ||
		     g_strcmp0(b->host, "0.0.0.0") == 0 ||
		     g_strcmp0(requested_host, "0.0.0.0") == 0)) {
			blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Cannot start TCP server branch '%s': %s:%s is already in use by active branch '%s'",
				name ? name : "TCP Server", requested_host, port_str, b->name ? b->name : "Unknown");
			g_mutex_unlock(&g_hub_mutex);
			return NULL;
		}
	}

	const char *pipe_codec = gst_master_pipeline_get_codec(pipeline);
	bool is_hevc = (pipe_codec && g_strcmp0(pipe_codec, "h265") == 0) ||
	               (encoder_type && (strstr(encoder_type, "h265") != NULL || strstr(encoder_type, "hevc") != NULL));
	const char *caps_str = is_hevc
		? "video/x-h265, stream-format=byte-stream, alignment=au"
		: "video/x-h264, stream-format=byte-stream, alignment=au";
	const char *parser_str = is_hevc ? "h265parse config-interval=-1" : "h264parse config-interval=-1";

	char *launch_str = NULL;
	if (g_strcmp0(fmt, "raw") == 0) {
		launch_str = g_strdup_printf(
			"appsrc name=appsrc_video is-live=true format=GST_FORMAT_TIME do-timestamp=false "
			"caps=\"%s\" ! %s ! tcpserversink name=tcp_sink",
			caps_str, parser_str);
	} else if (g_strcmp0(fmt, "mpegts") == 0) {
		launch_str = g_strdup_printf(
			"appsrc name=appsrc_video is-live=true format=GST_FORMAT_TIME do-timestamp=false "
			"caps=\"%s\" ! %s ! mpegtsmux alignment=7 ! tcpserversink name=tcp_sink",
			caps_str, parser_str);
	} else {
		launch_str = g_strdup_printf(
			"appsrc name=appsrc_video is-live=true format=GST_FORMAT_TIME do-timestamp=false "
			"caps=\"%s\" ! %s ! gdppay ! tcpserversink name=tcp_sink",
			caps_str, parser_str);
	}

	GError *err = NULL;
	GstElement *pipe = gstreamer_parse_launch_checked(launch_str, &err);
	if (err || !pipe) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to parse TCP server pipeline '%s' (%s): %s",
			name ? name : "TCP Server", launch_str ? launch_str : "", err ? err->message : "unknown error");
		if (err) g_error_free(err);
		if (pipe) gst_object_unref(pipe);
		g_free(launch_str);
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}

	GstElement *appsrc = gst_bin_get_by_name(GST_BIN(pipe), "appsrc_video");
	GstElement *tcp_sink = gst_bin_get_by_name(GST_BIN(pipe), "tcp_sink");
	if (!appsrc || !tcp_sink) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] TCP server pipeline '%s' missing appsrc_video or tcp_sink element",
			name ? name : "TCP Server");
		if (appsrc) gst_object_unref(appsrc);
		if (tcp_sink) gst_object_unref(tcp_sink);
		gst_object_unref(pipe);
		g_free(launch_str);
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}

	gst_app_src_set_stream_type(GST_APP_SRC(appsrc), GST_APP_STREAM_TYPE_STREAM);
	gst_app_src_set_latency(GST_APP_SRC(appsrc), 0, 0);

	g_object_set(tcp_sink,
		"host", requested_host,
		"port", port_num,
		"sync", FALSE,
		NULL);
	gst_util_set_object_arg(G_OBJECT(tcp_sink), "sync-method", "latest-keyframe");
	gst_util_set_object_arg(G_OBJECT(tcp_sink), "recover-policy", "resync-keyframe");

	struct gst_hub_branch *branch = bzalloc(sizeof(struct gst_hub_branch));
	branch->name = bstrdup(name ? name : "TCP Server");
	branch->host = bstrdup(requested_host);
	branch->service = bstrdup(port_str);
	branch->is_pipeline = true;
	branch->is_tcp = true;
	branch->pipeline = pipeline;
	branch->pipe = pipe;
	branch->appsrc = appsrc;
	branch->tcp_sink = tcp_sink;
	branch->active = true;
	g_mutex_init(&branch->lock);

	g_signal_connect(tcp_sink, "client-added", G_CALLBACK(tcp_client_added_cb), branch);
	g_signal_connect(tcp_sink, "client-removed", G_CALLBACK(tcp_client_removed_cb), branch);

	if (gst_element_set_state(branch->pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] TCP server branch '%s' failed to bind/listen on %s:%s",
			branch->name, requested_host, port_str);
		g_mutex_lock(&branch->lock);
		branch->active = false;
		g_mutex_unlock(&branch->lock);
		gst_element_set_state(branch->pipe, GST_STATE_NULL);
		g_signal_handlers_disconnect_by_data(branch->tcp_sink, branch);
		gst_object_unref(branch->tcp_sink);
		gst_object_unref(branch->appsrc);
		gst_object_unref(branch->pipe);
		bfree(branch->name);
		bfree(branch->host);
		bfree(branch->service);
		g_mutex_clear(&branch->lock);
		bfree(branch);
		g_free(launch_str);
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}

	branch->next = g_branches;
	g_branches = branch;

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] TCP server branch '%s' listening on tcp://%s:%s (format=%s, codec=%s): %s",
		branch->name, requested_host, port_str, fmt, is_hevc ? "h265" : "h264", launch_str);
	g_free(launch_str);

	g_mutex_unlock(&g_hub_mutex);
	return branch;
}

struct gst_hub_branch *gst_render_hub_start_pipeline_branch(const char *name, const char *source_type, const char *source_name, const char *pipeline_str)
{
	UNUSED_PARAMETER(source_type);
	UNUSED_PARAMETER(source_name);
	g_mutex_lock(&g_hub_mutex);

	if (!pipeline_str || !*pipeline_str) {
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}

	GError *err = NULL;
	GstElement *pipe = gstreamer_parse_launch_checked(pipeline_str, &err);
	if (err || !pipe) {
		if (err) {
			blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to parse pipeline: %s", err->message);
			g_error_free(err);
		}
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}

	struct gst_hub_branch *branch = bzalloc(sizeof(struct gst_hub_branch));
	branch->name = bstrdup(name ? name : "Pipeline");
	branch->is_pipeline = true;
	branch->pipe = pipe;
	branch->active = true;
	g_mutex_init(&branch->lock);

	gst_element_set_state(branch->pipe, GST_STATE_PLAYING);

	branch->next = g_branches;
	g_branches = branch;

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] Direct pipeline branch '%s' started", branch->name);
	g_mutex_unlock(&g_hub_mutex);
	return branch;
}

struct gst_hub_branch *gst_render_hub_start_branch_data(obs_data_t *settings)
{
	if (!settings) return NULL;

	struct gst_hub_output_params params = {0};
	params.name = obs_data_get_string(settings, "name");
	params.source_type = obs_data_get_string(settings, "source_type");
	params.source_name = obs_data_get_string(settings, "source_name");
	params.render_mode = obs_data_get_string(settings, "render_mode");

	int port = (int)obs_data_get_int(settings, "rtsp_port");
	char port_buf[16] = {0};
	if (port > 0) {
		g_snprintf(port_buf, sizeof(port_buf), "%d", port);
		params.rtsp_service = port_buf;
	} else {
		params.rtsp_service = obs_data_get_string(settings, "rtsp_service");
	}

	params.rtsp_mount = obs_data_get_string(settings, "rtsp_mount");
	params.encoder_type = obs_data_get_string(settings, "encoder_type");
	params.bitrate_kbps = (int)obs_data_get_int(settings, "bitrate_kbps");
	params.keyint_sec = (int)obs_data_get_int(settings, "keyint_sec");
	if (params.keyint_sec <= 0) params.keyint_sec = 1;
	params.master_pipeline = obs_data_get_string(settings, "master_pipeline");
	params.rtsp_pipeline = obs_data_get_string(settings, "rtsp_pipeline");

	return gst_render_hub_start_branch(&params);
}

struct gst_hub_branch *gst_render_hub_start_branch(const struct gst_hub_output_params *params)
{
	if (!params) return NULL;
	return gst_rtsp_branch_start(params->master_pipe,
	                             params->name,
	                             params->rtsp_service,
	                             params->rtsp_mount,
	                             params->encoder_type,
	                             params->rtsp_pipeline,
	                             params->rtsp_protocols);
}

static void media_configure_cb(GstRTSPMediaFactory *factory, GstRTSPMedia *media, gpointer user_data)
{
	UNUSED_PARAMETER(factory);
	struct gst_hub_branch *branch = (struct gst_hub_branch *)user_data;
	if (!branch) return;

	GstElement *element = gst_rtsp_media_get_element(media);
	if (!element) return;

	GstElement *appsrc = gst_bin_get_by_name(GST_BIN(element), "appsrc_video");
	if (!appsrc) {
		blog(LOG_WARNING, "[obs-gstreamer-rtspserver] RTSP media has no appsrc_video");
		gst_object_unref(element);
		return;
	}

	gst_app_src_set_stream_type(GST_APP_SRC(appsrc), GST_APP_STREAM_TYPE_STREAM);
	gst_app_src_set_latency(GST_APP_SRC(appsrc), 0, 0);

	g_mutex_lock(&branch->lock);
	if (!branch->active) {
		g_mutex_unlock(&branch->lock);
		gst_object_unref(appsrc);
		gst_object_unref(element);
		return;
	}

	if (branch->appsrc) {
		gst_object_unref(branch->appsrc);
	}
	branch->appsrc = appsrc;
	branch->client_count++;
	int current_clients = branch->client_count;

	if (branch->media != media) {
		if (branch->media) {
			g_signal_handlers_disconnect_by_data(branch->media, branch);
			gst_object_unref(branch->media);
		}
		branch->media = (GstRTSPMedia *)gst_object_ref(media);
		g_signal_connect(media, "unprepared", G_CALLBACK(media_unprepared_cb), branch);
	}

	if (branch->client_count == 1) {
		branch->has_first_pts = false;
	}

	bool need_subscribe = (branch->sub == NULL && branch->pipeline != NULL);
	gst_master_pipeline_t *pipeline = branch->pipeline;
	g_mutex_unlock(&branch->lock);

	gst_object_unref(element);

	if (need_subscribe && pipeline) {
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] RTSP client connected on %s%s (clients=%d): subscribing '%s' to master pipeline",
			branch->service ? branch->service : "", branch->mount_point ? branch->mount_point : "",
			current_clients, branch->name ? branch->name : "branch");
		gst_pipeline_subscriber_t *new_sub = gst_master_pipeline_subscribe(pipeline, rtsp_frame_cb, branch, branch->name);
		g_mutex_lock(&branch->lock);
		if (!branch->active || branch->client_count <= 0 || branch->sub != NULL) {
			g_mutex_unlock(&branch->lock);
			if (new_sub) {
				gst_master_pipeline_unsubscribe(pipeline, new_sub);
			}
		} else {
			branch->sub = new_sub;
			g_mutex_unlock(&branch->lock);
		}
	} else {
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] RTSP client connected on %s%s (total clients=%d)",
			branch->service ? branch->service : "", branch->mount_point ? branch->mount_point : "",
			current_clients);
	}

	if (pipeline) {
		gst_master_pipeline_request_keyframe(pipeline);
	}
}

static void media_unprepared_cb(GstRTSPMedia *media, gpointer user_data)
{
	UNUSED_PARAMETER(media);
	struct gst_hub_branch *branch = (struct gst_hub_branch *)user_data;
	if (!branch) return;

	g_mutex_lock(&branch->lock);
	if (!branch->active) {
		g_mutex_unlock(&branch->lock);
		return;
	}

	if (branch->client_count > 0) branch->client_count--;
	int remaining = branch->client_count;
	gst_pipeline_subscriber_t *sub_to_unsub = NULL;
	gst_master_pipeline_t *pipeline = branch->pipeline;

	if (branch->client_count == 0) {
		if (branch->appsrc) {
			gst_object_unref(branch->appsrc);
			branch->appsrc = NULL;
		}
		if (branch->media) {
			g_signal_handlers_disconnect_by_data(branch->media, branch);
			gst_object_unref(branch->media);
			branch->media = NULL;
		}
		sub_to_unsub = branch->sub;
		branch->sub = NULL;
	}
	g_mutex_unlock(&branch->lock);

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] RTSP client disconnected on %s%s (remaining=%d)",
		branch->service ? branch->service : "", branch->mount_point ? branch->mount_point : "",
		remaining);

	if (sub_to_unsub && pipeline) {
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] All RTSP clients disconnected on %s%s: unsubscribing '%s' from master pipeline",
			branch->service ? branch->service : "", branch->mount_point ? branch->mount_point : "",
			branch->name ? branch->name : "branch");
		gst_master_pipeline_unsubscribe(pipeline, sub_to_unsub);
	}
}

static void stop_branch_internal(struct gst_hub_branch *branch)
{
	if (!branch) return;

	if (g_branches == branch) {
		g_branches = branch->next;
	} else {
		struct gst_hub_branch *prev = g_branches;
		while (prev && prev->next != branch) prev = prev->next;
		if (prev) prev->next = branch->next;
	}

	g_mutex_lock(&branch->lock);
	branch->active = false;
	branch->client_count = 0;

	gst_pipeline_subscriber_t *sub_to_unsub = branch->sub;
	branch->sub = NULL;
	gst_master_pipeline_t *pipeline = branch->pipeline;
	branch->pipeline = NULL;

	GstElement *appsrc_to_unref = branch->appsrc;
	branch->appsrc = NULL;

	GstElement *tcp_sink_to_unref = branch->tcp_sink;
	branch->tcp_sink = NULL;

	GstElement *pipe_to_stop = NULL;
	if (branch->is_pipeline) {
		pipe_to_stop = branch->pipe;
		branch->pipe = NULL;
	}

	if (branch->media) {
		g_signal_handlers_disconnect_by_data(branch->media, branch);
		gst_object_unref(branch->media);
		branch->media = NULL;
	}

	if (!branch->is_pipeline) {
		if (branch->factory) {
			g_signal_handlers_disconnect_by_data(branch->factory, branch);
			if (branch->server_entry && branch->server_entry->mounts && branch->mount_point) {
				gst_rtsp_mount_points_remove_factory(branch->server_entry->mounts, branch->mount_point);
			}
			gst_object_unref(branch->factory);
			branch->factory = NULL;
		}
		if (branch->server_entry) {
			release_rtsp_server(branch->server_entry);
			branch->server_entry = NULL;
		}
	}

	g_mutex_unlock(&branch->lock);

	if (pipe_to_stop) {
		gst_element_set_state(pipe_to_stop, GST_STATE_NULL);
	}
	if (tcp_sink_to_unref) {
		g_signal_handlers_disconnect_by_data(tcp_sink_to_unref, branch);
		gst_object_unref(tcp_sink_to_unref);
	}
	if (appsrc_to_unref) {
		gst_object_unref(appsrc_to_unref);
	}
	if (pipe_to_stop) {
		gst_object_unref(pipe_to_stop);
	}

	if (sub_to_unsub && pipeline) {
		gst_master_pipeline_unsubscribe(pipeline, sub_to_unsub);
	}

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] Stopped and destroyed branch '%s'",
		branch->name ? branch->name : "unnamed");

	bfree(branch->name);
	bfree(branch->host);
	bfree(branch->service);
	bfree(branch->mount_point);
	g_mutex_clear(&branch->lock);
	bfree(branch);
}

void gst_render_hub_stop_branch(struct gst_hub_branch *branch)
{
	if (!branch) return;
	g_mutex_lock(&g_hub_mutex);
	stop_branch_internal(branch);
	g_mutex_unlock(&g_hub_mutex);
}

bool gst_render_hub_is_branch_active(const struct gst_hub_branch *branch)
{
	return branch != NULL && branch->active;
}

int gst_render_hub_get_branch_client_count(const struct gst_hub_branch *branch)
{
	if (!branch) return 0;
	struct gst_hub_branch *mutable_branch = (struct gst_hub_branch *)branch;
	g_mutex_lock(&mutable_branch->lock);
	int count = mutable_branch->active ? mutable_branch->client_count : 0;
	g_mutex_unlock(&mutable_branch->lock);
	return count;
}

void gst_render_hub_shutdown(void)
{
	g_mutex_lock(&g_hub_mutex);
	while (g_branches) {
		stop_branch_internal(g_branches);
	}
	if (g_rtsp_loop) {
		g_main_loop_quit(g_rtsp_loop);
	}
	if (g_rtsp_thread) {
		g_thread_join(g_rtsp_thread);
		g_rtsp_thread = NULL;
	}
	if (g_rtsp_loop) {
		g_main_loop_unref(g_rtsp_loop);
		g_rtsp_loop = NULL;
	}
	if (g_rtsp_context) {
		g_main_context_unref(g_rtsp_context);
		g_rtsp_context = NULL;
	}
	g_mutex_unlock(&g_hub_mutex);
}
