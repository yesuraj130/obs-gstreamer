/*
 * obs-gstreamer. OBS Studio plugin.
 * Standalone RTSP-to-WebRTC (WHEP) relay using GStreamer rswebrtc (whepserversink)
 * and OBS WebSocket v5 vendor API signaling.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void gstreamer_rtsp_whep_register(void);
void gstreamer_rtsp_whep_shutdown(void);

#ifdef __cplusplus
}
#endif
