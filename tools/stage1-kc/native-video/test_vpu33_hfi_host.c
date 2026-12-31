/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * test_vpu33_hfi_host.c — Host ASan/UBSan unit tests for X1EVpu33Hfi.
 */
#include "X1EVpu33Hfi.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void)
{
    uint8_t *qmem = (uint8_t *)calloc(1, X1E_HFI_TOTAL_QUEUE_BYTES);
    uint32_t *sfr = (uint32_t *)calloc(1, X1E_HFI_SFR_BYTES);
    assert(qmem && sfr);

    X1EHfiQueueCtx ctx = {
        .base_va   = qmem,
        .base_iova = X1E_VPU33_NONPIXEL_START,
        .sfr_va    = sfr,
        .sfr_iova  = X1E_VPU33_NONPIXEL_START + X1E_HFI_TOTAL_QUEUE_BYTES,
    };
    x1e_hfi_queues_init(&ctx);

    const X1EHfiQueueTable *tbl = (const X1EHfiQueueTable *)qmem;
    assert(tbl->size == sizeof(X1EHfiQueueTable));
    assert(tbl->num_q == 3u && tbl->num_active_q == 3u);
    assert(tbl->q_hdr[X1E_HFI_Q_CMD].status == 1u);
    assert(tbl->q_hdr[X1E_HFI_Q_CMD].q_size == X1E_HFI_QUEUE_BYTES_EACH / 4u);
    assert(tbl->q_hdr[X1E_HFI_Q_CMD].rx_req == 1u);
    assert(tbl->q_hdr[X1E_HFI_Q_DBG].rx_req == 0u);
    assert(sfr[0] == X1E_HFI_SFR_BYTES);

    /* Build SYS_INIT & verify wire layout */
    uint8_t pkt[4096];
    uint32_t hid = 1u, pid = 1u;
    uint32_t n = x1e_hfi_build_sys_init(pkt, sizeof(pkt), &hid, &pid);
    assert(n > sizeof(X1EHfiMsgHeader) && (n & 3u) == 0u);
    const X1EHfiMsgHeader *hdr = (const X1EHfiMsgHeader *)pkt;
    assert(hdr->size == n && hdr->session_id == 0u && hdr->num_packets == 8u);

    /* Push command & pop it back from CMD ring to test wrap-around */
    for (int i = 0; i < 4000; ++i) {
        assert(x1e_hfi_queue_push_cmd(&ctx, pkt, n) == 0);
        uint8_t out[4096];
        int r = x1e_hfi_queue_pop(&ctx, X1E_HFI_Q_CMD, out, sizeof(out));
        assert(r == (int)n);
        assert(memcmp(pkt, out, n) == 0);
    }

    /* Synthesize firmware response: HFI_CMD_BUFFER + HFI_PROP_PICTURE_TYPE */
    X1EHfiBuilder b;
    x1e_hfi_msg_begin(&b, pkt, sizeof(pkt), 0x11223344u, 77u);
    X1EHfiBuffer rbuf;
    memset(&rbuf, 0, sizeof(rbuf));
    rbuf.type = X1E_HFI_BUF_BITSTREAM;
    rbuf.index = 2u;
    rbuf.base_address = 0x03000000ULL;
    rbuf.buffer_size = 1048576u;
    rbuf.data_size = 16384u;
    rbuf.timestamp = 123456789ULL;
    x1e_hfi_msg_add(&b, X1E_HFI_CMD_BUFFER, X1E_HFI_FW_FLAG_SUCCESS,
                    X1E_HFI_PAYLOAD_STRUCTURE, X1E_HFI_PORT_BITSTREAM, 99u,
                    &rbuf, sizeof(rbuf));
    uint32_t pic_type = X1E_HFI_PIC_IDR;
    x1e_hfi_msg_add(&b, X1E_HFI_PROP_PICTURE_TYPE, 0u,
                    X1E_HFI_PAYLOAD_U32, X1E_HFI_PORT_BITSTREAM, 0u,
                    &pic_type, 4u);
    uint32_t rn = x1e_hfi_msg_finish(&b);
    assert(rn > 0u);

    X1EHfiParsedMsg pm;
    assert(x1e_hfi_parse_msg(pkt, rn, &pm));
    assert(pm.session_id == 0x11223344u);
    assert(pm.has_buf_done);
    assert(pm.buf.type == X1E_HFI_BUF_BITSTREAM);
    assert(pm.buf.data_size == 16384u);
    assert(pm.buf.timestamp == 123456789ULL);
    assert(pm.picture_type == X1E_HFI_PIC_IDR);
    rbuf.type = X1E_HFI_BUF_RAW;
    rbuf.base_address = X1E_VPU33_PIXEL_IOVA_BASE;
    x1e_hfi_msg_add(&b, X1E_HFI_CMD_BUFFER, X1E_HFI_FW_FLAG_SUCCESS,
                    X1E_HFI_PAYLOAD_STRUCTURE, X1E_HFI_PORT_RAW, 100u, &rbuf, sizeof(rbuf));
    rn = x1e_hfi_msg_finish(&b);
    assert(x1e_hfi_parse_msg(pkt, rn, &pm));
    assert(pm.has_raw_done && pm.has_buf_done && pm.raw.base_address == rbuf.base_address);
    assert(pm.buf.base_address == 0x03000000ULL);
    x1e_hfi_msg_begin(&b, pkt, sizeof(pkt), 7u, 8u);
    for (uint32_t port = 1; port <= 2; ++port)
        x1e_hfi_msg_add(&b, X1E_HFI_CMD_START, X1E_HFI_FW_FLAG_SUCCESS,
                        X1E_HFI_PAYLOAD_NONE, port, port, NULL, 0);
    assert(x1e_hfi_parse_msg(pkt, x1e_hfi_msg_finish(&b), &pm));
    assert(pm.started_ports == (X1E_HFI_PORT_RAW | X1E_HFI_PORT_BITSTREAM));
    x1e_hfi_msg_begin(&b, pkt, sizeof(pkt), 7u, 9u);
    x1e_hfi_msg_add(&b, X1E_HFI_CMD_START, X1E_HFI_FW_FLAG_SESSION_ERR,
                    X1E_HFI_PAYLOAD_NONE, X1E_HFI_PORT_RAW, 4u, NULL, 0);
    x1e_hfi_msg_add(&b, X1E_HFI_CMD_CLOSE, 0u, X1E_HFI_PAYLOAD_NONE, 0u, 5u, NULL, 0);
    assert(x1e_hfi_parse_msg(pkt, x1e_hfi_msg_finish(&b), &pm));
    assert(pm.has_session_err && !pm.started_ports && !pm.has_close_done);

    /* Verify encoder buffer sizes for 3840x544 HEVC */
    X1EHfiEncBufSizes sz;
    x1e_hfi_calc_enc_buf_sizes(3840u, 544u, true, 4u, &sz);
    assert(sz.stride_y == 3840u);
    assert(sz.scanline_y == 544u);
    assert(sz.raw_bytes == 3133440u);
    assert((sz.bin_bytes & 4095u) == 0u);
    assert((sz.dpb_bytes & 4095u) == 0u);
    printf("PASS: test_vpu33_hfi_host (qBytes=%u ucRegion=%u raw=%u bs=%u bin=%u comv=%u nonComv=%u line=%u dpb=%ux%u)\n",
           X1E_HFI_TOTAL_QUEUE_BYTES, X1E_HFI_UC_REGION_BYTES,
           sz.raw_bytes, sz.bitstream_bytes, sz.bin_bytes, sz.comv_bytes,
           sz.non_comv_bytes, sz.line_bytes, sz.dpb_count, sz.dpb_bytes);

    /* 解码缓冲尺寸：RAW 与本机 Linux qcom-iris 硬解 sizeimage【实测】一致 */
    X1EHfiDecBufSizes d;
    assert(x1e_hfi_calc_dec_buf_sizes(X1E_HFI_CODEC_DEC_HEVC, 1280u, 720u, 8u, 6u, &d));
    assert(d.raw_bytes == 1413120u && d.stride == 1280u && d.uv_offset == 1280u * 736u);
    assert(x1e_hfi_calc_dec_buf_sizes(X1E_HFI_CODEC_DEC_AVC, 1920u, 1080u, 8u, 16u, &d));
    assert(d.raw_bytes == 3133440u && d.scanline_y == 1088u && d.scanline_uv == 544u);
    /* AVC 320x240 COMV = 43008*N + 512（规格书 §2.5 校验点） */
    assert(x1e_hfi_calc_dec_buf_sizes(X1E_HFI_CODEC_DEC_AVC, 320u, 240u, 8u, 5u, &d));
    assert(d.comv_bytes == 43008u * 5u + 512u);
    /* 4K 8-bit NV12 & 4K Main10 P010：RAW 精确匹配本机 Linux qcom-iris 实测值 */
    assert(x1e_hfi_calc_dec_buf_sizes(X1E_HFI_CODEC_DEC_HEVC, 3840u, 2160u, 8u, 8u, &d));
    assert(d.raw_bytes == 12533760u && d.stride == 3840u && d.scanline_y == 2176u && d.scanline_uv == 1088u);
    assert(x1e_hfi_calc_dec_buf_sizes(X1E_HFI_CODEC_DEC_AVC, 3840u, 2160u, 8u, 16u, &d));
    assert(d.raw_bytes == 12533760u);
    assert(x1e_hfi_calc_dec_buf_sizes(X1E_HFI_CODEC_DEC_HEVC, 3840u, 2160u, 10u, 8u, &d));
    assert((d.raw_bytes & 4095u) == 0u && (d.dpb_bytes & 4095u) == 0u &&
           d.stride == 7680u && d.raw_bytes == 25067520u);
    assert(d.total_bytes > 400ull * 1048576ull && d.total_bytes < 520ull * 1048576ull);
    /* 拒绝非法输入 */
    assert(!x1e_hfi_calc_dec_buf_sizes(X1E_HFI_CODEC_DEC_AVC, 1920u, 1080u, 10u, 4u, &d));
    assert(!x1e_hfi_calc_dec_buf_sizes(X1E_HFI_CODEC_ENC_HEVC, 1920u, 1080u, 8u, 4u, &d));
    assert(!x1e_hfi_calc_dec_buf_sizes(X1E_HFI_CODEC_DEC_HEVC, 8u, 1080u, 8u, 4u, &d));
    X1EHfiDecBufSizes d1080;
    assert(x1e_hfi_calc_dec_buf_sizes(X1E_HFI_CODEC_DEC_HEVC, 1920u, 1088u, 8u, 8u, &d1080));
    printf("PASS: dec sizes hevc1080p N=8 raw=%u dpb=%u bin=%u comv=%u nonComv=%u line=%u total=%.1fMiB\n",
           d1080.raw_bytes, d1080.dpb_bytes, d1080.bin_bytes, d1080.comv_bytes, d1080.non_comv_bytes,
           d1080.line_bytes, (double)d1080.total_bytes / 1048576.0);

    /* Verify encoder buffer sizes for 3840x2160 H.264 / HEVC fit within 5.39b 96 MiB / 68 MiB slot spans */
    for (int hevc = 0; hevc <= 1; ++hevc) {
        X1EHfiEncBufSizes enc4k;
        x1e_hfi_calc_enc_buf_sizes(3840u, 2160u, hevc != 0, X1E_VPU33_NUM_VPP_PIPE, &enc4k);
        uint64_t np4k = (uint64_t)enc4k.arp_bytes + enc4k.vpss_bytes + enc4k.bin_bytes +
                        enc4k.comv_bytes + enc4k.non_comv_bytes + enc4k.line_bytes +
                        4ull * enc4k.bitstream_bytes;
        uint64_t px4k = (uint64_t)enc4k.dpb_bytes + enc4k.raw_bytes;
        assert(np4k <= 96ull * 1048576ull);
        assert(px4k <= 68ull * 1048576ull);
    }

    /* 4K VP9 (8/10-bit) and 4K AV1 (8/10-bit) decoder buffer sizing assertions */
    {
        X1EHfiDecBufSizes dvp9_8, dvp9_10, dav1;
        assert(x1e_hfi_calc_dec_buf_sizes(X1E_HFI_CODEC_DEC_VP9, 3840u, 2176u, 8u, 9u, &dvp9_8));
        assert(dvp9_8.comv_bytes == 0u && dvp9_8.non_comv_bytes == 0u && dvp9_8.partial_bytes == 0u);
        assert(dvp9_8.persist_bytes == 9268992u && dvp9_8.bitstream_bytes == 14155776u);
        assert(dvp9_8.total_bytes < 864ull * 1048576ull);

        assert(x1e_hfi_calc_dec_buf_sizes(X1E_HFI_CODEC_DEC_VP9, 3840u, 2176u, 10u, 9u, &dvp9_10));
        assert(dvp9_10.raw_bytes == 25067520u);
        assert(dvp9_10.total_bytes < 864ull * 1048576ull);

        assert(x1e_hfi_calc_dec_buf_sizes(X1E_HFI_CODEC_DEC_AV1, 3840u, 2176u, 8u, 11u, &dav1));
        assert(dav1.raw_bytes == 12533760u);
        assert(dav1.non_comv_bytes == 0u && dav1.partial_bytes > 0u && dav1.comv_bytes > 0u);
        assert(dav1.persist_bytes == 1865728u && dav1.bitstream_bytes == 7077888u);
        assert(dav1.total_bytes < 864ull * 1048576ull);

        X1EHfiDecBufSizes ten;
        assert(x1e_hfi_calc_dec_buf_sizes(X1E_HFI_CODEC_DEC_AV1, 3840u, 2176u, 10u, 11u, &ten));
        assert(ten.stride == 7680u && ten.raw_bytes == 25067520u);
        assert(ten.dpb_bytes > dav1.dpb_bytes && ten.dpb_bytes == dvp9_10.dpb_bytes);
        assert(ten.total_bytes < 864ull * 1048576ull);
        assert(!x1e_hfi_calc_dec_buf_sizes(X1E_HFI_CODEC_DEC_AV1, 3840u, 2176u, 12u, 11u, &ten));

        assert(X1E_HFI_BUF_FW_FLAG_PSC_LAST == 0x20000000u);
        assert(X1E_HFI_PROP_AV1_FILM_GRAIN_PRESENT == 0x03000180u);
        assert(X1E_HFI_PROP_AV1_SUPER_BLOCK_ENABLED == 0x03000181u);
    }

    free(qmem);
    free(sfr);
    return 0;
}
