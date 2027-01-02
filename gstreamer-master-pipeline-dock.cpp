/*
 * obs-gstreamer: Master Pipeline Hub Dock (OBS 32+ / Qt 6)
 *
 * Implements a native OBS Dock using obs_frontend_add_dock_by_id:
 * - Main Window: Listed in OBS "Docks" menu, displays all configured Master Hubs.
 * - Child Window (Double-click / Configure): Opens detailed editor for master encoder & destinations.
 * - Destination Editor Dialog: Edit individual RTSP, WebRTC, or Custom pipeline properties.
 * - Scene Collection Persistence: Saves & restores Master Hub settings through OBS.
 * - Live Status Export: Writes JSON telemetry to /tmp/obs_gstreamer_hubs.json for Web UI monitoring.
 */

#include <obs.h>
#include <obs-frontend-api.h>
#include <util/platform.h>
#include <util/dstr.h>
#include <gst/gst.h>

#include "gstreamer-master-pipeline.h"
#include "gstreamer-rtspserver.h"
#include "gstreamer-webrtc.h"
#include "gstreamer-render-callback.h"
#include "gstreamer-encoder-callback.h"
#include "gstreamer-output-callback.h"
#include "gstreamer-filter-callback.h"
#include "gstreamer-helper.h"

#include <QtCore/qglobal.h>

#if defined(__GNUC__) || defined(__clang__)
extern "C" {
bool obs_frontend_add_dock_by_id(const char *id, const char *title, void *dock) __attribute__((weak));
}
#endif

#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonArray>
#include <QtCore/QFile>
#include <QtCore/QDir>
#include <QtCore/QDateTime>
#include <QtCore/QPointer>

#include <QtGui/QColor>
#include <QtGui/QBrush>
#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>
#include <QtWidgets/QWidget>
#include <QtWidgets/QDialog>
#include <QtWidgets/QListWidget>
#include <QtWidgets/QListWidgetItem>
#include <QtWidgets/QTableWidget>
#include <QtWidgets/QVBoxLayout>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QSpinBox>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QGroupBox>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPlainTextEdit>
#include <QtWidgets/QTabWidget>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QDockWidget>
#include <QtWidgets/QMainWindow>
#include <QtWidgets/QScrollArea>
#include <QtWidgets/QStackedWidget>
#include <QtWidgets/QToolBar>
#include <QtWidgets/QToolButton>
#include <QtGui/QAction>
#include <QtGui/QIcon>
#include <QtCore/QTimer>

#include <vector>
#include <string>
#include <memory>
#include <algorithm>
#include <cctype>

#define DEFAULT_RTSP_PIPELINE \
	"queue name=rtsp_in_q leaky=downstream max-size-buffers=2 max-size-bytes=0 max-size-time=0 ! " \
	"video/x-h264, stream-format=byte-stream, alignment=au ! " \
	"h264parse config-interval=-1 ! rtph264pay name=pay0 pt=96 config-interval=-1 aggregate-mode=zero-latency"

/* --------------------------------------------------------------------------
 * Destination Data Structures & Types
 * -------------------------------------------------------------------------- */
enum DestinationType {
	DEST_TYPE_RTSP = 0,
	DEST_TYPE_WEBRTC,
	DEST_TYPE_CUSTOM,
	DEST_TYPE_TCPSERVERSINK,
	DEST_TYPE_RTMP,
	DEST_TYPE_SRT_LISTENER,
	DEST_TYPE_SRT_CALLER,
	DEST_TYPE_UDP_TS,
	DEST_TYPE_RECORD_MKV
};

struct GstDestination {
	DestinationType type;
	std::string name;
	bool enabled;
	bool autostart;
	bool is_active;

	/* Shared audio / decode options (v4.4) */
	int audio_mode;               /* HUB_SUB_AUDIO_NONE / OPUS / AAC (RTSP, MKV) */
	bool enable_audio;            /* AAC toggle (RTMP, SRT Listener/Caller, UDP TS) */
	bool custom_decode_video;     /* Optional decodebin for Custom video-only branch */

	/* RTSP specifics */
	std::string rtsp_port;
	std::string rtsp_mount;
	std::string rtsp_pipeline;
	std::string rtsp_protocols;   /* "tcp", "all", "udp" */
	struct gst_hub_branch *rtsp_branch;

	/* WebRTC specifics */
	std::string webrtc_port;
	std::string webrtc_stun;
	std::string webrtc_turn;
	struct gstreamer_webrtc *webrtc_branch;

	/* Custom Pipeline specifics */
	std::string custom_pipeline;
	struct gst_hub_branch *custom_branch;

	/* TCP Server (tcpserversink) specifics */
	std::string tcp_host;
	std::string tcp_port;
	std::string tcp_format;       /* "gdp", "mpegts", "raw" */
	struct gst_hub_branch *tcp_branch;

	/* RTMP Push specifics (H.264 ONLY) */
	std::string rtmp_url;
	struct gst_hub_branch *rtmp_branch;

	/* SRT Listener / Caller specifics */
	std::string srt_uri;
	int srt_latency_ms;
	struct gst_hub_branch *srt_listener_branch;
	struct gst_hub_branch *srt_caller_branch;

	/* UDP / Multicast TS specifics */
	std::string udp_host;
	int udp_port;
	struct gst_hub_branch *udp_branch;

	/* Local Record (MKV) specifics */
	std::string mkv_path;
	struct gst_hub_branch *mkv_branch;

	GstDestination()
		: type(DEST_TYPE_RTSP),
		  name("New Destination"),
		  enabled(true),
		  autostart(false),
		  is_active(false),
		  audio_mode(HUB_SUB_AUDIO_AAC),
		  enable_audio(true),
		  custom_decode_video(false),
		  rtsp_port("8554"),
		  rtsp_mount("/live"),
		  rtsp_pipeline(DEFAULT_RTSP_PIPELINE),
		  rtsp_protocols("tcp"),
		  rtsp_branch(nullptr),
		  webrtc_port("8888"),
		  webrtc_stun(""),
		  webrtc_turn(""),
		  webrtc_branch(nullptr),
		  custom_pipeline("autovideosink sync=false"),
		  custom_branch(nullptr),
		  tcp_host("0.0.0.0"),
		  tcp_port("5000"),
		  tcp_format("gdp"),
		  tcp_branch(nullptr),
		  rtmp_url(""),
		  rtmp_branch(nullptr),
		  srt_uri("srt://0.0.0.0:9000?mode=listener"),
		  srt_latency_ms(120),
		  srt_listener_branch(nullptr),
		  srt_caller_branch(nullptr),
		  udp_host("239.255.0.1"),
		  udp_port(5004),
		  udp_branch(nullptr),
		  mkv_path(""),
		  mkv_branch(nullptr)
	{
	}
};

struct GstMasterHub {
	std::string name;
	std::string source_type;      /* "Program Output", "Scene", "Source" */
	std::string source_name;
	std::string scene_name;
	std::string capture_method;   /* 4 Callbacks */
	std::string gpu_encoder_type; /* "auto", "nvenc", "vaapi", "vtenc", "x264enc" */
	std::string video_codec;      /* "h264", "h265" */
	int bitrate_kbps;
	int keyint_sec;
	int gpu_buffer_slots;
	std::string master_pipeline;

	bool is_active;
	gst_render_callback_t *active_render_cb;
	gst_encoder_callback_t *active_encoder_cb;
	gst_output_callback_t *active_output_cb;
	gst_filter_callback_t *active_filter_cb;

	std::vector<std::shared_ptr<GstDestination>> destinations;

	GstMasterHub()
		: name("Master Hub"),
		  source_type("Program Output"),
		  source_name(""),
		  scene_name(""),
		  capture_method("Render Callback (GPU Direct Texture)"),
		  gpu_encoder_type("auto"),
		  video_codec("h264"),
		  bitrate_kbps(4000),
		  keyint_sec(1),
		  gpu_buffer_slots(GST_MASTER_DEFAULT_GPU_SLOTS),
		  master_pipeline(""),
		  is_active(false),
		  active_render_cb(nullptr),
		  active_encoder_cb(nullptr),
		  active_output_cb(nullptr),
		  active_filter_cb(nullptr)
	{
	}
};

static inline bool is_hub_pipeline_active(const GstMasterHub *hub)
{
	return hub && (hub->active_render_cb != nullptr ||
	               hub->active_encoder_cb != nullptr ||
	               hub->active_output_cb != nullptr ||
	               hub->active_filter_cb != nullptr);
}

/* Global Master Hubs managed by the Dock */
static std::vector<std::shared_ptr<GstMasterHub>> g_master_hubs;

class GstMasterDockWidget;
static GstMasterDockWidget *g_dock_widget = nullptr;
static bool g_exiting = false;
static void stop_destination(GstMasterHub *hub, GstDestination *dest);
static void schedule_rtsp_source_refresh(const std::string &port, const std::string &mount);
static void refresh_dock_table();

/* --------------------------------------------------------------------------
 * Persistence & Telemetry Helpers
 * -------------------------------------------------------------------------- */
static const char *dest_type_label(DestinationType t)
{
	switch (t) {
	case DEST_TYPE_RTSP:         return "RTSP";
	case DEST_TYPE_WEBRTC:       return "WebRTC";
	case DEST_TYPE_CUSTOM:       return "Custom";
	case DEST_TYPE_TCPSERVERSINK:return "TCP";
	case DEST_TYPE_RTMP:         return "RTMP";
	case DEST_TYPE_SRT_LISTENER: return "SRT-L";
	case DEST_TYPE_SRT_CALLER:   return "SRT-C";
	case DEST_TYPE_UDP_TS:       return "UDP-TS";
	case DEST_TYPE_RECORD_MKV:   return "MKV";
	default:                     return "Unknown";
	}
}

static gst_master_pipeline_t *get_master_pipe_ptr(const GstMasterHub *hub)
{
	if (!hub)
		return nullptr;
	if (hub->active_render_cb)
		return gst_render_callback_get_pipeline(hub->active_render_cb);
	if (hub->active_encoder_cb)
		return gst_encoder_callback_get_pipeline(hub->active_encoder_cb);
	if (hub->active_output_cb)
		return gst_output_callback_get_pipeline(hub->active_output_cb);
	if (hub->active_filter_cb)
		return gst_filter_callback_get_pipeline(hub->active_filter_cb);
	return nullptr;
}

static gst_hub_branch_t *get_dest_hub_branch(const GstDestination *d)
{
	if (!d)
		return nullptr;
	switch (d->type) {
	case DEST_TYPE_RTSP:         return d->rtsp_branch;
	case DEST_TYPE_CUSTOM:       return d->custom_branch;
	case DEST_TYPE_TCPSERVERSINK:return d->tcp_branch;
	case DEST_TYPE_RTMP:         return d->rtmp_branch;
	case DEST_TYPE_SRT_LISTENER: return d->srt_listener_branch;
	case DEST_TYPE_SRT_CALLER:   return d->srt_caller_branch;
	case DEST_TYPE_UDP_TS:       return d->udp_branch;
	case DEST_TYPE_RECORD_MKV:   return d->mkv_branch;
	default:                     return nullptr;
	}
}

static int get_dest_client_count(const GstDestination *d)
{
	if (!d || !d->is_active)
		return 0;
	if (d->type == DEST_TYPE_WEBRTC && d->webrtc_branch)
		return gst_webrtc_branch_get_viewer_count(d->webrtc_branch);
	gst_hub_branch_t *br = get_dest_hub_branch(d);
	return br ? gst_render_hub_get_branch_client_count(br) : 0;
}

static const char *get_dest_state_name(const GstDestination *d)
{
	if (!d || !d->is_active)
		return "STOPPED";
	if (d->type == DEST_TYPE_WEBRTC)
		return (d->webrtc_branch && gst_webrtc_branch_is_active(d->webrtc_branch)) ? "LISTENING" : "STOPPED";
	gst_hub_branch_t *br = get_dest_hub_branch(d);
	return br ? gst_render_hub_get_branch_state_name(br) : "STOPPED";
}

static uint32_t get_dest_reconnect_delay_ms(const GstDestination *d)
{
	if (!d || !d->is_active)
		return 0;
	gst_hub_branch_t *br = get_dest_hub_branch(d);
	return br ? gst_render_hub_get_branch_reconnect_delay_ms(br) : 0;
}

static QString dest_target_string(const GstDestination *dest)
{
	if (!dest)
		return QString();
	if (dest->type == DEST_TYPE_RTSP) {
		QString p = QString::fromStdString(dest->rtsp_port).trimmed();
		if (p.isEmpty()) p = "8554";
		QString m = QString::fromStdString(dest->rtsp_mount).trimmed();
		if (m.isEmpty()) m = "/live";
		if (!m.startsWith('/')) m.prepend('/');
		return QString("rtsp://127.0.0.1:%1%2").arg(p, m);
	}
	if (dest->type == DEST_TYPE_WEBRTC) {
		return QString("WHEP Port %1").arg(QString::fromStdString(dest->webrtc_port));
	}
	if (dest->type == DEST_TYPE_TCPSERVERSINK) {
		QString h = QString::fromStdString(dest->tcp_host).trimmed();
		if (h.isEmpty() || h == "0.0.0.0") h = "127.0.0.1";
		QString p = QString::fromStdString(dest->tcp_port).trimmed();
		if (p.isEmpty()) p = "5000";
		return QString("tcp://%1:%2").arg(h, p);
	}
	if (dest->type == DEST_TYPE_RTMP) {
		return dest->rtmp_url.empty() ? QString("(No RTMP URL)") : QString::fromStdString(dest->rtmp_url);
	}
	if (dest->type == DEST_TYPE_SRT_LISTENER || dest->type == DEST_TYPE_SRT_CALLER) {
		return dest->srt_uri.empty() ? QString("(No SRT URI)") : QString::fromStdString(dest->srt_uri);
	}
	if (dest->type == DEST_TYPE_UDP_TS) {
		QString h = QString::fromStdString(dest->udp_host).trimmed();
		if (h.isEmpty()) h = "239.255.0.1";
		return QString("udp://%1:%2").arg(h).arg(dest->udp_port > 0 ? dest->udp_port : 5004);
	}
	if (dest->type == DEST_TYPE_RECORD_MKV) {
		return dest->mkv_path.empty() ? QString("(No MKV Path)") : QString::fromStdString(dest->mkv_path);
	}
	return dest->custom_decode_video ? QString("Custom Pipeline (Decoded)") : QString("Custom Pipeline");
}

static QString dest_status_string(const GstDestination *dest, int *clientsOut = nullptr)
{
	int clients = get_dest_client_count(dest);
	if (clientsOut) *clientsOut = clients;
	if (!dest || !dest->is_active)
		return QString("Stopped");

	if (dest->type == DEST_TYPE_TCPSERVERSINK || dest->type == DEST_TYPE_RTSP || dest->type == DEST_TYPE_SRT_LISTENER) {
		return QString("Running (%1 client%2)").arg(clients).arg(clients == 1 ? "" : "s");
	}
	if (dest->type == DEST_TYPE_WEBRTC) {
		return QString("Running (%1 viewer%2)").arg(clients).arg(clients == 1 ? "" : "s");
	}
	if (dest->type == DEST_TYPE_RTMP || dest->type == DEST_TYPE_SRT_CALLER) {
		const char *st = get_dest_state_name(dest);
		uint32_t delayMs = get_dest_reconnect_delay_ms(dest);
		if (strcmp(st, "BACKOFF") == 0 && delayMs > 0)
			return QString("Reconnecting (%1 ms)").arg(delayMs);
		return QString::fromLatin1(st);
	}
	return QString("Running");
}

static QJsonObject latency_snap_to_json(const hub_latency_snapshot_t &snap)
{
	QJsonObject obj;
	obj["p50_us"] = (qint64)(snap.p50_ns / 1000ULL);
	obj["p95_us"] = (qint64)(snap.p95_ns / 1000ULL);
	obj["p99_us"] = (qint64)(snap.p99_ns / 1000ULL);
	obj["max_us"] = (qint64)(snap.max_ns / 1000ULL);
	obj["count"] = (qint64)snap.total_count;
	return obj;
}

static void export_dock_status_json()
{
	QJsonArray hubsArray;
	for (const auto &hub : g_master_hubs) {
		QJsonObject hubObj;
		hubObj["name"] = QString::fromStdString(hub->name);
		hubObj["source_type"] = QString::fromStdString(hub->source_type);
		hubObj["source_name"] = QString::fromStdString(hub->source_name);
		hubObj["scene_name"] = QString::fromStdString(hub->scene_name);
		hubObj["capture_method"] = QString::fromStdString(hub->capture_method);
		hubObj["gpu_encoder_type"] = QString::fromStdString(hub->gpu_encoder_type);
		hubObj["video_codec"] = QString::fromStdString(hub->video_codec);
		hubObj["bitrate_kbps"] = hub->bitrate_kbps;
		hubObj["gpu_buffer_slots"] = hub->gpu_buffer_slots;
		hubObj["is_active"] = hub->is_active || is_hub_pipeline_active(hub.get());

		gst_master_pipeline_t *pipe = get_master_pipe_ptr(hub.get());
		if (pipe) {
			gst_master_telemetry_t tel = {};
			gst_master_pipeline_get_telemetry(pipe, &tel);

			QJsonObject telObj;
			telObj["master_video_active"] = tel.master_video_active;
			telObj["master_opus_active"] = tel.master_opus_active;
			telObj["master_aac_active"] = tel.master_aac_active;
			telObj["video_codec"] = QString::fromLatin1(tel.video_codec);
			telObj["video_encoder"] = QString::fromLatin1(tel.video_encoder);
			telObj["aac_encoder"] = QString::fromLatin1(tel.aac_encoder);
			telObj["active_video_subs"] = tel.active_video_subs;
			telObj["active_opus_subs"] = tel.active_opus_subs;
			telObj["active_aac_subs"] = tel.active_aac_subs;

			static const char *kTrackNames[HUB_TRACK_COUNT] = { "video", "opus", "aac" };
			QJsonObject tracksObj;
			for (int t = 0; t < HUB_TRACK_COUNT; t++) {
				QJsonObject tr;
				tr["queue_depth"] = (qint64)tel.queue_depth[t];
				tr["queue_peak"] = (qint64)tel.queue_peak[t];
				tr["queue_drops"] = (qint64)tel.queue_drops[t];
				tr["appsink_dropped_delta"] = (qint64)tel.appsink_dropped_delta[t];
				tr["residence"] = latency_snap_to_json(tel.residence[t]);
				tracksObj[kTrackNames[t]] = tr;
			}
			telObj["tracks"] = tracksObj;
			telObj["enqueue_latency"] = latency_snap_to_json(tel.enqueue_latency);
			telObj["dispatch_latency"] = latency_snap_to_json(tel.dispatch_latency);

			QJsonObject audioDropsObj;
			audioDropsObj["opus"] = (qint64)tel.master_audio_drop_count[HUB_AUDIO_OPUS];
			audioDropsObj["aac"] = (qint64)tel.master_audio_drop_count[HUB_AUDIO_AAC];
			telObj["master_audio_drop_count"] = audioDropsObj;

			QJsonObject audioDropDurObj;
			audioDropDurObj["opus"] = (qint64)tel.dropped_audio_duration_ns[HUB_AUDIO_OPUS];
			audioDropDurObj["aac"] = (qint64)tel.dropped_audio_duration_ns[HUB_AUDIO_AAC];
			telObj["dropped_audio_duration_ns"] = audioDropDurObj;

			telObj["deep_copy_fallback_count"] = (qint64)tel.deep_copy_fallback_count;
			telObj["idr_recovery_count"] = (qint64)tel.idr_recovery_count;
			telObj["time_waiting_for_idr_ms"] = (qint64)tel.time_waiting_for_idr_ms;
			telObj["ps_validation_reject_count"] = (qint64)tel.ps_validation_reject_count;
			telObj["retained_bundles"] = tel.retained_bundles;
			telObj["worker_slots_occupied"] = tel.worker_slots_occupied;
			telObj["hung_worker_count"] = tel.hung_worker_count;
			telObj["teardown_stuck_count"] = (qint64)tel.teardown_stuck_count;
			telObj["teardown_overflow_count"] = (qint64)tel.teardown_overflow_count;
			telObj["max_teardown_ms"] = (qint64)tel.max_teardown_ms;
			telObj["audio_domain_checked"] = tel.audio_domain_checked;
			telObj["audio_domain_offset_ns"] = (qint64)tel.audio_domain_offset_ns;
			hubObj["telemetry"] = telObj;
		}

		QJsonArray destsArray;
		for (const auto &d : hub->destinations) {
			QJsonObject dObj;
			int clients = get_dest_client_count(d.get());
			dObj["name"] = QString::fromStdString(d->name);
			dObj["type"] = QString::fromLatin1(dest_type_label(d->type));
			dObj["enabled"] = d->enabled;
			dObj["autostart"] = d->autostart;
			dObj["is_active"] = d->is_active;
			dObj["state"] = QString::fromLatin1(get_dest_state_name(d.get()));
			dObj["reconnect_delay_ms"] = (qint64)get_dest_reconnect_delay_ms(d.get());
			dObj["clients"] = clients;
			dObj["audio_mode"] = d->audio_mode;
			dObj["enable_audio"] = d->enable_audio;
			dObj["custom_decode_video"] = d->custom_decode_video;
			dObj["rtsp_port"] = QString::fromStdString(d->rtsp_port);
			dObj["rtsp_mount"] = QString::fromStdString(d->rtsp_mount);
			dObj["rtsp_protocols"] = QString::fromStdString(d->rtsp_protocols);
			dObj["webrtc_port"] = QString::fromStdString(d->webrtc_port);
			dObj["custom_pipeline"] = QString::fromStdString(d->custom_pipeline);
			dObj["tcp_host"] = QString::fromStdString(d->tcp_host);
			dObj["tcp_port"] = QString::fromStdString(d->tcp_port);
			dObj["tcp_format"] = QString::fromStdString(d->tcp_format);
			dObj["tcp_clients"] = (d->type == DEST_TYPE_TCPSERVERSINK) ? clients : 0;
			dObj["rtmp_url"] = QString::fromStdString(d->rtmp_url);
			dObj["srt_uri"] = QString::fromStdString(d->srt_uri);
			dObj["srt_latency_ms"] = d->srt_latency_ms;
			dObj["udp_host"] = QString::fromStdString(d->udp_host);
			dObj["udp_port"] = d->udp_port;
			dObj["mkv_path"] = QString::fromStdString(d->mkv_path);
			destsArray.append(dObj);
		}
		hubObj["destinations"] = destsArray;
		hubsArray.append(hubObj);
	}

	QJsonObject rootObj;
	rootObj["timestamp"] = QDateTime::currentDateTime().toString(Qt::ISODate);
	rootObj["master_hubs"] = hubsArray;

	QFile file(QDir::tempPath() + "/obs_gstreamer_hubs.json");
	if (file.open(QIODevice::WriteOnly)) {
		file.write(QJsonDocument(rootObj).toJson(QJsonDocument::Indented));
		file.close();
	}
}

static std::string read_data_string(obs_data_t *data, const char *key, const char *fallback = "")
{
	const char *value = obs_data_get_string(data, key);
	return value ? value : fallback;
}

static void save_dock_config(obs_data_t *save_data)
{
	obs_data_array_t *hubsArray = obs_data_array_create();
	for (const auto &hub : g_master_hubs) {
		obs_data_t *hubObj = obs_data_create();
		obs_data_set_string(hubObj, "name", hub->name.c_str());
		obs_data_set_string(hubObj, "source_type", hub->source_type.c_str());
		obs_data_set_string(hubObj, "source_name", hub->source_name.c_str());
		obs_data_set_string(hubObj, "scene_name", hub->scene_name.c_str());
		obs_data_set_string(hubObj, "capture_method", hub->capture_method.c_str());
		obs_data_set_string(hubObj, "gpu_encoder_type", hub->gpu_encoder_type.c_str());
		obs_data_set_string(hubObj, "video_codec", hub->video_codec.c_str());
		obs_data_set_int(hubObj, "bitrate_kbps", hub->bitrate_kbps);
		obs_data_set_int(hubObj, "keyint_sec", hub->keyint_sec);
		obs_data_set_int(hubObj, "gpu_buffer_slots", hub->gpu_buffer_slots);
		obs_data_set_string(hubObj, "master_pipeline", hub->master_pipeline.c_str());

		obs_data_array_t *destsArray = obs_data_array_create();
		for (const auto &d : hub->destinations) {
			obs_data_t *dObj = obs_data_create();
			obs_data_set_string(dObj, "name", d->name.c_str());
			obs_data_set_int(dObj, "type", (int)d->type);
			obs_data_set_bool(dObj, "enabled", d->enabled);
			obs_data_set_bool(dObj, "autostart", d->autostart);
			obs_data_set_string(dObj, "rtsp_port", d->rtsp_port.c_str());
			obs_data_set_string(dObj, "rtsp_mount", d->rtsp_mount.c_str());
			obs_data_set_string(dObj, "rtsp_pipeline", d->rtsp_pipeline.c_str());
			obs_data_set_string(dObj, "rtsp_protocols", d->rtsp_protocols.c_str());
			obs_data_set_string(dObj, "webrtc_port", d->webrtc_port.c_str());
			obs_data_set_string(dObj, "webrtc_stun", d->webrtc_stun.c_str());
			obs_data_set_string(dObj, "webrtc_turn", d->webrtc_turn.c_str());
			obs_data_set_string(dObj, "custom_pipeline", d->custom_pipeline.c_str());
			obs_data_set_string(dObj, "tcp_host", d->tcp_host.c_str());
			obs_data_set_string(dObj, "tcp_port", d->tcp_port.c_str());
			obs_data_set_string(dObj, "tcp_format", d->tcp_format.c_str());
			obs_data_set_int(dObj, "audio_mode", d->audio_mode);
			obs_data_set_bool(dObj, "enable_audio", d->enable_audio);
			obs_data_set_bool(dObj, "custom_decode_video", d->custom_decode_video);
			obs_data_set_string(dObj, "rtmp_url", d->rtmp_url.c_str());
			obs_data_set_string(dObj, "srt_uri", d->srt_uri.c_str());
			obs_data_set_int(dObj, "srt_latency_ms", d->srt_latency_ms);
			obs_data_set_string(dObj, "udp_host", d->udp_host.c_str());
			obs_data_set_int(dObj, "udp_port", d->udp_port);
			obs_data_set_string(dObj, "mkv_path", d->mkv_path.c_str());
			obs_data_array_push_back(destsArray, dObj);
			obs_data_release(dObj);
		}
		obs_data_set_array(hubObj, "destinations", destsArray);
		obs_data_array_push_back(hubsArray, hubObj);
		obs_data_array_release(destsArray);
		obs_data_release(hubObj);
	}

	obs_data_t *dock_data = obs_data_create();
	obs_data_set_array(dock_data, "master_hubs", hubsArray);
	obs_data_set_obj(save_data, "gstreamer-master-pipeline-dock", dock_data);
	obs_data_release(dock_data);
	obs_data_array_release(hubsArray);
}

static void load_dock_config(obs_data_t *save_data)
{
	for (auto &hub : g_master_hubs) {
		for (auto &dest : hub->destinations)
			stop_destination(hub.get(), dest.get());
	}
	g_master_hubs.clear();

	obs_data_t *dock_data = obs_data_get_obj(save_data, "gstreamer-master-pipeline-dock");
	if (!dock_data)
		return;

	obs_data_array_t *hubsArray = obs_data_get_array(dock_data, "master_hubs");
	obs_data_release(dock_data);
	if (!hubsArray)
		return;

	const size_t hub_count = obs_data_array_count(hubsArray);
	for (size_t i = 0; i < hub_count; i++) {
		obs_data_t *hubObj = obs_data_array_item(hubsArray, i);
		if (!hubObj)
			continue;
		auto hub = std::make_shared<GstMasterHub>();
		hub->name = read_data_string(hubObj, "name", "Master Hub");
		if (hub->name.empty())
			hub->name = "Master Hub";
		hub->source_type = read_data_string(hubObj, "source_type", "Program Output");
		hub->source_name = read_data_string(hubObj, "source_name");
		hub->scene_name = read_data_string(hubObj, "scene_name");
		hub->capture_method = read_data_string(hubObj, "capture_method", "Render Callback (GPU Direct Texture)");
		hub->gpu_encoder_type = read_data_string(hubObj, "gpu_encoder_type", "auto");
		hub->video_codec = read_data_string(hubObj, "video_codec", "h264");
		hub->bitrate_kbps = obs_data_has_user_value(hubObj, "bitrate_kbps")
			? (int)obs_data_get_int(hubObj, "bitrate_kbps")
			: 4000;
		hub->keyint_sec = obs_data_has_user_value(hubObj, "keyint_sec")
			? (int)obs_data_get_int(hubObj, "keyint_sec")
			: 1;
		int gpu_slots = obs_data_has_user_value(hubObj, "gpu_buffer_slots")
			? (int)obs_data_get_int(hubObj, "gpu_buffer_slots")
			: GST_MASTER_DEFAULT_GPU_SLOTS;
		if (gpu_slots < 1) gpu_slots = 1;
		if (gpu_slots > GST_MASTER_MAX_GPU_SLOTS) gpu_slots = GST_MASTER_MAX_GPU_SLOTS;
		hub->gpu_buffer_slots = gpu_slots;
		hub->master_pipeline = read_data_string(hubObj, "master_pipeline");

		obs_data_array_t *destsArray = obs_data_get_array(hubObj, "destinations");
		if (destsArray) {
			const size_t dest_count = obs_data_array_count(destsArray);
			for (size_t j = 0; j < dest_count; j++) {
				obs_data_t *dObj = obs_data_array_item(destsArray, j);
				if (!dObj)
					continue;
				auto dest = std::make_shared<GstDestination>();
				dest->name = read_data_string(dObj, "name", "Destination");
				if (dest->name.empty())
					dest->name = "Destination";
				const int type = (int)obs_data_get_int(dObj, "type");
				dest->type = (type >= DEST_TYPE_RTSP && type <= DEST_TYPE_RECORD_MKV)
					? (DestinationType)type
					: DEST_TYPE_RTSP;
				dest->enabled = obs_data_has_user_value(dObj, "enabled")
					? obs_data_get_bool(dObj, "enabled")
					: true;
				dest->autostart = obs_data_get_bool(dObj, "autostart");
				dest->audio_mode = obs_data_has_user_value(dObj, "audio_mode")
					? (int)obs_data_get_int(dObj, "audio_mode")
					: HUB_SUB_AUDIO_AAC;
				dest->enable_audio = obs_data_has_user_value(dObj, "enable_audio")
					? obs_data_get_bool(dObj, "enable_audio")
					: true;
				dest->custom_decode_video = obs_data_get_bool(dObj, "custom_decode_video");
				dest->rtsp_port = read_data_string(dObj, "rtsp_port", "8554");
				dest->rtsp_mount = read_data_string(dObj, "rtsp_mount", "/live");
				dest->rtsp_pipeline = read_data_string(dObj, "rtsp_pipeline", DEFAULT_RTSP_PIPELINE);
				dest->rtsp_protocols = read_data_string(dObj, "rtsp_protocols", "tcp");
				dest->webrtc_port = read_data_string(dObj, "webrtc_port", "8888");
				dest->webrtc_stun = read_data_string(dObj, "webrtc_stun");
				dest->webrtc_turn = read_data_string(dObj, "webrtc_turn");
				dest->custom_pipeline = read_data_string(dObj, "custom_pipeline", "autovideosink sync=false");
				dest->tcp_host = read_data_string(dObj, "tcp_host", "0.0.0.0");
				dest->tcp_port = read_data_string(dObj, "tcp_port", "5000");
				dest->tcp_format = read_data_string(dObj, "tcp_format", "gdp");
				dest->rtmp_url = read_data_string(dObj, "rtmp_url");
				dest->srt_uri = read_data_string(dObj, "srt_uri",
					dest->type == DEST_TYPE_SRT_CALLER
						? "srt://127.0.0.1:9000?mode=caller"
						: "srt://0.0.0.0:9000?mode=listener");
				dest->srt_latency_ms = obs_data_has_user_value(dObj, "srt_latency_ms")
					? (int)obs_data_get_int(dObj, "srt_latency_ms")
					: 120;
				dest->udp_host = read_data_string(dObj, "udp_host", "239.255.0.1");
				dest->udp_port = obs_data_has_user_value(dObj, "udp_port")
					? (int)obs_data_get_int(dObj, "udp_port")
					: 5004;
				dest->mkv_path = read_data_string(dObj, "mkv_path");

				hub->destinations.push_back(dest);
				obs_data_release(dObj);
			}
			obs_data_array_release(destsArray);
		}

		g_master_hubs.push_back(hub);
		obs_data_release(hubObj);
	}
	obs_data_array_release(hubsArray);
}

/* --------------------------------------------------------------------------
 * OBS Scene / Source Enumeration Helpers
 * -------------------------------------------------------------------------- */
static std::vector<std::string> get_obs_scene_names()
{
	std::vector<std::string> scenes;
	struct obs_frontend_source_list list = {};
	obs_frontend_get_scenes(&list);
	for (size_t i = 0; i < list.sources.num; i++) {
		obs_source_t *src = list.sources.array[i];
		if (src) {
			const char *name = obs_source_get_name(src);
			if (name && name[0])
				scenes.push_back(name);
		}
	}
	obs_frontend_source_list_free(&list);
	return scenes;
}

static bool enum_source_cb(void *param, obs_source_t *source)
{
	auto *sources = static_cast<std::vector<std::string> *>(param);
	if (source) {
		const char *name = obs_source_get_name(source);
		if (name && name[0])
			sources->push_back(name);
	}
	return true;
}

static std::vector<std::string> get_obs_source_names()
{
	std::vector<std::string> sources;
	obs_enum_sources(enum_source_cb, &sources);
	return sources;
}

/* --------------------------------------------------------------------------
 * Destination Control Helpers
 * -------------------------------------------------------------------------- */
static void cleanup_unused_master_pipeline(GstMasterHub *hub)
{
	if (!hub)
		return;

	bool any_active = false;
	for (const auto &d : hub->destinations) {
		if (d->is_active) {
			any_active = true;
			break;
		}
	}

	if (!any_active && is_hub_pipeline_active(hub)) {
		blog(LOG_INFO, "[obs-gstreamer-dock] All destinations stopped: tearing down master pipeline for '%s'",
			hub->name.c_str());
		if (hub->active_render_cb) {
			gst_render_callback_destroy(hub->active_render_cb);
			hub->active_render_cb = nullptr;
		}
		if (hub->active_encoder_cb) {
			gst_encoder_callback_destroy(hub->active_encoder_cb);
			hub->active_encoder_cb = nullptr;
		}
		if (hub->active_output_cb) {
			gst_output_callback_destroy(hub->active_output_cb);
			hub->active_output_cb = nullptr;
		}
		if (hub->active_filter_cb) {
			gst_filter_callback_destroy(hub->active_filter_cb);
			hub->active_filter_cb = nullptr;
		}
	}
}

static void stop_destination(GstMasterHub *hub, GstDestination *dest)
{
	if (!dest->is_active)
		return;

	if (dest->type == DEST_TYPE_RTSP && dest->rtsp_branch) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Stopping RTSP branch (%s:%s)",
			dest->rtsp_port.c_str(), dest->rtsp_mount.c_str());
		gst_render_hub_stop_branch(dest->rtsp_branch);
		dest->rtsp_branch = nullptr;
	} else if (dest->type == DEST_TYPE_WEBRTC && dest->webrtc_branch) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Stopping WebRTC branch (port: %s)",
			dest->webrtc_port.c_str());
		gst_webrtc_branch_stop(dest->webrtc_branch);
		dest->webrtc_branch = nullptr;
	} else if (dest->type == DEST_TYPE_CUSTOM && dest->custom_branch) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Stopping Custom pipeline branch ('%s')",
			dest->name.c_str());
		gst_render_hub_stop_branch(dest->custom_branch);
		dest->custom_branch = nullptr;
	} else if (dest->type == DEST_TYPE_TCPSERVERSINK && dest->tcp_branch) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Stopping TCP server branch (%s:%s)",
			dest->tcp_host.c_str(), dest->tcp_port.c_str());
		gst_render_hub_stop_branch(dest->tcp_branch);
		dest->tcp_branch = nullptr;
	} else if (dest->type == DEST_TYPE_RTMP && dest->rtmp_branch) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Stopping RTMP push branch ('%s')",
			dest->name.c_str());
		gst_render_hub_stop_branch(dest->rtmp_branch);
		dest->rtmp_branch = nullptr;
	} else if (dest->type == DEST_TYPE_SRT_LISTENER && dest->srt_listener_branch) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Stopping SRT listener branch ('%s')",
			dest->name.c_str());
		gst_render_hub_stop_branch(dest->srt_listener_branch);
		dest->srt_listener_branch = nullptr;
	} else if (dest->type == DEST_TYPE_SRT_CALLER && dest->srt_caller_branch) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Stopping SRT caller branch ('%s')",
			dest->name.c_str());
		gst_render_hub_stop_branch(dest->srt_caller_branch);
		dest->srt_caller_branch = nullptr;
	} else if (dest->type == DEST_TYPE_UDP_TS && dest->udp_branch) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Stopping UDP/Multicast TS branch ('%s')",
			dest->name.c_str());
		gst_render_hub_stop_branch(dest->udp_branch);
		dest->udp_branch = nullptr;
	} else if (dest->type == DEST_TYPE_RECORD_MKV && dest->mkv_branch) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Stopping Local Record MKV branch ('%s')",
			dest->name.c_str());
		gst_render_hub_stop_branch(dest->mkv_branch);
		dest->mkv_branch = nullptr;
	}

	dest->is_active = false;
	cleanup_unused_master_pipeline(hub);
	export_dock_status_json();
}

static gst_master_pipeline_t *ensure_master_pipeline(GstMasterHub *hub)
{
	if (hub->active_render_cb)
		return gst_render_callback_get_pipeline(hub->active_render_cb);
	if (hub->active_encoder_cb)
		return gst_encoder_callback_get_pipeline(hub->active_encoder_cb);
	if (hub->active_output_cb)
		return gst_output_callback_get_pipeline(hub->active_output_cb);
	if (hub->active_filter_cb)
		return gst_filter_callback_get_pipeline(hub->active_filter_cb);

	gst_source_type_t stype = GST_SOURCE_MAIN_OUTPUT;
	if (hub->source_type == "Scene")
		stype = GST_SOURCE_SCENE;
	else if (hub->source_type == "Source")
		stype = GST_SOURCE_SOURCE;

	struct obs_video_info ovi = {};
	obs_get_video_info(&ovi);
	uint32_t fps_num = ovi.fps_num ? ovi.fps_num : 60;
	uint32_t fps_den = ovi.fps_den ? ovi.fps_den : 1;

	const char *target_scene = hub->scene_name.c_str();
	const char *target_source = hub->source_name.c_str();
	const char *custom_pipe = hub->master_pipeline.c_str();
	const char *encoder_type = hub->gpu_encoder_type.c_str();

	blog(LOG_INFO, "[obs-gstreamer-dock] Starting Master Pipeline for '%s' (method='%s', encoder=%s, bitrate=%d kbps)",
		hub->name.c_str(), hub->capture_method.c_str(), encoder_type, hub->bitrate_kbps);

	gst_master_pipeline_t *pipe = nullptr;
	if (hub->capture_method == "Encoder Callback (GPU Hardware Texture Encoder)") {
		hub->active_encoder_cb = gst_encoder_callback_create(
			stype, target_scene, target_source, custom_pipe, encoder_type, hub->video_codec.c_str(),
			hub->bitrate_kbps, hub->keyint_sec, fps_num, fps_den
		);
		if (hub->active_encoder_cb)
			pipe = gst_encoder_callback_get_pipeline(hub->active_encoder_cb);
	} else if (hub->capture_method == "Filter Callback (Source Video Filter Tap)") {
		hub->active_filter_cb = gst_filter_callback_create(
			stype, target_scene, target_source, custom_pipe, encoder_type, hub->video_codec.c_str(),
			hub->bitrate_kbps, hub->keyint_sec, fps_num, fps_den
		);
		if (hub->active_filter_cb)
			pipe = gst_filter_callback_get_pipeline(hub->active_filter_cb);
	} else if (hub->capture_method == "Output Callback (Raw Video/Audio Frames)") {
		hub->active_output_cb = gst_output_callback_create(
			stype, target_scene, target_source, custom_pipe, encoder_type, hub->video_codec.c_str(),
			hub->bitrate_kbps, hub->keyint_sec, fps_num, fps_den
		);
		if (hub->active_output_cb)
			pipe = gst_output_callback_get_pipeline(hub->active_output_cb);
	} else {
		/* Default: Render Callback (GPU Direct Texture) */
		hub->active_render_cb = gst_render_callback_create(
			stype, target_scene, target_source, custom_pipe, encoder_type, hub->video_codec.c_str(),
			hub->bitrate_kbps, hub->keyint_sec, fps_num, fps_den
		);
		if (hub->active_render_cb)
			pipe = gst_render_callback_get_pipeline(hub->active_render_cb);
	}

	if (pipe) {
		gst_master_pipeline_set_gpu_buffer_slots(pipe, hub->gpu_buffer_slots);
		return pipe;
	}

	blog(LOG_ERROR, "[obs-gstreamer-dock] Failed to create Master Pipeline callback for '%s'", hub->name.c_str());
	return nullptr;
}

static bool start_destination(GstMasterHub *hub, GstDestination *dest)
{
	if (g_exiting)
		return false;

	stop_destination(hub, dest);

	gst_master_pipeline_t *master_pipe = ensure_master_pipeline(hub);
	if (!master_pipe) {
		blog(LOG_ERROR, "[obs-gstreamer-dock] Master pipeline object is NULL");
		return false;
	}

	std::string effective_codec = hub->video_codec;
	std::string effective_enc = hub->gpu_encoder_type;
	if (effective_enc == "auto") {
		const char *sel = gst_master_pipeline_select_encoder("auto", effective_codec.c_str(), true);
		if (sel) effective_enc = sel;
	}

	if (dest->type == DEST_TYPE_RTSP) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Starting RTSP destination on port %s%s linked to master pipeline '%s' (codec=%s)...",
			dest->rtsp_port.c_str(), dest->rtsp_mount.c_str(), hub->name.c_str(), effective_codec.c_str());

		dest->rtsp_branch = gst_rtsp_branch_start_ex(
			master_pipe,
			dest->name.c_str(),
			dest->rtsp_port.c_str(),
			dest->rtsp_mount.c_str(),
			effective_enc.c_str(),
			dest->rtsp_pipeline.c_str(),
			dest->rtsp_protocols.c_str(),
			(hub_sub_audio_mode_t)dest->audio_mode
		);

		if (!dest->rtsp_branch) {
			blog(LOG_ERROR, "[obs-gstreamer-dock] Failed to start RTSP branch");
			cleanup_unused_master_pipeline(hub);
			return false;
		}
		dest->is_active = true;
		export_dock_status_json();

		schedule_rtsp_source_refresh(dest->rtsp_port, dest->rtsp_mount);

		return true;
	} else if (dest->type == DEST_TYPE_WEBRTC) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Starting WebRTC destination on port %s linked to master pipeline '%s' (codec=%s)...",
			dest->webrtc_port.c_str(), hub->name.c_str(), effective_codec.c_str());

		dest->webrtc_branch = gst_webrtc_branch_start(
			master_pipe,
			dest->name.c_str(),
			dest->webrtc_port.c_str(),
			dest->webrtc_stun.c_str(),
			dest->webrtc_turn.c_str(),
			effective_enc.c_str()
		);

		if (!dest->webrtc_branch) {
			blog(LOG_ERROR, "[obs-gstreamer-dock] Failed to start WebRTC branch");
			cleanup_unused_master_pipeline(hub);
			return false;
		}
		dest->is_active = true;
		blog(LOG_INFO, "[obs-gstreamer-dock] WebRTC branch active on port %s", dest->webrtc_port.c_str());
		export_dock_status_json();
		return true;
	} else if (dest->type == DEST_TYPE_CUSTOM) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Starting Custom pipeline destination '%s' linked to master pipeline '%s' (decode=%d)...",
			dest->name.c_str(), hub->name.c_str(), dest->custom_decode_video ? 1 : 0);

		dest->custom_branch = gst_custom_branch_start_ex(
			master_pipe,
			dest->name.c_str(),
			hub->gpu_encoder_type.c_str(),
			dest->custom_pipeline.empty() ? "autovideosink sync=false" : dest->custom_pipeline.c_str(),
			dest->custom_decode_video
		);

		if (!dest->custom_branch) {
			blog(LOG_ERROR, "[obs-gstreamer-dock] Failed to start Custom pipeline branch");
			cleanup_unused_master_pipeline(hub);
			return false;
		}
		dest->is_active = true;
		blog(LOG_INFO, "[obs-gstreamer-dock] Custom pipeline branch '%s' active", dest->name.c_str());
		export_dock_status_json();
		return true;
	} else if (dest->type == DEST_TYPE_TCPSERVERSINK) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Starting TCP server destination on %s:%s (format=%s, codec=%s) linked to master pipeline '%s'...",
			dest->tcp_host.c_str(), dest->tcp_port.c_str(), dest->tcp_format.c_str(),
			effective_codec.c_str(), hub->name.c_str());

		dest->tcp_branch = gst_tcp_branch_start(
			master_pipe,
			dest->name.c_str(),
			dest->tcp_host.c_str(),
			dest->tcp_port.c_str(),
			effective_enc.c_str(),
			dest->tcp_format.c_str()
		);

		if (!dest->tcp_branch) {
			blog(LOG_ERROR, "[obs-gstreamer-dock] Failed to start TCP server branch");
			cleanup_unused_master_pipeline(hub);
			return false;
		}
		dest->is_active = true;
		blog(LOG_INFO, "[obs-gstreamer-dock] TCP server branch '%s' active on %s:%s",
			dest->name.c_str(), dest->tcp_host.c_str(), dest->tcp_port.c_str());
		export_dock_status_json();
		return true;
	} else if (dest->type == DEST_TYPE_RTMP) {
		if (gst_master_pipeline_is_h265(master_pipe)) {
			blog(LOG_ERROR, "[obs-gstreamer-dock] RTMP Push '%s' rejected: RTMP only supports H.264 (master codec is H.265)",
				dest->name.c_str());
			cleanup_unused_master_pipeline(hub);
			return false;
		}
		blog(LOG_INFO, "[obs-gstreamer-dock] Starting RTMP Push destination '%s' -> %s (audio=%d)...",
			dest->name.c_str(), dest->rtmp_url.c_str(), dest->enable_audio ? 1 : 0);

		dest->rtmp_branch = gst_rtmp_branch_start(
			master_pipe,
			dest->name.c_str(),
			dest->rtmp_url.c_str(),
			dest->enable_audio
		);
		if (!dest->rtmp_branch) {
			blog(LOG_ERROR, "[obs-gstreamer-dock] Failed to start RTMP Push branch");
			cleanup_unused_master_pipeline(hub);
			return false;
		}
		dest->is_active = true;
		export_dock_status_json();
		return true;
	} else if (dest->type == DEST_TYPE_SRT_LISTENER) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Starting SRT Listener destination '%s' (%s, latency=%d ms, audio=%d)...",
			dest->name.c_str(), dest->srt_uri.c_str(), dest->srt_latency_ms, dest->enable_audio ? 1 : 0);

		dest->srt_listener_branch = gst_srt_listener_branch_start(
			master_pipe,
			dest->name.c_str(),
			dest->srt_uri.c_str(),
			dest->srt_latency_ms,
			dest->enable_audio
		);
		if (!dest->srt_listener_branch) {
			blog(LOG_ERROR, "[obs-gstreamer-dock] Failed to start SRT Listener branch");
			cleanup_unused_master_pipeline(hub);
			return false;
		}
		dest->is_active = true;
		export_dock_status_json();
		return true;
	} else if (dest->type == DEST_TYPE_SRT_CALLER) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Starting SRT Caller destination '%s' (%s, latency=%d ms, audio=%d)...",
			dest->name.c_str(), dest->srt_uri.c_str(), dest->srt_latency_ms, dest->enable_audio ? 1 : 0);

		dest->srt_caller_branch = gst_srt_caller_branch_start(
			master_pipe,
			dest->name.c_str(),
			dest->srt_uri.c_str(),
			dest->srt_latency_ms,
			dest->enable_audio
		);
		if (!dest->srt_caller_branch) {
			blog(LOG_ERROR, "[obs-gstreamer-dock] Failed to start SRT Caller branch");
			cleanup_unused_master_pipeline(hub);
			return false;
		}
		dest->is_active = true;
		export_dock_status_json();
		return true;
	} else if (dest->type == DEST_TYPE_UDP_TS) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Starting UDP/Multicast TS destination '%s' (%s:%d, audio=%d)...",
			dest->name.c_str(), dest->udp_host.c_str(), dest->udp_port, dest->enable_audio ? 1 : 0);

		dest->udp_branch = gst_udp_ts_branch_start(
			master_pipe,
			dest->name.c_str(),
			dest->udp_host.c_str(),
			dest->udp_port,
			dest->enable_audio
		);
		if (!dest->udp_branch) {
			blog(LOG_ERROR, "[obs-gstreamer-dock] Failed to start UDP/Multicast TS branch");
			cleanup_unused_master_pipeline(hub);
			return false;
		}
		dest->is_active = true;
		export_dock_status_json();
		return true;
	} else if (dest->type == DEST_TYPE_RECORD_MKV) {
		blog(LOG_INFO, "[obs-gstreamer-dock] Starting Local Record MKV destination '%s' -> %s (audio_mode=%d)...",
			dest->name.c_str(), dest->mkv_path.c_str(), dest->audio_mode);

		dest->mkv_branch = gst_record_mkv_branch_start(
			master_pipe,
			dest->name.c_str(),
			dest->mkv_path.c_str(),
			(hub_sub_audio_mode_t)dest->audio_mode
		);
		if (!dest->mkv_branch) {
			blog(LOG_ERROR, "[obs-gstreamer-dock] Failed to start Local Record MKV branch");
			cleanup_unused_master_pipeline(hub);
			return false;
		}
		dest->is_active = true;
		export_dock_status_json();
		return true;
	}

	cleanup_unused_master_pipeline(hub);
	return false;
}

/* --------------------------------------------------------------------------
 * Helper Widget: Collapsible Section
 * -------------------------------------------------------------------------- */
class CollapsibleSection : public QWidget {
public:
	CollapsibleSection(const QString &title, bool startsExpanded = true, QWidget *parent = nullptr)
		: QWidget(parent), m_title(title), m_isExpanded(startsExpanded)
	{
		QVBoxLayout *root = new QVBoxLayout(this);
		root->setContentsMargins(0, 0, 0, 0);
		root->setSpacing(0);

		m_headerBtn = new QPushButton(this);
		m_headerBtn->setCheckable(true);
		m_headerBtn->setChecked(startsExpanded);
		m_headerBtn->setCursor(Qt::PointingHandCursor);
		m_headerBtn->setStyleSheet(
			"QPushButton {"
			"  text-align: left;"
			"  padding: 8px 12px;"
			"  font-weight: bold;"
			"  font-size: 12px;"
			"  color: #e2e8f0;"
			"  background-color: #20232c;"
			"  border: 1px solid #353a47;"
			"  border-radius: 4px;"
			"}"
			"QPushButton:hover {"
			"  background-color: #282c38;"
			"  border-color: #4f5669;"
			"  color: #ffffff;"
			"}"
			"QPushButton:checked {"
			"  border-bottom-left-radius: 0px;"
			"  border-bottom-right-radius: 0px;"
			"}"
		);
		updateHeader();

		m_contentWidget = new QWidget(this);
		m_contentWidget->setObjectName("CollapsibleContent");
		m_contentWidget->setStyleSheet(
			"QWidget#CollapsibleContent {"
			"  background-color: #161820;"
			"  border: 1px solid #353a47;"
			"  border-top: none;"
			"  border-bottom-left-radius: 4px;"
			"  border-bottom-right-radius: 4px;"
			"}"
		);
		m_contentWidget->setVisible(startsExpanded);

		root->addWidget(m_headerBtn);
		root->addWidget(m_contentWidget);

		connect(m_headerBtn, &QPushButton::clicked, [this](bool) {
			toggle();
		});
	}

	void setContentLayout(QLayout *layout)
	{
		m_contentWidget->setLayout(layout);
	}

	void toggle()
	{
		m_isExpanded = !m_isExpanded;
		m_contentWidget->setVisible(m_isExpanded);
		m_headerBtn->setChecked(m_isExpanded);
		updateHeader();
	}

	bool isExpanded() const { return m_isExpanded; }
	QWidget *contentWidget() const { return m_contentWidget; }

private:
	void updateHeader()
	{
		QString arrow = m_isExpanded ? "▾  " : "▸  ";
		m_headerBtn->setText(arrow + m_title);
	}

	QString m_title;
	bool m_isExpanded;
	QPushButton *m_headerBtn;
	QWidget *m_contentWidget;
};

/* --------------------------------------------------------------------------
 * Dialog: Edit Individual Destination Properties
 * -------------------------------------------------------------------------- */
class GstDestinationDetailDialog : public QDialog {
public:
	GstDestinationDetailDialog(std::shared_ptr<GstDestination> dest, QWidget *parent = nullptr, const std::string &videoCodec = "h264")
		: QDialog(parent), m_dest(dest), m_videoCodec(videoCodec)
	{
		setWindowTitle(QString("Edit Destination: %1").arg(QString::fromStdString(dest->name)));
		resize(500, 320);

		QVBoxLayout *layout = new QVBoxLayout(this);
		layout->setContentsMargins(14, 14, 14, 14);
		layout->setSpacing(10);

		QFormLayout *form = new QFormLayout();
		form->setSpacing(8);
		form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);

		m_nameEdit = new QLineEdit(QString::fromStdString(dest->name), this);
		form->addRow("Destination Name:", m_nameEdit);

		m_typeCombo = new QComboBox(this);
		m_typeCombo->addItem("RTSP Stream", DEST_TYPE_RTSP);
		m_typeCombo->addItem("WebRTC (WHEP)", DEST_TYPE_WEBRTC);
		m_typeCombo->addItem("Custom Pipeline Sink", DEST_TYPE_CUSTOM);
		m_typeCombo->addItem("TCP Server (tcpserversink)", DEST_TYPE_TCPSERVERSINK);
		m_typeCombo->addItem("RTMP Push (H.264 Only)", DEST_TYPE_RTMP);
		m_typeCombo->addItem("SRT Listener (MPEG-TS)", DEST_TYPE_SRT_LISTENER);
		m_typeCombo->addItem("SRT Caller (MPEG-TS)", DEST_TYPE_SRT_CALLER);
		m_typeCombo->addItem("UDP / Multicast TS", DEST_TYPE_UDP_TS);
		m_typeCombo->addItem("Local Record (MKV)", DEST_TYPE_RECORD_MKV);
		int typeIdx = m_typeCombo->findData((int)dest->type);
		if (typeIdx >= 0) m_typeCombo->setCurrentIndex(typeIdx);
		form->addRow("Type:", m_typeCombo);

		m_autostartCheck = new QCheckBox("Auto-start when OBS launches", this);
		m_autostartCheck->setChecked(dest->autostart);
		form->addRow("Autostart:", m_autostartCheck);

		/* Stacked Widget for Type-Specific Settings to eliminate empty space */
		m_typeStack = new QStackedWidget(this);

		/* RTSP Section */
		m_rtspGroup = new QGroupBox("RTSP Server Settings", this);
		QFormLayout *rtspForm = new QFormLayout(m_rtspGroup);
		rtspForm->setSpacing(8);
		rtspForm->setContentsMargins(10, 8, 10, 8);
		rtspForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
		m_rtspPortEdit = new QLineEdit(QString::fromStdString(dest->rtsp_port), this);
		m_rtspMountEdit = new QLineEdit(QString::fromStdString(dest->rtsp_mount), this);
		m_rtspProtoCombo = new QComboBox(this);
		m_rtspProtoCombo->addItem("Auto", "all");
		m_rtspProtoCombo->addItem("TCP Only", "tcp");
		m_rtspProtoCombo->addItem("UDP Only", "udp");
		int protoIdx = m_rtspProtoCombo->findData(QString::fromStdString(dest->rtsp_protocols));
		if (protoIdx >= 0) m_rtspProtoCombo->setCurrentIndex(protoIdx);
		m_rtspPipeEdit = new QLineEdit(QString::fromStdString(dest->rtsp_pipeline), this);
		m_rtspAudioCombo = new QComboBox(this);
		m_rtspAudioCombo->addItem("AAC (Default)", HUB_SUB_AUDIO_AAC);
		m_rtspAudioCombo->addItem("Opus", HUB_SUB_AUDIO_OPUS);
		m_rtspAudioCombo->addItem("Video Only (No Audio)", HUB_SUB_AUDIO_NONE);
		int rtspAudioIdx = m_rtspAudioCombo->findData(dest->audio_mode);
		if (rtspAudioIdx >= 0) m_rtspAudioCombo->setCurrentIndex(rtspAudioIdx);
		rtspForm->addRow("RTSP Port:", m_rtspPortEdit);
		rtspForm->addRow("Mount Path:", m_rtspMountEdit);
		rtspForm->addRow("Transport Protocol:", m_rtspProtoCombo);
		rtspForm->addRow("Audio Track:", m_rtspAudioCombo);
		rtspForm->addRow("Payloader Pipeline:", m_rtspPipeEdit);

		QHBoxLayout *urlLayout = new QHBoxLayout();
		m_rtspUrlDisplay = new QLineEdit(this);
		m_rtspUrlDisplay->setReadOnly(true);
		m_rtspUrlDisplay->setStyleSheet("background-color: #1e222b; color: #38bdf8; font-weight: bold; padding: 4px; border-radius: 3px; border: 1px solid #334155;");
		QPushButton *btnCopyUrl = new QPushButton("Copy URL", this);
		btnCopyUrl->setToolTip("Copy exact RTSP stream URL to clipboard (clean, no spaces)");
		QPushButton *btnCopyPipe = new QPushButton("Copy OBS Source Pipeline", this);
		btnCopyPipe->setToolTip("Copy complete ready-to-paste GStreamer Source pipeline for OBS");
		urlLayout->addWidget(m_rtspUrlDisplay, 1);
		urlLayout->addWidget(btnCopyUrl);
		urlLayout->addWidget(btnCopyPipe);
		rtspForm->addRow("Client URL:", urlLayout);

		auto updateRtspUrl = [this]() {
			QString p = m_rtspPortEdit->text().trimmed();
			if (p.isEmpty()) p = "8554";
			QString m = m_rtspMountEdit->text().trimmed();
			if (m.isEmpty()) m = "/live";
			if (!m.startsWith('/')) m.prepend('/');
			m_rtspUrlDisplay->setText(QString("rtsp://127.0.0.1:%1%2").arg(p, m));
		};
		connect(m_rtspPortEdit, &QLineEdit::textChanged, updateRtspUrl);
		connect(m_rtspMountEdit, &QLineEdit::textChanged, updateRtspUrl);
		updateRtspUrl();

		connect(btnCopyUrl, &QPushButton::clicked, [this]() {
			QString u = m_rtspUrlDisplay->text().trimmed();
			QGuiApplication::clipboard()->setText(u);
		});
		connect(btnCopyPipe, &QPushButton::clicked, [this]() {
			QString u = m_rtspUrlDisplay->text().trimmed();
			bool isH265 = (m_videoCodec == "h265");
			QString depay = isH265 ? "rtph265depay ! h265parse" : "rtph264depay ! h264parse";
#ifdef _WIN32
			QString dec = isH265 ? "d3d11h265dec" : "d3d11h264dec";
#else
			QString dec = "decodebin";
#endif
			QString pipe = QString("rtspsrc location=\"%1\" latency=0 buffer-mode=none ! %2 ! %3 ! video.").arg(u, depay, dec);
			QGuiApplication::clipboard()->setText(pipe);
		});

		m_typeStack->addWidget(m_rtspGroup);

		/* WebRTC Section */
		m_webrtcGroup = new QGroupBox("WebRTC WHEP Settings", this);
		QFormLayout *webrtcForm = new QFormLayout(m_webrtcGroup);
		webrtcForm->setSpacing(8);
		webrtcForm->setContentsMargins(10, 8, 10, 8);
		webrtcForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
		m_webrtcPortEdit = new QLineEdit(QString::fromStdString(dest->webrtc_port), this);
		m_webrtcStunEdit = new QLineEdit(QString::fromStdString(dest->webrtc_stun), this);
		m_webrtcStunEdit->setPlaceholderText("stun://stun.l.google.com:19302 (Optional; Leave blank on LAN)");
		m_webrtcTurnEdit = new QLineEdit(QString::fromStdString(dest->webrtc_turn), this);
		m_webrtcTurnEdit->setPlaceholderText("turn://user:pass@host:port (Required for Cloud/WAN; Leave blank on LAN)");
		webrtcForm->addRow("WHEP Port:", m_webrtcPortEdit);
		webrtcForm->addRow("STUN Server:", m_webrtcStunEdit);
		webrtcForm->addRow("TURN Server:", m_webrtcTurnEdit);
		m_typeStack->addWidget(m_webrtcGroup);

		/* Custom Pipeline Section - fills full width and height with no empty top/bottom space */
		m_customGroup = new QGroupBox("Custom GStreamer Sink Settings (Video-Only)", this);
		QVBoxLayout *customLayout = new QVBoxLayout(m_customGroup);
		customLayout->setSpacing(6);
		customLayout->setContentsMargins(10, 8, 10, 8);
		m_customDecodeCheck = new QCheckBox("Decode video before custom pipeline (insert decodebin)", m_customGroup);
		m_customDecodeCheck->setChecked(dest->custom_decode_video);
		QLabel *customPipeLabel = new QLabel("GStreamer Pipeline (video-only contract; leave decode unchecked for compressed pass-through):", m_customGroup);
		customPipeLabel->setWordWrap(true);
		m_customPipeEdit = new QPlainTextEdit(QString::fromStdString(dest->custom_pipeline), this);
		m_customPipeEdit->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
		customLayout->addWidget(m_customDecodeCheck);
		customLayout->addWidget(customPipeLabel);
		customLayout->addWidget(m_customPipeEdit, 1);
		m_typeStack->addWidget(m_customGroup);

		/* TCP Server (tcpserversink) Section */
		m_tcpGroup = new QGroupBox("TCP Server (tcpserversink) Settings", this);
		QFormLayout *tcpForm = new QFormLayout(m_tcpGroup);
		tcpForm->setSpacing(8);
		tcpForm->setContentsMargins(10, 8, 10, 8);
		tcpForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
		m_tcpHostEdit = new QLineEdit(QString::fromStdString(dest->tcp_host), this);
		m_tcpHostEdit->setPlaceholderText("0.0.0.0");
		m_tcpPortEdit = new QLineEdit(QString::fromStdString(dest->tcp_port), this);
		m_tcpPortEdit->setPlaceholderText("5000");
		m_tcpFormatCombo = new QComboBox(this);
		m_tcpFormatCombo->addItem("GDP (gdppay / gdpdepay)", "gdp");
		m_tcpFormatCombo->addItem("MPEG-TS (mpegtsmux)", "mpegts");
		m_tcpFormatCombo->addItem("Raw H.264/H.265 Byte-Stream", "raw");
		int tcpFmtIdx = m_tcpFormatCombo->findData(QString::fromStdString(dest->tcp_format));
		if (tcpFmtIdx >= 0) m_tcpFormatCombo->setCurrentIndex(tcpFmtIdx);
		tcpForm->addRow("Bind Host:", m_tcpHostEdit);
		tcpForm->addRow("TCP Port:", m_tcpPortEdit);
		tcpForm->addRow("Format / Framing:", m_tcpFormatCombo);

		QHBoxLayout *tcpUrlLayout = new QHBoxLayout();
		m_tcpUrlDisplay = new QLineEdit(this);
		m_tcpUrlDisplay->setReadOnly(true);
		m_tcpUrlDisplay->setStyleSheet("background-color: #1e222b; color: #38bdf8; font-weight: bold; padding: 4px; border-radius: 3px; border: 1px solid #334155;");
		QPushButton *btnCopyTcpUrl = new QPushButton("Copy URL", this);
		btnCopyTcpUrl->setToolTip("Copy TCP stream URL to clipboard");
		QPushButton *btnCopyTcpPipe = new QPushButton("Copy OBS Source Pipeline", this);
		btnCopyTcpPipe->setToolTip("Copy complete ready-to-paste GStreamer Source pipeline for OBS");
		tcpUrlLayout->addWidget(m_tcpUrlDisplay, 1);
		tcpUrlLayout->addWidget(btnCopyTcpUrl);
		tcpUrlLayout->addWidget(btnCopyTcpPipe);
		tcpForm->addRow("Client URL:", tcpUrlLayout);

		auto updateTcpUrl = [this]() {
			QString h = m_tcpHostEdit->text().trimmed();
			if (h.isEmpty() || h == "0.0.0.0") h = "127.0.0.1";
			QString p = m_tcpPortEdit->text().trimmed();
			if (p.isEmpty()) p = "5000";
			m_tcpUrlDisplay->setText(QString("tcp://%1:%2").arg(h, p));
		};
		connect(m_tcpHostEdit, &QLineEdit::textChanged, updateTcpUrl);
		connect(m_tcpPortEdit, &QLineEdit::textChanged, updateTcpUrl);
		updateTcpUrl();

		connect(btnCopyTcpUrl, &QPushButton::clicked, [this]() {
			QGuiApplication::clipboard()->setText(m_tcpUrlDisplay->text().trimmed());
		});
		connect(btnCopyTcpPipe, &QPushButton::clicked, [this]() {
			QString h = m_tcpHostEdit->text().trimmed();
			if (h.isEmpty() || h == "0.0.0.0") h = "127.0.0.1";
			QString p = m_tcpPortEdit->text().trimmed();
			if (p.isEmpty()) p = "5000";
			QString fmt = m_tcpFormatCombo->currentData().toString();
			bool isH265 = (m_videoCodec == "h265");
			QString parser = isH265 ? "h265parse" : "h264parse";
#ifdef _WIN32
			QString dec = isH265 ? "d3d11h265dec" : "d3d11h264dec";
#else
			QString dec = "decodebin";
#endif
			QString pipe;
			if (fmt == "raw") {
				pipe = QString("tcpclientsrc host=%1 port=%2 ! %3 ! %4 ! video.").arg(h, p, parser, dec);
			} else if (fmt == "gdp") {
				pipe = QString("tcpclientsrc host=%1 port=%2 ! gdpdepay ! %3 ! %4 ! video.").arg(h, p, parser, dec);
			} else {
				pipe = QString("tcpclientsrc host=%1 port=%2 ! tsdemux ! %3 ! %4 ! video.").arg(h, p, parser, dec);
			}
			QGuiApplication::clipboard()->setText(pipe);
		});

		m_typeStack->addWidget(m_tcpGroup);

		/* RTMP Push Section (H.264 only) */
		m_rtmpGroup = new QGroupBox("RTMP Push Settings (H.264 Only)", this);
		QFormLayout *rtmpForm = new QFormLayout(m_rtmpGroup);
		rtmpForm->setSpacing(8);
		rtmpForm->setContentsMargins(10, 8, 10, 8);
		rtmpForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
		m_rtmpUrlEdit = new QLineEdit(QString::fromStdString(dest->rtmp_url), this);
		m_rtmpUrlEdit->setPlaceholderText("rtmp://live.example.com/app/stream_key");
		m_rtmpAudioCheck = new QCheckBox("Include AAC Audio Track", this);
		m_rtmpAudioCheck->setChecked(dest->enable_audio);
		QLabel *rtmpNote = new QLabel("Note: RTMP Push requires Master Hub Video Codec = H.264. H.265 hubs are rejected cleanly.", this);
		rtmpNote->setWordWrap(true);
		rtmpNote->setStyleSheet("color: #f59e0b; font-size: 11px;");
		rtmpForm->addRow("RTMP URL:", m_rtmpUrlEdit);
		rtmpForm->addRow("Audio:", m_rtmpAudioCheck);
		rtmpForm->addRow(rtmpNote);
		m_typeStack->addWidget(m_rtmpGroup);

		/* SRT Listener Section */
		m_srtListenerGroup = new QGroupBox("SRT Listener Settings (MPEG-TS)", this);
		QFormLayout *srtLForm = new QFormLayout(m_srtListenerGroup);
		srtLForm->setSpacing(8);
		srtLForm->setContentsMargins(10, 8, 10, 8);
		srtLForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
		m_srtListenerUriEdit = new QLineEdit(
			dest->type == DEST_TYPE_SRT_LISTENER ? QString::fromStdString(dest->srt_uri) : QString("srt://0.0.0.0:9000?mode=listener"),
			this);
		m_srtListenerLatencySpin = new QSpinBox(this);
		m_srtListenerLatencySpin->setRange(20, 8000);
		m_srtListenerLatencySpin->setValue(dest->srt_latency_ms > 0 ? dest->srt_latency_ms : 120);
		m_srtListenerLatencySpin->setSuffix(" ms");
		m_srtListenerAudioCheck = new QCheckBox("Include AAC Audio Track", this);
		m_srtListenerAudioCheck->setChecked(dest->enable_audio);
		srtLForm->addRow("SRT URI:", m_srtListenerUriEdit);
		srtLForm->addRow("Latency:", m_srtListenerLatencySpin);
		srtLForm->addRow("Audio:", m_srtListenerAudioCheck);
		m_typeStack->addWidget(m_srtListenerGroup);

		/* SRT Caller Section */
		m_srtCallerGroup = new QGroupBox("SRT Caller Settings (MPEG-TS)", this);
		QFormLayout *srtCForm = new QFormLayout(m_srtCallerGroup);
		srtCForm->setSpacing(8);
		srtCForm->setContentsMargins(10, 8, 10, 8);
		srtCForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
		m_srtCallerUriEdit = new QLineEdit(
			dest->type == DEST_TYPE_SRT_CALLER ? QString::fromStdString(dest->srt_uri) : QString("srt://127.0.0.1:9000?mode=caller"),
			this);
		m_srtCallerLatencySpin = new QSpinBox(this);
		m_srtCallerLatencySpin->setRange(20, 8000);
		m_srtCallerLatencySpin->setValue(dest->srt_latency_ms > 0 ? dest->srt_latency_ms : 120);
		m_srtCallerLatencySpin->setSuffix(" ms");
		m_srtCallerAudioCheck = new QCheckBox("Include AAC Audio Track", this);
		m_srtCallerAudioCheck->setChecked(dest->enable_audio);
		srtCForm->addRow("SRT URI:", m_srtCallerUriEdit);
		srtCForm->addRow("Latency:", m_srtCallerLatencySpin);
		srtCForm->addRow("Audio:", m_srtCallerAudioCheck);
		m_typeStack->addWidget(m_srtCallerGroup);

		/* UDP / Multicast TS Section */
		m_udpGroup = new QGroupBox("UDP / Multicast MPEG-TS Settings", this);
		QFormLayout *udpForm = new QFormLayout(m_udpGroup);
		udpForm->setSpacing(8);
		udpForm->setContentsMargins(10, 8, 10, 8);
		udpForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
		m_udpHostEdit = new QLineEdit(QString::fromStdString(dest->udp_host), this);
		m_udpHostEdit->setPlaceholderText("239.255.0.1 or unicast host");
		m_udpPortSpin = new QSpinBox(this);
		m_udpPortSpin->setRange(1, 65535);
		m_udpPortSpin->setValue(dest->udp_port > 0 ? dest->udp_port : 5004);
		m_udpAudioCheck = new QCheckBox("Include AAC Audio Track", this);
		m_udpAudioCheck->setChecked(dest->enable_audio);
		udpForm->addRow("Target Host:", m_udpHostEdit);
		udpForm->addRow("UDP Port:", m_udpPortSpin);
		udpForm->addRow("Audio:", m_udpAudioCheck);
		m_typeStack->addWidget(m_udpGroup);

		/* Local Record (MKV) Section */
		m_mkvGroup = new QGroupBox("Local Record (Matroska .mkv) Settings", this);
		QFormLayout *mkvForm = new QFormLayout(m_mkvGroup);
		mkvForm->setSpacing(8);
		mkvForm->setContentsMargins(10, 8, 10, 8);
		mkvForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
		m_mkvPathEdit = new QLineEdit(QString::fromStdString(dest->mkv_path), this);
		m_mkvPathEdit->setPlaceholderText("/path/to/recording.mkv");
		m_mkvAudioCombo = new QComboBox(this);
		m_mkvAudioCombo->addItem("AAC (Default)", HUB_SUB_AUDIO_AAC);
		m_mkvAudioCombo->addItem("Opus", HUB_SUB_AUDIO_OPUS);
		m_mkvAudioCombo->addItem("Video Only (No Audio)", HUB_SUB_AUDIO_NONE);
		int mkvAudioIdx = m_mkvAudioCombo->findData(dest->audio_mode);
		if (mkvAudioIdx >= 0) m_mkvAudioCombo->setCurrentIndex(mkvAudioIdx);
		mkvForm->addRow("Output File Path:", m_mkvPathEdit);
		mkvForm->addRow("Audio Track:", m_mkvAudioCombo);
		m_typeStack->addWidget(m_mkvGroup);

		layout->addLayout(form);
		layout->addWidget(m_typeStack, 1);

		connect(m_typeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &GstDestinationDetailDialog::onTypeChanged);
		onTypeChanged();

		QHBoxLayout *footer = new QHBoxLayout();
		QPushButton *btnSave = new QPushButton("Save", this);
		QPushButton *btnCancel = new QPushButton("Cancel", this);
		footer->addStretch();
		footer->addWidget(btnSave);
		footer->addWidget(btnCancel);
		layout->addLayout(footer);

		connect(btnSave, &QPushButton::clicked, this, &GstDestinationDetailDialog::saveAndClose);
		connect(btnCancel, &QPushButton::clicked, this, &QDialog::reject);
	}

private:
	void onTypeChanged()
	{
		DestinationType t = (DestinationType)m_typeCombo->currentData().toInt();
		if (t == DEST_TYPE_RTSP)
			m_typeStack->setCurrentWidget(m_rtspGroup);
		else if (t == DEST_TYPE_WEBRTC)
			m_typeStack->setCurrentWidget(m_webrtcGroup);
		else if (t == DEST_TYPE_CUSTOM)
			m_typeStack->setCurrentWidget(m_customGroup);
		else if (t == DEST_TYPE_TCPSERVERSINK)
			m_typeStack->setCurrentWidget(m_tcpGroup);
		else if (t == DEST_TYPE_RTMP)
			m_typeStack->setCurrentWidget(m_rtmpGroup);
		else if (t == DEST_TYPE_SRT_LISTENER)
			m_typeStack->setCurrentWidget(m_srtListenerGroup);
		else if (t == DEST_TYPE_SRT_CALLER)
			m_typeStack->setCurrentWidget(m_srtCallerGroup);
		else if (t == DEST_TYPE_UDP_TS)
			m_typeStack->setCurrentWidget(m_udpGroup);
		else if (t == DEST_TYPE_RECORD_MKV)
			m_typeStack->setCurrentWidget(m_mkvGroup);
	}

	void saveAndClose()
	{
		m_dest->name = m_nameEdit->text().toStdString();
		m_dest->type = (DestinationType)m_typeCombo->currentData().toInt();
		m_dest->autostart = m_autostartCheck->isChecked();

		m_dest->rtsp_port = m_rtspPortEdit->text().toStdString();
		m_dest->rtsp_mount = m_rtspMountEdit->text().toStdString();
		m_dest->rtsp_protocols = m_rtspProtoCombo->currentData().toString().toStdString();
		m_dest->rtsp_pipeline = m_rtspPipeEdit->text().toStdString();

		m_dest->webrtc_port = m_webrtcPortEdit->text().toStdString();
		m_dest->webrtc_stun = m_webrtcStunEdit->text().toStdString();
		m_dest->webrtc_turn = m_webrtcTurnEdit->text().toStdString();

		m_dest->custom_pipeline = m_customPipeEdit->toPlainText().toStdString();
		m_dest->custom_decode_video = m_customDecodeCheck->isChecked();

		m_dest->tcp_host = m_tcpHostEdit->text().trimmed().toStdString();
		if (m_dest->tcp_host.empty()) m_dest->tcp_host = "0.0.0.0";
		m_dest->tcp_port = m_tcpPortEdit->text().trimmed().toStdString();
		if (m_dest->tcp_port.empty()) m_dest->tcp_port = "5000";
		m_dest->tcp_format = m_tcpFormatCombo->currentData().toString().toStdString();

		m_dest->rtmp_url = m_rtmpUrlEdit->text().trimmed().toStdString();
		m_dest->udp_host = m_udpHostEdit->text().trimmed().toStdString();
		if (m_dest->udp_host.empty()) m_dest->udp_host = "239.255.0.1";
		m_dest->udp_port = m_udpPortSpin->value();
		m_dest->mkv_path = m_mkvPathEdit->text().trimmed().toStdString();

		if (m_dest->type == DEST_TYPE_RTSP) {
			m_dest->audio_mode = m_rtspAudioCombo->currentData().toInt();
		} else if (m_dest->type == DEST_TYPE_RECORD_MKV) {
			m_dest->audio_mode = m_mkvAudioCombo->currentData().toInt();
		} else if (m_dest->type == DEST_TYPE_RTMP) {
			m_dest->enable_audio = m_rtmpAudioCheck->isChecked();
		} else if (m_dest->type == DEST_TYPE_SRT_LISTENER) {
			m_dest->srt_uri = m_srtListenerUriEdit->text().trimmed().toStdString();
			m_dest->srt_latency_ms = m_srtListenerLatencySpin->value();
			m_dest->enable_audio = m_srtListenerAudioCheck->isChecked();
		} else if (m_dest->type == DEST_TYPE_SRT_CALLER) {
			m_dest->srt_uri = m_srtCallerUriEdit->text().trimmed().toStdString();
			m_dest->srt_latency_ms = m_srtCallerLatencySpin->value();
			m_dest->enable_audio = m_srtCallerAudioCheck->isChecked();
		} else if (m_dest->type == DEST_TYPE_UDP_TS) {
			m_dest->enable_audio = m_udpAudioCheck->isChecked();
		}

		accept();
	}

	std::shared_ptr<GstDestination> m_dest;
	std::string m_videoCodec;
	QLineEdit *m_nameEdit;
	QComboBox *m_typeCombo;
	QCheckBox *m_autostartCheck;
	QStackedWidget *m_typeStack;

	QGroupBox *m_rtspGroup;
	QLineEdit *m_rtspPortEdit;
	QLineEdit *m_rtspMountEdit;
	QComboBox *m_rtspProtoCombo;
	QComboBox *m_rtspAudioCombo;
	QLineEdit *m_rtspPipeEdit;
	QLineEdit *m_rtspUrlDisplay;

	QGroupBox *m_webrtcGroup;
	QLineEdit *m_webrtcPortEdit;
	QLineEdit *m_webrtcStunEdit;
	QLineEdit *m_webrtcTurnEdit;

	QGroupBox *m_customGroup;
	QCheckBox *m_customDecodeCheck;
	QPlainTextEdit *m_customPipeEdit;

	QGroupBox *m_tcpGroup;
	QLineEdit *m_tcpHostEdit;
	QLineEdit *m_tcpPortEdit;
	QComboBox *m_tcpFormatCombo;
	QLineEdit *m_tcpUrlDisplay;

	QGroupBox *m_rtmpGroup;
	QLineEdit *m_rtmpUrlEdit;
	QCheckBox *m_rtmpAudioCheck;

	QGroupBox *m_srtListenerGroup;
	QLineEdit *m_srtListenerUriEdit;
	QSpinBox *m_srtListenerLatencySpin;
	QCheckBox *m_srtListenerAudioCheck;

	QGroupBox *m_srtCallerGroup;
	QLineEdit *m_srtCallerUriEdit;
	QSpinBox *m_srtCallerLatencySpin;
	QCheckBox *m_srtCallerAudioCheck;

	QGroupBox *m_udpGroup;
	QLineEdit *m_udpHostEdit;
	QSpinBox *m_udpPortSpin;
	QCheckBox *m_udpAudioCheck;

	QGroupBox *m_mkvGroup;
	QLineEdit *m_mkvPathEdit;
	QComboBox *m_mkvAudioCombo;
};

/* --------------------------------------------------------------------------
 * Child Window: Detailed Configuration Dialog (Opened on Double-Click)
 * -------------------------------------------------------------------------- */
class GstMasterDetailDialog : public QDialog {
public:
	GstMasterDetailDialog(std::shared_ptr<GstMasterHub> hub, QWidget *parent = nullptr)
		: QDialog(parent), m_hub(hub)
	{
		setWindowTitle(QString("Edit Master Hub: %1").arg(QString::fromStdString(hub->name)));
		resize(680, 640);

		QVBoxLayout *rootLayout = new QVBoxLayout(this);
		rootLayout->setContentsMargins(12, 12, 12, 12);
		rootLayout->setSpacing(8);

		/* 1. Master Name (On top, NOT included in any collapsible) */
		QHBoxLayout *topLayout = new QHBoxLayout();
		topLayout->setSpacing(10);
		topLayout->setContentsMargins(2, 2, 2, 4);

		QLabel *nameLabel = new QLabel("Master Name:", this);
		nameLabel->setStyleSheet("font-weight: bold; font-size: 13px; color: #ffffff;");
		m_nameEdit = new QLineEdit(QString::fromStdString(hub->name), this);
		m_nameEdit->setStyleSheet(
			"QLineEdit { background-color: #1a1c24; border: 1px solid #3c4150; border-radius: 4px; padding: 6px 10px; color: #ffffff; font-size: 13px; font-weight: bold; }"
			"QLineEdit:focus { border: 1px solid #588bf6; }"
		);
		topLayout->addWidget(nameLabel);
		topLayout->addWidget(m_nameEdit, 1);
		rootLayout->addLayout(topLayout);

		/* Scroll Area for 3 Collapsible Sections */
		QScrollArea *scrollArea = new QScrollArea(this);
		scrollArea->setWidgetResizable(true);
		scrollArea->setFrameShape(QFrame::NoFrame);
		scrollArea->setStyleSheet("QScrollArea { background: transparent; } QWidget#ScrollContainer { background: transparent; }");

		QWidget *scrollContainer = new QWidget();
		scrollContainer->setObjectName("ScrollContainer");
		QVBoxLayout *scrollLayout = new QVBoxLayout(scrollContainer);
		scrollLayout->setContentsMargins(0, 0, 4, 0);
		scrollLayout->setSpacing(10);

		/* 2. First Collapsible: Source (what to capture, capture method, etc.) */
		m_secSource = new CollapsibleSection("Source (Capture Settings)", true, this);
		QWidget *sourceWidget = new QWidget();
		QFormLayout *sourceForm = new QFormLayout(sourceWidget);
		sourceForm->setContentsMargins(12, 12, 12, 12);
		sourceForm->setSpacing(8);
		sourceForm->setLabelAlignment(Qt::AlignLeft);
		sourceForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

		m_sourceTypeCombo = new QComboBox(this);
		m_sourceTypeCombo->addItem("Program Output");
		m_sourceTypeCombo->addItem("Scene");
		m_sourceTypeCombo->addItem("Source");
		m_sourceTypeCombo->setCurrentText(QString::fromStdString(hub->source_type));
		sourceForm->addRow("Capture Source:", m_sourceTypeCombo);

		m_captureMethodCombo = new QComboBox(this);
		m_captureMethodCombo->addItem("Render Callback (GPU Direct Texture)");
		m_captureMethodCombo->addItem("Encoder Callback (GPU Hardware Texture Encoder)");
		m_captureMethodCombo->addItem("Output Callback (Raw Video/Audio Frames)");
		m_captureMethodCombo->addItem("Filter Callback (Source Video Filter Tap)");
		int methodIdx = m_captureMethodCombo->findText(QString::fromStdString(hub->capture_method));
		if (methodIdx >= 0)
			m_captureMethodCombo->setCurrentIndex(methodIdx);
		sourceForm->addRow("Capture Method:", m_captureMethodCombo);

		m_targetLabel = new QLabel("Target Name:", this);
		m_targetCombo = new QComboBox(this);
		m_targetCombo->setEditable(false);
		sourceForm->addRow(m_targetLabel, m_targetCombo);

		m_secSource->setContentLayout(sourceForm);
		scrollLayout->addWidget(m_secSource);

		connect(m_sourceTypeCombo, &QComboBox::currentTextChanged, this, &GstMasterDetailDialog::populateTargetCombo);
		populateTargetCombo(m_sourceTypeCombo->currentText());

		/* 3. Second Collapsible: Encoder (hardware encoder, pipeline, bitrate, etc.) */
		m_secEncoder = new CollapsibleSection("Encoder (Pipeline and Compression)", false, this);
		QWidget *encoderWidget = new QWidget();
		QFormLayout *encoderForm = new QFormLayout(encoderWidget);
		encoderForm->setContentsMargins(12, 12, 12, 12);
		encoderForm->setSpacing(8);
		encoderForm->setLabelAlignment(Qt::AlignLeft);
		encoderForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

		m_codecCombo = new QComboBox(this);
		m_codecCombo->addItem("H.264 (AVC)", "h264");
		m_codecCombo->addItem("H.265 (HEVC)", "h265");
		int codecIdx = m_codecCombo->findData(QString::fromStdString(hub->video_codec));
		if (codecIdx >= 0) m_codecCombo->setCurrentIndex(codecIdx);
		encoderForm->addRow("Video Codec:", m_codecCombo);

		m_encoderCombo = new QComboBox(this);
		populateEncoderCombo(m_codecCombo->currentData().toString());
		connect(m_codecCombo, &QComboBox::currentIndexChanged, this, [this]() {
			populateEncoderCombo(m_codecCombo->currentData().toString());
		});
		encoderForm->addRow("Hardware Encoder:", m_encoderCombo);

		m_bitrateSpin = new QSpinBox(this);
		m_bitrateSpin->setRange(10, 100000);
		m_bitrateSpin->setSingleStep(50);
		m_bitrateSpin->setValue(hub->bitrate_kbps);
		m_bitrateSpin->setSuffix(" kbps");
		encoderForm->addRow("Master Bitrate:", m_bitrateSpin);

		m_keyintSpin = new QSpinBox(this);
		m_keyintSpin->setRange(1, 10);
		m_keyintSpin->setValue(hub->keyint_sec);
		m_keyintSpin->setSuffix(" sec");
		encoderForm->addRow("Keyframe Interval:", m_keyintSpin);

		m_gpuSlotsSpin = new QSpinBox(this);
		m_gpuSlotsSpin->setRange(1, GST_MASTER_MAX_GPU_SLOTS);
		m_gpuSlotsSpin->setValue(std::max(1, std::min(GST_MASTER_MAX_GPU_SLOTS, hub->gpu_buffer_slots)));
		m_gpuSlotsSpin->setSuffix(" slots");
		m_gpuSlotsSpin->setToolTip("Number of GPU texture ring buffer slots (1-4). Lower values save VRAM; 2+ avoids dropping frames while the encoder holds the previous frame. Applies on next pipeline start.");
		encoderForm->addRow("GPU Buffer Slots:", m_gpuSlotsSpin);

		m_customPipeEdit = new QPlainTextEdit(QString::fromStdString(hub->master_pipeline), this);
		m_customPipeEdit->setPlaceholderText("Optional: Custom pipeline; appsrc must accept RGBA");
		m_customPipeEdit->setMaximumHeight(45);
		encoderForm->addRow("Custom Pipeline:", m_customPipeEdit);

		m_secEncoder->setContentLayout(encoderForm);
		scrollLayout->addWidget(m_secEncoder);

		/* 4. Third Collapsible: Output (destinations list & action buttons) */
		m_secOutput = new CollapsibleSection("Output (Destinations and Streaming Sinks)", true, this);
		QWidget *outputWidget = new QWidget();
		QVBoxLayout *outputLayout = new QVBoxLayout(outputWidget);
		outputLayout->setContentsMargins(8, 8, 8, 6);
		outputLayout->setSpacing(6);

		m_destList = new QListWidget(this);
		m_destList->setSelectionMode(QAbstractItemView::SingleSelection);
		m_destList->setMinimumHeight(150);
		m_destList->setStyleSheet(
			"QListWidget, QListWidget::viewport { background: transparent; border: none; outline: 0; padding: 2px; }"
			"QListWidget::item { padding: 3px 5px; margin: 1px; border-radius: 4px; border: 1px solid transparent; color: #d0d4e0; }"
			"QListWidget::item:hover:!selected { background-color: rgba(255, 255, 255, 0.06); }"
			"QListWidget::item:selected { background-color: #2b5bc7; border: 1px solid #588bf6; border-radius: 4px; }"
			"QListWidget::item:selected:focus { background-color: #2b5bc7; border: 1px solid rgba(255, 255, 255, 0.75); border-radius: 4px; }"
		);
		outputLayout->addWidget(m_destList);

		/* Native OBS ToolBar for Destinations matching Scenes & Sources docks */
		QToolBar *destToolbar = new QToolBar(this);
		destToolbar->setObjectName("destToolbar");
		destToolbar->setStyleSheet("QToolBar { background: transparent; border-top: 1px solid #2b313d; padding-top: 4px; margin-top: 2px; }");
		destToolbar->setIconSize(QSize(16, 16));

		QAction *actAdd = destToolbar->addAction(QIcon("theme:Dark/plus.svg"), "Add Destination");
		actAdd->setProperty("class", "icon-plus");

		QAction *actRemove = destToolbar->addAction(QIcon("theme:Dark/trash.svg"), "Remove Destination");
		actRemove->setProperty("class", "icon-trash");

		destToolbar->addSeparator();

		QAction *actProps = destToolbar->addAction(QIcon("theme:Dark/settings/general.svg"), "Destination Properties");
		actProps->setProperty("class", "icon-gear");

		destToolbar->addSeparator();

		QAction *actUp = destToolbar->addAction(QIcon("theme:Dark/up.svg"), "Move Up");
		actUp->setProperty("class", "icon-up");

		QAction *actDown = destToolbar->addAction(QIcon("theme:Dark/down.svg"), "Move Down");
		actDown->setProperty("class", "icon-down");

		outputLayout->addWidget(destToolbar);

		connect(actAdd, &QAction::triggered, this, &GstMasterDetailDialog::onAddDestinationClicked);
		connect(actRemove, &QAction::triggered, this, &GstMasterDetailDialog::removeSelectedDestination);
		connect(actProps, &QAction::triggered, this, &GstMasterDetailDialog::editSelectedDestination);
		connect(actUp, &QAction::triggered, this, &GstMasterDetailDialog::moveUpSelectedDestination);
		connect(actDown, &QAction::triggered, this, &GstMasterDetailDialog::moveDownSelectedDestination);

		connect(m_destList, &QListWidget::itemDoubleClicked, this, &GstMasterDetailDialog::onDestDoubleClicked);

		m_secOutput->setContentLayout(outputLayout);
		scrollLayout->addWidget(m_secOutput);
		scrollLayout->addStretch(1);

		scrollArea->setWidget(scrollContainer);
		rootLayout->addWidget(scrollArea, 1);

		/* Dialog Footer */
		QHBoxLayout *footerLayout = new QHBoxLayout();
		QPushButton *btnSave = new QPushButton("Save", this);
		QPushButton *btnClose = new QPushButton("Close", this);
		footerLayout->addStretch();
		footerLayout->addWidget(btnSave);
		footerLayout->addWidget(btnClose);
		rootLayout->addLayout(footerLayout);

		connect(btnSave, &QPushButton::clicked, this, &GstMasterDetailDialog::saveAndClose);
		connect(btnClose, &QPushButton::clicked, this, &QDialog::accept);

		m_statusTimer = new QTimer(this);
		m_statusTimer->setInterval(1000);
		connect(m_statusTimer, &QTimer::timeout, this, &GstMasterDetailDialog::updateTcpClientCounts);
		m_statusTimer->start();

		refreshDestList();
	}

private:
	void populateEncoderCombo(const QString &codec)
	{
		QString previousEnc = m_encoderCombo->currentData().isValid()
			? m_encoderCombo->currentData().toString()
			: QString::fromStdString(m_hub->gpu_encoder_type);

		m_encoderCombo->clear();
		bool isH265 = (codec == "h265");
		const char *autoEnc = gst_master_pipeline_select_encoder("auto", codec.toUtf8().constData(), true);
		m_encoderCombo->addItem(
			QString("Auto Detect GPU (%1)").arg(autoEnc ? autoEnc : "auto"),
			"auto");

		if (isH265) {
			if (gst_master_pipeline_element_available("nvd3d11h265enc") ||
			    gst_master_pipeline_element_available("nvh265enc") ||
			    gst_master_pipeline_element_available("nvcudah265enc"))
				m_encoderCombo->addItem("NVIDIA NVENC H.265 (Detected)", "nvh265enc");
			else
				m_encoderCombo->addItem("NVIDIA NVENC H.265 (nvh265enc)", "nvh265enc");

			if (gst_master_pipeline_element_available("qsvh265enc"))
				m_encoderCombo->addItem("Intel QuickSync H.265 (Detected)", "qsvh265enc");
			else
				m_encoderCombo->addItem("Intel QuickSync H.265 (qsvh265enc)", "qsvh265enc");

			if (gst_master_pipeline_element_available("amfh265enc"))
				m_encoderCombo->addItem("AMD AMF H.265 (Detected)", "amfh265enc");
			else
				m_encoderCombo->addItem("AMD AMF H.265 (amfh265enc)", "amfh265enc");

			const char *va265 = gst_master_pipeline_element_available("vah265enc")
				? "vah265enc"
				: (gst_master_pipeline_element_available("vaapih265enc") ? "vaapih265enc" : NULL);
			if (va265)
				m_encoderCombo->addItem("VAAPI GPU H.265 (Detected)", va265);
			else
				m_encoderCombo->addItem("VAAPI GPU H.265 (vah265enc)", "vah265enc");

			if (gst_master_pipeline_element_available("mfh265enc"))
				m_encoderCombo->addItem("MediaFoundation H.265 (Detected)", "mfh265enc");

			if (gst_master_pipeline_element_available("x265enc"))
				m_encoderCombo->addItem("Software H.265 (x265enc - Detected)", "x265enc");
			else
				m_encoderCombo->addItem("Software H.265 (x265enc)", "x265enc");
		} else {
			if (gst_master_pipeline_element_available("nvd3d11h264enc") ||
			    gst_master_pipeline_element_available("nvh264enc") ||
			    gst_master_pipeline_element_available("nvcudah264enc"))
				m_encoderCombo->addItem("NVIDIA NVENC (Detected)", "nvh264enc");
			else
				m_encoderCombo->addItem("NVIDIA NVENC (nvh264enc)", "nvh264enc");

			if (gst_master_pipeline_element_available("qsvh264enc"))
				m_encoderCombo->addItem("Intel QuickSync (Detected)", "qsvh264enc");
			else
				m_encoderCombo->addItem("Intel QuickSync (qsvh264enc)", "qsvh264enc");

			if (gst_master_pipeline_element_available("amfh264enc"))
				m_encoderCombo->addItem("AMD AMF (Detected)", "amfh264enc");
			else
				m_encoderCombo->addItem("AMD AMF (amfh264enc)", "amfh264enc");

			const char *va264 = gst_master_pipeline_element_available("vah264enc")
				? "vah264enc"
				: (gst_master_pipeline_element_available("vaapih264enc") ? "vaapih264enc" : NULL);
			if (va264)
				m_encoderCombo->addItem("VAAPI GPU (Detected)", va264);
			else
				m_encoderCombo->addItem("VAAPI GPU (vah264enc)", "vah264enc");

			if (gst_master_pipeline_element_available("mfh264enc"))
				m_encoderCombo->addItem("MediaFoundation H.264 (Detected)", "mfh264enc");

			m_encoderCombo->addItem("Software (x264enc)", "x264enc");
		}

		int encIdx = m_encoderCombo->findData(previousEnc);
		if (encIdx >= 0) {
			m_encoderCombo->setCurrentIndex(encIdx);
		} else {
			m_encoderCombo->setCurrentIndex(0); /* Default to Auto */
		}
	}

	void populateTargetCombo(const QString &sourceType)
	{
		m_targetCombo->clear();
		if (sourceType == "Scene") {
			m_targetLabel->setText("Target Scene:");
			m_targetLabel->show();
			m_targetCombo->show();
			auto scenes = get_obs_scene_names();
			for (const auto &s : scenes) {
				m_targetCombo->addItem(QString::fromStdString(s));
			}
			int idx = m_targetCombo->findText(QString::fromStdString(m_hub->scene_name));
			if (idx >= 0) m_targetCombo->setCurrentIndex(idx);
		} else if (sourceType == "Source") {
			m_targetLabel->setText("Target Source:");
			m_targetLabel->show();
			m_targetCombo->show();
			auto sources = get_obs_source_names();
			for (const auto &s : sources) {
				m_targetCombo->addItem(QString::fromStdString(s));
			}
			int idx = m_targetCombo->findText(QString::fromStdString(m_hub->source_name));
			if (idx >= 0) m_targetCombo->setCurrentIndex(idx);
		} else {
			/* Program Output: completely hide target scene/source row */
			m_targetLabel->hide();
			m_targetCombo->hide();
		}
	}

	void updateTcpClientCounts()
	{
		bool anyStopped = false;
		for (auto &dest : m_hub->destinations) {
			if (!dest->is_active) continue;
			bool stillActive = false;
			if (dest->type == DEST_TYPE_WEBRTC) {
				stillActive = dest->webrtc_branch && gst_webrtc_branch_is_active(dest->webrtc_branch);
			} else {
				gst_hub_branch_t *br = get_dest_hub_branch(dest.get());
				stillActive = br && gst_render_hub_is_branch_active(br);
			}
			if (!stillActive) {
				blog(LOG_WARNING, "[obs-gstreamer-dock] Destination '%s' is no longer active; synchronizing UI state",
					dest->name.c_str());
				stop_destination(m_hub.get(), dest.get());
				anyStopped = true;
			}
		}
		if (anyStopped) {
			refreshDestList();
			refresh_dock_table();
			return;
		}

		bool changed = false;
		for (auto &row : m_tcpDescLabels) {
			if (row.idx >= m_hub->destinations.size()) continue;
			const auto &dest = m_hub->destinations[row.idx];
			if (!dest->is_active) continue;
			int clients = 0;
			QString statusStr = dest_status_string(dest.get(), &clients);
			if (statusStr != row.lastStatus || clients != row.lastClients) {
				row.lastClients = clients;
				row.lastStatus = statusStr;
				row.label->setText(QString("Target: %1  |  Status: %2%3").arg(row.targetStr, statusStr, row.autoStr));
				changed = true;
			}
		}
		if (changed || is_hub_pipeline_active(m_hub.get())) {
			export_dock_status_json();
		}
	}

	void refreshDestList()
	{
		int selectedRow = m_destList->currentRow();
		m_tcpDescLabels.clear();
		m_destList->clear();

		for (size_t i = 0; i < m_hub->destinations.size(); i++) {
			const auto &dest = m_hub->destinations[i];

			QString typeBadge = QString::fromLatin1(dest_type_label(dest->type));
			QString targetStr = dest_target_string(dest.get());
			int clients = 0;
			QString statusStr = dest_status_string(dest.get(), &clients);
			QString autoStr = dest->autostart ? " • Autostart" : "";

			QWidget *rowWidget = new QWidget();
			rowWidget->setObjectName("DestRowWidget");
			rowWidget->setStyleSheet("QWidget#DestRowWidget { background: transparent; }");
			QHBoxLayout *rowLayout = new QHBoxLayout(rowWidget);
			rowLayout->setContentsMargins(8, 4, 8, 4);
			rowLayout->setSpacing(10);

			/* Info Labels - standard neutral OBS colors, no bright tints */
			QVBoxLayout *infoLayout = new QVBoxLayout();
			infoLayout->setSpacing(2);
			infoLayout->setContentsMargins(0, 0, 0, 0);

			QHBoxLayout *titleLayout = new QHBoxLayout();
			titleLayout->setSpacing(6);
			titleLayout->setContentsMargins(0, 0, 0, 0);

			QLabel *badgeLabel = new QLabel(QString("[%1]").arg(typeBadge), rowWidget);
			badgeLabel->setStyleSheet("color: #cbd5e1; font-weight: bold; font-size: 11px;");
			titleLayout->addWidget(badgeLabel);

			QLabel *nameLabel = new QLabel(QString::fromStdString(dest->name), rowWidget);
			nameLabel->setStyleSheet("color: #ffffff; font-weight: 600; font-size: 12px;");
			titleLayout->addWidget(nameLabel);
			titleLayout->addStretch(1);
			infoLayout->addLayout(titleLayout);

			QLabel *descLabel = new QLabel(QString("Target: %1  |  Status: %2%3").arg(targetStr, statusStr, autoStr), rowWidget);
			descLabel->setStyleSheet("color: #94a3b8; font-size: 11px;");
			infoLayout->addWidget(descLabel);
			if (dest->is_active) {
				m_tcpDescLabels.push_back({ i, descLabel, clients, statusStr, targetStr, autoStr });
			}

			rowLayout->addLayout(infoLayout, 1);

			/* Separate Start and Stop buttons inside list item - solid OBS default button style (not transparent) */
			QHBoxLayout *actionLayout = new QHBoxLayout();
			actionLayout->setSpacing(6);
			actionLayout->setContentsMargins(0, 0, 0, 0);

			const QString obsBtnStyle =
				"QPushButton {"
				"  background-color: #2b313d;"
				"  border: 1px solid #3c4354;"
				"  border-radius: 4px;"
				"  color: #e2e8f0;"
				"  font-size: 11px;"
				"  font-weight: 500;"
				"  padding: 3px 10px;"
				"}"
				"QPushButton:hover:!disabled {"
				"  background-color: #383f4f;"
				"  border-color: #4f586d;"
				"  color: #ffffff;"
				"}"
				"QPushButton:pressed {"
				"  background-color: #1e222b;"
				"}"
				"QPushButton:disabled {"
				"  background-color: #21252e;"
				"  border: 1px solid #2b313d;"
				"  color: #636b7b;"
				"}";

			if (dest->type == DEST_TYPE_RTSP || dest->type == DEST_TYPE_TCPSERVERSINK) {
				QString copyUrl = targetStr;
				QPushButton *btnCopy = new QPushButton("Copy URL", rowWidget);
				btnCopy->setFixedHeight(24);
				btnCopy->setStyleSheet(obsBtnStyle);
				btnCopy->setToolTip(QString("Copy %1 to clipboard (clean, no spaces)").arg(copyUrl));
				connect(btnCopy, &QPushButton::clicked, [copyUrl]() {
					QGuiApplication::clipboard()->setText(copyUrl);
				});
				actionLayout->addWidget(btnCopy);
			}

			QPushButton *btnStart = new QPushButton("Start", rowWidget);
			btnStart->setFixedHeight(24);
			btnStart->setMinimumWidth(52);
			btnStart->setStyleSheet(obsBtnStyle);
			btnStart->setEnabled(!dest->is_active);

			QPushButton *btnStop = new QPushButton("Stop", rowWidget);
			btnStop->setFixedHeight(24);
			btnStop->setMinimumWidth(52);
			btnStop->setStyleSheet(obsBtnStyle);
			btnStop->setEnabled(dest->is_active);

			connect(btnStart, &QPushButton::clicked, [this, i, btnStart]() {
				m_destList->setCurrentRow((int)i);
				if (i < m_hub->destinations.size()) {
					btnStart->setEnabled(false);
					start_destination(m_hub.get(), m_hub->destinations[i].get());
					export_dock_status_json();
					QPointer<GstMasterDetailDialog> guard(this);
					QTimer::singleShot(0, this, [guard]() {
						if (guard) guard->refreshDestList();
					});
				}
			});

			connect(btnStop, &QPushButton::clicked, [this, i, btnStop]() {
				m_destList->setCurrentRow((int)i);
				if (i < m_hub->destinations.size()) {
					btnStop->setEnabled(false);
					stop_destination(m_hub.get(), m_hub->destinations[i].get());
					export_dock_status_json();
					QPointer<GstMasterDetailDialog> guard(this);
					QTimer::singleShot(0, this, [guard]() {
						if (guard) guard->refreshDestList();
					});
				}
			});

			actionLayout->addWidget(btnStart);
			actionLayout->addWidget(btnStop);
			rowLayout->addLayout(actionLayout);

			QListWidgetItem *item = new QListWidgetItem(m_destList);
			item->setSizeHint(QSize(0, 48));
			m_destList->setItemWidget(item, rowWidget);
		}

		if (selectedRow >= 0 && selectedRow < m_destList->count()) {
			m_destList->setCurrentRow(selectedRow);
		} else if (m_destList->count() > 0) {
			m_destList->setCurrentRow(0);
		}
	}

	void onDestDoubleClicked(QListWidgetItem *item)
	{
		int row = m_destList->row(item);
		editDestination(row);
	}

	void editSelectedDestination()
	{
		int row = m_destList->currentRow();
		if (row >= 0) editDestination(row);
	}

	void editDestination(int idx)
	{
		if (idx < 0 || idx >= (int)m_hub->destinations.size()) return;
		GstDestinationDetailDialog dlg(m_hub->destinations[idx], this, m_codecCombo->currentData().toString().toStdString());
		if (dlg.exec() == QDialog::Accepted) {
			export_dock_status_json();
			refreshDestList();
		}
	}

	void onAddDestinationClicked()
	{
		auto dest = std::make_shared<GstDestination>();
		dest->type = DEST_TYPE_RTSP;
		dest->name = "RTSP Stream " + std::to_string(m_hub->destinations.size() + 1);
		dest->rtsp_port = std::to_string(8554 + m_hub->destinations.size());
		dest->rtsp_mount = "/live" + std::to_string(m_hub->destinations.size() + 1);
		dest->rtsp_pipeline = DEFAULT_RTSP_PIPELINE;
		m_hub->destinations.push_back(dest);
		export_dock_status_json();
		refreshDestList();

		int newRow = (int)m_hub->destinations.size() - 1;
		m_destList->setCurrentRow(newRow);

		GstDestinationDetailDialog dlg(dest, this, m_codecCombo->currentData().toString().toStdString());
		if (dlg.exec() == QDialog::Accepted) {
			export_dock_status_json();
			refreshDestList();
			m_destList->setCurrentRow(newRow);
		} else {
			m_hub->destinations.pop_back();
			export_dock_status_json();
			refreshDestList();
			if (!m_hub->destinations.empty()) {
				m_destList->setCurrentRow(std::min(newRow, (int)m_hub->destinations.size() - 1));
			}
		}
	}

	void moveUpSelectedDestination()
	{
		int row = m_destList->currentRow();
		if (row > 0 && row < (int)m_hub->destinations.size()) {
			std::swap(m_hub->destinations[row], m_hub->destinations[row - 1]);
			export_dock_status_json();
			refreshDestList();
			m_destList->setCurrentRow(row - 1);
		}
	}

	void moveDownSelectedDestination()
	{
		int row = m_destList->currentRow();
		if (row >= 0 && row < (int)m_hub->destinations.size() - 1) {
			std::swap(m_hub->destinations[row], m_hub->destinations[row + 1]);
			export_dock_status_json();
			refreshDestList();
			m_destList->setCurrentRow(row + 1);
		}
	}

	void removeSelectedDestination()
	{
		int row = m_destList->currentRow();
		if (row >= 0 && row < (int)m_hub->destinations.size()) {
			stop_destination(m_hub.get(), m_hub->destinations[row].get());
			m_hub->destinations.erase(m_hub->destinations.begin() + row);
			export_dock_status_json();
			refreshDestList();
		}
	}

	void saveAndClose()
	{
		m_hub->name = m_nameEdit->text().toStdString();
		m_hub->source_type = m_sourceTypeCombo->currentText().toStdString();
		m_hub->capture_method = m_captureMethodCombo->currentText().toStdString();
		if (m_hub->source_type == "Scene")
			m_hub->scene_name = m_targetCombo->currentText().toStdString();
		else if (m_hub->source_type == "Source")
			m_hub->source_name = m_targetCombo->currentText().toStdString();

		m_hub->gpu_encoder_type = m_encoderCombo->currentData().toString().toStdString();
		m_hub->video_codec = m_codecCombo->currentData().toString().toStdString();
		m_hub->bitrate_kbps = m_bitrateSpin->value();
		m_hub->keyint_sec = m_keyintSpin->value();
		m_hub->gpu_buffer_slots = m_gpuSlotsSpin->value();
		m_hub->master_pipeline = m_customPipeEdit->toPlainText().toStdString();

		export_dock_status_json();
		accept();
	}

	std::shared_ptr<GstMasterHub> m_hub;
	QLineEdit *m_nameEdit;
	QComboBox *m_sourceTypeCombo;
	QComboBox *m_captureMethodCombo;
	QLabel *m_targetLabel;
	QComboBox *m_targetCombo;
	QComboBox *m_codecCombo;
	QComboBox *m_encoderCombo;
	QSpinBox *m_bitrateSpin;
	QSpinBox *m_keyintSpin;
	QSpinBox *m_gpuSlotsSpin;
	QPlainTextEdit *m_customPipeEdit;
	QListWidget *m_destList;

	struct TcpRowStatus {
		size_t idx;
		QLabel *label;
		int lastClients;
		QString lastStatus;
		QString targetStr;
		QString autoStr;
	};
	std::vector<TcpRowStatus> m_tcpDescLabels;
	QTimer *m_statusTimer;

	CollapsibleSection *m_secSource;
	CollapsibleSection *m_secEncoder;
	CollapsibleSection *m_secOutput;
};

/* --------------------------------------------------------------------------
 * Main Window: Dock Widget registered via obs_frontend_add_dock_by_id
 * -------------------------------------------------------------------------- */
class GstMasterDockWidget : public QWidget {
public:
	GstMasterDockWidget(QWidget *parent = nullptr)
		: QWidget(parent)
	{
		QVBoxLayout *layout = new QVBoxLayout(this);
		layout->setContentsMargins(4, 4, 4, 4);
		layout->setSpacing(4);

		/* Main List Box of Masters - transparent background matching dock surface */
		m_hubList = new QListWidget(this);
		m_hubList->setSelectionMode(QAbstractItemView::SingleSelection);
		m_hubList->setStyleSheet(
			"QListWidget, QListWidget::viewport { background: transparent; border: none; outline: 0; padding: 2px; }"
			"QListWidget::item { padding: 6px 8px; margin: 1px; border-radius: 4px; border: 1px solid transparent; color: #d0d4e0; }"
			"QListWidget::item:hover:!selected { background-color: rgba(255, 255, 255, 0.06); color: #ffffff; }"
			"QListWidget::item:selected { background-color: #2b5bc7; color: #ffffff; border: 1px solid #588bf6; border-radius: 4px; }"
			"QListWidget::item:selected:focus { background-color: #2b5bc7; color: #ffffff; border: 1px solid rgba(255, 255, 255, 0.75); border-radius: 4px; }"
		);
		layout->addWidget(m_hubList);

		/* Bottom ToolBar matching built-in Scenes and Sources docks */
		QToolBar *toolbar = new QToolBar(this);
		toolbar->setObjectName("hubToolbar");
		toolbar->setStyleSheet("QToolBar { background: transparent; border-top: 1px solid #2b313d; padding-top: 4px; margin-top: 2px; }");
		toolbar->setIconSize(QSize(16, 16));

		QAction *actAdd = toolbar->addAction(QIcon("theme:Dark/plus.svg"), "Add Master Hub");
		actAdd->setProperty("class", "icon-plus");

		QAction *actRemove = toolbar->addAction(QIcon("theme:Dark/trash.svg"), "Remove Master Hub");
		actRemove->setProperty("class", "icon-trash");

		toolbar->addSeparator();

		QAction *actConfig = toolbar->addAction(QIcon("theme:Dark/settings/general.svg"), "Configure Master Hub");
		actConfig->setProperty("class", "icon-gear");

		toolbar->addSeparator();

		QAction *actUp = toolbar->addAction(QIcon("theme:Dark/up.svg"), "Move Up");
		actUp->setProperty("class", "icon-up");

		QAction *actDown = toolbar->addAction(QIcon("theme:Dark/down.svg"), "Move Down");
		actDown->setProperty("class", "icon-down");

		connect(actAdd, &QAction::triggered, this, &GstMasterDockWidget::onAddMasterClicked);
		connect(actRemove, &QAction::triggered, this, &GstMasterDockWidget::onDeleteMasterClicked);
		connect(actConfig, &QAction::triggered, this, &GstMasterDockWidget::onConfigureClicked);
		connect(actUp, &QAction::triggered, this, &GstMasterDockWidget::onMoveUpClicked);
		connect(actDown, &QAction::triggered, this, &GstMasterDockWidget::onMoveDownClicked);

		layout->addWidget(toolbar);

		/* Double-Click on Master Item -> Opens Child Configuration Dialog */
		connect(m_hubList, &QListWidget::itemDoubleClicked, [this](QListWidgetItem *item) {
			int row = m_hubList->row(item);
			openDetailDialog(row);
		});

		m_statusTimer = new QTimer(this);
		m_statusTimer->setInterval(1000);
		connect(m_statusTimer, &QTimer::timeout, this, &GstMasterDockWidget::pollActiveBranches);
		m_statusTimer->start();

		refreshList();
	}

	void refreshList()
	{
		int selectedRow = m_hubList->currentRow();
		m_hubList->clear();

		for (size_t i = 0; i < g_master_hubs.size(); i++) {
			const auto &hub = g_master_hubs[i];

			bool anyActive = false;
			int runningCount = 0;
			for (const auto &d : hub->destinations) {
				if (d->is_active) {
					anyActive = true;
					runningCount++;
				}
			}

			QString title = QString::fromStdString(hub->name);

			QString srcStr = QString("Source: %1").arg(QString::fromStdString(hub->source_type));
			if (hub->source_type == "Scene" && !hub->scene_name.empty())
				srcStr += QString(" (%1)").arg(QString::fromStdString(hub->scene_name));
			else if (hub->source_type == "Source" && !hub->source_name.empty())
				srcStr += QString(" (%1)").arg(QString::fromStdString(hub->source_name));

			QString methodStr = QString::fromStdString(hub->capture_method);
			if (methodStr.contains("Render Callback")) methodStr = "Render CB";
			else if (methodStr.contains("Encoder Callback")) methodStr = "Encoder CB";
			else if (methodStr.contains("Output Callback")) methodStr = "Output CB";
			else if (methodStr.contains("Filter Callback")) methodStr = "Filter CB";

			QString line2 = QString("%1  |  %2  |  %3 (%4 kbps)")
			                    .arg(srcStr, methodStr, QString::fromStdString(hub->gpu_encoder_type), QString::number(hub->bitrate_kbps));
			QString line3 = QString("Destinations: %1 running / %2 total  (Double-click to configure)")
			                    .arg(QString::number(runningCount), QString::number(hub->destinations.size()));

			QListWidgetItem *item = new QListWidgetItem(title + "\n" + line2 + "\n" + line3);
			if (anyActive) {
				item->setForeground(QBrush(QColor(50, 205, 80)));
			} else {
				item->setForeground(QBrush(QColor(200, 205, 215)));
			}
			m_hubList->addItem(item);
		}

		if (selectedRow >= 0 && selectedRow < m_hubList->count()) {
			m_hubList->setCurrentRow(selectedRow);
		} else if (m_hubList->count() > 0) {
			m_hubList->setCurrentRow(0);
		}
	}

	void refreshTable()
	{
		refreshList();
	}

private:
	void onConfigureClicked()
	{
		int row = m_hubList->currentRow();
		if (row >= 0) openDetailDialog(row);
	}

	void pollActiveBranches()
	{
		if (m_modalOpen) return;
		bool anyStopped = false;
		for (auto &hub : g_master_hubs) {
			for (auto &dest : hub->destinations) {
				if (!dest->is_active) continue;
				bool stillActive = false;
				if (dest->type == DEST_TYPE_WEBRTC) {
					stillActive = dest->webrtc_branch && gst_webrtc_branch_is_active(dest->webrtc_branch);
				} else {
					gst_hub_branch_t *br = get_dest_hub_branch(dest.get());
					stillActive = br && gst_render_hub_is_branch_active(br);
				}
				if (!stillActive) {
					blog(LOG_WARNING, "[obs-gstreamer-dock] Destination '%s' stopped or quarantined; synchronizing dock state",
						dest->name.c_str());
					stop_destination(hub.get(), dest.get());
					anyStopped = true;
				}
			}
		}
		if (anyStopped) {
			refreshList();
		}
	}

	void openDetailDialog(int row)
	{
		if (row < 0 || row >= (int)g_master_hubs.size()) return;
		m_modalOpen = true;
		GstMasterDetailDialog dlg(g_master_hubs[row], this);
		dlg.exec();
		m_modalOpen = false;
		export_dock_status_json();
		refreshList();
	}

	void onAddMasterClicked()
	{
		auto hub = std::make_shared<GstMasterHub>();
		hub->name = "Master Hub " + std::to_string(g_master_hubs.size() + 1);

		/* Add default RTSP destination */
		auto defaultRtsp = std::make_shared<GstDestination>();
		defaultRtsp->name = "RTSP Main";
		hub->destinations.push_back(defaultRtsp);

		g_master_hubs.push_back(hub);
		export_dock_status_json();
		refreshList();
		m_hubList->setCurrentRow((int)g_master_hubs.size() - 1);
	}

	void onDeleteMasterClicked()
	{
		int row = m_hubList->currentRow();
		if (row >= 0 && row < (int)g_master_hubs.size()) {
			/* Stop all destinations on this hub */
			for (auto &dest : g_master_hubs[row]->destinations) {
				stop_destination(g_master_hubs[row].get(), dest.get());
			}
			g_master_hubs.erase(g_master_hubs.begin() + row);
			export_dock_status_json();
			refreshList();
		}
	}

	void onMoveUpClicked()
	{
		int row = m_hubList->currentRow();
		if (row > 0 && row < (int)g_master_hubs.size()) {
			std::swap(g_master_hubs[row], g_master_hubs[row - 1]);
			export_dock_status_json();
			refreshList();
			m_hubList->setCurrentRow(row - 1);
		}
	}

	void onMoveDownClicked()
	{
		int row = m_hubList->currentRow();
		if (row >= 0 && row < (int)g_master_hubs.size() - 1) {
			std::swap(g_master_hubs[row], g_master_hubs[row + 1]);
			export_dock_status_json();
			refreshList();
			m_hubList->setCurrentRow(row + 1);
		}
	}

	QListWidget *m_hubList;
	QTimer *m_statusTimer = nullptr;
	bool m_modalOpen = false;
};

static bool pipeline_targets_local_rtsp(const char *pipeline, const std::string &port, const std::string &mount)
{
	if (!pipeline || !pipeline[0])
		return false;

	std::string normPort = port.empty() ? "8554" : port;
	std::string normMount = mount.empty() ? "/live" : mount;
	if (!normMount.empty() && normMount[0] != '/')
		normMount.insert(normMount.begin(), '/');

	std::string lowerPipe(pipeline);
	std::transform(lowerPipe.begin(), lowerPipe.end(), lowerPipe.begin(),
		[](unsigned char c) { return (char)std::tolower(c); });

	const char *const hosts[] = { "127.0.0.1", "localhost", "[::1]", "0.0.0.0" };
	for (const char *host : hosts) {
		std::string prefix = std::string("rtsp://") + host + ":" + normPort;
		size_t pos = 0;
		while ((pos = lowerPipe.find(prefix, pos)) != std::string::npos) {
			size_t after = pos + prefix.size();
			if (after >= lowerPipe.size())
				return true;
			char next = lowerPipe[after];
			if (next == '/') {
				std::string lowerMount = normMount;
				std::transform(lowerMount.begin(), lowerMount.end(), lowerMount.begin(),
					[](unsigned char c) { return (char)std::tolower(c); });
				if (lowerPipe.compare(after, lowerMount.size(), lowerMount) == 0) {
					size_t mAfter = after + lowerMount.size();
					if (mAfter >= lowerPipe.size() || lowerPipe[mAfter] == '?' ||
					    lowerPipe[mAfter] == '"' || lowerPipe[mAfter] == '\'' ||
					    std::isspace((unsigned char)lowerPipe[mAfter]) ||
					    lowerPipe[mAfter] == '/') {
						return true;
					}
				}
			} else if (next == '?' || next == '"' || next == '\'' ||
			           std::isspace((unsigned char)next)) {
				return true;
			}
			pos = after;
		}
	}
	return false;
}

static void schedule_rtsp_source_refresh(const std::string &port, const std::string &mount)
{
	if (!g_dock_widget)
		return;
	QPointer<GstMasterDockWidget> dockGuard(g_dock_widget);
	QTimer::singleShot(350, g_dock_widget, [dockGuard, port, mount]() {
		if (!dockGuard)
			return;

		struct RefreshCtx {
			std::string port;
			std::string mount;
			std::vector<obs_source_t *> targets;
		} ctx{ port, mount, {} };

		obs_enum_sources([](void *param, obs_source_t *src) -> bool {
			if (!src) return true;
			auto *c = static_cast<RefreshCtx *>(param);
			const char *id = obs_source_get_id(src);
			if (!id || (strcmp(id, "gstreamer-source") != 0 && strcmp(id, "gstreamer-source-video") != 0))
				return true;

			obs_data_t *s = obs_source_get_settings(src);
			if (!s) return true;

			const char *pipe = obs_data_get_string(s, "pipeline");
			bool stop_on_hide = obs_data_get_bool(s, "stop_on_hide");
			obs_data_release(s);

			if (!pipeline_targets_local_rtsp(pipe, c->port, c->mount))
				return true;
			if (stop_on_hide && !obs_source_showing(src))
				return true;

			enum obs_media_state state = obs_source_media_get_state(src);
			if (state == OBS_MEDIA_STATE_PLAYING ||
			    state == OBS_MEDIA_STATE_OPENING ||
			    state == OBS_MEDIA_STATE_BUFFERING) {
				return true;
			}

			obs_source_t *ref = obs_source_get_ref(src);
			if (ref)
				c->targets.push_back(ref);
			return true;
		}, &ctx);

		for (obs_source_t *src : ctx.targets) {
			obs_data_t *s = obs_source_get_settings(src);
			if (s) {
				obs_source_update(src, s);
				obs_data_release(s);
			}
			obs_source_release(src);
		}
	});
}

static void refresh_dock_table()
{
	if (g_dock_widget)
		g_dock_widget->refreshTable();
}

/* --------------------------------------------------------------------------
 * Module Lifecycle Entry Points
 * -------------------------------------------------------------------------- */
extern "C" {

static void stop_all_hub_pipelines(const char *reason)
{
	blog(LOG_INFO, "[obs-gstreamer-dock] Stopping all active Master Hubs (%s)", reason ? reason : "cleanup");
	for (auto &hub : g_master_hubs) {
		for (auto &dest : hub->destinations) {
			stop_destination(hub.get(), dest.get());
		}
		cleanup_unused_master_pipeline(hub.get());
	}
	export_dock_status_json();
	if (g_dock_widget) {
		g_dock_widget->refreshTable();
	}
}

static void on_frontend_event(enum obs_frontend_event event, void *private_data)
{
	(void)private_data;
	if (event == OBS_FRONTEND_EVENT_EXIT) {
		g_exiting = true;
		stop_all_hub_pipelines("OBS_FRONTEND_EVENT_EXIT");
		return;
	}
	if (event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP) {
		stop_all_hub_pipelines("OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP");
		return;
	}
	if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING && !g_exiting) {
		if (g_master_hubs.empty()) {
			auto defaultHub = std::make_shared<GstMasterHub>();
			defaultHub->name = "Program Master Hub";
			auto defaultRtsp = std::make_shared<GstDestination>();
			defaultRtsp->name = "Default RTSP";
			defaultHub->destinations.push_back(defaultRtsp);

			auto defaultWebRTC = std::make_shared<GstDestination>();
			defaultWebRTC->type = DEST_TYPE_WEBRTC;
			defaultWebRTC->name = "Default WebRTC";
			defaultWebRTC->webrtc_port = "8888";
			defaultWebRTC->autostart = true;
			defaultHub->destinations.push_back(defaultWebRTC);

			g_master_hubs.push_back(defaultHub);
		}

		/* Check for autostart destinations once frontend finished loading */
		for (auto &hub : g_master_hubs) {
			for (auto &dest : hub->destinations) {
				if (dest->enabled && dest->autostart && !dest->is_active) {
					blog(LOG_INFO, "[obs-gstreamer-dock] Autostarting destination '%s' for hub '%s'",
						dest->name.c_str(), hub->name.c_str());
					start_destination(hub.get(), dest.get());
				}
			}
		}

		if (g_dock_widget) {
			g_dock_widget->refreshTable();
		}

		export_dock_status_json();
	}
}

static void on_frontend_save_load(obs_data_t *save_data, bool saving, void *private_data)
{
	(void)private_data;
	if (saving) {
		save_dock_config(save_data);
		blog(LOG_INFO, "[obs-gstreamer-dock] Saved %zu Master Hub(s) to OBS scene collection",
			g_master_hubs.size());
	} else {
		load_dock_config(save_data);
		blog(LOG_INFO, "[obs-gstreamer-dock] Restored %zu Master Hub(s) from OBS scene collection",
			g_master_hubs.size());
		export_dock_status_json();
		if (g_dock_widget)
			g_dock_widget->refreshTable();
	}
}

void gstreamer_dock_register(void)
{
	/* Register dock into OBS Studio early during obs_module_load so OBS UI layout restoration knows about it */
#if defined(__GNUC__) || defined(__clang__)
	const bool can_add_dock = (obs_frontend_add_dock_by_id != nullptr);
#else
	const bool can_add_dock = true;
#endif
	if (!g_dock_widget && can_add_dock) {
		g_dock_widget = new GstMasterDockWidget();
		g_dock_widget->refreshTable();

		obs_frontend_add_dock_by_id(
			"gstreamer_master_pipeline_dock",
			"GStreamer Master Hub",
			(void *)g_dock_widget
		);

		blog(LOG_INFO, "[obs-gstreamer-dock] Registered GStreamer Master Hub dock early during module load");
	}

	obs_frontend_add_save_callback(on_frontend_save_load, nullptr);
	obs_frontend_add_event_callback(on_frontend_event, nullptr);
}

void gstreamer_dock_unregister(void)
{
	g_exiting = true;

	/* Stop any remaining active destinations and clean up any leftover master pipelines */
	for (auto &hub : g_master_hubs) {
		for (auto &dest : hub->destinations) {
			stop_destination(hub.get(), dest.get());
		}
		cleanup_unused_master_pipeline(hub.get());
	}

	g_master_hubs.clear();
	obs_frontend_remove_save_callback(on_frontend_save_load, nullptr);
	obs_frontend_remove_event_callback(on_frontend_event, nullptr);

	if (g_dock_widget) {
		g_dock_widget = nullptr;
	}

	blog(LOG_INFO, "[obs-gstreamer-dock] Unregistered GStreamer Master Hub dock");
}

}
