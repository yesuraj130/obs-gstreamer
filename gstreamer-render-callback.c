/*
 * obs-gstreamer: Direct GPU Render Callback Source for Master Pipeline
 */

#include "gstreamer-render-callback.h"
#include <obs-module.h>
#include <util/platform.h>

struct gst_render_callback
{
	gst_master_pipeline_t *pipeline;
	gst_source_type_t source_type;
	obs_source_t *source;
	obs_view_t *view;

	uint32_t width;
	uint32_t height;

	gs_texrender_t *texrender;

	GMutex hook_mutex;
	GMutex hook_op_mutex;
	bool destroying;
	bool used_main_rendered;
	volatile gint hook_active;
	bool main_texture_null_logged;
	GCond idle_cond;
	gint in_flight;
	bool main_texture_logged;
	uint64_t last_frame_time;
};

static void render_callback_handler(void *param, uint32_t cx, uint32_t cy)
{
	UNUSED_PARAMETER(cx);
	UNUSED_PARAMETER(cy);
	gst_render_callback_t *cb = (gst_render_callback_t *)param;
	if (!cb) return;

	g_mutex_lock(&cb->hook_mutex);
	if (cb->destroying || !g_atomic_int_get(&cb->hook_active) || !cb->pipeline)
	{
		g_mutex_unlock(&cb->hook_mutex);
		return;
	}
	gst_master_pipeline_t *pipeline = cb->pipeline;
	gst_source_type_t source_type = cb->source_type;
	gs_texrender_t *texrender = cb->texrender;
	obs_view_t *view = cb->view;
	obs_source_t *source_ref = (source_type == GST_SOURCE_SOURCE && cb->source)
		? obs_source_get_ref(cb->source)
		: NULL;
	uint32_t width = cb->width;
	uint32_t height = cb->height;
	cb->in_flight++;
	g_mutex_unlock(&cb->hook_mutex);

	uint64_t cur_frame_time = obs_get_video_frame_time();
	if (cur_frame_time != 0 && cb->last_frame_time == cur_frame_time)
	{
		/* Secondary render pass in the exact same frame tick (e.g. Studio Mode Preview, Projector, Multiview) */
		goto done_in_flight;
	}
	cb->last_frame_time = cur_frame_time;
	uint64_t pts = cur_frame_time ? cur_frame_time : os_gettime_ns();

	if (source_type == GST_SOURCE_MAIN_OUTPUT)
	{
		gs_texture_t *tex = obs_get_main_texture();
		if (tex)
		{
			if (!cb->main_texture_logged)
			{
				blog(LOG_INFO, "[obs-gstreamer-render-callback] Main output texture available: %ux%u, format=%d",
					gs_texture_get_width(tex), gs_texture_get_height(tex),
					(int)gs_texture_get_color_format(tex));
				cb->main_texture_logged = true;
			}
			gst_master_pipeline_push_texture(pipeline, tex, pts);
		} else if (!cb->main_texture_null_logged) {
			blog(LOG_WARNING, "[obs-gstreamer-render-callback] Main output texture is not available");
			cb->main_texture_null_logged = true;
		}
		goto done_in_flight;
	}

	if (!texrender)
		goto done_in_flight;

	gs_texrender_reset(texrender);
	if (!gs_texrender_begin(texrender, width, height))
		goto done_in_flight;

	struct vec4 clear_color;
	vec4_zero(&clear_color);
	gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);
	gs_ortho(0.0f, (float)width, 0.0f, (float)height, -100.0f, 100.0f);
	gs_enable_blending(false);

	if (source_type == GST_SOURCE_SOURCE && source_ref)
	{
		uint32_t sw = obs_source_get_width(source_ref);
		uint32_t sh = obs_source_get_height(source_ref);
		if (sw > 0 && sh > 0 && (sw != width || sh != height))
		{
			gs_matrix_push();
			gs_matrix_scale3f((float)width / (float)sw, (float)height / (float)sh, 1.0f);
			obs_source_video_render(source_ref);
			gs_matrix_pop();
		}
		else
		{
			obs_source_video_render(source_ref);
		}
	}
	else if (view)
	{
		obs_view_render(view);
	}

	gs_texrender_end(texrender);

	gs_texture_t *tex = gs_texrender_get_texture(texrender);
	if (tex)
	{
		gst_master_pipeline_push_texture(pipeline, tex, pts);
	}

done_in_flight:
	if (source_ref)
		obs_source_release(source_ref);
	g_mutex_lock(&cb->hook_mutex);
	cb->in_flight--;
	if (cb->in_flight == 0)
		g_cond_broadcast(&cb->idle_cond);
	g_mutex_unlock(&cb->hook_mutex);
}

static void render_callback_main_rendered_handler(void *param)
{
	render_callback_handler(param, 0, 0);
}

static void pipeline_state_change(bool active, void *user_data)
{
	gst_render_callback_t *cb = (gst_render_callback_t *)user_data;
	if (!cb) return;

	g_mutex_lock(&cb->hook_op_mutex);
	g_mutex_lock(&cb->hook_mutex);
	if (cb->destroying)
	{
		g_mutex_unlock(&cb->hook_mutex);
		g_mutex_unlock(&cb->hook_op_mutex);
		return;
	}

	bool is_active = g_atomic_int_get(&cb->hook_active) != 0;
	gst_source_type_t source_type = cb->source_type;
	bool used_main_rendered = cb->used_main_rendered;

	if (active && !is_active)
	{
		obs_main_rendered_callback_fn add_rendered = obs_resolve_add_main_rendered_callback();
		obs_main_rendered_callback_fn remove_rendered = obs_resolve_remove_main_rendered_callback();
		bool use_rendered = (source_type == GST_SOURCE_MAIN_OUTPUT && add_rendered && remove_rendered);
		cb->used_main_rendered = use_rendered;
		g_atomic_int_set(&cb->hook_active, 1);
		g_mutex_unlock(&cb->hook_mutex);

		if (use_rendered)
		{
			add_rendered(render_callback_main_rendered_handler, cb);
			blog(LOG_INFO, "[obs-gstreamer-render-callback] Attached post-frame render callback (obs_add_main_rendered_callback)");
		}
		else
		{
			obs_add_main_render_callback(render_callback_handler, cb);
			blog(LOG_INFO, "[obs-gstreamer-render-callback] Attached in-frame render callback (obs_add_main_render_callback)");
		}
		g_mutex_unlock(&cb->hook_op_mutex);
		return;
	}
	else if (!active && is_active)
	{
		g_atomic_int_set(&cb->hook_active, 0);
		cb->used_main_rendered = false;
		g_mutex_unlock(&cb->hook_mutex);

		obs_main_rendered_callback_fn remove_rendered = obs_resolve_remove_main_rendered_callback();
		if (used_main_rendered && remove_rendered)
			remove_rendered(render_callback_main_rendered_handler, cb);
		else
			obs_remove_main_render_callback(render_callback_handler, cb);
		blog(LOG_INFO, "[obs-gstreamer-render-callback] Pipeline idle: detached render callback (0%% GPU)");
		g_mutex_unlock(&cb->hook_op_mutex);
		return;
	}
	g_mutex_unlock(&cb->hook_mutex);
	g_mutex_unlock(&cb->hook_op_mutex);
}

gst_render_callback_t *gst_render_callback_create(gst_source_type_t type, const char *scene_name, const char *item_name, const char *custom_master_pipe, const char *encoder_type, const char *video_codec, int bitrate_kbps, int keyint_sec, uint32_t fps_num, uint32_t fps_den)
{
	gst_render_callback_t *cb = bzalloc(sizeof(gst_render_callback_t));
	g_mutex_init(&cb->hook_mutex);
	g_mutex_init(&cb->hook_op_mutex);
	g_cond_init(&cb->idle_cond);
	cb->source_type = type;

	struct obs_video_info ovi = {};
	if (!obs_get_video_info(&ovi))
	{
		ovi.base_width = 1920;
		ovi.base_height = 1080;
	}
	cb->width = ovi.base_width ? ovi.base_width : 1920;
	cb->height = ovi.base_height ? ovi.base_height : 1080;

	if (type != GST_SOURCE_MAIN_OUTPUT)
	{
		cb->source = gst_resolve_target_source(type, scene_name, item_name);
		if (!cb->source)
		{
			blog(LOG_ERROR, "[obs-gstreamer-render-callback] Failed to resolve target OBS source");
			g_cond_clear(&cb->idle_cond);
			g_mutex_clear(&cb->hook_op_mutex);
			g_mutex_clear(&cb->hook_mutex);
			bfree(cb);
			return NULL;
		}

		if (type == GST_SOURCE_SOURCE)
		{
			uint32_t sw = obs_source_get_width(cb->source);
			uint32_t sh = obs_source_get_height(cb->source);
			if (sw > 0 && sh > 0)
			{
				cb->width = sw;
				cb->height = sh;
			}
		}
	}

	cb->pipeline = gst_master_pipeline_create(custom_master_pipe, encoder_type, video_codec, bitrate_kbps, keyint_sec, cb->width, cb->height, fps_num, fps_den, true, pipeline_state_change, cb);
	if (!cb->pipeline)
	{
		if (cb->source) obs_source_release(cb->source);
		g_cond_clear(&cb->idle_cond);
		g_mutex_clear(&cb->hook_op_mutex);
		g_mutex_clear(&cb->hook_mutex);
		bfree(cb);
		return NULL;
	}

	if (cb->source && type == GST_SOURCE_SCENE)
	{
		cb->view = obs_view_create();
		obs_view_set_source(cb->view, 0, cb->source);
	}

	if (type != GST_SOURCE_MAIN_OUTPUT)
	{
		enum gs_color_format tex_fmt = GS_RGBA;
		obs_enter_graphics();
		gs_texture_t *main_tex = obs_get_main_texture();
		if (main_tex)
			tex_fmt = gs_texture_get_color_format(main_tex);
		else if (gs_get_device_type() == GS_DEVICE_DIRECT3D_11)
			tex_fmt = GS_BGRA;
		cb->texrender = gs_texrender_create(tex_fmt, GS_ZS_NONE);
		obs_leave_graphics();
	}

	return cb;
}

gst_master_pipeline_t *gst_render_callback_get_pipeline(gst_render_callback_t *cb)
{
	return cb ? cb->pipeline : NULL;
}

void gst_render_callback_destroy(gst_render_callback_t *cb)
{
	if (!cb) return;

	g_mutex_lock(&cb->hook_op_mutex);
	g_mutex_lock(&cb->hook_mutex);
	cb->destroying = true;
	bool had_hook = g_atomic_int_get(&cb->hook_active) != 0;
	bool used_main_rendered = cb->used_main_rendered;
	cb->used_main_rendered = false;
	g_atomic_int_set(&cb->hook_active, 0);
	g_mutex_unlock(&cb->hook_mutex);

	if (had_hook)
	{
		obs_main_rendered_callback_fn remove_rendered = obs_resolve_remove_main_rendered_callback();
		if (used_main_rendered && remove_rendered)
			remove_rendered(render_callback_main_rendered_handler, cb);
		else
			obs_remove_main_render_callback(render_callback_handler, cb);
	}
	g_mutex_unlock(&cb->hook_op_mutex);

	g_mutex_lock(&cb->hook_mutex);
	while (cb->in_flight > 0)
		g_cond_wait(&cb->idle_cond, &cb->hook_mutex);
	gst_master_pipeline_t *pipeline = cb->pipeline;
	cb->pipeline = NULL;
	gs_texrender_t *texrender = cb->texrender;
	cb->texrender = NULL;
	obs_view_t *view = cb->view;
	cb->view = NULL;
	obs_source_t *source = cb->source;
	cb->source = NULL;
	g_mutex_unlock(&cb->hook_mutex);

	if (pipeline)
	{
		gst_master_pipeline_destroy(pipeline);
	}

	if (texrender)
	{
		obs_enter_graphics();
		gs_texrender_destroy(texrender);
		obs_leave_graphics();
	}

	if (view)
	{
		obs_view_destroy(view);
	}

	if (source)
	{
		obs_source_release(source);
	}
	g_cond_clear(&cb->idle_cond);
	g_mutex_clear(&cb->hook_op_mutex);
	g_mutex_clear(&cb->hook_mutex);
	bfree(cb);
}
