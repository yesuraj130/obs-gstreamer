# RTSP-to-WebRTC (WHEP) Vendor API Protocol

This standalone relay forwards an `rtsp://` or `rtsps://` video stream (H.264 or H.265/HEVC) to WebRTC viewers with **zero re-encoding** using GStreamer's Rust `whepserversink` element (`rswebrtc`).

Existing `obs-gstreamer` sources, `tee` hubs, and `gstreamer-webrtc.c` are untouched. Multiple clients requesting the same RTSP URL share a single RTSP ingest pipeline, and the pipeline automatically stops 10 seconds after the last viewer disconnects (or 20 seconds after start if no viewer connects).

- **Vendor name:** `obs-gstreamer`
- **Requires:** OBS Studio with `obs-websocket` v5 (soft-loaded; plugin still loads if absent) and GStreamer 1.28+ with `rswebrtc` (`whepserversink`), `nice`, `dtls`, `srtp`, and `sctp`.

## Requests (`CallVendorRequest`)

### 1. `webrtc_start_rtsp`
Start or share a zero-reencode RTSP-to-WHEP relay for a URL.

Request:
```json
{
  "requestType": "CallVendorRequest",
  "requestId": "req-1",
  "requestData": {
    "vendorName": "obs-gstreamer",
    "requestType": "webrtc_start_rtsp",
    "requestData": {
      "rtsp_url": "rtsp://admin:pass@192.168.1.10:554/stream1",
      "protocol": "tcp",
      "public_host": "192.168.1.50",
      "stun_server": "",
      "turn_server": "",
      "max_viewers": 4,
      "latency_ms": 0
    }
  }
}
```
Only `rtsp_url` is required. `protocol` accepts `"tcp"` (default), `"udp"`, or `"auto"`. `public_host` defaults to `"127.0.0.1"`.

Response:
```json
{
  "stream_id": "rtsp-0001-a1b2c3",
  "rtsp_url_redacted": "rtsp://***@192.168.1.10:554/stream1",
  "whep_url": "http://192.168.1.50:8890/whep/endpoint",
  "path": "/whep/endpoint",
  "port": 8890,
  "codec": "unknown",
  "state": "starting",
  "viewers": 0,
  "max_viewers": 4,
  "shared": false,
  "error": ""
}
```
If the same `rtsp_url` is already active, the existing `stream_id` and `whep_url` are returned with `"shared": true`.

### 2. `webrtc_list_streams`
Request `{}` -> Response:
```json
{
  "streams": [
    {
      "stream_id": "rtsp-0001-a1b2c3",
      "rtsp_url_redacted": "rtsp://***@192.168.1.10:554/stream1",
      "whep_url": "http://192.168.1.50:8890/whep/endpoint",
      "path": "/whep/endpoint",
      "port": 8890,
      "codec": "H264",
      "state": "streaming",
      "viewers": 2,
      "max_viewers": 4,
      "error": ""
    }
  ]
}
```

### 3. `webrtc_get_status`
Request `{ "stream_id": "rtsp-0001-a1b2c3" }` (or `{ "rtsp_url": "rtsp://..." }`) -> returns the same status object as above.

### 4. `webrtc_stop_stream`
Request `{ "stream_id": "rtsp-0001-a1b2c3" }` (or `{ "rtsp_url": "rtsp://..." }`) -> Response `{ "stream_id": "rtsp-0001-a1b2c3", "state": "stopping" }`.

## Error Format
On failure, `responseData` contains:
```json
{
  "error": "invalid_request | missing_plugin | limit_reached | no_ports | not_found | shutting_down | internal_error",
  "message": "Human-readable details"
}
```

## Vendor Events

### 1. `webrtc_stream_state`
```json
{
  "stream_id": "rtsp-0001-a1b2c3",
  "whep_url": "http://192.168.1.50:8890/whep/endpoint",
  "codec": "H264",
  "state": "starting | ready | streaming | idle | stopping | stopped | failed",
  "viewers": 1,
  "error": ""
}
```

### 2. `webrtc_viewer_event`
```json
{
  "stream_id": "rtsp-0001-a1b2c3",
  "consumer_id": "consumer-uuid",
  "event": "added | removed",
  "viewers": 1
}
```

## Notes
- Credentials inside `rtsp_url` are redacted in logs, responses, and events.
- Because the stream is zero-reencode pass-through, congestion control is disabled on `whepserversink` and H.265 playback requires a client/browser with HEVC WebRTC decode support.
- Each active stream allocates a port from `8890`–`8921` (up to 8 concurrent RTSP ingest streams).
