// SPDX-License-Identifier: MIT
// Test only the Yoga-generated emitter. No GPU or user device access.
#define main run_pm4_stock_tests
#include "pm4_a740_test.cpp"
#undef main
int main() {
    constexpr uint64_t gen = 1;
    constexpr uint64_t src = NM_ADRENO740_VA_START + 0x100000ULL;
    constexpr uint64_t dst = NM_ADRENO740_VA_START + 0x300000ULL;
    for (uint32_t mode : {0u, 1u, 2u, 3u}) {
        for (auto layout : {NM_LAYOUT_LINEAR, NM_LAYOUT_UBWC_4}) {
            for (auto fmt : {NM_FMT_RGBA8_UNORM, NM_FMT_BC1_RGBA}) {
                const bool bc = fmt == NM_FMT_BC1_RGBA;
                if (bc && layout == NM_LAYOUT_UBWC_4) continue;
                constexpr unsigned w = 128, h = 64;
                const unsigned dw = (mode & 1u) ? h : w;
                const unsigned dh = (mode & 1u) ? w : h;
                uint32_t srcPitch = w * 4, dstPitch = dw * 4;
                uint64_t srcSize = srcPitch * h, dstSize = dstPitch * dh;
                if (layout == NM_LAYOUT_UBWC_4) {
                    NmA740Ubwc4Layout a{}, b{};
                    assert(nm_a740_compute_ubwc4_layout(w, h, fmt, 1, 1, 1, &a) == NM_EMIT_OK);
                    assert(nm_a740_compute_ubwc4_layout(dw, dh, fmt, 1, 1, 1, &b) == NM_EMIT_OK);
                    srcPitch = a.pixel_pitch;
                    dstPitch = b.pixel_pitch;
                    srcSize = a.total_bo_bytes;
                    dstSize = b.total_bo_bytes;
                }
                std::vector<NmResourceDescriptor> res = {
                    make_res(1, NM_RES_TEXTURE_2D, src, srcSize, gen, fmt, w, h, srcPitch, layout),
                    make_res(2, NM_RES_TEXTURE_2D, dst, dstSize, gen, fmt, dw, dh, dstPitch, layout)
                };
                NmCommandRecord c{};
                c.opcode = NM_CMD_BLIT_COPY_TEXTURE;
                c.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT | (mode << NM_CMD_FLAG_BLIT_ROTATE_SHIFT);
                c.inline_args[0] = src;
                c.inline_args[1] = dst;
                c.inline_args[2] = w | (uint64_t(h) << 32);
                c.inline_args[3] = srcPitch | (uint64_t(dstPitch) << 32);
                c.inline_args[4] = uint64_t(fmt) | (uint64_t(fmt) << 16) | (uint64_t(layout) << 32) | (uint64_t(layout) << 48);
                auto batch = build_batch(gen, {c}, res, {}, {}, {});
                NmPm4SegmentedResult result{};
                const auto status = nm_pm4_a740_emit_batch(batch.data(), batch.size(), gen, nullptr, &result);
                if (bc && mode) {
                    assert(status == NM_EMIT_ERR_UNSUPPORTED_FEATURE);
                    continue;
                }
                assert(status == NM_EMIT_OK);
                std::vector<uint32_t> words(result.words, result.words + result.word_count);
                nm_pm4_a740_result_free(&result);
                auto reg = [&](uint32_t addr) {
                    uint32_t out = 0;
                    assert(::last_reg_value(words, addr, &out));
                    return out;
                };
                assert((reg(REG_A6XX_RB_A2D_BLT_CNTL) & A6XX_RB_A2D_BLT_CNTL_ROTATE__MASK) == mode);
                assert((reg(GRAS_A2D_BLT_CNTL(A7XX, .dword=0u).reg) & A6XX_GRAS_A2D_BLT_CNTL_ROTATE__MASK) == mode);
                const uint32_t dx = dw / (bc ? 4u : 1u) - 1, dy = dh / (bc ? 4u : 1u) - 1;
                const auto right = GRAS_A2D_DEST_BR(A7XX, .x = dx, .y = dy);
                const auto sciss = GRAS_A2D_SCISSOR_BR(A7XX, .x = dx, .y = dy);
                assert(reg(right.reg) == static_cast<uint32_t>(right.value));
                assert(reg(sciss.reg) == static_cast<uint32_t>(sciss.value));
                const auto srcReg = GRAS_A2D_SRC_XMIN(A7XX, .gras_a2d_src_xmin = 0).reg;
                assert(reg(srcReg+1) == ((w / (bc ? 4u : 1u) - 1) << 8));
                assert(reg(srcReg+3) == ((h / (bc ? 4u : 1u) - 1) << 8));
            }
        }
    }
    puts("PASS: A2D 0/90/180/270 on linear and UBWC4; fixed source, rotated destination & scissor; BC1 zero-angle blocks and rejection of BC1 rotation");
}
