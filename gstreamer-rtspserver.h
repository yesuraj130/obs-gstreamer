/*
 * obs-gstreamer: Independent Branch Management (v4.4 Pub-Sub Hub)
 *
 * Covers 8 of 9 output types: RTSP Server, TCP Server, RTMP Push,
 * SRT Listener, SRT Caller, UDP/Multicast TS, Local Record (MKV), Custom Pipeline.
 * (WebRTC/WHEP lives in gstreamer-webrtc.h/.c.)
 */

#ifndef GSTREAMER_RTSPSERVER_H
#define GSTREAMER_RTSPSERVER_H

#include <stdbool.h>
#include <stdint.h>
#include <obs.h>
#include "gstreamer-master-pipeline.h"

#ifdef __cplusplus
extern "C" {
#endif

struct gst_hub_branch;
typedef struct gst_hub_branch gst_hub_branch_t;

typedef enum {
	HUB_BRANCH_TYPE_RTSP         = 0,
	HUB_BRANCH_TYPE_TCP          = 1,
	HUB_BRANCH_TYPE_CUSTOM       = 2,
	HUB_BRANCH_TYPE_RTMP         = 3,
	HUB_BRANCH_TYPE_SRT_LISTENER = 4,
	HUB_BRANCH_TYPE_SRT_CALLER   = 5,
	HUB_BRANCH_TYPE_UDP_TS       = 6,
	HUB_BRANCH_TYPE_RECORD_MKV   = 7
} hub_branch_type_t;

struct gst_hub_output_params {
	const char *name;
	const char *source_type;
	const char *source_name;
	const char *rtsp_service;
	const char *rtsp_mount;
	const char *encoder_type;
	int bitrate_kbps;
	int keyint_sec;
	const char *master_pipeline;
	const char *rtsp_pipeline;
	const char *rtsp_protocols;   /* "all", "tcp", "udp" */
	const char *render_mode;
	gst_master_pipeline_t *master_pipe;
};
typedef struct gst_hub_output_params gst_hub_output_params_t;

/* RTSP Server (ON_CLIENT, REBASE_ZERO, fresh media pipeline per client) */
gst_hub_branch_t *gst_rtsp_branch_start(gst_master_pipeline_t *pipeline,
                                        const char *name,
                                        const char *service,
                                        const char *mount,
                                        const char *encoder_type,
                                        const char *rtsp_pipeline,
                                        const char *protocols);
gst_hub_branch_t *gst_rtsp_branch_start_ex(gst_master_pipeline_t *pipeline,
                                           const char *name,
                                           const char *service,
                                           const char *mount,
                                           const char *encoder_type,
                                           const char *rtsp_pipeline,
                                           const char *protocols,
                                           hub_sub_audio_mode_t audio_mode);

/* TCP Server (ON_CLIENT, REBASE_BRANCH_RT, gdp / mpegts / raw) */
gst_hub_branch_t *gst_tcp_branch_start(gst_master_pipeline_t *pipeline,
                                       const char *name,
                                       const char *host,
                                       const char *service,
                                       const char *encoder_type,
                                       const char *format);

/* Custom Pipeline (ALWAYS_ON, REBASE_ZERO, video-only contract) */
gst_hub_branch_t *gst_custom_branch_start(gst_master_pipeline_t *pipeline,
                                          const char *name,
                                          const char *encoder_type,
                                          const char *custom_pipeline);
gst_hub_branch_t *gst_custom_branch_start_ex(gst_master_pipeline_t *pipeline,
                                             const char *name,
                                             const char *encoder_type,
                                             const char *custom_pipeline,
                                             bool decode_video);

/* RTMP Push (ALWAYS_ON, REBASE_ZERO, H.264 ONLY, AAC audio, auto-reconnect backoff) */
gst_hub_branch_t *gst_rtmp_branch_start(gst_master_pipeline_t *pipeline,
                                        const char *name,
                                        const char *url,
                                        bool enable_audio);

/* SRT Listener (ON_CLIENT if caller-added/removed exist else ALWAYS_ON, REBASE_BRANCH_RT, MPEG-TS + AAC) */
gst_hub_branch_t *gst_srt_listener_branch_start(gst_master_pipeline_t *pipeline,
                                                const char *name,
                                                const char *uri,
                                                int latency_ms,
                                                bool enable_audio);

/* SRT Caller (ALWAYS_ON, REBASE_ZERO, MPEG-TS + AAC, auto-reconnect backoff) */
gst_hub_branch_t *gst_srt_caller_branch_start(gst_master_pipeline_t *pipeline,
                                              const char *name,
                                              const char *uri,
                                              int latency_ms,
                                              bool enable_audio);

/* UDP / Multicast TS (ALWAYS_ON, REBASE_ZERO, MPEG-TS + AAC) */
gst_hub_branch_t *gst_udp_ts_branch_start(gst_master_pipeline_t *pipeline,
                                          const char *name,
                                          const char *host,
                                          int port,
                                          bool enable_audio);

/* Local Record MKV (ALWAYS_ON, REBASE_ZERO, AAC or Opus, single-owner EOS finalize) */
gst_hub_branch_t *gst_record_mkv_branch_start(gst_master_pipeline_t *pipeline,
                                              const char *name,
                                              const char *file_path,
                                              hub_sub_audio_mode_t audio_mode);

/* Legacy helpers & shared lifecycle */
gst_hub_branch_t *gst_render_hub_start_branch_data(obs_data_t *settings);
gst_hub_branch_t *gst_render_hub_start_pipeline_branch(const char *name, const char *source_type, const char *source_name, const char *pipeline_str);
gst_hub_branch_t *gst_render_hub_start_branch(const gst_hub_output_params_t *params);
void gst_render_hub_stop_branch(gst_hub_branch_t *branch);
bool gst_render_hub_is_branch_active(const gst_hub_branch_t *branch);
int gst_render_hub_get_branch_client_count(const gst_hub_branch_t *branch);
const char *gst_render_hub_get_branch_state_name(const gst_hub_branch_t *branch);
uint32_t gst_render_hub_get_branch_reconnect_delay_ms(const gst_hub_branch_t *branch);
void gst_render_hub_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* GSTREAMER_RTSPSERVER_H */
