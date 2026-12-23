/*
 * obs-gstreamer. OBS Studio plugin.
 * Copyright (C) 2018-2021 Florian Zwoch <fzwoch@gmail.com>
 *
 * Streamlined Zero-Thread Architecture with Full User Pipeline Support.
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

#include <obs-module.h>
#include <util/platform.h>
#include <string.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <gst/audio/audio.h>
#include <gst/app/app.h>
#include "gstreamer-helper.h"

struct gstreamer_source_data
{
	obs_source_t *gstreamer_source;
	GstElement *pipe;
	gint obs_media_state;
	gint stopping;
	bool use_timestamps_video; //cached settings flags (since accessed in hot path)
	bool use_timestamps_audio;
	bool clear_on_end;

	GMutex state_mutex;
	GMutex pipe_mutex;
	GMutex retry_mutex;
	GCond retry_cond;
	GThread *retry_thread;
	bool retry_enabled;
	bool retry_allow;
	bool retry_pending;
	bool retry_cancel;
	guint retry_timeout_ms;
	uint64_t retry_gen;
	char *last_settings_sig;
	
	GstCaps *last_video_caps; // Cached Video Format State (Calculated ONLY on caps change)
	GstVideoInfo v_info;
	size_t video_offset[3];
	struct obs_source_frame cached_frame; // Pre-filled video frame template
	
	GstCaps *last_audio_caps; // Cached Audio Format State (Calculated ONLY on caps change)
	uint32_t audio_bpf;
	struct obs_source_audio cached_audio; // Pre-filled audio packet template
};

static inline GstElement *ref_pipeline(struct gstreamer_source_data *data)
{
	if (!data) return NULL;
	g_mutex_lock(&data->pipe_mutex);
	GstElement *pipe = (data->pipe && !g_atomic_int_get(&data->stopping)) ? gst_object_ref(data->pipe) : NULL;
	g_mutex_unlock(&data->pipe_mutex);
	return pipe;
}

static inline bool source_has_pipeline(struct gstreamer_source_data *data)
{
	if (!data) return false;
	g_mutex_lock(&data->pipe_mutex);
	bool present = (data->pipe != NULL);
	g_mutex_unlock(&data->pipe_mutex);
	return present;
}

static char *build_settings_signature(obs_data_t *settings)
{
	if (!settings) return NULL;
	const char *pipeline = obs_data_get_string(settings, "pipeline");
	bool override_internal = obs_data_get_bool(settings, "override_internal_pipeline");
	const char *internal = obs_data_get_string(settings, "internal_pipeline");
	bool ts_v = obs_data_get_bool(settings, "use_timestamps_video");
	bool ts_a = obs_data_get_bool(settings, "use_timestamps_audio");
	bool sync_v = obs_data_get_bool(settings, "sync_appsink_video");
	bool sync_a = obs_data_get_bool(settings, "sync_appsink_audio");
	bool clear_end = obs_data_get_bool(settings, "clear_on_end");
	bool retry = obs_data_get_bool(settings, "retry");
	const char *retry_to = obs_data_get_string(settings, "retry_timeout");
	long long latency = obs_data_get_int(settings, "latency");

	return g_strdup_printf("%s\x1f%d\x1f%s\x1f%d%d%d%d%d%d\x1f%s\x1f%lld",
		pipeline ? pipeline : "",
		override_internal ? 1 : 0,
		internal ? internal : "",
		ts_v ? 1 : 0,
		ts_a ? 1 : 0,
		sync_v ? 1 : 0,
		sync_a ? 1 : 0,
		clear_end ? 1 : 0,
		retry ? 1 : 0,
		retry_to ? retry_to : "",
		latency);
}

#define DEFAULT_RETRY_TIMEOUT_MS 2000
#define MIN_RETRY_TIMEOUT_MS 100
#define MAX_RETRY_TIMEOUT_MS 600000

static void stop_locked(struct gstreamer_source_data *data);
static bool start_locked(struct gstreamer_source_data *data, obs_data_t *settings, bool from_retry);

static guint parse_retry_timeout_ms(const char *str)
{
	if (!str) return DEFAULT_RETRY_TIMEOUT_MS;
	while (*str == ' ' || *str == '\t' || *str == '\r' || *str == '\n')
		str++;
	if (!*str) return DEFAULT_RETRY_TIMEOUT_MS;

	char *end = NULL;
	gint64 val = g_ascii_strtoll(str, &end, 10);
	if (end == str) return DEFAULT_RETRY_TIMEOUT_MS;
	while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')
		end++;
	if (*end != '\0') return DEFAULT_RETRY_TIMEOUT_MS;
	if (val < MIN_RETRY_TIMEOUT_MS) return MIN_RETRY_TIMEOUT_MS;
	if (val > MAX_RETRY_TIMEOUT_MS) return MAX_RETRY_TIMEOUT_MS;
	return (guint)val;
}

static inline const char *get_gstreamer_source_name(obs_source_t *source)
{
	return obs_source_get_name_safe(source, "gstreamer-source");
}

static gpointer retry_thread_func(gpointer user_data)
{
	struct gstreamer_source_data *data = (struct gstreamer_source_data *)user_data;

	g_mutex_lock(&data->retry_mutex);
	while (!data->retry_cancel)
	{
		while (!data->retry_pending && !data->retry_cancel)
			g_cond_wait(&data->retry_cond, &data->retry_mutex);
		if (data->retry_cancel) break;

		guint timeout_ms = data->retry_timeout_ms ? data->retry_timeout_ms : DEFAULT_RETRY_TIMEOUT_MS;
		gint64 end_time = g_get_monotonic_time() + ((gint64)timeout_ms * G_TIME_SPAN_MILLISECOND);
		while (!data->retry_cancel && g_get_monotonic_time() < end_time)
			g_cond_wait_until(&data->retry_cond, &data->retry_mutex, end_time);
		if (data->retry_cancel) break;

		data->retry_pending = false;
		uint64_t my_gen = data->retry_gen;
		g_mutex_unlock(&data->retry_mutex);

		g_mutex_lock(&data->state_mutex);
		g_mutex_lock(&data->retry_mutex);
		bool aborted = (data->retry_cancel || !data->retry_allow || data->retry_gen != my_gen);
		g_mutex_unlock(&data->retry_mutex);

		if (aborted)
		{
			g_mutex_unlock(&data->state_mutex);
			g_mutex_lock(&data->retry_mutex);
			break;
		}

		obs_data_t *settings = obs_source_get_settings(data->gstreamer_source);
		if (settings)
		{
			blog(LOG_INFO, "[obs-gstreamer-source] %s: Retrying pipeline",
					get_gstreamer_source_name(data->gstreamer_source));
			bool need_retry = !start_locked(data, settings, true);
			obs_data_release(settings);

			if (need_retry)
			{
				g_mutex_lock(&data->retry_mutex);
				if (data->retry_allow && !data->retry_cancel && data->retry_gen == my_gen)
					data->retry_pending = true;
				g_mutex_unlock(&data->retry_mutex);
			}
		}
		g_mutex_unlock(&data->state_mutex);

		g_mutex_lock(&data->retry_mutex);
	}
	g_mutex_unlock(&data->retry_mutex);
	return NULL;
}

static void schedule_retry(struct gstreamer_source_data *data)
{
	if (!data) return;

	bool scheduled = false;
	guint timeout_ms = DEFAULT_RETRY_TIMEOUT_MS;

	g_mutex_lock(&data->retry_mutex);
	if (data->retry_allow && !data->retry_cancel && !data->retry_pending)
	{
		data->retry_pending = true;
		timeout_ms = data->retry_timeout_ms ? data->retry_timeout_ms : DEFAULT_RETRY_TIMEOUT_MS;
		if (!data->retry_thread)
		{
			GError *thread_err = NULL;
			data->retry_thread = g_thread_try_new("gst-src-retry", retry_thread_func, data, &thread_err);
			if (!data->retry_thread)
			{
				data->retry_pending = false;
				blog(LOG_ERROR, "[obs-gstreamer-source] %s: Failed to create retry thread: %s",
						get_gstreamer_source_name(data->gstreamer_source),
						(thread_err && thread_err->message) ? thread_err->message : "unknown");
				if (thread_err) g_error_free(thread_err);
			}
			else
			{
				scheduled = true;
			}
		}
		else
		{
			g_cond_broadcast(&data->retry_cond);
			scheduled = true;
		}
	}
	g_mutex_unlock(&data->retry_mutex);

	if (scheduled)
	{
		blog(LOG_INFO, "[obs-gstreamer-source] %s: Scheduling retry in %u ms",
				get_gstreamer_source_name(data->gstreamer_source), timeout_ms);
	}
}

static void cancel_retry(struct gstreamer_source_data *data)
{
	if (!data) return;

	g_mutex_lock(&data->retry_mutex);
	data->retry_allow = false;
	data->retry_pending = false;
	data->retry_cancel = true;
	data->retry_gen++;
	g_cond_broadcast(&data->retry_cond);
	GThread *t = data->retry_thread;
	if (t && t != g_thread_self())
		data->retry_thread = NULL;
	else
		t = NULL;
	g_mutex_unlock(&data->retry_mutex);

	if (t) g_thread_join(t);
}

/* --------------------------------------------------------------------------
 * GStreamer Synchronous Bus Handler (Zero Additional Threading)
 * Handles bus messages immediately on the posting thread.
 * -------------------------------------------------------------------------- */
static GstBusSyncReply bus_sync_handler(GstBus *bus, GstMessage *message, gpointer user_data)
{
	UNUSED_PARAMETER(bus);
	struct gstreamer_source_data *data = (struct gstreamer_source_data *)user_data;
	if (!data || !data->gstreamer_source || g_atomic_int_get(&data->stopping)) return GST_BUS_DROP;

	const char *src_name = GST_MESSAGE_SRC_NAME(message);
	if (!src_name) src_name = "pipeline";

	switch (GST_MESSAGE_TYPE(message))
	{
		case GST_MESSAGE_ERROR:
		{
			GError *err = NULL;
			gchar *debug = NULL;
			gst_message_parse_error(message, &err, &debug);

			blog(LOG_ERROR, "[obs-gstreamer-source] %s [%s] ERROR: %s (debug: %s)",
					get_gstreamer_source_name(data->gstreamer_source), src_name,
					err ? err->message : "unknown",
					debug ? debug : "none");

			if (err) g_error_free(err);
			if (debug) g_free(debug);

			g_atomic_int_set(&data->obs_media_state, OBS_MEDIA_STATE_ERROR);

			if (data->clear_on_end && !g_atomic_int_get(&data->stopping))
				obs_source_output_video(data->gstreamer_source, NULL);

			if (!g_atomic_int_get(&data->stopping))
				schedule_retry(data);

			return GST_BUS_DROP;
		}

		case GST_MESSAGE_WARNING:
		{
			GError *err = NULL;
			gchar *debug = NULL;
			gst_message_parse_warning(message, &err, &debug);

			blog(LOG_WARNING, "[obs-gstreamer-source] %s [%s] WARNING: %s (debug: %s)",
					get_gstreamer_source_name(data->gstreamer_source), src_name,
					err ? err->message : "unknown",
					debug ? debug : "none");

			if (err) g_error_free(err);
			if (debug) g_free(debug);

			return GST_BUS_DROP;
		}

		case GST_MESSAGE_EOS:
		{
			g_atomic_int_set(&data->obs_media_state, OBS_MEDIA_STATE_ENDED);
			blog(LOG_INFO, "[obs-gstreamer-source] %s [%s]: EOS (End of Stream) reached", get_gstreamer_source_name(data->gstreamer_source), src_name);

			if (data->clear_on_end && !g_atomic_int_get(&data->stopping))
				obs_source_output_video(data->gstreamer_source, NULL);

			if (!g_atomic_int_get(&data->stopping))
				schedule_retry(data);

			return GST_BUS_DROP;
		}

		case GST_MESSAGE_BUFFERING:
		{
			gint percent = 0;
			gst_message_parse_buffering(message, &percent);
			enum obs_media_state new_state = (percent < 100) ? OBS_MEDIA_STATE_BUFFERING : OBS_MEDIA_STATE_PLAYING;
			if (g_atomic_int_get(&data->obs_media_state) != (gint)new_state)
			{
				blog(LOG_INFO, "[obs-gstreamer-source] %s [%s]: Buffering state changed to %s (%d%%)", get_gstreamer_source_name(data->gstreamer_source), src_name, (percent < 100) ? "buffering" : "playing", percent);
				g_atomic_int_set(&data->obs_media_state, (gint)new_state);
			}
			return GST_BUS_DROP;
		}

		case GST_MESSAGE_STATE_CHANGED:
		{
			GstElement *pipe = ref_pipeline(data);
			if (pipe && GST_MESSAGE_SRC(message) == GST_OBJECT(pipe))
			{
				GstState old_s, new_s;
				gst_message_parse_state_changed(message, &old_s, &new_s, NULL);

				blog(LOG_INFO, "[obs-gstreamer-source] %s [%s]: Pipeline state changed from %s to %s", get_gstreamer_source_name(data->gstreamer_source), src_name, gst_element_state_get_name(old_s), gst_element_state_get_name(new_s));

				if (new_s == GST_STATE_PLAYING) g_atomic_int_set(&data->obs_media_state, OBS_MEDIA_STATE_PLAYING);
				else if (new_s == GST_STATE_PAUSED) g_atomic_int_set(&data->obs_media_state, OBS_MEDIA_STATE_PAUSED);
				else if (new_s == GST_STATE_READY || new_s == GST_STATE_NULL) g_atomic_int_set(&data->obs_media_state, OBS_MEDIA_STATE_STOPPED);
			}
			if (pipe) gst_object_unref(pipe);
			return GST_BUS_DROP;
		}

		default: break;
	}

	return GST_BUS_DROP;
}

/* --------------------------------------------------------------------------
 * Update Video Format Cache (Called ONLY on stream start or caps change)
 * -------------------------------------------------------------------------- */
static bool update_video_format_cache(struct gstreamer_source_data *data, GstCaps *caps)
{
	if (!data || !caps) return false;

	bool initial = (data->last_video_caps == NULL);
	const char *source_name = data->gstreamer_source ? obs_source_get_name(data->gstreamer_source) : "gstreamer-source";
	gchar *caps_str = gst_caps_to_string(caps);

	blog(LOG_INFO, "[obs-gstreamer-source] %s: Video caps %s: %s",
			source_name ? source_name : "gstreamer-source",
			initial ? "initial set" : "changed",
			caps_str ? caps_str : "unknown");

	if (caps_str) g_free(caps_str);

	if (data->last_video_caps) gst_caps_unref(data->last_video_caps);
	data->last_video_caps = gst_caps_ref(caps);

	GstVideoInfo v_info;
	if (!gst_video_info_from_caps(&v_info, caps))
	{
		data->cached_frame.format = VIDEO_FORMAT_NONE;
		return false;
	}
	data->v_info = v_info;

	// Pre-fill the persistent cached frame template (zero-initialized without memset)
	data->cached_frame = (struct obs_source_frame){ 0 };
	data->cached_frame.width = v_info.width;
	data->cached_frame.height = v_info.height;
	data->cached_frame.linesize[0] = v_info.stride[0];
	data->cached_frame.linesize[1] = v_info.stride[1];
	data->cached_frame.linesize[2] = v_info.stride[2];

	data->video_offset[0] = v_info.offset[0];
	data->video_offset[1] = v_info.offset[1];
	data->video_offset[2] = v_info.offset[2];

	enum video_range_type range = VIDEO_RANGE_DEFAULT;
	switch (v_info.colorimetry.range)
	{
		case GST_VIDEO_COLOR_RANGE_0_255: range = VIDEO_RANGE_FULL; break;
		case GST_VIDEO_COLOR_RANGE_16_235: range = VIDEO_RANGE_PARTIAL; break;
		default: break;
	}

	enum video_colorspace cs = VIDEO_CS_DEFAULT;
	switch (v_info.colorimetry.matrix)
	{
		case GST_VIDEO_COLOR_MATRIX_BT709: cs = VIDEO_CS_709; break;
		case GST_VIDEO_COLOR_MATRIX_BT601: cs = VIDEO_CS_601; break;
		case GST_VIDEO_COLOR_MATRIX_BT2020:
			if (v_info.colorimetry.transfer == GST_VIDEO_TRANSFER_SMPTE2084)
				cs = VIDEO_CS_2100_PQ;
			else if (v_info.colorimetry.transfer == GST_VIDEO_TRANSFER_ARIB_STD_B67)
				cs = VIDEO_CS_2100_HLG;
			else {
				cs = VIDEO_CS_709;
				blog(LOG_WARNING, "[obs-gstreamer-source] BT.2020 SDR colorimetry has no direct OBS colorspace mapping; using BT.709 matrix");
			}
			break;
		default: break;
	}

	data->cached_frame.trc = VIDEO_TRC_DEFAULT;
	if (v_info.colorimetry.transfer == GST_VIDEO_TRANSFER_SRGB) {
		data->cached_frame.trc = VIDEO_TRC_SRGB;
		if (cs == VIDEO_CS_709)
			cs = VIDEO_CS_SRGB;
	} else if (v_info.colorimetry.transfer == GST_VIDEO_TRANSFER_SMPTE2084) {
		data->cached_frame.trc = VIDEO_TRC_PQ;
	} else if (v_info.colorimetry.transfer == GST_VIDEO_TRANSFER_ARIB_STD_B67) {
		data->cached_frame.trc = VIDEO_TRC_HLG;
	}

	video_format_get_parameters(cs, range, data->cached_frame.color_matrix, data->cached_frame.color_range_min, data->cached_frame.color_range_max);

	if (!v_info.finfo)
	{
		blog(LOG_ERROR, "[obs-gstreamer-source] Video caps missing format info");
		data->cached_frame.format = VIDEO_FORMAT_NONE;
		return false;
	}
	data->cached_frame.format = gst_to_obs_video_format(v_info.finfo->format);
	data->cached_frame.full_range = range == VIDEO_RANGE_FULL ||
		(range == VIDEO_RANGE_DEFAULT && !format_is_yuv(data->cached_frame.format));
	if (data->cached_frame.format == VIDEO_FORMAT_NONE)
	{
		blog(LOG_ERROR, "[obs-gstreamer-source] Unknown video format: %s", v_info.finfo->name ? v_info.finfo->name : "unspecified");
	}

	if (data->cached_frame.format != VIDEO_FORMAT_NONE)
	{
		blog(LOG_INFO, "[obs-gstreamer-source] %s: Video format cached: %dx%d (%s, %s range, %s colorspace)",
				source_name ? source_name : "gstreamer-source",
				v_info.width, v_info.height,
				v_info.finfo ? v_info.finfo->name : "unknown",
				range == VIDEO_RANGE_FULL ? "full" : "partial",
				cs == VIDEO_CS_709 ? "BT.709" : (cs == VIDEO_CS_601 ? "BT.601" : "default"));
	}

	return (data->cached_frame.format != VIDEO_FORMAT_NONE);
}

/* --------------------------------------------------------------------------
 * Update Audio Format Cache (Called ONLY on stream start or caps change)
 * -------------------------------------------------------------------------- */
static bool update_audio_format_cache(struct gstreamer_source_data *data, GstCaps *caps)
{
	if (!data || !caps) return false;

	bool initial = (data->last_audio_caps == NULL);
	const char *source_name = data->gstreamer_source ? obs_source_get_name(data->gstreamer_source) : "gstreamer-source";
	gchar *caps_str = gst_caps_to_string(caps);

	blog(LOG_INFO, "[obs-gstreamer-source] %s: Audio caps %s: %s",
			source_name ? source_name : "gstreamer-source",
			initial ? "initial set" : "changed",
			caps_str ? caps_str : "unknown");

	if (caps_str) g_free(caps_str);

	if (data->last_audio_caps) gst_caps_unref(data->last_audio_caps);
	data->last_audio_caps = gst_caps_ref(caps);

	GstAudioInfo a_info;
	if (!gst_audio_info_from_caps(&a_info, caps))
	{
		data->cached_audio.format = AUDIO_FORMAT_UNKNOWN;
		return false;
	}

	data->cached_audio = (struct obs_source_audio){ 0 };
	data->cached_audio.samples_per_sec = a_info.rate;
	data->audio_bpf = a_info.bpf;

	switch (a_info.channels)
	{
		case 1: data->cached_audio.speakers = SPEAKERS_MONO; break;
		case 2: data->cached_audio.speakers = SPEAKERS_STEREO; break;
		case 3: data->cached_audio.speakers = SPEAKERS_2POINT1; break;
		case 4: data->cached_audio.speakers = SPEAKERS_4POINT0; break;
		case 5: data->cached_audio.speakers = SPEAKERS_4POINT1; break;
		case 6: data->cached_audio.speakers = SPEAKERS_5POINT1; break;
		case 8: data->cached_audio.speakers = SPEAKERS_7POINT1; break;
		default: data->cached_audio.speakers = SPEAKERS_UNKNOWN; break;
	}

	if (!a_info.finfo)
	{
		blog(LOG_ERROR, "[obs-gstreamer-source] Audio caps missing format info");
		data->cached_audio.format = AUDIO_FORMAT_UNKNOWN;
		return false;
	}
	switch (a_info.finfo->format)
	{
		case GST_AUDIO_FORMAT_U8: data->cached_audio.format = AUDIO_FORMAT_U8BIT; break;
		case GST_AUDIO_FORMAT_S16LE: data->cached_audio.format = AUDIO_FORMAT_16BIT; break;
		case GST_AUDIO_FORMAT_S32LE: data->cached_audio.format = AUDIO_FORMAT_32BIT; break;
		case GST_AUDIO_FORMAT_F32LE: data->cached_audio.format = AUDIO_FORMAT_FLOAT; break;
		default: data->cached_audio.format = AUDIO_FORMAT_UNKNOWN; break;
	}

	if (data->cached_audio.format != AUDIO_FORMAT_UNKNOWN && data->audio_bpf > 0)
	{
		blog(LOG_INFO, "[obs-gstreamer-source] %s: Audio format cached: %d Hz, %d channels (%s, %u bytes/frame)",
				source_name ? source_name : "gstreamer-source",
				a_info.rate, a_info.channels,
				a_info.finfo ? a_info.finfo->name : "unknown",
				(unsigned int)data->audio_bpf);
	}

	return (data->cached_audio.format != AUDIO_FORMAT_UNKNOWN && data->audio_bpf > 0);
}

/* --------------------------------------------------------------------------
 * Video Sample Pull Callback (Hot path: executed 60-120x/sec)
 * -------------------------------------------------------------------------- */
static GstFlowReturn video_new_sample(GstAppSink *appsink, gpointer user_data)
{
	struct gstreamer_source_data *data = (struct gstreamer_source_data *)user_data;
	if (!data || !data->gstreamer_source || g_atomic_int_get(&data->stopping)) return GST_FLOW_OK;

	GstSample *sample = gst_app_sink_pull_sample(appsink);
	if (!sample) return GST_FLOW_OK;
	if (g_atomic_int_get(&data->stopping))
	{
		gst_sample_unref(sample);
		return GST_FLOW_OK;
	}

	GstBuffer *buffer = gst_sample_get_buffer(sample);
	GstCaps *caps = gst_sample_get_caps(sample);
	if (!buffer || !caps)
	{
		gst_sample_unref(sample);
		return GST_FLOW_OK;
	}

	// 2-tier caps check: fast pointer compare + semantic equality
	if (caps != data->last_video_caps)
	{
		blog(LOG_INFO, "[obs-gstreamer-source] last_video_caps changed.");
		if (!data->last_video_caps || !gst_caps_is_equal(caps, data->last_video_caps))
		{
			if (!update_video_format_cache(data, caps))
			{
				gst_sample_unref(sample);
				return GST_FLOW_OK;
			}
		}
		else
		{
			gst_caps_unref(data->last_video_caps);
			data->last_video_caps = gst_caps_ref(caps);
		}
	}

	GstMapInfo info;
	if (!gst_buffer_map(buffer, &info, GST_MAP_READ))
	{
		gst_sample_unref(sample);
		return GST_FLOW_OK;
	}

	// Single struct assignment copies all pre-calculated dimensions, format, linesizes & color matrix
	struct obs_source_frame frame = data->cached_frame;

	if (data->use_timestamps_video && GST_CLOCK_TIME_IS_VALID(GST_BUFFER_PTS(buffer))) frame.timestamp = GST_BUFFER_PTS(buffer);
	else frame.timestamp = os_gettime_ns();

	// Validate buffer bounds for active planes before exposing pointers to OBS
	guint n_planes = GST_VIDEO_INFO_N_PLANES(&data->v_info);
	if (n_planes == 0 || n_planes > 3 || data->cached_frame.format == VIDEO_FORMAT_NONE)
	{
		gst_buffer_unmap(buffer, &info);
		gst_sample_unref(sample);
		return GST_FLOW_OK;
	}
	for (guint p = 0; p < n_planes; p++)
	{
		size_t off = data->video_offset[p];
		gint raw_stride = GST_VIDEO_INFO_PLANE_STRIDE(&data->v_info, p);
		size_t plane_stride = raw_stride > 0 ? (size_t)raw_stride : 0;
		size_t plane_h = (p == 0)
			? (size_t)GST_VIDEO_INFO_HEIGHT(&data->v_info)
			: (size_t)GST_VIDEO_INFO_COMP_HEIGHT(&data->v_info, p);
		if (off > info.size || (plane_stride > 0 && plane_h > 0 &&
		    (plane_h - 1) > (info.size - off) / plane_stride))
		{
			gst_buffer_unmap(buffer, &info);
			gst_sample_unref(sample);
			return GST_FLOW_OK;
		}
		frame.data[p] = info.data + off;
	}

	if (!g_atomic_int_get(&data->stopping))
		obs_source_output_video(data->gstreamer_source, &frame);

	gst_buffer_unmap(buffer, &info);
	gst_sample_unref(sample);

	return GST_FLOW_OK;
}

/* --------------------------------------------------------------------------
 * Audio Sample Pull Callback (Hot path: executed 50-100x/sec)
 * -------------------------------------------------------------------------- */
static GstFlowReturn audio_new_sample(GstAppSink *appsink, gpointer user_data)
{
	struct gstreamer_source_data *data = (struct gstreamer_source_data *)user_data;
	if (!data || !data->gstreamer_source || g_atomic_int_get(&data->stopping)) return GST_FLOW_OK;

	GstSample *sample = gst_app_sink_pull_sample(appsink);
	if (!sample) return GST_FLOW_OK;
	if (g_atomic_int_get(&data->stopping))
	{
		gst_sample_unref(sample);
		return GST_FLOW_OK;
	}

	GstBuffer *buffer = gst_sample_get_buffer(sample);
	GstCaps *caps = gst_sample_get_caps(sample);
	if (!buffer || !caps)
	{
		gst_sample_unref(sample);
		return GST_FLOW_OK;
	}

	// 2-tier caps check: fast pointer compare + semantic equality
	if (caps != data->last_audio_caps)
	{
		blog(LOG_INFO, "[obs-gstreamer-source] last_audio_caps changed.");
		if (!data->last_audio_caps || !gst_caps_is_equal(caps, data->last_audio_caps))
		{
			if (!update_audio_format_cache(data, caps))
			{
				gst_sample_unref(sample);
				return GST_FLOW_OK;
			}
		}
		else
		{
			gst_caps_unref(data->last_audio_caps);
			data->last_audio_caps = gst_caps_ref(caps);
		}
	}

	GstMapInfo info;
	if (!gst_buffer_map(buffer, &info, GST_MAP_READ))
	{
		gst_sample_unref(sample);
		return GST_FLOW_OK;
	}

	if (info.size == 0 || data->audio_bpf == 0)
	{
		gst_buffer_unmap(buffer, &info);
		gst_sample_unref(sample);
		return GST_FLOW_OK;
	}

	// Single struct assignment copies all pre-calculated sample rate, speakers & format
	struct obs_source_audio audio = data->cached_audio;

	audio.frames = info.size / data->audio_bpf;
	audio.data[0] = info.data;

	if (data->use_timestamps_audio && GST_CLOCK_TIME_IS_VALID(GST_BUFFER_PTS(buffer))) audio.timestamp = GST_BUFFER_PTS(buffer);
	else audio.timestamp = os_gettime_ns();

	if (!g_atomic_int_get(&data->stopping))
		obs_source_output_audio(data->gstreamer_source, &audio);

	gst_buffer_unmap(buffer, &info);
	gst_sample_unref(sample);

	return GST_FLOW_OK;
}

/* --------------------------------------------------------------------------
 * Pipeline Creation & Launch
 * -------------------------------------------------------------------------- */
#define DEFAULT_INTERNAL_VIDEO_PIPELINE "videoconvert name=video ! video/x-raw, format={I420,NV12,BGRA,BGRx,RGBx,RGBA,YUY2,YVYU,UYVY,I420_10LE,P010_10LE,I420_12LE,Y444_12LE} ! appsink name=video_appsink"

#define DEFAULT_INTERNAL_AUDIO_PIPELINE "audioconvert name=audio ! audioresample ! audio/x-raw, format={U8,S16LE,S32LE,F32LE}, channels={1,2,3,4,5,6,8}, layout=interleaved ! appsink name=audio_appsink async=false"
#define DEFAULT_INTERNAL_PIPELINE DEFAULT_INTERNAL_VIDEO_PIPELINE " " DEFAULT_INTERNAL_AUDIO_PIPELINE

static char *sanitize_pipeline_string(const char *input)
{
	if (!input) return NULL;

	while (*input == ' ' || *input == '\t' || *input == '\r' || *input == '\n')
		input++;

	if (!*input) return g_strdup("");

	GString *out = g_string_sized_new(strlen(input) + 16);
	const char *p = input;

	while (*p) {
		/* Match location= */
		if (strncmp(p, "location=", 9) == 0) {
			g_string_append_len(out, p, 9);
			p += 9;
			while (*p == ' ' || *p == '\t') p++;

			if (*p == '"' || *p == '\'') {
				char quote = *p;
				g_string_append_c(out, quote);
				p++;
				while (*p == ' ' || *p == '\t') p++;

				const char *val_start = p;
				while (*p && *p != quote) p++;
				const char *val_end = p;
				while (val_end > val_start && (*(val_end - 1) == ' ' || *(val_end - 1) == '\t')) {
					val_end--;
				}
				if (val_end > val_start) {
					g_string_append_len(out, val_start, val_end - val_start);
				}
				if (*p == quote) {
					g_string_append_c(out, quote);
					p++;
				}
				continue;
			} else {
				/* Unquoted location value */
				while (*p == ' ' || *p == '\t') p++;
			}
		}

		g_string_append_c(out, *p);
		p++;
	}

	/* Trim trailing whitespace */
	while (out->len > 0 && (out->str[out->len - 1] == ' ' || out->str[out->len - 1] == '\t' || out->str[out->len - 1] == '\r' || out->str[out->len - 1] == '\n')) {
		g_string_truncate(out, out->len - 1);
	}

	return g_string_free(out, FALSE);
}

static bool pipeline_has_audio(const char *str)
{
	if (!str) return false;

	bool in_single_quotes = false;
	bool in_double_quotes = false;
	size_t len = strlen(str);

	for (size_t i = 0; i < len; i++)
	{
		char c = str[i];

		if (c == '\'' && !in_double_quotes)
		{
			in_single_quotes = !in_single_quotes;
			continue;
		}
		if (c == '"' && !in_single_quotes)
		{
			in_double_quotes = !in_double_quotes;
			continue;
		}

		if (!in_single_quotes && !in_double_quotes)
		{
			// Check for "audio." or "audio_appsink"
			// Must be preceded by start of string or a non-identifier character
			if ((i == 0 || (!g_ascii_isalnum(str[i - 1]) && str[i - 1] != '_')) &&
			    strncmp(&str[i], "audio", 5) == 0)
			{
				const char *after = &str[i + 5];
				if (*after == '.' || strncmp(after, "_appsink", 8) == 0)
				{
					return true;
				}
			}
		}
	}

	return false;
}

static void create_pipeline(struct gstreamer_source_data *data, obs_data_t *settings)
{
	if (!data || !settings) return;

	GError *err = NULL;
	const char *raw_user_pipeline = obs_data_get_string(settings, "pipeline");
	if (!raw_user_pipeline || !*raw_user_pipeline)
	{
		blog(LOG_WARNING, "[obs-gstreamer-source] No pipeline specified");
		g_atomic_int_set(&data->obs_media_state, OBS_MEDIA_STATE_NONE);
		return;
	}

	char *clean_user_pipeline = sanitize_pipeline_string(raw_user_pipeline);

	bool override_internal = obs_data_get_bool(settings, "override_internal_pipeline");
	const char *default_internal = DEFAULT_INTERNAL_PIPELINE;
	if (data && data->gstreamer_source)
	{
		const char *id = obs_source_get_id(data->gstreamer_source);
		if (id && strcmp(id, "gstreamer-source-video") == 0)
		{
			default_internal = DEFAULT_INTERNAL_VIDEO_PIPELINE;
		}
		else if (!pipeline_has_audio(clean_user_pipeline))
		{
			default_internal = DEFAULT_INTERNAL_VIDEO_PIPELINE;
			blog(LOG_INFO, "[obs-gstreamer-source] %s: No audio link ('audio.') detected in user pipeline; stripping audio branch (behaving as video source)",
					obs_source_get_name_safe(data->gstreamer_source, "gstreamer-source"));
		}
	}
	const char *internal_pipeline = override_internal ? obs_data_get_string(settings, "internal_pipeline") : default_internal;

	gchar *pipeline_str = NULL;
	if (internal_pipeline && *internal_pipeline) pipeline_str = g_strdup_printf("%s %s", internal_pipeline, clean_user_pipeline);
	else pipeline_str = g_strdup(clean_user_pipeline);
	g_free(clean_user_pipeline);
	
	blog(LOG_INFO, "[obs-gstreamer-source] Launching pipeline (override_internal=%d): %s", override_internal, pipeline_str);

	GstElement *pipe = gstreamer_parse_launch_checked(pipeline_str, &err);
	g_free(pipeline_str);

	if (err != NULL || !pipe)
	{
		const char *source_name = obs_source_get_name(data->gstreamer_source);
		blog(LOG_ERROR, "[obs-gstreamer-source] %s: Cannot start pipeline: %s", source_name ? source_name : "gstreamer-source", err ? err->message : "unknown");
		if (err) g_error_free(err);
		if (pipe) gst_object_unref(pipe);

		g_atomic_int_set(&data->obs_media_state, OBS_MEDIA_STATE_ERROR);
		obs_source_output_video(data->gstreamer_source, NULL);
		return;
	}

	g_mutex_lock(&data->pipe_mutex);
	data->pipe = pipe;
	g_atomic_int_set(&data->stopping, 0);
	g_mutex_unlock(&data->pipe_mutex);

	const char *source_name = data->gstreamer_source ? obs_source_get_name(data->gstreamer_source) : "gstreamer-source";

	// Locate video appsink
	GstElement *v_sink = gst_bin_get_by_name(GST_BIN(data->pipe), "video_appsink");
	if (v_sink)
	{
		if (GST_IS_APP_SINK(v_sink))
		{
			GstAppSinkCallbacks video_cbs = {NULL, NULL, video_new_sample};
			gst_app_sink_set_callbacks(GST_APP_SINK(v_sink), &video_cbs, data, NULL);

			bool sync_video = obs_data_get_bool(settings, "sync_appsink_video");
			g_object_set(v_sink, "sync", sync_video ? TRUE : FALSE, "max-buffers", 2, "drop", TRUE, NULL);
			blog(LOG_INFO, "[obs-gstreamer-source] %s: Video appsink configured (sync=%s)", source_name ? source_name : "gstreamer-source", sync_video ? "true" : "false");
		}
		gst_object_unref(v_sink); // Bin holds primary reference; safe to unref lookup
	}
	else
	{
		blog(LOG_INFO, "[obs-gstreamer-source] %s: No video appsink found", source_name ? source_name : "gstreamer-source");
	}

	// Locate audio appsink
	GstElement *a_sink = gst_bin_get_by_name(GST_BIN(data->pipe), "audio_appsink");
	if (a_sink)
	{
		if (GST_IS_APP_SINK(a_sink))
		{
			GstAppSinkCallbacks audio_cbs = {NULL, NULL, audio_new_sample};
			gst_app_sink_set_callbacks(GST_APP_SINK(a_sink), &audio_cbs, data, NULL);

			bool sync_audio = obs_data_get_bool(settings, "sync_appsink_audio");
			g_object_set(a_sink, "async", FALSE, "sync", sync_audio ? TRUE : FALSE, "max-buffers", 8, "drop", TRUE, NULL);
			blog(LOG_INFO, "[obs-gstreamer-source] %s: Audio appsink configured (async=false, sync=%s)", source_name ? source_name : "gstreamer-source", sync_audio ? "true" : "false");
		}
		gst_object_unref(a_sink); // Bin holds primary reference; safe to unref lookup
	}
	else
	{
		blog(LOG_INFO, "[obs-gstreamer-source] %s: No audio appsink found", source_name ? source_name : "gstreamer-source");
	}

	// Attach synchronous bus handler (Zero additional thread)
	GstBus *bus = gst_element_get_bus(data->pipe);
	if (bus)
	{
		gst_bus_set_sync_handler(bus, bus_sync_handler, data, NULL);
		gst_object_unref(bus);
	}

	// Configure optional fixed latency
	gint latency = (gint)obs_data_get_int(settings, "latency");
	if (latency > 0)
	{
		gst_pipeline_set_latency(GST_PIPELINE(data->pipe), latency * GST_MSECOND);
		blog(LOG_INFO, "[obs-gstreamer-source] %s: Latency set to %d ms", source_name ? source_name : "gstreamer-source", latency);
	}
}

static void stop_locked(struct gstreamer_source_data *data)
{
	if (!data) return;

	g_atomic_int_set(&data->stopping, 1);

	g_mutex_lock(&data->pipe_mutex);
	GstElement *pipe = data->pipe;
	data->pipe = NULL;
	g_mutex_unlock(&data->pipe_mutex);

	if (!pipe) return;

	const char *source_name = data->gstreamer_source ? obs_source_get_name(data->gstreamer_source) : "gstreamer-source";
	blog(LOG_INFO, "[obs-gstreamer-source] %s: Stopping pipeline", source_name ? source_name : "gstreamer-source");

	g_atomic_int_set(&data->obs_media_state, OBS_MEDIA_STATE_STOPPED);

	// Detach bus sync handler and appsink callbacks before transitioning state
	GstBus *bus = gst_element_get_bus(pipe);
	if (bus)
	{
		gst_bus_set_sync_handler(bus, NULL, NULL, NULL);
		gst_object_unref(bus);
	}

	GstAppSinkCallbacks empty_cbs = { NULL, NULL, NULL };
	GstElement *v_sink = gst_bin_get_by_name(GST_BIN(pipe), "video_appsink");
	if (v_sink)
	{
		if (GST_IS_APP_SINK(v_sink))
			gst_app_sink_set_callbacks(GST_APP_SINK(v_sink), &empty_cbs, NULL, NULL);
		gst_object_unref(v_sink);
	}
	GstElement *a_sink = gst_bin_get_by_name(GST_BIN(pipe), "audio_appsink");
	if (a_sink)
	{
		if (GST_IS_APP_SINK(a_sink))
			gst_app_sink_set_callbacks(GST_APP_SINK(a_sink), &empty_cbs, NULL, NULL);
		gst_object_unref(a_sink);
	}

	// Stopping the bin automatically stops all child elements (appsinks, decoders, sources)
	gst_element_set_state(pipe, GST_STATE_NULL);
	gst_object_unref(pipe);

	// Free cached caps after all streaming threads have exited
	if (data->last_video_caps)
	{
		gst_caps_unref(data->last_video_caps);
		data->last_video_caps = NULL;
	}
	if (data->last_audio_caps)
	{
		gst_caps_unref(data->last_audio_caps);
		data->last_audio_caps = NULL;
	}
	data->cached_frame = (struct obs_source_frame){ 0 };
	data->cached_audio = (struct obs_source_audio){ 0 };
	data->audio_bpf = 0;

	obs_source_output_video(data->gstreamer_source, NULL);
}

static void stop(struct gstreamer_source_data *data)
{
	if (!data) return;

	cancel_retry(data);

	g_mutex_lock(&data->state_mutex);
	stop_locked(data);
	g_mutex_unlock(&data->state_mutex);
}

static bool start_locked(struct gstreamer_source_data *data, obs_data_t *settings, bool from_retry)
{
	if (!data || !settings) return true;

	stop_locked(data);

	const char *source_name = data->gstreamer_source ? obs_source_get_name(data->gstreamer_source) : "gstreamer-source";
	blog(LOG_INFO, "[obs-gstreamer-source] %s: Starting pipeline", source_name ? source_name : "gstreamer-source");

	// Cache settings flags
	data->use_timestamps_video = obs_data_get_bool(settings, "use_timestamps_video");
	data->use_timestamps_audio = obs_data_get_bool(settings, "use_timestamps_audio");
	data->clear_on_end = obs_data_get_bool(settings, "clear_on_end");
	g_atomic_int_set(&data->obs_media_state, OBS_MEDIA_STATE_OPENING);

	const char *raw_user_pipeline = obs_data_get_string(settings, "pipeline");
	bool has_pipeline = (raw_user_pipeline && *raw_user_pipeline);
	bool retry_enabled = obs_data_get_bool(settings, "retry");
	guint retry_timeout_ms = parse_retry_timeout_ms(obs_data_get_string(settings, "retry_timeout"));

	g_free(data->last_settings_sig);
	data->last_settings_sig = build_settings_signature(settings);

	g_mutex_lock(&data->retry_mutex);
	data->retry_enabled = retry_enabled;
	data->retry_timeout_ms = retry_timeout_ms;
	data->retry_pending = false;
	if (!from_retry) data->retry_cancel = false;
	data->retry_allow = (retry_enabled && has_pipeline && !data->retry_cancel);
	g_mutex_unlock(&data->retry_mutex);

	create_pipeline(data, settings);
	if (!source_has_pipeline(data))
		return !(retry_enabled && has_pipeline);

	GstElement *pipe = ref_pipeline(data);
	if (!pipe)
		return !(retry_enabled && has_pipeline);

	GstStateChangeReturn ret = gst_element_set_state(pipe, GST_STATE_PLAYING);
	gst_object_unref(pipe);
	if (ret == GST_STATE_CHANGE_FAILURE)
	{
		blog(LOG_ERROR, "[obs-gstreamer-source] %s: Failed to transition pipeline to PLAYING",
				source_name ? source_name : "gstreamer-source");
		g_atomic_int_set(&data->obs_media_state, OBS_MEDIA_STATE_ERROR);
		return !(retry_enabled && has_pipeline);
	}

	return true;
}

static void start(struct gstreamer_source_data *data, obs_data_t *settings)
{
	if (!data) return;

	cancel_retry(data);

	g_mutex_lock(&data->state_mutex);
	bool ok = start_locked(data, settings, false);
	g_mutex_unlock(&data->state_mutex);

	if (!ok) schedule_retry(data);
}

/* --------------------------------------------------------------------------
 * OBS Source Callbacks
 * -------------------------------------------------------------------------- */
const char *gstreamer_source_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "GStreamer Source";
}

const char *gstreamer_source_video_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "GStreamer Video Source";
}

void *gstreamer_source_create(obs_data_t *settings, obs_source_t *source)
{
	struct gstreamer_source_data *data = bzalloc(sizeof(struct gstreamer_source_data));
	data->gstreamer_source = source;
	data->retry_timeout_ms = DEFAULT_RETRY_TIMEOUT_MS;
	g_mutex_init(&data->state_mutex);
	g_mutex_init(&data->pipe_mutex);
	g_mutex_init(&data->retry_mutex);
	g_cond_init(&data->retry_cond);

	const char *source_name = obs_source_get_name(source);
	blog(LOG_INFO, "[obs-gstreamer-source] %s: Source created", source_name ? source_name : "gstreamer-source");

	bool nobuf = obs_data_get_bool(settings, "no_buffer");
	obs_source_set_async_unbuffered(source, nobuf);

	if (!obs_data_get_bool(settings, "stop_on_hide")) start(data, settings);

	return data;
}

void gstreamer_source_destroy(void *user_data)
{
	struct gstreamer_source_data *data = (struct gstreamer_source_data *)user_data;
	if (!data) return;

	const char *source_name = data->gstreamer_source ? obs_source_get_name(data->gstreamer_source) : "gstreamer-source";
	blog(LOG_INFO, "[obs-gstreamer-source] %s: Source destroyed", source_name ? source_name : "gstreamer-source");

	stop(data);
	g_free(data->last_settings_sig);
	data->last_settings_sig = NULL;
	g_cond_clear(&data->retry_cond);
	g_mutex_clear(&data->retry_mutex);
	g_mutex_clear(&data->pipe_mutex);
	g_mutex_clear(&data->state_mutex);
	bfree(data);
}

void gstreamer_source_update(void *user_data, obs_data_t *settings)
{
	struct gstreamer_source_data *data = (struct gstreamer_source_data *)user_data;
	if (!data) return;

	bool nobuf = obs_data_get_bool(settings, "no_buffer");
	obs_source_set_async_unbuffered(data->gstreamer_source, nobuf);

	if (obs_data_get_bool(settings, "stop_on_hide") && !obs_source_showing(data->gstreamer_source))
	{
		stop(data);
		return;
	}

	char *sig = build_settings_signature(settings);
	bool unchanged = false;
	g_mutex_lock(&data->state_mutex);
	enum obs_media_state cur_state = (enum obs_media_state)g_atomic_int_get(&data->obs_media_state);
	if (source_has_pipeline(data) && sig && data->last_settings_sig &&
	    strcmp(sig, data->last_settings_sig) == 0 &&
	    cur_state != OBS_MEDIA_STATE_ERROR &&
	    cur_state != OBS_MEDIA_STATE_ENDED &&
	    cur_state != OBS_MEDIA_STATE_STOPPED)
	{
		unchanged = true;
	}
	g_mutex_unlock(&data->state_mutex);
	g_free(sig);

	if (unchanged)
		return;

	start(data, settings);
}

void gstreamer_source_show(void *user_data)
{
	struct gstreamer_source_data *data = (struct gstreamer_source_data *)user_data;
	if (!data) return;

	if (!source_has_pipeline(data))
	{
		const char *source_name = data->gstreamer_source ? obs_source_get_name(data->gstreamer_source) : "gstreamer-source";
		blog(LOG_INFO, "[obs-gstreamer-source] %s: Source shown, starting pipeline", source_name ? source_name : "gstreamer-source");
		obs_data_t *settings = obs_source_get_settings(data->gstreamer_source);
		start(data, settings);
		obs_data_release(settings);
	}
}

void gstreamer_source_hide(void *user_data)
{
	struct gstreamer_source_data *data = (struct gstreamer_source_data *)user_data;
	if (!data) return;

	obs_data_t *settings = obs_source_get_settings(data->gstreamer_source);
	if (obs_data_get_bool(settings, "stop_on_hide"))
	{
		const char *source_name = data->gstreamer_source ? obs_source_get_name(data->gstreamer_source) : "gstreamer-source";
		blog(LOG_INFO, "[obs-gstreamer-source] %s: Source hidden, stopping pipeline (stop_on_hide=true)", source_name ? source_name : "gstreamer-source");
		stop(data);
	}
	obs_data_release(settings);
}

enum obs_media_state gstreamer_source_get_state(void *user_data)
{
	struct gstreamer_source_data *data = (struct gstreamer_source_data *)user_data;
	return data ? (enum obs_media_state)g_atomic_int_get(&data->obs_media_state) : OBS_MEDIA_STATE_NONE;
}

int64_t gstreamer_source_get_time(void *user_data)
{
	struct gstreamer_source_data *data = (struct gstreamer_source_data *)user_data;
	GstElement *pipe = ref_pipeline(data);
	if (!pipe) return 0;

	gint64 position = 0;
	int64_t ret = 0;
	if (gst_element_query_position(pipe, GST_FORMAT_TIME, &position))
	{
		if (GST_CLOCK_TIME_IS_VALID(position)) ret = GST_TIME_AS_MSECONDS(position);
	}
	gst_object_unref(pipe);
	return ret;
}

int64_t gstreamer_source_get_duration(void *user_data)
{
	struct gstreamer_source_data *data = (struct gstreamer_source_data *)user_data;
	GstElement *pipe = ref_pipeline(data);
	if (!pipe) return 0;

	gint64 duration = 0;
	int64_t ret = 0;
	if (gst_element_query_duration(pipe, GST_FORMAT_TIME, &duration))
	{
		if (GST_CLOCK_TIME_IS_VALID(duration)) ret = GST_TIME_AS_MSECONDS(duration);
	}
	gst_object_unref(pipe);
	return ret;
}

void gstreamer_source_set_time(void *user_data, int64_t ms)
{
	struct gstreamer_source_data *data = (struct gstreamer_source_data *)user_data;
	GstElement *pipe = ref_pipeline(data);
	if (!pipe) return;

	const char *source_name = data->gstreamer_source ? obs_source_get_name(data->gstreamer_source) : "gstreamer-source";
	blog(LOG_INFO, "[obs-gstreamer-source] %s: Seeking to %lld ms", source_name ? source_name : "gstreamer-source", (long long)ms);

	// Execute seek directly on pipeline from OBS thread (thread-safe in GStreamer)
	gst_element_seek_simple(pipe, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT, ms * GST_MSECOND);
	gst_object_unref(pipe);
}

void gstreamer_source_play_pause(void *user_data, bool pause)
{
	struct gstreamer_source_data *data = (struct gstreamer_source_data *)user_data;
	GstElement *pipe = ref_pipeline(data);
	if (!pipe) return;

	const char *source_name = data->gstreamer_source ? obs_source_get_name(data->gstreamer_source) : "gstreamer-source";
	blog(LOG_INFO, "[obs-gstreamer-source] %s: %s pipeline", source_name ? source_name : "gstreamer-source", pause ? "Pausing" : "Resuming");

	gst_element_set_state(pipe, pause ? GST_STATE_PAUSED : GST_STATE_PLAYING);
	gst_object_unref(pipe);
}

void gstreamer_source_restart(void *user_data)
{
	struct gstreamer_source_data *data = (struct gstreamer_source_data *)user_data;
	if (!data || !data->gstreamer_source) return;

	const char *source_name = obs_source_get_name(data->gstreamer_source);
	blog(LOG_INFO, "[obs-gstreamer-source] %s: Restarting pipeline", source_name ? source_name : "gstreamer-source");

	obs_data_t *settings = obs_source_get_settings(data->gstreamer_source);
	start(data, settings);
	obs_data_release(settings);
}

void gstreamer_source_stop(void *user_data)
{
	struct gstreamer_source_data *data = (struct gstreamer_source_data *)user_data;
	stop(data);
}

void gstreamer_source_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "pipeline", "videotestsrc is-live=true ! video/x-raw, framerate=25/1, width=1280, height=720 ! video. audiotestsrc wave=ticks is-live=true ! audio/x-raw, channels=2, rate=44100 ! audio.");
	obs_data_set_default_bool(settings, "override_internal_pipeline", false);
	obs_data_set_default_string(settings, "internal_pipeline", DEFAULT_INTERNAL_PIPELINE);
	obs_data_set_default_bool(settings, "use_timestamps_video", false);
	obs_data_set_default_bool(settings, "use_timestamps_audio", false);
	obs_data_set_default_bool(settings, "sync_appsink_video", false);
	obs_data_set_default_bool(settings, "sync_appsink_audio", false);
	obs_data_set_default_bool(settings, "no_buffer", true);
	obs_data_set_default_int(settings, "latency", 0);
	obs_data_set_default_bool(settings, "stop_on_hide", true);
	obs_data_set_default_bool(settings, "clear_on_end", false);
	obs_data_set_default_bool(settings, "retry", false);
	obs_data_set_default_string(settings, "retry_timeout", "2000");
}

void gstreamer_source_video_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "pipeline", "videotestsrc is-live=true ! video/x-raw, framerate=25/1, width=1280, height=720 ! video.");
	obs_data_set_default_bool(settings, "override_internal_pipeline", false);
	obs_data_set_default_string(settings, "internal_pipeline", DEFAULT_INTERNAL_VIDEO_PIPELINE);
	obs_data_set_default_bool(settings, "use_timestamps_video", false);
	obs_data_set_default_bool(settings, "sync_appsink_video", false);
	obs_data_set_default_bool(settings, "no_buffer", true);
	obs_data_set_default_int(settings, "latency", 0);
	obs_data_set_default_bool(settings, "stop_on_hide", true);
	obs_data_set_default_bool(settings, "clear_on_end", false);
	obs_data_set_default_bool(settings, "retry", false);
	obs_data_set_default_string(settings, "retry_timeout", "2000");
}

static bool on_apply_clicked(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	struct gstreamer_source_data *src_data = (struct gstreamer_source_data *)data;
	if (src_data && src_data->gstreamer_source)
	{
		obs_data_t *settings = obs_source_get_settings(src_data->gstreamer_source);
		start(src_data, settings);
		obs_data_release(settings);
	}
	return false;
}

static bool override_internal_modified(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	bool override = obs_data_get_bool(settings, "override_internal_pipeline");
	obs_property_t *internal_prop = obs_properties_get(props, "internal_pipeline");
	obs_property_t *reset_prop = obs_properties_get(props, "reset_internal_pipeline");

	if (internal_prop) obs_property_set_enabled(internal_prop, override);
	if (reset_prop) obs_property_set_enabled(reset_prop, override);

	return true;
}

static bool retry_modified(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	bool retry = obs_data_get_bool(settings, "retry");
	obs_property_t *timeout_prop = obs_properties_get(props, "retry_timeout");

	if (timeout_prop) obs_property_set_enabled(timeout_prop, retry);

	return true;
}

static bool on_reset_internal_clicked(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	struct gstreamer_source_data *src_data = (struct gstreamer_source_data *)data;
	if (src_data && src_data->gstreamer_source)
	{
		const char *id = obs_source_get_id(src_data->gstreamer_source);
		const char *default_internal = (id && strcmp(id, "gstreamer-source-video") == 0) ? DEFAULT_INTERNAL_VIDEO_PIPELINE : DEFAULT_INTERNAL_PIPELINE;
		obs_data_t *settings = obs_source_get_settings(src_data->gstreamer_source);
		obs_data_set_string(settings, "internal_pipeline", default_internal);
		obs_data_release(settings);
		return true;
	}
	return false;
}

obs_properties_t *gstreamer_source_get_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	obs_properties_set_flags(props, OBS_PROPERTIES_DEFER_UPDATE);

	obs_property_t *prop = obs_properties_add_text(props, "pipeline", "Pipeline", OBS_TEXT_MULTILINE);
	obs_property_set_long_description(prop, "Main user pipeline.\nConnect to video. and audio. elements, or define your own sinks.");

	obs_property_t *override_prop = obs_properties_add_bool(props, "override_internal_pipeline", "Override internal pipeline");
	obs_property_set_long_description(override_prop, "Enable to view and customize the internal conversion and appsink elements.");
	obs_property_set_modified_callback(override_prop, override_internal_modified);

	obs_property_t *internal_prop = obs_properties_add_text(props, "internal_pipeline", "Internal pipeline", OBS_TEXT_MULTILINE);
	obs_property_set_long_description(internal_prop, "Defines the internal videoconvert/audioconvert and appsink elements connecting to OBS.\nSinks must be named 'video_appsink' and 'audio_appsink'.");

	obs_properties_add_button2(props, "reset_internal_pipeline", "Reset internal pipeline", on_reset_internal_clicked, data);

	struct gstreamer_source_data *src_data = (struct gstreamer_source_data *)data;
	bool override_enabled = false;
	bool retry_enabled = false;
	if (src_data && src_data->gstreamer_source)
	{
		obs_data_t *settings = obs_source_get_settings(src_data->gstreamer_source);
		override_enabled = obs_data_get_bool(settings, "override_internal_pipeline");
		retry_enabled = obs_data_get_bool(settings, "retry");
		obs_data_release(settings);
	}
	obs_property_set_enabled(internal_prop, override_enabled);
	obs_property_t *reset_prop = obs_properties_get(props, "reset_internal_pipeline");
	if (reset_prop) obs_property_set_enabled(reset_prop, override_enabled);

	obs_properties_add_bool(props, "use_timestamps_video", "Use pipeline time stamps (video)");
	obs_properties_add_bool(props, "use_timestamps_audio", "Use pipeline time stamps (audio)");
	obs_properties_add_bool(props, "sync_appsink_video", "Sync appsink to clock (video)");
	obs_properties_add_bool(props, "sync_appsink_audio", "Sync appsink to clock (audio)");
	obs_properties_add_bool(props, "stop_on_hide", "Stop pipeline when hidden");
	obs_properties_add_bool(props, "clear_on_end", "Clear image data on EOS or error");
	obs_properties_add_bool(props, "no_buffer", "Disable buffering in OBS");

	obs_property_t *retry_prop = obs_properties_add_bool(props, "retry", "Retry on error or EOS");
	obs_property_set_long_description(retry_prop, "Automatically restart the pipeline after an error or end of stream.");
	obs_property_set_modified_callback(retry_prop, retry_modified);

	obs_property_t *retry_timeout_prop = obs_properties_add_text(props, "retry_timeout", "Retry timeout (ms)", OBS_TEXT_DEFAULT);
	obs_property_set_long_description(retry_timeout_prop, "Delay in milliseconds before retrying the pipeline (100-600000, default 2000).");
	obs_property_set_enabled(retry_timeout_prop, retry_enabled);

	obs_property_t *lat_prop = obs_properties_add_int(props, "latency", "Fixed latency (ms)", 0, 10000, 10);
	obs_property_set_long_description(lat_prop, "Sets a fixed pipeline latency in ms (0 = auto-detect).");

	obs_properties_add_button2(props, "apply", "Apply Changes", on_apply_clicked, data);

	return props;
}

obs_properties_t *gstreamer_source_video_get_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	obs_properties_set_flags(props, OBS_PROPERTIES_DEFER_UPDATE);

	obs_property_t *prop = obs_properties_add_text(props, "pipeline", "Pipeline", OBS_TEXT_MULTILINE);
	obs_property_set_long_description(prop, "Main user pipeline.\nConnect to video. element, or define your own sinks.");

	obs_property_t *override_prop = obs_properties_add_bool(props, "override_internal_pipeline", "Override internal pipeline");
	obs_property_set_long_description(override_prop, "Enable to view and customize the internal conversion and appsink elements.");
	obs_property_set_modified_callback(override_prop, override_internal_modified);

	obs_property_t *internal_prop = obs_properties_add_text(props, "internal_pipeline", "Internal pipeline", OBS_TEXT_MULTILINE);
	obs_property_set_long_description(internal_prop, "Defines the internal videoconvert and appsink elements connecting to OBS.\nSink must be named 'video_appsink'.");

	obs_properties_add_button2(props, "reset_internal_pipeline", "Reset internal pipeline", on_reset_internal_clicked, data);

	struct gstreamer_source_data *src_data = (struct gstreamer_source_data *)data;
	bool override_enabled = false;
	bool retry_enabled = false;
	if (src_data && src_data->gstreamer_source)
	{
		obs_data_t *settings = obs_source_get_settings(src_data->gstreamer_source);
		override_enabled = obs_data_get_bool(settings, "override_internal_pipeline");
		retry_enabled = obs_data_get_bool(settings, "retry");
		obs_data_release(settings);
	}
	obs_property_set_enabled(internal_prop, override_enabled);
	obs_property_t *reset_prop = obs_properties_get(props, "reset_internal_pipeline");
	if (reset_prop) obs_property_set_enabled(reset_prop, override_enabled);

	obs_properties_add_bool(props, "use_timestamps_video", "Use pipeline time stamps (video)");
	obs_properties_add_bool(props, "sync_appsink_video", "Sync appsink to clock (video)");
	obs_properties_add_bool(props, "stop_on_hide", "Stop pipeline when hidden");
	obs_properties_add_bool(props, "clear_on_end", "Clear image data on EOS or error");
	obs_properties_add_bool(props, "no_buffer", "Disable buffering in OBS");

	obs_property_t *retry_prop = obs_properties_add_bool(props, "retry", "Retry on error or EOS");
	obs_property_set_long_description(retry_prop, "Automatically restart the pipeline after an error or end of stream.");
	obs_property_set_modified_callback(retry_prop, retry_modified);

	obs_property_t *retry_timeout_prop = obs_properties_add_text(props, "retry_timeout", "Retry timeout (ms)", OBS_TEXT_DEFAULT);
	obs_property_set_long_description(retry_timeout_prop, "Delay in milliseconds before retrying the pipeline (100-600000, default 2000).");
	obs_property_set_enabled(retry_timeout_prop, retry_enabled);

	obs_property_t *lat_prop = obs_properties_add_int(props, "latency", "Fixed latency (ms)", 0, 10000, 10);
	obs_property_set_long_description(lat_prop, "Sets a fixed pipeline latency in ms (0 = auto-detect).");

	obs_properties_add_button2(props, "apply", "Apply Changes", on_apply_clicked, data);

	return props;
}

/* --------------------------------------------------------------------------
 * OBS Source Registration Info
 * -------------------------------------------------------------------------- */
struct obs_source_info gstreamer_source_info =
{
	.id = "gstreamer-source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE | OBS_SOURCE_CONTROLLABLE_MEDIA,
	.get_name = gstreamer_source_get_name,
	.create = gstreamer_source_create,
	.destroy = gstreamer_source_destroy,
	.update = gstreamer_source_update,
	.get_defaults = gstreamer_source_get_defaults,
	.get_properties = gstreamer_source_get_properties,
	.show = gstreamer_source_show,
	.hide = gstreamer_source_hide,
	.media_get_state = gstreamer_source_get_state,
	.media_get_time = gstreamer_source_get_time,
	.media_get_duration = gstreamer_source_get_duration,
	.media_set_time = gstreamer_source_set_time,
	.media_play_pause = gstreamer_source_play_pause,
	.media_restart = gstreamer_source_restart,
	.media_stop = gstreamer_source_stop,
};

struct obs_source_info gstreamer_source_video_info =
{
	.id = "gstreamer-source-video",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_DO_NOT_DUPLICATE | OBS_SOURCE_CONTROLLABLE_MEDIA,
	.get_name = gstreamer_source_video_get_name,
	.create = gstreamer_source_create,
	.destroy = gstreamer_source_destroy,
	.update = gstreamer_source_update,
	.get_defaults = gstreamer_source_video_get_defaults,
	.get_properties = gstreamer_source_video_get_properties,
	.show = gstreamer_source_show,
	.hide = gstreamer_source_hide,
	.media_get_state = gstreamer_source_get_state,
	.media_get_time = gstreamer_source_get_time,
	.media_get_duration = gstreamer_source_get_duration,
	.media_set_time = gstreamer_source_set_time,
	.media_play_pause = gstreamer_source_play_pause,
	.media_restart = gstreamer_source_restart,
	.media_stop = gstreamer_source_stop,
};
