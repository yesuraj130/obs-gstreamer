/*
 * obs-gstreamer: Master Hardware Encoder Pipeline & v4.4 Pub-Sub Subscriber Hub
 */

#ifndef GSTREAMER_MASTER_PIPELINE_H
#define GSTREAMER_MASTER_PIPELINE_H

#include <stdbool.h>
#include <stdint.h>
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/video/video.h>
#include <obs.h>

#include "gstreamer-master-hub-core.h"

#ifndef HAVE_GST_D3D11
#define HAVE_GST_D3D11 0
#endif

#ifndef HAVE_GST_GL
#define HAVE_GST_GL 0
#endif

#if HAVE_GST_D3D11
#include <d3d11.h>
#include <d3d10_1.h>
#include <gst/d3d11/gstd3d11device.h>
#endif

#if HAVE_GST_GL
#include <gst/gl/gl.h>
#include <gst/gl/gstglfuncs.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gst_master_pipeline gst_master_pipeline_t;
typedef struct gst_master_branch gst_master_branch_t;
typedef struct gst_hub_subscriber gst_hub_subscriber_t;

typedef void (*gst_master_state_cb)(bool active, gpointer user_data);
typedef void (*gst_master_branch_error_cb)(gst_master_branch_t *branch, const char *error_msg, gpointer user_data);
typedef void (*gst_hub_sub_error_cb)(gst_hub_subscriber_t *sub, const char *error_msg, bool fatal_not_linked, gpointer user_data);

/* Audio format requested by a subscriber */
typedef enum {
	HUB_SUB_AUDIO_NONE = 0,
	HUB_SUB_AUDIO_OPUS = 1,
	HUB_SUB_AUDIO_AAC  = 2
} hub_sub_audio_mode_t;

/* Custom branch-local GstMeta for exact recovery IDR correlation (transform_func returns FALSE) */
typedef struct {
	GstMeta  meta;
	uint64_t branch_gen;
	uint64_t recovery_token;
} GstHubRecoveryMeta;

GType gst_hub_recovery_meta_api_get_type(void);
#define GST_HUB_RECOVERY_META_API_TYPE (gst_hub_recovery_meta_api_get_type())
const GstMetaInfo *gst_hub_recovery_meta_get_info(void);
GstHubRecoveryMeta *gst_buffer_add_hub_recovery_meta(GstBuffer *buffer, uint64_t branch_gen, uint64_t recovery_token);
GstHubRecoveryMeta *gst_buffer_get_hub_recovery_meta(GstBuffer *buffer);

/* SPSC bounded queue slot */
typedef struct {
	GstSample *sample;
	uint64_t   enqueue_ts_ns;
} hub_spsc_slot_t;

typedef struct {
	GMutex              lock; /* leaf lock: NO alloc, IO, unref, or nested locks */
	hub_ring_ctrl_t     ctrl;
	hub_spsc_slot_t    *slots;
	hub_latency_stats_t residence_stats;
} hub_spsc_queue_t;

/* Per-track master pipeline state (Video, Opus, AAC) */
typedef struct {
	hub_track_t      track;
	GstElement      *pipe;
	GstElement      *appsrc;
	GstElement      *appsink;
	GSource         *bus_source;
	guint64          pipe_gen;
	guint64          encoder_gen;
	hub_state_ctrl_t ctrl;
	bool             state_wake_pending;
	int              active_subs;
	uint64_t         last_appsink_dropped;
	uint64_t         appsink_dropped_delta;
	uint64_t         last_idr_req_ns;
	char            *selected_encoder;
	hub_spsc_queue_t queue;
} hub_track_state_t;

/* Independent per-branch subscriber (sole producer: dispatcher thread) */
struct gst_hub_subscriber {
	volatile gint      refcount;
	gst_master_pipeline_t *hub;
	char              *name;

	/* Protected by sub->lock (leaf for appsrc src-pad probe!) */
	GMutex             lock;
	GstElement        *video_appsrc;
	GstElement        *audio_appsrc;
	gulong             video_probe_id;
	hub_pts_mode_t     pts_mode;
	hub_sub_audio_mode_t audio_mode;
	bool               wants_video;
	bool               has_video_base;
	uint64_t           video_base_pts;
	bool               has_audio_base;
	uint64_t           audio_base_pts;
	hub_recov_corr_t   recov;
	hub_push_budget_t  push_budget;
	uint64_t           push_count;
	uint64_t           drop_count;
	uint64_t           last_video_appsrc_dropped;
	hub_latency_stats_t push_latency;

	/* Protected by hub->sub_mutex */
	bool               active;
	bool               detaching;
	bool               quarantined;
	int                in_flight;
	GCond              drain_cond;

	/* Error callback */
	gst_hub_sub_error_cb error_cb;
	gpointer           error_user_data;
	GDestroyNotify     error_user_data_destroy;
};

/* Legacy branch struct retained for source compatibility */
struct gst_master_branch
{
	volatile gint refcount;
	gst_master_pipeline_t *hub;
	GstElement *bin;
	GstElement *aux_element;
	GPtrArray *extra_elements;
	GstPad *tee_pad;
	GstPad *sink_pad;
	gulong keyframe_probe_id;
	volatile gint waiting_for_keyframe;
	volatile gint active;
	volatile gint failed;
	char *name;
	bool detaching;
	gst_master_branch_error_cb error_cb;
	gpointer error_user_data;
	GDestroyNotify error_user_data_destroy;
};

/* Telemetry snapshot for dock UI / JSON export (v4.4 §3.7) */
typedef struct {
	bool                   master_video_active;
	bool                   master_opus_active;
	bool                   master_aac_active;
	char                   video_codec[16];
	char                   video_encoder[64];
	char                   aac_encoder[64];
	int                    active_video_subs;
	int                    active_opus_subs;
	int                    active_aac_subs;
	size_t                 queue_depth[HUB_TRACK_COUNT];
	size_t                 queue_peak[HUB_TRACK_COUNT];
	uint64_t               queue_drops[HUB_TRACK_COUNT];
	uint64_t               appsink_dropped_delta[HUB_TRACK_COUNT];
	hub_latency_snapshot_t residence[HUB_TRACK_COUNT];
	hub_latency_snapshot_t enqueue_latency;
	hub_latency_snapshot_t dispatch_latency;
	uint64_t               master_audio_drop_count[HUB_AUDIO_COUNT];
	uint64_t               dropped_audio_duration_ns[HUB_AUDIO_COUNT];
	uint64_t               deep_copy_fallback_count;
	uint64_t               idr_recovery_count;
	uint64_t               time_waiting_for_idr_ms;
	uint64_t               ps_validation_reject_count;
	int                    retained_bundles;
	int                    worker_slots_occupied;
	int                    hung_worker_count;
	uint64_t               teardown_stuck_count;
	uint64_t               teardown_overflow_count;
	uint64_t               max_teardown_ms;
	uint64_t               audio_domain_offset_ns;
	bool                   audio_domain_checked;
} gst_master_telemetry_t;

#define GST_MASTER_MAX_GPU_SLOTS 4
#define GST_MASTER_DEFAULT_GPU_SLOTS 2

#if HAVE_GST_D3D11
typedef struct gst_d3d11_texture_slot
{
	ID3D11Texture2D *texture;
	ID3D11Texture2D *gst_texture;
	HANDLE shared_handle;
	volatile gint in_use;
} gst_d3d11_texture_slot_t;
#endif

#if HAVE_GST_GL
typedef struct gst_gl_texture_slot
{
	GLuint texture;
	GLuint read_fbo;
	GLuint draw_fbo;
	GLuint read_attachment_texture;
	volatile gint in_use;
} gst_gl_texture_slot_t;
#endif

struct gst_master_pipeline
{
	uint32_t width;
	uint32_t height;
	uint32_t fps_num;
	uint32_t fps_den;
	uint32_t frame_index;

	GstElement *pipe;
	GstElement *appsrc;
	GstElement *appsink;
	GstElement *tee; /* Legacy alias (NULL in v4.4 hub mode unless custom tee) */
	GstClock *clock;
	gs_stagesurf_t *stagesurf;
	bool gpu_input;
	char *selected_encoder;
	char *video_codec;
	bool is_h265;
	GstVideoFormat appsrc_format;
	GstVideoFormat requested_raw_format;
	GstVideoInfo raw_video_info;
	gchar *colorimetry_str;

	/* Exclusive owner of ALL timeline/epoch & per-track audio PTS fields (leaf lock) */
	GMutex pts_mutex;
	volatile gint has_first_pts_atomic;
	volatile gint need_startup_keyframe;
	bool has_first_pts;
	uint64_t stream_epoch;
	uint64_t epoch_reset_gen;
	uint64_t first_obs_pts;
	uint64_t gst_base_running_time;
	uint64_t last_pts;
	uint64_t cached_frame_duration;
	uint64_t last_video_out_pts;
	bool has_last_video_out_pts;
	bool is_vfr;
	int gpu_buffer_slots;

	/* Per-track audio PTS state (strictly under pts_mutex) */
	hub_audio_pts_state_t audio_pts[HUB_AUDIO_COUNT];
	bool audio_domain_checked;
	int64_t audio_domain_offset_ns;
	uint64_t last_obs_video_ts_ns;
	bool obs_audio_connected;
	uint32_t audio_sample_rate;
	uint32_t audio_channels;

#if HAVE_GST_D3D11
	GstD3D11Device *d3d11_device;
	ID3D11Device *d3d11_native_device;
	gst_d3d11_texture_slot_t d3d11_slots[GST_MASTER_MAX_GPU_SLOTS];
	int d3d11_slot_count;
	uint32_t d3d11_slot_cursor;
	GstAllocator *d3d11_allocator;
	GstVideoInfo d3d11_video_info;
	bool d3d11_info_valid;
	bool d3d11_texture_ready;
	bool is_d3d11_encoder;
#endif
#if HAVE_GST_GL
	GstGLDisplay *gl_display;
	GstGLContext *gl_app_context;
	GstGLContext *gl_context;
	gst_gl_texture_slot_t gl_slots[GST_MASTER_MAX_GPU_SLOTS];
	int gl_slot_count;
	uint32_t gl_slot_cursor;
	GstAllocator *gl_allocator;
	GstVideoInfo gl_video_info;
	bool gl_info_valid;
	bool gl_texture_ready;
	bool gl_rgb_pipeline;
#endif
	bool custom_d3d11_memory;

	/* v4.4 Pub-Sub Hub State */
	hub_track_state_t tracks[HUB_TRACK_COUNT];
	hub_ps_cache_t    ps_cache;
	volatile gint     master_waiting_for_idr;
	uint64_t          idr_wait_start_ns;
	uint64_t          idr_recovery_count;
	uint64_t          total_idr_wait_ms;
	uint64_t          deep_copy_fallback_count;
	hub_latency_stats_t enqueue_latency;
	hub_latency_stats_t dispatch_latency;

	/* Single-owner State Worker Thread */
	GMutex   state_mutex; /* BOOKKEEPING ONLY: NEVER held across set_state()/get_state() */
	GCond    state_cond;
	GThread *state_thread;
	bool     state_stop;

	/* Hub GMainContext / loop for bus watches & long-lived reconnect timers */
	GMainContext *hub_main_ctx;
	GMainLoop    *hub_main_loop;
	GThread      *hub_main_thread;

	/* Dedicated Fan-Out Dispatcher Thread */
	GMutex    dispatch_mutex;
	GCond     dispatch_cond;
	bool      dispatch_wake_pending;
	bool      dispatch_stop;
	GThread  *dispatch_thread;
	hub_rr_sched_t rr_sched;

	/* Subscribers (protected by sub_mutex) */
	GMutex     sub_mutex;
	GPtrArray *subscribers;

	/* Teardown worker pool tracking */
	GMutex          teardown_mutex;
	GCond           teardown_cond;
	GQueue         *teardown_queue;
	GThread        *teardown_workers[HUB_MAX_TEARDOWN_WORKERS];
	bool            teardown_stop;
	hub_td_budget_t td_budget;
	uint64_t        max_teardown_ms;
	GPtrArray      *stuck_reaper_list;
	GPtrArray      *shutdown_overflow_list;

	gint active_destinations;
	volatile gint pipeline_failed;
	uint64_t texture_push_count;
	uint64_t texture_drop_count;
	volatile gint flow_error_log_count;
	gpointer cpu_frame_slot;
	gpointer cpu_frame_cache;
	uint64_t cpu_frame_drop_count;

	GPtrArray *branches;
	GMutex branch_mutex;
	gint pending_error_tasks;
	GMutex error_task_mutex;
	GCond error_task_cond;
	volatile gint refcount;
	volatile gint destroying;

	gst_master_state_cb state_cb;
	gpointer state_user_data;
};

/* Element probing & encoder selection (protected) */
bool gst_master_pipeline_element_available(const char *factory_name);
const char *gst_master_pipeline_select_encoder(const char *requested_encoder, const char *video_codec, bool gpu_input);
const char *gst_master_pipeline_select_aac_encoder(void);

/* Lifecycle */
gst_master_pipeline_t *gst_master_pipeline_create(const char *custom_master_pipe, const char *encoder_type, const char *video_codec, int bitrate_kbps, int keyint_sec, uint32_t width, uint32_t height, uint32_t fps_num, uint32_t fps_den, bool gpu_input, gst_master_state_cb state_cb, gpointer user_data);
gst_master_pipeline_t *gst_master_pipeline_create_with_format(const char *custom_master_pipe, const char *encoder_type, const char *video_codec, int bitrate_kbps, int keyint_sec, uint32_t width, uint32_t height, uint32_t fps_num, uint32_t fps_den, bool gpu_input, GstVideoFormat raw_format, gst_master_state_cb state_cb, gpointer user_data);
const char *gst_master_pipeline_get_codec(gst_master_pipeline_t *hub);
bool gst_master_pipeline_is_h265(gst_master_pipeline_t *hub);
GstElement *gst_master_pipeline_get_pipe(gst_master_pipeline_t *hub);
GstElement *gst_master_pipeline_get_tee(gst_master_pipeline_t *hub);
GstClock *gst_master_pipeline_get_clock(gst_master_pipeline_t *hub);
GstElement *gst_master_pipeline_ref_pipe(gst_master_pipeline_t *hub);
GstClock *gst_master_pipeline_ref_clock(gst_master_pipeline_t *hub);
GMainContext *gst_master_pipeline_get_main_context(gst_master_pipeline_t *hub);
gst_master_pipeline_t *gst_master_pipeline_ref(gst_master_pipeline_t *hub);
void gst_master_pipeline_unref(gst_master_pipeline_t *hub);
void gst_master_pipeline_destroy(gst_master_pipeline_t *hub);

/* Frame push methods (protected D3D11 / GL / CPU paths) */
void gst_master_pipeline_push_texture(gst_master_pipeline_t *hub, void *gpu_handle, uint64_t pts);
void gst_master_pipeline_push_raw_video(gst_master_pipeline_t *hub, struct video_data *frame);

/* v4.4 Pub-Sub Subscriber & Teardown Pool API */
gst_hub_subscriber_t *gst_hub_subscriber_ref(gst_hub_subscriber_t *sub);
void gst_hub_subscriber_unref(gst_hub_subscriber_t *sub);

gst_hub_subscriber_t *gst_master_pipeline_attach_subscriber(
	gst_master_pipeline_t *hub,
	const char *name,
	GstElement *video_appsrc,
	GstElement *audio_appsrc,
	hub_pts_mode_t pts_mode,
	hub_sub_audio_mode_t audio_mode,
	bool start_active,
	gst_hub_sub_error_cb error_cb,
	gpointer error_user_data,
	GDestroyNotify error_destroy);

void gst_master_pipeline_set_subscriber_active(gst_master_pipeline_t *hub, gst_hub_subscriber_t *sub, bool active);
void gst_master_pipeline_detach_subscriber(gst_master_pipeline_t *hub, gst_hub_subscriber_t *sub);

/* Submit an independent branch pipeline bundle to the bounded teardown worker pool.
 * Takes ownership of refs on pipe, src (optional), audio_src (optional), sub (optional).
 * If finalize_eos is true (e.g. MKV), pushes EOS and waits up to 5s as sole bus consumer before set_state(NULL). */
bool gst_master_pipeline_submit_teardown(
	gst_master_pipeline_t *hub,
	const char *name,
	GstElement *branch_pipe,
	GstElement *video_appsrc,
	GstElement *audio_appsrc,
	gst_hub_subscriber_t *sub,
	bool finalize_eos);

/* Explicit wake helper (PRECONDITION: caller MUST NOT hold hub->state_mutex) */
void master_wake_state_worker(gst_master_pipeline_t *hub, hub_track_t track);

/* Coalesced IDR request (250 ms minimum interval) */
void gst_master_pipeline_request_keyframe(gst_master_pipeline_t *hub);

/* Telemetry snapshot for dock UI / JSON export */
void gst_master_pipeline_get_telemetry(gst_master_pipeline_t *hub, gst_master_telemetry_t *out);

/* Legacy tee-branch compatibility wrappers */
gst_master_branch_t *gst_master_pipeline_attach_branch(gst_master_pipeline_t *hub, GstElement *branch_bin, const char *name, bool wait_for_keyframe);
gst_master_branch_t *gst_master_pipeline_attach_branch_with_error_cb(gst_master_pipeline_t *hub, GstElement *branch_bin, const char *name, bool wait_for_keyframe, gst_master_branch_error_cb cb, gpointer user_data, GDestroyNotify destroy_notify);
gst_master_branch_t *gst_master_pipeline_attach_branch_deferred_with_error_cb(gst_master_pipeline_t *hub, GstElement *branch_bin, const char *name, bool wait_for_keyframe, gst_master_branch_error_cb cb, gpointer user_data, GDestroyNotify destroy_notify);
gst_master_branch_t *gst_master_pipeline_link_branch(gst_master_pipeline_t *hub, GstElement *branch_bin, const char *name, bool wait_for_keyframe);
gst_master_branch_t *gst_master_pipeline_link_branch_with_error_cb(gst_master_pipeline_t *hub, GstElement *branch_bin, const char *name, bool wait_for_keyframe, gst_master_branch_error_cb cb, gpointer user_data, GDestroyNotify destroy_notify);
gst_master_branch_t *gst_master_pipeline_link_branch_deferred_with_error_cb(gst_master_pipeline_t *hub, GstElement *branch_bin, const char *name, bool wait_for_keyframe, gst_master_branch_error_cb cb, gpointer user_data, GDestroyNotify destroy_notify);
void gst_master_pipeline_detach_branch(gst_master_pipeline_t *hub, gst_master_branch_t *branch);
void gst_master_pipeline_set_branch_active(gst_master_pipeline_t *hub, gst_master_branch_t *branch, bool active);
void gst_master_pipeline_ensure_paused(gst_master_pipeline_t *hub);
void gst_master_pipeline_restore_bus_handler(gst_master_pipeline_t *hub);
void gst_master_pipeline_set_branch_error_cb(gst_master_pipeline_t *hub, gst_master_branch_t *branch, gst_master_branch_error_cb cb, gpointer user_data, GDestroyNotify destroy_notify);
void gst_master_pipeline_set_branch_aux_element(gst_master_pipeline_t *hub, gst_master_branch_t *branch, GstElement *aux_element);
void gst_master_pipeline_add_branch_extra_element(gst_master_pipeline_t *hub, gst_master_branch_t *branch, GstElement *elem);
void gst_master_pipeline_set_gpu_buffer_slots(gst_master_pipeline_t *hub, int slots);
gst_master_branch_t *gst_master_branch_ref(gst_master_branch_t *branch);
void gst_master_branch_unref(gst_master_branch_t *branch);
bool gst_master_pipeline_has_errorignore(void);

#ifdef __cplusplus
}
#endif

#endif /* GSTREAMER_MASTER_PIPELINE_H */
