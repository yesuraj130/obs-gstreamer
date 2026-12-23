/*
 * obs-gstreamer: Direct GPU Texture Encoder Callback Source for Master Pipeline
 */

#include "gstreamer-encoder-callback.h"
#include <obs-module.h>

/*
 * -----------------------------------------------------------------------------
 * 1. Private Texture Encoder Implementation
 * -----------------------------------------------------------------------------
 */

struct encoder_private_data {
	obs_encoder_t *encoder;
	GMutex lock;
	GCond idle_cond;
	gint in_flight;
	bool destroying;
	gst_master_pipeline_t *pipeline;
	enum video_format obs_format;
	bool active;
};

static const char *encoder_cb_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "GStreamer Master Pipeline GPU Texture Encoder";
}

static void encoder_cb_get_video_info(void *data, struct video_scale_info *info)
{
	if (!info) return;
	struct encoder_private_data *priv = (struct encoder_private_data *)data;
	info->format = (priv && priv->obs_format != VIDEO_FORMAT_NONE) ? priv->obs_format : VIDEO_FORMAT_RGBA;
}

static void *encoder_cb_create(obs_data_t *settings, obs_encoder_t *encoder)
{
	UNUSED_PARAMETER(settings);
	struct encoder_private_data *data = bzalloc(sizeof(struct encoder_private_data));
	g_mutex_init(&data->lock);
	g_cond_init(&data->idle_cond);
	data->encoder = encoder;
	data->obs_format = VIDEO_FORMAT_RGBA;
	data->active = false;
	return data;
}

static void encoder_cb_destroy(void *p)
{
	struct encoder_private_data *data = (struct encoder_private_data *)p;
	if (!data) return;
	g_cond_clear(&data->idle_cond);
	g_mutex_clear(&data->lock);
	bfree(data);
}

static bool encoder_cb_encode_raw(void *p, struct encoder_frame *frame, struct encoder_packet *packet, bool *received_packet)
{
	UNUSED_PARAMETER(packet);
	if (received_packet) *received_packet = false;

	struct encoder_private_data *data = (struct encoder_private_data *)p;
	if (!data || !frame) return true;

	g_mutex_lock(&data->lock);
	if (!data->active || data->destroying || !data->pipeline)
	{
		g_mutex_unlock(&data->lock);
		return true;
	}
	gst_master_pipeline_t *pipe = data->pipeline;
	data->in_flight++;
	g_mutex_unlock(&data->lock);

	struct video_data vframe = {0};
	for (int i = 0; i < MAX_AV_PLANES; i++)
	{
		vframe.data[i] = frame->data[i];
		vframe.linesize[i] = frame->linesize[i];
	}
	vframe.timestamp = (uint64_t)(frame->pts > 0 ? frame->pts : 0);
	gst_master_pipeline_push_raw_video(pipe, &vframe);

	g_mutex_lock(&data->lock);
	data->in_flight--;
	if (data->in_flight == 0)
		g_cond_broadcast(&data->idle_cond);
	g_mutex_unlock(&data->lock);
	return true;
}

static struct obs_encoder_info gstreamer_encoder_cb_info = 
{
	.id           = "gstreamer-encoder-callback",
	.type         = OBS_ENCODER_VIDEO,
	.codec        = "raw",
	.get_name     = encoder_cb_get_name,
	.create       = encoder_cb_create,
	.destroy      = encoder_cb_destroy,
	.encode       = encoder_cb_encode_raw,
	.get_video_info = encoder_cb_get_video_info,
};

static struct obs_encoder_info gstreamer_encoder_cb_legacy_info = 
{
	.id           = "hjm-gstreamer-encoder-callback",
	.type         = OBS_ENCODER_VIDEO,
	.codec        = "raw",
	.get_name     = encoder_cb_get_name,
	.create       = encoder_cb_create,
	.destroy      = encoder_cb_destroy,
	.encode       = encoder_cb_encode_raw,
	.get_video_info = encoder_cb_get_video_info,
};

/*
 * -----------------------------------------------------------------------------
 * 2. Private Output Driver Implementation (Drives the Texture Encoder)
 * -----------------------------------------------------------------------------
 */

static const char *encoder_driver_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "GStreamer Texture Encoder Driver Output";
}

static void *encoder_driver_create(obs_data_t *settings, obs_output_t *output)
{
	UNUSED_PARAMETER(settings);
	return output;
}

static void encoder_driver_destroy(void *data)
{
	UNUSED_PARAMETER(data);
}

static bool encoder_driver_start(void *data)
{
	obs_output_t *output = (obs_output_t *)data;
	return obs_output_begin_data_capture(output, 0);
}

static void encoder_driver_stop(void *data, uint64_t ts)
{
	UNUSED_PARAMETER(ts);
	obs_output_t *output = (obs_output_t *)data;
	obs_output_end_data_capture(output);
}

static void encoder_driver_encoded_packet(void *data, struct encoder_packet *packet)
{
	UNUSED_PARAMETER(data);
	UNUSED_PARAMETER(packet);
}

static struct obs_output_info gstreamer_encoder_driver_output_info = 
{
	.id             = "gst_encoder_driver_output",
	.flags          = OBS_OUTPUT_VIDEO | OBS_OUTPUT_ENCODED,
	.get_name       = encoder_driver_get_name,
	.create         = encoder_driver_create,
	.destroy        = encoder_driver_destroy,
	.start          = encoder_driver_start,
	.stop           = encoder_driver_stop,
	.encoded_packet = encoder_driver_encoded_packet,
};

void gstreamer_encoder_callback_register(void)
{
	obs_register_encoder(&gstreamer_encoder_cb_info);
	obs_register_encoder(&gstreamer_encoder_cb_legacy_info);
	obs_register_output(&gstreamer_encoder_driver_output_info);
	blog(LOG_INFO, "[obs-gstreamer-encoder-callback] Registered master GPU texture encoder & driver");
}

void gstreamer_encoder_callback_unregister(void)
{
}

/*
 * -----------------------------------------------------------------------------
 * 3. Master Pipeline Encoder Callback Wrapper
 * -----------------------------------------------------------------------------
 */

struct gst_encoder_callback
{
	obs_output_t *output;
	obs_encoder_t *encoder;
	gst_master_pipeline_t *pipeline;
	gst_source_type_t source_type;
	obs_source_t *source;
	obs_view_t *view;
	video_t *custom_video;
	GMutex state_mutex;
	bool destroying;
	bool active;
};

static void pipeline_state_change(bool active, void *user_data)
{
	gst_encoder_callback_t *cb = (gst_encoder_callback_t *)user_data;
	if (!cb) return;

	g_mutex_lock(&cb->state_mutex);
	if (cb->destroying || !cb->output || !cb->encoder)
	{
		g_mutex_unlock(&cb->state_mutex);
		return;
	}

	struct encoder_private_data *priv = (struct encoder_private_data *)obs_obj_get_data(cb->encoder);
	if (priv)
	{
		g_mutex_lock(&priv->lock);
		if (!priv->destroying)
			priv->active = active;
		g_mutex_unlock(&priv->lock);
	}
	cb->active = active;

	if (active && !obs_output_active(cb->output))
	{
		obs_output_start(cb->output);
	}
	else if (!active && obs_output_active(cb->output))
	{
		obs_output_stop(cb->output);
	}
	g_mutex_unlock(&cb->state_mutex);
}

gst_encoder_callback_t *gst_encoder_callback_create(gst_source_type_t type, const char *scene_name, const char *item_name, const char *custom_master_pipe, const char *encoder_type, const char *video_codec, int bitrate_kbps, int keyint_sec, uint32_t fps_num, uint32_t fps_den)
{
	gst_encoder_callback_t *cb = bzalloc(sizeof(gst_encoder_callback_t));
	g_mutex_init(&cb->state_mutex);
	cb->source_type = type;

	struct obs_video_info ovi = {};
	if (!obs_get_video_info(&ovi))
	{
		ovi.base_width = 1920;
		ovi.base_height = 1080;
	}
	uint32_t width = ovi.base_width ? ovi.base_width : 1920;
	uint32_t height = ovi.base_height ? ovi.base_height : 1080;

	if (type == GST_SOURCE_MAIN_OUTPUT)
	{
		cb->source = obs_get_output_source(0);
	}
	else
	{
		cb->source = gst_resolve_target_source(type, scene_name, item_name);
		if (!cb->source)
		{
			blog(LOG_ERROR, "[obs-gstreamer-encoder-callback] Failed to resolve target OBS source");
			g_mutex_clear(&cb->state_mutex);
			bfree(cb);
			return NULL;
		}

		if (type == GST_SOURCE_SOURCE && cb->source)
		{
			uint32_t sw = obs_source_get_width(cb->source);
			uint32_t sh = obs_source_get_height(cb->source);
			if (sw > 0 && sh > 0)
			{
				width = sw;
				height = sh;
			}
		}
	}

	enum video_format obs_fmt = (ovi.output_format == VIDEO_FORMAT_NV12)
		? VIDEO_FORMAT_NV12
		: VIDEO_FORMAT_RGBA;
	GstVideoFormat gst_fmt = (obs_fmt == VIDEO_FORMAT_NV12)
		? GST_VIDEO_FORMAT_NV12
		: GST_VIDEO_FORMAT_RGBA;

	cb->pipeline = gst_master_pipeline_create_with_format(custom_master_pipe, encoder_type, video_codec, bitrate_kbps, keyint_sec, width, height, fps_num, fps_den, false, gst_fmt, pipeline_state_change, cb);
	if (!cb->pipeline)
	{
		if (cb->source) obs_source_release(cb->source);
		g_mutex_clear(&cb->state_mutex);
		bfree(cb);
		return NULL;
	}

	cb->encoder = obs_video_encoder_create("gstreamer-encoder-callback", "master_enc_cb", NULL, NULL);
	if (!cb->encoder)
	{
		blog(LOG_ERROR, "[obs-gstreamer-encoder-callback] Failed to create video encoder");
		gst_master_pipeline_destroy(cb->pipeline);
		if (cb->source) obs_source_release(cb->source);
		g_mutex_clear(&cb->state_mutex);
		bfree(cb);
		return NULL;
	}

	struct encoder_private_data *priv = (struct encoder_private_data *)obs_obj_get_data(cb->encoder);
	if (priv)
	{
		g_mutex_lock(&priv->lock);
		priv->pipeline = cb->pipeline;
		priv->obs_format = obs_fmt;
		priv->active = false;
		g_mutex_unlock(&priv->lock);
	}

	cb->output = obs_output_create("gst_encoder_driver_output", "master_enc_driver", NULL, NULL);
	if (!cb->output)
	{
		blog(LOG_ERROR, "[obs-gstreamer-encoder-callback] Failed to create driver output");
		obs_encoder_release(cb->encoder);
		gst_master_pipeline_destroy(cb->pipeline);
		if (cb->source) obs_source_release(cb->source);
		g_mutex_clear(&cb->state_mutex);
		bfree(cb);
		return NULL;
	}

	obs_output_set_video_encoder(cb->output, cb->encoder);

	if (type == GST_SOURCE_MAIN_OUTPUT)
	{
		obs_output_set_media(cb->output, obs_get_video(), NULL);
	}
	else if (cb->source)
	{
		cb->view = obs_view_create();
		obs_view_set_source(cb->view, 0, cb->source);
		cb->custom_video = obs_view_add(cb->view);
		if (!cb->custom_video)
		{
			blog(LOG_ERROR, "[obs-gstreamer-encoder-callback] Failed to create view video output");
			obs_view_destroy(cb->view);
			cb->view = NULL;
			obs_output_release(cb->output);
			obs_encoder_release(cb->encoder);
			gst_master_pipeline_destroy(cb->pipeline);
			if (cb->source) obs_source_release(cb->source);
			g_mutex_clear(&cb->state_mutex);
			bfree(cb);
			return NULL;
		}
		obs_output_set_media(cb->output, cb->custom_video, NULL);
	}

	return cb;
}

gst_master_pipeline_t *gst_encoder_callback_get_pipeline(gst_encoder_callback_t *cb)
{
	return cb ? cb->pipeline : NULL;
}

void gst_encoder_callback_destroy(gst_encoder_callback_t *cb)
{
	if (!cb) return;

	g_mutex_lock(&cb->state_mutex);
	cb->destroying = true;
	if (cb->output && obs_output_active(cb->output))
		obs_output_stop(cb->output);
	g_mutex_unlock(&cb->state_mutex);

	if (cb->encoder)
	{
		struct encoder_private_data *priv = (struct encoder_private_data *)obs_obj_get_data(cb->encoder);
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

	if (cb->pipeline)
	{
		gst_master_pipeline_destroy(cb->pipeline);
		cb->pipeline = NULL;
	}

	if (cb->output)
	{
		obs_output_release(cb->output);
		cb->output = NULL;
	}

	if (cb->encoder)
	{
		obs_encoder_release(cb->encoder);
		cb->encoder = NULL;
	}

	if (cb->view)
	{
		if (cb->custom_video)
		{
			obs_view_remove(cb->view);
			cb->custom_video = NULL;
		}
		obs_view_destroy(cb->view);
		cb->view = NULL;
	}

	if (cb->source)
	{
		obs_source_release(cb->source);
		cb->source = NULL;
	}

	g_mutex_clear(&cb->state_mutex);
	bfree(cb);
}
