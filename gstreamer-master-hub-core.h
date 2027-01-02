/*
 * obs-gstreamer: Pure-C Core Logic for v4.4 Client-Aware Master Encoder Fan-Out
 *
 * Contains zero GStreamer/OBS/Qt dependencies so the exact production algorithms
 * can be compiled into obs-gstreamer and verified standalone with gcc.
 */

#ifndef GSTREAMER_MASTER_HUB_CORE_H
#define GSTREAMER_MASTER_HUB_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Constants & Tunable Defaults (v4.4)
 * ========================================================================= */

#define HUB_VIDEO_QUEUE_CAP          8
#define HUB_OPUS_QUEUE_CAP           16
#define HUB_AAC_QUEUE_CAP            16

#define HUB_VIDEO_DRAIN_QUOTA        2
#define HUB_OPUS_DRAIN_QUOTA         4
#define HUB_AAC_DRAIN_QUOTA          4

#define HUB_PUSH_BUDGET_US           500
#define HUB_PUSH_BUDGET_NS           ((uint64_t)HUB_PUSH_BUDGET_US * 1000ULL)
#define HUB_OVERRUN_CONSEC_LIMIT     3
#define HUB_OVERRUN_WINDOW_LIMIT     10
#define HUB_OVERRUN_WINDOW_NS        1000000000ULL /* 1s */

#define HUB_RECOV_WATCHDOG_NS        1000000000ULL /* 1s */
#define HUB_IDR_COALESCE_NS          250000000ULL  /* 250 ms */

#define HUB_MAX_TEARDOWN_RETAINED    16
#define HUB_MAX_TEARDOWN_WORKERS     4
#define HUB_TEARDOWN_EOS_WAIT_NS     5000000000ULL /* 5s */
#define HUB_TEARDOWN_HUNG_NS         5000000000ULL /* 5s */
#define HUB_SHUTDOWN_WAIT_NS         3000000000ULL /* 3s */

#define HUB_PS_MAX_BYTES             4096
#define HUB_MAX_NALS_PER_AU          256
#define HUB_LATENCY_WINDOW_SIZE      256

#define HUB_RECONNECT_RESET_NS       10000000000ULL /* >10s STREAMING resets backoff */

/* =========================================================================
 * Track & PTS Mode Enums
 * ========================================================================= */

typedef enum {
	HUB_TRACK_VIDEO = 0,
	HUB_TRACK_OPUS  = 1,
	HUB_TRACK_AAC   = 2,
	HUB_TRACK_COUNT = 3
} hub_track_t;

typedef enum {
	HUB_AUDIO_OPUS  = 0,
	HUB_AUDIO_AAC   = 1,
	HUB_AUDIO_COUNT = 2
} hub_audio_track_t;

typedef enum {
	HUB_PTS_REBASE_ZERO      = 0, /* Newly created pipeline / appsrc only */
	HUB_PTS_REBASE_BRANCH_RT = 1  /* Persistent PLAYING listeners */
} hub_pts_mode_t;

typedef enum {
	HUB_CODEC_H264 = 0,
	HUB_CODEC_H265 = 1
} hub_video_codec_t;

/* =========================================================================
 * Per-Track Latency / Residence-Time Percentiles (p50 / p95 / p99 / max)
 * ========================================================================= */

typedef struct {
	uint64_t p50_ns;
	uint64_t p95_ns;
	uint64_t p99_ns;
	uint64_t max_ns;
	uint64_t total_count;
} hub_latency_snapshot_t;

typedef struct {
	uint64_t samples[HUB_LATENCY_WINDOW_SIZE];
	size_t   count;
	size_t   cursor;
	uint64_t max_ns;
	uint64_t total_count;
} hub_latency_stats_t;

void hub_latency_stats_init(hub_latency_stats_t *st);
void hub_latency_stats_record(hub_latency_stats_t *st, uint64_t value_ns);
void hub_latency_stats_snapshot(const hub_latency_stats_t *st, hub_latency_snapshot_t *out);

/* =========================================================================
 * Bounded Short-Lock SPSC Ring Control (indices, timestamps, atomic drop flag)
 * ========================================================================= */

typedef struct {
	size_t   cap;
	size_t   head;
	size_t   tail;
	size_t   len;
	size_t   peak_len;
	uint64_t drop_count;
	bool     dropped_since_last_pop;
} hub_ring_ctrl_t;

void hub_ring_ctrl_init(hub_ring_ctrl_t *r, size_t cap);
/* Returns slot index to write. If evicted_idx_out != NULL and queue was full,
 * *did_evict is set true and *evicted_idx_out receives the oldest slot index
 * to release outside the leaf lock. */
size_t hub_ring_ctrl_push(hub_ring_ctrl_t *r, bool *did_evict, size_t *evicted_idx_out);
/* Returns false if empty. Atomically pops head and reads+clears dropped_since_last_pop. */
bool hub_ring_ctrl_pop(hub_ring_ctrl_t *r, size_t *popped_idx_out, bool *had_drop_out);

/* =========================================================================
 * Bounded Fair Round-Robin Dispatcher Scheduler
 * ========================================================================= */

typedef struct {
	int quotas[HUB_TRACK_COUNT];
	int next_start_track;
} hub_rr_sched_t;

void hub_rr_sched_init(hub_rr_sched_t *s);
void hub_rr_sched_order(hub_rr_sched_t *s, hub_track_t order_out[HUB_TRACK_COUNT], int quotas_out[HUB_TRACK_COUNT]);

/* =========================================================================
 * H.264 & H.265 Annex-B Scanner & Canonical Recovery-AU Construction
 * ========================================================================= */

typedef struct {
	size_t   offset;         /* offset of start code in input buffer */
	size_t   payload_offset; /* offset of first NAL header byte */
	size_t   payload_len;    /* bytes excluding start code & trailing padding */
	size_t   sc_len;         /* 3 or 4 */
	uint8_t  nal_type;       /* H.264: b0 & 0x1F; H.265: (b0 >> 1) & 0x3F */
	uint8_t  temporal_id_p1; /* H.265: b1 & 0x07 (must be >= 1); 0 for H.264 */
} hub_nal_t;

typedef struct {
	hub_nal_t nals[HUB_MAX_NALS_PER_AU];
	size_t    count;
	bool      malformed;
} hub_nal_list_t;

typedef struct {
	bool     valid;
	uint32_t id;                /* sps_id / pps_id / vps_id */
	uint32_t referenced_sps_id; /* PPS only */
	uint32_t referenced_vps_id; /* H.265 SPS only */
	uint64_t cache_encoder_gen;
	uint8_t  data[HUB_PS_MAX_BYTES]; /* stripped payload (no start code) */
	size_t   size;
} hub_ps_entry_t;

typedef struct {
	uint64_t       encoder_gen;
	hub_ps_entry_t h264_sps;
	hub_ps_entry_t h264_pps;
	hub_ps_entry_t h265_vps;
	hub_ps_entry_t h265_sps;
	hub_ps_entry_t h265_pps;
	uint64_t       ps_validation_reject_count;
} hub_ps_cache_t;

typedef enum {
	HUB_AU_FORWARD_DELTA = 0, /* Not an IDR (cache any valid PS; do not recover) */
	HUB_AU_RECOVERY_OK   = 1, /* Valid canonical recovery AU written to out_buf */
	HUB_AU_REJECTED      = 2  /* Malformed, missing PS, stale gen, multi-ID, or mismatched ref */
} hub_au_result_t;

void hub_ps_cache_init(hub_ps_cache_t *c, uint64_t encoder_gen);
void hub_ps_cache_reset(hub_ps_cache_t *c, uint64_t new_encoder_gen);

/* RBSP unescaping (removes 0x03 after 0x00 0x00) and Exp-Golomb ue(v) reader */
size_t hub_rbsp_unescape(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap);

/* Scan Annex-B buffer into ordered NAL list (3-byte and 4-byte start codes) */
bool hub_annexb_scan(const uint8_t *data, size_t size, hub_video_codec_t codec, hub_nal_list_t *out);

/* Parse H.264 / H.265 parameter set IDs from stripped NAL payload (no start code) */
bool hub_h264_parse_sps_id(const uint8_t *nal, size_t len, uint32_t *sps_id_out);
bool hub_h264_parse_pps_ids(const uint8_t *nal, size_t len, uint32_t *pps_id_out, uint32_t *sps_id_out);
bool hub_h264_parse_idr_pps_id(const uint8_t *nal, size_t len, uint32_t *pps_id_out);

bool hub_h265_parse_vps_id(const uint8_t *nal, size_t len, uint32_t *vps_id_out);
bool hub_h265_parse_sps_ids(const uint8_t *nal, size_t len, uint32_t *sps_id_out, uint32_t *vps_id_out);
bool hub_h265_parse_pps_ids(const uint8_t *nal, size_t len, uint32_t *pps_id_out, uint32_t *sps_id_out);
bool hub_h265_parse_idr_pps_id(const uint8_t *nal, size_t len, uint32_t *pps_id_out);

/*
 * Canonical recovery-AU builder (H.264 & H.265).
 * - If is_delta_unit is true, buffer is NEVER eligible as a recovery IDR.
 *   Valid single-pair parameter sets are still cached for subsequent AUs.
 * - For eligible IDR AUs:
 *   - Only PS appearing BEFORE first IDR count as usable inline.
 *   - Multiple distinct IDs or mismatched references are rejected (logged via reject_reason).
 *   - Output order:
 *       H.264: [AUD] -> SPS -> PPS -> remaining AU NALs (no duplicate pre-IDR PS/AUD)
 *       H.265: [AUD] -> VPS -> SPS -> PPS -> remaining AU NALs (no duplicate pre-IDR PS/AUD)
 *   - Post-IDR valid PS are inspected ONLY after deciding this IDR, to update cache for future AUs.
 * - On HUB_AU_RECOVERY_OK, *out_buf is allocated with malloc() or written into caller buffer.
 *   Caller provides out_buf / out_cap; required size is written to *out_size.
 */
hub_au_result_t hub_build_canonical_recovery_au(
	hub_ps_cache_t *cache,
	hub_video_codec_t codec,
	const uint8_t *in_data,
	size_t in_size,
	bool is_delta_unit,
	uint8_t *out_buf,
	size_t out_cap,
	size_t *out_size,
	const char **reject_reason_out);

/* =========================================================================
 * Order-Independent Recovery Token Correlation (under sub->lock)
 * ========================================================================= */

typedef enum {
	HUB_RECOV_WAIT_IDR  = 0,
	HUB_RECOV_PENDING   = 1,
	HUB_RECOV_STREAMING = 2
} hub_recov_state_t;

typedef struct {
	hub_recov_state_t state;
	uint64_t          branch_gen;
	uint64_t          recovery_token;
	uint64_t          attempt_start_ns;
	bool              token_valid;
	bool              push_accepted;
	bool              probe_observed;
} hub_recov_corr_t;

void hub_recov_init(hub_recov_corr_t *rc, uint64_t branch_gen);
void hub_recov_invalidate(hub_recov_corr_t *rc);
void hub_recov_bump_branch_gen(hub_recov_corr_t *rc);
/* Begins a new recovery attempt; returns assigned recovery_token. */
uint64_t hub_recov_begin_attempt(hub_recov_corr_t *rc, uint64_t now_ns);
/* Called from appsrc src-pad probe (any order relative to push return). Returns true if transitioned to STREAMING. */
bool hub_recov_on_probe(hub_recov_corr_t *rc, uint64_t branch_gen, uint64_t token);
/* Called from dispatcher on push_buffer() return. Returns true if transitioned to STREAMING. */
bool hub_recov_on_push_result(hub_recov_corr_t *rc, uint64_t branch_gen, uint64_t token, bool flow_ok);
/* Watchdog check for dropped accepted recovery IDR (no probe within timeout). Returns true if re-armed WAIT_IDR. */
bool hub_recov_check_watchdog(hub_recov_corr_t *rc, uint64_t now_ns, uint64_t timeout_ns);

/* =========================================================================
 * Push-Duration Budget & Quarantine Tracker
 * ========================================================================= */

typedef struct {
	uint32_t consec_overruns;
	uint64_t window_start_ns;
	uint32_t window_overruns;
	uint64_t total_overruns;
	uint64_t quarantine_count;
} hub_push_budget_t;

void hub_push_budget_init(hub_push_budget_t *b);
/* Returns true if subscriber should be immediately quarantined. */
bool hub_push_budget_record(hub_push_budget_t *b, uint64_t duration_ns, uint64_t now_ns);

/* =========================================================================
 * Lifetime-Typed Callback Accounting (core counter transitions)
 * ========================================================================= */

typedef struct {
	bool     closing;
	uint64_t generation;
	uint32_t oneshot_in_flight;
	uint32_t source_refs;
	uint32_t active_cb_exec_count;
} hub_cb_acct_t;

void hub_cb_acct_init(hub_cb_acct_t *a);
bool hub_cb_acct_begin_oneshot(hub_cb_acct_t *a);
bool hub_cb_acct_end_oneshot(hub_cb_acct_t *a);   /* returns true if all 0 */
bool hub_cb_acct_attach_source(hub_cb_acct_t *a);
bool hub_cb_acct_destroy_source(hub_cb_acct_t *a); /* returns true if all 0 */
bool hub_cb_acct_enter_cb(hub_cb_acct_t *a);
bool hub_cb_acct_leave_cb(hub_cb_acct_t *a);       /* returns true if all 0 */
void hub_cb_acct_begin_close(hub_cb_acct_t *a);
bool hub_cb_acct_is_drained(const hub_cb_acct_t *a);

/* =========================================================================
 * Non-Double-Counted Teardown Budget State Machine
 * ========================================================================= */

typedef enum {
	HUB_TD_NONE         = 0,
	HUB_TD_QUEUED       = 1,
	HUB_TD_RUNNING      = 2,
	HUB_TD_HUNG         = 3,
	HUB_TD_STUCK_REAPER = 4,
	HUB_TD_DONE         = 5,
	HUB_TD_ROLLED_BACK  = 6
} hub_td_state_t;

typedef struct {
	hub_td_state_t state;
	bool           released;
} hub_td_job_t;

typedef struct {
	int      retained_bundles;      /* 0..HUB_MAX_TEARDOWN_RETAINED */
	int      worker_slots_occupied; /* 0..HUB_MAX_TEARDOWN_WORKERS */
	int      hung_worker_count;     /* subset of worker_slots_occupied */
	uint64_t stuck_reaper_count;
	uint64_t overflow_count;
	uint64_t rejected_count;
} hub_td_budget_t;

void hub_td_budget_init(hub_td_budget_t *b);
bool hub_td_budget_reserve(hub_td_budget_t *b, hub_td_job_t *job);
void hub_td_budget_rollback(hub_td_budget_t *b, hub_td_job_t *job);
bool hub_td_budget_start_run(hub_td_budget_t *b, hub_td_job_t *job);
void hub_td_budget_mark_hung(hub_td_budget_t *b, hub_td_job_t *job);
void hub_td_budget_mark_stuck_reaper(hub_td_budget_t *b, hub_td_job_t *job);
void hub_td_budget_mark_done(hub_td_budget_t *b, hub_td_job_t *job);

/* =========================================================================
 * Event-Driven Master State Reconciliation Logic
 * ========================================================================= */

typedef enum {
	HUB_PSTATE_NULL    = 1,
	HUB_PSTATE_READY   = 2,
	HUB_PSTATE_PAUSED  = 3,
	HUB_PSTATE_PLAYING = 4
} hub_pstate_t;

typedef struct {
	uint64_t     pipe_gen;
	uint64_t     state_generation;
	bool         state_wake_pending;
	bool         pending_async;
	hub_pstate_t pending_target;
	bool         activation_epoch_started;
	bool         pipeline_failed;
	int          active_subs;
} hub_state_ctrl_t;

void hub_state_ctrl_init(hub_state_ctrl_t *sc);
hub_pstate_t hub_state_ctrl_desired(const hub_state_ctrl_t *sc);
void hub_state_ctrl_on_active_changed(hub_state_ctrl_t *sc, int new_active_subs);
bool hub_state_ctrl_on_bus_error(hub_state_ctrl_t *sc, uint64_t msg_pipe_gen);
void hub_state_ctrl_on_encoder_recreate(hub_state_ctrl_t *sc);
/* Returns true if caller should return to g_cond_wait() (pending async, never spin). */
bool hub_state_ctrl_reconcile(
	hub_state_ctrl_t *sc,
	uint64_t req_gen,
	hub_pstate_t cur_state,
	bool has_pending_state,
	hub_pstate_t pend_state,
	bool set_state_failed,
	bool *should_call_set_state_out,
	hub_pstate_t *target_out,
	bool *should_start_new_epoch_out);

/* =========================================================================
 * Audio Clamp, Raw-PCM Ceiling Trim & Auto-Reconnect Backoff
 * ========================================================================= */

typedef struct {
	bool     has_last_pts;
	uint64_t last_pts;
	uint64_t last_dur;
	uint64_t drop_count;
	uint64_t dropped_duration_ns;
	bool     need_discont;
} hub_audio_pts_state_t;

void hub_audio_pts_init(hub_audio_pts_state_t *st);
/* Strictly-increasing gap-preserving PTS clamp. */
uint64_t hub_audio_clamp_pts(hub_audio_pts_state_t *st, uint64_t mapped_pts, uint64_t duration, bool *discont_out);

/* Ceiling raw-PCM frame trim matching gst_util_uint64_scale_ceil(delta_ns, sample_rate, 1e9) */
uint32_t hub_pcm_trim_frames_ceil(uint64_t delta_ns, uint32_t sample_rate, uint32_t max_frames);

typedef enum {
	HUB_RECONN_STOPPED    = 0,
	HUB_RECONN_CONNECTING = 1,
	HUB_RECONN_STREAMING  = 2,
	HUB_RECONN_BACKOFF    = 3
} hub_reconn_state_t;

typedef struct {
	hub_reconn_state_t state;
	uint32_t           attempt;
	uint64_t           streaming_start_ns;
	uint32_t           last_delay_ms;
} hub_reconn_t;

void hub_reconn_init(hub_reconn_t *r);
void hub_reconn_on_connecting(hub_reconn_t *r);
void hub_reconn_on_streaming(hub_reconn_t *r, uint64_t now_ns);
/* Returns backoff delay in milliseconds: 1000, 2000, 4000, 8000, 15000 (capped).
 * Resets attempt counter first if previously STREAMING for >10s. */
uint32_t hub_reconn_on_disconnect(hub_reconn_t *r, uint64_t now_ns);
void hub_reconn_on_stop(hub_reconn_t *r);

#ifdef __cplusplus
}
#endif

#endif /* GSTREAMER_MASTER_HUB_CORE_H */
