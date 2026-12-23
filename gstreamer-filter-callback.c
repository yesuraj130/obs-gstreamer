/*
 * obs-gstreamer: Private Filter Callback Source for Master Pipeline (Invisible in UI)
 */

#include "gstreamer-filter-callback.h"
#include <obs-module.h>
#include <util/platform.h>
#include <inttypes.h>

struct gst_filter_callback
{
	obs_source_t *filter;
	obs_source_t *target;
	gst_master_pipeline_t *pipeline;
	GMutex hook_mutex;
	GMutex hook_op_mutex;
	GCond idle_cond;
	gint in_flight;
	bool destroying;
	bool used_main_rendered;
	volatile gint hook_active;
	bool filter_attached;
};

static GMutex g_active_filters_mutex;
static GHashTable *g_active_filters = NULL;

static void register_active_filter(obs_source_t *filter)
{
	if (!filter) return;
	g_mutex_lock(&g_active_filters_mutex);
	if (!g_active_filters)
		g_active_filters = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_hash_table_add(g_active_filters, filter);
	g_mutex_unlock(&g_active_filters_mutex);
}

static void unregister_active_filter(obs_source_t *filter)
{
	if (!filter) return;
	g_mutex_lock(&g_active_filters_mutex);
	if (g_active_filters)
		g_hash_table_remove(g_active_filters, filter);
	g_mutex_unlock(&g_active_filters_mutex);
}

static bool is_active_filter(obs_source_t *filter)
{
	if (!filter) return false;
	g_mutex_lock(&g_active_filters_mutex);
	bool live = g_active_filters && g_hash_table_contains(g_active_filters, filter);
	g_mutex_unlock(&g_active_filters_mutex);
	return live;
}

struct stale_filter_purge_ctx
{
	obs_source_t *keep_filter;
	GPtrArray *stale;
};

static void collect_stale_filter_cb(obs_source_t *parent, obs_source_t *filter, void *param)
{
	UNUSED_PARAMETER(parent);
	struct stale_filter_purge_ctx *ctx = (struct stale_filter_purge_ctx *)param;
	if (!ctx || !filter || filter == ctx->keep_filter)
		return;
	if (g_strcmp0(obs_source_get_id(filter), "gst_private_filter_callback") != 0)
		return;
	if (is_active_filter(filter))
		return;
	obs_source_t *ref = obs_source_get_ref(filter);
	if (ref)
		g_ptr_array_add(ctx->stale, ref);
}

static void purge_stale_filter_taps(obs_source_t *target, obs_source_t *keep_filter)
{
	if (!target) return;
	struct stale_filter_purge_ctx ctx;
	ctx.keep_filter = keep_filter;
	ctx.stale = g_ptr_array_new();

	obs_source_enum_filters(target, collect_stale_filter_cb, &ctx);

	if (ctx.stale->len > 0)
	{
		for (guint i = 0; i < ctx.stale->len; i++)
		{
			obs_source_t *stale = (obs_source_t *)g_ptr_array_index(ctx.stale, i);
			obs_source_filter_remove(target, stale);
			obs_source_release(stale);
		}
		blog(LOG_INFO, "[obs-gstreamer-filter-callback] Purged %u stale 'Master Pipeline Filter Tap' filter(s) from '%s'",
			ctx.stale->len, obs_source_get_name_safe(target, "unnamed"));
	}

	g_ptr_array_unref(ctx.stale);
}

struct filter_private_data
{
	obs_source_t *source;
	GMutex lock;
	GCond idle_cond;
	gint in_flight;
	bool destroying;
	gst_master_pipeline_t *pipeline;
	gs_texrender_t *texrender;
	gs_texrender_t *scratch_texrender;
	uint32_t width;
	uint32_t height;
	enum gs_color_format format;
	bool active;
	bool rendering;
	volatile gint offscreen_capture;
	uint64_t last_frame_time;
	uint64_t render_count;
};

static enum gs_color_format get_device_native_color_format(void)
{
	enum gs_color_format tex_fmt = GS_RGBA;
	gs_texture_t *main_tex = obs_get_main_texture();
	if (main_tex)
		tex_fmt = gs_texture_get_color_format(main_tex);
	else if (gs_get_device_type() == GS_DEVICE_DIRECT3D_11)
		tex_fmt = GS_BGRA;
	return tex_fmt;
}

static const char *filter_cb_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "Master Pipeline Filter Tap";
}

static void *filter_cb_create(obs_data_t *settings, obs_source_t *source)
{
	UNUSED_PARAMETER(settings);
	struct filter_private_data *data = bzalloc(sizeof(struct filter_private_data));
	g_mutex_init(&data->lock);
	g_cond_init(&data->idle_cond);
	data->source = source;
	data->active = false;
	data->rendering = false;
	data->last_frame_time = 0;
	data->format = GS_UNKNOWN;
	return data;
}

static void filter_cb_destroy(void *p)
{
	struct filter_private_data *data = (struct filter_private_data *)p;
	if (data)
	{
		obs_enter_graphics();
		if (data->texrender)
		{
			gs_texrender_destroy(data->texrender);
			data->texrender = NULL;
		}
		if (data->scratch_texrender)
		{
			gs_texrender_destroy(data->scratch_texrender);
			data->scratch_texrender = NULL;
		}
		obs_leave_graphics();
		g_cond_clear(&data->idle_cond);
		g_mutex_clear(&data->lock);
		bfree(data);
	}
}

static void filter_cb_video_render(void *p, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct filter_private_data *data = (struct filter_private_data *)p;
	if (!data)
	{
		obs_source_skip_video_filter(NULL);
		return;
	}

	g_mutex_lock(&data->lock);
	bool can_run = data->active && !data->destroying && data->pipeline != NULL;
	gst_master_pipeline_t *pipeline = can_run ? data->pipeline : NULL;
	if (can_run)
		data->in_flight++;
	g_mutex_unlock(&data->lock);

	if (!can_run)
	{
		obs_source_skip_video_filter(data->source);
		return;
	}

	if (data->rendering)
	{
		obs_source_skip_video_filter(data->source);
		goto done_in_flight;
	}

	obs_source_t *target = obs_filter_get_target(data->source);
	if (!target || data->width == 0 || data->height == 0)
	{
		obs_source_skip_video_filter(data->source);
		goto done_in_flight;
	}

	uint64_t cur_frame_time = obs_get_video_frame_time();
	if (cur_frame_time != 0 && data->last_frame_time == cur_frame_time)
	{
		// Second render in the exact same frame tick (e.g. Studio Mode Preview, Projector, Multiview).
		// Tell OBS to skip our filter so it draws the source directly on this secondary display,
		// without pushing any duplicate frames to GStreamer!
		obs_source_skip_video_filter(data->source);
		goto done_in_flight;
	}

	data->last_frame_time = cur_frame_time;

	if (!data->texrender)
	{
		enum gs_color_format tex_fmt = (data->format != GS_UNKNOWN) ? data->format : get_device_native_color_format();
		data->texrender = gs_texrender_create(tex_fmt, GS_ZS_NONE);
		data->format = tex_fmt;
		if (!data->texrender)
		{
			obs_source_skip_video_filter(data->source);
			goto done_in_flight;
		}
	}

	gs_texrender_reset(data->texrender);
	if (!gs_texrender_begin(data->texrender, data->width, data->height))
	{
		obs_source_skip_video_filter(data->source);
		goto done_in_flight;
	}

	struct vec4 clear_color;
	vec4_zero(&clear_color);
	gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);
	gs_ortho(0.0f, (float)data->width, 0.0f, (float)data->height, -100.0f, 100.0f);

	uint32_t target_w = obs_source_get_width(target);
	uint32_t target_h = obs_source_get_height(target);

	data->rendering = true;
	if (target_w > 0 && target_h > 0 && (target_w != data->width || target_h != data->height))
	{
		gs_matrix_push();
		gs_matrix_scale3f((float)data->width / (float)target_w, (float)data->height / (float)target_h, 1.0f);
		obs_source_video_render(target);
		gs_matrix_pop();
	}
	else
	{
		obs_source_video_render(target);
	}
	data->rendering = false;
	gs_texrender_end(data->texrender);

	gs_texture_t *texture = gs_texrender_get_texture(data->texrender);
	if (!texture)
	{
		obs_source_skip_video_filter(data->source);
		goto done_in_flight;
	}

	uint64_t frame_number = ++data->render_count;
	if (frame_number == 1 || frame_number % 300 == 0)
	{
		blog(LOG_INFO, "[obs-gstreamer-filter-callback] Captured zero-copy filter texture #%" PRIu64 " (%ux%u, format=%d)",
			frame_number, gs_texture_get_width(texture), gs_texture_get_height(texture),
			(int)gs_texture_get_color_format(texture));
	}

	gst_master_pipeline_push_texture(pipeline, texture, cur_frame_time ? cur_frame_time : os_gettime_ns());

	if (g_atomic_int_get(&data->offscreen_capture))
		goto done_in_flight;

	gs_effect_t *filter_effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *image_param = filter_effect ? gs_effect_get_param_by_name(filter_effect, "image") : NULL;
	if (!image_param)
	{
		blog(LOG_ERROR, "[obs-gstreamer-filter-callback] OBS default effect has no image parameter");
		obs_source_skip_video_filter(data->source);
		goto done_in_flight;
	}

	uint32_t draw_w = target_w;
	uint32_t draw_h = target_h;
	if (draw_w == 0 || draw_h == 0)
	{
		draw_w = data->width;
		draw_h = data->height;
	}

	gs_effect_set_texture(image_param, texture);
	while (gs_effect_loop(filter_effect, "Draw"))
		gs_draw_sprite(texture, 0, draw_w, draw_h);

done_in_flight:
	g_mutex_lock(&data->lock);
	data->in_flight--;
	if (data->in_flight == 0)
		g_cond_broadcast(&data->idle_cond);
	g_mutex_unlock(&data->lock);
}

static void filter_cb_post_rendered_handler(void *param)
{
	gst_filter_callback_t *cb = (gst_filter_callback_t *)param;
	if (!cb) return;

	g_mutex_lock(&cb->hook_mutex);
	if (cb->destroying || !g_atomic_int_get(&cb->hook_active) || !cb->filter || !cb->target)
	{
		g_mutex_unlock(&cb->hook_mutex);
		return;
	}
	obs_source_t *filter_ref = obs_source_get_ref(cb->filter);
	obs_source_t *target_ref = obs_source_get_ref(cb->target);
	if (!filter_ref || !target_ref)
	{
		g_mutex_unlock(&cb->hook_mutex);
		if (filter_ref) obs_source_release(filter_ref);
		if (target_ref) obs_source_release(target_ref);
		return;
	}
	cb->in_flight++;
	g_mutex_unlock(&cb->hook_mutex);

	struct filter_private_data *data = (struct filter_private_data *)obs_obj_get_data(filter_ref);
	if (!data)
	{
		goto done_cb_in_flight;
	}

	g_mutex_lock(&data->lock);
	bool is_active = data->active && !data->destroying && data->pipeline != NULL;
	if (is_active)
		data->in_flight++;
	g_mutex_unlock(&data->lock);
	if (!is_active)
	{
		goto done_cb_in_flight;
	}

	uint64_t cur_frame_time = obs_get_video_frame_time();

	// Case 1: Target was already rendered during this frame tick by Program, Studio Mode Preview, or a Projector
	if (cur_frame_time != 0 && data->last_frame_time == cur_frame_time)
	{
		goto done_in_flight;
	}

	// Case 2: Target is non-active (not rendered anywhere this tick). Render manually offscreen.
	if (data->width == 0 || data->height == 0)
		goto done_in_flight;

	if (!data->scratch_texrender)
	{
		enum gs_color_format tex_fmt = (data->format != GS_UNKNOWN) ? data->format : get_device_native_color_format();
		data->scratch_texrender = gs_texrender_create(tex_fmt, GS_ZS_NONE);
		if (!data->scratch_texrender)
			goto done_in_flight;
	}

	gs_texrender_reset(data->scratch_texrender);
	if (gs_texrender_begin(data->scratch_texrender, data->width, data->height))
	{
		gs_ortho(0.0f, (float)data->width, 0.0f, (float)data->height, -100.0f, 100.0f);

		// Calling obs_source_video_render on target automatically triggers its filter callback;
		// mark offscreen_capture so filter_cb_video_render skips the unused scratch sprite draw.
		g_atomic_int_set(&data->offscreen_capture, 1);
		obs_source_video_render(target_ref);
		g_atomic_int_set(&data->offscreen_capture, 0);

		gs_texrender_end(data->scratch_texrender);
	}

done_in_flight:
	g_mutex_lock(&data->lock);
	data->in_flight--;
	if (data->in_flight == 0)
		g_cond_broadcast(&data->idle_cond);
	g_mutex_unlock(&data->lock);

done_cb_in_flight:
	obs_source_release(target_ref);
	obs_source_release(filter_ref);

	g_mutex_lock(&cb->hook_mutex);
	cb->in_flight--;
	if (cb->in_flight == 0)
		g_cond_broadcast(&cb->idle_cond);
	g_mutex_unlock(&cb->hook_mutex);
}

static void filter_cb_render_handler(void *param, uint32_t cx, uint32_t cy)
{
	UNUSED_PARAMETER(cx);
	UNUSED_PARAMETER(cy);
	filter_cb_post_rendered_handler(param);
}

static struct obs_source_info gst_filter_callback_info =
{
	.id           = "gst_private_filter_callback",
	.type         = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW,
	.get_name     = filter_cb_get_name,
	.create       = filter_cb_create,
	.destroy      = filter_cb_destroy,
	.video_render = filter_cb_video_render,
};

void gstreamer_filter_callback_register(void)
{
	obs_register_source(&gst_filter_callback_info);
	blog(LOG_INFO, "[obs-gstreamer-filter-callback] Registered private filter callback");
}

void gstreamer_filter_callback_unregister(void)
{
	g_mutex_lock(&g_active_filters_mutex);
	if (g_active_filters && g_hash_table_size(g_active_filters) == 0)
	{
		g_hash_table_destroy(g_active_filters);
		g_active_filters = NULL;
	}
	g_mutex_unlock(&g_active_filters_mutex);
}

static void pipeline_state_change(bool active, void *user_data)
{
	gst_filter_callback_t *cb = (gst_filter_callback_t *)user_data;
	if (!cb) return;

	g_mutex_lock(&cb->hook_op_mutex);
	g_mutex_lock(&cb->hook_mutex);
	if (cb->destroying || !cb->filter || !cb->target)
	{
		g_mutex_unlock(&cb->hook_mutex);
		g_mutex_unlock(&cb->hook_op_mutex);
		return;
	}

	obs_source_t *filter_ref = obs_source_get_ref(cb->filter);
	obs_source_t *target_ref = obs_source_get_ref(cb->target);
	if (!filter_ref || !target_ref)
	{
		g_mutex_unlock(&cb->hook_mutex);
		g_mutex_unlock(&cb->hook_op_mutex);
		if (filter_ref) obs_source_release(filter_ref);
		if (target_ref) obs_source_release(target_ref);
		return;
	}

	bool attached = cb->filter_attached;
	bool hook_active = g_atomic_int_get(&cb->hook_active) != 0;
	bool used_main_rendered = cb->used_main_rendered;
	g_mutex_unlock(&cb->hook_mutex);

	struct filter_private_data *priv = (struct filter_private_data *)obs_obj_get_data(filter_ref);
	if (priv)
	{
		g_mutex_lock(&priv->lock);
		if (!priv->destroying)
			priv->active = active;
		g_mutex_unlock(&priv->lock);
	}

	obs_main_rendered_callback_fn add_rendered = obs_resolve_add_main_rendered_callback();
	obs_main_rendered_callback_fn remove_rendered = obs_resolve_remove_main_rendered_callback();

	if (active && !attached)
	{
		purge_stale_filter_taps(target_ref, filter_ref);
		obs_source_filter_add(target_ref, filter_ref);
		obs_source_inc_active(target_ref);
		g_mutex_lock(&cb->hook_mutex);
		cb->filter_attached = true;
		bool use_rendered = (add_rendered && remove_rendered);
		if (!hook_active)
		{
			cb->used_main_rendered = use_rendered;
			g_atomic_int_set(&cb->hook_active, 1);
		}
		g_mutex_unlock(&cb->hook_mutex);

		blog(LOG_INFO, "[obs-gstreamer-filter-callback] Client connected: Attached private filter tap to '%s'",
			obs_source_get_name_safe(target_ref, "unnamed"));

		if (!hook_active)
		{
			if (use_rendered)
			{
				add_rendered(filter_cb_post_rendered_handler, cb);
				blog(LOG_INFO, "[obs-gstreamer-filter-callback] Attached post-frame dual rendering hook (obs_add_main_rendered_callback)");
			}
			else
			{
				obs_add_main_render_callback(filter_cb_render_handler, cb);
				blog(LOG_INFO, "[obs-gstreamer-filter-callback] Attached in-frame dual rendering hook (obs_add_main_render_callback)");
			}
		}
	}
	else if (!active && attached)
	{
		if (hook_active)
		{
			g_mutex_lock(&cb->hook_mutex);
			g_atomic_int_set(&cb->hook_active, 0);
			cb->used_main_rendered = false;
			g_mutex_unlock(&cb->hook_mutex);

			if (used_main_rendered && remove_rendered)
				remove_rendered(filter_cb_post_rendered_handler, cb);
			else
				obs_remove_main_render_callback(filter_cb_render_handler, cb);
			blog(LOG_INFO, "[obs-gstreamer-filter-callback] Detached dual rendering hook (pipeline idle)");
		}

		obs_source_filter_remove(target_ref, filter_ref);
		obs_source_dec_active(target_ref);
		g_mutex_lock(&cb->hook_mutex);
		cb->filter_attached = false;
		g_mutex_unlock(&cb->hook_mutex);
		blog(LOG_INFO, "[obs-gstreamer-filter-callback] All clients disconnected: Removed private filter tap from '%s'",
			obs_source_get_name_safe(target_ref, "unnamed"));
	}

	obs_source_release(target_ref);
	obs_source_release(filter_ref);
	g_mutex_unlock(&cb->hook_op_mutex);
}

gst_filter_callback_t *gst_filter_callback_create(gst_source_type_t type, const char *scene_name, const char *item_name, const char *custom_master_pipe, const char *encoder_type, const char *video_codec, int bitrate_kbps, int keyint_sec, uint32_t fps_num, uint32_t fps_den)
{
	gst_filter_callback_t *cb = bzalloc(sizeof(gst_filter_callback_t));
	g_mutex_init(&cb->hook_mutex);
	g_mutex_init(&cb->hook_op_mutex);
	g_cond_init(&cb->idle_cond);

	obs_source_t *target = gst_resolve_target_source(type, scene_name, item_name);
	if (!target)
	{
		blog(LOG_ERROR, "[obs-gstreamer-filter-callback] Failed to resolve target OBS source");
		g_cond_clear(&cb->idle_cond);
		g_mutex_clear(&cb->hook_op_mutex);
		g_mutex_clear(&cb->hook_mutex);
		bfree(cb);
		return NULL;
	}

	purge_stale_filter_taps(target, NULL);

	struct obs_video_info ovi = {};
	if (!obs_get_video_info(&ovi))
	{
		ovi.base_width = 1920;
		ovi.base_height = 1080;
	}
	uint32_t width = ovi.base_width ? ovi.base_width : 1920;
	uint32_t height = ovi.base_height ? ovi.base_height : 1080;

	if (type == GST_SOURCE_SOURCE)
	{
		uint32_t sw = obs_source_get_width(target);
		uint32_t sh = obs_source_get_height(target);
		if (sw > 0 && sh > 0)
		{
			width = sw;
			height = sh;
		}
	}

	cb->pipeline = gst_master_pipeline_create(custom_master_pipe, encoder_type, video_codec, bitrate_kbps, keyint_sec, width, height, fps_num, fps_den, true, pipeline_state_change, cb);
	if (!cb->pipeline)
	{
		obs_source_release(target);
		g_cond_clear(&cb->idle_cond);
		g_mutex_clear(&cb->hook_op_mutex);
		g_mutex_clear(&cb->hook_mutex);
		bfree(cb);
		return NULL;
	}

	obs_source_t *filter = obs_source_create_private("gst_private_filter_callback", "Master Pipeline Filter Tap", NULL);
	if (!filter)
	{
		obs_source_release(target);
		gst_master_pipeline_destroy(cb->pipeline);
		g_cond_clear(&cb->idle_cond);
		g_mutex_clear(&cb->hook_op_mutex);
		g_mutex_clear(&cb->hook_mutex);
		bfree(cb);
		return NULL;
	}

	struct filter_private_data *priv = (struct filter_private_data *)obs_obj_get_data(filter);
	if (priv)
	{
		g_mutex_lock(&priv->lock);
		priv->pipeline = cb->pipeline;
		priv->active = false;
		g_mutex_unlock(&priv->lock);
		priv->rendering = false;
		priv->last_frame_time = 0;
		priv->width = width;
		priv->height = height;

		obs_enter_graphics();
		enum gs_color_format tex_fmt = get_device_native_color_format();
		priv->format = tex_fmt;
		priv->texrender = gs_texrender_create(tex_fmt, GS_ZS_NONE);
		priv->scratch_texrender = gs_texrender_create(tex_fmt, GS_ZS_NONE);
		obs_leave_graphics();
	}

	cb->filter = filter;
	cb->target = target;
	register_active_filter(filter);
	g_atomic_int_set(&cb->hook_active, 0);
	cb->filter_attached = false;

	blog(LOG_INFO, "[obs-gstreamer-filter-callback] Initialized filter tap for target '%s' (%ux%u, format=%d, waiting for client connection)",
		obs_source_get_name_safe(target, "unnamed"), width, height, (int)(priv ? priv->format : GS_UNKNOWN));

	return cb;
}

gst_master_pipeline_t *gst_filter_callback_get_pipeline(gst_filter_callback_t *cb)
{
	return cb ? cb->pipeline : NULL;
}

void gst_filter_callback_destroy(gst_filter_callback_t *cb)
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
			remove_rendered(filter_cb_post_rendered_handler, cb);
		else
			obs_remove_main_render_callback(filter_cb_render_handler, cb);
		blog(LOG_INFO, "[obs-gstreamer-filter-callback] Detached dual rendering hook on destroy");
	}

	g_mutex_lock(&cb->hook_mutex);
	while (cb->in_flight > 0)
		g_cond_wait(&cb->idle_cond, &cb->hook_mutex);

	bool was_attached = cb->filter_attached;
	cb->filter_attached = false;
	obs_source_t *filter = cb->filter;
	cb->filter = NULL;
	obs_source_t *target = cb->target;
	cb->target = NULL;
	gst_master_pipeline_t *pipeline = cb->pipeline;
	cb->pipeline = NULL;
	g_mutex_unlock(&cb->hook_mutex);

	if (was_attached && target && filter)
	{
		obs_source_filter_remove(target, filter);
		obs_source_dec_active(target);
		blog(LOG_INFO, "[obs-gstreamer-filter-callback] Released active capture target '%s' and removed filter",
			obs_source_get_name_safe(target, "unnamed"));
	}
	g_mutex_unlock(&cb->hook_op_mutex);

	if (filter)
	{
		struct filter_private_data *priv = (struct filter_private_data *)obs_obj_get_data(filter);
		if (priv)
		{
			g_mutex_lock(&priv->lock);
			priv->destroying = true;
			priv->active = false;
			priv->pipeline = NULL;
			while (priv->in_flight > 0)
				g_cond_wait(&priv->idle_cond, &priv->lock);
			g_mutex_unlock(&priv->lock);
		}
	}

	if (pipeline)
	{
		gst_master_pipeline_destroy(pipeline);
	}

	if (filter)
	{
		unregister_active_filter(filter);
		obs_source_release(filter);
	}
	if (target) obs_source_release(target);
	g_cond_clear(&cb->idle_cond);
	g_mutex_clear(&cb->hook_op_mutex);
	g_mutex_clear(&cb->hook_mutex);
	bfree(cb);
}
