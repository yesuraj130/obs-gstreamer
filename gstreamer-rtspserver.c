/*
 * obs-gstreamer: RTSP and other output branches from the master pipeline
 *
 * RTSP uses proxysink/proxysrc to isolate the RTSP media pipeline lifecycle
 * from the master pipeline. TCP and custom outputs attach directly to hub_tee.
 */

#include "gstreamer-rtspserver.h"
#include "gstreamer-helper.h"
#include <obs-module.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <gst/rtsp-server/rtsp-server.h>
#include <stdio.h>
#include <string.h>

/* Legacy shared-pipeline media subclass; the active RTSP path uses the stock
 * media factory and a proxysink/proxysrc handoff below. */

static gint g_hub_rtpbin_seq = 0;
static gint g_rtsp_stream_seq = 0;
static gint g_hub_branch_bin_seq = 0;

static const char *hub_errorignore_frag(void)
{
	return gst_master_pipeline_has_errorignore()
		? "errorignore ignore-error=true ignore-notlinked=true ignore-eos=true ! "
		: "";
}

typedef struct _HubRTSPMedia {
	GstRTSPMedia parent;
	GMutex lock;
	gst_master_pipeline_t *hub;
	gst_master_branch_t *master_branch;
	GstElement *branch_bin;
	GstElement *rtpbin;
	GstElement *pipe_signal_target;
	gulong pipe_element_added_id;
	GPtrArray *pre_prepare_children;
	GPtrArray *owned_elements;
	char *branch_name;
	GSource *activate_source;
	guint prepare_poll_count;
	guint rtp_parented_polls;
	guint preroll_target_polls;
	bool logged_join_state;
	bool linked_for_preroll;
	bool prepare_pending;
	bool preroll_target_state_seen;
	bool activated;
	bool cleaned_up;
} HubRTSPMedia;

typedef struct _HubRTSPMediaClass {
	GstRTSPMediaClass parent_class;
} HubRTSPMediaClass;

GType hub_rtsp_media_get_type(void);
#define HUB_TYPE_RTSP_MEDIA (hub_rtsp_media_get_type())
#define HUB_RTSP_MEDIA(obj) (G_TYPE_CHECK_INSTANCE_CAST((obj), HUB_TYPE_RTSP_MEDIA, HubRTSPMedia))
#define HUB_IS_RTSP_MEDIA(obj) (G_TYPE_CHECK_INSTANCE_TYPE((obj), HUB_TYPE_RTSP_MEDIA))

G_DEFINE_TYPE(HubRTSPMedia, hub_rtsp_media, GST_TYPE_RTSP_MEDIA)

static GMutex g_rtsp_ctx_mutex;
static GMainContext *g_rtsp_context = NULL;
static GMainLoop *g_rtsp_loop = NULL;
static GThread *g_rtsp_thread = NULL;

static gpointer rtsp_loop_thread_func(gpointer data)
{
	g_main_loop_run((GMainLoop *)data);
	return NULL;
}

static bool ensure_hub_main_loop(void)
{
	g_mutex_lock(&g_rtsp_ctx_mutex);
	if (!g_rtsp_context) {
		GMainContext *new_ctx = g_main_context_new();
		GMainLoop *new_loop = new_ctx ? g_main_loop_new(new_ctx, FALSE) : NULL;
		GError *thread_err = NULL;
		GThread *new_thread = new_loop ? g_thread_try_new("gst_hub_rtsp_loop", rtsp_loop_thread_func, new_loop, &thread_err) : NULL;
		if (!new_thread) {
			blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to start hub main loop thread: %s",
				(thread_err && thread_err->message) ? thread_err->message : "unknown");
			if (thread_err) g_error_free(thread_err);
			if (new_loop) g_main_loop_unref(new_loop);
			if (new_ctx) g_main_context_unref(new_ctx);
			g_mutex_unlock(&g_rtsp_ctx_mutex);
			return false;
		}
		g_rtsp_context = new_ctx;
		g_rtsp_loop = new_loop;
		g_rtsp_thread = new_thread;
	}
	g_mutex_unlock(&g_rtsp_ctx_mutex);
	return true;
}

static GMutex g_hub_cleanup_mutex;
static GCond g_hub_cleanup_cond;
static GHashTable *g_hub_cleanup_pending = NULL;
static gint g_hub_cleanup_total = 0;

static void hub_rtsp_cleanup_begin(gst_master_pipeline_t *hub)
{
	g_mutex_lock(&g_hub_cleanup_mutex);
	g_hub_cleanup_total++;
	if (hub) {
		if (!g_hub_cleanup_pending)
			g_hub_cleanup_pending = g_hash_table_new(g_direct_hash, g_direct_equal);
		gint count = GPOINTER_TO_INT(g_hash_table_lookup(g_hub_cleanup_pending, hub)) + 1;
		g_hash_table_insert(g_hub_cleanup_pending, hub, GINT_TO_POINTER(count));
	}
	g_mutex_unlock(&g_hub_cleanup_mutex);
}

static void hub_rtsp_cleanup_end(gst_master_pipeline_t *hub)
{
	g_mutex_lock(&g_hub_cleanup_mutex);
	if (g_hub_cleanup_total > 0)
		g_hub_cleanup_total--;
	if (hub && g_hub_cleanup_pending) {
		gint count = GPOINTER_TO_INT(g_hash_table_lookup(g_hub_cleanup_pending, hub));
		if (count <= 1)
			g_hash_table_remove(g_hub_cleanup_pending, hub);
		else
			g_hash_table_insert(g_hub_cleanup_pending, hub, GINT_TO_POINTER(count - 1));
	}
	g_cond_broadcast(&g_hub_cleanup_cond);
	g_mutex_unlock(&g_hub_cleanup_mutex);
}

static void hub_rtsp_wait_for_cleanup(gst_master_pipeline_t *hub)
{
	if (!hub) return;

	g_mutex_lock(&g_rtsp_ctx_mutex);
	GMainContext *ctx = g_rtsp_context ? g_main_context_ref(g_rtsp_context) : NULL;
	g_mutex_unlock(&g_rtsp_ctx_mutex);
	if (ctx) {
		bool is_owner = g_main_context_is_owner(ctx);
		g_main_context_unref(ctx);
		if (is_owner) {
			g_mutex_lock(&g_hub_cleanup_mutex);
			gint pending = g_hub_cleanup_pending ? GPOINTER_TO_INT(g_hash_table_lookup(g_hub_cleanup_pending, hub)) : 0;
			g_mutex_unlock(&g_hub_cleanup_mutex);
			if (pending > 0) {
				blog(LOG_WARNING, "[obs-gstreamer-rtspserver] Cannot block on g_rtsp_context while %d async cleanup(s) are pending for hub=%p",
					pending, (void *)hub);
			}
			return;
		}
	}

	g_mutex_lock(&g_hub_cleanup_mutex);
	gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
	bool waited = false;
	while (g_hub_cleanup_pending && GPOINTER_TO_INT(g_hash_table_lookup(g_hub_cleanup_pending, hub)) > 0) {
		waited = true;
		if (!g_cond_wait_until(&g_hub_cleanup_cond, &g_hub_cleanup_mutex, deadline)) {
			blog(LOG_WARNING, "[obs-gstreamer-rtspserver] Timed out waiting for pending RTSP cleanup on hub=%p",
				(void *)hub);
			break;
		}
	}
	g_mutex_unlock(&g_hub_cleanup_mutex);
	if (waited) {
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] Previous bypassed RTSP cleanup completed for hub=%p", (void *)hub);
	}
}

static void hub_rtsp_wait_all_cleanups(void)
{
	g_mutex_lock(&g_rtsp_ctx_mutex);
	GMainContext *ctx = g_rtsp_context ? g_main_context_ref(g_rtsp_context) : NULL;
	g_mutex_unlock(&g_rtsp_ctx_mutex);
	if (ctx) {
		bool is_owner = g_main_context_is_owner(ctx);
		g_main_context_unref(ctx);
		if (is_owner) {
			g_mutex_lock(&g_hub_cleanup_mutex);
			if (g_hub_cleanup_total > 0) {
				blog(LOG_WARNING, "[obs-gstreamer-rtspserver] Cannot block on g_rtsp_context during shutdown with %d pending RTSP cleanup(s)",
					g_hub_cleanup_total);
			} else if (g_hub_cleanup_pending) {
				g_hash_table_destroy(g_hub_cleanup_pending);
				g_hub_cleanup_pending = NULL;
			}
			g_mutex_unlock(&g_hub_cleanup_mutex);
			return;
		}
	}

	g_mutex_lock(&g_hub_cleanup_mutex);
	gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
	while (g_hub_cleanup_total > 0) {
		if (!g_cond_wait_until(&g_hub_cleanup_cond, &g_hub_cleanup_mutex, deadline)) {
			blog(LOG_WARNING, "[obs-gstreamer-rtspserver] Timed out waiting for %d pending RTSP cleanup(s) during shutdown",
				g_hub_cleanup_total);
			break;
		}
	}
	if (g_hub_cleanup_pending && g_hub_cleanup_total == 0) {
		g_hash_table_destroy(g_hub_cleanup_pending);
		g_hub_cleanup_pending = NULL;
	}
	g_mutex_unlock(&g_hub_cleanup_mutex);
}

struct hub_media_weak_ref {
	GWeakRef ref;
};

static struct hub_media_weak_ref *hub_media_weak_ref_new(HubRTSPMedia *media)
{
	struct hub_media_weak_ref *w = g_new0(struct hub_media_weak_ref, 1);
	g_weak_ref_init(&w->ref, media);
	return w;
}

static void hub_media_weak_ref_free(gpointer data)
{
	struct hub_media_weak_ref *w = (struct hub_media_weak_ref *)data;
	if (!w) return;
	g_weak_ref_clear(&w->ref);
	g_free(w);
}

static void hub_media_weak_closure_unref(gpointer data, GClosure *closure)
{
	UNUSED_PARAMETER(closure);
	hub_media_weak_ref_free(data);
}

static gboolean hub_rtsp_media_error_unprepare_idle(gpointer user_data)
{
	GstRTSPMedia *media = GST_RTSP_MEDIA(user_data);
	if (media)
		gst_rtsp_media_unprepare(media);
	return G_SOURCE_REMOVE;
}

static void hub_rtsp_media_error_cb(gst_master_branch_t *branch, const char *error_msg, gpointer user_data)
{
	struct hub_media_weak_ref *w = (struct hub_media_weak_ref *)user_data;
	HubRTSPMedia *self = w ? HUB_RTSP_MEDIA(g_weak_ref_get(&w->ref)) : NULL;
	if (!self || !branch) {
		if (self) g_object_unref(self);
		return;
	}

	blog(LOG_ERROR, "[obs-gstreamer-rtspserver] RTSP branch '%s' isolated after error: %s (master and other mounts unaffected)",
		self->branch_name ? self->branch_name : "RTSP",
		error_msg ? error_msg : "unknown error");

	g_mutex_lock(&self->lock);
	gst_master_branch_t *to_drop = NULL;
	if (self->master_branch == branch) {
		to_drop = self->master_branch;
		self->master_branch = NULL;
	}
	g_mutex_unlock(&self->lock);

	if (to_drop)
		gst_master_pipeline_detach_branch(NULL, to_drop);

	g_mutex_lock(&g_rtsp_ctx_mutex);
	GMainContext *ctx = g_rtsp_context ? g_main_context_ref(g_rtsp_context) : NULL;
	g_mutex_unlock(&g_rtsp_ctx_mutex);

	if (ctx) {
		g_main_context_invoke_full(
			ctx,
			G_PRIORITY_DEFAULT,
			hub_rtsp_media_error_unprepare_idle,
			g_object_ref(self),
			g_object_unref);
		g_main_context_unref(ctx);
	}
	g_object_unref(self);
}

static GstElement *hub_rtsp_media_create_rtpbin(GstRTSPMedia *media)
{
	HubRTSPMedia *self = HUB_RTSP_MEDIA(media);
	gchar *name = g_strdup_printf("hub_rtpbin_%d", g_atomic_int_add(&g_hub_rtpbin_seq, 1) + 1);
	GstElement *rtpbin = gst_element_factory_make("rtpbin", name);

	g_mutex_lock(&self->lock);
	g_clear_object(&self->rtpbin);
	if (rtpbin)
		self->rtpbin = gst_object_ref(rtpbin);
	char *bname = bstrdup(self->branch_name ? self->branch_name : "RTSP");
	g_mutex_unlock(&self->lock);

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_create_rtpbin: created '%s' (%p) for branch='%s'",
		name, (void *)rtpbin, bname ? bname : "RTSP");
	g_free(name);
	bfree(bname);
	return rtpbin;
}

static gboolean hub_rtsp_media_setup_rtpbin(GstRTSPMedia *media, GstElement *rtpbin)
{
	HubRTSPMedia *self = HUB_RTSP_MEDIA(media);
	gboolean ret = TRUE;
	GstRTSPMediaClass *parent_class = GST_RTSP_MEDIA_CLASS(hub_rtsp_media_parent_class);
	if (parent_class->setup_rtpbin)
		ret = parent_class->setup_rtpbin(media, rtpbin);

	g_mutex_lock(&self->lock);
	gst_master_pipeline_t *hub = self->hub ? gst_master_pipeline_ref(self->hub) : NULL;
	GstElement *branch_bin = self->branch_bin ? gst_object_ref(self->branch_bin) : NULL;
	char *bname = bstrdup(self->branch_name ? self->branch_name : "RTSP");
	g_mutex_unlock(&self->lock);

	GstElement *hub_pipe = hub ? gst_master_pipeline_ref_pipe(hub) : NULL;
	GstObject *rtp_parent = rtpbin ? gst_object_get_parent(GST_OBJECT(rtpbin)) : NULL;
	gboolean parent_ok = (hub_pipe && rtp_parent == GST_OBJECT(hub_pipe));
	if (rtp_parent) gst_object_unref(rtp_parent);

	GstState pipe_cur = GST_STATE_VOID_PENDING, pipe_pend = GST_STATE_VOID_PENDING;
	GstState bin_cur = GST_STATE_VOID_PENDING, bin_pend = GST_STATE_VOID_PENDING;
	GstState rtp_cur = GST_STATE_VOID_PENDING, rtp_pend = GST_STATE_VOID_PENDING;
	GstState pay_cur = GST_STATE_VOID_PENDING, pay_pend = GST_STATE_VOID_PENDING;
	GstElement *pay0 = (branch_bin && GST_IS_BIN(branch_bin)) ? gst_bin_get_by_name(GST_BIN(branch_bin), "pay0") : NULL;
	if (hub_pipe) gst_element_get_state(hub_pipe, &pipe_cur, &pipe_pend, 0);
	if (branch_bin) gst_element_get_state(branch_bin, &bin_cur, &bin_pend, 0);
	if (rtpbin) gst_element_get_state(rtpbin, &rtp_cur, &rtp_pend, 0);
	if (pay0) gst_element_get_state(pay0, &pay_cur, &pay_pend, 0);

	GstPad *sink0 = rtpbin ? gst_element_get_static_pad(rtpbin, "send_rtp_sink_0") : NULL;
	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_setup_rtpbin: branch='%s' parent_ret=%d rtpbin=%s parent_ok=%d rtp_state=%s/%s pipe_state=%s/%s bin_state=%s/%s pay0_state=%s/%s has_sink0=%d sink0_linked=%d",
		bname ? bname : "RTSP",
		(int)ret,
		rtpbin ? GST_ELEMENT_NAME(rtpbin) : "(null)",
		parent_ok ? 1 : 0,
		gst_element_state_get_name(rtp_cur),
		gst_element_state_get_name(rtp_pend),
		gst_element_state_get_name(pipe_cur),
		gst_element_state_get_name(pipe_pend),
		gst_element_state_get_name(bin_cur),
		gst_element_state_get_name(bin_pend),
		gst_element_state_get_name(pay_cur),
		gst_element_state_get_name(pay_pend),
		sink0 ? 1 : 0,
		(sink0 && gst_pad_is_linked(sink0)) ? 1 : 0);
	if (sink0) gst_object_unref(sink0);

	/* When hub_pipe is already PAUSED, default_prepare()'s set_state(PAUSED) is a no-op
	 * and leaves a newly added rtpbin in NULL; sync it to match hub_pipe. */
	if (ret && rtpbin && parent_ok && rtp_cur == GST_STATE_NULL && pipe_cur >= GST_STATE_PAUSED) {
		gboolean synced = gst_element_sync_state_with_parent(rtpbin);
		GstState after_cur = GST_STATE_VOID_PENDING, after_pend = GST_STATE_VOID_PENDING;
		gst_element_get_state(rtpbin, &after_cur, &after_pend, 0);
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_setup_rtpbin: synced rtpbin '%s' with hub_pipe (ok=%d state=%s/%s)",
			GST_ELEMENT_NAME(rtpbin), synced ? 1 : 0,
			gst_element_state_get_name(after_cur),
			gst_element_state_get_name(after_pend));
	}

	if (pay0) gst_object_unref(pay0);
	if (hub_pipe) gst_object_unref(hub_pipe);
	if (branch_bin) gst_object_unref(branch_bin);
	if (hub) gst_master_pipeline_unref(hub);
	bfree(bname);
	return ret;
}

static gboolean hub_rtsp_ptr_array_contains(GPtrArray *arr, gconstpointer item)
{
	if (!arr || !item) return FALSE;
	for (guint i = 0; i < arr->len; i++) {
		if (g_ptr_array_index(arr, i) == item)
			return TRUE;
	}
	return FALSE;
}

static GPtrArray *hub_rtsp_snapshot_bin_children(GstElement *pipe)
{
	GPtrArray *list = g_ptr_array_new_with_free_func(gst_object_unref);
	if (!pipe || !GST_IS_BIN(pipe))
		return list;
	GstIterator *it = gst_bin_iterate_elements(GST_BIN(pipe));
	if (!it)
		return list;
	GValue item = G_VALUE_INIT;
	while (gst_iterator_next(it, &item) == GST_ITERATOR_OK) {
		GstElement *child = GST_ELEMENT(g_value_get_object(&item));
		if (child)
			g_ptr_array_add(list, gst_object_ref(child));
		g_value_reset(&item);
	}
	g_value_unset(&item);
	gst_iterator_free(it);
	return list;
}

static gboolean hub_rtsp_is_foreign_hub_element(GstElement *elem, GstElement *own_bin, GstElement *own_rtpbin)
{
	if (!elem || elem == own_bin)
		return TRUE;
	const char *name = GST_ELEMENT_NAME(elem);
	if (!name)
		return FALSE;
	if (elem == own_rtpbin)
		return FALSE;
	if (g_str_has_prefix(name, "hub_appsrc") ||
	    g_str_has_prefix(name, "hub_tee") ||
	    g_str_has_prefix(name, "hub_keepalive_") ||
	    g_str_has_prefix(name, "hub_tcp_bin_") ||
	    g_str_has_prefix(name, "hub_custom_bin_") ||
	    g_str_has_prefix(name, "hub_webrtc_bin_") ||
	    g_str_has_prefix(name, "hub_rtsp_bin_") ||
	    g_str_has_prefix(name, "hub_rtpbin_")) {
		return TRUE;
	}
	return FALSE;
}

static GPtrArray *hub_rtsp_media_capture_owned_elements(HubRTSPMedia *self, GstElement *hub_pipe, bool log_details)
{
	if (!self || !hub_pipe) return NULL;

	g_mutex_lock(&self->lock);
	if (self->cleaned_up) {
		g_mutex_unlock(&self->lock);
		return NULL;
	}
	GPtrArray *snapshot = self->pre_prepare_children ? g_ptr_array_ref(self->pre_prepare_children) : NULL;
	GstElement *branch_bin = self->branch_bin ? gst_object_ref(self->branch_bin) : NULL;
	GstElement *rtpbin = self->rtpbin ? gst_object_ref(self->rtpbin) : NULL;
	if (!self->owned_elements)
		self->owned_elements = g_ptr_array_new_with_free_func(gst_object_unref);
	char *bname = bstrdup(self->branch_name ? self->branch_name : "RTSP");
	g_mutex_unlock(&self->lock);

	GPtrArray *now = hub_rtsp_snapshot_bin_children(hub_pipe);
	for (guint i = 0; i < now->len; i++) {
		GstElement *elem = GST_ELEMENT(g_ptr_array_index(now, i));
		if (!elem || elem == rtpbin)
			continue;
		if (hub_rtsp_is_foreign_hub_element(elem, branch_bin, rtpbin))
			continue;
		if (snapshot && hub_rtsp_ptr_array_contains(snapshot, elem))
			continue;
		g_mutex_lock(&self->lock);
		if (!self->cleaned_up && self->owned_elements &&
		    !hub_rtsp_ptr_array_contains(self->owned_elements, elem))
			g_ptr_array_add(self->owned_elements, gst_object_ref(elem));
		g_mutex_unlock(&self->lock);
	}
	g_ptr_array_unref(now);

	g_mutex_lock(&self->lock);
	GPtrArray *result = g_ptr_array_new_with_free_func(gst_object_unref);
	if (self->owned_elements) {
		for (guint i = 0; i < self->owned_elements->len; i++)
			g_ptr_array_add(result, gst_object_ref(g_ptr_array_index(self->owned_elements, i)));
	}
	g_mutex_unlock(&self->lock);

	if (log_details) {
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] Captured %u gst-rtsp-server stream element(s) in hub_pipe for branch='%s':",
			result->len, bname ? bname : "RTSP");
		for (guint i = 0; i < result->len; i++) {
			GstElement *elem = GST_ELEMENT(g_ptr_array_index(result, i));
			GstState cur = GST_STATE_VOID_PENDING, pend = GST_STATE_VOID_PENDING;
			gst_element_get_state(elem, &cur, &pend, 0);
			GstPad *src = gst_element_get_static_pad(elem, "src");
			GstPad *peer = src ? gst_pad_get_peer(src) : NULL;
			GstObject *peer_parent = peer ? gst_pad_get_parent(peer) : NULL;
			blog(LOG_INFO, "[obs-gstreamer-rtspserver]   elem='%s' state=%s/%s has_src=%d src_linked=%d peer=%s:%s",
				GST_ELEMENT_NAME(elem),
				gst_element_state_get_name(cur),
				gst_element_state_get_name(pend),
				src ? 1 : 0,
				(src && gst_pad_is_linked(src)) ? 1 : 0,
				peer_parent ? GST_OBJECT_NAME(peer_parent) : "(none)",
				peer ? GST_PAD_NAME(peer) : "(none)");
			if (peer_parent) gst_object_unref(peer_parent);
			if (peer) gst_object_unref(peer);
			if (src) gst_object_unref(src);
		}
	}

	if (snapshot) g_ptr_array_unref(snapshot);
	if (branch_bin) gst_object_unref(branch_bin);
	if (rtpbin) gst_object_unref(rtpbin);
	bfree(bname);

	return result;
}

static void hub_rtsp_log_pad_link(const char *label, GstPad *pad)
{
	if (!pad) {
		blog(LOG_INFO, "[obs-gstreamer-rtspserver]   %s: (missing)", label);
		return;
	}
	GstPad *peer = gst_pad_get_peer(pad);
	GstObject *peer_parent = peer ? gst_pad_get_parent(peer) : NULL;
	blog(LOG_INFO, "[obs-gstreamer-rtspserver]   %s: linked=%d peer=%s:%s",
		label,
		gst_pad_is_linked(pad) ? 1 : 0,
		peer_parent ? GST_OBJECT_NAME(peer_parent) : "(none)",
		peer ? GST_PAD_NAME(peer) : "(none)");
	if (peer_parent) gst_object_unref(peer_parent);
	if (peer) gst_object_unref(peer);
}

static void hub_rtsp_log_join_state(HubRTSPMedia *self, GstElement *hub_pipe, const char *tag, bool allow_media_queries)
{
	if (!self || !hub_pipe) return;

	g_mutex_lock(&self->lock);
	GstElement *rtpbin = self->rtpbin ? gst_object_ref(self->rtpbin) : NULL;
	GstElement *branch_bin = self->branch_bin ? gst_object_ref(self->branch_bin) : NULL;
	GPtrArray *snapshot = self->pre_prepare_children ? g_ptr_array_ref(self->pre_prepare_children) : NULL;
	char *bname = bstrdup(self->branch_name ? self->branch_name : "RTSP");
	g_mutex_unlock(&self->lock);

	GstObject *rtp_parent = rtpbin ? gst_object_get_parent(GST_OBJECT(rtpbin)) : NULL;
	GstState pipe_cur = GST_STATE_VOID_PENDING, pipe_pend = GST_STATE_VOID_PENDING;
	GstState bin_cur = GST_STATE_VOID_PENDING, bin_pend = GST_STATE_VOID_PENDING;
	GstState pay_cur = GST_STATE_VOID_PENDING, pay_pend = GST_STATE_VOID_PENDING;
	GstState rtp_cur = GST_STATE_VOID_PENDING, rtp_pend = GST_STATE_VOID_PENDING;
	GstElement *pay0 = (branch_bin && GST_IS_BIN(branch_bin)) ? gst_bin_get_by_name(GST_BIN(branch_bin), "pay0") : NULL;
	gst_element_get_state(hub_pipe, &pipe_cur, &pipe_pend, 0);
	if (branch_bin) gst_element_get_state(branch_bin, &bin_cur, &bin_pend, 0);
	if (pay0) gst_element_get_state(pay0, &pay_cur, &pay_pend, 0);
	if (rtpbin) gst_element_get_state(rtpbin, &rtp_cur, &rtp_pend, 0);

	if (allow_media_queries) {
		guint n_streams = gst_rtsp_media_n_streams(GST_RTSP_MEDIA(self));
		GstRTSPMediaStatus media_status = gst_rtsp_media_get_status(GST_RTSP_MEDIA(self));
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] join_state [%s] branch='%s': status=%d pipe=%s/%s bin=%s/%s pay0=%s/%s rtpbin=%s parent_ok=%d state=%s/%s n_streams=%u",
			tag ? tag : "?",
			bname ? bname : "RTSP",
			(int)media_status,
			gst_element_state_get_name(pipe_cur),
			gst_element_state_get_name(pipe_pend),
			gst_element_state_get_name(bin_cur),
			gst_element_state_get_name(bin_pend),
			gst_element_state_get_name(pay_cur),
			gst_element_state_get_name(pay_pend),
			rtpbin ? GST_ELEMENT_NAME(rtpbin) : "(null)",
			(rtp_parent == GST_OBJECT(hub_pipe)) ? 1 : 0,
			gst_element_state_get_name(rtp_cur),
			gst_element_state_get_name(rtp_pend),
			n_streams);

		if (rtpbin) {
			for (guint i = 0; i < n_streams; i++) {
				GstRTSPStream *stream = gst_rtsp_media_get_stream(GST_RTSP_MEDIA(self), i);
				guint idx = stream ? gst_rtsp_stream_get_index(stream) : i;
				if (idx == (guint)-1) idx = i;
				gboolean is_complete = stream ? gst_rtsp_stream_is_complete(stream) : FALSE;

				gchar *sink_name = g_strdup_printf("send_rtp_sink_%u", idx);
				gchar *src_name = g_strdup_printf("send_rtp_src_%u", idx);
				GstPad *sink_pad = gst_element_get_static_pad(rtpbin, sink_name);
				GstPad *src_pad = gst_element_get_static_pad(rtpbin, src_name);
				GstPad *stream_src = stream ? gst_rtsp_stream_get_srcpad(stream) : NULL;

				hub_rtsp_log_pad_link(sink_name, sink_pad);
				hub_rtsp_log_pad_link(src_name, src_pad);
				hub_rtsp_log_pad_link("stream_srcpad", stream_src);
				blog(LOG_INFO, "[obs-gstreamer-rtspserver]   stream[%u]: idx=%u complete=%d",
					i, idx, is_complete ? 1 : 0);

				if (stream_src) gst_object_unref(stream_src);
				if (sink_pad) gst_object_unref(sink_pad);
				if (src_pad) gst_object_unref(src_pad);
				g_free(sink_name);
				g_free(src_name);
			}
		}
	} else {
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] join_state [%s] branch='%s': pipe=%s/%s bin=%s/%s pay0=%s/%s rtpbin=%s parent_ok=%d state=%s/%s",
			tag ? tag : "?",
			bname ? bname : "RTSP",
			gst_element_state_get_name(pipe_cur),
			gst_element_state_get_name(pipe_pend),
			gst_element_state_get_name(bin_cur),
			gst_element_state_get_name(bin_pend),
			gst_element_state_get_name(pay_cur),
			gst_element_state_get_name(pay_pend),
			rtpbin ? GST_ELEMENT_NAME(rtpbin) : "(null)",
			(rtp_parent == GST_OBJECT(hub_pipe)) ? 1 : 0,
			gst_element_state_get_name(rtp_cur),
			gst_element_state_get_name(rtp_pend));
	}
	if (pay0) gst_object_unref(pay0);
	if (rtp_parent) gst_object_unref(rtp_parent);

	GPtrArray *now = hub_rtsp_snapshot_bin_children(hub_pipe);
	guint added = 0;
	for (guint i = 0; i < now->len; i++) {
		GstElement *elem = GST_ELEMENT(g_ptr_array_index(now, i));
		if (!elem || elem == branch_bin)
			continue;
		if (snapshot && hub_rtsp_ptr_array_contains(snapshot, elem))
			continue;
		added++;
		GstState cur = GST_STATE_VOID_PENDING, pend = GST_STATE_VOID_PENDING;
		gst_element_get_state(elem, &cur, &pend, 0);
		GstPad *src = gst_element_get_static_pad(elem, "src");
		GstPad *peer = src ? gst_pad_get_peer(src) : NULL;
		GstObject *pp = peer ? gst_pad_get_parent(peer) : NULL;
		blog(LOG_INFO, "[obs-gstreamer-rtspserver]   added_child '%s' state=%s/%s src_linked=%d peer=%s:%s",
			GST_ELEMENT_NAME(elem),
			gst_element_state_get_name(cur),
			gst_element_state_get_name(pend),
			(src && gst_pad_is_linked(src)) ? 1 : 0,
			pp ? GST_OBJECT_NAME(pp) : "(none)",
			peer ? GST_PAD_NAME(peer) : "(none)");
		if (pp) gst_object_unref(pp);
		if (peer) gst_object_unref(peer);
		if (src) gst_object_unref(src);
	}
	if (added == 0)
		blog(LOG_INFO, "[obs-gstreamer-rtspserver]   added_child: (none)");

	g_ptr_array_unref(now);
	if (snapshot) g_ptr_array_unref(snapshot);
	if (branch_bin) gst_object_unref(branch_bin);
	if (rtpbin) gst_object_unref(rtpbin);
	bfree(bname);
}

static void hub_rtsp_media_disconnect_element_added(HubRTSPMedia *self)
{
	if (!self) return;
	g_mutex_lock(&self->lock);
	GstElement *target = self->pipe_signal_target;
	gulong sig_id = self->pipe_element_added_id;
	self->pipe_signal_target = NULL;
	self->pipe_element_added_id = 0;
	g_mutex_unlock(&self->lock);

	if (target && sig_id) {
		if (g_signal_handler_is_connected(target, sig_id))
			g_signal_handler_disconnect(target, sig_id);
	}
	if (target)
		gst_object_unref(target);
}

static void hub_rtsp_pipe_element_added_cb(GstBin *bin, GstElement *element, gpointer user_data)
{
	struct hub_media_weak_ref *w = (struct hub_media_weak_ref *)user_data;
	HubRTSPMedia *self = w ? HUB_RTSP_MEDIA(g_weak_ref_get(&w->ref)) : NULL;
	if (!self || !bin || !element) {
		if (self) g_object_unref(self);
		return;
	}

	g_mutex_lock(&self->lock);
	bool skip = self->cleaned_up || !self->prepare_pending;
	GstElement *rtpbin = self->rtpbin ? gst_object_ref(self->rtpbin) : NULL;
	GstElement *branch_bin = self->branch_bin ? gst_object_ref(self->branch_bin) : NULL;
	GPtrArray *snapshot = self->pre_prepare_children ? g_ptr_array_ref(self->pre_prepare_children) : NULL;
	char *bname = bstrdup(self->branch_name ? self->branch_name : "RTSP");
	g_mutex_unlock(&self->lock);

	if (!skip) {
		bool is_ours = (element == rtpbin) ||
			(!hub_rtsp_is_foreign_hub_element(element, branch_bin, rtpbin) &&
			 !(snapshot && hub_rtsp_ptr_array_contains(snapshot, element)));
		if (is_ours && element == rtpbin) {
			GstState pipe_cur = GST_STATE_VOID_PENDING, elem_cur = GST_STATE_VOID_PENDING;
			gst_element_get_state(GST_ELEMENT(bin), &pipe_cur, NULL, 0);
			gst_element_get_state(element, &elem_cur, NULL, 0);
			if (pipe_cur >= GST_STATE_PAUSED && elem_cur == GST_STATE_NULL) {
				gboolean synced = gst_element_sync_state_with_parent(element);
				GstState after_cur = GST_STATE_VOID_PENDING, after_pend = GST_STATE_VOID_PENDING;
				gst_element_get_state(element, &after_cur, &after_pend, 0);
				blog(LOG_INFO, "[obs-gstreamer-rtspserver] element-added synced '%s' with hub_pipe for branch='%s' (ok=%d state=%s/%s)",
					GST_ELEMENT_NAME(element),
					bname ? bname : "RTSP",
					synced ? 1 : 0,
					gst_element_state_get_name(after_cur),
					gst_element_state_get_name(after_pend));
			}
		} else if (is_ours) {
			/* Do NOT sync gst_rtsp_stream_join_bin() helper elements (e.g. appsrc_stream_0,
			 * multiudpsink, appsink, funnel) inside element-added: gst_bin_add() fires
			 * BEFORE join_bin links their pads, so syncing a live appsrc here starts its
			 * streaming task unlinked (not-linked -1). Let join_bin() link and sync them;
			 * only track ownership here for deterministic cleanup on disconnect/error. */
			g_mutex_lock(&self->lock);
			if (!self->cleaned_up) {
				if (!self->owned_elements)
					self->owned_elements = g_ptr_array_new_with_free_func(gst_object_unref);
				if (!hub_rtsp_ptr_array_contains(self->owned_elements, element))
					g_ptr_array_add(self->owned_elements, gst_object_ref(element));
			}
			gst_master_pipeline_t *hub_ref = (!self->cleaned_up && self->hub) ? gst_master_pipeline_ref(self->hub) : NULL;
			gst_master_branch_t *branch_ref = (!self->cleaned_up && self->master_branch) ? gst_master_branch_ref(self->master_branch) : NULL;
			g_mutex_unlock(&self->lock);

			if (hub_ref && branch_ref)
				gst_master_pipeline_add_branch_extra_element(hub_ref, branch_ref, element);
			if (branch_ref) gst_master_branch_unref(branch_ref);
			if (hub_ref) gst_master_pipeline_unref(hub_ref);

			blog(LOG_INFO, "[obs-gstreamer-rtspserver] element-added recorded stream element '%s' for branch='%s'",
				GST_ELEMENT_NAME(element),
				bname ? bname : "RTSP");
		}
	}

	if (snapshot) g_ptr_array_unref(snapshot);
	if (branch_bin) gst_object_unref(branch_bin);
	if (rtpbin) gst_object_unref(rtpbin);
	bfree(bname);
	g_object_unref(self);
}

static bool hub_rtsp_media_link_for_preroll(HubRTSPMedia *self, const char *reason)
{
	if (!self) return false;

	g_mutex_lock(&self->lock);
	if (self->cleaned_up || self->linked_for_preroll || !self->hub || !self->branch_bin) {
		g_mutex_unlock(&self->lock);
		return false;
	}
	self->linked_for_preroll = true;
	gst_master_pipeline_t *hub = gst_master_pipeline_ref(self->hub);
	gst_master_branch_t *branch = self->master_branch ? gst_master_branch_ref(self->master_branch) : NULL;
	GstElement *branch_bin = gst_object_ref(self->branch_bin);
	GstElement *rtpbin = self->rtpbin ? gst_object_ref(self->rtpbin) : NULL;
	char *bname = bstrdup(self->branch_name ? self->branch_name : "RTSP");
	g_mutex_unlock(&self->lock);

	GstElement *hub_pipe = gst_master_pipeline_ref_pipe(hub);
	if (hub_pipe)
		hub_rtsp_log_join_state(self, hub_pipe, reason ? reason : "link_preroll", false);

	if (rtpbin && hub_pipe) {
		GstState pipe_cur = GST_STATE_VOID_PENDING, rtp_cur = GST_STATE_VOID_PENDING;
		gst_element_get_state(hub_pipe, &pipe_cur, NULL, 0);
		gst_element_get_state(rtpbin, &rtp_cur, NULL, 0);
		if (rtp_cur == GST_STATE_NULL && pipe_cur >= GST_STATE_PAUSED)
			gst_element_sync_state_with_parent(rtpbin);
	}

	/* Link hub_tee -> branch_bin:sink AFTER default_prepare() has added rtpbin and
	 * installed pay0:src's preroll BLOCK_DOWNSTREAM probe, then set hub->pipe to PLAYING
	 * and request a keyframe so pay0:src prerolls cleanly and wakes wait_preroll(). */
	if (!branch && hub_pipe && branch_bin) {
		GstObject *bin_parent = gst_object_get_parent(GST_OBJECT(branch_bin));
		gboolean already_in_pipe = (bin_parent == GST_OBJECT(hub_pipe));
		if (bin_parent) gst_object_unref(bin_parent);

		blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_link_for_preroll (%s, branch='%s'): %s branch_bin=%p into hub_pipe=%p",
			reason ? reason : "unknown",
			bname ? bname : "RTSP",
			already_in_pipe ? "linking" : "attaching",
			(void *)branch_bin,
			(void *)hub_pipe);

		struct hub_media_weak_ref *weak_self = hub_media_weak_ref_new(self);
		branch = already_in_pipe
			? gst_master_pipeline_link_branch_deferred_with_error_cb(
				hub, branch_bin, bname ? bname : "RTSP", true,
				hub_rtsp_media_error_cb, weak_self, hub_media_weak_ref_free)
			: gst_master_pipeline_attach_branch_deferred_with_error_cb(
				hub, branch_bin, bname ? bname : "RTSP", true,
				hub_rtsp_media_error_cb, weak_self, hub_media_weak_ref_free);
		if (!branch) {
			blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to link RTSP branch '%s' to hub_tee for preroll",
				bname ? bname : "RTSP");
			if (hub_pipe) gst_object_unref(hub_pipe);
			if (rtpbin) gst_object_unref(rtpbin);
			gst_object_unref(branch_bin);
			bfree(bname);
			gst_master_pipeline_unref(hub);
			return false;
		}

		g_mutex_lock(&self->lock);
		bool aborted_during_link = self->cleaned_up;
		if (!aborted_during_link && !self->master_branch)
			self->master_branch = gst_master_branch_ref(branch);
		g_mutex_unlock(&self->lock);

		if (aborted_during_link) {
			gst_master_pipeline_detach_branch(hub, branch);
			if (hub_pipe) gst_object_unref(hub_pipe);
			if (rtpbin) gst_object_unref(rtpbin);
			gst_object_unref(branch_bin);
			bfree(bname);
			gst_master_pipeline_unref(hub);
			return false;
		}
	}

	if (branch) {
		if (rtpbin)
			gst_master_pipeline_set_branch_aux_element(hub, branch, rtpbin);

		g_mutex_lock(&self->lock);
		bool still_valid = !self->cleaned_up;
		GPtrArray *extra_copy = (still_valid && self->owned_elements) ? g_ptr_array_ref(self->owned_elements) : NULL;
		g_mutex_unlock(&self->lock);

		if (extra_copy) {
			for (guint i = 0; i < extra_copy->len; i++) {
				GstElement *elem = GST_ELEMENT(g_ptr_array_index(extra_copy, i));
				if (elem)
					gst_master_pipeline_add_branch_extra_element(hub, branch, elem);
			}
			g_ptr_array_unref(extra_copy);
		}

		if (still_valid) {
			blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_link_for_preroll (%s, branch='%s'): activating destination on hub_tee for preroll",
				reason ? reason : "unknown",
				bname ? bname : "RTSP");
			gst_master_pipeline_set_branch_active(hub, branch, true);
			gst_master_pipeline_request_keyframe(hub);
		}
		gst_master_branch_unref(branch);
	}

	if (hub_pipe) gst_object_unref(hub_pipe);
	if (rtpbin) gst_object_unref(rtpbin);
	gst_object_unref(branch_bin);
	bfree(bname);
	gst_master_pipeline_unref(hub);
	return true;
}

static void hub_rtsp_media_on_prepared(HubRTSPMedia *self, const char *reason)
{
	if (!self) return;

	g_mutex_lock(&self->lock);
	bool need_link = !self->linked_for_preroll && !self->cleaned_up && self->hub && self->branch_bin;
	g_mutex_unlock(&self->lock);

	if (need_link)
		hub_rtsp_media_link_for_preroll(self, reason ? reason : "prepared_fallback");

	g_mutex_lock(&self->lock);
	if (self->cleaned_up || self->activated || !self->hub) {
		g_mutex_unlock(&self->lock);
		return;
	}
	self->activated = true;
	self->prepare_pending = false;
	GSource *src = self->activate_source;
	self->activate_source = NULL;
	gst_master_pipeline_t *hub = gst_master_pipeline_ref(self->hub);
	gst_master_branch_t *branch = self->master_branch ? gst_master_branch_ref(self->master_branch) : NULL;
	GstElement *rtpbin = self->rtpbin ? gst_object_ref(self->rtpbin) : NULL;
	char *bname = bstrdup(self->branch_name ? self->branch_name : "RTSP");
	g_mutex_unlock(&self->lock);

	hub_rtsp_media_disconnect_element_added(self);

	if (src) {
		g_source_destroy(src);
		g_source_unref(src);
	}

	GstElement *hub_pipe = gst_master_pipeline_ref_pipe(hub);
	if (hub_pipe)
		hub_rtsp_log_join_state(self, hub_pipe, reason ? reason : "prepared", true);

	GPtrArray *owned = hub_pipe ? hub_rtsp_media_capture_owned_elements(self, hub_pipe, true) : NULL;
	if (branch) {
		if (rtpbin)
			gst_master_pipeline_set_branch_aux_element(hub, branch, rtpbin);
		if (owned) {
			for (guint i = 0; i < owned->len; i++) {
				GstElement *elem = GST_ELEMENT(g_ptr_array_index(owned, i));
				gst_master_pipeline_add_branch_extra_element(hub, branch, elem);
			}
		}
		gst_master_pipeline_request_keyframe(hub);
		gst_master_branch_unref(branch);
	}

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_on_prepared (%s, branch='%s'): attached %u stream element(s) to branch",
		reason ? reason : "prepared",
		bname ? bname : "RTSP",
		owned ? owned->len : 0U);

	if (owned) g_ptr_array_unref(owned);
	if (hub_pipe) gst_object_unref(hub_pipe);
	if (rtpbin) gst_object_unref(rtpbin);
	bfree(bname);
	gst_master_pipeline_unref(hub);
}

static gboolean hub_rtsp_media_activate_timer_cb(gpointer user_data)
{
	HubRTSPMedia *self = HUB_RTSP_MEDIA(user_data);

	g_mutex_lock(&self->lock);
	if (self->cleaned_up || self->activated || !self->prepare_pending || !self->hub) {
		GSource *cur = g_main_current_source();
		GSource *to_unref = (self->activate_source == cur) ? self->activate_source : NULL;
		if (to_unref)
			self->activate_source = NULL;
		g_mutex_unlock(&self->lock);
		if (to_unref)
			g_source_unref(to_unref);
		return G_SOURCE_REMOVE;
	}
	self->prepare_poll_count++;
	guint polls = self->prepare_poll_count;
	bool already_linked = self->linked_for_preroll;
	gst_master_pipeline_t *hub = gst_master_pipeline_ref(self->hub);
	GstElement *rtpbin = self->rtpbin ? gst_object_ref(self->rtpbin) : NULL;
	char *bname = bstrdup(self->branch_name ? self->branch_name : "RTSP");
	g_mutex_unlock(&self->lock);

	GstElement *hub_pipe = gst_master_pipeline_ref_pipe(hub);

	if (already_linked) {
		/* Nudge encoder for IDR every ~240ms while waiting for preroll/join_bin() to complete */
		if (polls % 12U == 0U)
			gst_master_pipeline_request_keyframe(hub);
		if (hub_pipe) gst_object_unref(hub_pipe);
		if (rtpbin) gst_object_unref(rtpbin);
		gst_master_pipeline_unref(hub);
		bfree(bname);
		return G_SOURCE_CONTINUE;
	}

	bool parent_ok = false;
	if (hub_pipe && rtpbin) {
		GstObject *rtp_parent = gst_object_get_parent(GST_OBJECT(rtpbin));
		parent_ok = (rtp_parent == GST_OBJECT(hub_pipe));
		if (rtp_parent) gst_object_unref(rtp_parent);
		if (parent_ok) {
			GstState pipe_cur = GST_STATE_VOID_PENDING, rtp_cur = GST_STATE_VOID_PENDING;
			gst_element_get_state(hub_pipe, &pipe_cur, NULL, 0);
			gst_element_get_state(rtpbin, &rtp_cur, NULL, 0);
			if (rtp_cur == GST_STATE_NULL && pipe_cur >= GST_STATE_PAUSED)
				gst_element_sync_state_with_parent(rtpbin);
		}
	}

	if (rtpbin) gst_object_unref(rtpbin);

	if (!parent_ok) {
		if (hub_pipe && polls == 5) {
			g_mutex_lock(&self->lock);
			bool should_log = !self->logged_join_state;
			if (should_log)
				self->logged_join_state = true;
			g_mutex_unlock(&self->lock);
			if (should_log)
				hub_rtsp_log_join_state(self, hub_pipe, "wait_rtpbin_100ms", false);
		}
		if (polls < 250) {
			if (hub_pipe) gst_object_unref(hub_pipe);
			gst_master_pipeline_unref(hub);
			bfree(bname);
			return G_SOURCE_CONTINUE;
		}
		blog(LOG_WARNING, "[obs-gstreamer-rtspserver] Timed out waiting for rtpbin parent after %u ms (branch='%s')",
			polls * 20U, bname ? bname : "RTSP");
		if (hub_pipe) gst_object_unref(hub_pipe);
		gst_master_pipeline_unref(hub);
		g_mutex_lock(&self->lock);
		GSource *cur = g_main_current_source();
		GSource *to_unref = (self->activate_source == cur) ? self->activate_source : NULL;
		if (to_unref)
			self->activate_source = NULL;
		g_mutex_unlock(&self->lock);
		if (to_unref)
			g_source_unref(to_unref);
		bfree(bname);
		return G_SOURCE_REMOVE;
	}

	/* Wait for rtpbin setup, then for start_preroll() to request PAUSED. The
	 * latter happens after gst_rtsp_stream_join_bin() installs its probes. */
	g_mutex_lock(&self->lock);
	self->rtp_parented_polls++;
	guint ppolls = self->rtp_parented_polls;
	g_mutex_unlock(&self->lock);

	if (ppolls < 2) {
		if (hub_pipe) gst_object_unref(hub_pipe);
		gst_master_pipeline_unref(hub);
		bfree(bname);
		return G_SOURCE_CONTINUE;
	}

	g_mutex_lock(&self->lock);
	if (self->preroll_target_state_seen)
		self->preroll_target_polls++;
	guint preroll_polls = self->preroll_target_polls;
	g_mutex_unlock(&self->lock);
	if (preroll_polls < 2) {
		if (hub_pipe) gst_object_unref(hub_pipe);
		gst_master_pipeline_unref(hub);
		bfree(bname);
		return G_SOURCE_CONTINUE;
	}

	if (hub_pipe) gst_object_unref(hub_pipe);
	gst_master_pipeline_unref(hub);
	bfree(bname);

	hub_rtsp_media_link_for_preroll(self, "preroll_timer");
	return G_SOURCE_CONTINUE;
}

static void hub_rtsp_media_target_state_cb(GstRTSPMedia *media, gint state, gpointer user_data)
{
	UNUSED_PARAMETER(user_data);
	if (state != GST_STATE_PAUSED || !HUB_IS_RTSP_MEDIA(media))
		return;

	HubRTSPMedia *self = HUB_RTSP_MEDIA(media);
	g_mutex_lock(&self->lock);
	if (!self->cleaned_up && self->prepare_pending) {
		self->preroll_target_state_seen = true;
		self->preroll_target_polls = 0;
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] RTSP requested PAUSED preroll (branch='%s'); deferring hub activation",
			self->branch_name ? self->branch_name : "RTSP");
	}
	g_mutex_unlock(&self->lock);
}

static void hub_rtsp_media_prepared_cb(GstRTSPMedia *media, gpointer user_data)
{
	UNUSED_PARAMETER(user_data);
	if (!media || !HUB_IS_RTSP_MEDIA(media))
		return;
	HubRTSPMedia *self = HUB_RTSP_MEDIA(media);
	blog(LOG_INFO, "[obs-gstreamer-rtspserver] RTSP media prepared (branch='%s')",
		self->branch_name ? self->branch_name : "RTSP");
	hub_rtsp_media_on_prepared(self, "prepared");
}

static gboolean hub_rtsp_is_linked_to_other_rtpbin(GstElement *elem, GstElement *own_rtpbin, GstElement *hub_pipe)
{
	if (!elem) return FALSE;
	GstIterator *it = gst_element_iterate_pads(elem);
	if (!it) return FALSE;
	gboolean foreign = FALSE;
	GValue item = G_VALUE_INIT;
	while (!foreign && gst_iterator_next(it, &item) == GST_ITERATOR_OK) {
		GstPad *pad = GST_PAD(g_value_get_object(&item));
		GstPad *peer = pad ? gst_pad_get_peer(pad) : NULL;
		if (peer) {
			GstObject *cur = gst_pad_get_parent(peer);
			while (cur && cur != GST_OBJECT(hub_pipe)) {
				const char *cname = GST_OBJECT_NAME(cur);
				if (cname && g_str_has_prefix(cname, "hub_rtpbin_") && cur != GST_OBJECT(own_rtpbin)) {
					foreign = TRUE;
					break;
				}
				GstObject *next = gst_object_get_parent(cur);
				gst_object_unref(cur);
				cur = next;
			}
			if (cur) gst_object_unref(cur);
			gst_object_unref(peer);
		}
		g_value_reset(&item);
	}
	g_value_unset(&item);
	gst_iterator_free(it);
	return foreign;
}

static void hub_rtsp_media_remove_elements_from_pipe(GstElement *hub_pipe, GstElement *rtpbin, GPtrArray *owned_elements, GstElement *branch_bin, const char *bname)
{
	if (owned_elements) {
		for (guint i = 0; i < owned_elements->len; i++) {
			GstElement *elem = GST_ELEMENT(g_ptr_array_index(owned_elements, i));
			if (!elem || elem == rtpbin || elem == branch_bin)
				continue;
			GstObject *parent = gst_object_get_parent(GST_OBJECT(elem));
			if (hub_pipe && parent == GST_OBJECT(hub_pipe)) {
				if (hub_rtsp_is_linked_to_other_rtpbin(elem, rtpbin, hub_pipe)) {
					blog(LOG_WARNING, "[obs-gstreamer-rtspserver] hub_rtsp_media_cleanup_branch: skipping element '%s' linked to another hub_rtpbin ('%s')",
						GST_ELEMENT_NAME(elem), bname ? bname : "RTSP");
				} else {
					blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_cleanup_branch: removing leftover stream element '%s' from hub_pipe ('%s')",
						GST_ELEMENT_NAME(elem), bname ? bname : "RTSP");
					gst_element_set_state(elem, GST_STATE_NULL);
					gst_bin_remove(GST_BIN(hub_pipe), elem);
				}
			} else if (!parent && !hub_rtsp_is_linked_to_other_rtpbin(elem, rtpbin, hub_pipe)) {
				/* gst_rtsp_stream_leave_bin() can remove elements such as appsrc_stream_0
				 * from hub_pipe without resetting them to GST_STATE_NULL, leaving their
				 * task thread running. Explicitly stop unparented elements here. */
				GstState e_cur = GST_STATE_VOID_PENDING, e_pend = GST_STATE_VOID_PENDING;
				gst_element_get_state(elem, &e_cur, &e_pend, 0);
				if (e_cur != GST_STATE_NULL || e_pend != GST_STATE_NULL) {
					blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_cleanup_branch: stopping unparented stream element '%s' (%s/%s -> NULL, '%s')",
						GST_ELEMENT_NAME(elem),
						gst_element_state_get_name(e_cur),
						gst_element_state_get_name(e_pend),
						bname ? bname : "RTSP");
					gst_element_set_state(elem, GST_STATE_NULL);
				}
			}
			if (parent) gst_object_unref(parent);
		}
	}

	if (rtpbin) {
		GstObject *rtp_parent = gst_object_get_parent(GST_OBJECT(rtpbin));
		if (hub_pipe && rtp_parent == GST_OBJECT(hub_pipe)) {
			blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_cleanup_branch: removing rtpbin '%s' from hub_pipe ('%s')",
				GST_ELEMENT_NAME(rtpbin), bname ? bname : "RTSP");
			gst_element_set_state(rtpbin, GST_STATE_NULL);
			gst_bin_remove(GST_BIN(hub_pipe), rtpbin);
		} else if (!rtp_parent) {
			GstState r_cur = GST_STATE_VOID_PENDING, r_pend = GST_STATE_VOID_PENDING;
			gst_element_get_state(rtpbin, &r_cur, &r_pend, 0);
			if (r_cur != GST_STATE_NULL || r_pend != GST_STATE_NULL)
				gst_element_set_state(rtpbin, GST_STATE_NULL);
		}
		if (rtp_parent) gst_object_unref(rtp_parent);
	}

	if (branch_bin) {
		gst_element_set_locked_state(branch_bin, FALSE);
		GstObject *parent = gst_object_get_parent(GST_OBJECT(branch_bin));
		if (hub_pipe && parent == GST_OBJECT(hub_pipe)) {
			blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_cleanup_branch: removing branch_bin '%s' from hub_pipe ('%s')",
				GST_ELEMENT_NAME(branch_bin), bname ? bname : "RTSP");
			gst_element_set_state(branch_bin, GST_STATE_NULL);
			gst_bin_remove(GST_BIN(hub_pipe), branch_bin);
		} else if (!parent) {
			GstState b_cur = GST_STATE_VOID_PENDING, b_pend = GST_STATE_VOID_PENDING;
			gst_element_get_state(branch_bin, &b_cur, &b_pend, 0);
			if (b_cur != GST_STATE_NULL || b_pend != GST_STATE_NULL)
				gst_element_set_state(branch_bin, GST_STATE_NULL);
		}
		if (parent) gst_object_unref(parent);
	}
}

struct hub_rtsp_async_leave_ctx {
	HubRTSPMedia *self;
	GstRTSPMedia *media;
	gst_master_pipeline_t *hub;
	GstElement *hub_pipe;
	GstElement *rtpbin;
	GstElement *branch_bin;
	GPtrArray *owned_elements;
	char *branch_name;
};

static void hub_rtsp_async_leave_ctx_free(gpointer data)
{
	struct hub_rtsp_async_leave_ctx *ctx = (struct hub_rtsp_async_leave_ctx *)data;
	if (!ctx) return;
	if (ctx->hub) hub_rtsp_cleanup_end(ctx->hub);
	if (ctx->self) g_object_unref(ctx->self);
	if (ctx->media) gst_object_unref(ctx->media);
	if (ctx->hub) gst_master_pipeline_unref(ctx->hub);
	if (ctx->hub_pipe) gst_object_unref(ctx->hub_pipe);
	if (ctx->rtpbin) gst_object_unref(ctx->rtpbin);
	if (ctx->branch_bin) gst_object_unref(ctx->branch_bin);
	if (ctx->owned_elements) g_ptr_array_unref(ctx->owned_elements);
	bfree(ctx->branch_name);
	g_free(ctx);
}

static gboolean hub_rtsp_media_async_leave_cb(gpointer user_data)
{
	struct hub_rtsp_async_leave_ctx *ctx = (struct hub_rtsp_async_leave_ctx *)user_data;
	if (!ctx) return G_SOURCE_REMOVE;

	const char *bname = ctx->branch_name ? ctx->branch_name : "RTSP";
	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_async_leave_cb: enter (branch='%s', had_rtpbin=%d, had_owned=%u)",
		bname, ctx->rtpbin ? 1 : 0, ctx->owned_elements ? ctx->owned_elements->len : 0U);

	if (ctx->media && ctx->hub_pipe && ctx->rtpbin) {
		guint n_streams = gst_rtsp_media_n_streams(ctx->media);
		for (guint i = 0; i < n_streams; i++) {
			GstRTSPStream *stream = gst_rtsp_media_get_stream(ctx->media, i);
			if (stream)
				gst_rtsp_stream_leave_bin(stream, GST_BIN(ctx->hub_pipe), ctx->rtpbin);
		}
	}

	hub_rtsp_media_remove_elements_from_pipe(ctx->hub_pipe, ctx->rtpbin, ctx->owned_elements, ctx->branch_bin, bname);

	if (ctx->media) {
		GstPipeline *dummy = GST_PIPELINE(gst_pipeline_new("hub-rtsp-dummy"));
		if (dummy) {
			gst_rtsp_media_take_pipeline(ctx->media, dummy);
			if (ctx->rtpbin) {
				GstObject *rtp_parent = gst_object_get_parent(GST_OBJECT(ctx->rtpbin));
				if (rtp_parent == NULL)
					gst_bin_add(GST_BIN(dummy), ctx->rtpbin);
				else
					gst_object_unref(rtp_parent);
			}
			gst_element_set_state(GST_ELEMENT(dummy), GST_STATE_NULL);
		}
	}

	if (ctx->hub)
		gst_master_pipeline_ensure_paused(ctx->hub);

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_async_leave_cb: exit (branch='%s')", bname);
	return G_SOURCE_REMOVE;
}

static gst_master_pipeline_t *hub_rtsp_media_cleanup_branch(HubRTSPMedia *self, GstRTSPMedia *media, bool swap_dummy_pipeline, bool defer_leave_on_ctx, const char *reason)
{
	if (!self) return NULL;
	hub_rtsp_media_disconnect_element_added(self);

	g_mutex_lock(&self->lock);
	self->prepare_pending = false;
	GSource *src = self->activate_source;
	self->activate_source = NULL;
	if (self->cleaned_up && !self->master_branch && !self->rtpbin && !self->branch_bin && !self->hub &&
	    !self->owned_elements && !self->pre_prepare_children) {
		g_mutex_unlock(&self->lock);
		if (src) {
			g_source_destroy(src);
			g_source_unref(src);
		}
		return NULL;
	}
	self->cleaned_up = true;
	gst_master_pipeline_t *hub = self->hub;
	self->hub = NULL;
	gst_master_branch_t *branch = self->master_branch;
	self->master_branch = NULL;
	GstElement *rtpbin = self->rtpbin;
	self->rtpbin = NULL;
	GstElement *branch_bin = self->branch_bin;
	self->branch_bin = NULL;
	GPtrArray *owned_elements = self->owned_elements;
	self->owned_elements = NULL;
	GPtrArray *pre_children = self->pre_prepare_children;
	self->pre_prepare_children = NULL;
	char *bname = bstrdup(self->branch_name ? self->branch_name : "RTSP");
	g_mutex_unlock(&self->lock);

	if (src) {
		g_source_destroy(src);
		g_source_unref(src);
	}

	if (media)
		gst_object_ref(media);

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_cleanup_branch: enter (%s, branch='%s', had_branch=%d, had_rtpbin=%d, had_bin=%d, had_owned=%u, swap_dummy=%d, defer_leave=%d)",
		reason ? reason : "unknown",
		bname ? bname : "RTSP",
		branch ? 1 : 0,
		rtpbin ? 1 : 0,
		branch_bin ? 1 : 0,
		owned_elements ? owned_elements->len : 0U,
		swap_dummy_pipeline ? 1 : 0,
		defer_leave_on_ctx ? 1 : 0);

	GstElement *hub_pipe = hub ? gst_master_pipeline_ref_pipe(hub) : NULL;

	/* Capture any stream elements added directly to hub_pipe before leave_bin/removal */
	if (hub_pipe && (swap_dummy_pipeline || defer_leave_on_ctx)) {
		GPtrArray *now = hub_rtsp_snapshot_bin_children(hub_pipe);
		if (!owned_elements)
			owned_elements = g_ptr_array_new_with_free_func(gst_object_unref);
		for (guint i = 0; i < now->len; i++) {
			GstElement *elem = GST_ELEMENT(g_ptr_array_index(now, i));
			if (!elem || elem == rtpbin)
				continue;
			if (hub_rtsp_is_foreign_hub_element(elem, branch_bin, rtpbin))
				continue;
			if (pre_children && hub_rtsp_ptr_array_contains(pre_children, elem))
				continue;
			if (!hub_rtsp_ptr_array_contains(owned_elements, elem))
				g_ptr_array_add(owned_elements, gst_object_ref(elem));
		}
		g_ptr_array_unref(now);
	}
	if (pre_children)
		g_ptr_array_unref(pre_children);

	/* 1. Detach only this RTSP mount's branch bin from hub_tee */
	if (branch) {
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_cleanup_branch: detaching branch '%s'", bname ? bname : "RTSP");
		gst_master_pipeline_detach_branch(hub, branch);
	}

	/* 2. If called from inside the "unprepared" signal callback, defer leave_bin(),
	 * leftover element removal, and dummy pipeline swap onto g_rtsp_context so we never
	 * mutate media/streams/pipeline inside finish_unprepare's signal emission. */
	if (defer_leave_on_ctx && media && hub) {
		g_mutex_lock(&g_rtsp_ctx_mutex);
		GMainContext *ctx = g_rtsp_context ? g_main_context_ref(g_rtsp_context) : NULL;
		g_mutex_unlock(&g_rtsp_ctx_mutex);
		if (ctx) {
			struct hub_rtsp_async_leave_ctx *async_ctx = g_new0(struct hub_rtsp_async_leave_ctx, 1);
			async_ctx->self = g_object_ref(self);
			async_ctx->media = gst_object_ref(media);
			async_ctx->hub = gst_master_pipeline_ref(hub);
			async_ctx->hub_pipe = hub_pipe ? gst_object_ref(hub_pipe) : NULL;
			async_ctx->rtpbin = rtpbin ? gst_object_ref(rtpbin) : NULL;
			async_ctx->branch_bin = branch_bin ? gst_object_ref(branch_bin) : NULL;
			async_ctx->owned_elements = owned_elements ? g_ptr_array_ref(owned_elements) : NULL;
			async_ctx->branch_name = bstrdup(bname ? bname : "RTSP");
			hub_rtsp_cleanup_begin(hub);
			g_main_context_invoke_full(
				ctx,
				G_PRIORITY_HIGH,
				hub_rtsp_media_async_leave_cb,
				async_ctx,
				hub_rtsp_async_leave_ctx_free);
			g_main_context_unref(ctx);

			blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_cleanup_branch: scheduled async leave_bin/cleanup (%s, branch='%s')",
				reason ? reason : "unknown", bname ? bname : "RTSP");
			bfree(bname);
			gst_object_unref(media);
			if (hub_pipe) gst_object_unref(hub_pipe);
			if (rtpbin) gst_object_unref(rtpbin);
			if (branch_bin) gst_object_unref(branch_bin);
			if (owned_elements) g_ptr_array_unref(owned_elements);
			return hub;
		}
	}

	/* 3. Leave GstRTSPStreams BEFORE removing rtpbin or leftover stream elements */
	if (swap_dummy_pipeline && media && hub_pipe && rtpbin) {
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_cleanup_branch: leaving streams from hub_pipe ('%s')", bname ? bname : "RTSP");
		guint n_streams = gst_rtsp_media_n_streams(media);
		for (guint i = 0; i < n_streams; i++) {
			GstRTSPStream *stream = gst_rtsp_media_get_stream(media, i);
			if (stream)
				gst_rtsp_stream_leave_bin(stream, GST_BIN(hub_pipe), rtpbin);
		}
	}

	/* 4. Remove any leftover stream elements, rtpbin, and branch_bin from hub_pipe */
	hub_rtsp_media_remove_elements_from_pipe(hub_pipe, rtpbin, owned_elements, branch_bin, bname);

	/* 5. Swap media onto a dummy pipeline so gst-rtsp-server never sets hub->pipe to NULL */
	if (swap_dummy_pipeline && media) {
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_cleanup_branch: swapping media onto dummy pipeline ('%s')", bname ? bname : "RTSP");
		GstPipeline *dummy = GST_PIPELINE(gst_pipeline_new("hub-rtsp-dummy"));
		if (dummy) {
			gst_rtsp_media_take_pipeline(media, dummy);
			if (rtpbin) {
				GstObject *rtp_parent = gst_object_get_parent(GST_OBJECT(rtpbin));
				if (rtp_parent == NULL)
					gst_bin_add(GST_BIN(dummy), rtpbin);
				else
					gst_object_unref(rtp_parent);
			}
			gst_element_set_state(GST_ELEMENT(dummy), GST_STATE_NULL);
		}
	}

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_cleanup_branch: exit (%s, branch='%s')",
		reason ? reason : "unknown", bname ? bname : "RTSP");

	bfree(bname);
	if (media) gst_object_unref(media);
	if (hub_pipe) gst_object_unref(hub_pipe);
	if (rtpbin) gst_object_unref(rtpbin);
	if (branch_bin) gst_object_unref(branch_bin);
	if (owned_elements) g_ptr_array_unref(owned_elements);
	/* Return hub ref to caller (may call gst_master_pipeline_ensure_paused before unref) */
	return hub;
}

static gboolean hub_rtsp_media_prepare(GstRTSPMedia *media, GstRTSPThread *thread)
{
	HubRTSPMedia *self = HUB_RTSP_MEDIA(media);

	hub_rtsp_media_disconnect_element_added(self);

	g_mutex_lock(&self->lock);
	gst_master_pipeline_t *hub = self->hub ? gst_master_pipeline_ref(self->hub) : NULL;
	char *bname = bstrdup(self->branch_name ? self->branch_name : "RTSP");
	self->prepare_pending = true;
	self->linked_for_preroll = false;
	self->activated = false;
	self->prepare_poll_count = 0;
	self->rtp_parented_polls = 0;
	self->preroll_target_polls = 0;
	self->logged_join_state = false;
	self->preroll_target_state_seen = false;
	g_mutex_unlock(&self->lock);

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_prepare: enter (branch='%s')",
		bname ? bname : "RTSP");

	if (hub) {
		gst_master_pipeline_ensure_paused(hub);
		gst_master_pipeline_restore_bus_handler(hub);
		GstElement *hub_pipe = gst_master_pipeline_ref_pipe(hub);
		if (hub_pipe) {
			GPtrArray *snap = hub_rtsp_snapshot_bin_children(hub_pipe);
			gulong sig_id = g_signal_connect_data(
				hub_pipe,
				"element-added",
				G_CALLBACK(hub_rtsp_pipe_element_added_cb),
				hub_media_weak_ref_new(self),
				hub_media_weak_closure_unref,
				0);
			g_mutex_lock(&self->lock);
			if (self->pre_prepare_children)
				g_ptr_array_unref(self->pre_prepare_children);
			self->pre_prepare_children = snap;
			self->pipe_signal_target = gst_object_ref(hub_pipe);
			self->pipe_element_added_id = sig_id;
			g_mutex_unlock(&self->lock);
			gst_object_unref(hub_pipe);
		}
	}

	/* Poll without touching MEDIA_LOCK. Do not feed the hub until RTSP has joined
	 * its streams and requested PAUSED for preroll; starting the shared live
	 * pipeline earlier can race RTSP's own PAUSED -> PLAYING transition. */
	g_mutex_lock(&g_rtsp_ctx_mutex);
	GMainContext *ctx = g_rtsp_context ? g_main_context_ref(g_rtsp_context) : NULL;
	g_mutex_unlock(&g_rtsp_ctx_mutex);
	if (ctx) {
		GSource *timer = g_timeout_source_new(20);
		if (timer) {
			g_source_set_callback(timer, hub_rtsp_media_activate_timer_cb, g_object_ref(self), g_object_unref);
			g_mutex_lock(&self->lock);
			GSource *old_src = self->activate_source;
			self->activate_source = g_source_ref(timer);
			g_mutex_unlock(&self->lock);
			if (old_src) {
				g_source_destroy(old_src);
				g_source_unref(old_src);
			}
			g_source_attach(timer, ctx);
			g_source_unref(timer);
		}
		g_main_context_unref(ctx);
	}

	gboolean ret = GST_RTSP_MEDIA_CLASS(hub_rtsp_media_parent_class)->prepare(media, thread);
	/* The parent schedules start_prepare() asynchronously. Do not query status
	 * here: gst_rtsp_media_get_status() waits for that work while the outer
	 * prepare call still holds the media state lock until this returns. */
	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_prepare: exit (branch='%s', ret=%d)",
		bname ? bname : "RTSP", (int)ret);

	if (!ret) {
		gst_master_pipeline_t *cleanup_hub = hub_rtsp_media_cleanup_branch(self, media, true, false, "prepare_failed");
		if (cleanup_hub) {
			gst_master_pipeline_ensure_paused(cleanup_hub);
			gst_master_pipeline_unref(cleanup_hub);
		} else if (hub) {
			gst_master_pipeline_ensure_paused(hub);
		}
	}

	bfree(bname);
	if (hub) gst_master_pipeline_unref(hub);
	return ret;
}

static gboolean hub_rtsp_media_unprepare(GstRTSPMedia *media)
{
	HubRTSPMedia *self = HUB_RTSP_MEDIA(media);
	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_unprepare: enter (branch='%s')",
		self->branch_name ? self->branch_name : "RTSP");

	gst_master_pipeline_t *hub = hub_rtsp_media_cleanup_branch(self, media, true, false, "unprepare");
	gboolean ret = GST_RTSP_MEDIA_CLASS(hub_rtsp_media_parent_class)->unprepare(media);

	if (hub) {
		gst_master_pipeline_ensure_paused(hub);
		gst_master_pipeline_unref(hub);
	}
	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_unprepare: exit (ret=%d)", (int)ret);
	return ret;
}

static void hub_rtsp_media_finalize(GObject *object)
{
	HubRTSPMedia *self = HUB_RTSP_MEDIA(object);
	gst_master_pipeline_t *hub = hub_rtsp_media_cleanup_branch(self, NULL, false, false, "finalize");
	if (hub)
		gst_master_pipeline_unref(hub);
	bfree(self->branch_name);
	self->branch_name = NULL;
	g_mutex_clear(&self->lock);
	G_OBJECT_CLASS(hub_rtsp_media_parent_class)->finalize(object);
}

static gboolean hub_rtsp_media_element_belongs_to(GstObject *src, GstElement *container)
{
	if (!src || !container) return FALSE;
	GstObject *cur = gst_object_ref(src);
	gboolean belongs = FALSE;
	while (cur) {
		if (cur == GST_OBJECT(container)) {
			belongs = TRUE;
			break;
		}
		GstObject *parent = gst_object_get_parent(cur);
		gst_object_unref(cur);
		cur = parent;
	}
	if (cur) gst_object_unref(cur);
	return belongs;
}

static gboolean hub_rtsp_media_handle_message(GstRTSPMedia *media, GstMessage *message)
{
	GstMessageType type = GST_MESSAGE_TYPE(message);
	HubRTSPMedia *self = HUB_RTSP_MEDIA(media);

	if (type == GST_MESSAGE_ERROR || type == GST_MESSAGE_WARNING || type == GST_MESSAGE_EOS) {
		g_mutex_lock(&self->lock);
		GstElement *branch_bin = self->branch_bin ? gst_object_ref(self->branch_bin) : NULL;
		GstElement *rtpbin = self->rtpbin ? gst_object_ref(self->rtpbin) : NULL;
		GPtrArray *owned = self->owned_elements ? g_ptr_array_ref(self->owned_elements) : NULL;
		g_mutex_unlock(&self->lock);

		GstObject *src = GST_MESSAGE_SRC(message);
		gboolean ours = hub_rtsp_media_element_belongs_to(src, branch_bin) ||
		                hub_rtsp_media_element_belongs_to(src, rtpbin);
		if (!ours && owned) {
			for (guint i = 0; i < owned->len; i++) {
				GstElement *elem = GST_ELEMENT(g_ptr_array_index(owned, i));
				if (hub_rtsp_media_element_belongs_to(src, elem)) {
					ours = TRUE;
					break;
				}
			}
		}

		if (branch_bin) gst_object_unref(branch_bin);
		if (rtpbin) gst_object_unref(rtpbin);
		if (owned) g_ptr_array_unref(owned);

		/* Never let gst-rtsp-server react to shared-pipeline errors/warnings/EOS
		 * from neighboring branches or shut down hub->pipe; branch errors are
		 * isolated and detached via master_bus_sync_handler -> hub_rtsp_media_error_cb. */
		if (!ours || type == GST_MESSAGE_ERROR || type == GST_MESSAGE_EOS)
			return TRUE;
	}

	return GST_RTSP_MEDIA_CLASS(hub_rtsp_media_parent_class)->handle_message(media, message);
}

static gboolean hub_rtsp_media_suspend(GstRTSPMedia *media)
{
	UNUSED_PARAMETER(media);
	/* Never let gst-rtsp-server suspend/pause the shared master hub pipeline */
	return TRUE;
}

static void hub_rtsp_media_class_init(HubRTSPMediaClass *klass)
{
	GObjectClass *gobject_class = G_OBJECT_CLASS(klass);
	GstRTSPMediaClass *media_class = GST_RTSP_MEDIA_CLASS(klass);

	gobject_class->finalize = hub_rtsp_media_finalize;
	media_class->create_rtpbin = hub_rtsp_media_create_rtpbin;
	media_class->setup_rtpbin = hub_rtsp_media_setup_rtpbin;
	media_class->handle_message = hub_rtsp_media_handle_message;
	media_class->prepare = hub_rtsp_media_prepare;
	media_class->suspend = hub_rtsp_media_suspend;
	media_class->unprepare = hub_rtsp_media_unprepare;
}

static void hub_rtsp_media_init(HubRTSPMedia *self)
{
	g_mutex_init(&self->lock);
}

typedef struct _HubRTSPMediaFactory {
	GstRTSPMediaFactory parent;
	GMutex lock;
	gst_master_pipeline_t *hub;
	char *branch_name;
	char *launch_str;
} HubRTSPMediaFactory;

typedef struct _HubRTSPMediaFactoryClass {
	GstRTSPMediaFactoryClass parent_class;
} HubRTSPMediaFactoryClass;

GType hub_rtsp_media_factory_get_type(void);
#define HUB_TYPE_RTSP_MEDIA_FACTORY (hub_rtsp_media_factory_get_type())
#define HUB_RTSP_MEDIA_FACTORY(obj) (G_TYPE_CHECK_INSTANCE_CAST((obj), HUB_TYPE_RTSP_MEDIA_FACTORY, HubRTSPMediaFactory))

G_DEFINE_TYPE(HubRTSPMediaFactory, hub_rtsp_media_factory, GST_TYPE_RTSP_MEDIA_FACTORY)

static GstElement *hub_rtsp_media_factory_create_element(GstRTSPMediaFactory *factory, const GstRTSPUrl *url)
{
	UNUSED_PARAMETER(url);
	HubRTSPMediaFactory *self = HUB_RTSP_MEDIA_FACTORY(factory);
	g_mutex_lock(&self->lock);
	char *launch = self->launch_str ? g_strdup(self->launch_str) : NULL;
	char *bname = self->branch_name ? g_strdup(self->branch_name) : NULL;
	g_mutex_unlock(&self->lock);

	if (!launch || !launch[0]) {
		g_free(launch);
		g_free(bname);
		return NULL;
	}

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_factory_create_element: enter (branch='%s')",
		bname ? bname : "RTSP");

	GError *err = NULL;
	/* Keep the media element source-only while gst_rtsp_media_construct() collects
	 * streams. A sink pad on this bin makes gst-rtsp-server insert an
	 * appsrc/appsink loop-breaking bridge. The tee sink is exposed after stream
	 * collection in hub_rtsp_media_factory_construct(). */
	GstElement *bin = gst_parse_bin_from_description(launch, FALSE, &err);
	if (err || !bin) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to parse RTSP branch bin '%s' (%s): %s",
			bname ? bname : "RTSP",
			launch,
			err ? err->message : "unknown error");
		if (err) g_error_free(err);
		if (bin) gst_object_unref(bin);
		g_free(launch);
		g_free(bname);
		return NULL;
	}

	gchar *bin_name = g_strdup_printf("hub_rtsp_bin_%d", g_atomic_int_add(&g_hub_branch_bin_seq, 1) + 1);
	gst_element_set_name(bin, bin_name);
	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_factory_create_element: created '%s' for branch='%s'",
		bin_name, bname ? bname : "RTSP");
	g_free(bin_name);
	g_free(launch);
	g_free(bname);
	return bin;
}

static GstElement *hub_rtsp_media_factory_create_pipeline(GstRTSPMediaFactory *factory, GstRTSPMedia *media)
{
	HubRTSPMediaFactory *self = HUB_RTSP_MEDIA_FACTORY(factory);
	g_mutex_lock(&self->lock);
	gst_master_pipeline_t *hub = self->hub ? gst_master_pipeline_ref(self->hub) : NULL;
	g_mutex_unlock(&self->lock);

	GstElement *pipe = hub ? gst_master_pipeline_ref_pipe(hub) : NULL;
	if (!pipe || !media) {
		blog(LOG_WARNING, "[obs-gstreamer-rtspserver] hub_rtsp_media_factory_create_pipeline: missing pipe or media (hub=%p pipe=%p media=%p)",
			(void *)hub, (void *)pipe, (void *)media);
		if (pipe) gst_object_unref(pipe);
		if (hub) gst_master_pipeline_unref(hub);
		return NULL;
	}

	/* Match GstRTSPMediaFactory's default_create_pipeline(): bind hub->pipe to media.
	 * gst_rtsp_media_take_pipeline() takes its own ref via gst_object_ref_sink(). */
	gst_rtsp_media_take_pipeline(media, GST_PIPELINE_CAST(pipe));
	gst_master_pipeline_restore_bus_handler(hub);
	gst_object_unref(pipe);

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_factory_create_pipeline: hub=%p pipe=%p (bound to media=%p)",
		(void *)hub, (void *)pipe, (void *)media);
	if (hub)
		gst_master_pipeline_unref(hub);
	return pipe;
}

static GstRTSPMedia *hub_rtsp_media_factory_construct(GstRTSPMediaFactory *factory, const GstRTSPUrl *url)
{
	HubRTSPMediaFactory *self = HUB_RTSP_MEDIA_FACTORY(factory);
	g_mutex_lock(&self->lock);
	gst_master_pipeline_t *hub = self->hub ? gst_master_pipeline_ref(self->hub) : NULL;
	char *bname = self->branch_name ? g_strdup(self->branch_name) : NULL;
	g_mutex_unlock(&self->lock);

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_factory_construct: enter (branch='%s', port=%u, path='%s')",
		bname ? bname : "RTSP",
		url ? (unsigned int)url->port : 0U,
		(url && url->abspath) ? url->abspath : "(null)");

	GstElement *check_pipe = hub ? gst_master_pipeline_ref_pipe(hub) : NULL;
	if (!hub || !check_pipe) {
		blog(LOG_WARNING, "[obs-gstreamer-rtspserver] hub_rtsp_media_factory_construct: missing hub or pipe (hub=%p, pipe=%p)",
			(void *)hub, (void *)check_pipe);
		if (check_pipe) gst_object_unref(check_pipe);
		if (hub) gst_master_pipeline_unref(hub);
		g_free(bname);
		return NULL;
	}
	gst_object_unref(check_pipe);

	/* Ensure any bypassed cleanup from a previous RTSP session on this hub finishes
	 * (leave_bin + remove appsrc_stream_* / rtpbin) before constructing a new media. */
	hub_rtsp_wait_for_cleanup(hub);

	/* Ensure hub->pipe is at least PAUSED before gst-rtsp-server constructs into it */
	gst_master_pipeline_ensure_paused(hub);

	GstRTSPMedia *media = GST_RTSP_MEDIA_FACTORY_CLASS(hub_rtsp_media_factory_parent_class)->construct(factory, url);
	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_factory_construct: parent construct returned %p (branch='%s')",
		(void *)media, bname ? bname : "RTSP");
	if (!media) {
		gst_master_pipeline_unref(hub);
		g_free(bname);
		return NULL;
	}

	GstElement *media_element = gst_rtsp_media_get_element(media);
	GstPad *sink_target = media_element
		? gst_bin_find_unlinked_pad(GST_BIN(media_element), GST_PAD_SINK)
		: NULL;
	GstPad *ghost_sink = sink_target ? gst_ghost_pad_new("sink", sink_target) : NULL;
	if (sink_target) gst_object_unref(sink_target);
	gboolean sink_added = media_element && ghost_sink &&
		gst_element_add_pad(media_element, ghost_sink);
	if (!sink_added) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to expose RTSP branch sink after stream collection (branch='%s')",
			bname ? bname : "RTSP");
		if (ghost_sink) gst_object_unref(ghost_sink);
		GstElement *hub_pipe = gst_master_pipeline_ref_pipe(hub);
		GstObject *parent = media_element
			? gst_object_get_parent(GST_OBJECT(media_element))
			: NULL;
		if (hub_pipe && parent == GST_OBJECT(hub_pipe)) {
			gst_element_set_state(media_element, GST_STATE_NULL);
			if (!gst_bin_remove(GST_BIN(hub_pipe), media_element))
				blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to remove unconfigured RTSP media element from hub pipeline");
		}
		if (parent) gst_object_unref(parent);
		if (hub_pipe) gst_object_unref(hub_pipe);
		if (media_element) gst_object_unref(media_element);
		gst_master_pipeline_unref(hub);
		g_free(bname);
		g_object_unref(media);
		return NULL;
	}

	HubRTSPMedia *hub_media = HUB_RTSP_MEDIA(media);
	g_mutex_lock(&hub_media->lock);
	if (hub_media->hub)
		gst_master_pipeline_unref(hub_media->hub);
	hub_media->hub = gst_master_pipeline_ref(hub);
	bfree(hub_media->branch_name);
	hub_media->branch_name = bstrdup(bname ? bname : "RTSP");
	g_clear_object(&hub_media->branch_bin);
	hub_media->branch_bin = media_element;
	GstElement *branch_bin = gst_object_ref(media_element);
	g_mutex_unlock(&hub_media->lock);
	g_free(bname);

	GstClock *hub_clock = gst_master_pipeline_ref_clock(hub);
	if (hub_clock) {
		gst_rtsp_media_set_clock(media, hub_clock);
		gst_object_unref(hub_clock);
	}
	gst_rtsp_media_set_eos_shutdown(media, FALSE);
	gst_rtsp_media_set_reusable(media, FALSE);
	gst_rtsp_media_set_suspend_mode(media, GST_RTSP_SUSPEND_MODE_NONE);

	/* Check whether branch_bin is parented to hub->pipe */
	GstElement *hub_pipe = gst_master_pipeline_ref_pipe(hub);
	GstObject *bin_parent = (hub_pipe && branch_bin) ? gst_object_get_parent(GST_OBJECT(branch_bin)) : NULL;
	gboolean already_in_pipe = (hub_pipe && bin_parent == GST_OBJECT(hub_pipe));
	if (bin_parent && !already_in_pipe) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] RTSP branch '%s' bin %p has unexpected parent %p (expected hub_pipe %p)",
			hub_media->branch_name, (void *)branch_bin, (void *)bin_parent, (void *)hub_pipe);
		gst_object_unref(bin_parent);
		if (hub_pipe) gst_object_unref(hub_pipe);
		if (branch_bin) gst_object_unref(branch_bin);
		gst_master_pipeline_unref(hub);
		g_object_unref(media);
		return NULL;
	}
	if (bin_parent)
		gst_object_unref(bin_parent);

	/* Do NOT link hub_tee -> branch_bin:sink here in construct(), AND keep branch_bin
	 * locked in GST_STATE_READY so its sink pad remains FLUSHING until
	 * attach_or_link_branch() links tee_pad -> sink_pad and then unlocks/syncs it.
	 * If branch_bin is already in PAUSED/PLAYING when hub_tee has sticky CAPS from
	 * an earlier session, gst_pad_link() synchronously pushes CAPS into pay0:src's
	 * preroll probe on gst_hub_rtsp_loop while prepare() is still running, crashing
	 * gstrtspserver on reconnect. */
	GstStateChangeReturn ready_ret = GST_STATE_CHANGE_SUCCESS;
	GstState pipe_cur = GST_STATE_VOID_PENDING, pipe_pend = GST_STATE_VOID_PENDING;
	GstState bin_cur = GST_STATE_VOID_PENDING, bin_pend = GST_STATE_VOID_PENDING;
	if (already_in_pipe && branch_bin) {
		ready_ret = gst_element_set_state(branch_bin, GST_STATE_READY);
		gst_element_set_locked_state(branch_bin, TRUE);
		gst_element_get_state(branch_bin, &bin_cur, &bin_pend, 0);
	}
	if (hub_pipe)
		gst_element_get_state(hub_pipe, &pipe_cur, &pipe_pend, 0);
	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_factory_construct: deferred hub_tee link for branch='%s' (branch_bin=%p, hub_pipe=%p, already_in_pipe=%d, ready_ret=%s, locked=1, bin_state=%s/%s, pipe_state=%s/%s)",
		hub_media->branch_name, (void *)branch_bin, (void *)hub_pipe,
		already_in_pipe ? 1 : 0,
		gst_element_state_change_return_get_name(ready_ret),
		gst_element_state_get_name(bin_cur), gst_element_state_get_name(bin_pend),
		gst_element_state_get_name(pipe_cur), gst_element_state_get_name(pipe_pend));
	if (hub_pipe) gst_object_unref(hub_pipe);

	g_signal_connect(media, "prepared", G_CALLBACK(hub_rtsp_media_prepared_cb), NULL);
	g_signal_connect(media, "target-state", G_CALLBACK(hub_rtsp_media_target_state_cb), NULL);
	if (gst_rtsp_media_get_status(media) == GST_RTSP_MEDIA_STATUS_PREPARED)
		hub_rtsp_media_prepared_cb(media, NULL);

	if (branch_bin) gst_object_unref(branch_bin);
	gst_master_pipeline_unref(hub);
	blog(LOG_INFO, "[obs-gstreamer-rtspserver] hub_rtsp_media_factory_construct: exit success (media=%p, branch='%s')",
		(void *)media, hub_media->branch_name);
	return media;
}

static void hub_rtsp_media_factory_finalize(GObject *object)
{
	HubRTSPMediaFactory *self = HUB_RTSP_MEDIA_FACTORY(object);
	bfree(self->branch_name);
	self->branch_name = NULL;
	bfree(self->launch_str);
	self->launch_str = NULL;
	if (self->hub) {
		gst_master_pipeline_unref(self->hub);
		self->hub = NULL;
	}
	g_mutex_clear(&self->lock);
	G_OBJECT_CLASS(hub_rtsp_media_factory_parent_class)->finalize(object);
}

static void hub_rtsp_media_factory_class_init(HubRTSPMediaFactoryClass *klass)
{
	GObjectClass *gobject_class = G_OBJECT_CLASS(klass);
	GstRTSPMediaFactoryClass *mf_class = GST_RTSP_MEDIA_FACTORY_CLASS(klass);

	gobject_class->finalize = hub_rtsp_media_factory_finalize;
	mf_class->create_element = hub_rtsp_media_factory_create_element;
	mf_class->create_pipeline = hub_rtsp_media_factory_create_pipeline;
	mf_class->construct = hub_rtsp_media_factory_construct;
}

static void hub_rtsp_media_factory_init(HubRTSPMediaFactory *self)
{
	g_mutex_init(&self->lock);
	gst_rtsp_media_factory_set_media_gtype(GST_RTSP_MEDIA_FACTORY(self), HUB_TYPE_RTSP_MEDIA);
}

/* --------------------------------------------------------------------------
 * RTSP Server Pooling & Branch Tracking
 * -------------------------------------------------------------------------- */

struct gst_hub_server_entry {
	char *service;
	GstRTSPServer *server;
	GstRTSPMountPoints *mounts;
	guint source_id;
	int ref_count;
	struct gst_hub_server_entry *next;
};

struct gst_hub_branch {
	volatile gint refcount;
	char *name;
	char *host;
	char *service;
	char *mount_point;
	bool active;
	bool is_pipeline;
	bool is_tcp;
	bool is_hevc;
	int client_count;
	GstElement *tcp_sink;
	GstElement *output_pipe;
	GstElement *pipe;
	GMutex lock;

	gst_master_pipeline_t *pipeline;
	gst_master_branch_t *master_branch;
	GstElement *proxy_sink;

	struct gst_hub_server_entry *server_entry;
	GstRTSPMediaFactory *factory;
	GstRTSPMedia *media;

	struct gst_hub_branch *next;
};

static struct gst_hub_branch *hub_branch_ref(struct gst_hub_branch *branch)
{
	if (!branch) return NULL;
	g_atomic_int_inc(&branch->refcount);
	return branch;
}

static void hub_branch_unref(gpointer data)
{
	struct gst_hub_branch *branch = (struct gst_hub_branch *)data;
	if (!branch) return;
	if (g_atomic_int_dec_and_test(&branch->refcount)) {
		bfree(branch->name);
		bfree(branch->host);
		bfree(branch->service);
		bfree(branch->mount_point);
		if (branch->proxy_sink)
			gst_object_unref(branch->proxy_sink);
		g_mutex_clear(&branch->lock);
		bfree(branch);
	}
}

static void hub_branch_closure_unref(gpointer data, GClosure *closure)
{
	UNUSED_PARAMETER(closure);
	hub_branch_unref(data);
}

static void hub_branch_error_cb(gst_master_branch_t *master_branch, const char *error_msg, gpointer user_data)
{
	struct gst_hub_branch *branch = (struct gst_hub_branch *)user_data;
	if (!branch || !master_branch) return;

	blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Branch '%s' isolated after error: %s (master and other outputs unaffected)",
		branch->name ? branch->name : "branch",
		error_msg ? error_msg : "unknown error");

	g_mutex_lock(&branch->lock);
	gst_master_branch_t *to_drop = NULL;
	if (branch->master_branch == master_branch) {
		to_drop = branch->master_branch;
		branch->master_branch = NULL;
	}
	branch->active = false;
	g_mutex_unlock(&branch->lock);

	if (to_drop)
		gst_master_pipeline_detach_branch(NULL, to_drop);
}

static struct gst_hub_server_entry *g_server_entries = NULL;
static struct gst_hub_branch *g_branches = NULL;
static GMutex g_hub_mutex;

static void media_configure_cb(GstRTSPMediaFactory *factory, GstRTSPMedia *media, gpointer user_data);
static void media_unprepared_cb(GstRTSPMedia *media, gpointer user_data);
static void stop_branch_internal(struct gst_hub_branch *branch);

static struct gst_hub_server_entry *get_or_create_rtsp_server(const char *service)
{
	const char *srv = (service && *service) ? service : "8554";
	for (struct gst_hub_server_entry *s = g_server_entries; s; s = s->next) {
		if (g_strcmp0(s->service, srv) == 0) {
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
	g_mutex_lock(&g_rtsp_ctx_mutex);
	GMainContext *ctx = g_rtsp_context ? g_main_context_ref(g_rtsp_context) : NULL;
	g_mutex_unlock(&g_rtsp_ctx_mutex);
	guint source_id = gst_rtsp_server_attach(server, ctx);
	if (ctx) g_main_context_unref(ctx);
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

/* Must be called with g_hub_mutex HELD. Returns entry to destroy outside locks, or NULL. */
static struct gst_hub_server_entry *detach_rtsp_server_locked(struct gst_hub_server_entry *entry)
{
	if (!entry) return NULL;
	entry->ref_count--;
	if (entry->ref_count > 0) {
		blog(LOG_INFO, "[obs-gstreamer-rtspserver] RTSP server on port %s dereferenced (refcount=%d)",
			entry->service, entry->ref_count);
		return NULL;
	}

	if (g_server_entries == entry) {
		g_server_entries = entry->next;
	} else {
		struct gst_hub_server_entry *prev = g_server_entries;
		while (prev && prev->next != entry) prev = prev->next;
		if (prev) prev->next = entry->next;
	}
	entry->next = NULL;
	return entry;
}

static GstRTSPFilterResult remove_all_rtsp_clients_cb(GstRTSPServer *server, GstRTSPClient *client, gpointer user_data)
{
	UNUSED_PARAMETER(server);
	UNUSED_PARAMETER(client);
	UNUSED_PARAMETER(user_data);
	return GST_RTSP_FILTER_REMOVE;
}

static GstRTSPFilterResult remove_all_rtsp_sessions_cb(GstRTSPSessionPool *pool, GstRTSPSession *session, gpointer user_data)
{
	UNUSED_PARAMETER(pool);
	UNUSED_PARAMETER(session);
	UNUSED_PARAMETER(user_data);
	return GST_RTSP_FILTER_REMOVE;
}

/* Must be called with BOTH branch->lock AND g_hub_mutex UNLOCKED. */
static void destroy_rtsp_server_unlocked(struct gst_hub_server_entry *entry)
{
	if (!entry) return;

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] Stopping RTSP server on port %s", entry->service);

	if (entry->source_id > 0) {
		g_mutex_lock(&g_rtsp_ctx_mutex);
		GMainContext *ctx = g_rtsp_context ? g_main_context_ref(g_rtsp_context) : NULL;
		g_mutex_unlock(&g_rtsp_ctx_mutex);
		if (ctx) {
			GSource *source = g_main_context_find_source_by_id(ctx, entry->source_id);
			if (source) g_source_destroy(source);
			g_main_context_unref(ctx);
		} else {
			g_source_remove(entry->source_id);
		}
		entry->source_id = 0;
	}

	if (entry->server) {
		GList *clients = gst_rtsp_server_client_filter(entry->server, remove_all_rtsp_clients_cb, NULL);
		if (clients)
			g_list_free_full(clients, g_object_unref);

		GstRTSPSessionPool *pool = gst_rtsp_server_get_session_pool(entry->server);
		if (pool) {
			GList *sessions = gst_rtsp_session_pool_filter(pool, remove_all_rtsp_sessions_cb, NULL);
			if (sessions)
				g_list_free_full(sessions, g_object_unref);
			gst_rtsp_session_pool_cleanup(pool);
			g_object_unref(pool);
		}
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

static gst_master_branch_t *attach_proxy_sink_branch(
	gst_master_pipeline_t *pipeline, struct gst_hub_branch *branch)
{
	GError *error = NULL;
	GstElement *proxy_bin = gst_parse_bin_from_description(
		"queue name=hub_proxy_q leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=0 ! "
		"proxysink name=hub_proxy_sink",
		TRUE, &error);
	if (!proxy_bin) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to create proxy sink branch '%s': %s",
			branch->name, error ? error->message : "unknown error");
		g_clear_error(&error);
		return NULL;
	}

	branch->proxy_sink = gst_bin_get_by_name_recurse_up(GST_BIN(proxy_bin), "hub_proxy_sink");
	if (!branch->proxy_sink) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Proxy branch '%s' has no proxysink element", branch->name);
		gst_object_unref(proxy_bin);
		return NULL;
	}

	gst_master_branch_t *master_branch =
		gst_master_pipeline_attach_branch_deferred_with_error_cb(
			pipeline, proxy_bin, branch->name, true,
			hub_branch_error_cb, hub_branch_ref(branch), hub_branch_unref);
	gst_object_unref(proxy_bin);
	if (!master_branch) {
		g_clear_object(&branch->proxy_sink);
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to attach proxy branch '%s' to master tee",
			branch->name);
	}
	return master_branch;
}

static GstElement *create_proxy_output_pipeline(
	const char *launch, GstElement *proxy_sink, const char *name)
{
	GError *error = NULL;
	GstElement *output_pipe = gst_parse_launch(launch, &error);
	if (error || !output_pipe) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to parse output pipeline '%s': %s",
			name, error ? error->message : "unknown error");
		g_clear_error(&error);
		if (output_pipe)
			gst_object_unref(output_pipe);
		return NULL;
	}

	GstElement *proxy_src = gst_bin_get_by_name_recurse_up(GST_BIN(output_pipe), "hub_proxy_src");
	if (!proxy_src) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Output pipeline '%s' has no hub_proxy_src",
			name);
		gst_object_unref(output_pipe);
		return NULL;
	}
	g_object_set(proxy_src, "proxysink", proxy_sink, NULL);
	gst_object_unref(proxy_src);

	return output_pipe;
}

struct rtsp_proxy_stream_events {
	bool is_hevc;
	char *stream_id;
};

static bool rtsp_push_event_if_missing(
	GstPad *pad, GstEventType type, GstEvent *event, const char *event_name)
{
	GstEvent *existing = gst_pad_get_sticky_event(pad, type, 0);
	if (existing) {
		gst_event_unref(existing);
		gst_event_unref(event);
		return true;
	}

	if (!gst_pad_push_event(pad, event)) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to push RTSP proxysrc %s event on pad '%s'",
			event_name, GST_PAD_NAME(pad));
		return false;
	}
	return true;
}

static GstPadProbeReturn rtsp_proxy_stream_events_probe(
	GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
	UNUSED_PARAMETER(info);
	struct rtsp_proxy_stream_events *stream = user_data;
	GstCaps *caps = gst_caps_from_string(stream->is_hevc
		? "video/x-h265, stream-format=(string)byte-stream, alignment=(string)au"
		: "video/x-h264, stream-format=(string)byte-stream, alignment=(string)au");
	if (!caps) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to create codec caps for RTSP proxy stream");
		return GST_PAD_PROBE_DROP;
	}

	GstSegment segment;
	gst_segment_init(&segment, GST_FORMAT_TIME);
	bool success =
		rtsp_push_event_if_missing(pad, GST_EVENT_STREAM_START,
			gst_event_new_stream_start(stream->stream_id), "stream-start") &&
		rtsp_push_event_if_missing(pad, GST_EVENT_CAPS,
			gst_event_new_caps(caps), "caps") &&
		rtsp_push_event_if_missing(pad, GST_EVENT_SEGMENT,
			gst_event_new_segment(&segment), "segment");

	gst_caps_unref(caps);
	return success ? GST_PAD_PROBE_REMOVE : GST_PAD_PROBE_DROP;
}

static void rtsp_proxy_stream_events_free(gpointer user_data)
{
	struct rtsp_proxy_stream_events *stream = user_data;
	if (!stream)
		return;
	g_free(stream->stream_id);
	g_free(stream);
}

static char *build_rtsp_branch_desc(const char *rtsp_pipeline, bool is_hevc)
{
	const char *ei_frag = hub_errorignore_frag();
	gchar *default_desc = is_hevc
		? g_strdup_printf(
			"queue name=rtsp_in_q leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=0 ! "
			"%svideo/x-h265, stream-format=byte-stream, alignment=au ! "
			"rtph265pay name=pay0 pt=96 config-interval=-1 aggregate-mode=zero-latency",
			ei_frag)
		: g_strdup_printf(
			"queue name=rtsp_in_q leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=0 ! "
			"%svideo/x-h264, stream-format=byte-stream, alignment=au ! "
			"rtph264pay name=pay0 pt=96 config-interval=-1 aggregate-mode=zero-latency",
			ei_frag);

	gchar *trimmed = rtsp_pipeline && rtsp_pipeline[0]
		? g_strstrip(g_strdup(rtsp_pipeline))
		: NULL;
	if (trimmed && trimmed[0] == '(') {
		size_t len = strlen(trimmed);
		if (len >= 2 && trimmed[len - 1] == ')') {
			trimmed[len - 1] = '\0';
			gchar *inner = g_strstrip(g_strdup(trimmed + 1));
			g_free(trimmed);
			trimmed = inner;
		}
	}

	gchar *lower = trimmed ? g_ascii_strdown(trimmed, -1) : NULL;
	bool has_source_element = lower &&
		(strstr(lower, "appsrc") != NULL || strstr(lower, "proxysrc") != NULL);
	bool incompatible_codec = lower &&
		((is_hevc && strstr(lower, "rtph264pay") != NULL) ||
		 (!is_hevc && strstr(lower, "rtph265pay") != NULL));
	if (!trimmed || !trimmed[0] || has_source_element || incompatible_codec) {
		if (has_source_element)
			blog(LOG_WARNING, "[obs-gstreamer-rtspserver] RTSP custom pipeline contains an input source; using the master encoded-stream payloader chain instead");
		else if (incompatible_codec)
			blog(LOG_WARNING, "[obs-gstreamer-rtspserver] RTSP custom pipeline payloader does not match the master codec; using the default payloader chain");
		g_free(lower);
		g_free(trimmed);
		gchar *launch = g_strdup_printf("( proxysrc name=rtsp_proxy_src ! %s )", default_desc);
		char *ret = bstrdup(launch);
		g_free(launch);
		g_free(default_desc);
		return ret;
	}
	g_free(default_desc);
	g_free(lower);

	char *result = NULL;
	bool starts_with_queue = g_str_has_prefix(trimmed, "queue") &&
		(trimmed[5] == '\0' || trimmed[5] == ' ' || trimmed[5] == '\t' || trimmed[5] == '!');
	bool has_errorignore_elem = false;
	for (const char *p = trimmed; p && (p = strstr(p, "errorignore")) != NULL; p += strlen("errorignore")) {
		bool left_ok = (p == trimmed || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '!');
		char r = p[strlen("errorignore")];
		bool right_ok = (r == '\0' || r == ' ' || r == '\t' || r == '!');
		if (left_ok && right_ok) {
			has_errorignore_elem = true;
			break;
		}
	}
	if (starts_with_queue) {
		const char *bang = strchr(trimmed, '!');
		if (bang && ei_frag[0] && !has_errorignore_elem) {
			gchar *head = g_strndup(trimmed, (gsize)(bang - trimmed + 1));
			gchar *joined = g_strdup_printf("%s %s%s", head, ei_frag, g_strchug((gchar *)(bang + 1)));
			result = bstrdup(joined);
			g_free(joined);
			g_free(head);
		} else {
			result = bstrdup(trimmed);
		}
	} else {
		gchar *joined = g_strdup_printf(
			"queue name=rtsp_in_q leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=0 ! %s%s",
			ei_frag, trimmed);
		result = bstrdup(joined);
		g_free(joined);
	}
	gchar *wrapped = g_strdup_printf("( proxysrc name=rtsp_proxy_src ! %s )", result);
	char *launch = bstrdup(wrapped);
	g_free(wrapped);
	bfree(result);
	g_free(trimmed);
	return launch;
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

	if (!ensure_hub_main_loop()) {
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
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

	for (struct gst_hub_branch *b = g_branches; b; b = b->next) {
		if (b->active && g_strcmp0(b->service, requested_service) == 0 &&
		    g_strcmp0(b->mount_point, requested_mount) == 0) {
			blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Cannot start RTSP branch '%s': Mount point '%s' on port %s is already in use by active branch '%s'!",
				name ? name : "Output", requested_mount, requested_service, b->name ? b->name : "Unknown");
			g_mutex_unlock(&g_hub_mutex);
			return NULL;
		}
	}

	GstElementFactory *proxy_sink_factory = gst_element_factory_find("proxysink");
	GstElementFactory *proxy_src_factory = gst_element_factory_find("proxysrc");
	if (!proxy_sink_factory || !proxy_src_factory) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] RTSP proxy handoff requires the GStreamer proxy plugin (proxysink/proxysrc)");
		if (proxy_sink_factory) gst_object_unref(proxy_sink_factory);
		if (proxy_src_factory) gst_object_unref(proxy_src_factory);
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}
	gst_object_unref(proxy_sink_factory);
	gst_object_unref(proxy_src_factory);

	const char *pipe_codec = gst_master_pipeline_get_codec(pipeline);
	bool is_hevc = (pipe_codec && g_strcmp0(pipe_codec, "h265") == 0) ||
	               (encoder_type && (strstr(encoder_type, "h265") || strstr(encoder_type, "hevc")));

	struct gst_hub_branch *branch = bzalloc(sizeof(struct gst_hub_branch));
	g_atomic_int_set(&branch->refcount, 1);
	branch->name = bstrdup(name ? name : "Output");
	branch->service = bstrdup(requested_service);
	branch->mount_point = bstrdup(requested_mount);
	branch->pipeline = gst_master_pipeline_ref(pipeline);
	g_mutex_init(&branch->lock);

	branch->active = true;
	branch->is_hevc = is_hevc;
	gst_master_branch_t *master_branch = attach_proxy_sink_branch(pipeline, branch);
	if (!master_branch) {
		gst_master_pipeline_unref(branch->pipeline);
		branch->pipeline = NULL;
		branch->active = false;
		hub_branch_unref(branch);
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}
	g_mutex_lock(&branch->lock);
	branch->master_branch = master_branch;
	g_mutex_unlock(&branch->lock);

	struct gst_hub_server_entry *server_entry = get_or_create_rtsp_server(requested_service);
	if (!server_entry) {
		g_mutex_lock(&branch->lock);
		gst_master_branch_t *to_detach = branch->master_branch;
		branch->master_branch = NULL;
		branch->active = false;
		g_mutex_unlock(&branch->lock);
		g_mutex_unlock(&g_hub_mutex);
		gst_master_pipeline_detach_branch(pipeline, to_detach);
		gst_master_pipeline_unref(branch->pipeline);
		branch->pipeline = NULL;
		hub_branch_unref(branch);
		return NULL;
	}
	branch->server_entry = server_entry;

	GstRTSPMediaFactory *factory = gst_rtsp_media_factory_new();
	if (!factory) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to create standard RTSP media factory");
		struct gst_hub_server_entry *server_to_destroy = detach_rtsp_server_locked(server_entry);
		branch->server_entry = NULL;
		g_mutex_lock(&branch->lock);
		gst_master_branch_t *to_detach = branch->master_branch;
		branch->master_branch = NULL;
		branch->active = false;
		g_mutex_unlock(&branch->lock);
		g_mutex_unlock(&g_hub_mutex);
		gst_master_pipeline_detach_branch(pipeline, to_detach);
		gst_master_pipeline_unref(branch->pipeline);
		branch->pipeline = NULL;
		hub_branch_unref(branch);
		if (server_to_destroy) destroy_rtsp_server_unlocked(server_to_destroy);
		return NULL;
	}
	char *launch_str = build_rtsp_branch_desc(rtsp_pipeline, is_hevc);
	gst_rtsp_media_factory_set_launch(factory, launch_str);
	gst_rtsp_media_factory_set_shared(factory, TRUE);
	gst_rtsp_media_factory_set_suspend_mode(factory, GST_RTSP_SUSPEND_MODE_NONE);
	gst_rtsp_media_factory_set_stop_on_disconnect(factory, TRUE);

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

	g_signal_connect_data(factory, "media-configure", G_CALLBACK(media_configure_cb),
		hub_branch_ref(branch), hub_branch_closure_unref, 0);
	/* gst_rtsp_mount_points_add_factory takes ownership of one ref; ref it so branch->factory owns a second ref */
	gst_rtsp_mount_points_add_factory(server_entry->mounts, branch->mount_point, (GstRTSPMediaFactory *)g_object_ref(factory));

	branch->factory = factory;
	branch->active = true;

	branch->next = g_branches;
	g_branches = branch;

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] Registered RTSP mount '%s' (url=rtsp://0.0.0.0:%s%s, codec=%s) using standard media factory and proxysink/proxysrc: %s",
		branch->name, branch->service, branch->mount_point,
		is_hevc ? "h265" : "h264", launch_str);

	bfree(launch_str);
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
	    strstr(user_pipe, "nvh265dec") ||
	    strstr(user_pipe, "vaapih264dec") ||
	    strstr(user_pipe, "vaapih265dec") ||
	    strstr(user_pipe, "vah264dec") ||
	    strstr(user_pipe, "vah265dec") ||
	    strstr(user_pipe, "d3d11h264dec") ||
	    strstr(user_pipe, "d3d11h265dec") ||
	    strstr(user_pipe, "v4l2h264dec") ||
	    strstr(user_pipe, "v4l2h265dec") ||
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

	const char *ei_frag = hub_errorignore_frag();
	char *launch_str = NULL;
	GError *err = NULL;

	if (custom_pipe_needs_decoder(user_pipe)) {
		launch_str = g_strdup_printf(
			"proxysrc name=hub_proxy_src ! "
			"queue name=custom_in_q leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=0 ! "
			"%s%s ! %s ! decodebin ! videoconvert ! %s",
			ei_frag, caps_str, parser_str, user_pipe);
	} else {
		launch_str = g_strdup_printf(
			"proxysrc name=hub_proxy_src ! "
			"queue name=custom_in_q leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=0 ! "
			"%s%s ! %s",
			ei_frag, caps_str, user_pipe);
		GstElement *test_pipe = gst_parse_launch(launch_str, &err);
		if (err || !test_pipe) {
			if (err) g_clear_error(&err);
			if (test_pipe)
				gst_object_unref(test_pipe);
			g_free(launch_str);
			launch_str = g_strdup_printf(
				"proxysrc name=hub_proxy_src ! "
				"queue name=custom_in_q leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=0 ! "
				"%s%s ! %s ! decodebin ! videoconvert ! %s",
				ei_frag, caps_str, parser_str, user_pipe);
		} else {
			gst_object_unref(test_pipe);
		}
	}

	struct gst_hub_branch *branch = bzalloc(sizeof(struct gst_hub_branch));
	g_atomic_int_set(&branch->refcount, 1);
	branch->name = bstrdup(name ? name : "Custom Pipeline");
	branch->is_pipeline = true;
	branch->active = true;
	branch->pipeline = gst_master_pipeline_ref(pipeline);
	g_mutex_init(&branch->lock);
	branch->master_branch = attach_proxy_sink_branch(pipeline, branch);
	if (!branch->master_branch) {
		gst_master_pipeline_unref(branch->pipeline);
		branch->pipeline = NULL;
		branch->active = false;
		hub_branch_unref(branch);
		g_free(launch_str);
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}

	branch->output_pipe = create_proxy_output_pipeline(launch_str, branch->proxy_sink, branch->name);
	if (!branch->output_pipe) {
		gst_master_pipeline_detach_branch(pipeline, branch->master_branch);
		branch->master_branch = NULL;
		gst_object_unref(branch->proxy_sink);
		branch->proxy_sink = NULL;
		gst_master_pipeline_unref(branch->pipeline);
		branch->pipeline = NULL;
		branch->active = false;
		hub_branch_unref(branch);
		g_free(launch_str);
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}

	GstStateChangeReturn state_ret = gst_element_set_state(branch->output_pipe, GST_STATE_PLAYING);
	if (state_ret == GST_STATE_CHANGE_FAILURE) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to start custom output pipeline '%s'",
			branch->name);
		gst_element_set_state(branch->output_pipe, GST_STATE_NULL);
		gst_object_unref(branch->output_pipe);
		branch->output_pipe = NULL;
		gst_master_pipeline_detach_branch(pipeline, branch->master_branch);
		branch->master_branch = NULL;
		gst_object_unref(branch->proxy_sink);
		branch->proxy_sink = NULL;
		gst_master_pipeline_unref(branch->pipeline);
		branch->pipeline = NULL;
		branch->active = false;
		hub_branch_unref(branch);
		g_free(launch_str);
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}

	gst_master_pipeline_set_branch_active(pipeline, branch->master_branch, true);
	blog(LOG_INFO, "[obs-gstreamer-rtspserver] Custom pipeline branch '%s' is running independently: %s",
		branch->name, launch_str);
	g_free(launch_str);

	branch->next = g_branches;
	g_branches = branch;

	g_mutex_unlock(&g_hub_mutex);
	return branch;
}

static gboolean tcp_branch_state_sync_cb(gpointer user_data)
{
	struct gst_hub_branch *branch = (struct gst_hub_branch *)user_data;
	if (!branch)
		return G_SOURCE_REMOVE;

	g_mutex_lock(&branch->lock);
	bool should_activate = (branch->active && branch->client_count > 0);
	gst_master_pipeline_t *pipeline = branch->pipeline ? gst_master_pipeline_ref(branch->pipeline) : NULL;
	gst_master_branch_t *master_branch = branch->master_branch ? gst_master_branch_ref(branch->master_branch) : NULL;
	g_mutex_unlock(&branch->lock);

	if (pipeline && master_branch) {
		gst_master_pipeline_set_branch_active(pipeline, master_branch, should_activate);
		if (should_activate)
			gst_master_pipeline_request_keyframe(pipeline);
	}
	if (pipeline)
		gst_master_pipeline_unref(pipeline);
	if (master_branch)
		gst_master_branch_unref(master_branch);
	return G_SOURCE_REMOVE;
}

static void dispatch_tcp_branch_state_sync(struct gst_hub_branch *branch)
{
	if (!branch) return;
	g_mutex_lock(&g_rtsp_ctx_mutex);
	GMainContext *ctx = g_rtsp_context ? g_main_context_ref(g_rtsp_context) : NULL;
	g_mutex_unlock(&g_rtsp_ctx_mutex);

	if (ctx) {
		g_main_context_invoke_full(
			ctx,
			G_PRIORITY_DEFAULT,
			tcp_branch_state_sync_cb,
			hub_branch_ref(branch),
			hub_branch_unref);
		g_main_context_unref(ctx);
	} else {
		blog(LOG_WARNING, "[obs-gstreamer-rtspserver] No hub main loop context available for async TCP state update on '%s'",
			branch->name ? branch->name : "TCP");
	}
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
	g_mutex_unlock(&branch->lock);

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] TCP client connected on %s:%s (clients=%d)",
		branch->host ? branch->host : "0.0.0.0",
		branch->service ? branch->service : "5000",
		current_clients);
	dispatch_tcp_branch_state_sync(branch);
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
	if (branch->client_count > 0)
		branch->client_count--;
	int remaining = branch->client_count;
	g_mutex_unlock(&branch->lock);

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] TCP client disconnected on %s:%s (remaining=%d)",
		branch->host ? branch->host : "0.0.0.0",
		branch->service ? branch->service : "5000",
		remaining);
	if (remaining == 0)
		dispatch_tcp_branch_state_sync(branch);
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

	if (!ensure_hub_main_loop()) {
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}

	for (struct gst_hub_branch *b = g_branches; b; b = b->next) {
		if (b->active && b->is_tcp &&
		    g_strcmp0(b->service, port_str) == 0 &&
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
		(encoder_type && (strstr(encoder_type, "h265") || strstr(encoder_type, "hevc")));
	const char *caps_str = is_hevc
		? "video/x-h265, stream-format=byte-stream, alignment=au"
		: "video/x-h264, stream-format=byte-stream, alignment=au";
	const char *ei_frag = hub_errorignore_frag();
	char *launch_str = NULL;
	if (g_strcmp0(fmt, "raw") == 0) {
		launch_str = g_strdup_printf(
			"proxysrc name=hub_proxy_src ! queue name=tcp_in_q leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=0 ! "
			"%s%s ! tcpserversink name=tcp_sink async=false",
			ei_frag, caps_str);
	} else if (g_strcmp0(fmt, "mpegts") == 0) {
		launch_str = g_strdup_printf(
			"proxysrc name=hub_proxy_src ! queue name=tcp_in_q leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=0 ! "
			"%s%s ! mpegtsmux alignment=7 ! tcpserversink name=tcp_sink async=false",
			ei_frag, caps_str);
	} else {
		launch_str = g_strdup_printf(
			"proxysrc name=hub_proxy_src ! queue name=tcp_in_q leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=0 ! "
			"%s%s ! gdppay ! tcpserversink name=tcp_sink async=false",
			ei_frag, caps_str);
	}

	struct gst_hub_branch *branch = bzalloc(sizeof(struct gst_hub_branch));
	g_atomic_int_set(&branch->refcount, 1);
	branch->name = bstrdup(name ? name : "TCP Server");
	branch->host = bstrdup(requested_host);
	branch->service = bstrdup(port_str);
	branch->is_pipeline = true;
	branch->is_tcp = true;
	branch->pipeline = gst_master_pipeline_ref(pipeline);
	branch->active = true;
	g_mutex_init(&branch->lock);

	branch->master_branch = attach_proxy_sink_branch(pipeline, branch);
	if (!branch->master_branch) {
		gst_master_pipeline_unref(branch->pipeline);
		branch->pipeline = NULL;
		branch->active = false;
		hub_branch_unref(branch);
		g_free(launch_str);
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}
	branch->output_pipe = create_proxy_output_pipeline(launch_str, branch->proxy_sink, branch->name);
	if (!branch->output_pipe) {
		gst_master_pipeline_detach_branch(pipeline, branch->master_branch);
		branch->master_branch = NULL;
		gst_object_unref(branch->proxy_sink);
		branch->proxy_sink = NULL;
		gst_master_pipeline_unref(branch->pipeline);
		branch->pipeline = NULL;
		branch->active = false;
		hub_branch_unref(branch);
		g_free(launch_str);
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}
	branch->tcp_sink = gst_bin_get_by_name_recurse_up(GST_BIN(branch->output_pipe), "tcp_sink");
	if (!branch->tcp_sink) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] TCP output pipeline '%s' has no tcpserversink",
			branch->name);
		gst_element_set_state(branch->output_pipe, GST_STATE_NULL);
		gst_object_unref(branch->output_pipe);
		branch->output_pipe = NULL;
		gst_master_pipeline_detach_branch(pipeline, branch->master_branch);
		branch->master_branch = NULL;
		gst_object_unref(branch->proxy_sink);
		branch->proxy_sink = NULL;
		gst_master_pipeline_unref(branch->pipeline);
		branch->pipeline = NULL;
		branch->active = false;
		hub_branch_unref(branch);
		g_free(launch_str);
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}
	g_object_set(branch->tcp_sink, "host", requested_host, "port", port_num, "sync", FALSE, NULL);
	gst_util_set_object_arg(G_OBJECT(branch->tcp_sink), "sync-method", "latest-keyframe");
	gst_util_set_object_arg(G_OBJECT(branch->tcp_sink), "recover-policy", "latest-keyframe");
	g_signal_connect_data(branch->tcp_sink, "client-added", G_CALLBACK(tcp_client_added_cb),
		hub_branch_ref(branch), hub_branch_closure_unref, 0);
	g_signal_connect_data(branch->tcp_sink, "client-removed", G_CALLBACK(tcp_client_removed_cb),
		hub_branch_ref(branch), hub_branch_closure_unref, 0);

	GstStateChangeReturn state_ret = gst_element_set_state(branch->output_pipe, GST_STATE_PLAYING);
	if (state_ret == GST_STATE_CHANGE_FAILURE) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to start TCP output pipeline '%s'",
			branch->name);
		g_signal_handlers_disconnect_by_data(branch->tcp_sink, branch);
		gst_object_unref(branch->tcp_sink);
		branch->tcp_sink = NULL;
		gst_element_set_state(branch->output_pipe, GST_STATE_NULL);
		gst_object_unref(branch->output_pipe);
		branch->output_pipe = NULL;
		gst_master_pipeline_detach_branch(pipeline, branch->master_branch);
		branch->master_branch = NULL;
		gst_object_unref(branch->proxy_sink);
		branch->proxy_sink = NULL;
		gst_master_pipeline_unref(branch->pipeline);
		branch->pipeline = NULL;
		branch->active = false;
		hub_branch_unref(branch);
		g_free(launch_str);
		g_mutex_unlock(&g_hub_mutex);
		return NULL;
	}
	branch->next = g_branches;
	g_branches = branch;
	blog(LOG_INFO, "[obs-gstreamer-rtspserver] TCP server branch '%s' listening independently on tcp://%s:%s (format=%s, codec=%s): %s",
		branch->name, requested_host, port_str, fmt,
		is_hevc ? "h265" : "h264", launch_str);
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
	g_atomic_int_set(&branch->refcount, 1);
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

	g_mutex_lock(&branch->lock);
	GstElement *proxy_sink = branch->active && branch->proxy_sink
		? gst_object_ref(branch->proxy_sink)
		: NULL;
	gst_master_pipeline_t *pipeline = branch->active && branch->pipeline
		? gst_master_pipeline_ref(branch->pipeline)
		: NULL;
	if (!proxy_sink || !pipeline) {
		g_mutex_unlock(&branch->lock);
		if (proxy_sink) gst_object_unref(proxy_sink);
		if (pipeline) gst_master_pipeline_unref(pipeline);
		return;
	}

	GstElement *media_element = gst_rtsp_media_get_element(media);
	GstElement *proxy_src = media_element && GST_IS_BIN(media_element)
		? gst_bin_get_by_name_recurse_up(GST_BIN(media_element), "rtsp_proxy_src")
		: NULL;
	if (!proxy_src) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] RTSP media has no proxysrc; refusing to prepare media without the master handoff");
		if (media_element)
			GST_ELEMENT_ERROR(media_element, CORE, MISSING_PLUGIN,
				("RTSP media pipeline is missing rtsp_proxy_src"), (NULL));
		g_mutex_unlock(&branch->lock);
		gst_object_unref(proxy_sink);
		gst_master_pipeline_unref(pipeline);
		if (media_element) gst_object_unref(media_element);
		return;
	}

	g_object_set(proxy_src, "proxysink", proxy_sink, NULL);
	GstPad *proxy_src_pad = gst_element_get_static_pad(proxy_src, "src");
	struct rtsp_proxy_stream_events *stream_events =
		g_new0(struct rtsp_proxy_stream_events, 1);
	stream_events->is_hevc = branch->is_hevc;
	stream_events->stream_id = g_strdup_printf("obs-gstreamer-rtsp-%d",
		g_atomic_int_add(&g_rtsp_stream_seq, 1) + 1);
	gulong event_probe_id = proxy_src_pad
		? gst_pad_add_probe(proxy_src_pad, GST_PAD_PROBE_TYPE_BUFFER,
			rtsp_proxy_stream_events_probe, stream_events,
			rtsp_proxy_stream_events_free)
		: 0;
	if (!proxy_src_pad || !event_probe_id) {
		blog(LOG_ERROR, "[obs-gstreamer-rtspserver] Failed to install RTSP proxy stream-event probe");
		GST_ELEMENT_ERROR(media_element, CORE, FAILED,
			("Could not initialize RTSP proxy stream events"), (NULL));
		if (!event_probe_id)
			rtsp_proxy_stream_events_free(stream_events);
		if (proxy_src_pad)
			gst_object_unref(proxy_src_pad);
		g_object_set(proxy_src, "proxysink", NULL, NULL);
		gst_object_unref(proxy_src);
		g_mutex_unlock(&branch->lock);
		gst_object_unref(proxy_sink);
		gst_master_pipeline_unref(pipeline);
		gst_object_unref(media_element);
		return;
	}
	gst_object_unref(proxy_src_pad);
	gst_object_unref(proxy_src);
	gst_rtsp_media_set_eos_shutdown(media, FALSE);
	gst_rtsp_media_set_reusable(media, FALSE);

	GstClock *hub_clock = gst_master_pipeline_ref_clock(pipeline);
	if (hub_clock) {
		gst_rtsp_media_set_clock(media, hub_clock);
		gst_object_unref(hub_clock);
	}
	GstElement *hub_pipe = gst_master_pipeline_ref_pipe(pipeline);
	GstObject *media_parent = gst_object_get_parent(GST_OBJECT(media_element));
	if (hub_pipe && media_parent && GST_IS_PIPELINE(media_parent)) {
		GstClockTime base_time = gst_element_get_base_time(hub_pipe);
		gst_element_set_start_time(GST_ELEMENT(media_parent), GST_CLOCK_TIME_NONE);
		if (base_time != GST_CLOCK_TIME_NONE)
			gst_element_set_base_time(GST_ELEMENT(media_parent), base_time);
	}
	if (media_parent) gst_object_unref(media_parent);
	if (hub_pipe) gst_object_unref(hub_pipe);
	gst_object_unref(proxy_sink);
	gst_object_unref(media_element);

	bool new_media = (branch->media != media);
	if (new_media) {
		if (branch->media) {
			g_signal_handlers_disconnect_by_data(branch->media, branch);
			gst_object_unref(branch->media);
		}
		branch->media = (GstRTSPMedia *)gst_object_ref(media);
		branch->client_count = 1;
		g_signal_connect_data(media, "unprepared", G_CALLBACK(media_unprepared_cb),
			hub_branch_ref(branch), hub_branch_closure_unref, 0);
	}
	int current_clients = branch->client_count;
	gst_master_branch_t *master_branch = new_media && branch->master_branch
		? gst_master_branch_ref(branch->master_branch)
		: NULL;
	g_mutex_unlock(&branch->lock);

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] RTSP media configured on %s%s (active_media=%d, proxysink/proxysrc handoff)",
		branch->service ? branch->service : "", branch->mount_point ? branch->mount_point : "",
		current_clients);

	if (master_branch) {
		gst_master_pipeline_set_branch_active(pipeline, master_branch, true);
		gst_master_branch_unref(master_branch);
		gst_master_pipeline_request_keyframe(pipeline);
	}
	gst_master_pipeline_unref(pipeline);
}

static void rtsp_media_disconnect_proxy(GstRTSPMedia *media)
{
	GstElement *media_element = gst_rtsp_media_get_element(media);
	if (media_element && GST_IS_BIN(media_element)) {
		GstElement *proxy_src = gst_bin_get_by_name_recurse_up(
			GST_BIN(media_element), "rtsp_proxy_src");
		if (proxy_src) {
			g_object_set(proxy_src, "proxysink", NULL, NULL);
			gst_object_unref(proxy_src);
		}
	}
	if (media_element)
		gst_object_unref(media_element);
}

static void media_unprepared_cb(GstRTSPMedia *media, gpointer user_data)
{
	struct gst_hub_branch *branch = (struct gst_hub_branch *)user_data;
	if (!branch) return;

	g_mutex_lock(&branch->lock);
	if (!branch->active || branch->media != media) {
		g_mutex_unlock(&branch->lock);
		return;
	}

	branch->client_count = 0;
	int remaining = branch->client_count;
	g_signal_handlers_disconnect_by_data(branch->media, branch);
	gst_object_unref(branch->media);
	branch->media = NULL;
	gst_master_pipeline_t *pipeline = branch->pipeline
		? gst_master_pipeline_ref(branch->pipeline)
		: NULL;
	gst_master_branch_t *master_branch = branch->master_branch
		? gst_master_branch_ref(branch->master_branch)
		: NULL;
	g_mutex_unlock(&branch->lock);
	if (pipeline && master_branch)
		gst_master_pipeline_set_branch_active(pipeline, master_branch, false);
	if (master_branch)
		gst_master_branch_unref(master_branch);
	if (pipeline)
		gst_master_pipeline_unref(pipeline);
	rtsp_media_disconnect_proxy(media);

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] RTSP client disconnected on %s%s (remaining=%d)",
		branch->service ? branch->service : "", branch->mount_point ? branch->mount_point : "",
		remaining);
}

struct rtsp_unprepare_sync {
	volatile gint refcount;
	GMutex lock;
	GCond cond;
	bool done;
	GstRTSPMedia *media;
};

static void rtsp_unprepare_sync_unref(gpointer data)
{
	struct rtsp_unprepare_sync *sync = (struct rtsp_unprepare_sync *)data;
	if (!sync) return;
	if (g_atomic_int_dec_and_test(&sync->refcount)) {
		if (sync->media)
			gst_object_unref(sync->media);
		g_cond_clear(&sync->cond);
		g_mutex_clear(&sync->lock);
		g_free(sync);
	}
}

static gboolean rtsp_unprepare_sync_cb(gpointer data)
{
	struct rtsp_unprepare_sync *sync = (struct rtsp_unprepare_sync *)data;
	if (sync && sync->media)
		gst_rtsp_media_unprepare(sync->media);
	if (sync) {
		g_mutex_lock(&sync->lock);
		sync->done = true;
		g_cond_signal(&sync->cond);
		g_mutex_unlock(&sync->lock);
	}
	return G_SOURCE_REMOVE;
}

static void unprepare_media_on_rtsp_context(GstRTSPMedia *media)
{
	if (!media) return;
	g_mutex_lock(&g_rtsp_ctx_mutex);
	GMainContext *ctx = g_rtsp_context ? g_main_context_ref(g_rtsp_context) : NULL;
	g_mutex_unlock(&g_rtsp_ctx_mutex);

	if (ctx && !g_main_context_is_owner(ctx)) {
		struct rtsp_unprepare_sync *sync = g_new0(struct rtsp_unprepare_sync, 1);
		g_atomic_int_set(&sync->refcount, 2);
		g_mutex_init(&sync->lock);
		g_cond_init(&sync->cond);
		sync->media = gst_object_ref(media);
		g_main_context_invoke_full(ctx, G_PRIORITY_DEFAULT, rtsp_unprepare_sync_cb,
			sync, rtsp_unprepare_sync_unref);

		g_mutex_lock(&sync->lock);
		gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
		while (!sync->done) {
			if (!g_cond_wait_until(&sync->cond, &sync->lock, deadline))
				break;
		}
		g_mutex_unlock(&sync->lock);
		rtsp_unprepare_sync_unref(sync);
		g_main_context_unref(ctx);
		return;
	}
	if (ctx) g_main_context_unref(ctx);
	gst_rtsp_media_unprepare(media);
}

/* Expects g_hub_mutex to be HELD on entry; unlocks g_hub_mutex before blocking teardown. */
static void stop_branch_internal(struct gst_hub_branch *branch)
{
	if (!branch) {
		g_mutex_unlock(&g_hub_mutex);
		return;
	}

	bool found = false;
	if (g_branches == branch) {
		g_branches = branch->next;
		found = true;
	} else {
		struct gst_hub_branch *prev = g_branches;
		while (prev && prev->next != branch) prev = prev->next;
		if (prev) {
			prev->next = branch->next;
			found = true;
		}
	}

	g_mutex_lock(&branch->lock);
	branch->active = false;
	branch->client_count = 0;
	gst_master_branch_t *master_branch = branch->master_branch;
	branch->master_branch = NULL;
	gst_master_pipeline_t *pipeline = branch->pipeline;
	branch->pipeline = NULL;
	GstElement *proxy_sink_to_unref = branch->proxy_sink;
	branch->proxy_sink = NULL;

	GstElement *tcp_sink_to_unref = branch->tcp_sink;
	branch->tcp_sink = NULL;
	GstElement *output_pipe_to_stop = branch->output_pipe;
	branch->output_pipe = NULL;

	GstElement *pipe_to_stop = branch->pipe;
	branch->pipe = NULL;

	GstRTSPMedia *media_to_unprepare = branch->media;
	branch->media = NULL;

	GstRTSPMediaFactory *factory_to_unref = NULL;
	GstRTSPMountPoints *mounts_to_remove = NULL;
	char *mount_point_copy = NULL;
	struct gst_hub_server_entry *server_to_destroy = NULL;

	if (!branch->is_pipeline) {
		if (branch->factory) {
			factory_to_unref = branch->factory;
			branch->factory = NULL;
			if (branch->server_entry && branch->server_entry->mounts && branch->mount_point) {
				mounts_to_remove = gst_object_ref(branch->server_entry->mounts);
				mount_point_copy = bstrdup(branch->mount_point);
			}
		}
		if (branch->server_entry) {
			server_to_destroy = detach_rtsp_server_locked(branch->server_entry);
			branch->server_entry = NULL;
		}
	}

	g_mutex_unlock(&branch->lock);
	g_mutex_unlock(&g_hub_mutex);

	/* Tear down factory/mount, unprepare media, and destroy RTSP server outside both
	 * branch->lock and g_hub_mutex to avoid deadlocks and allow blocked prepare() threads
	 * to unblock before gst_object_unref(server). */
	if (factory_to_unref) {
		g_signal_handlers_disconnect_by_data(factory_to_unref, branch);
		if (mounts_to_remove && mount_point_copy) {
			gst_rtsp_mount_points_remove_factory(mounts_to_remove, mount_point_copy);
		}
		gst_object_unref(factory_to_unref);
	}
	if (mounts_to_remove) gst_object_unref(mounts_to_remove);
	bfree(mount_point_copy);

	if (media_to_unprepare) {
		g_signal_handlers_disconnect_by_data(media_to_unprepare, branch);
		rtsp_media_disconnect_proxy(media_to_unprepare);
		unprepare_media_on_rtsp_context(media_to_unprepare);
		gst_object_unref(media_to_unprepare);
	}

	if (server_to_destroy) {
		destroy_rtsp_server_unlocked(server_to_destroy);
	}

	if (tcp_sink_to_unref) {
		g_signal_handlers_disconnect_by_data(tcp_sink_to_unref, branch);
		gst_object_unref(tcp_sink_to_unref);
	}

	if (output_pipe_to_stop) {
		gst_element_set_state(output_pipe_to_stop, GST_STATE_NULL);
		gst_object_unref(output_pipe_to_stop);
	}

	if (master_branch) {
		gst_master_pipeline_detach_branch(pipeline, master_branch);
	}
	if (proxy_sink_to_unref)
		gst_object_unref(proxy_sink_to_unref);
	if (pipeline) {
		gst_master_pipeline_unref(pipeline);
	}

	if (pipe_to_stop) {
		gst_element_set_state(pipe_to_stop, GST_STATE_NULL);
		gst_object_unref(pipe_to_stop);
	}

	blog(LOG_INFO, "[obs-gstreamer-rtspserver] Stopped and destroyed branch '%s'",
		branch->name ? branch->name : "unnamed");

	if (found)
		hub_branch_unref(branch);
}

void gst_render_hub_stop_branch(struct gst_hub_branch *branch)
{
	if (!branch) return;
	g_mutex_lock(&g_hub_mutex);
	stop_branch_internal(branch); /* unlocks g_hub_mutex */
}

bool gst_render_hub_is_branch_active(const struct gst_hub_branch *branch)
{
	if (!branch) return false;
	struct gst_hub_branch *mutable_branch = (struct gst_hub_branch *)branch;
	g_mutex_lock(&mutable_branch->lock);
	bool is_active = mutable_branch->active;
	g_mutex_unlock(&mutable_branch->lock);
	return is_active;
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
	while (true) {
		g_mutex_lock(&g_hub_mutex);
		if (!g_branches) {
			g_mutex_unlock(&g_hub_mutex);
			break;
		}
		stop_branch_internal(g_branches); /* unlocks g_hub_mutex */
	}
	/* Drain any pending async leave_bin/cleanup callbacks before stopping the RTSP loop */
	hub_rtsp_wait_all_cleanups();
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
	g_mutex_lock(&g_rtsp_ctx_mutex);
	GMainContext *ctx_to_unref = g_rtsp_context;
	g_rtsp_context = NULL;
	g_mutex_unlock(&g_rtsp_ctx_mutex);
	if (ctx_to_unref) {
		g_main_context_unref(ctx_to_unref);
	}
}
