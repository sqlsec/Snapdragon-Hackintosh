/*
 * Copyright (c) 2026 Snapdragon-X-Elite-Hackintosh Contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 *
 * Clean-room read-only parser for Qualcomm X1E80100 hardware sleep statistics:
 *   1. RPMh / AOSS SoC sleep stats SRAM (DT soc@0/sram@c3f0000, 0x400 bytes):
 *      records tagged AOSD / CXSD / DDR with 32-bit count and 64-bit 19.2 MHz
 *      XO counter timestamps and accumulated sleep duration.
 *   2. SMEM subsystem sleep stats (0xFFE00000, 2 MiB):
 *      read-only $TOC / $PRT scan for APSS, ADSP (item 606), CDSP (item 607),
 *      WPSS (item 605, pid 13), and Modem (item 605, pid 1).
 *
 * Pure C header shared with host ASan/UBSan unit tests. Never writes hardware.
 */

#ifndef X1E_RPMH_STATS_PARSER_H
#define X1E_RPMH_STATS_PARSER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Verified X1E80100 hardware physical addresses (Lenovo Yoga Slim 7x DT). */
#define X1E_RPMH_STATS_PHYS        0x0C3F0000ULL
#define X1E_RPMH_STATS_SIZE        0x400U
#define X1E_RPMH_STATS_WORDS       (X1E_RPMH_STATS_SIZE / 4U)
#define X1E_RPMH_XO_KHZ            19200ULL /* 19.2 MHz AOSS system counter */

#define X1E_SMEM_PHYS              0xFFE00000ULL
#define X1E_SMEM_SIZE              0x00200000U
#define X1E_SMEM_TOC_OFFSET        (X1E_SMEM_SIZE - 0x1000U)
#define X1E_SMEM_TOC_MAGIC         0x434F5424U /* "$TOC" */
#define X1E_SMEM_PRT_MAGIC         0x54525024U /* "$PRT" */
#define X1E_SMEM_ITEM_CANARY       0xA5A5U
#define X1E_SMEM_HOST_APPS         0U
#define X1E_SMEM_HOST_MODEM        1U
#define X1E_SMEM_HOST_ADSP         2U
#define X1E_SMEM_HOST_CDSP         5U
#define X1E_SMEM_HOST_WPSS         13U
#define X1E_SMEM_HOST_GLOBAL       0xFFFEU

/* 4-byte ASCII tags in LE/BE and both uppercase/lowercase (X1E80100 SRAM uses lowercase LE). */
#define X1E_TAG_LE(a, b, c, d) \
	((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) | \
	 ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))
#define X1E_TAG_BE(a, b, c, d) \
	((uint32_t)(uint8_t)(d) | ((uint32_t)(uint8_t)(c) << 8) | \
	 ((uint32_t)(uint8_t)(b) << 16) | ((uint32_t)(uint8_t)(a) << 24))

#define X1E_STAT_AOSD_LE           X1E_TAG_LE('A', 'O', 'S', 'D')
#define X1E_STAT_AOSD_BE           X1E_TAG_BE('A', 'O', 'S', 'D')
#define X1E_STAT_AOSD_LC_LE        X1E_TAG_LE('a', 'o', 's', 'd')
#define X1E_STAT_AOSD_LC_BE        X1E_TAG_BE('a', 'o', 's', 'd')
#define X1E_STAT_CXSD_LE           X1E_TAG_LE('C', 'X', 'S', 'D')
#define X1E_STAT_CXSD_BE           X1E_TAG_BE('C', 'X', 'S', 'D')
#define X1E_STAT_CXSD_LC_LE        X1E_TAG_LE('c', 'x', 's', 'd')
#define X1E_STAT_CXSD_LC_BE        X1E_TAG_BE('c', 'x', 's', 'd')
#define X1E_STAT_DDR_LE            X1E_TAG_LE('D', 'D', 'R', ' ')
#define X1E_STAT_DDR_BE            X1E_TAG_BE('D', 'D', 'R', ' ')
#define X1E_STAT_DDR_LC_LE         X1E_TAG_LE('d', 'd', 'r', ' ')
#define X1E_STAT_DDR_LC_BE         X1E_TAG_BE('d', 'd', 'r', ' ')
#define X1E_STAT_DDR0_LE           X1E_TAG_LE('D', 'D', 'R', '\0')
#define X1E_STAT_DDR0_BE           X1E_TAG_BE('D', 'D', 'R', '\0')
#define X1E_STAT_DDR0_LC_LE        X1E_TAG_LE('d', 'd', 'r', '\0')
#define X1E_STAT_DDR0_LC_BE        X1E_TAG_BE('d', 'd', 'r', '\0')

typedef struct {
	bool     found;
	uint32_t offset;
	uint32_t count;
	uint64_t last_entered;
	uint64_t last_exited;
	uint64_t accumulated_ticks;
	uint64_t accumulated_ms;
} x1e_sleep_stat_rec_t;

typedef struct {
	uint32_t             hdr[4];
	x1e_sleep_stat_rec_t aosd;
	x1e_sleep_stat_rec_t cxsd;
	x1e_sleep_stat_rec_t ddr;
} x1e_rpmh_sleep_stats_t;

typedef struct {
	x1e_sleep_stat_rec_t apss;
	x1e_sleep_stat_rec_t adsp;
	x1e_sleep_stat_rec_t cdsp;
	x1e_sleep_stat_rec_t wpss;
	x1e_sleep_stat_rec_t modem;
} x1e_subsys_sleep_stats_t;

static inline uint64_t
x1e_rpmh_u64_from_words(uint32_t lo, uint32_t hi)
{
	return (uint64_t)lo | ((uint64_t)hi << 32);
}

static inline uint64_t
x1e_rpmh_ticks_to_ms(uint64_t ticks)
{
	return ticks / X1E_RPMH_XO_KHZ;
}

static inline void
x1e_rpmh_fill_record(x1e_sleep_stat_rec_t *dst, const uint32_t *words, size_t word_idx)
{
	dst->found = true;
	dst->offset = (uint32_t)(word_idx * 4U);
	dst->count = words[word_idx + 1U];
	dst->last_entered = x1e_rpmh_u64_from_words(words[word_idx + 2U], words[word_idx + 3U]);
	dst->last_exited = x1e_rpmh_u64_from_words(words[word_idx + 4U], words[word_idx + 5U]);
	dst->accumulated_ticks = x1e_rpmh_u64_from_words(words[word_idx + 6U], words[word_idx + 7U]);
	dst->accumulated_ms = x1e_rpmh_ticks_to_ms(dst->accumulated_ticks);
}

/*
 * Parse a 32-bit word snapshot of the qcom,rpmh-stats SRAM (typically 256 words = 0x400 B).
 * Self-discovers AOSD / CXSD / DDR entries at any aligned 4-byte offset while
 * preserving the first 4 header words for bring-up diagnostics.
 */
static inline void
x1e_rpmh_parse_sram_words(const uint32_t *words, size_t num_words, x1e_rpmh_sleep_stats_t *out)
{
	if (!out) {
		return;
	}
	const x1e_rpmh_sleep_stats_t zero = { {0, 0, 0, 0}, {false, 0, 0, 0, 0, 0, 0}, {false, 0, 0, 0, 0, 0, 0}, {false, 0, 0, 0, 0, 0, 0} };
	*out = zero;
	if (!words || num_words < 8U) {
		return;
	}
	for (size_t i = 0; i < 4U && i < num_words; i++) {
		out->hdr[i] = words[i];
	}
	/* Each record needs 8 u32 words (32 bytes: type, count, entered[2], exited[2], accum[2]). */
	size_t limit = num_words - 7U;
	for (size_t i = 0; i < limit; i++) {
		uint32_t tag = words[i];
		if (!out->aosd.found &&
		    (tag == X1E_STAT_AOSD_LE || tag == X1E_STAT_AOSD_BE ||
		     tag == X1E_STAT_AOSD_LC_LE || tag == X1E_STAT_AOSD_LC_BE)) {
			x1e_rpmh_fill_record(&out->aosd, words, i);
			i += 7U;
		} else if (!out->cxsd.found &&
		    (tag == X1E_STAT_CXSD_LE || tag == X1E_STAT_CXSD_BE ||
		     tag == X1E_STAT_CXSD_LC_LE || tag == X1E_STAT_CXSD_LC_BE)) {
			x1e_rpmh_fill_record(&out->cxsd, words, i);
			i += 7U;
		} else if (!out->ddr.found &&
		    (tag == X1E_STAT_DDR_LE || tag == X1E_STAT_DDR_BE ||
		     tag == X1E_STAT_DDR_LC_LE || tag == X1E_STAT_DDR_LC_BE ||
		     tag == X1E_STAT_DDR0_LE || tag == X1E_STAT_DDR0_BE ||
		     tag == X1E_STAT_DDR0_LC_LE || tag == X1E_STAT_DDR0_LC_BE)) {
			x1e_rpmh_fill_record(&out->ddr, words, i);
			i += 7U;
		}
	}
}

/*
 * Read-only SMEM 32-bit word reader callback abstraction so the exact same
 * parser runs on device MMIO in XNU and on flat byte arrays in host ASan/UBSan tests.
 */
typedef uint32_t (*x1e_smem_rd32_fn)(const void *ctx, uint32_t offset);

static inline bool
x1e_smem_find_partition(x1e_smem_rd32_fn rd32, const void *ctx, uint32_t smem_size,
    uint16_t host_a, uint16_t host_b, uint32_t *part_off, uint32_t *part_sz)
{
	if (!rd32 || smem_size < 0x2000U || !part_off || !part_sz) {
		return false;
	}
	uint32_t toc = smem_size - 0x1000U;
	if (rd32(ctx, toc) != X1E_SMEM_TOC_MAGIC || rd32(ctx, toc + 4U) != 1U) {
		return false;
	}
	uint32_t count = rd32(ctx, toc + 8U);
	uint32_t max_entries = (0x1000U - 32U) / 48U;
	if (count > max_entries) {
		count = max_entries;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint32_t e = toc + 32U + i * 48U;
		uint32_t off = rd32(ctx, e);
		uint32_t sz = rd32(ctx, e + 4U);
		uint32_t hosts = rd32(ctx, e + 12U);
		uint16_t h0 = (uint16_t)(hosts & 0xFFFFU);
		uint16_t h1 = (uint16_t)((hosts >> 16) & 0xFFFFU);
		if (off == 0U || sz < 64U || (off & 3U) != 0U || (sz & 3U) != 0U) {
			continue;
		}
		if (off > toc || sz > toc - off) {
			continue;
		}
		if (!((h0 == host_a && h1 == host_b) || (h0 == host_b && h1 == host_a))) {
			continue;
		}
		if (rd32(ctx, off) != X1E_SMEM_PRT_MAGIC) {
			continue;
		}
		*part_off = off;
		*part_sz = sz;
		return true;
	}
	return false;
}

/*
 * Scan uncached items (growing up from part_off + 32) and cached items (growing
 * down from part_off + part_sz) inside a validated SMEM partition.
 */
static inline bool
x1e_smem_find_item_in_part(x1e_smem_rd32_fn rd32, const void *ctx,
    uint32_t part_off, uint32_t part_sz, uint16_t target_item,
    uint32_t *data_off, uint32_t *data_sz)
{
	if (!rd32 || part_sz < 64U || !data_off || !data_sz) {
		return false;
	}
	uint32_t free_uncached = rd32(ctx, part_off + 12U);
	if (free_uncached > part_sz) {
		free_uncached = part_sz;
	}
	/* 1. Uncached items: header at cur (16 B), payload immediately after. */
	uint32_t cur = 32U;
	for (unsigned int guard = 0; guard < 512U && cur + 16U <= free_uncached; guard++) {
		uint32_t w0 = rd32(ctx, part_off + cur);
		uint16_t canary = (uint16_t)(w0 & 0xFFFFU);
		uint16_t item = (uint16_t)((w0 >> 16) & 0xFFFFU);
		if (canary != X1E_SMEM_ITEM_CANARY) {
			break;
		}
		uint32_t sz = rd32(ctx, part_off + cur + 4U);
		uint32_t w2 = rd32(ctx, part_off + cur + 8U);
		uint16_t pad_data = (uint16_t)(w2 & 0xFFFFU);
		if (sz > free_uncached - (cur + 16U) || pad_data > sz) {
			break;
		}
		if (item == target_item) {
			*data_off = part_off + cur + 16U;
			*data_sz = sz - (uint32_t)pad_data;
			return true;
		}
		uint32_t step = 16U + sz;
		if (step == 0U || step > free_uncached - cur) {
			break;
		}
		cur += step;
	}

	/* 2. Cached items: header grows downward from part_off + part_sz. */
	uint32_t free_cached = rd32(ctx, part_off + 16U);
	if (free_cached < 32U || free_cached > part_sz) {
		return false;
	}
	uint32_t end = part_sz;
	for (unsigned int guard = 0; guard < 512U && end >= free_cached + 16U; guard++) {
		uint32_t hdr = end - 16U;
		uint32_t w0 = rd32(ctx, part_off + hdr);
		uint16_t canary = (uint16_t)(w0 & 0xFFFFU);
		uint16_t item = (uint16_t)((w0 >> 16) & 0xFFFFU);
		if (canary != X1E_SMEM_ITEM_CANARY) {
			break;
		}
		uint32_t sz = rd32(ctx, part_off + hdr + 4U);
		uint32_t w2 = rd32(ctx, part_off + hdr + 8U);
		uint16_t pad_data = (uint16_t)(w2 & 0xFFFFU);
		uint16_t pad_hdr = (uint16_t)((w2 >> 16) & 0xFFFFU);
		if (sz > hdr - free_cached || pad_hdr > hdr || pad_data > sz) {
			break;
		}
		uint32_t payload = hdr - sz;
		if (item == target_item) {
			*data_off = part_off + payload;
			*data_sz = sz - (uint32_t)pad_data;
			return true;
		}
		if (payload <= free_cached) {
			break;
		}
		end = payload;
	}
	return false;
}

static inline bool
x1e_smem_read_subsys_stat(x1e_smem_rd32_fn rd32, const void *ctx, uint32_t smem_size,
    uint16_t remote_host, uint16_t item_id, x1e_sleep_stat_rec_t *out)
{
	if (!rd32 || !out) {
		return false;
	}
	uint32_t p_off = 0U, p_sz = 0U, d_off = 0U, d_sz = 0U;
	bool found = false;
	if (remote_host != X1E_SMEM_HOST_GLOBAL) {
		if (x1e_smem_find_partition(rd32, ctx, smem_size, X1E_SMEM_HOST_APPS, remote_host, &p_off, &p_sz)) {
			found = x1e_smem_find_item_in_part(rd32, ctx, p_off, p_sz, item_id, &d_off, &d_sz);
		}
	}
	if (!found) {
		if (x1e_smem_find_partition(rd32, ctx, smem_size, X1E_SMEM_HOST_GLOBAL, X1E_SMEM_HOST_GLOBAL, &p_off, &p_sz)) {
			found = x1e_smem_find_item_in_part(rd32, ctx, p_off, p_sz, item_id, &d_off, &d_sz);
		}
	}
	if (!found || d_sz < 32U || (d_off & 3U) != 0U || d_off > smem_size - 32U) {
		return false;
	}
	uint32_t w[8];
	for (unsigned int i = 0; i < 8U; i++) {
		w[i] = rd32(ctx, d_off + i * 4U);
	}
	/* SMEM subsystem_stats layout: version(u32), count(u32), entered(u64), exited(u64), accum(u64). */
	out->found = true;
	out->offset = d_off;
	out->count = w[1];
	out->last_entered = x1e_rpmh_u64_from_words(w[2], w[3]);
	out->last_exited = x1e_rpmh_u64_from_words(w[4], w[5]);
	out->accumulated_ticks = x1e_rpmh_u64_from_words(w[6], w[7]);
	out->accumulated_ms = x1e_rpmh_ticks_to_ms(out->accumulated_ticks);
	return true;
}

static inline void
x1e_smem_parse_subsys_stats(x1e_smem_rd32_fn rd32, const void *ctx, uint32_t smem_size,
    x1e_subsys_sleep_stats_t *out)
{
	if (!out) {
		return;
	}
	const x1e_subsys_sleep_stats_t zero = {
		{false, 0, 0, 0, 0, 0, 0}, {false, 0, 0, 0, 0, 0, 0},
		{false, 0, 0, 0, 0, 0, 0}, {false, 0, 0, 0, 0, 0, 0},
		{false, 0, 0, 0, 0, 0, 0},
	};
	*out = zero;
	if (!rd32 || smem_size < 0x2000U) {
		return;
	}
	/* APSS: item 631 (global) or fallback item 605 (apps). */
	if (!x1e_smem_read_subsys_stat(rd32, ctx, smem_size, X1E_SMEM_HOST_GLOBAL, 631U, &out->apss)) {
		(void)x1e_smem_read_subsys_stat(rd32, ctx, smem_size, X1E_SMEM_HOST_APPS, 605U, &out->apss);
	}
	(void)x1e_smem_read_subsys_stat(rd32, ctx, smem_size, X1E_SMEM_HOST_ADSP, 606U, &out->adsp);
	(void)x1e_smem_read_subsys_stat(rd32, ctx, smem_size, X1E_SMEM_HOST_CDSP, 607U, &out->cdsp);
	(void)x1e_smem_read_subsys_stat(rd32, ctx, smem_size, X1E_SMEM_HOST_WPSS, 605U, &out->wpss);
	(void)x1e_smem_read_subsys_stat(rd32, ctx, smem_size, X1E_SMEM_HOST_MODEM, 605U, &out->modem);
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_RPMH_STATS_PARSER_H */
