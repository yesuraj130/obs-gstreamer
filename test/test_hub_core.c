/*
 * Standalone Pure-C Unit Test Suite for obs-gstreamer v4.4 Hub Core
 *
 * Compiles and executes the EXACT production code in gstreamer-master-hub-core.c
 * without GStreamer, OBS, or Qt dependencies.
 *
 * Build & Run:
 *   gcc -std=c11 -Wall -Wextra -Werror -O2 gstreamer-master-hub-core.c test/test_hub_core.c -o /tmp/test_hub_core && /tmp/test_hub_core
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "../gstreamer-master-hub-core.h"

static int g_tests_passed = 0;
static int g_tests_failed = 0;

#define CHECK(cond, msg) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
		g_tests_failed++; \
		return; \
	} \
} while (0)

#define RUN_TEST(fn) do { \
	int _before = g_tests_failed; \
	fn(); \
	if (g_tests_failed == _before) { \
		g_tests_passed++; \
		printf("PASS: %s\n", #fn); \
	} \
} while (0)

/* -------------------------------------------------------------------------
 * Minimal Bit Writer & Annex-B Builder Helpers for H.264 / H.265 Test AUs
 * ------------------------------------------------------------------------- */

typedef struct {
	uint8_t buf[256];
	size_t  bit_pos;
} bw_t;

static void bw_init(bw_t *bw)
{
	memset(bw, 0, sizeof(*bw));
}

static void bw_put_bit(bw_t *bw, uint32_t bit)
{
	size_t byte_idx = bw->bit_pos / 8;
	size_t bit_off = 7 - (bw->bit_pos % 8);
	if (bit)
		bw->buf[byte_idx] |= (uint8_t)(1U << bit_off);
	bw->bit_pos++;
}

static void bw_put_bits(bw_t *bw, uint32_t val, int n)
{
	for (int i = n - 1; i >= 0; i--)
		bw_put_bit(bw, (val >> i) & 1U);
}

static void bw_put_ue(bw_t *bw, uint32_t val)
{
	uint32_t code = val + 1;
	int bits = 0;
	for (uint32_t tmp = code; tmp > 0; tmp >>= 1)
		bits++;
	for (int i = 0; i < bits - 1; i++)
		bw_put_bit(bw, 0);
	bw_put_bits(bw, code, bits);
}

static size_t bw_byte_len(const bw_t *bw)
{
	return (bw->bit_pos + 7) / 8;
}

/* Append start code + NAL payload (with minimal emulation prevention) */
static size_t append_nal(uint8_t *dst, size_t pos, size_t cap, bool sc4, const uint8_t *nal, size_t len)
{
	size_t sc_len = sc4 ? 4 : 3;
	if (pos + sc_len + len > cap)
		return pos;
	dst[pos++] = 0x00;
	dst[pos++] = 0x00;
	if (sc4) dst[pos++] = 0x00;
	dst[pos++] = 0x01;
	memcpy(dst + pos, nal, len);
	return pos + len;
}

static size_t make_h264_pps(uint8_t *out, uint32_t pps_id, uint32_t sps_id)
{
	bw_t bw;
	bw_init(&bw);
	bw_put_bits(&bw, 0x68, 8);          /* NAL header: type 8 (PPS) */
	bw_put_ue(&bw, pps_id);             /* pic_parameter_set_id */
	bw_put_ue(&bw, sps_id);             /* seq_parameter_set_id */
	bw_put_bit(&bw, 1);
	size_t n = bw_byte_len(&bw);
	memcpy(out, bw.buf, n);
	return n;
}

static size_t make_h264_sps_write(uint8_t *out, uint32_t sps_id, uint8_t profile_idc)
{
	bw_t bw;
	bw_init(&bw);
	bw_put_bits(&bw, 0x67, 8);
	bw_put_bits(&bw, profile_idc, 8);
	bw_put_bits(&bw, 0x00, 8);
	bw_put_bits(&bw, 0x1E, 8);
	bw_put_ue(&bw, sps_id);
	bw_put_bit(&bw, 1);
	size_t n = bw_byte_len(&bw);
	memcpy(out, bw.buf, n);
	return n;
}

static size_t make_h264_idr(uint8_t *out, uint32_t pps_id)
{
	bw_t bw;
	bw_init(&bw);
	bw_put_bits(&bw, 0x65, 8);          /* NAL header: type 5 (IDR) */
	bw_put_ue(&bw, 0);                  /* first_mb_in_slice */
	bw_put_ue(&bw, 7);                  /* slice_type = I */
	bw_put_ue(&bw, pps_id);             /* pic_parameter_set_id */
	bw_put_bits(&bw, 0xAA, 8);
	size_t n = bw_byte_len(&bw);
	memcpy(out, bw.buf, n);
	return n;
}

static size_t make_h264_slice_p(uint8_t *out, uint32_t pps_id)
{
	bw_t bw;
	bw_init(&bw);
	bw_put_bits(&bw, 0x41, 8);          /* NAL header: type 1 (non-IDR) */
	bw_put_ue(&bw, 0);
	bw_put_ue(&bw, 0);
	bw_put_ue(&bw, pps_id);
	bw_put_bits(&bw, 0x55, 8);
	size_t n = bw_byte_len(&bw);
	memcpy(out, bw.buf, n);
	return n;
}

static size_t make_h264_aud(uint8_t *out)
{
	out[0] = 0x09;
	out[1] = 0xF0;
	return 2;
}

static size_t make_h265_vps(uint8_t *out, uint32_t vps_id, uint8_t temporal_p1)
{
	out[0] = (uint8_t)(32U << 1);       /* NAL type 32 (VPS) */
	out[1] = temporal_p1;
	out[2] = (uint8_t)((vps_id & 0x0FU) << 4);
	out[3] = 0x00;
	out[4] = 0x03;                      /* emulation-prevention byte (avoid literal 00 00 01) */
	out[5] = 0x01;
	return 6;
}

static size_t make_h265_sps(uint8_t *out, uint32_t sps_id, uint32_t vps_id, uint8_t temporal_p1)
{
	/*
	 * H.265 SPS payload after 2-byte NAL header:
	 *   sps_video_parameter_set_id (4 bits)
	 *   sps_max_sub_layers_minus1  (3 bits) = 0
	 *   sps_temporal_id_nesting_flag (1 bit) = 1
	 *   profile_tier_level(1, 0): 12 bytes (96 bits)
	 *   sps_seq_parameter_set_id ue(v)
	 */
	bw_t bw;
	bw_init(&bw);
	bw_put_bits(&bw, (33U << 1), 8);    /* NAL type 33 (SPS) */
	bw_put_bits(&bw, temporal_p1, 8);
	bw_put_bits(&bw, vps_id & 0x0FU, 4);
	bw_put_bits(&bw, 0, 3);             /* max_sub_layers_minus1 = 0 */
	bw_put_bit(&bw, 1);                 /* temporal_id_nesting_flag */
	for (int i = 0; i < 12; i++)
		bw_put_bits(&bw, 0x00, 8);      /* profile_tier_level (12 bytes) */
	bw_put_ue(&bw, sps_id);
	bw_put_bit(&bw, 1);
	size_t n = bw_byte_len(&bw);
	memcpy(out, bw.buf, n);
	return n;
}

static size_t make_h265_pps(uint8_t *out, uint32_t pps_id, uint32_t sps_id, uint8_t temporal_p1)
{
	bw_t bw;
	bw_init(&bw);
	bw_put_bits(&bw, (34U << 1), 8);    /* NAL type 34 (PPS) */
	bw_put_bits(&bw, temporal_p1, 8);
	bw_put_ue(&bw, pps_id);
	bw_put_ue(&bw, sps_id);
	bw_put_bit(&bw, 1);
	size_t n = bw_byte_len(&bw);
	memcpy(out, bw.buf, n);
	return n;
}

static size_t make_h265_idr(uint8_t *out, uint8_t nal_type, uint32_t pps_id, uint8_t temporal_p1)
{
	bw_t bw;
	bw_init(&bw);
	bw_put_bits(&bw, ((uint32_t)nal_type << 1), 8);
	bw_put_bits(&bw, temporal_p1, 8);
	bw_put_bit(&bw, 1);                 /* first_slice_segment_in_pic_flag = 1 */
	bw_put_bit(&bw, 0);                 /* no_output_of_prior_pics_flag = 0 (IRAP 16..23) */
	bw_put_ue(&bw, pps_id);             /* slice_pic_parameter_set_id */
	bw_put_bits(&bw, 0xCC, 8);
	size_t n = bw_byte_len(&bw);
	memcpy(out, bw.buf, n);
	return n;
}

static size_t make_h265_aud(uint8_t *out)
{
	out[0] = (uint8_t)(35U << 1);       /* AUD */
	out[1] = 0x01;
	out[2] = 0x50;
	return 3;
}

/* =========================================================================
 * Group 1: H.264 Annex-B Canonical Recovery Prefix & Cache Semantics
 * ========================================================================= */

static void test_h264_canonical_ordering_and_variants(void)
{
	hub_ps_cache_t cache;
	hub_ps_cache_init(&cache, 1);

	uint8_t aud[4], sps[32], pps[32], idr[32], psl[32];
	size_t aud_len = make_h264_aud(aud);
	size_t sps_len = make_h264_sps_write(sps, 0, 66);
	size_t pps_len = make_h264_pps(pps, 0, 0);
	size_t idr_len = make_h264_idr(idr, 0);
	size_t psl_len = make_h264_slice_p(psl, 0);

	uint8_t in[512], out[1024];
	size_t in_len = 0, out_len = 0;
	const char *reason = NULL;
	hub_nal_list_t nals;

	/* 1a. Full inline (out of order PPS before SPS, with leading AUD) -> AUD->SPS->PPS->IDR */
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, aud, aud_len);
	in_len = append_nal(in, in_len, sizeof(in), true, pps, pps_len);
	in_len = append_nal(in, in_len, sizeof(in), false, sps, sps_len);
	in_len = append_nal(in, in_len, sizeof(in), true, idr, idr_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H264, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_RECOVERY_OK, "full inline H264 recovery failed");
	CHECK(hub_annexb_scan(out, out_len, HUB_CODEC_H264, &nals) && nals.count == 4, "expected 4 NALs (no duplicate PS/AUD)");
	CHECK(nals.nals[0].nal_type == 9 && nals.nals[1].nal_type == 7 && nals.nals[2].nal_type == 8 && nals.nals[3].nal_type == 5,
	      "expected AUD->SPS->PPS->IDR ordering");

	/* 1b. Zero inline PS uses cached SPS/PPS */
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, idr, idr_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H264, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_RECOVERY_OK, "zero inline H264 recovery failed");
	CHECK(hub_annexb_scan(out, out_len, HUB_CODEC_H264, &nals) && nals.count == 3, "expected 3 NALs");
	CHECK(nals.nals[0].nal_type == 7 && nals.nals[1].nal_type == 8 && nals.nals[2].nal_type == 5, "expected SPS->PPS->IDR");

	/* 1c. SPS-only inline + cached PPS */
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, sps, sps_len);
	in_len = append_nal(in, in_len, sizeof(in), true, idr, idr_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H264, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_RECOVERY_OK, "SPS-only H264 recovery failed");
	CHECK(hub_annexb_scan(out, out_len, HUB_CODEC_H264, &nals) && nals.count == 3 && nals.nals[0].nal_type == 7 && nals.nals[1].nal_type == 8, "SPS-only canonical order");

	/* 1d. PPS-only inline + cached SPS */
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, pps, pps_len);
	in_len = append_nal(in, in_len, sizeof(in), true, idr, idr_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H264, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_RECOVERY_OK, "PPS-only H264 recovery failed");
	CHECK(hub_annexb_scan(out, out_len, HUB_CODEC_H264, &nals) && nals.count == 3 && nals.nals[0].nal_type == 7 && nals.nals[1].nal_type == 8, "PPS-only canonical order");

	/* 1e. PS after IDR does NOT satisfy current uncached IDR, but updates cache for next IDR */
	hub_ps_cache_reset(&cache, 2);
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, idr, idr_len);
	in_len = append_nal(in, in_len, sizeof(in), true, sps, sps_len);
	in_len = append_nal(in, in_len, sizeof(in), true, pps, pps_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H264, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_REJECTED,
	      "post-IDR PS must NOT satisfy current IDR");
	/* Now a bare IDR should succeed using the PS cached from the trailing NALs above */
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, idr, idr_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H264, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_RECOVERY_OK,
	      "trailing post-IDR PS should be cached for subsequent IDR");

	/* 1f. Delta AU caches valid PS but never recovers */
	hub_ps_cache_reset(&cache, 3);
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, sps, sps_len);
	in_len = append_nal(in, in_len, sizeof(in), true, pps, pps_len);
	in_len = append_nal(in, in_len, sizeof(in), true, psl, psl_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H264, in, in_len, true, out, sizeof(out), &out_len, &reason) == HUB_AU_FORWARD_DELTA,
	      "delta AU must return FORWARD_DELTA");
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, idr, idr_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H264, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_RECOVERY_OK,
	      "delta AU should have populated cache");

	/* 1g. encoder_gen reset clears cache */
	hub_ps_cache_reset(&cache, 4);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H264, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_REJECTED,
	      "reset cache must reject bare IDR");
}

static void test_h264_rejects_mismatched_and_multi_ids_and_rbsp(void)
{
	hub_ps_cache_t cache;
	hub_ps_cache_init(&cache, 1);

	uint8_t sps0[32], sps1[32], pps0_s1[32], pps1_s0[32], pps0_s0[32], idr0[32], idr1[32];
	size_t sps0_len = make_h264_sps_write(sps0, 0, 66);
	size_t sps1_len = make_h264_sps_write(sps1, 1, 77);
	size_t pps0_s0_len = make_h264_pps(pps0_s0, 0, 0);
	size_t pps0_s1_len = make_h264_pps(pps0_s1, 0, 1);
	size_t pps1_s0_len = make_h264_pps(pps1_s0, 1, 0);
	size_t idr0_len = make_h264_idr(idr0, 0);
	size_t idr1_len = make_h264_idr(idr1, 1);

	uint8_t in[512], out[1024];
	size_t in_len = 0, out_len = 0;
	const char *reason = NULL;

	/* Multi SPS IDs in one AU -> reject */
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, sps0, sps0_len);
	in_len = append_nal(in, in_len, sizeof(in), true, sps1, sps1_len);
	in_len = append_nal(in, in_len, sizeof(in), true, pps0_s0, pps0_s0_len);
	in_len = append_nal(in, in_len, sizeof(in), true, idr0, idr0_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H264, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_REJECTED,
	      "multi SPS IDs must be rejected");

	/* PPS references SPS 1 while active SPS is 0 -> reject */
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, sps0, sps0_len);
	in_len = append_nal(in, in_len, sizeof(in), true, pps0_s1, pps0_s1_len);
	in_len = append_nal(in, in_len, sizeof(in), true, idr0, idr0_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H264, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_REJECTED,
	      "PPS referencing wrong SPS must be rejected");

	/* IDR references PPS 1 while active PPS is 0 -> reject */
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, sps0, sps0_len);
	in_len = append_nal(in, in_len, sizeof(in), true, pps0_s0, pps0_s0_len);
	in_len = append_nal(in, in_len, sizeof(in), true, idr1, idr1_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H264, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_REJECTED,
	      "IDR referencing wrong PPS must be rejected");

	/* Multi PPS IDs -> reject */
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, sps0, sps0_len);
	in_len = append_nal(in, in_len, sizeof(in), true, pps0_s0, pps0_s0_len);
	in_len = append_nal(in, in_len, sizeof(in), true, pps1_s0, pps1_s0_len);
	in_len = append_nal(in, in_len, sizeof(in), true, idr0, idr0_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H264, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_REJECTED,
	      "multi PPS IDs must be rejected");

	/* RBSP unescape removes 0x03 emulation prevention byte */
	const uint8_t escaped[] = { 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x03, 0x01, 0x42 };
	uint8_t unesc[32];
	size_t un = hub_rbsp_unescape(escaped, sizeof(escaped), unesc, sizeof(unesc));
	const uint8_t expect[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x42 };
	CHECK(un == sizeof(expect) && memcmp(unesc, expect, sizeof(expect)) == 0, "RBSP unescape mismatch");

	/* Truncated / malformed SPS payload rejected */
	uint8_t bad_sps[] = { 0x67, 0x42 };
	uint32_t id = 0;
	CHECK(!hub_h264_parse_sps_id(bad_sps, sizeof(bad_sps), &id), "truncated H.264 SPS must fail");
	CHECK(cache.ps_validation_reject_count >= 4, "reject counter should track rejections");
}

/* =========================================================================
 * Group 2: H.265 Annex-B Canonical Recovery & IRAP / temporal_id Rules
 * ========================================================================= */

static void test_h265_canonical_and_irap_rules(void)
{
	hub_ps_cache_t cache;
	hub_ps_cache_init(&cache, 10);

	uint8_t aud[4], vps[16], sps[32], pps[32], idr19[32], idr20[32], cra21[32];
	size_t aud_len = make_h265_aud(aud);
	size_t vps_len = make_h265_vps(vps, 0, 1);
	size_t sps_len = make_h265_sps(sps, 0, 0, 1);
	size_t pps_len = make_h265_pps(pps, 0, 0, 1);
	size_t idr19_len = make_h265_idr(idr19, 19, 0, 1);
	size_t idr20_len = make_h265_idr(idr20, 20, 0, 1);
	size_t cra21_len = make_h265_idr(cra21, 21, 0, 1);

	uint8_t in[512], out[1024];
	size_t in_len = 0, out_len = 0;
	const char *reason = NULL;
	hub_nal_list_t nals;

	/* Out-of-order PPS -> SPS -> VPS -> IDR(19) with AUD -> AUD->VPS->SPS->PPS->IDR(19) */
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, aud, aud_len);
	in_len = append_nal(in, in_len, sizeof(in), true, pps, pps_len);
	in_len = append_nal(in, in_len, sizeof(in), true, sps, sps_len);
	in_len = append_nal(in, in_len, sizeof(in), true, vps, vps_len);
	in_len = append_nal(in, in_len, sizeof(in), true, idr19, idr19_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H265, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_RECOVERY_OK,
	      "H.265 IDR(19) canonical recovery failed");
	CHECK(hub_annexb_scan(out, out_len, HUB_CODEC_H265, &nals) && nals.count == 5, "expected 5 H.265 NALs");
	CHECK(nals.nals[0].nal_type == 35 && nals.nals[1].nal_type == 32 &&
	      nals.nals[2].nal_type == 33 && nals.nals[3].nal_type == 34 &&
	      nals.nals[4].nal_type == 19,
	      "expected AUD->VPS->SPS->PPS->IDR19 ordering");

	/* IDR(20) IDR_N_LP accepted using cached VPS/SPS/PPS */
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, idr20, idr20_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H265, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_RECOVERY_OK,
	      "H.265 IDR(20) should be accepted");

	/* CRA(21) excluded as recovery IDR */
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, cra21, cra21_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H265, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_FORWARD_DELTA,
	      "H.265 CRA(21) must NOT be treated as recovery IDR");

	/* temporal_id_plus1 == 0 malformed -> rejected */
	uint8_t bad_idr[32];
	size_t bad_idr_len = make_h265_idr(bad_idr, 19, 0, 0);
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, bad_idr, bad_idr_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H265, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_REJECTED,
	      "H.265 temporal_id_plus1==0 must be rejected");

	/* VPS / SPS ID mismatch -> rejected */
	uint8_t sps_bad_vps[32];
	size_t sps_bad_vps_len = make_h265_sps(sps_bad_vps, 0, 2, 1);
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, vps, vps_len);
	in_len = append_nal(in, in_len, sizeof(in), true, sps_bad_vps, sps_bad_vps_len);
	in_len = append_nal(in, in_len, sizeof(in), true, pps, pps_len);
	in_len = append_nal(in, in_len, sizeof(in), true, idr19, idr19_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H265, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_REJECTED,
	      "H.265 SPS referencing wrong VPS must be rejected");

	/* encoder_gen reset clears H.265 cache */
	hub_ps_cache_reset(&cache, 11);
	in_len = 0;
	in_len = append_nal(in, in_len, sizeof(in), true, idr19, idr19_len);
	CHECK(hub_build_canonical_recovery_au(&cache, HUB_CODEC_H265, in, in_len, false, out, sizeof(out), &out_len, &reason) == HUB_AU_REJECTED,
	      "H.265 reset cache must reject bare IDR");
}

/* =========================================================================
 * Group 3: Order-Independent Recovery Token Correlation
 * ========================================================================= */

static void test_recovery_token_correlation(void)
{
	hub_recov_corr_t rc;
	hub_recov_init(&rc, 1);

	/* Probe before push return */
	uint64_t t1 = hub_recov_begin_attempt(&rc, 1000);
	CHECK(rc.state == HUB_RECOV_PENDING, "state should be PENDING");
	CHECK(!hub_recov_on_probe(&rc, 1, t1), "probe alone should not complete without push_ok");
	CHECK(hub_recov_on_push_result(&rc, 1, t1, true), "push_ok after probe must transition to STREAMING");
	CHECK(rc.state == HUB_RECOV_STREAMING, "state should be STREAMING");

	/* Push return before probe */
	hub_recov_invalidate(&rc);
	uint64_t t2 = hub_recov_begin_attempt(&rc, 2000);
	CHECK(!hub_recov_on_push_result(&rc, 1, t2, true), "push_ok alone waits for probe");
	CHECK(hub_recov_on_probe(&rc, 1, t2), "probe after push_ok must transition to STREAMING");

	/* Stale token & wrong branch_gen ignored */
	hub_recov_invalidate(&rc);
	uint64_t t3 = hub_recov_begin_attempt(&rc, 3000);
	CHECK(!hub_recov_on_probe(&rc, 1, t1), "stale token must be ignored");
	CHECK(!hub_recov_on_probe(&rc, 99, t3), "wrong branch_gen must be ignored");
	CHECK(rc.state == HUB_RECOV_PENDING, "still PENDING");

	/* Non-OK push invalidates attempt */
	CHECK(!hub_recov_on_push_result(&rc, 1, t3, false), "non-OK push cannot complete");
	CHECK(rc.state == HUB_RECOV_WAIT_IDR, "non-OK push must re-arm WAIT_IDR");

	/* branch_gen bump invalidates active attempt */
	uint64_t t4 = hub_recov_begin_attempt(&rc, 4000);
	hub_recov_bump_branch_gen(&rc);
	CHECK(rc.state == HUB_RECOV_WAIT_IDR, "branch_gen bump resets to WAIT_IDR");
	CHECK(!hub_recov_on_probe(&rc, 1, t4), "old branch_gen probe ignored after bump");

	/* 1s watchdog re-arms WAIT_IDR */
	(void)hub_recov_begin_attempt(&rc, 1000000000ULL);
	CHECK(!hub_recov_check_watchdog(&rc, 1500000000ULL, HUB_RECOV_WATCHDOG_NS), "0.5s should not fire watchdog");
	CHECK(hub_recov_check_watchdog(&rc, 2000000000ULL, HUB_RECOV_WATCHDOG_NS), "1.0s must fire watchdog");
	CHECK(rc.state == HUB_RECOV_WAIT_IDR, "watchdog must re-arm WAIT_IDR");
}

/* =========================================================================
 * Group 4: Non-Double-Counted Teardown Budget State Machine
 * ========================================================================= */

static void test_teardown_budget_accounting(void)
{
	hub_td_budget_t b;
	hub_td_budget_init(&b);

	/* Enqueue-failure rollback decrements once */
	hub_td_job_t j_rb = { 0 };
	CHECK(hub_td_budget_reserve(&b, &j_rb), "reserve should succeed");
	CHECK(b.retained_bundles == 1, "retained == 1");
	hub_td_budget_rollback(&b, &j_rb);
	hub_td_budget_rollback(&b, &j_rb); /* idempotent */
	CHECK(b.retained_bundles == 0, "rollback must release exactly once");

	/* QUEUED -> RUNNING -> STUCK_REAPER keeps retained_bundles==1 & frees worker slot */
	hub_td_job_t j_sr = { 0 };
	CHECK(hub_td_budget_reserve(&b, &j_sr), "reserve j_sr");
	CHECK(hub_td_budget_start_run(&b, &j_sr), "start_run j_sr");
	CHECK(b.retained_bundles == 1 && b.worker_slots_occupied == 1, "1 retained, 1 worker");
	hub_td_budget_mark_stuck_reaper(&b, &j_sr);
	CHECK(b.retained_bundles == 1 && b.worker_slots_occupied == 0 && b.stuck_reaper_count == 1,
	      "STUCK_REAPER keeps retained_bundles==1 and frees worker slot");
	hub_td_budget_mark_done(&b, &j_sr);
	hub_td_budget_mark_done(&b, &j_sr); /* repeated mark_done releases once */
	CHECK(b.retained_bundles == 0 && b.worker_slots_occupied == 0, "done releases once");

	/* 4 hung workers hold 4 worker slots without double-counting in retained_bundles */
	hub_td_job_t hung[4];
	memset(hung, 0, sizeof(hung));
	for (int i = 0; i < 4; i++) {
		CHECK(hub_td_budget_reserve(&b, &hung[i]), "reserve hung");
		CHECK(hub_td_budget_start_run(&b, &hung[i]), "start hung");
		hub_td_budget_mark_hung(&b, &hung[i]);
	}
	CHECK(b.retained_bundles == 4, "4 hung bundles retained (no double count)");
	CHECK(b.worker_slots_occupied == 4, "4 worker slots occupied");
	CHECK(b.hung_worker_count == 4, "4 hung workers tracked");
	for (int i = 0; i < 4; i++)
		hub_td_budget_mark_done(&b, &hung[i]);
	CHECK(b.retained_bundles == 0 && b.worker_slots_occupied == 0 && b.hung_worker_count == 0,
	      "hung workers clean release");

	/* Reject / overflow when retained budget is full (16) */
	hub_td_job_t full[HUB_MAX_TEARDOWN_RETAINED];
	memset(full, 0, sizeof(full));
	for (int i = 0; i < HUB_MAX_TEARDOWN_RETAINED; i++)
		CHECK(hub_td_budget_reserve(&b, &full[i]), "reserve up to max");
	hub_td_job_t extra = { 0 };
	CHECK(!hub_td_budget_reserve(&b, &extra), "17th bundle must be rejected");
	CHECK(b.retained_bundles == HUB_MAX_TEARDOWN_RETAINED && b.rejected_count == 1, "retained capped at 16");
}

/* =========================================================================
 * Group 5: Event-Driven Master State Reconciliation
 * ========================================================================= */

static void test_state_reconciliation(void)
{
	hub_state_ctrl_t sc;
	hub_state_ctrl_init(&sc);

	bool call_set = false, new_epoch = false;
	hub_pstate_t target = HUB_PSTATE_NULL;

	/* Rapid 0 -> 1 -> 0 -> 1 -> 0 */
	hub_state_ctrl_on_active_changed(&sc, 1);
	CHECK(hub_state_ctrl_desired(&sc) == HUB_PSTATE_PLAYING, "desired PLAYING for active=1");
	uint64_t g1 = sc.state_generation;

	/* Simulate ASYNC pending PLAYING -> should park without spinning */
	bool park = hub_state_ctrl_reconcile(&sc, g1, HUB_PSTATE_PAUSED, true, HUB_PSTATE_PLAYING, false,
	                                     &call_set, &target, &new_epoch);
	CHECK(park && !call_set, "must park when ASYNC target already matches desired");

	/* Now flip back to 0 -> newer generation wants PAUSED -> must NOT park, must set PAUSED */
	hub_state_ctrl_on_active_changed(&sc, 0);
	uint64_t g2 = sc.state_generation;
	park = hub_state_ctrl_reconcile(&sc, g2, HUB_PSTATE_PAUSED, true, HUB_PSTATE_PLAYING, false,
	                                &call_set, &target, &new_epoch);
	CHECK(!park && call_set && target == HUB_PSTATE_PAUSED, "opposite target must issue set_state(PAUSED)");
	CHECK(!sc.activation_epoch_started, "PAUSED transition clears epoch");

	/* Re-activate 1 -> PLAYING starts new epoch */
	hub_state_ctrl_on_active_changed(&sc, 1);
	park = hub_state_ctrl_reconcile(&sc, sc.state_generation, HUB_PSTATE_PAUSED, false, HUB_PSTATE_NULL, false,
	                                &call_set, &target, &new_epoch);
	CHECK(!park && call_set && target == HUB_PSTATE_PLAYING && new_epoch, "PLAYING transition starts new epoch");

	/* Stale pipe_gen bus error is ignored */
	uint64_t cur_gen = sc.pipe_gen;
	CHECK(!hub_state_ctrl_on_bus_error(&sc, cur_gen + 99), "stale pipe_gen error must be ignored");
	CHECK(!sc.pipeline_failed && sc.activation_epoch_started, "epoch intact after stale error");

	/* Active pipe_gen bus error marks failed & clears epoch */
	CHECK(hub_state_ctrl_on_bus_error(&sc, cur_gen), "active pipe_gen error must fail");
	CHECK(sc.pipeline_failed && !sc.activation_epoch_started, "active error clears epoch");

	/* Encoder recreate bumps pipe_gen & clears failure */
	hub_state_ctrl_on_encoder_recreate(&sc);
	CHECK(sc.pipe_gen == cur_gen + 1 && !sc.pipeline_failed && !sc.activation_epoch_started,
	      "encoder recreate bumps pipe_gen and resets state");
}

/* =========================================================================
 * Group 6: Fair Round-Robin Dispatcher & Ring Drop-Flag Semantics
 * ========================================================================= */

static void test_round_robin_and_ring_drop_flag(void)
{
	hub_rr_sched_t s;
	hub_rr_sched_init(&s);

	int served[HUB_TRACK_COUNT] = { 0, 0, 0 };
	int starts[HUB_TRACK_COUNT] = { 0, 0, 0 };
	for (int round = 0; round < 30; round++) {
		hub_track_t order[HUB_TRACK_COUNT];
		int quotas[HUB_TRACK_COUNT];
		hub_rr_sched_order(&s, order, quotas);
		starts[order[0]]++;
		for (int i = 0; i < HUB_TRACK_COUNT; i++)
			served[order[i]] += quotas[i];
	}
	CHECK(starts[0] == 10 && starts[1] == 10 && starts[2] == 10, "RR must rotate starting track evenly");
	CHECK(served[HUB_TRACK_VIDEO] == 60 && served[HUB_TRACK_OPUS] == 120 && served[HUB_TRACK_AAC] == 120,
	      "RR quotas must match 2/4/4 without starvation");

	/* Drop-oldest ring + atomic dropped_since_last_pop cleared on pop */
	hub_ring_ctrl_t r;
	hub_ring_ctrl_init(&r, 3);
	bool evicted = false;
	size_t ev_idx = 0, pop_idx = 0;
	bool had_drop = false;

	(void)hub_ring_ctrl_push(&r, &evicted, &ev_idx); CHECK(!evicted, "push 1");
	(void)hub_ring_ctrl_push(&r, &evicted, &ev_idx); CHECK(!evicted, "push 2");
	(void)hub_ring_ctrl_push(&r, &evicted, &ev_idx); CHECK(!evicted, "push 3");
	(void)hub_ring_ctrl_push(&r, &evicted, &ev_idx); CHECK(evicted && ev_idx == 0 && r.drop_count == 1, "push 4 evicts oldest");

	CHECK(hub_ring_ctrl_pop(&r, &pop_idx, &had_drop) && had_drop && pop_idx == 1, "first pop sees drop flag");
	CHECK(hub_ring_ctrl_pop(&r, &pop_idx, &had_drop) && !had_drop && pop_idx == 2, "second pop sees cleared drop flag");
	CHECK(hub_ring_ctrl_pop(&r, &pop_idx, &had_drop) && !had_drop && pop_idx == 0, "third pop ok (wrapped index 0)");
	CHECK(!hub_ring_ctrl_pop(&r, &pop_idx, &had_drop), "empty pop returns false");
}

/* =========================================================================
 * Group 7: Callback Lifetime Accounting
 * ========================================================================= */

static void test_callback_lifetime_accounting(void)
{
	hub_cb_acct_t a;
	hub_cb_acct_init(&a);

	CHECK(hub_cb_acct_begin_oneshot(&a), "begin oneshot");
	CHECK(hub_cb_acct_attach_source(&a), "attach source");
	CHECK(hub_cb_acct_enter_cb(&a), "enter cb");
	CHECK(!hub_cb_acct_is_drained(&a), "not drained");

	hub_cb_acct_begin_close(&a);
	CHECK(!hub_cb_acct_begin_oneshot(&a), "new oneshot rejected while closing");
	CHECK(!hub_cb_acct_enter_cb(&a), "new cb entry rejected while closing");
	CHECK(!hub_cb_acct_end_oneshot(&a), "still source + active cb");
	CHECK(!hub_cb_acct_destroy_source(&a), "still active cb");
	CHECK(hub_cb_acct_leave_cb(&a), "leaving last cb drains completely");
	CHECK(hub_cb_acct_is_drained(&a), "fully drained");
}

/* =========================================================================
 * Group 8: Push Budget, Audio Clamp, Ceiling Trim, Backoff, Latency Stats
 * ========================================================================= */

static void test_budget_audio_backoff_and_latency(void)
{
	/* Push budget: 3 consecutive overruns -> quarantine */
	hub_push_budget_t pb;
	hub_push_budget_init(&pb);
	CHECK(!hub_push_budget_record(&pb, HUB_PUSH_BUDGET_NS + 1, 100), "overrun 1");
	CHECK(!hub_push_budget_record(&pb, HUB_PUSH_BUDGET_NS + 1, 200), "overrun 2");
	CHECK(hub_push_budget_record(&pb, HUB_PUSH_BUDGET_NS + 1, 300), "3rd consecutive overrun quarantines");

	/* >10 overruns in 1s (non-consecutive) -> quarantine */
	hub_push_budget_init(&pb);
	bool q = false;
	for (int i = 0; i < 11; i++) {
		q = hub_push_budget_record(&pb, HUB_PUSH_BUDGET_NS + 1, (uint64_t)(i * 50000000));
		if (i < 10) {
			CHECK(!q, "should not quarantine before 11th overrun");
			CHECK(!hub_push_budget_record(&pb, 1000, (uint64_t)(i * 50000000 + 1000)), "fast push resets consec");
		}
	}
	CHECK(q, "11th overrun in 1s window must quarantine");

	/* Strictly-increasing gap-preserving audio PTS clamp */
	hub_audio_pts_state_t ap;
	hub_audio_pts_init(&ap);
	bool disc = false;
	CHECK(hub_audio_clamp_pts(&ap, 100, 20, &disc) == 100 && !disc, "first audio pts");
	CHECK(hub_audio_clamp_pts(&ap, 120, 20, &disc) == 120 && !disc, "contiguous audio pts");
	CHECK(hub_audio_clamp_pts(&ap, 500, 20, &disc) == 500 && !disc, "gap preserved");
	CHECK(hub_audio_clamp_pts(&ap, 400, 20, &disc) == 520 && disc, "backward pts clamped to last+dur with discont");

	/* Ceiling PCM trim */
	CHECK(hub_pcm_trim_frames_ceil(0, 48000, 1024) == 0, "zero delta");
	CHECK(hub_pcm_trim_frames_ceil(1, 48000, 1024) == 1, "1 ns rounds up to 1 frame");
	CHECK(hub_pcm_trim_frames_ceil(1000000000ULL, 48000, 999999) == 48000, "exact 1s @ 48k");
	CHECK(hub_pcm_trim_frames_ceil(1000000000ULL, 44100, 1024) == 1024, "clamped to max_frames");
	CHECK(hub_pcm_trim_frames_ceil(UINT64_MAX, 48000, 4096) == 4096, "overflow-safe max clamp");

	/* Reconnect backoff: 1s -> 2s -> 4s -> 8s -> 15s (capped), reset after >10s STREAMING */
	hub_reconn_t rc;
	hub_reconn_init(&rc);
	hub_reconn_on_connecting(&rc);
	CHECK(hub_reconn_on_disconnect(&rc, 1000) == 1000, "attempt 1: 1s");
	CHECK(hub_reconn_on_disconnect(&rc, 2000) == 2000, "attempt 2: 2s");
	CHECK(hub_reconn_on_disconnect(&rc, 3000) == 4000, "attempt 3: 4s");
	CHECK(hub_reconn_on_disconnect(&rc, 4000) == 8000, "attempt 4: 8s");
	CHECK(hub_reconn_on_disconnect(&rc, 5000) == 15000, "attempt 5: 15s");
	CHECK(hub_reconn_on_disconnect(&rc, 6000) == 15000, "attempt 6: capped at 15s");

	hub_reconn_on_streaming(&rc, 1000000000ULL);
	CHECK(hub_reconn_on_disconnect(&rc, 1000000000ULL + 5000000000ULL) == 15000, "<10s streaming does not reset");
	hub_reconn_on_streaming(&rc, 10000000000ULL);
	CHECK(hub_reconn_on_disconnect(&rc, 10000000000ULL + HUB_RECONNECT_RESET_NS + 1ULL) == 1000, ">10s streaming resets backoff to 1s");

	/* Latency percentile stats */
	hub_latency_stats_t ls;
	hub_latency_stats_init(&ls);
	for (uint64_t i = 1; i <= 100; i++)
		hub_latency_stats_record(&ls, i * 1000ULL);
	hub_latency_snapshot_t snap;
	hub_latency_stats_snapshot(&ls, &snap);
	CHECK(snap.total_count == 100, "count 100");
	CHECK(snap.max_ns == 100000ULL, "max 100 us");
	CHECK(snap.p50_ns >= 49000ULL && snap.p50_ns <= 52000ULL, "p50 around 50 us");
	CHECK(snap.p95_ns >= 94000ULL && snap.p95_ns <= 97000ULL, "p95 around 95 us");
	CHECK(snap.p99_ns >= 98000ULL && snap.p99_ns <= 100000ULL, "p99 around 99 us");
}

int main(void)
{
	RUN_TEST(test_h264_canonical_ordering_and_variants);
	RUN_TEST(test_h264_rejects_mismatched_and_multi_ids_and_rbsp);
	RUN_TEST(test_h265_canonical_and_irap_rules);
	RUN_TEST(test_recovery_token_correlation);
	RUN_TEST(test_teardown_budget_accounting);
	RUN_TEST(test_state_reconciliation);
	RUN_TEST(test_round_robin_and_ring_drop_flag);
	RUN_TEST(test_callback_lifetime_accounting);
	RUN_TEST(test_budget_audio_backoff_and_latency);

	printf("\nResults: %d passed, %d failed\n", g_tests_passed, g_tests_failed);
	return g_tests_failed == 0 ? 0 : 1;
}
