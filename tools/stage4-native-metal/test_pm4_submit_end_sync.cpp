// SPDX-License-Identifier: MIT
// Host ASan/UBSan unit tests for pm4-a740 dirty-domain tracking and submit-end CCU sync
// (regression suite for 08_blit_copy_readback all-zero readback on Adreno X1-85 / A740).
#include "native_metal/command_batch.h"
#include "pm4_a740/descriptors_a740.h"
#include "pm4_a740/ib_writer.hpp"
#include "pm4_a740/pm4_a740_cabi.h"
#include "pm4_a740/ubwc_a740.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

namespace {

struct Pkt7Event {
    uint32_t opcode;
    uint32_t event_id; // valid when opcode == CP_EVENT_WRITE7
    uint32_t word_pos;
};

std::vector<Pkt7Event> scan_segment_pkt7(const std::vector<uint32_t> &words,
                                         const NmIbSegmentDesc &seg) {
    std::vector<Pkt7Event> out;
    uint32_t p = seg.word_offset;
    const uint32_t end = seg.word_offset + seg.word_count;
    while (p < end) {
        const uint32_t hdr = words[p];
        const uint32_t ptype = hdr >> 28u;
        if (ptype == 7u) {
            const uint32_t op = (hdr >> 16u) & 0x7Fu;
            const uint32_t cnt = hdr & 0x7FFFu;
            uint32_t ev = 0u;
            if (op == CP_EVENT_WRITE7 && cnt >= 1u && p + 1u < end) {
                ev = words[p + 1u] & 0xFFu;
            }
            out.push_back(Pkt7Event{op, ev, p});
            p += 1u + cnt;
        } else if (ptype == 4u) {
            const uint32_t cnt = hdr & 0x7Fu;
            p += 1u + cnt;
        } else {
            assert(false && "unexpected PM4 packet type in IB1 segment");
            break;
        }
    }
    assert(p == end);
    return out;
}

std::vector<std::pair<uint32_t, uint32_t>> scan_segment_reg_writes(const std::vector<uint32_t> &words,
                                                                   const NmIbSegmentDesc &seg) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    uint32_t p = seg.word_offset;
    const uint32_t end = seg.word_offset + seg.word_count;
    while (p < end) {
        const uint32_t hdr = words[p];
        const uint32_t ptype = hdr >> 28u;
        if (ptype == 7u) {
            const uint32_t op = (hdr >> 16u) & 0x7Fu;
            const uint32_t cnt = hdr & 0x7FFFu;
            if (op == CP_CONTEXT_REG_BUNCH && (cnt % 2u) == 0u) {
                for (uint32_t i = 0; i < cnt; i += 2u) {
                    out.emplace_back(words[p + 1u + i], words[p + 2u + i]);
                }
            }
            p += 1u + cnt;
        } else if (ptype == 4u) {
            const uint32_t reg = (hdr >> 8u) & 0x3FFFFu;
            const uint32_t cnt = hdr & 0x7Fu;
            for (uint32_t i = 0; i < cnt; ++i) {
                out.emplace_back(reg + i, words[p + 1u + i]);
            }
            p += 1u + cnt;
        } else {
            assert(false && "unexpected PM4 packet type in IB1 segment");
            break;
        }
    }
    assert(p == end);
    return out;
}

std::vector<uint8_t> build_batch_bytes(const std::vector<NmResourceDescriptor> &resources,
                                       const std::vector<NmCommandRecord> &commands,
                                       const std::vector<NmRelocEntry> &relocs,
                                       const std::vector<uint8_t> &payload) {
    NmCommandBatchHeader hdr{};
    hdr.magic = NM_COMMAND_BATCH_MAGIC;
    hdr.abi_major = NM_COMMAND_BATCH_ABI_MAJOR;
    hdr.abi_minor = NM_COMMAND_BATCH_ABI_MINOR;
    hdr.header_bytes = sizeof(NmCommandBatchHeader);
    hdr.feature_bits = 1u;
    hdr.backend_kind = NM_BACKEND_XNU_ADRENO;
    hdr.flags = NM_BATCH_FLAG_RELEASE_NO_SAMPLING;
    hdr.address_space_generation = 1ULL;
    hdr.batch_id = 1ULL;
    hdr.command_count = static_cast<uint32_t>(commands.size());
    hdr.resource_count = static_cast<uint32_t>(resources.size());
    hdr.reloc_count = static_cast<uint32_t>(relocs.size());
    hdr.fence_count = 0u;

    uint32_t off = sizeof(NmCommandBatchHeader);
    hdr.commands_offset = off;
    hdr.commands_bytes = hdr.command_count * static_cast<uint32_t>(sizeof(NmCommandRecord));
    off += hdr.commands_bytes;

    hdr.resources_offset = off;
    hdr.resources_bytes = hdr.resource_count * static_cast<uint32_t>(sizeof(NmResourceDescriptor));
    off += hdr.resources_bytes;

    hdr.relocs_offset = off;
    hdr.relocs_bytes = hdr.reloc_count * static_cast<uint32_t>(sizeof(NmRelocEntry));
    off += hdr.relocs_bytes;

    hdr.fences_offset = off;
    hdr.fences_bytes = 0u;

    hdr.payload_offset = off;
    hdr.payload_bytes = static_cast<uint32_t>(payload.size());
    off += hdr.payload_bytes;
    hdr.total_bytes = off;

    std::vector<uint8_t> buf(off, 0u);
    std::memcpy(buf.data(), &hdr, sizeof(hdr));
    if (hdr.commands_bytes > 0) std::memcpy(buf.data() + hdr.commands_offset, commands.data(), hdr.commands_bytes);
    if (hdr.resources_bytes > 0) std::memcpy(buf.data() + hdr.resources_offset, resources.data(), hdr.resources_bytes);
    if (hdr.relocs_bytes > 0) std::memcpy(buf.data() + hdr.relocs_offset, relocs.data(), hdr.relocs_bytes);
    if (hdr.payload_bytes > 0) std::memcpy(buf.data() + hdr.payload_offset, payload.data(), hdr.payload_bytes);
    return buf;
}

NmResourceDescriptor make_tex_res(uint64_t id, uint64_t va, uint32_t w, uint32_t h, uint32_t stride) {
    NmResourceDescriptor r{};
    r.token.id = id;
    r.token.generation = 1u;
    r.token.kind = NM_RES_TEXTURE_2D;
    r.gpu_addr.va = va;
    r.gpu_addr.address_space_generation = 1ULL;
    r.gpu_addr.size_bytes = static_cast<uint64_t>(stride) * static_cast<uint64_t>(h);
    r.gpu_addr.align_bytes = 4096u;
    r.visibility.coherency_mode = NM_COHERENCY_OWNED_COHERENT;
    r.visibility.cpu_access_mask = 3u;
    r.visibility.gpu_access_mask = 3u;
    r.width = w;
    r.height = h;
    r.stride_bytes = stride;
    r.pixel_format = NM_FMT_BGRA8_UNORM;
    r.layout = NM_LAYOUT_LINEAR;
    return r;
}

NmResourceDescriptor make_buf_res(uint64_t id, uint64_t va, uint64_t sz) {
    NmResourceDescriptor r{};
    r.token.id = id;
    r.token.generation = 1u;
    r.token.kind = NM_RES_BUFFER;
    r.gpu_addr.va = va;
    r.gpu_addr.address_space_generation = 1ULL;
    r.gpu_addr.size_bytes = sz;
    r.gpu_addr.align_bytes = 4096u;
    r.visibility.coherency_mode = NM_COHERENCY_OWNED_COHERENT;
    r.visibility.cpu_access_mask = 3u;
    r.visibility.gpu_access_mask = 3u;
    return r;
}

nm::pm4::SegmentedBatch emit_a740_batch(const std::vector<uint8_t> &bytes, uint32_t max_dw = 16384u) {
    NmPm4EmitConfig cfg{};
    cfg.chip_id = 0x43050c01u; // Snapdragon X Elite Adreno X1-85 (a7xx_gen2, !is_a750())
    cfg.max_dwords_per_ib = max_dw;
    NmPm4SegmentedResult res{};
    NmEmitStatus st = nm_pm4_a740_emit_batch_inprocess(bytes.data(), bytes.size(), 1ULL, &cfg, &res);
    if (st != NM_EMIT_OK) {
        std::fprintf(stderr, "emit_a740_batch failed: st=%d\n", static_cast<int>(st));
    }
    assert(st == NM_EMIT_OK);
    assert(res.segment_count > 0u);
    nm::pm4::SegmentedBatch out{};
    out.words.assign(res.words, res.words + res.word_count);
    out.segments.assign(res.segments, res.segments + res.segment_count);
    nm_pm4_a740_result_free(&res);
    return out;
}

void assert_ccu_color_and_resolve_cleaned_after_last_blit(const nm::pm4::SegmentedBatch &batch,
                                                          const char *case_name) {
    const auto &seg = batch.segments.back();
    const auto pkts = scan_segment_pkt7(batch.words, seg);
    int last_blit = -1;
    for (size_t i = 0; i < pkts.size(); ++i) {
        if (pkts[i].opcode == CP_BLIT) last_blit = static_cast<int>(i);
    }
    assert(last_blit >= 0);

    int ccu_color = -1;
    int ccu_resolve = -1;
    int wmw = -1;
    int wfi = -1;
    for (size_t i = static_cast<size_t>(last_blit) + 1u; i < pkts.size(); ++i) {
        if (pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CCU_CLEAN_COLOR && ccu_color < 0) {
            ccu_color = static_cast<int>(i);
        } else if (pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CCU_RESOLVE_CLEAN && ccu_resolve < 0) {
            ccu_resolve = static_cast<int>(i);
        } else if (pkts[i].opcode == CP_WAIT_MEM_WRITES && wmw < 0) {
            wmw = static_cast<int>(i);
        } else if (pkts[i].opcode == CP_WAIT_FOR_IDLE && wfi < 0) {
            wfi = static_cast<int>(i);
        }
    }
    if (!(ccu_color > last_blit && ccu_resolve > last_blit && wmw > ccu_color && wmw > ccu_resolve && wfi > wmw)) {
        std::fprintf(stderr,
                     "FAIL [%s]: last_blit=%d ccu_color=%d ccu_resolve=%d wmw=%d wfi=%d\n",
                     case_name, last_blit, ccu_color, ccu_resolve, wmw, wfi);
        assert(false);
    }
    std::printf("  [PASS] %s (blit=%d -> CCU_CLEAN_COLOR=%d, CCU_RESOLVE_CLEAN=%d, WMW=%d, WFI=%d)\n",
                case_name, last_blit, ccu_color, ccu_resolve, wmw, wfi);
}

// Test 1: Exact 08_blit_copy_readback pattern (single BLIT_COPY_TEXTURE in CB).
void test_single_blit_copy_texture() {
    const std::vector<NmResourceDescriptor> res = {
        make_tex_res(1, 0x10000000ULL, 128, 128, 512),
        make_tex_res(2, 0x10020000ULL, 128, 128, 512),
    };
    NmCommandRecord c{};
    c.opcode = NM_CMD_BLIT_COPY_TEXTURE;
    c.inline_args[0] = res[0].gpu_addr.va;
    c.inline_args[1] = res[1].gpu_addr.va;
    c.inline_args[2] = 128ULL | (128ULL << 32);
    c.inline_args[3] = 512ULL | (512ULL << 32);
    c.inline_args[4] = static_cast<uint64_t>(NM_FMT_BGRA8_UNORM) |
                       (static_cast<uint64_t>(NM_FMT_BGRA8_UNORM) << 16) |
                       (static_cast<uint64_t>(NM_LAYOUT_LINEAR) << 32) |
                       (static_cast<uint64_t>(NM_LAYOUT_LINEAR) << 48);
    const std::vector<NmRelocEntry> relocs = {
        {0, 0, 0, res[0].gpu_addr.va, 1u, 0},
        {0, 1, 0, res[1].gpu_addr.va, 2u, 0},
    };
    const auto bytes = build_batch_bytes(res, {c}, relocs, {});
    const auto batch = emit_a740_batch(bytes);
    assert_ccu_color_and_resolve_cleaned_after_last_blit(batch, "01_single_blit_copy_texture");
}

// Test 2: Two back-to-back BLIT_COPY_TEXTURE commands in same CB (consecutive A2D blits).
void test_two_blit_copy_textures() {
    const std::vector<NmResourceDescriptor> res = {
        make_tex_res(1, 0x10000000ULL, 32, 32, 128),
        make_tex_res(2, 0x10010000ULL, 32, 32, 128),
        make_tex_res(3, 0x10020000ULL, 128, 128, 512),
        make_tex_res(4, 0x10040000ULL, 128, 128, 512),
    };
    NmCommandRecord c0{};
    c0.opcode = NM_CMD_BLIT_COPY_TEXTURE;
    c0.inline_args[0] = res[0].gpu_addr.va;
    c0.inline_args[1] = res[1].gpu_addr.va;
    c0.inline_args[2] = 32ULL | (32ULL << 32);
    c0.inline_args[3] = 128ULL | (128ULL << 32);
    c0.inline_args[4] = static_cast<uint64_t>(NM_FMT_BGRA8_UNORM) |
                        (static_cast<uint64_t>(NM_FMT_BGRA8_UNORM) << 16);
    NmCommandRecord c1{};
    c1.opcode = NM_CMD_BLIT_COPY_TEXTURE;
    c1.inline_args[0] = res[2].gpu_addr.va;
    c1.inline_args[1] = res[3].gpu_addr.va;
    c1.inline_args[2] = 128ULL | (128ULL << 32);
    c1.inline_args[3] = 512ULL | (512ULL << 32);
    c1.inline_args[4] = c0.inline_args[4];
    const auto bytes = build_batch_bytes(res, {c0, c1}, {}, {});
    const auto batch = emit_a740_batch(bytes);
    assert_ccu_color_and_resolve_cleaned_after_last_blit(batch, "02_two_blit_copy_textures");
}

// Test 3: Single 64B-aligned B2T and T2B A2D blits (64B-aligned A2D blits).
void test_single_b2t_and_t2b_a2d() {
    for (uint16_t op : {static_cast<uint16_t>(NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE),
                        static_cast<uint16_t>(NM_CMD_BLIT_COPY_TEXTURE_TO_BUFFER)}) {
        const std::vector<NmResourceDescriptor> res = {
            make_buf_res(1, 0x10000000ULL, 65536ULL),
            make_tex_res(2, 0x10020000ULL, 128, 128, 512),
        };
        NmBufferTextureCopyPayload cp{};
        cp.buf_va = res[0].gpu_addr.va;
        cp.tex_va = res[1].gpu_addr.va;
        cp.tex_size_bytes = res[1].gpu_addr.size_bytes;
        cp.buf_bytes_per_row = 512u;
        cp.tex_bytes_per_row = 512u;
        cp.tex_width = 128u;
        cp.tex_height = 128u;
        cp.copy_width = 128u;
        cp.copy_height = 128u;
        cp.pixel_format = NM_FMT_BGRA8_UNORM;
        cp.tex_layout = NM_LAYOUT_LINEAR;

        std::vector<uint8_t> pay(sizeof(cp));
        std::memcpy(pay.data(), &cp, sizeof(cp));
        NmCommandRecord c{};
        c.opcode = op;
        c.payload_offset = 0u;
        c.payload_bytes = static_cast<uint32_t>(pay.size());
        const auto bytes = build_batch_bytes(res, {c}, {}, pay);
        const auto batch = emit_a740_batch(bytes);
        assert_ccu_color_and_resolve_cleaned_after_last_blit(
            batch, op == NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE ? "03a_single_b2t_a2d" : "03b_single_t2b_a2d");
    }
}

// Test 4: Single BLIT_CLEAR_TEXTURE.
void test_single_blit_clear_texture() {
    const std::vector<NmResourceDescriptor> res = {
        make_tex_res(1, 0x10000000ULL, 64, 64, 256),
    };
    NmCommandRecord c{};
    c.opcode = NM_CMD_BLIT_CLEAR_TEXTURE;
    c.inline_args[0] = res[0].gpu_addr.va;
    c.inline_args[1] = 64ULL | (64ULL << 32);
    c.inline_args[2] = 256ULL | (static_cast<uint64_t>(NM_FMT_BGRA8_UNORM) << 32) |
                       (static_cast<uint64_t>(NM_LAYOUT_LINEAR) << 48);
    c.inline_args[3] = 0x3F800000ULL;
    const auto bytes = build_batch_bytes(res, {c}, {}, {});
    const auto batch = emit_a740_batch(bytes);
    assert_ccu_color_and_resolve_cleaned_after_last_blit(batch, "04_single_blit_clear_texture");
}

// Test 5: Small CP_MEM_TO_MEM buffer copy (< 64B) must drain via CP_WAIT_MEM_WRITES + WFI
// WITHOUT emitting spurious CCU_CLEAN_COLOR.
void test_cp_mem_to_mem_submit_end_sync() {
    const std::vector<NmResourceDescriptor> res = {
        make_buf_res(1, 0x10000000ULL, 64ULL),
        make_buf_res(2, 0x10001000ULL, 64ULL),
    };
    NmCommandRecord c{};
    c.opcode = NM_CMD_BLIT_COPY_BUFFER;
    c.inline_args[0] = res[0].gpu_addr.va;
    c.inline_args[1] = res[1].gpu_addr.va;
    c.inline_args[2] = 16ULL; // < 64B -> CP_MEM_TO_MEM path
    const auto bytes = build_batch_bytes(res, {c}, {}, {});
    const auto batch = emit_a740_batch(bytes);
    const auto pkts = scan_segment_pkt7(batch.words, batch.segments.back());

    int last_m2m = -1;
    for (size_t i = 0; i < pkts.size(); ++i) {
        if (pkts[i].opcode == CP_MEM_TO_MEM) last_m2m = static_cast<int>(i);
    }
    assert(last_m2m >= 0);

    bool saw_wmw = false, saw_wfi = false, saw_ccu_clean = false;
    for (size_t i = static_cast<size_t>(last_m2m) + 1u; i < pkts.size(); ++i) {
        if (pkts[i].opcode == CP_WAIT_MEM_WRITES) saw_wmw = true;
        if (pkts[i].opcode == CP_WAIT_FOR_IDLE && saw_wmw) saw_wfi = true;
        if (pkts[i].opcode == CP_EVENT_WRITE7 &&
            (pkts[i].event_id == CCU_CLEAN_COLOR || pkts[i].event_id == CCU_RESOLVE_CLEAN)) {
            saw_ccu_clean = true;
        }
    }
    assert(saw_wmw && saw_wfi && !saw_ccu_clean);
    std::printf("  [PASS] 05_cp_mem_to_mem_submit_end_sync (WMW+WFI present, zero spurious CCU clean)\n");
}

// Test 6: Mid-batch IB1 segment split right before CP_BLIT must preserve dirty_blit_/dirty_ccu_color_.
void test_segment_split_before_blit_and_mark_blit_defense() {
    // 6a. Tight IB limit forces segment 0 -> split -> segment 1 for the 2nd BLIT_COPY_TEXTURE.
    const std::vector<NmResourceDescriptor> res = {
        make_tex_res(1, 0x10000000ULL, 128, 128, 512),
        make_tex_res(2, 0x10020000ULL, 128, 128, 512),
    };
    NmCommandRecord c{};
    c.opcode = NM_CMD_BLIT_COPY_TEXTURE;
    c.inline_args[0] = res[0].gpu_addr.va;
    c.inline_args[1] = res[1].gpu_addr.va;
    c.inline_args[2] = 128ULL | (128ULL << 32);
    c.inline_args[3] = 512ULL | (512ULL << 32);
    c.inline_args[4] = static_cast<uint64_t>(NM_FMT_BGRA8_UNORM) |
                       (static_cast<uint64_t>(NM_FMT_BGRA8_UNORM) << 16);
    const auto bytes = build_batch_bytes(res, {c, c, c, c, c, c}, {}, {});
    // A740 IB1 preamble (~338 dw) + 6 blits exceeds 520 dw -> forces mid-batch IB segment split!
    const auto batch = emit_a740_batch(bytes, 520u);
    assert(batch.segments.size() >= 2u);
    assert_ccu_color_and_resolve_cleaned_after_last_blit(batch, "06a_segment_split_before_blit");

    // 6b. Defense-in-depth: direct IbWriter::mark_blit_dirty() without CP_BLIT still emits CCU_CLEAN_COLOR.
    nm::pm4::IbLimits lim{};
    lim.chip_id = 0x43050c01u;
    lim.emit_ib1_preamble = true;
    nm::pm4::IbWriter w(lim);
    assert(w.ensure_budget(4, 0, 0, NM_IB_SEG_CONTAINS_BLIT) == NM_EMIT_OK);
    const uint32_t nop = 0u;
    assert(w.emit_pkt7(CP_NOP, &nop, 1) == NM_EMIT_OK);
    w.mark_blit_dirty();
    nm::pm4::SegmentedBatch out{};
    assert(w.finish(out) == NM_EMIT_OK);
    const auto pkts = scan_segment_pkt7(out.words, out.segments.back());
    bool has_color = false, has_resolve = false;
    for (const auto &p : pkts) {
        if (p.opcode == CP_EVENT_WRITE7 && p.event_id == CCU_CLEAN_COLOR) has_color = true;
        if (p.opcode == CP_EVENT_WRITE7 && p.event_id == CCU_RESOLVE_CLEAN) has_resolve = true;
    }
    assert(has_color && has_resolve);
    std::printf("  [PASS] 06b_mark_blit_dirty_defense_in_depth\n");
}

// Test 7: First-command CP_EXEC_CS must set dirty_uche_writes_ AFTER open_segment(),
// so writeback barrier emits CACHE_CLEAN, while trailing compute-only finish() stays zero-overhead.
void test_first_cmd_compute_uche_dirty_and_end_zero() {
    nm::pm4::IbLimits lim{};
    lim.chip_id = 0x43050c01u;
    lim.emit_ib1_preamble = true;

    // 7a: CP_EXEC_CS as first packet -> writeback-only barrier MUST emit CACHE_CLEAN!
    {
        nm::pm4::IbWriter w(lim);
        assert(w.ensure_budget(16, 0, 0, NM_IB_SEG_CONTAINS_COMPUTE) == NM_EMIT_OK);
        const uint32_t cs_args[4] = {0u, 1u, 1u, 1u};
        assert(w.emit_pkt7(CP_EXEC_CS, cs_args, 4) == NM_EMIT_OK);
        assert(w.dirty_uche_writes());
        // COMPUTE -> HOST writeback barrier takes the pure-UCHE writeback path (not SP->SP),
        // which MUST emit CACHE_CLEAN when dirty_uche_writes_ is preserved after open_segment().
        assert(w.emit_a740_barrier_ex(true, false, false, NM_STAGE_COMPUTE, NM_STAGE_HOST, 0u) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch out{};
        assert(w.finish(out) == NM_EMIT_OK);
        const auto pkts = scan_segment_pkt7(out.words, out.segments.back());
        int cs_idx = -1, clean_idx = -1;
        for (size_t i = 0; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_EXEC_CS) cs_idx = static_cast<int>(i);
            if (cs_idx >= 0 && pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CACHE_CLEAN) {
                clean_idx = static_cast<int>(i);
            }
        }
        assert(cs_idx >= 0 && clean_idx > cs_idx);
        std::printf("  [PASS] 07a_first_cmd_compute_writeback_barrier_emits_CACHE_CLEAN\n");
    }

    // 7b: Pure compute-only CB finish() stays end_zero (no extra CCU clean / WFI after CP_EXEC_CS).
    {
        nm::pm4::IbWriter w(lim);
        assert(w.ensure_budget(16, 0, 0, NM_IB_SEG_CONTAINS_COMPUTE) == NM_EMIT_OK);
        const uint32_t cs_args[4] = {0u, 1u, 1u, 1u};
        assert(w.emit_pkt7(CP_EXEC_CS, cs_args, 4) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch out{};
        assert(w.finish(out) == NM_EMIT_OK);
        const auto pkts = scan_segment_pkt7(out.words, out.segments.back());
        assert(!pkts.empty() && pkts.back().opcode == CP_EXEC_CS);
        std::printf("  [PASS] 07b_pure_compute_submit_end_sync_remains_zero_overhead\n");
    }
}

// Test 8: Pure 3D color pass emits CCU_CLEAN_COLOR without spurious CCU_RESOLVE_CLEAN.
void test_pure_3d_color_pass_no_spurious_resolve_clean() {
    nm::pm4::IbLimits lim{};
    lim.chip_id = 0x43050c01u;
    lim.emit_ib1_preamble = true;
    nm::pm4::IbWriter w(lim);
    assert(w.ensure_budget(16, 0, 0, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
    assert(w.begin_pass(1u, false) == NM_EMIT_OK);
    const uint32_t draw_args[1] = {0u};
    assert(w.emit_pkt7(CP_DRAW_INDX_OFFSET, draw_args, 1) == NM_EMIT_OK);
    assert(w.end_pass(1u) == NM_EMIT_OK);
    nm::pm4::SegmentedBatch out{};
    assert(w.finish(out) == NM_EMIT_OK);
    const auto pkts = scan_segment_pkt7(out.words, out.segments.back());

    int draw_idx = -1;
    for (size_t i = 0; i < pkts.size(); ++i) {
        if (pkts[i].opcode == CP_DRAW_INDX_OFFSET) draw_idx = static_cast<int>(i);
    }
    assert(draw_idx >= 0);
    bool has_color = false, has_resolve = false, has_wmw = false, has_wfi = false;
    for (size_t i = static_cast<size_t>(draw_idx) + 1u; i < pkts.size(); ++i) {
        if (pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CCU_CLEAN_COLOR) has_color = true;
        if (pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CCU_RESOLVE_CLEAN) has_resolve = true;
        if (pkts[i].opcode == CP_WAIT_MEM_WRITES) has_wmw = true;
        if (pkts[i].opcode == CP_WAIT_FOR_IDLE) has_wfi = true;
    }
    assert(has_color && !has_resolve && has_wmw && has_wfi);
    std::printf("  [PASS] 08_pure_3d_color_pass_no_spurious_resolve_clean\n");
}

// Test 9: Mode 9 SYSMEM render pass MUST preserve feedback single_prim_mode even for
// raster_order_feedback == true in Mode 9 (both full begin and fast-chain), while keeping
// NO_FLUSH when raster_order_feedback == false. A740 uses FLUSH_PER_OVERLAP (3); A750 keeps
// FLUSH_PER_OVERLAP_AND_OVERWRITE (1) per upstream PR#28.
void test_mode9_single_prim_mode_raster_order_feedback() {
    constexpr uint32_t kRegGrasScCntl = 0x80a0u;
    constexpr uint32_t kSpmShift = 3u;
    constexpr uint32_t kSpmMask = 0x3u;
    constexpr uint32_t kNoFlush = 0u;
    constexpr uint32_t kFlushPerOverlapAndOverwrite = 1u;
    constexpr uint32_t kFlushPerOverlap = 3u;

    assert(nm::pm4::x1e_ws_gmem_live_mode() >= 9u);

    auto run_case = [&](bool feedback_first, bool feedback_second,
                        uint32_t chip_id = 0x43050c01u) -> std::vector<uint32_t> {
        nm::pm4::IbLimits lim{};
        lim.chip_id = chip_id;
        lim.emit_ib1_preamble = true;
        nm::pm4::IbWriter w(lim);
        assert(w.ensure_budget(2048, 0, 0, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);

        NmRenderPassBeginPayload pl{};
        pl.render_mode = NM_RENDER_MODE_SYSMEM;
        pl.render_width = 128u;
        pl.render_height = 128u;
        pl.sample_count = 1u;
        pl.color_count = 1u;
        pl.colors[0].va = 0x10000000ULL;
        pl.colors[0].size_bytes = 512ULL * 128ULL;
        pl.colors[0].width = 128u;
        pl.colors[0].height = 128u;
        pl.colors[0].stride_bytes = 512u;
        pl.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        pl.colors[0].layout = NM_LAYOUT_LINEAR;
        pl.colors[0].load_action = NM_LOAD_ACTION_LOAD;
        pl.colors[0].store_action = NM_STORE_ACTION_STORE;

        assert(nm::pm4::emit_sysmem_render_pass_begin_mrt(w, pl, nullptr, 0u, feedback_first) == NM_EMIT_OK);
        // Trigger a second pass right away to exercise the Mode 8/9 fast-chain path as well.
        assert(nm::pm4::emit_sysmem_render_pass_begin_mrt(w, pl, nullptr, 0u, feedback_second) == NM_EMIT_OK);

        nm::pm4::SegmentedBatch out{};
        assert(w.finish(out) == NM_EMIT_OK);
        std::vector<uint32_t> spms;
        for (const auto &[reg, val] : scan_segment_reg_writes(out.words, out.segments.back())) {
            if (reg == kRegGrasScCntl) {
                spms.push_back((val >> kSpmShift) & kSpmMask);
            }
        }
        return spms;
    };

    // 9a: A740 feedback=true on initial begin -> FLUSH_PER_OVERLAP (3);
    //     fast-chain with feedback=true keeps cached value (no regression to NO_FLUSH).
    {
        const auto spms = run_case(true, true);
        assert(!spms.empty());
        for (uint32_t v : spms) assert(v == kFlushPerOverlap);
    }
    // 9b: feedback=false -> NO_FLUSH (0), then fast-chain transitions to feedback=true -> FLUSH_PER_OVERLAP (3).
    {
        const auto spms = run_case(false, true);
        assert(spms.size() >= 2u);
        assert(spms.front() == kNoFlush);
        assert(spms.back() == kFlushPerOverlap);
    }
    // 9c: feedback=false on both passes -> stays NO_FLUSH (zero overhead).
    {
        const auto spms = run_case(false, false);
        assert(!spms.empty());
        for (uint32_t v : spms) assert(v == kNoFlush);
    }
    // 9d: A750 keeps FLUSH_PER_OVERLAP_AND_OVERWRITE (1) for feedback passes.
    {
        const auto spms = run_case(true, true, NM_ADRENO750_CHIP_ID);
        assert(!spms.empty());
        for (uint32_t v : spms) assert(v == kFlushPerOverlapAndOverwrite);
    }
    std::printf("  [PASS] 09_mode9_single_prim_mode_raster_order_feedback\n");
}

// Test 10: emit_a740_sysmem_clear_barrier() MUST emit CCU_CLEAN_COLOR before CCU_INVALIDATE_COLOR
// (Mesa tu_cmd_buffer.cc:366-378) and MUST NOT falsely mark barrier_ccu_flushed_ / barrier_uche_flushed_
// when depth or UCHE writes remain dirty.
void test_sysmem_clear_barrier_clean_before_invalidate() {
    nm::pm4::IbLimits lim{};
    lim.chip_id = 0x43050c01u;
    lim.emit_ib1_preamble = true;

    // 10a: Dirty CCU color + dirty CCU depth, clear_barrier(clean_depth=false):
    //      MUST emit CCU_CLEAN_COLOR before CCU_INVALIDATE_COLOR, and submit-end MUST still clean depth!
    {
        nm::pm4::IbWriter w(lim);
        assert(w.ensure_budget(64, 0, 0, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        w.mark_ccu_color_dirty();
        w.mark_ccu_depth_dirty();
        const uint32_t blit_w = 0u;
        assert(w.emit_pkt7(CP_BLIT, &blit_w, 1) == NM_EMIT_OK);
        assert(w.emit_a740_sysmem_clear_barrier(false) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch out{};
        assert(w.finish(out) == NM_EMIT_OK);

        const auto pkts = scan_segment_pkt7(out.words, out.segments.back());
        int blit_idx = -1, clean_c = -1, inv_c = -1, end_clean_d = -1;
        for (size_t i = 0; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_BLIT) blit_idx = static_cast<int>(i);
            if (blit_idx >= 0 && pkts[i].opcode == CP_EVENT_WRITE7) {
                if (pkts[i].event_id == CCU_CLEAN_COLOR && clean_c < 0) clean_c = static_cast<int>(i);
                if (pkts[i].event_id == CCU_INVALIDATE_COLOR && inv_c < 0) inv_c = static_cast<int>(i);
                if (inv_c >= 0 && pkts[i].event_id == CCU_CLEAN_DEPTH && end_clean_d < 0) end_clean_d = static_cast<int>(i);
            }
        }
        assert(blit_idx >= 0 && clean_c > blit_idx && inv_c > clean_c && end_clean_d > inv_c);
    }

    // 10b: Dirty CCU color + dirty CCU depth, clear_barrier(clean_depth=true):
    //      MUST emit CCU_CLEAN_COLOR + CCU_CLEAN_DEPTH before CCU_INVALIDATE_COLOR + CCU_INVALIDATE_DEPTH,
    //      and finish() needs no extra CCU clean.
    {
        nm::pm4::IbWriter w(lim);
        assert(w.ensure_budget(64, 0, 0, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        w.mark_ccu_color_dirty();
        w.mark_ccu_depth_dirty();
        const uint32_t blit_w = 0u;
        assert(w.emit_pkt7(CP_BLIT, &blit_w, 1) == NM_EMIT_OK);
        assert(w.emit_a740_sysmem_clear_barrier(true) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch out{};
        assert(w.finish(out) == NM_EMIT_OK);

        const auto pkts = scan_segment_pkt7(out.words, out.segments.back());
        int blit_idx = -1, clean_c = -1, clean_d = -1, inv_c = -1, inv_d = -1, post_inv_clean = -1;
        for (size_t i = 0; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_BLIT) blit_idx = static_cast<int>(i);
            if (blit_idx >= 0 && pkts[i].opcode == CP_EVENT_WRITE7) {
                if (pkts[i].event_id == CCU_CLEAN_COLOR && clean_c < 0) clean_c = static_cast<int>(i);
                if (pkts[i].event_id == CCU_CLEAN_DEPTH && clean_d < 0) clean_d = static_cast<int>(i);
                if (pkts[i].event_id == CCU_INVALIDATE_COLOR && inv_c < 0) inv_c = static_cast<int>(i);
                if (pkts[i].event_id == CCU_INVALIDATE_DEPTH && inv_d < 0) inv_d = static_cast<int>(i);
                if (inv_d >= 0 && (pkts[i].event_id == CCU_CLEAN_COLOR || pkts[i].event_id == CCU_CLEAN_DEPTH)) {
                    post_inv_clean = static_cast<int>(i);
                }
            }
        }
        assert(blit_idx >= 0 && clean_c > blit_idx && clean_d > blit_idx &&
               inv_c > clean_c && inv_d > clean_d && post_inv_clean < 0);
    }

    // 10c: Compute dirty UCHE + clear_barrier(false) MUST NOT suppress a subsequent CACHE_CLEAN!
    {
        nm::pm4::IbWriter w(lim);
        assert(w.ensure_budget(64, 0, 0, NM_IB_SEG_CONTAINS_COMPUTE | NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        const uint32_t cs_args[4] = {0u, 1u, 1u, 1u};
        assert(w.emit_pkt7(CP_EXEC_CS, cs_args, 4) == NM_EMIT_OK);
        const uint32_t blit_w = 0u;
        assert(w.emit_pkt7(CP_BLIT, &blit_w, 1) == NM_EMIT_OK);
        assert(w.emit_a740_sysmem_clear_barrier(false) == NM_EMIT_OK);
        assert(w.emit_a740_barrier_ex(true, false, false, NM_STAGE_COMPUTE, NM_STAGE_HOST, 0u) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch out{};
        assert(w.finish(out) == NM_EMIT_OK);

        const auto pkts = scan_segment_pkt7(out.words, out.segments.back());
        int inv_c = -1, cache_clean = -1;
        for (size_t i = 0; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CCU_INVALIDATE_COLOR) {
                inv_c = static_cast<int>(i);
            }
            if (inv_c >= 0 && pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CACHE_CLEAN) {
                cache_clean = static_cast<int>(i);
            }
        }
        assert(inv_c >= 0 && cache_clean > inv_c);
    }
    std::printf("  [PASS] 10_sysmem_clear_barrier_clean_before_invalidate\n");
}

// Test 11: emit_a740_sysmem_rb_to_tpl1_barrier() preserves uncleaned depth/UCHE dirty state while
// keeping back-to-back color-only coalescing zero-overhead.
void test_rb_to_tpl1_barrier_preserves_uncleaned_domains() {
    nm::pm4::IbLimits lim{};
    lim.chip_id = 0x43050c01u;
    lim.emit_ib1_preamble = true;

    // 11a: dirty color + dirty depth, rb_to_tpl1(clean_depth=false, clean_blit=false) -> finish() cleans depth.
    {
        nm::pm4::IbWriter w(lim);
        assert(w.ensure_budget(64, 0, 0, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        w.mark_ccu_color_dirty();
        w.mark_ccu_depth_dirty();
        assert(w.emit_a740_sysmem_rb_to_tpl1_barrier(false, false) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch out{};
        assert(w.finish(out) == NM_EMIT_OK);
        const auto pkts = scan_segment_pkt7(out.words, out.segments.back());
        int inv_u = -1, clean_d = -1;
        for (size_t i = 0; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CACHE_INVALIDATE7) {
                inv_u = static_cast<int>(i);
            }
            if (inv_u >= 0 && pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CCU_CLEAN_DEPTH) {
                clean_d = static_cast<int>(i);
            }
        }
        assert(inv_u >= 0 && clean_d > inv_u);
    }

    // 11b: color-only dirty -> back-to-back rb_to_tpl1(false, false) coalesces (only 1 CCU_CLEAN_COLOR).
    {
        nm::pm4::IbWriter w(lim);
        assert(w.ensure_budget(64, 0, 0, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        w.mark_ccu_color_dirty();
        assert(w.emit_a740_sysmem_rb_to_tpl1_barrier(false, false) == NM_EMIT_OK);
        assert(w.emit_a740_sysmem_rb_to_tpl1_barrier(false, false) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch out{};
        assert(w.finish(out) == NM_EMIT_OK);
        const auto pkts = scan_segment_pkt7(out.words, out.segments.back());
        int clean_c_count = 0;
        for (const auto &p : pkts) {
            if (p.opcode == CP_EVENT_WRITE7 && p.event_id == CCU_CLEAN_COLOR) ++clean_c_count;
        }
        assert(clean_c_count == 1);
    }

    // 11c: compute dirty UCHE + rb_to_tpl1(false, false) on X1-85 (!is_a750()) preserves CACHE_CLEAN.
    {
        nm::pm4::IbWriter w(lim);
        assert(w.ensure_budget(64, 0, 0, NM_IB_SEG_CONTAINS_COMPUTE | NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        const uint32_t cs_args[4] = {0u, 1u, 1u, 1u};
        assert(w.emit_pkt7(CP_EXEC_CS, cs_args, 4) == NM_EMIT_OK);
        w.mark_ccu_color_dirty();
        assert(w.emit_a740_sysmem_rb_to_tpl1_barrier(false, false) == NM_EMIT_OK);
        assert(w.emit_a740_barrier_ex(true, false, false, NM_STAGE_COMPUTE, NM_STAGE_HOST, 0u) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch out{};
        assert(w.finish(out) == NM_EMIT_OK);
        const auto pkts = scan_segment_pkt7(out.words, out.segments.back());
        int inv_u = -1, cache_clean = -1;
        for (size_t i = 0; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CACHE_INVALIDATE7) {
                inv_u = static_cast<int>(i);
            }
            if (inv_u >= 0 && pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CACHE_CLEAN) {
                cache_clean = static_cast<int>(i);
            }
        }
        assert(inv_u >= 0 && cache_clean > inv_u);
    }
    std::printf("  [PASS] 11_rb_to_tpl1_barrier_preserves_uncleaned_domains\n");
}

// Test 12: IB1 static preamble for Adreno X1-85 (0x43050c01, a7xx_gen2) writes
// TPL1_DBG_ECO_CNTL1 (0xb602) == 0x00000724 (TP_UBWC_FLAG_HINT bit 18 == 0, Mesa freedreno_devices.py:825,1074).
void test_tpl1_dbg_eco_cntl1_x185_default() {
    constexpr uint32_t kRegTpl1DbgEcoCntl1 = 0xb602u;
    nm::pm4::IbLimits lim{};
    lim.chip_id = 0x43050c01u;
    lim.emit_ib1_preamble = true;
    nm::pm4::IbWriter w(lim);
    assert(w.ensure_budget(8, 0, 0, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
    const uint32_t nop = 0u;
    assert(w.emit_pkt7(CP_NOP, &nop, 1) == NM_EMIT_OK);
    nm::pm4::SegmentedBatch out{};
    assert(w.finish(out) == NM_EMIT_OK);

    bool found = false;
    uint32_t val = 0u;
    for (const auto &[reg, v] : scan_segment_reg_writes(out.words, out.segments.front())) {
        if (reg == kRegTpl1DbgEcoCntl1) {
            found = true;
            val = v;
        }
    }
    assert(found && val == 0x00000724u);
    assert((val & (1u << 18u)) == 0u);
    std::printf("  [PASS] 12_tpl1_dbg_eco_cntl1_x185_default (0xb602=0x%08x)\n", val);
}

NmRenderPassBeginPayload make_sysmem_color_rp(uint64_t va, uint16_t load_action) {
    NmRenderPassBeginPayload pl{};
    pl.render_mode = NM_RENDER_MODE_SYSMEM;
    pl.render_width = 128u;
    pl.render_height = 128u;
    pl.sample_count = 1u;
    pl.color_count = 1u;
    pl.colors[0].va = va;
    pl.colors[0].size_bytes = 512ULL * 128ULL;
    pl.colors[0].width = 128u;
    pl.colors[0].height = 128u;
    pl.colors[0].stride_bytes = 512u;
    pl.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    pl.colors[0].layout = NM_LAYOUT_LINEAR;
    pl.colors[0].load_action = load_action;
    pl.colors[0].store_action = NM_STORE_ACTION_STORE;
    return pl;
}

NmRenderPipelinePayload make_minimal_pso(uint64_t vs_va, uint64_t fs_va, uint32_t fb_fetch_mask) {
    NmRenderPipelinePayload pso{};
    pso.vs_va = vs_va;
    pso.vs_instrlen = 4u;
    pso.vs_constlen_vec4s = 4u;
    pso.vs_full_regs = 4u;
    pso.vs_half_regs = 2u;
    pso.vs_branchstack = 1u;
    pso.vpc_stride = 8u;
    pso.pos_loc = 0u;
    pso.psize_loc = 255u;
    pso.num_nonpos_var = 4u;
    pso.vs_out_count = 2u;
    pso.vfd_vertex_regid = 0u;
    pso.vfd_instance_regid = 0xFCu;
    pso.ps_ij_persp_pixel_regid = 0u;
    pso.vs_out_reg[0] = 0x00000F00u;
    pso.vs_vpc_dst[0] = 0x00000004u;
    pso.fs_va = fs_va;
    pso.fs_instrlen = 4u;
    pso.fs_constlen_vec4s = 2u;
    pso.fs_full_regs = 4u;
    pso.fs_half_regs = 2u;
    pso.fs_branchstack = 1u;
    pso.fs_flags = (fb_fetch_mask & 0xFFu) << 8u;
    pso.sample_count = 1u;
    pso.color_write_mask = 0xFu;
    pso.mrt0_format = NM_FMT_BGRA8_UNORM;
    pso.ps_output_regid = 0u;
    return pso;
}

// Test 13 (non-pass RB->TPL1 barrier guard): Non-pass NM_CMD_BARRIER must ONLY downgrade to
// emit_a740_sysmem_rb_to_tpl1_barrier for pure RB->TPL1 reads; barriers targeting
// COLOR_OUTPUT / TRANSFER / explicit (0,0) must preserve CCU_INVALIDATE_COLOR.
void test_nonpass_barrier_preserves_ccu_invalidate() {
    assert((x1e_ws_trackA_flags() & 0x10u) != 0u);

    auto run_barrier_case = [](uint64_t src_stage, uint64_t dst_stage) -> bool {
        const std::vector<NmResourceDescriptor> res = {
            make_tex_res(1, 0x10000000ULL, 128, 128, 512),
            make_buf_res(2, 0x10100000ULL, 4096ULL),
            make_buf_res(3, 0x10110000ULL, 4096ULL),
        };
        const NmRenderPassBeginPayload rp = make_sysmem_color_rp(res[0].gpu_addr.va, NM_LOAD_ACTION_LOAD);
        const NmRenderPipelinePayload pso = make_minimal_pso(res[1].gpu_addr.va, res[2].gpu_addr.va, 0u);
        std::vector<uint8_t> pay(sizeof(rp) + sizeof(pso));
        std::memcpy(pay.data(), &rp, sizeof(rp));
        std::memcpy(pay.data() + sizeof(rp), &pso, sizeof(pso));

        NmCommandRecord bp{};
        bp.opcode = NM_CMD_BEGIN_PASS;
        bp.pass_id = 1u;
        bp.inline_args[0] = 1ULL;
        bp.payload_offset = 0u;
        bp.payload_bytes = static_cast<uint32_t>(sizeof(rp));

        NmCommandRecord bind{};
        bind.opcode = NM_CMD_BIND_RENDER_PIPELINE;
        bind.pass_id = 1u;
        bind.payload_offset = static_cast<uint32_t>(sizeof(rp));
        bind.payload_bytes = static_cast<uint32_t>(sizeof(pso));

        NmCommandRecord draw{};
        draw.opcode = NM_CMD_DRAW_PRIMITIVES;
        draw.pass_id = 1u;
        draw.inline_args[0] = NM_PRIM_TRIANGLE_LIST;
        draw.inline_args[1] = (3ULL << 32);
        draw.inline_args[2] = 1ULL;

        NmCommandRecord ep{};
        ep.opcode = NM_CMD_END_PASS;
        ep.pass_id = 1u;
        ep.inline_args[0] = 1ULL;

        NmCommandRecord bar{};
        bar.opcode = NM_CMD_BARRIER;
        bar.flags = NM_CMD_FLAG_REQUIRES_CACHE_FLUSH | NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
        bar.pass_id = 0u;
        bar.inline_args[0] = src_stage;
        bar.inline_args[1] = dst_stage;

        const auto bytes = build_batch_bytes(res, {bp, bind, draw, ep, bar}, {}, pay);
        const auto batch = emit_a740_batch(bytes);
        const auto pkts = scan_segment_pkt7(batch.words, batch.segments.back());
        int draw_idx = -1;
        for (size_t i = 0; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_DRAW_INDX_OFFSET) draw_idx = static_cast<int>(i);
        }
        assert(draw_idx >= 0);
        for (size_t i = static_cast<size_t>(draw_idx) + 1u; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CCU_INVALIDATE_COLOR) {
                return true;
            }
        }
        return false;
    };

    // Must preserve CCU_INVALIDATE_COLOR:
    assert(run_barrier_case(NM_STAGE_BLIT, NM_STAGE_COLOR_OUTPUT));
    assert(run_barrier_case(NM_STAGE_COLOR_OUTPUT, NM_STAGE_BLIT));
    assert(run_barrier_case(NM_STAGE_COMPUTE, NM_STAGE_COLOR_OUTPUT));
    assert(run_barrier_case(0ULL, 0ULL));
    // Pure RB -> TPL1 read stays lightweight (0 CCU_INVALIDATE_COLOR, zero perf regression):
    assert(!run_barrier_case(NM_STAGE_COLOR_OUTPUT, NM_STAGE_FRAGMENT));
    std::printf("  [PASS] 13_nonpass_barrier_preserves_ccu_invalidate\n");
}

// Test 14 (Mode 9 A2D clear FB-fetch sync): A2D clear on an FB-fetch pass
// (raster_order_feedback == true) MUST emit CACHE_INVALIDATE7 so Draw 0 reads the cleared
// pixels via TPL1/UCHE; non-FBF passes emit zero extra CACHE_INVALIDATE7.
void test_sysmem_clear_barrier_fb_fetch_invalidates_uche() {
    assert(nm::pm4::x1e_ws_gmem_live_mode() >= 5u);

    auto count_uche_inv_after_clear = [](bool raster_order_feedback) -> int {
        nm::pm4::IbLimits lim{};
        lim.chip_id = 0x43050c01u;
        lim.emit_ib1_preamble = true;
        nm::pm4::IbWriter w(lim);
        assert(w.ensure_budget(2048, 0, 0, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        const NmRenderPassBeginPayload pl = make_sysmem_color_rp(0x10000000ULL, NM_LOAD_ACTION_CLEAR);
        assert(nm::pm4::emit_sysmem_render_pass_begin_mrt(w, pl, nullptr, 0u, raster_order_feedback) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch out{};
        assert(w.finish(out) == NM_EMIT_OK);
        const auto pkts = scan_segment_pkt7(out.words, out.segments.back());
        int blit_idx = -1;
        int inv_ccu = 0;
        int inv_uche = 0;
        for (size_t i = 0; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_BLIT) blit_idx = static_cast<int>(i);
            if (blit_idx >= 0 && pkts[i].opcode == CP_EVENT_WRITE7) {
                if (pkts[i].event_id == CCU_INVALIDATE_COLOR) ++inv_ccu;
                if (pkts[i].event_id == CACHE_INVALIDATE7) ++inv_uche;
            }
        }
        assert(blit_idx >= 0 && inv_ccu >= 1);
        return inv_uche;
    };

    assert(count_uche_inv_after_clear(true) >= 1);
    assert(count_uche_inv_after_clear(false) == 0);
    std::printf("  [PASS] 14_sysmem_clear_barrier_fb_fetch_invalidates_uche\n");
}

// Test 15 (SYSMEM pass coalescing FBF guard): Coalescing adjacent identical-RT SYSMEM passes must NOT skip
// emit_sysmem_render_pass_begin_mrt when Pass 1 is non-FBF and Pass 2 uses FB-fetch, ensuring
// GRAS_SC_CNTL.single_prim_mode transitions from NO_FLUSH (0) to FLUSH_PER_OVERLAP (3) on A740.
// Non-FBF -> non-FBF passes still coalesce cleanly.
void test_pass_coalescing_respects_fb_fetch_single_prim_mode() {
    constexpr uint32_t kRegGrasScCntl = 0x80a0u;
    constexpr uint32_t kSpmShift = 3u;
    constexpr uint32_t kSpmMask = 0x3u;
    constexpr uint32_t kNoFlush = 0u;
    constexpr uint32_t kFlushPerOverlap = 3u;

    assert((x1e_ws_trackA_flags() & 0x04u) != 0u);

    auto run_two_passes = [](uint32_t pass2_fb_fetch_mask) -> std::vector<uint32_t> {
        const std::vector<NmResourceDescriptor> res = {
            make_tex_res(1, 0x20000000ULL, 128, 128, 512),
            make_buf_res(2, 0x20100000ULL, 4096ULL),
            make_buf_res(3, 0x20110000ULL, 4096ULL),
            make_buf_res(4, 0x20120000ULL, 4096ULL),
        };
        const NmRenderPassBeginPayload rp = make_sysmem_color_rp(res[0].gpu_addr.va, NM_LOAD_ACTION_LOAD);
        const NmRenderPipelinePayload pso1 = make_minimal_pso(res[1].gpu_addr.va, res[2].gpu_addr.va, 0u);
        const NmRenderPipelinePayload pso2 = make_minimal_pso(res[1].gpu_addr.va, res[3].gpu_addr.va, pass2_fb_fetch_mask);

        std::vector<uint8_t> pay(sizeof(rp) + sizeof(pso1) + sizeof(pso2));
        std::memcpy(pay.data(), &rp, sizeof(rp));
        std::memcpy(pay.data() + sizeof(rp), &pso1, sizeof(pso1));
        std::memcpy(pay.data() + sizeof(rp) + sizeof(pso1), &pso2, sizeof(pso2));

        auto make_bp = [&](uint32_t pid) {
            NmCommandRecord c{};
            c.opcode = NM_CMD_BEGIN_PASS;
            c.pass_id = pid;
            c.inline_args[0] = pid;
            c.payload_offset = 0u;
            c.payload_bytes = static_cast<uint32_t>(sizeof(rp));
            return c;
        };
        auto make_bind = [&](uint32_t pid, uint32_t off) {
            NmCommandRecord c{};
            c.opcode = NM_CMD_BIND_RENDER_PIPELINE;
            c.pass_id = pid;
            c.payload_offset = off;
            c.payload_bytes = static_cast<uint32_t>(sizeof(NmRenderPipelinePayload));
            return c;
        };
        auto make_draw = [&](uint32_t pid) {
            NmCommandRecord c{};
            c.opcode = NM_CMD_DRAW_PRIMITIVES;
            c.pass_id = pid;
            c.inline_args[0] = NM_PRIM_TRIANGLE_LIST;
            c.inline_args[1] = (3ULL << 32);
            c.inline_args[2] = 1ULL;
            return c;
        };
        auto make_ep = [&](uint32_t pid) {
            NmCommandRecord c{};
            c.opcode = NM_CMD_END_PASS;
            c.pass_id = pid;
            c.inline_args[0] = pid;
            return c;
        };

        const std::vector<NmCommandRecord> cmds = {
            make_bp(1u), make_bind(1u, static_cast<uint32_t>(sizeof(rp))), make_draw(1u), make_ep(1u),
            make_bp(2u), make_bind(2u, static_cast<uint32_t>(sizeof(rp) + sizeof(pso1))), make_draw(2u), make_ep(2u),
        };
        const auto bytes = build_batch_bytes(res, cmds, {}, pay);
        const auto batch = emit_a740_batch(bytes);
        std::vector<uint32_t> spms;
        for (const auto &seg : batch.segments) {
            for (const auto &[reg, val] : scan_segment_reg_writes(batch.words, seg)) {
                if (reg == kRegGrasScCntl) {
                    spms.push_back((val >> kSpmShift) & kSpmMask);
                }
            }
        }
        return spms;
    };

    // 15a: Pass 1 (non-FBF) -> Pass 2 (FBF) MUST NOT stay at NO_FLUSH; last GRAS_SC_CNTL == FLUSH_PER_OVERLAP (3).
    {
        const auto spms = run_two_passes(1u);
        assert(spms.size() >= 2u);
        assert(spms.front() == kNoFlush);
        assert(spms.back() == kFlushPerOverlap);
    }
    // 15b: Pass 1 (non-FBF) -> Pass 2 (non-FBF) still coalesces (single GRAS_SC_CNTL == NO_FLUSH).
    {
        const auto spms = run_two_passes(0u);
        assert(spms.size() == 1u && spms[0] == kNoFlush);
    }
    std::printf("  [PASS] 15_pass_coalescing_respects_fb_fetch_single_prim_mode\n");
}

// Test 16 (Mode 9 lazy-flush reloc scan): Pass 1 writes RT A (deferred lazy flush);
// Pass 2 renders RT B and samples RT A ONLY via relocs_by_cmd[j] on NM_CMD_SET_GRAPHICS_BINDLESS.
// Emitter MUST detect the reloc overlap and flush CCU + invalidate UCHE before Pass 2 draws!
void test_sysmem_lazy_flush_scans_relocs_by_cmd_bindless() {
    auto run_case = [](bool sample_rt_a) -> bool {
        const std::vector<NmResourceDescriptor> res = {
            make_tex_res(1, 0x20000000ULL, 128, 128, 512), // idx 0: RT A
            make_tex_res(2, 0x30000000ULL, 128, 128, 512), // idx 1: RT B
            make_buf_res(3, 0x40000000ULL, 4096ULL),       // idx 2: bindless descriptor pool
            make_tex_res(4, 0x50000000ULL, 128, 128, 512), // idx 3: disjoint tex C
            make_buf_res(5, 0x60000000ULL, 4096ULL),       // idx 4: VS
            make_buf_res(6, 0x60010000ULL, 4096ULL),       // idx 5: FS
        };
        const NmRenderPassBeginPayload rpA = make_sysmem_color_rp(res[0].gpu_addr.va, NM_LOAD_ACTION_LOAD);
        const NmRenderPassBeginPayload rpB = make_sysmem_color_rp(res[1].gpu_addr.va, NM_LOAD_ACTION_LOAD);
        const NmRenderPipelinePayload pso = make_minimal_pso(res[4].gpu_addr.va, res[5].gpu_addr.va, 0u);

        std::vector<uint8_t> pay(sizeof(rpA) + sizeof(rpB) + sizeof(pso));
        std::memcpy(pay.data(), &rpA, sizeof(rpA));
        std::memcpy(pay.data() + sizeof(rpA), &rpB, sizeof(rpB));
        std::memcpy(pay.data() + sizeof(rpA) + sizeof(rpB), &pso, sizeof(pso));

        NmCommandRecord bp1{};
        bp1.opcode = NM_CMD_BEGIN_PASS;
        bp1.pass_id = 1u;
        bp1.inline_args[0] = 1ULL;
        bp1.payload_offset = 0u;
        bp1.payload_bytes = static_cast<uint32_t>(sizeof(rpA));

        NmCommandRecord bind1{};
        bind1.opcode = NM_CMD_BIND_RENDER_PIPELINE;
        bind1.pass_id = 1u;
        bind1.payload_offset = static_cast<uint32_t>(sizeof(rpA) + sizeof(rpB));
        bind1.payload_bytes = static_cast<uint32_t>(sizeof(pso));

        NmCommandRecord draw1{};
        draw1.opcode = NM_CMD_DRAW_PRIMITIVES;
        draw1.pass_id = 1u;
        draw1.inline_args[0] = NM_PRIM_TRIANGLE_LIST;
        draw1.inline_args[1] = (3ULL << 32);
        draw1.inline_args[2] = 1ULL;

        NmCommandRecord ep1{};
        ep1.opcode = NM_CMD_END_PASS;
        ep1.pass_id = 1u;
        ep1.inline_args[0] = 1ULL;

        NmCommandRecord bp2{};
        bp2.opcode = NM_CMD_BEGIN_PASS;
        bp2.pass_id = 2u;
        bp2.inline_args[0] = 2ULL;
        bp2.payload_offset = static_cast<uint32_t>(sizeof(rpA));
        bp2.payload_bytes = static_cast<uint32_t>(sizeof(rpB));

        NmCommandRecord bind2 = bind1;
        bind2.pass_id = 2u;

        // Command index 6: bindless slot 0 lists ONLY the pool BO in resource_start/resource_count;
        // the sampled texture (RT A or disjoint tex C) is attached exclusively via relocs_by_cmd[6].
        NmCommandRecord bl{};
        bl.opcode = NM_CMD_SET_GRAPHICS_BINDLESS;
        bl.pass_id = 2u;
        bl.resource_start = 2u; // pool BO only
        bl.resource_count = 1u;
        bl.inline_args[0] = 0ULL;
        bl.inline_args[1] = res[2].gpu_addr.va;

        NmCommandRecord draw2 = draw1;
        draw2.pass_id = 2u;

        NmCommandRecord ep2{};
        ep2.opcode = NM_CMD_END_PASS;
        ep2.pass_id = 2u;
        ep2.inline_args[0] = 2ULL;

        const uint32_t sampled_idx = sample_rt_a ? 0u : 3u;
        const std::vector<NmRelocEntry> relocs = {
            {6u, sampled_idx, 0ULL, res[sampled_idx].gpu_addr.va, 1u, 0u},
        };
        const auto bytes = build_batch_bytes(res, {bp1, bind1, draw1, ep1, bp2, bind2, bl, draw2, ep2}, relocs, pay);
        const auto batch = emit_a740_batch(bytes);
        const auto pkts = scan_segment_pkt7(batch.words, batch.segments.back());

        int draw1_idx = -1, draw2_idx = -1;
        for (size_t i = 0; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_DRAW_INDX_OFFSET) {
                if (draw1_idx < 0) draw1_idx = static_cast<int>(i);
                else draw2_idx = static_cast<int>(i);
            }
        }
        assert(draw1_idx >= 0 && draw2_idx > draw1_idx);

        bool has_clean_color = false;
        bool has_inv_uche = false;
        for (int i = draw1_idx + 1; i < draw2_idx; ++i) {
            if (pkts[static_cast<size_t>(i)].opcode == CP_EVENT_WRITE7) {
                if (pkts[static_cast<size_t>(i)].event_id == CCU_CLEAN_COLOR) has_clean_color = true;
                if (pkts[static_cast<size_t>(i)].event_id == CACHE_INVALIDATE7) has_inv_uche = true;
            }
        }
        return has_clean_color && has_inv_uche;
    };

    assert(run_case(true));   // bindless reloc overlaps dirty RT A -> MUST flush CCU + invalidate UCHE!
    assert(!run_case(false)); // disjoint bindless reloc tex C -> 0 false-positive flush!
    std::printf("  [PASS] 16_sysmem_lazy_flush_scans_relocs_by_cmd_bindless\n");
}


// Test 17: Mode 9 end-of-batch lazy SYSMEM sync delegates to
// emit_a740_submit_end_sync() (CCU_CLEAN_COLOR + WMW + WFI) with 0 CCU_INVALIDATE_COLOR
// and 0 CACHE_INVALIDATE7 (keeping 3 MiB CCU & L2 UCHE warm); X1E_DISABLE_SUBMIT_END_LAZY_SYNC=1
// restores the legacy full flush.
void test_mode9_submit_end_lazy_sync_and_escape_hatch() {
    auto emit_single_sysmem_rp = []() {
        const std::vector<NmResourceDescriptor> res = {
            make_tex_res(1, 0x10000000ULL, 128, 128, 512),
            make_buf_res(2, 0x10100000ULL, 4096ULL),
            make_buf_res(3, 0x10110000ULL, 4096ULL),
        };
        const NmRenderPassBeginPayload rp = make_sysmem_color_rp(res[0].gpu_addr.va, NM_LOAD_ACTION_LOAD);
        const NmRenderPipelinePayload pso = make_minimal_pso(res[1].gpu_addr.va, res[2].gpu_addr.va, 0u);
        std::vector<uint8_t> pay(sizeof(rp) + sizeof(pso));
        std::memcpy(pay.data(), &rp, sizeof(rp));
        std::memcpy(pay.data() + sizeof(rp), &pso, sizeof(pso));

        NmCommandRecord bp{};
        bp.opcode = NM_CMD_BEGIN_PASS;
        bp.pass_id = 1u;
        bp.inline_args[0] = 1ULL;
        bp.payload_offset = 0u;
        bp.payload_bytes = static_cast<uint32_t>(sizeof(rp));
        NmCommandRecord bind{};
        bind.opcode = NM_CMD_BIND_RENDER_PIPELINE;
        bind.pass_id = 1u;
        bind.payload_offset = static_cast<uint32_t>(sizeof(rp));
        bind.payload_bytes = static_cast<uint32_t>(sizeof(pso));
        NmCommandRecord draw{};
        draw.opcode = NM_CMD_DRAW_PRIMITIVES;
        draw.pass_id = 1u;
        draw.inline_args[0] = NM_PRIM_TRIANGLE_LIST;
        draw.inline_args[1] = (3ULL << 32);
        draw.inline_args[2] = 1ULL;
        NmCommandRecord ep{};
        ep.opcode = NM_CMD_END_PASS;
        ep.pass_id = 1u;
        ep.inline_args[0] = 1ULL;

        const auto bytes = build_batch_bytes(res, {bp, bind, draw, ep}, {}, pay);
        return emit_a740_batch(bytes);
    };

    // Default (lazy submit-end sync enabled):
    unsetenv("X1E_DISABLE_SUBMIT_END_LAZY_SYNC");
    {
        const auto batch = emit_single_sysmem_rp();
        const auto pkts = scan_segment_pkt7(batch.words, batch.segments.back());
        int draw_idx = -1;
        for (size_t i = 0; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_DRAW_INDX_OFFSET) draw_idx = static_cast<int>(i);
        }
        assert(draw_idx >= 0);
        int clean_c = -1, inv_c = -1, uche_inv = -1, wmw = -1, wfi = -1;
        for (size_t i = static_cast<size_t>(draw_idx) + 1u; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CCU_CLEAN_COLOR && clean_c < 0) clean_c = (int)i;
            if (pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CCU_INVALIDATE_COLOR && inv_c < 0) inv_c = (int)i;
            if (pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CACHE_INVALIDATE7 && uche_inv < 0) uche_inv = (int)i;
            if (pkts[i].opcode == CP_WAIT_MEM_WRITES && wmw < 0) wmw = (int)i;
            if (pkts[i].opcode == CP_WAIT_FOR_IDLE && wfi < 0) wfi = (int)i;
        }
        assert(clean_c > draw_idx && wmw > clean_c && wfi > wmw);
        assert(inv_c < 0);
        assert(uche_inv < 0);
    }

    // Escape hatch X1E_DISABLE_SUBMIT_END_LAZY_SYNC=1 restores full CCU+UCHE flush:
    setenv("X1E_DISABLE_SUBMIT_END_LAZY_SYNC", "1", 1);
    {
        const auto batch = emit_single_sysmem_rp();
        const auto pkts = scan_segment_pkt7(batch.words, batch.segments.back());
        int draw_idx = -1;
        for (size_t i = 0; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_DRAW_INDX_OFFSET) draw_idx = static_cast<int>(i);
        }
        assert(draw_idx >= 0);
        int inv_c = -1, uche_inv = -1;
        for (size_t i = static_cast<size_t>(draw_idx) + 1u; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CCU_INVALIDATE_COLOR && inv_c < 0) inv_c = (int)i;
            if (pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CACHE_INVALIDATE7 && uche_inv < 0) uche_inv = (int)i;
        }
        assert(inv_c > draw_idx && uche_inv > draw_idx);
    }
    unsetenv("X1E_DISABLE_SUBMIT_END_LAZY_SYNC");
    std::printf("  [PASS] 17_mode9_submit_end_lazy_sync_and_escape_hatch\n");
}

// Test 18: emit_a740_fb_fetch_barrier() preserves barrier state via
// ScopedBarrierEmit so an adjacent rb_to_tpl1 barrier coalesces cleanly to 0 packets.
void test_fb_fetch_barrier_coalesces_adjacent_rb_to_tpl1() {
    auto run_seq = [](bool emit_extra_rb_to_tpl1) -> size_t {
        nm::pm4::IbLimits lim{};
        lim.chip_id = 0x43050c01u;
        lim.emit_ib1_preamble = true;
        nm::pm4::IbWriter w(lim);
        assert(w.ensure_budget(64, 0, 0, 0) == NM_EMIT_OK);
        w.mark_ccu_color_dirty();
        assert(!w.barrier_rb_to_tpl1_satisfied());
        assert(w.emit_a740_fb_fetch_barrier() == NM_EMIT_OK);
        assert(w.barrier_rb_to_tpl1_satisfied());
        if (emit_extra_rb_to_tpl1) {
            assert(w.emit_a740_sysmem_rb_to_tpl1_barrier(false, false) == NM_EMIT_OK);
        }
        nm::pm4::SegmentedBatch out{};
        assert(w.finish(out) == NM_EMIT_OK);
        return out.words.size();
    };
    const size_t dw_base = run_seq(false);
    const size_t dw_with_adj = run_seq(true);
    assert(dw_base > 0u);
    assert(dw_with_adj == dw_base);
    std::printf("  [PASS] 18_fb_fetch_barrier_coalesces_adjacent_rb_to_tpl1\n");
}

// Test 19: Opt-in NATIVE_METAL_WS_BLUR_GMEM (default OFF = SYSMEM;
// =1 routes single-tile <=1472x920 Clear/DontCare+Store offscreen pass to 1-bin GMEM
// while keeping fullscreen 2944x1840 and Load+Store passes in SYSMEM).
void test_ws_blur_gmem_opt_in_default_off() {
    auto pass_uses_gmem = [](uint32_t w, uint32_t h, uint16_t load_act) -> bool {
        const uint32_t stride = w * 4u;
        const std::vector<NmResourceDescriptor> res = {
            make_tex_res(1, 0x20000000ULL, w, h, stride),
            make_buf_res(2, 0x28000000ULL, 4096ULL),
            make_buf_res(3, 0x28010000ULL, 4096ULL),
        };
        NmRenderPassBeginPayload rp{};
        rp.render_mode = NM_RENDER_MODE_GMEM;
        rp.render_width = w;
        rp.render_height = h;
        rp.color_count = 1u;
        rp.sample_count = 1u;
        rp.colors[0].va = res[0].gpu_addr.va;
        rp.colors[0].size_bytes = static_cast<uint64_t>(stride) * static_cast<uint64_t>(h);
        rp.colors[0].width = w;
        rp.colors[0].height = h;
        rp.colors[0].stride_bytes = stride;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action = load_act;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        const NmRenderPipelinePayload pso = make_minimal_pso(res[1].gpu_addr.va, res[2].gpu_addr.va, 0u);
        std::vector<uint8_t> pay(sizeof(rp) + sizeof(pso));
        std::memcpy(pay.data(), &rp, sizeof(rp));
        std::memcpy(pay.data() + sizeof(rp), &pso, sizeof(pso));

        NmCommandRecord bp{};
        bp.opcode = NM_CMD_BEGIN_PASS;
        bp.pass_id = 1u;
        bp.inline_args[0] = 1ULL;
        bp.payload_offset = 0u;
        bp.payload_bytes = static_cast<uint32_t>(sizeof(rp));
        NmCommandRecord bind{};
        bind.opcode = NM_CMD_BIND_RENDER_PIPELINE;
        bind.pass_id = 1u;
        bind.payload_offset = static_cast<uint32_t>(sizeof(rp));
        bind.payload_bytes = static_cast<uint32_t>(sizeof(pso));
        NmCommandRecord draw{};
        draw.opcode = NM_CMD_DRAW_PRIMITIVES;
        draw.pass_id = 1u;
        draw.inline_args[0] = NM_PRIM_TRIANGLE_LIST;
        draw.inline_args[1] = (3ULL << 32);
        draw.inline_args[2] = 1ULL;
        NmCommandRecord ep{};
        ep.opcode = NM_CMD_END_PASS;
        ep.pass_id = 1u;
        ep.inline_args[0] = 1ULL;

        const auto bytes = build_batch_bytes(res, {bp, bind, draw, ep}, {}, pay);
        const auto batch = emit_a740_batch(bytes);
        // GMEM binning emits CP_SET_MARKER with mode RM6_GMEM (0x04), whereas SYSMEM emits RM6_BYPASS (0x01).
        for (const auto &seg : batch.segments) {
            const auto pkts = scan_segment_pkt7(batch.words, seg);
            for (const auto &pk : pkts) {
                if (pk.opcode == CP_SET_MARKER && pk.word_pos + 1u < batch.words.size()) {
                    const uint32_t mode = batch.words[pk.word_pos + 1u] & 0xFu;
                    if (mode == 0x4u) return true;
                }
            }
        }
        return false;
    };

    // Default OFF: even 512x512 Clear+Store stays SYSMEM (zero flicker risk).
    unsetenv("NATIVE_METAL_WS_BLUR_GMEM");
    assert(!pass_uses_gmem(512u, 512u, NM_LOAD_ACTION_CLEAR));
    assert(!pass_uses_gmem(512u, 512u, NM_LOAD_ACTION_DONT_CARE));

    // Opt-in = 1: single-tile small Clear/DontCare+Store uses 1-bin GMEM;
    // fullscreen 2944x1840 and Load+Store remain SYSMEM!
    setenv("NATIVE_METAL_WS_BLUR_GMEM", "1", 1);
    assert(pass_uses_gmem(512u, 512u, NM_LOAD_ACTION_CLEAR));
    assert(pass_uses_gmem(512u, 512u, NM_LOAD_ACTION_DONT_CARE));
    assert(!pass_uses_gmem(512u, 512u, NM_LOAD_ACTION_LOAD));
    assert(!pass_uses_gmem(2944u, 1840u, NM_LOAD_ACTION_CLEAR));
    unsetenv("NATIVE_METAL_WS_BLUR_GMEM");
    std::printf("  [PASS] 19_ws_blur_gmem_opt_in_default_off\n");
}

// Test 20: Depth+Color CLEAR -> Draw -> FB-fetch barrier -> END_PASS MUST
// emit CCU_CLEAN_DEPTH + WMW + WFI at submit end AND before a same-batch depth CP_BLIT readback!
void test_depth_color_clear_draw_fbf_end_pass_and_same_batch_blit() {
    auto build_depth_fbf_batch = [](bool with_same_batch_depth_blit, bool with_explicit_barrier) {
        std::vector<NmResourceDescriptor> res = {
            make_tex_res(1, 0x10000000ULL, 128, 128, 512), // Color BGRA8
            make_tex_res(2, 0x10080000ULL, 128, 128, 512), // Depth32F (TILED_6_3, 64KB)
            make_buf_res(3, 0x10100000ULL, 4096ULL),       // VS
            make_buf_res(4, 0x10110000ULL, 4096ULL),       // FS
            make_tex_res(5, 0x10200000ULL, 128, 128, 512), // Blit readback dst (Linear)
        };
        res[1].layout = NM_LAYOUT_TILED_6_3;
        res[1].pixel_format = NM_FMT_DEPTH32_FLOAT;
        NmRenderPassBeginPayload rp = make_sysmem_color_rp(res[0].gpu_addr.va, NM_LOAD_ACTION_CLEAR);
        rp.has_depth_stencil = 1u;
        rp.depth_stencil.va = res[1].gpu_addr.va;
        rp.depth_stencil.size_bytes = 512ULL * 128ULL;
        rp.depth_stencil.width = 128u;
        rp.depth_stencil.height = 128u;
        rp.depth_stencil.stride_bytes = 512u;
        rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
        rp.depth_stencil.layout = NM_LAYOUT_TILED_6_3;
        rp.depth_stencil.load_action = NM_LOAD_ACTION_CLEAR;
        rp.depth_stencil.store_action = NM_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = 1u;
        const NmRenderPipelinePayload pso = make_minimal_pso(res[2].gpu_addr.va, res[3].gpu_addr.va, 1u);
        std::vector<uint8_t> pay(sizeof(rp) + sizeof(pso));
        std::memcpy(pay.data(), &rp, sizeof(rp));
        std::memcpy(pay.data() + sizeof(rp), &pso, sizeof(pso));

        NmCommandRecord bp{};
        bp.opcode = NM_CMD_BEGIN_PASS;
        bp.pass_id = 1u;
        bp.inline_args[0] = 1ULL;
        bp.payload_offset = 0u;
        bp.payload_bytes = static_cast<uint32_t>(sizeof(rp));
        NmCommandRecord bind{};
        bind.opcode = NM_CMD_BIND_RENDER_PIPELINE;
        bind.pass_id = 1u;
        bind.payload_offset = static_cast<uint32_t>(sizeof(rp));
        bind.payload_bytes = static_cast<uint32_t>(sizeof(pso));
        NmCommandRecord draw{};
        draw.opcode = NM_CMD_DRAW_PRIMITIVES;
        draw.pass_id = 1u;
        draw.inline_args[0] = NM_PRIM_TRIANGLE_LIST;
        draw.inline_args[1] = (3ULL << 32);
        draw.inline_args[2] = 1ULL;
        NmCommandRecord fbf{};
        fbf.opcode = NM_CMD_BARRIER;
        fbf.pass_id = 1u;
        fbf.flags = NM_CMD_FLAG_REQUIRES_CACHE_FLUSH | NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
        fbf.inline_args[0] = 1ULL; // fb_fetch_only=1
        fbf.inline_args[1] = 0ULL;
        NmCommandRecord ep{};
        ep.opcode = NM_CMD_END_PASS;
        ep.pass_id = 1u;
        ep.inline_args[0] = 1ULL;

        std::vector<NmCommandRecord> cmds = {bp, bind, draw, fbf, ep};
        std::vector<NmRelocEntry> relocs;
        if (with_same_batch_depth_blit) {
            if (with_explicit_barrier) {
                NmCommandRecord bar{};
                bar.opcode = NM_CMD_BARRIER;
                bar.pass_id = 0u;
                bar.flags = NM_CMD_FLAG_REQUIRES_CACHE_FLUSH | NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
                bar.inline_args[0] = NM_STAGE_DEPTH_STENCIL;
                bar.inline_args[1] = NM_STAGE_BLIT;
                cmds.push_back(bar);
            }

            NmCommandRecord blt{};
            blt.opcode = NM_CMD_BLIT_COPY_TEXTURE;
            blt.inline_args[0] = res[1].gpu_addr.va;
            blt.inline_args[1] = res[4].gpu_addr.va;
            blt.inline_args[2] = 128ULL | (128ULL << 32);
            blt.inline_args[3] = 512ULL | (512ULL << 32);
            blt.inline_args[4] = static_cast<uint64_t>(NM_FMT_R32_FLOAT) |
                                 (static_cast<uint64_t>(NM_FMT_R32_FLOAT) << 16) |
                                 (static_cast<uint64_t>(NM_LAYOUT_TILED_6_3) << 32) |
                                 (static_cast<uint64_t>(NM_LAYOUT_LINEAR) << 48);
            cmds.push_back(blt);
            relocs.push_back({static_cast<uint32_t>(cmds.size() - 1u), 1u, 0ULL, res[1].gpu_addr.va, 1u, 0u});
            relocs.push_back({static_cast<uint32_t>(cmds.size() - 1u), 4u, 0ULL, res[4].gpu_addr.va, 2u, 0u});
        }
        return emit_a740_batch(build_batch_bytes(res, cmds, relocs, pay));
    };

    unsetenv("X1E_DISABLE_SUBMIT_END_LAZY_SYNC");
    // Case 2 (submit-end): MUST emit CCU_CLEAN_DEPTH -> WMW -> WFI after Draw+FBfetch+END_PASS!
    {
        const auto batch = build_depth_fbf_batch(false, false);
        const auto pkts = scan_segment_pkt7(batch.words, batch.segments.back());
        int draw_idx = -1;
        for (size_t i = 0; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_DRAW_INDX_OFFSET) draw_idx = static_cast<int>(i);
        }
        assert(draw_idx >= 0);
        int clean_d = -1, wmw = -1, wfi = -1;
        for (size_t i = static_cast<size_t>(draw_idx) + 1u; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CCU_CLEAN_DEPTH && clean_d < 0) clean_d = (int)i;
            if (clean_d >= 0 && pkts[i].opcode == CP_WAIT_MEM_WRITES && wmw < 0) wmw = (int)i;
            if (wmw >= 0 && pkts[i].opcode == CP_WAIT_FOR_IDLE && wfi < 0) wfi = (int)i;
        }
        assert(clean_d > draw_idx && wmw > clean_d && wfi > wmw);
    }

    // Case 2b (same-batch depth blit, both implicit auto-flush and explicit barrier):
    // MUST emit CCU_CLEAN_DEPTH BEFORE CP_BLIT!
    for (bool explicit_bar : {false, true}) {
        const auto batch = build_depth_fbf_batch(true, explicit_bar);
        const auto pkts = scan_segment_pkt7(batch.words, batch.segments.back());
        int draw_idx = -1, blit_idx = -1;
        for (size_t i = 0; i < pkts.size(); ++i) {
            if (pkts[i].opcode == CP_DRAW_INDX_OFFSET) draw_idx = static_cast<int>(i);
            if (draw_idx >= 0 && pkts[i].opcode == CP_BLIT && blit_idx < 0) blit_idx = static_cast<int>(i);
        }
        assert(draw_idx >= 0 && blit_idx > draw_idx);
        bool found_clean_depth_before_blit = false;
        for (size_t i = static_cast<size_t>(draw_idx) + 1u; i < static_cast<size_t>(blit_idx); ++i) {
            if (pkts[i].opcode == CP_EVENT_WRITE7 && pkts[i].event_id == CCU_CLEAN_DEPTH) {
                found_clean_depth_before_blit = true;
                break;
            }
        }
        assert(found_clean_depth_before_blit);
    }
    std::printf("  [PASS] 20_depth_color_clear_draw_fbf_end_pass_and_same_batch_blit\n");
}

} // namespace

int main() {
    std::printf("=== pm4-a740 submit-end sync & Mode 9 FB-fetch barrier tests ===\n");
    test_single_blit_copy_texture();
    test_two_blit_copy_textures();
    test_single_b2t_and_t2b_a2d();
    test_single_blit_clear_texture();
    test_cp_mem_to_mem_submit_end_sync();
    test_segment_split_before_blit_and_mark_blit_defense();
    test_first_cmd_compute_uche_dirty_and_end_zero();
    test_pure_3d_color_pass_no_spurious_resolve_clean();
    test_mode9_single_prim_mode_raster_order_feedback();
    test_sysmem_clear_barrier_clean_before_invalidate();
    test_rb_to_tpl1_barrier_preserves_uncleaned_domains();
    test_tpl1_dbg_eco_cntl1_x185_default();
    test_nonpass_barrier_preserves_ccu_invalidate();
    test_sysmem_clear_barrier_fb_fetch_invalidates_uche();
    test_pass_coalescing_respects_fb_fetch_single_prim_mode();
    test_sysmem_lazy_flush_scans_relocs_by_cmd_bindless();
    test_mode9_submit_end_lazy_sync_and_escape_hatch();
    test_fb_fetch_barrier_coalesces_adjacent_rb_to_tpl1();
    test_ws_blur_gmem_opt_in_default_off();
    test_depth_color_clear_draw_fbf_end_pass_and_same_batch_blit();
    std::printf("ALL 20 PM4 MODE 9 & FB-FETCH BARRIER TESTS PASSED!\n");
    return 0;
}
