/*
 * obs-gstreamer: Master Hardware Encoder Pipeline & Pub-Sub Subscriber Hub
 */

#ifndef GSTREAMER_MASTER_PIPELINE_H
#define GSTREAMER_MASTER_PIPELINE_H

#include <stdbool.h>
#include <stdint.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <obs.h>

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

typedef void (*gst_master_state_cb)(bool active, gpointer user_data);

typedef void (*gst_master_branch_error_cb)(gst_master_branch_t *branch, const char *error_msg, gpointer user_data);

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
	GstElement *tee;
	GstClock *clock;
	gs_stagesurf_t *stagesurf;
	bool gpu_input;
	char *selected_encoder;
	char *video_codec;
	GstVideoFormat appsrc_format;
	GstVideoFormat requested_raw_format;
	GstVideoInfo raw_video_info;
	gchar *colorimetry_str;

	/* Monotonic timestamp alignment from OBS frame timestamps to hub->pipe running time */
	GMutex pts_mutex;
	volatile gint has_first_pts_atomic;
	volatile gint need_startup_keyframe;
	bool has_first_pts;
	uint64_t first_obs_pts;
	uint64_t gst_base_running_time;
	uint64_t last_pts;
	uint64_t cached_frame_duration;
	int gpu_buffer_slots;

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
	GMutex state_mutex;
};

bool gst_master_pipeline_element_available(const char *factory_name);
const char *gst_master_pipeline_select_encoder(const char *requested_encoder, const char *video_codec, bool gpu_input);

gst_master_pipeline_t *gst_master_pipeline_create(const char *custom_master_pipe, const char *encoder_type, const char *video_codec, int bitrate_kbps, int keyint_sec, uint32_t width, uint32_t height, uint32_t fps_num, uint32_t fps_den, bool gpu_input, gst_master_state_cb state_cb, gpointer user_data);
gst_master_pipeline_t *gst_master_pipeline_create_with_format(const char *custom_master_pipe, const char *encoder_type, const char *video_codec, int bitrate_kbps, int keyint_sec, uint32_t width, uint32_t height, uint32_t fps_num, uint32_t fps_den, bool gpu_input, GstVideoFormat raw_format, gst_master_state_cb state_cb, gpointer user_data);
const char *gst_master_pipeline_get_codec(gst_master_pipeline_t *hub);
GstElement *gst_master_pipeline_get_pipe(gst_master_pipeline_t *hub);
GstElement *gst_master_pipeline_get_tee(gst_master_pipeline_t *hub);
GstClock *gst_master_pipeline_get_clock(gst_master_pipeline_t *hub);
GstElement *gst_master_pipeline_ref_pipe(gst_master_pipeline_t *hub);
GstClock *gst_master_pipeline_ref_clock(gst_master_pipeline_t *hub);
gst_master_pipeline_t *gst_master_pipeline_ref(gst_master_pipeline_t *hub);
void gst_master_pipeline_unref(gst_master_pipeline_t *hub);
void gst_master_pipeline_destroy(gst_master_pipeline_t *hub);

/* Frame push methods */
void gst_master_pipeline_push_texture(gst_master_pipeline_t *hub, void *gpu_handle, uint64_t pts);
void gst_master_pipeline_push_raw_video(gst_master_pipeline_t *hub, struct video_data *frame);

/* Unified single-pipeline tee branch attachment */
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
void gst_master_pipeline_request_keyframe(gst_master_pipeline_t *hub);

#ifdef __cplusplus
}
#endif

#endif /* GSTREAMER_MASTER_PIPELINE_H */
