/*
 * obs-gstreamer: Pure-C Core Logic for v4.4 Client-Aware Master Encoder Fan-Out
 */

#include "gstreamer-master-hub-core.h"

#include <string.h>

/* =========================================================================
 * Latency / Residence-Time Percentiles
 * ========================================================================= */

void hub_latency_stats_init(hub_latency_stats_t *st)
{
	if (!st) return;
	memset(st, 0, sizeof(*st));
}

void hub_latency_stats_record(hub_latency_stats_t *st, uint64_t value_ns)
{
	if (!st) return;
	st->samples[st->cursor] = value_ns;
	st->cursor = (st->cursor + 1) % HUB_LATENCY_WINDOW_SIZE;
	if (st->count < HUB_LATENCY_WINDOW_SIZE)
		st->count++;
	if (value_ns > st->max_ns)
		st->max_ns = value_ns;
	st->total_count++;
}

static void sort_u64_insertion(uint64_t *arr, size_t n)
{
	for (size_t i = 1; i < n; i++) {
		uint64_t key = arr[i];
		size_t j = i;
		while (j > 0 && arr[j - 1] > key) {
			arr[j] = arr[j - 1];
			j--;
		}
		arr[j] = key;
	}
}

void hub_latency_stats_snapshot(const hub_latency_stats_t *st, hub_latency_snapshot_t *out)
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	if (!st || st->count == 0) return;

	uint64_t sorted[HUB_LATENCY_WINDOW_SIZE];
	memcpy(sorted, st->samples, st->count * sizeof(uint64_t));
	sort_u64_insertion(sorted, st->count);

	size_t n = st->count;
	size_t i50 = (n - 1) * 50 / 100;
	size_t i95 = (n - 1) * 95 / 100;
	size_t i99 = (n - 1) * 99 / 100;

	out->p50_ns = sorted[i50];
	out->p95_ns = sorted[i95];
	out->p99_ns = sorted[i99];
	out->max_ns = st->max_ns;
	out->total_count = st->total_count;
}

/* =========================================================================
 * Bounded Short-Lock SPSC Ring Control
 * ========================================================================= */

void hub_ring_ctrl_init(hub_ring_ctrl_t *r, size_t cap)
{
	if (!r) return;
	memset(r, 0, sizeof(*r));
	r->cap = cap;
}

size_t hub_ring_ctrl_push(hub_ring_ctrl_t *r, bool *did_evict, size_t *evicted_idx_out)
{
	if (did_evict) *did_evict = false;
	if (!r || r->cap == 0) return 0;

	if (r->len == r->cap) {
		size_t evicted = r->head;
		r->head = (r->head + 1) % r->cap;
		r->len--;
		r->drop_count++;
		r->dropped_since_last_pop = true;
		if (did_evict) *did_evict = true;
		if (evicted_idx_out) *evicted_idx_out = evicted;
	}

	size_t slot = r->tail;
	r->tail = (r->tail + 1) % r->cap;
	r->len++;
	if (r->len > r->peak_len)
		r->peak_len = r->len;
	return slot;
}

bool hub_ring_ctrl_pop(hub_ring_ctrl_t *r, size_t *popped_idx_out, bool *had_drop_out)
{
	if (had_drop_out) *had_drop_out = false;
	if (!r || r->len == 0) return false;

	size_t slot = r->head;
	r->head = (r->head + 1) % r->cap;
	r->len--;
	if (popped_idx_out) *popped_idx_out = slot;
	if (had_drop_out) *had_drop_out = r->dropped_since_last_pop;
	r->dropped_since_last_pop = false;
	return true;
}

/* =========================================================================
 * Bounded Fair Round-Robin Dispatcher Scheduler
 * ========================================================================= */

void hub_rr_sched_init(hub_rr_sched_t *s)
{
	if (!s) return;
	s->quotas[HUB_TRACK_VIDEO] = HUB_VIDEO_DRAIN_QUOTA;
	s->quotas[HUB_TRACK_OPUS]  = HUB_OPUS_DRAIN_QUOTA;
	s->quotas[HUB_TRACK_AAC]   = HUB_AAC_DRAIN_QUOTA;
	s->next_start_track = HUB_TRACK_VIDEO;
}

void hub_rr_sched_order(hub_rr_sched_t *s, hub_track_t order_out[HUB_TRACK_COUNT], int quotas_out[HUB_TRACK_COUNT])
{
	int start = s ? (s->next_start_track % HUB_TRACK_COUNT) : 0;
	for (int i = 0; i < HUB_TRACK_COUNT; i++) {
		int t = (start + i) % HUB_TRACK_COUNT;
		order_out[i] = (hub_track_t)t;
		quotas_out[i] = s ? s->quotas[t] : 1;
	}
	if (s)
		s->next_start_track = (start + 1) % HUB_TRACK_COUNT;
}

/* =========================================================================
 * Bitstream Reader & RBSP Unescaping
 * ========================================================================= */

typedef struct {
	const uint8_t *data;
	size_t         size;
	size_t         bit_pos;
} hub_bitreader_t;

static void br_init(hub_bitreader_t *br, const uint8_t *data, size_t size)
{
	br->data = data;
	br->size = size;
	br->bit_pos = 0;
}

static bool br_read_bit(hub_bitreader_t *br, uint32_t *out)
{
	size_t byte_idx = br->bit_pos >> 3;
	if (byte_idx >= br->size)
		return false;
	uint32_t shift = 7 - (uint32_t)(br->bit_pos & 7);
	*out = (uint32_t)((br->data[byte_idx] >> shift) & 1U);
	br->bit_pos++;
	return true;
}

static bool br_read_bits(hub_bitreader_t *br, uint32_t n, uint32_t *out)
{
	if (n > 32) return false;
	uint32_t v = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t b = 0;
		if (!br_read_bit(br, &b))
			return false;
		v = (v << 1) | b;
	}
	*out = v;
	return true;
}

static bool br_read_ue(hub_bitreader_t *br, uint32_t *out)
{
	uint32_t zeros = 0;
	uint32_t bit = 0;
	while (zeros < 32) {
		if (!br_read_bit(br, &bit))
			return false;
		if (bit == 1)
			break;
		zeros++;
	}
	if (zeros >= 32)
		return false;
	if (zeros == 0) {
		*out = 0;
		return true;
	}
	uint32_t suffix = 0;
	if (!br_read_bits(br, zeros, &suffix))
		return false;
	*out = ((1U << zeros) - 1U) + suffix;
	return true;
}

size_t hub_rbsp_unescape(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap)
{
	if (!src || !dst) return 0;
	size_t out = 0;
	size_t zeros = 0;
	for (size_t i = 0; i < src_len; i++) {
		uint8_t b = src[i];
		if (zeros >= 2 && b == 0x03) {
			/* Reject invalid trailing emulation prevention byte */
			if (i + 1 < src_len && src[i + 1] > 0x03)
				return 0;
			zeros = 0;
			continue;
		}
		if (out >= dst_cap)
			return out;
		dst[out++] = b;
		if (b == 0x00)
			zeros++;
		else
			zeros = 0;
	}
	return out;
}

/* =========================================================================
 * Annex-B Start-Code Scanner (H.264 & H.265)
 * ========================================================================= */

static bool find_start_code(const uint8_t *data, size_t size, size_t from, size_t *pos_out, size_t *len_out)
{
	for (size_t i = from; i + 3 <= size; i++) {
		if (data[i] == 0x00 && data[i + 1] == 0x00) {
			if (data[i + 2] == 0x01) {
				if (i > from && data[i - 1] == 0x00) {
					*pos_out = i - 1;
					*len_out = 4;
				} else {
					*pos_out = i;
					*len_out = 3;
				}
				return true;
			}
			if (i + 3 < size && data[i + 2] == 0x00 && data[i + 3] == 0x01) {
				*pos_out = i;
				*len_out = 4;
				return true;
			}
		}
	}
	return false;
}

bool hub_annexb_scan(const uint8_t *data, size_t size, hub_video_codec_t codec, hub_nal_list_t *out)
{
	if (!out) return false;
	memset(out, 0, sizeof(*out));
	if (!data || size < 4) {
		out->malformed = true;
		return false;
	}

	size_t sc_pos = 0;
	size_t sc_len = 0;
	if (!find_start_code(data, size, 0, &sc_pos, &sc_len)) {
		out->malformed = true;
		return false;
	}

	while (sc_pos < size) {
		size_t payload_start = sc_pos + sc_len;
		size_t next_pos = 0;
		size_t next_len = 0;
		bool has_next = find_start_code(data, size, payload_start, &next_pos, &next_len);
		size_t payload_end = has_next ? next_pos : size;

		/* Trim trailing zero bytes before next start code only if harmless */
		while (payload_end > payload_start && has_next && data[payload_end - 1] == 0x00) {
			payload_end--;
		}

		if (payload_end <= payload_start) {
			out->malformed = true;
			return false;
		}
		size_t payload_len = payload_end - payload_start;

		if (codec == HUB_CODEC_H265) {
			if (payload_len < 2) {
				out->malformed = true;
				return false;
			}
			uint8_t b0 = data[payload_start];
			uint8_t b1 = data[payload_start + 1];
			/* forbidden_zero_bit must be 0, nuh_temporal_id_plus1 must be >= 1 */
			if ((b0 & 0x80) != 0 || (b1 & 0x07) == 0) {
				out->malformed = true;
				return false;
			}
			if (out->count >= HUB_MAX_NALS_PER_AU) {
				out->malformed = true;
				return false;
			}
			hub_nal_t *n = &out->nals[out->count++];
			n->offset = sc_pos;
			n->payload_offset = payload_start;
			n->payload_len = payload_len;
			n->sc_len = sc_len;
			n->nal_type = (uint8_t)((b0 >> 1) & 0x3F);
			n->temporal_id_p1 = (uint8_t)(b1 & 0x07);
		} else {
			uint8_t b0 = data[payload_start];
			/* forbidden_zero_bit must be 0 */
			if ((b0 & 0x80) != 0) {
				out->malformed = true;
				return false;
			}
			if (out->count >= HUB_MAX_NALS_PER_AU) {
				out->malformed = true;
				return false;
			}
			hub_nal_t *n = &out->nals[out->count++];
			n->offset = sc_pos;
			n->payload_offset = payload_start;
			n->payload_len = payload_len;
			n->sc_len = sc_len;
			n->nal_type = (uint8_t)(b0 & 0x1F);
			n->temporal_id_p1 = 0;
		}

		if (!has_next)
			break;
		sc_pos = next_pos;
		sc_len = next_len;
	}

	return out->count > 0;
}

/* =========================================================================
 * H.264 Parameter Set & Slice Header ID Parsers
 * ========================================================================= */

bool hub_h264_parse_sps_id(const uint8_t *nal, size_t len, uint32_t *sps_id_out)
{
	if (!nal || len < 4 || len > HUB_PS_MAX_BYTES) return false;
	if ((nal[0] & 0x1F) != 7) return false;

	uint8_t rbsp[64];
	size_t scan = len - 1;
	if (scan > sizeof(rbsp)) scan = sizeof(rbsp);
	size_t rbsp_len = hub_rbsp_unescape(nal + 1, scan, rbsp, sizeof(rbsp));
	if (rbsp_len < 3) return false;

	/* Skip profile_idc (8), constraint_flags (8), level_idc (8) */
	hub_bitreader_t br;
	br_init(&br, rbsp + 3, rbsp_len - 3);
	uint32_t sps_id = 0;
	if (!br_read_ue(&br, &sps_id) || sps_id > 31)
		return false;
	if (sps_id_out) *sps_id_out = sps_id;
	return true;
}

bool hub_h264_parse_pps_ids(const uint8_t *nal, size_t len, uint32_t *pps_id_out, uint32_t *sps_id_out)
{
	if (!nal || len < 2 || len > HUB_PS_MAX_BYTES) return false;
	if ((nal[0] & 0x1F) != 8) return false;

	uint8_t rbsp[64];
	size_t scan = len - 1;
	if (scan > sizeof(rbsp)) scan = sizeof(rbsp);
	size_t rbsp_len = hub_rbsp_unescape(nal + 1, scan, rbsp, sizeof(rbsp));
	if (rbsp_len < 1) return false;

	hub_bitreader_t br;
	br_init(&br, rbsp, rbsp_len);
	uint32_t pps_id = 0, sps_id = 0;
	if (!br_read_ue(&br, &pps_id) || pps_id > 255)
		return false;
	if (!br_read_ue(&br, &sps_id) || sps_id > 31)
		return false;
	if (pps_id_out) *pps_id_out = pps_id;
	if (sps_id_out) *sps_id_out = sps_id;
	return true;
}

bool hub_h264_parse_idr_pps_id(const uint8_t *nal, size_t len, uint32_t *pps_id_out)
{
	if (!nal || len < 2) return false;
	if ((nal[0] & 0x1F) != 5) return false;

	uint8_t rbsp[32];
	size_t scan = len - 1;
	if (scan > sizeof(rbsp)) scan = sizeof(rbsp);
	size_t rbsp_len = hub_rbsp_unescape(nal + 1, scan, rbsp, sizeof(rbsp));
	if (rbsp_len < 1) return false;

	hub_bitreader_t br;
	br_init(&br, rbsp, rbsp_len);
	uint32_t first_mb = 0, slice_type = 0, pps_id = 0;
	if (!br_read_ue(&br, &first_mb)) return false;
	if (!br_read_ue(&br, &slice_type) || slice_type > 9) return false;
	if (!br_read_ue(&br, &pps_id) || pps_id > 255) return false;
	if (pps_id_out) *pps_id_out = pps_id;
	return true;
}

/* =========================================================================
 * H.265 Parameter Set & Slice Header ID Parsers
 * ========================================================================= */

bool hub_h265_parse_vps_id(const uint8_t *nal, size_t len, uint32_t *vps_id_out)
{
	if (!nal || len < 3 || len > HUB_PS_MAX_BYTES) return false;
	if (((nal[0] >> 1) & 0x3F) != 32) return false;

	uint8_t rbsp[32];
	size_t scan = len - 2;
	if (scan > sizeof(rbsp)) scan = sizeof(rbsp);
	size_t rbsp_len = hub_rbsp_unescape(nal + 2, scan, rbsp, sizeof(rbsp));
	if (rbsp_len < 1) return false;

	uint32_t vps_id = (uint32_t)((rbsp[0] >> 4) & 0x0F);
	if (vps_id_out) *vps_id_out = vps_id;
	return true;
}

static bool h265_skip_profile_tier_level(hub_bitreader_t *br, uint32_t max_sub_layers_m1)
{
	uint32_t tmp = 0;
	/* general_profile_space(2) + tier_flag(1) + profile_idc(5) + compat_flags(32) + constraint_indicator(48) + level_idc(8) = 96 bits */
	if (!br_read_bits(br, 32, &tmp)) return false;
	if (!br_read_bits(br, 32, &tmp)) return false;
	if (!br_read_bits(br, 32, &tmp)) return false;

	bool sub_profile[8] = { false };
	bool sub_level[8] = { false };
	if (max_sub_layers_m1 > 7) return false;
	for (uint32_t i = 0; i < max_sub_layers_m1; i++) {
		uint32_t sp = 0, sl = 0;
		if (!br_read_bit(br, &sp) || !br_read_bit(br, &sl)) return false;
		sub_profile[i] = (sp != 0);
		sub_level[i] = (sl != 0);
	}
	if (max_sub_layers_m1 > 0) {
		for (uint32_t i = max_sub_layers_m1; i < 8; i++) {
			if (!br_read_bits(br, 2, &tmp)) return false;
		}
	}
	for (uint32_t i = 0; i < max_sub_layers_m1; i++) {
		if (sub_profile[i]) {
			if (!br_read_bits(br, 32, &tmp)) return false;
			if (!br_read_bits(br, 32, &tmp)) return false;
			if (!br_read_bits(br, 24, &tmp)) return false;
		}
		if (sub_level[i]) {
			if (!br_read_bits(br, 8, &tmp)) return false;
		}
	}
	return true;
}

bool hub_h265_parse_sps_ids(const uint8_t *nal, size_t len, uint32_t *sps_id_out, uint32_t *vps_id_out)
{
	if (!nal || len < 16 || len > HUB_PS_MAX_BYTES) return false;
	if (((nal[0] >> 1) & 0x3F) != 33) return false;

	uint8_t rbsp[128];
	size_t scan = len - 2;
	if (scan > sizeof(rbsp)) scan = sizeof(rbsp);
	size_t rbsp_len = hub_rbsp_unescape(nal + 2, scan, rbsp, sizeof(rbsp));
	if (rbsp_len < 13) return false;

	hub_bitreader_t br;
	br_init(&br, rbsp, rbsp_len);
	uint32_t vps_id = 0, max_sub_m1 = 0, temporal_nesting = 0, sps_id = 0;
	if (!br_read_bits(&br, 4, &vps_id)) return false;
	if (!br_read_bits(&br, 3, &max_sub_m1)) return false;
	if (!br_read_bit(&br, &temporal_nesting)) return false;
	if (!h265_skip_profile_tier_level(&br, max_sub_m1)) return false;
	if (!br_read_ue(&br, &sps_id) || sps_id > 15) return false;

	if (sps_id_out) *sps_id_out = sps_id;
	if (vps_id_out) *vps_id_out = vps_id;
	return true;
}

bool hub_h265_parse_pps_ids(const uint8_t *nal, size_t len, uint32_t *pps_id_out, uint32_t *sps_id_out)
{
	if (!nal || len < 3 || len > HUB_PS_MAX_BYTES) return false;
	if (((nal[0] >> 1) & 0x3F) != 34) return false;

	uint8_t rbsp[32];
	size_t scan = len - 2;
	if (scan > sizeof(rbsp)) scan = sizeof(rbsp);
	size_t rbsp_len = hub_rbsp_unescape(nal + 2, scan, rbsp, sizeof(rbsp));
	if (rbsp_len < 1) return false;

	hub_bitreader_t br;
	br_init(&br, rbsp, rbsp_len);
	uint32_t pps_id = 0, sps_id = 0;
	if (!br_read_ue(&br, &pps_id) || pps_id > 63) return false;
	if (!br_read_ue(&br, &sps_id) || sps_id > 15) return false;

	if (pps_id_out) *pps_id_out = pps_id;
	if (sps_id_out) *sps_id_out = sps_id;
	return true;
}

bool hub_h265_parse_idr_pps_id(const uint8_t *nal, size_t len, uint32_t *pps_id_out)
{
	if (!nal || len < 3) return false;
	uint8_t type = (uint8_t)((nal[0] >> 1) & 0x3F);
	/* Only IDR_W_RADL (19) and IDR_N_LP (20); CRA (21) is excluded! */
	if (type != 19 && type != 20) return false;

	uint8_t rbsp[32];
	size_t scan = len - 2;
	if (scan > sizeof(rbsp)) scan = sizeof(rbsp);
	size_t rbsp_len = hub_rbsp_unescape(nal + 2, scan, rbsp, sizeof(rbsp));
	if (rbsp_len < 1) return false;

	hub_bitreader_t br;
	br_init(&br, rbsp, rbsp_len);
	uint32_t first_slice_seg = 0, no_output_prior = 0, pps_id = 0;
	if (!br_read_bit(&br, &first_slice_seg)) return false;
	/* IRAP picture header has no_output_of_prior_pics_flag (1 bit) */
	if (!br_read_bit(&br, &no_output_prior)) return false;
	if (!br_read_ue(&br, &pps_id) || pps_id > 63) return false;
	if (pps_id_out) *pps_id_out = pps_id;
	return true;
}

/* =========================================================================
 * Parameter Set Cache & Canonical Recovery-AU Builder
 * ========================================================================= */

void hub_ps_cache_init(hub_ps_cache_t *c, uint64_t encoder_gen)
{
	if (!c) return;
	memset(c, 0, sizeof(*c));
	c->encoder_gen = encoder_gen;
}

void hub_ps_cache_reset(hub_ps_cache_t *c, uint64_t new_encoder_gen)
{
	if (!c) return;
	uint64_t rejects = c->ps_validation_reject_count;
	memset(c, 0, sizeof(*c));
	c->encoder_gen = new_encoder_gen;
	c->ps_validation_reject_count = rejects;
}

static bool store_ps(hub_ps_entry_t *dst, const uint8_t *nal, size_t len, uint32_t id,
                     uint32_t ref_sps_id, uint32_t ref_vps_id, uint64_t enc_gen)
{
	if (!dst || !nal || len == 0 || len > HUB_PS_MAX_BYTES)
		return false;
	dst->valid = true;
	dst->id = id;
	dst->referenced_sps_id = ref_sps_id;
	dst->referenced_vps_id = ref_vps_id;
	dst->cache_encoder_gen = enc_gen;
	memcpy(dst->data, nal, len);
	dst->size = len;
	return true;
}

static bool append_nal_4b(uint8_t *out, size_t cap, size_t *pos, const uint8_t *nal, size_t len)
{
	if (*pos + 4 + len > cap)
		return false;
	out[*pos + 0] = 0x00;
	out[*pos + 1] = 0x00;
	out[*pos + 2] = 0x00;
	out[*pos + 3] = 0x01;
	memcpy(out + *pos + 4, nal, len);
	*pos += 4 + len;
	return true;
}

static void cache_h264_nal_range(hub_ps_cache_t *cache, const uint8_t *data,
                                 const hub_nal_list_t *nl, size_t start_idx, size_t end_idx)
{
	for (size_t i = start_idx; i < end_idx && i < nl->count; i++) {
		const hub_nal_t *n = &nl->nals[i];
		const uint8_t *p = data + n->payload_offset;
		if (n->nal_type == 7) {
			uint32_t sps_id = 0;
			if (hub_h264_parse_sps_id(p, n->payload_len, &sps_id)) {
				if (!cache->h264_sps.valid || cache->h264_sps.id == sps_id) {
					store_ps(&cache->h264_sps, p, n->payload_len, sps_id, 0, 0, cache->encoder_gen);
				}
			}
		} else if (n->nal_type == 8) {
			uint32_t pps_id = 0, ref_sps = 0;
			if (hub_h264_parse_pps_ids(p, n->payload_len, &pps_id, &ref_sps)) {
				if (!cache->h264_pps.valid || cache->h264_pps.id == pps_id) {
					store_ps(&cache->h264_pps, p, n->payload_len, pps_id, ref_sps, 0, cache->encoder_gen);
				}
			}
		}
	}
}

static void cache_h265_nal_range(hub_ps_cache_t *cache, const uint8_t *data,
                                 const hub_nal_list_t *nl, size_t start_idx, size_t end_idx)
{
	for (size_t i = start_idx; i < end_idx && i < nl->count; i++) {
		const hub_nal_t *n = &nl->nals[i];
		const uint8_t *p = data + n->payload_offset;
		if (n->nal_type == 32) {
			uint32_t vps_id = 0;
			if (hub_h265_parse_vps_id(p, n->payload_len, &vps_id)) {
				if (!cache->h265_vps.valid || cache->h265_vps.id == vps_id) {
					store_ps(&cache->h265_vps, p, n->payload_len, vps_id, 0, 0, cache->encoder_gen);
				}
			}
		} else if (n->nal_type == 33) {
			uint32_t sps_id = 0, ref_vps = 0;
			if (hub_h265_parse_sps_ids(p, n->payload_len, &sps_id, &ref_vps)) {
				if (!cache->h265_sps.valid || cache->h265_sps.id == sps_id) {
					store_ps(&cache->h265_sps, p, n->payload_len, sps_id, 0, ref_vps, cache->encoder_gen);
				}
			}
		} else if (n->nal_type == 34) {
			uint32_t pps_id = 0, ref_sps = 0;
			if (hub_h265_parse_pps_ids(p, n->payload_len, &pps_id, &ref_sps)) {
				if (!cache->h265_pps.valid || cache->h265_pps.id == pps_id) {
					store_ps(&cache->h265_pps, p, n->payload_len, pps_id, ref_sps, 0, cache->encoder_gen);
				}
			}
		}
	}
}

static hub_au_result_t build_h264_recovery_au(
	hub_ps_cache_t *cache, const uint8_t *in_data, const hub_nal_list_t *nl,
	bool is_delta_unit, uint8_t *out_buf, size_t out_cap, size_t *out_size,
	const char **reject_reason_out)
{
	/* Find first IDR slice (type == 5) */
	size_t first_idr_idx = nl->count;
	for (size_t i = 0; i < nl->count; i++) {
		if (nl->nals[i].nal_type == 5) {
			first_idr_idx = i;
			break;
		}
	}

	/* Independent IDR eligibility: DELTA_UNIT is never accepted as recovery IDR */
	if (is_delta_unit || first_idr_idx == nl->count) {
		cache_h264_nal_range(cache, in_data, nl, 0, nl->count);
		return HUB_AU_FORWARD_DELTA;
	}

	/* Parse IDR's pic_parameter_set_id */
	uint32_t idr_pps_id = 0;
	const hub_nal_t *idr_nal = &nl->nals[first_idr_idx];
	if (!hub_h264_parse_idr_pps_id(in_data + idr_nal->payload_offset, idr_nal->payload_len, &idr_pps_id)) {
		cache->ps_validation_reject_count++;
		if (reject_reason_out) *reject_reason_out = "malformed H.264 IDR slice header";
		return HUB_AU_REJECTED;
	}

	/* Scan ONLY NALs strictly BEFORE first_idr_idx for usable inline SPS/PPS */
	hub_ps_entry_t inline_sps;
	hub_ps_entry_t inline_pps;
	memset(&inline_sps, 0, sizeof(inline_sps));
	memset(&inline_pps, 0, sizeof(inline_pps));

	for (size_t i = 0; i < first_idr_idx; i++) {
		const hub_nal_t *n = &nl->nals[i];
		const uint8_t *p = in_data + n->payload_offset;
		if (n->nal_type == 7) {
			uint32_t sps_id = 0;
			if (!hub_h264_parse_sps_id(p, n->payload_len, &sps_id)) {
				cache->ps_validation_reject_count++;
				if (reject_reason_out) *reject_reason_out = "malformed pre-IDR H.264 SPS";
				return HUB_AU_REJECTED;
			}
			if (inline_sps.valid && inline_sps.id != sps_id) {
				cache->ps_validation_reject_count++;
				if (reject_reason_out) *reject_reason_out = "multiple distinct pre-IDR H.264 SPS IDs";
				return HUB_AU_REJECTED;
			}
			store_ps(&inline_sps, p, n->payload_len, sps_id, 0, 0, cache->encoder_gen);
		} else if (n->nal_type == 8) {
			uint32_t pps_id = 0, ref_sps = 0;
			if (!hub_h264_parse_pps_ids(p, n->payload_len, &pps_id, &ref_sps)) {
				cache->ps_validation_reject_count++;
				if (reject_reason_out) *reject_reason_out = "malformed pre-IDR H.264 PPS";
				return HUB_AU_REJECTED;
			}
			if (inline_pps.valid && inline_pps.id != pps_id) {
				cache->ps_validation_reject_count++;
				if (reject_reason_out) *reject_reason_out = "multiple distinct pre-IDR H.264 PPS IDs";
				return HUB_AU_REJECTED;
			}
			store_ps(&inline_pps, p, n->payload_len, pps_id, ref_sps, 0, cache->encoder_gen);
		}
	}

	/* Select canonical pair: inline pre-IDR else current-gen cache */
	const hub_ps_entry_t *sel_sps = inline_sps.valid ? &inline_sps :
		((cache->h264_sps.valid && cache->h264_sps.cache_encoder_gen == cache->encoder_gen) ? &cache->h264_sps : NULL);
	const hub_ps_entry_t *sel_pps = inline_pps.valid ? &inline_pps :
		((cache->h264_pps.valid && cache->h264_pps.cache_encoder_gen == cache->encoder_gen) ? &cache->h264_pps : NULL);

	if (!sel_sps || !sel_pps) {
		cache->ps_validation_reject_count++;
		if (reject_reason_out) *reject_reason_out = "missing current-gen H.264 SPS or PPS for recovery IDR";
		/* Post-IDR PS are inspected ONLY after rejecting this IDR so they cannot affect it */
		cache_h264_nal_range(cache, in_data, nl, first_idr_idx + 1, nl->count);
		return HUB_AU_REJECTED;
	}
	if (sel_pps->referenced_sps_id != sel_sps->id) {
		cache->ps_validation_reject_count++;
		if (reject_reason_out) *reject_reason_out = "H.264 PPS referenced_sps_id mismatch";
		cache_h264_nal_range(cache, in_data, nl, first_idr_idx + 1, nl->count);
		return HUB_AU_REJECTED;
	}
	if (idr_pps_id != sel_pps->id) {
		cache->ps_validation_reject_count++;
		if (reject_reason_out) *reject_reason_out = "H.264 IDR pic_parameter_set_id mismatch";
		cache_h264_nal_range(cache, in_data, nl, first_idr_idx + 1, nl->count);
		return HUB_AU_REJECTED;
	}

	/* Emit canonical order: [AUD if leading] -> SPS -> PPS -> remaining NALs (no dup pre-IDR PS/AUD) */
	size_t pos = 0;
	bool emitted_leading_aud = false;
	if (nl->count > 0 && nl->nals[0].nal_type == 9) {
		if (!append_nal_4b(out_buf, out_cap, &pos, in_data + nl->nals[0].payload_offset, nl->nals[0].payload_len)) {
			if (reject_reason_out) *reject_reason_out = "output buffer too small";
			return HUB_AU_REJECTED;
		}
		emitted_leading_aud = true;
	}
	if (!append_nal_4b(out_buf, out_cap, &pos, sel_sps->data, sel_sps->size) ||
	    !append_nal_4b(out_buf, out_cap, &pos, sel_pps->data, sel_pps->size)) {
		if (reject_reason_out) *reject_reason_out = "output buffer too small";
		return HUB_AU_REJECTED;
	}
	for (size_t i = 0; i < nl->count; i++) {
		if (emitted_leading_aud && i == 0)
			continue;
		/* Omit pre-IDR inline SPS/PPS already emitted canonically above */
		if (i < first_idr_idx && (nl->nals[i].nal_type == 7 || nl->nals[i].nal_type == 8))
			continue;
		if (!append_nal_4b(out_buf, out_cap, &pos, in_data + nl->nals[i].payload_offset, nl->nals[i].payload_len)) {
			if (reject_reason_out) *reject_reason_out = "output buffer too small";
			return HUB_AU_REJECTED;
		}
	}

	/* Update cache with the validated active pair and inspect post-IDR PS for future AUs */
	if (inline_sps.valid) cache->h264_sps = inline_sps;
	if (inline_pps.valid) cache->h264_pps = inline_pps;
	cache_h264_nal_range(cache, in_data, nl, first_idr_idx + 1, nl->count);

	if (out_size) *out_size = pos;
	return HUB_AU_RECOVERY_OK;
}

static hub_au_result_t build_h265_recovery_au(
	hub_ps_cache_t *cache, const uint8_t *in_data, const hub_nal_list_t *nl,
	bool is_delta_unit, uint8_t *out_buf, size_t out_cap, size_t *out_size,
	const char **reject_reason_out)
{
	/* Find first IDR slice (19 = IDR_W_RADL, 20 = IDR_N_LP; CRA 21 excluded!) */
	size_t first_idr_idx = nl->count;
	for (size_t i = 0; i < nl->count; i++) {
		uint8_t t = nl->nals[i].nal_type;
		if (t == 19 || t == 20) {
			first_idr_idx = i;
			break;
		}
	}

	if (is_delta_unit || first_idr_idx == nl->count) {
		cache_h265_nal_range(cache, in_data, nl, 0, nl->count);
		return HUB_AU_FORWARD_DELTA;
	}

	uint32_t idr_pps_id = 0;
	const hub_nal_t *idr_nal = &nl->nals[first_idr_idx];
	if (!hub_h265_parse_idr_pps_id(in_data + idr_nal->payload_offset, idr_nal->payload_len, &idr_pps_id)) {
		cache->ps_validation_reject_count++;
		if (reject_reason_out) *reject_reason_out = "malformed H.265 IDR slice header";
		return HUB_AU_REJECTED;
	}

	hub_ps_entry_t inline_vps, inline_sps, inline_pps;
	memset(&inline_vps, 0, sizeof(inline_vps));
	memset(&inline_sps, 0, sizeof(inline_sps));
	memset(&inline_pps, 0, sizeof(inline_pps));

	for (size_t i = 0; i < first_idr_idx; i++) {
		const hub_nal_t *n = &nl->nals[i];
		const uint8_t *p = in_data + n->payload_offset;
		if (n->nal_type == 32) {
			uint32_t vps_id = 0;
			if (!hub_h265_parse_vps_id(p, n->payload_len, &vps_id)) {
				cache->ps_validation_reject_count++;
				if (reject_reason_out) *reject_reason_out = "malformed pre-IDR H.265 VPS";
				return HUB_AU_REJECTED;
			}
			if (inline_vps.valid && inline_vps.id != vps_id) {
				cache->ps_validation_reject_count++;
				if (reject_reason_out) *reject_reason_out = "multiple distinct pre-IDR H.265 VPS IDs";
				return HUB_AU_REJECTED;
			}
			store_ps(&inline_vps, p, n->payload_len, vps_id, 0, 0, cache->encoder_gen);
		} else if (n->nal_type == 33) {
			uint32_t sps_id = 0, ref_vps = 0;
			if (!hub_h265_parse_sps_ids(p, n->payload_len, &sps_id, &ref_vps)) {
				cache->ps_validation_reject_count++;
				if (reject_reason_out) *reject_reason_out = "malformed pre-IDR H.265 SPS";
				return HUB_AU_REJECTED;
			}
			if (inline_sps.valid && inline_sps.id != sps_id) {
				cache->ps_validation_reject_count++;
				if (reject_reason_out) *reject_reason_out = "multiple distinct pre-IDR H.265 SPS IDs";
				return HUB_AU_REJECTED;
			}
			store_ps(&inline_sps, p, n->payload_len, sps_id, 0, ref_vps, cache->encoder_gen);
		} else if (n->nal_type == 34) {
			uint32_t pps_id = 0, ref_sps = 0;
			if (!hub_h265_parse_pps_ids(p, n->payload_len, &pps_id, &ref_sps)) {
				cache->ps_validation_reject_count++;
				if (reject_reason_out) *reject_reason_out = "malformed pre-IDR H.265 PPS";
				return HUB_AU_REJECTED;
			}
			if (inline_pps.valid && inline_pps.id != pps_id) {
				cache->ps_validation_reject_count++;
				if (reject_reason_out) *reject_reason_out = "multiple distinct pre-IDR H.265 PPS IDs";
				return HUB_AU_REJECTED;
			}
			store_ps(&inline_pps, p, n->payload_len, pps_id, ref_sps, 0, cache->encoder_gen);
		}
	}

	const hub_ps_entry_t *sel_vps = inline_vps.valid ? &inline_vps :
		((cache->h265_vps.valid && cache->h265_vps.cache_encoder_gen == cache->encoder_gen) ? &cache->h265_vps : NULL);
	const hub_ps_entry_t *sel_sps = inline_sps.valid ? &inline_sps :
		((cache->h265_sps.valid && cache->h265_sps.cache_encoder_gen == cache->encoder_gen) ? &cache->h265_sps : NULL);
	const hub_ps_entry_t *sel_pps = inline_pps.valid ? &inline_pps :
		((cache->h265_pps.valid && cache->h265_pps.cache_encoder_gen == cache->encoder_gen) ? &cache->h265_pps : NULL);

	if (!sel_vps || !sel_sps || !sel_pps) {
		cache->ps_validation_reject_count++;
		if (reject_reason_out) *reject_reason_out = "missing current-gen H.265 VPS/SPS/PPS for recovery IDR";
		cache_h265_nal_range(cache, in_data, nl, first_idr_idx + 1, nl->count);
		return HUB_AU_REJECTED;
	}
	if (sel_sps->referenced_vps_id != sel_vps->id) {
		cache->ps_validation_reject_count++;
		if (reject_reason_out) *reject_reason_out = "H.265 SPS referenced_vps_id mismatch";
		cache_h265_nal_range(cache, in_data, nl, first_idr_idx + 1, nl->count);
		return HUB_AU_REJECTED;
	}
	if (sel_pps->referenced_sps_id != sel_sps->id) {
		cache->ps_validation_reject_count++;
		if (reject_reason_out) *reject_reason_out = "H.265 PPS referenced_sps_id mismatch";
		cache_h265_nal_range(cache, in_data, nl, first_idr_idx + 1, nl->count);
		return HUB_AU_REJECTED;
	}
	if (idr_pps_id != sel_pps->id) {
		cache->ps_validation_reject_count++;
		if (reject_reason_out) *reject_reason_out = "H.265 IDR pic_parameter_set_id mismatch";
		cache_h265_nal_range(cache, in_data, nl, first_idr_idx + 1, nl->count);
		return HUB_AU_REJECTED;
	}

	/* Canonical H.265 order: [AUD if leading] -> VPS -> SPS -> PPS -> remaining NALs */
	size_t pos = 0;
	bool emitted_leading_aud = false;
	if (nl->count > 0 && nl->nals[0].nal_type == 35) {
		if (!append_nal_4b(out_buf, out_cap, &pos, in_data + nl->nals[0].payload_offset, nl->nals[0].payload_len)) {
			if (reject_reason_out) *reject_reason_out = "output buffer too small";
			return HUB_AU_REJECTED;
		}
		emitted_leading_aud = true;
	}
	if (!append_nal_4b(out_buf, out_cap, &pos, sel_vps->data, sel_vps->size) ||
	    !append_nal_4b(out_buf, out_cap, &pos, sel_sps->data, sel_sps->size) ||
	    !append_nal_4b(out_buf, out_cap, &pos, sel_pps->data, sel_pps->size)) {
		if (reject_reason_out) *reject_reason_out = "output buffer too small";
		return HUB_AU_REJECTED;
	}
	for (size_t i = 0; i < nl->count; i++) {
		if (emitted_leading_aud && i == 0)
			continue;
		if (i < first_idr_idx &&
		    (nl->nals[i].nal_type == 32 || nl->nals[i].nal_type == 33 || nl->nals[i].nal_type == 34))
			continue;
		if (!append_nal_4b(out_buf, out_cap, &pos, in_data + nl->nals[i].payload_offset, nl->nals[i].payload_len)) {
			if (reject_reason_out) *reject_reason_out = "output buffer too small";
			return HUB_AU_REJECTED;
		}
	}

	if (inline_vps.valid) cache->h265_vps = inline_vps;
	if (inline_sps.valid) cache->h265_sps = inline_sps;
	if (inline_pps.valid) cache->h265_pps = inline_pps;
	cache_h265_nal_range(cache, in_data, nl, first_idr_idx + 1, nl->count);

	if (out_size) *out_size = pos;
	return HUB_AU_RECOVERY_OK;
}

hub_au_result_t hub_build_canonical_recovery_au(
	hub_ps_cache_t *cache,
	hub_video_codec_t codec,
	const uint8_t *in_data,
	size_t in_size,
	bool is_delta_unit,
	uint8_t *out_buf,
	size_t out_cap,
	size_t *out_size,
	const char **reject_reason_out)
{
	if (reject_reason_out) *reject_reason_out = NULL;
	if (out_size) *out_size = 0;
	if (!cache || !in_data || !out_buf) {
		if (reject_reason_out) *reject_reason_out = "invalid arguments";
		return HUB_AU_REJECTED;
	}

	hub_nal_list_t nl;
	if (!hub_annexb_scan(in_data, in_size, codec, &nl)) {
		cache->ps_validation_reject_count++;
		if (reject_reason_out) *reject_reason_out = "malformed Annex-B byte-stream";
		return HUB_AU_REJECTED;
	}

	if (codec == HUB_CODEC_H265)
		return build_h265_recovery_au(cache, in_data, &nl, is_delta_unit, out_buf, out_cap, out_size, reject_reason_out);
	return build_h264_recovery_au(cache, in_data, &nl, is_delta_unit, out_buf, out_cap, out_size, reject_reason_out);
}

/* =========================================================================
 * Order-Independent Recovery Token Correlation
 * ========================================================================= */

void hub_recov_init(hub_recov_corr_t *rc, uint64_t branch_gen)
{
	if (!rc) return;
	memset(rc, 0, sizeof(*rc));
	rc->state = HUB_RECOV_WAIT_IDR;
	rc->branch_gen = branch_gen;
}

void hub_recov_invalidate(hub_recov_corr_t *rc)
{
	if (!rc) return;
	rc->state = HUB_RECOV_WAIT_IDR;
	rc->token_valid = false;
	rc->push_accepted = false;
	rc->probe_observed = false;
	rc->attempt_start_ns = 0;
}

void hub_recov_bump_branch_gen(hub_recov_corr_t *rc)
{
	if (!rc) return;
	rc->branch_gen++;
	hub_recov_invalidate(rc);
}

uint64_t hub_recov_begin_attempt(hub_recov_corr_t *rc, uint64_t now_ns)
{
	if (!rc) return 0;
	rc->recovery_token++;
	rc->state = HUB_RECOV_PENDING;
	rc->token_valid = true;
	rc->push_accepted = false;
	rc->probe_observed = false;
	rc->attempt_start_ns = now_ns;
	return rc->recovery_token;
}

bool hub_recov_on_probe(hub_recov_corr_t *rc, uint64_t branch_gen, uint64_t token)
{
	if (!rc || !rc->token_valid)
		return false;
	if (rc->branch_gen != branch_gen || rc->recovery_token != token)
		return false;
	rc->probe_observed = true;
	if (rc->push_accepted) {
		rc->state = HUB_RECOV_STREAMING;
		rc->token_valid = false;
		return true;
	}
	return false;
}

bool hub_recov_on_push_result(hub_recov_corr_t *rc, uint64_t branch_gen, uint64_t token, bool flow_ok)
{
	if (!rc || !rc->token_valid)
		return false;
	if (rc->branch_gen != branch_gen || rc->recovery_token != token)
		return false;
	if (!flow_ok) {
		hub_recov_invalidate(rc);
		return false;
	}
	rc->push_accepted = true;
	if (rc->probe_observed) {
		rc->state = HUB_RECOV_STREAMING;
		rc->token_valid = false;
		return true;
	}
	return false;
}

bool hub_recov_check_watchdog(hub_recov_corr_t *rc, uint64_t now_ns, uint64_t timeout_ns)
{
	if (!rc || rc->state != HUB_RECOV_PENDING || !rc->token_valid)
		return false;
	if (now_ns > rc->attempt_start_ns && (now_ns - rc->attempt_start_ns) >= timeout_ns) {
		hub_recov_invalidate(rc);
		return true;
	}
	return false;
}

/* =========================================================================
 * Push-Duration Budget & Quarantine Tracker
 * ========================================================================= */

void hub_push_budget_init(hub_push_budget_t *b)
{
	if (!b) return;
	memset(b, 0, sizeof(*b));
}

bool hub_push_budget_record(hub_push_budget_t *b, uint64_t duration_ns, uint64_t now_ns)
{
	if (!b) return false;
	if (duration_ns <= HUB_PUSH_BUDGET_NS) {
		b->consec_overruns = 0;
		return false;
	}

	b->consec_overruns++;
	b->total_overruns++;

	if (b->window_overruns == 0 || now_ns < b->window_start_ns ||
	    (now_ns - b->window_start_ns) >= HUB_OVERRUN_WINDOW_NS) {
		b->window_start_ns = now_ns;
		b->window_overruns = 1;
	} else {
		b->window_overruns++;
	}

	if (b->consec_overruns >= HUB_OVERRUN_CONSEC_LIMIT ||
	    b->window_overruns > HUB_OVERRUN_WINDOW_LIMIT) {
		b->quarantine_count++;
		return true;
	}
	return false;
}

/* =========================================================================
 * Lifetime-Typed Callback Accounting
 * ========================================================================= */

void hub_cb_acct_init(hub_cb_acct_t *a)
{
	if (!a) return;
	memset(a, 0, sizeof(*a));
}

bool hub_cb_acct_begin_oneshot(hub_cb_acct_t *a)
{
	if (!a || a->closing) return false;
	a->oneshot_in_flight++;
	return true;
}

bool hub_cb_acct_end_oneshot(hub_cb_acct_t *a)
{
	if (!a) return true;
	if (a->oneshot_in_flight > 0)
		a->oneshot_in_flight--;
	return hub_cb_acct_is_drained(a);
}

bool hub_cb_acct_attach_source(hub_cb_acct_t *a)
{
	if (!a || a->closing) return false;
	a->source_refs++;
	return true;
}

bool hub_cb_acct_destroy_source(hub_cb_acct_t *a)
{
	if (!a) return true;
	if (a->source_refs > 0)
		a->source_refs--;
	return hub_cb_acct_is_drained(a);
}

bool hub_cb_acct_enter_cb(hub_cb_acct_t *a)
{
	if (!a || a->closing) return false;
	a->active_cb_exec_count++;
	return true;
}

bool hub_cb_acct_leave_cb(hub_cb_acct_t *a)
{
	if (!a) return true;
	if (a->active_cb_exec_count > 0)
		a->active_cb_exec_count--;
	return hub_cb_acct_is_drained(a);
}

void hub_cb_acct_begin_close(hub_cb_acct_t *a)
{
	if (!a) return;
	a->closing = true;
	a->generation++;
}

bool hub_cb_acct_is_drained(const hub_cb_acct_t *a)
{
	if (!a) return true;
	return a->oneshot_in_flight == 0 &&
	       a->source_refs == 0 &&
	       a->active_cb_exec_count == 0;
}

/* =========================================================================
 * Non-Double-Counted Teardown Budget State Machine
 * ========================================================================= */

void hub_td_budget_init(hub_td_budget_t *b)
{
	if (!b) return;
	memset(b, 0, sizeof(*b));
}

bool hub_td_budget_reserve(hub_td_budget_t *b, hub_td_job_t *job)
{
	if (!b || !job) return false;
	if (b->retained_bundles >= HUB_MAX_TEARDOWN_RETAINED ||
	    b->hung_worker_count >= HUB_MAX_TEARDOWN_WORKERS) {
		b->rejected_count++;
		job->state = HUB_TD_NONE;
		job->released = true;
		return false;
	}
	b->retained_bundles++;
	job->state = HUB_TD_QUEUED;
	job->released = false;
	return true;
}

void hub_td_budget_rollback(hub_td_budget_t *b, hub_td_job_t *job)
{
	if (!b || !job || job->released) return;
	if (job->state == HUB_TD_QUEUED) {
		job->released = true;
		job->state = HUB_TD_ROLLED_BACK;
		if (b->retained_bundles > 0)
			b->retained_bundles--;
	}
}

bool hub_td_budget_start_run(hub_td_budget_t *b, hub_td_job_t *job)
{
	if (!b || !job || job->released || job->state != HUB_TD_QUEUED)
		return false;
	if (b->worker_slots_occupied >= HUB_MAX_TEARDOWN_WORKERS)
		return false;
	/* Ownership transfer: retained_bundles is NOT incremented! */
	job->state = HUB_TD_RUNNING;
	b->worker_slots_occupied++;
	return true;
}

void hub_td_budget_mark_hung(hub_td_budget_t *b, hub_td_job_t *job)
{
	if (!b || !job || job->released || job->state != HUB_TD_RUNNING)
		return;
	/* SAME 1 retained_bundles unit; SAME 1 worker_slots_occupied slot held permanently */
	job->state = HUB_TD_HUNG;
	b->hung_worker_count++;
}

void hub_td_budget_mark_stuck_reaper(hub_td_budget_t *b, hub_td_job_t *job)
{
	if (!b || !job || job->released || job->state != HUB_TD_RUNNING)
		return;
	/* SAME 1 retained_bundles unit; worker slot freed */
	job->state = HUB_TD_STUCK_REAPER;
	if (b->worker_slots_occupied > 0)
		b->worker_slots_occupied--;
	b->stuck_reaper_count++;
}

void hub_td_budget_mark_done(hub_td_budget_t *b, hub_td_job_t *job)
{
	if (!b || !job || job->released)
		return;
	if (job->state == HUB_TD_RUNNING) {
		if (b->worker_slots_occupied > 0)
			b->worker_slots_occupied--;
	} else if (job->state == HUB_TD_HUNG) {
		if (b->worker_slots_occupied > 0)
			b->worker_slots_occupied--;
		if (b->hung_worker_count > 0)
			b->hung_worker_count--;
	} else if (job->state != HUB_TD_STUCK_REAPER && job->state != HUB_TD_QUEUED) {
		return;
	}
	job->released = true;
	job->state = HUB_TD_DONE;
	if (b->retained_bundles > 0)
		b->retained_bundles--;
}

/* =========================================================================
 * Event-Driven Master State Reconciliation Logic
 * ========================================================================= */

void hub_state_ctrl_init(hub_state_ctrl_t *sc)
{
	if (!sc) return;
	memset(sc, 0, sizeof(*sc));
	sc->pipe_gen = 1;
	sc->state_generation = 0;
}

hub_pstate_t hub_state_ctrl_desired(const hub_state_ctrl_t *sc)
{
	if (!sc) return HUB_PSTATE_PAUSED;
	return (sc->active_subs > 0 && !sc->pipeline_failed) ? HUB_PSTATE_PLAYING : HUB_PSTATE_PAUSED;
}

void hub_state_ctrl_on_active_changed(hub_state_ctrl_t *sc, int new_active_subs)
{
	if (!sc) return;
	if (new_active_subs < 0) new_active_subs = 0;
	sc->active_subs = new_active_subs;
	sc->state_generation++;
	sc->state_wake_pending = true;
	if (sc->active_subs == 0 && sc->pending_async && sc->pending_target == HUB_PSTATE_PLAYING) {
		/* Pending PLAYING superseded by PAUSED */
		sc->activation_epoch_started = false;
	}
}

bool hub_state_ctrl_on_bus_error(hub_state_ctrl_t *sc, uint64_t msg_pipe_gen)
{
	if (!sc || msg_pipe_gen != sc->pipe_gen)
		return false;
	sc->pipeline_failed = true;
	sc->pending_async = false;
	sc->pending_target = HUB_PSTATE_NULL;
	sc->activation_epoch_started = false;
	sc->state_generation++;
	sc->state_wake_pending = true;
	return true;
}

void hub_state_ctrl_on_encoder_recreate(hub_state_ctrl_t *sc)
{
	if (!sc) return;
	sc->pipe_gen++;
	sc->pipeline_failed = false;
	sc->pending_async = false;
	sc->pending_target = HUB_PSTATE_NULL;
	sc->activation_epoch_started = false;
	sc->state_generation++;
	sc->state_wake_pending = true;
}

bool hub_state_ctrl_reconcile(
	hub_state_ctrl_t *sc,
	uint64_t req_gen,
	hub_pstate_t cur_state,
	bool has_pending_state,
	hub_pstate_t pend_state,
	bool set_state_failed,
	bool *should_call_set_state_out,
	hub_pstate_t *target_out,
	bool *should_start_new_epoch_out)
{
	if (should_call_set_state_out) *should_call_set_state_out = false;
	if (target_out) *target_out = HUB_PSTATE_PAUSED;
	if (should_start_new_epoch_out) *should_start_new_epoch_out = false;
	if (!sc) return true;

	bool is_fresh = (req_gen == sc->state_generation);
	if (is_fresh && set_state_failed) {
		sc->pipeline_failed = true;
		sc->pending_async = false;
		sc->pending_target = HUB_PSTATE_NULL;
		sc->activation_epoch_started = false;
	}

	if (has_pending_state) {
		/* C4 fix: park on g_cond_wait() until bus event or new generation arrives (NO busy-loop!) */
		sc->pending_async = true;
		sc->pending_target = pend_state;
		sc->state_wake_pending = false;
		/* If desired state differs from the in-flight async target, override immediately */
		hub_pstate_t desired = hub_state_ctrl_desired(sc);
		if (desired != pend_state) {
			if (desired == HUB_PSTATE_PAUSED && pend_state == HUB_PSTATE_PLAYING)
				sc->activation_epoch_started = false;
			sc->pending_async = false;
			sc->pending_target = HUB_PSTATE_NULL;
			if (should_call_set_state_out) *should_call_set_state_out = true;
			if (target_out) *target_out = desired;
			return false;
		}
		return true;
	}

	sc->pending_async = false;
	sc->pending_target = HUB_PSTATE_NULL;

	if (cur_state == HUB_PSTATE_PAUSED) {
		sc->activation_epoch_started = false;
	}

	hub_pstate_t desired = hub_state_ctrl_desired(sc);
	if (cur_state != desired) {
		if (desired == HUB_PSTATE_PLAYING && !sc->activation_epoch_started) {
			sc->activation_epoch_started = true;
			if (should_start_new_epoch_out) *should_start_new_epoch_out = true;
		}
		if (should_call_set_state_out) *should_call_set_state_out = true;
		if (target_out) *target_out = desired;
		return false;
	}

	if (desired == HUB_PSTATE_PLAYING && cur_state == HUB_PSTATE_PLAYING && !sc->activation_epoch_started) {
		sc->activation_epoch_started = true;
		if (should_start_new_epoch_out) *should_start_new_epoch_out = true;
	}

	sc->state_wake_pending = false;
	return true;
}

/* =========================================================================
 * Audio Clamp, Raw-PCM Ceiling Trim & Auto-Reconnect Backoff
 * ========================================================================= */

void hub_audio_pts_init(hub_audio_pts_state_t *st)
{
	if (!st) return;
	memset(st, 0, sizeof(*st));
}

uint64_t hub_audio_clamp_pts(hub_audio_pts_state_t *st, uint64_t mapped_pts, uint64_t duration, bool *discont_out)
{
	if (discont_out) *discont_out = false;
	if (!st) return mapped_pts;

	uint64_t out_pts = mapped_pts;
	if (!st->has_last_pts || mapped_pts > st->last_pts) {
		/* Strictly increasing: preserve real gaps verbatim */
		out_pts = mapped_pts;
	} else {
		uint64_t step = (st->last_dur > 0) ? st->last_dur : 1;
		out_pts = st->last_pts + step;
		st->need_discont = true;
	}

	if (st->need_discont) {
		if (discont_out) *discont_out = true;
		st->need_discont = false;
	}

	st->has_last_pts = true;
	st->last_pts = out_pts;
	st->last_dur = duration;
	return out_pts;
}

uint32_t hub_pcm_trim_frames_ceil(uint64_t delta_ns, uint32_t sample_rate, uint32_t max_frames)
{
	if (delta_ns == 0 || sample_rate == 0 || max_frames == 0)
		return 0;
	const uint64_t ns_per_sec = 1000000000ULL;
	/* Avoid overflow via quotient + remainder ceiling arithmetic */
	uint64_t q = delta_ns / ns_per_sec;
	uint64_t r = delta_ns % ns_per_sec;
	uint64_t frames = q * sample_rate + ((r * sample_rate + (ns_per_sec - 1)) / ns_per_sec);
	if (frames > max_frames)
		return max_frames;
	return (uint32_t)frames;
}

void hub_reconn_init(hub_reconn_t *r)
{
	if (!r) return;
	memset(r, 0, sizeof(*r));
	r->state = HUB_RECONN_STOPPED;
}

void hub_reconn_on_connecting(hub_reconn_t *r)
{
	if (!r) return;
	r->state = HUB_RECONN_CONNECTING;
}

void hub_reconn_on_streaming(hub_reconn_t *r, uint64_t now_ns)
{
	if (!r) return;
	r->state = HUB_RECONN_STREAMING;
	r->streaming_start_ns = now_ns;
}

uint32_t hub_reconn_on_disconnect(hub_reconn_t *r, uint64_t now_ns)
{
	if (!r) return 1000;
	static const uint32_t delays_ms[] = { 1000, 2000, 4000, 8000, 15000 };
	const uint32_t n_delays = (uint32_t)(sizeof(delays_ms) / sizeof(delays_ms[0]));

	if (r->state == HUB_RECONN_STREAMING &&
	    now_ns > r->streaming_start_ns &&
	    (now_ns - r->streaming_start_ns) > HUB_RECONNECT_RESET_NS) {
		r->attempt = 0;
	}

	uint32_t idx = (r->attempt < n_delays) ? r->attempt : (n_delays - 1);
	uint32_t delay = delays_ms[idx];
	r->last_delay_ms = delay;
	if (r->attempt < n_delays)
		r->attempt++;
	r->state = HUB_RECONN_BACKOFF;
	return delay;
}

void hub_reconn_on_stop(hub_reconn_t *r)
{
	if (!r) return;
	r->state = HUB_RECONN_STOPPED;
	r->attempt = 0;
	r->streaming_start_ns = 0;
	r->last_delay_ms = 0;
}
