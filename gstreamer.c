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

#include <obs-module.h>
#include <plugin-support.h>
#include <gst/gst.h>

#include "version.h"
#include "gstreamer-encoder-callback.h"
#include "gstreamer-output-callback.h"
#include "gstreamer-filter-callback.h"
#include "gstreamer-render-callback.h"
#include "gstreamer-rtspserver.h"
#include "gstreamer-rtsp-whep.h"

OBS_DECLARE_MODULE()

// gstreamer-output.c
extern const char *gstreamer_output_get_name(void *type_data);
extern void *gstreamer_output_create(obs_data_t *settings, obs_output_t *output);
extern void gstreamer_output_destroy(void *data);
extern bool gstreamer_output_start(void *data);
extern void gstreamer_output_stop(void *data, uint64_t ts);
extern void gstreamer_output_encoded_packet(void *data, struct encoder_packet *packet);
extern void gstreamer_output_raw_video(void *data, struct video_data *frame);
extern void gstreamer_output_raw_audio(void *data, struct audio_data *frame);
extern void gstreamer_output_get_defaults(obs_data_t *settings);
extern obs_properties_t *gstreamer_output_get_properties(void *data);

// gstreamer-source.c
extern struct obs_source_info gstreamer_source_info;
extern struct obs_source_info gstreamer_source_video_info;

// gstreamer-filter.c
extern struct obs_source_info gstreamer_filter_video_info;
extern struct obs_source_info gstreamer_filter_video_gpu_info;
extern struct obs_source_info gstreamer_filter_audio_info;

#ifndef ENABLE_DOCK
#define ENABLE_DOCK 1
#endif

#if ENABLE_DOCK
extern void gstreamer_dock_register(void);
extern void gstreamer_dock_unregister(void);
#else
static inline void gstreamer_dock_register(void)
{
	blog(LOG_WARNING, "[obs-gstreamer] Dock UI is DISABLED in this build (compiled with ENABLE_DOCK=0)");
}
static inline void gstreamer_dock_unregister(void) {}
#endif

static GLogFunc g_prev_glib_log_handler = NULL;
static GPrintFunc g_prev_glib_printerr_handler = NULL;
static GPrivate g_glib_log_guard = G_PRIVATE_INIT(NULL);

static void obs_gst_glib_log_handler(const gchar *log_domain,
				     GLogLevelFlags log_level,
				     const gchar *message,
				     gpointer user_data)
{
	if (!g_private_get(&g_glib_log_guard)) {
		GLogLevelFlags level = log_level & G_LOG_LEVEL_MASK;
		if (level == G_LOG_LEVEL_ERROR ||
		    level == G_LOG_LEVEL_CRITICAL ||
		    level == G_LOG_LEVEL_WARNING) {
			int obs_level = (level == G_LOG_LEVEL_WARNING) ? LOG_WARNING : LOG_ERROR;
			const char *tag = (level == G_LOG_LEVEL_ERROR) ? "ERROR" :
					  (level == G_LOG_LEVEL_CRITICAL) ? "CRITICAL" : "WARNING";
			g_private_set(&g_glib_log_guard, GINT_TO_POINTER(1));
			blog(obs_level, "[obs-gstreamer][glib-%s] %s: %s",
			     tag,
			     log_domain ? log_domain : "(null)",
			     message ? message : "(null)");
			g_private_set(&g_glib_log_guard, NULL);
		}
	}

	if (g_prev_glib_log_handler)
		g_prev_glib_log_handler(log_domain, log_level, message, user_data);
	else
		g_log_default_handler(log_domain, log_level, message, user_data);
}

static void obs_gst_glib_printerr_handler(const gchar *string)
{
	if (!g_private_get(&g_glib_log_guard) && string && string[0]) {
		g_private_set(&g_glib_log_guard, GINT_TO_POINTER(1));
		blog(LOG_WARNING, "[obs-gstreamer][glib-stderr] %s", string);
		g_private_set(&g_glib_log_guard, NULL);
	}

	if (g_prev_glib_printerr_handler)
		g_prev_glib_printerr_handler(string);
}

bool obs_module_load(void)
{
	obs_gstreamer_log_build_info();

	GLogFunc prev_log = g_log_set_default_handler(obs_gst_glib_log_handler, NULL);
	if (prev_log != obs_gst_glib_log_handler)
		g_prev_glib_log_handler = prev_log;

	GPrintFunc prev_printerr = g_set_printerr_handler(obs_gst_glib_printerr_handler);
	if (prev_printerr != obs_gst_glib_printerr_handler)
		g_prev_glib_printerr_handler = prev_printerr;

	gst_init(NULL, NULL);
	blog(LOG_INFO, "[obs-gstreamer] GStreamer version: compiled with %d.%d.%d, runtime: %s",
		GST_VERSION_MAJOR, GST_VERSION_MINOR, GST_VERSION_MICRO,
		gst_version_string());

	struct obs_output_info output_info = {
		.id = "hjm-gstreamer-output",
		.flags = OBS_OUTPUT_VIDEO,
		.get_name = gstreamer_output_get_name,
		.create = gstreamer_output_create,
		.destroy = gstreamer_output_destroy,
		.start = gstreamer_output_start,
		.stop = gstreamer_output_stop,

		.encoded_packet = gstreamer_output_encoded_packet,
		.raw_video = gstreamer_output_raw_video,
		.raw_audio = gstreamer_output_raw_audio,

		.get_defaults = gstreamer_output_get_defaults,
		.get_properties = gstreamer_output_get_properties,
	};
	obs_register_output(&output_info);
	blog(LOG_INFO, "[obs-gstreamer] Registered raw output module: hjm-gstreamer-output");

	struct obs_output_info output_encoded_info = {
		.id = "hjm-gstreamer-output-encoded",
		.flags = OBS_OUTPUT_VIDEO | OBS_OUTPUT_ENCODED,
		.get_name = gstreamer_output_get_name,
		.create = gstreamer_output_create,
		.destroy = gstreamer_output_destroy,
		.start = gstreamer_output_start,
		.stop = gstreamer_output_stop,

		.encoded_packet = gstreamer_output_encoded_packet,
		.raw_video = gstreamer_output_raw_video,
		.raw_audio = gstreamer_output_raw_audio,

		.get_defaults = gstreamer_output_get_defaults,
		.get_properties = gstreamer_output_get_properties,
	};
	obs_register_output(&output_encoded_info);
	blog(LOG_INFO, "[obs-gstreamer] Registered encoded output module: hjm-gstreamer-output-encoded");

	obs_register_source(&gstreamer_source_info);
	blog(LOG_INFO, "[obs-gstreamer] Registered source module: gstreamer-source");

	obs_register_source(&gstreamer_source_video_info);
	blog(LOG_INFO, "[obs-gstreamer] Registered source module: gstreamer-source-video");

	obs_register_source(&gstreamer_filter_video_info);
	blog(LOG_INFO, "[obs-gstreamer] Registered filter module: gstreamer-filter-video (CPU)");

	obs_register_source(&gstreamer_filter_video_gpu_info);
	blog(LOG_INFO, "[obs-gstreamer] Registered filter module: gstreamer-filter-video-gpu (GPU)");

	obs_register_source(&gstreamer_filter_audio_info);
	blog(LOG_INFO, "[obs-gstreamer] Registered filter module: gstreamer-filter-audio");

	gstreamer_encoder_callback_register();
	gstreamer_output_callback_register();
	gstreamer_filter_callback_register();
	gstreamer_dock_register();
	blog(LOG_INFO, "[obs-gstreamer] Plugin loaded successfully");

	return true;
}

void obs_module_post_load(void)
{
	gstreamer_rtsp_whep_register();
}

void obs_module_unload(void)
{
	blog(LOG_INFO, "[obs-gstreamer] Unloading plugin...");
	gstreamer_rtsp_whep_shutdown();
	gstreamer_dock_unregister();
	gst_render_hub_shutdown();
	gstreamer_encoder_callback_unregister();
	gstreamer_output_callback_unregister();
	gstreamer_filter_callback_unregister();
	g_set_printerr_handler(g_prev_glib_printerr_handler);
	g_prev_glib_printerr_handler = NULL;
	g_log_set_default_handler(
		g_prev_glib_log_handler ? g_prev_glib_log_handler : g_log_default_handler,
		NULL);
	g_prev_glib_log_handler = NULL;
	blog(LOG_INFO, "[obs-gstreamer] Plugin unloaded successfully");
}
