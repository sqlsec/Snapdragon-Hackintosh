/*
 * Copyright (c) 2026 Snapdragon-X-Elite-Hackintosh Contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 *
 * Host ASan/UBSan unit tests for clean-room Qualcomm RPMh SRAM & SMEM
 * hardware sleep-stats parsers.
 */

#include "x1e_rpmh_stats_parser.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <vector>

static void
put_u32(std::vector<uint8_t> &buf, uint32_t off, uint32_t v)
{
	memcpy(buf.data() + off, &v, sizeof(v));
}

static void
put_u64(std::vector<uint8_t> &buf, uint32_t off, uint64_t v)
{
	memcpy(buf.data() + off, &v, sizeof(v));
}

static uint32_t
vec_rd32(const void *ctx, uint32_t off)
{
	const auto *buf = static_cast<const std::vector<uint8_t> *>(ctx);
	assert(off + 4U <= buf->size());
	assert((off & 3U) == 0U);
	uint32_t v = 0U;
	memcpy(&v, buf->data() + off, sizeof(v));
	return v;
}

static void
test_rpmh_sram_be_and_le_tags(void)
{
	uint32_t sram[X1E_RPMH_STATS_WORDS];
	memset(sram, 0, sizeof(sram));

	/* Header words */
	sram[0] = 0x12345678U;
	sram[1] = 0x00000048U;

	/* Record 0 at offset 0x48 (word 18): AOSD in BE/reversed wire order */
	size_t w = 0x48U / 4U;
	sram[w + 0] = X1E_STAT_AOSD_BE;
	sram[w + 1] = 42U;
	sram[w + 2] = 1000U; sram[w + 3] = 0U;
	sram[w + 4] = 2000U; sram[w + 5] = 0U;
	uint64_t aosd_ticks = 19200ULL * 1234ULL; /* 1234 ms */
	sram[w + 6] = (uint32_t)(aosd_ticks & 0xFFFFFFFFULL);
	sram[w + 7] = (uint32_t)(aosd_ticks >> 32);

	/* Record 1 at offset 0x78 (word 30): CXSD in LE order */
	w = 0x78U / 4U;
	sram[w + 0] = X1E_STAT_CXSD_LE;
	sram[w + 1] = 99U;
	uint64_t cxsd_ticks = 19200ULL * 5678ULL;
	sram[w + 6] = (uint32_t)(cxsd_ticks & 0xFFFFFFFFULL);
	sram[w + 7] = (uint32_t)(cxsd_ticks >> 32);

	/* Record 2 at offset 0xA8 (word 42): DDR in BE order */
	w = 0xA8U / 4U;
	sram[w + 0] = X1E_STAT_DDR_BE;
	sram[w + 1] = 7U;
	uint64_t ddr_ticks = 19200ULL * 890ULL;
	sram[w + 6] = (uint32_t)(ddr_ticks & 0xFFFFFFFFULL);
	sram[w + 7] = (uint32_t)(ddr_ticks >> 32);

	x1e_rpmh_sleep_stats_t out{};
	x1e_rpmh_parse_sram_words(sram, X1E_RPMH_STATS_WORDS, &out);

	assert(out.hdr[0] == 0x12345678U && out.hdr[1] == 0x48U);
	assert(out.aosd.found && out.aosd.offset == 0x48U && out.aosd.count == 42U && out.aosd.accumulated_ms == 1234ULL);
	assert(out.cxsd.found && out.cxsd.offset == 0x78U && out.cxsd.count == 99U && out.cxsd.accumulated_ms == 5678ULL);
	assert(out.ddr.found && out.ddr.offset == 0xA8U && out.ddr.count == 7U && out.ddr.accumulated_ms == 890ULL);

	/* Real Yoga Slim 7x X1E80100 lowercase LE layout (0x048 aosd, 0x068 cxsd, 0x088 ddr ) */
	memset(sram, 0, sizeof(sram));
	sram[0x48U / 4U] = X1E_STAT_AOSD_LC_LE;
	sram[0x48U / 4U + 1] = 3U;
	sram[0x68U / 4U] = X1E_STAT_CXSD_LC_LE;
	sram[0x68U / 4U + 1] = 11U;
	sram[0x88U / 4U] = X1E_STAT_DDR_LC_LE;
	sram[0x88U / 4U + 1] = 5U;
	x1e_rpmh_parse_sram_words(sram, X1E_RPMH_STATS_WORDS, &out);
	assert(out.aosd.found && out.aosd.offset == 0x48U && out.aosd.count == 3U);
	assert(out.cxsd.found && out.cxsd.offset == 0x68U && out.cxsd.count == 11U);
	assert(out.ddr.found && out.ddr.offset == 0x88U && out.ddr.count == 5U);

	/* Empty / truncated buffer safety */
	uint32_t tiny[4] = { 1, 2, 3, 4 };
	x1e_rpmh_parse_sram_words(tiny, 4U, &out);
	assert(!out.aosd.found && !out.cxsd.found && !out.ddr.found);
}

static void
test_smem_subsys_stats_parser(void)
{
	const uint32_t sz = 0x10000U;
	std::vector<uint8_t> smem(sz, 0);

	uint32_t toc = sz - 0x1000U;
	put_u32(smem, toc + 0U, X1E_SMEM_TOC_MAGIC);
	put_u32(smem, toc + 4U, 1U);
	put_u32(smem, toc + 8U, 2U); /* 2 partitions: (0,2) ADSP and (global,global) */

	/* Entry 0: APPS <-> ADSP partition at 0x1000, size 0x2000 */
	uint32_t e0 = toc + 32U;
	put_u32(smem, e0 + 0U, 0x1000U);
	put_u32(smem, e0 + 4U, 0x2000U);
	put_u32(smem, e0 + 12U, (uint32_t)X1E_SMEM_HOST_APPS | ((uint32_t)X1E_SMEM_HOST_ADSP << 16));

	/* Entry 1: Global partition at 0x4000, size 0x2000 */
	uint32_t e1 = toc + 32U + 48U;
	put_u32(smem, e1 + 0U, 0x4000U);
	put_u32(smem, e1 + 4U, 0x2000U);
	put_u32(smem, e1 + 12U, (uint32_t)X1E_SMEM_HOST_GLOBAL | ((uint32_t)X1E_SMEM_HOST_GLOBAL << 16));

	/* Populate partition 0 (uncached item 606 = ADSP stats) */
	uint32_t p0 = 0x1000U;
	put_u32(smem, p0 + 0U, X1E_SMEM_PRT_MAGIC);
	put_u32(smem, p0 + 12U, 32U + 16U + 32U); /* free_uncached */
	put_u32(smem, p0 + 16U, 0x2000U);         /* free_cached */
	put_u32(smem, p0 + 32U + 0U, (uint32_t)X1E_SMEM_ITEM_CANARY | (606U << 16));
	put_u32(smem, p0 + 32U + 4U, 32U);
	put_u32(smem, p0 + 32U + 16U + 0U, 1U);      /* version */
	put_u32(smem, p0 + 32U + 16U + 4U, 7631U);   /* count */
	put_u64(smem, p0 + 32U + 16U + 24U, 19200ULL * 59240ULL); /* 59240 ms */

	/* Populate partition 1 (cached item 607 = CDSP stats at top of partition) */
	uint32_t p1 = 0x4000U;
	put_u32(smem, p1 + 0U, X1E_SMEM_PRT_MAGIC);
	put_u32(smem, p1 + 12U, 32U);             /* free_uncached */
	uint32_t c_hdr = 0x2000U - 16U;
	uint32_t c_pay = c_hdr - 32U;
	put_u32(smem, p1 + 16U, c_pay);           /* free_cached */
	put_u32(smem, p1 + c_hdr + 0U, (uint32_t)X1E_SMEM_ITEM_CANARY | (607U << 16));
	put_u32(smem, p1 + c_hdr + 4U, 32U);
	put_u32(smem, p1 + c_pay + 0U, 1U);
	put_u32(smem, p1 + c_pay + 4U, 16U);
	put_u64(smem, p1 + c_pay + 24U, 19200ULL * 42360ULL); /* 42360 ms */

	x1e_subsys_sleep_stats_t sub{};
	x1e_smem_parse_subsys_stats(vec_rd32, &smem, sz, &sub);

	assert(sub.adsp.found && sub.adsp.count == 7631U && sub.adsp.accumulated_ms == 59240ULL);
	assert(sub.cdsp.found && sub.cdsp.count == 16U && sub.cdsp.accumulated_ms == 42360ULL);
	assert(!sub.apss.found && !sub.wpss.found && !sub.modem.found);

	/* Corrupt TOC magic safety */
	put_u32(smem, toc, 0xDEADBEEFU);
	x1e_smem_parse_subsys_stats(vec_rd32, &smem, sz, &sub);
	assert(!sub.adsp.found && !sub.cdsp.found);
}

int
main(void)
{
	test_rpmh_sram_be_and_le_tags();
	test_smem_subsys_stats_parser();
	printf("test_rpmh_stats_parser: all assertions passed\n");
	return 0;
}
