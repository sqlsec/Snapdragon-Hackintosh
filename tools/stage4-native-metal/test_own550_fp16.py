#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Unit tests for promoting non-IOSurface RGB10A8_2P_XR10 (550) textures to RGBA16Float + dual-SDS."""

import importlib.util
from pathlib import Path
import sys


NM_FMT_NONE = 0
NM_FMT_BGRA8_UNORM = 80
NM_FMT_BGR10A2_UNORM = 94
NM_FMT_RGBA16_FLOAT = 115


def load_prepare_frontend():
    path = Path(__file__).resolve().parent / "prepare-frontend.py"
    spec = importlib.util.spec_from_file_location("prepare_frontend", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def select_draw_mrt_binding(
    pso_mrts,
    fmt550_mask,
    att_fmts,
    has_primary_sds=True,
    has_fp16_sds=True,
    has_dynamic_sample_mask_override=False,
):
    """Mirror the C++ MRT format-sync and dual-SDS selection state machine."""
    mismatch = any(
        att_fmts[i] != 0 and pso_mrts[i] != NM_FMT_NONE and att_fmts[i] != pso_mrts[i]
        for i in range(8)
    )
    if not mismatch:
        use_primary = (not has_dynamic_sample_mask_override) and has_primary_sds
        return ("primary_sds" if use_primary else "inline"), list(pso_mrts)

    eff = list(pso_mrts)
    matches_fp16_variant = fmt550_mask != 0
    for i in range(8):
        if att_fmts[i] != 0 and eff[i] != NM_FMT_NONE:
            eff[i] = att_fmts[i]
        exp_fp16 = NM_FMT_RGBA16_FLOAT if (fmt550_mask & (1 << i)) else pso_mrts[i]
        if eff[i] != exp_fp16:
            matches_fp16_variant = False

    if (not has_dynamic_sample_mask_override) and matches_fp16_variant and has_fp16_sds:
        return "fp16_sds", eff
    return "inline", eff


def build_synthetic_frontend(with_gl_flag=False):
    gl_line = "    BOOL _openGLModeEnabled;\n" if with_gl_flag else ""
    return """
static inline BOOL nm_v2_get_format_block_info(uint16_t fmt, NMV2FormatBlockInfo *out) { return YES; }

@interface NMV2RenderPipelineState : NMV2Object {
@public
    NMV2StateSegmentSlab *_sdsSlab;      // nm04a Pillar 2: pre-compiled CP_SET_DRAW_STATE group 0 BO
""" + gl_line + """    uint64_t _sdsVa;
    uint64_t _sdsEpoch;                  // #912 P1-4: matches NMV2DeviceState::_smallBufEpochAtomic
    uint32_t _sdsDwords;
}
@end

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange
                                        swizzle:(MTLTextureSwizzleChannels)swizzle {
    NmV2Device *dev = nm_v2_dev_ptr(_device, _backendBox);
    return nil;
}

- (id<MTLTexture>)_newHeapTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                 explicitOffset:(NSUInteger)explicitOff
                              hasExplicitOffset:(BOOL)hasExplicit
                                           ubwc:(BOOL)wantUbwc {
    NmV2Device *dev = nm_v2_dev_ptr(_device, _backendBox);
    if (!dev || !desc || desc.width == 0 || desc.height == 0 || _res.token_id == 0) return nil;
    return nil;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    NMV2DeviceState *st = nm_v2_state(self);
    if (!st || !st->_dev || !desc || desc.width == 0 || desc.height == 0) {
        nm_v2_log_nil_tex("newTextureWithDescriptor:", "invalid_dev_or_desc", desc, 0, 0);
        return nil;
    }
    return nil;
}

- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc {
    if (!desc || desc.width == 0 || desc.height == 0) {
        return MTLSizeAndAlign{ 0, 256u };
    }
    return MTLSizeAndAlign{ 64u, 256u };
}

- (void)draw {
    NmV2DrawBundle bnd{};
    NmV2RenderPipelineDesc pipeDesc{};
    if (_pipelineStateDirty) {
        bnd.mrt_ext = _pipeline->_hasMrtExt ? &_pipeline->_mrtExt : nullptr;
        bnd.linkage_ext = _pipeline->_hasLinkageExt ? &_pipeline->_linkageExt : nullptr;
        bnd.ext2 = _pipeline->_hasExt2 ? &_pipeline->_ext2 : nullptr;
        bnd.vs_pvt_id = vsPvt.token_id;
        bnd.vs_pvt_gen = vsPvt.token_generation;
        bnd.vs_pvt_kind = vsPvt.token_kind;
        bnd.vs_pvt_flags = vsPvt.token_flags;
        bnd.fs_pvt_id = fsPvt.token_id;
        bnd.fs_pvt_gen = fsPvt.token_generation;
        bnd.fs_pvt_kind = fsPvt.token_kind;
        bnd.fs_pvt_flags = fsPvt.token_flags;
        if (!hasDynamicSampleMaskOverride &&
            _pipeline->_sdsSlab && _pipeline->_sdsVa != 0ULL && _pipeline->_sdsDwords > 0u) {
            NMV2DeviceState *sdsDevSt = nm_v2_state(_cmdBuf->_device);
            if (sdsDevSt != nil &&
                _pipeline->_sdsEpoch == sdsDevSt->_smallBufEpochAtomic.load(std::memory_order_acquire)) {
                nm_v2_cb_retain_fast(_cmdBuf, _pipeline->_sdsSlab);
                bnd.sds_va = _pipeline->_sdsVa;
                bnd.sds_dwords = _pipeline->_sdsDwords;
                bnd.sds_bo_id = _pipeline->_sdsSlab->_res.token_id;
                bnd.sds_bo_gen = _pipeline->_sdsSlab->_res.token_generation;
                bnd.sds_bo_kind = _pipeline->_sdsSlab->_res.token_kind;
                bnd.sds_bo_flags = _pipeline->_sdsSlab->_res.token_flags;
            }
        }
    }
}

- (id)newPso {
    if (!sDisableSds) {
        if (1) {
            if (1) {
                pso->_sdsSlab = sdsSlab;
                pso->_sdsVa = sdsVa;
                pso->_sdsDwords = sdsWritten;
                pso->_sdsEpoch = sdsSlab->_epoch;
            }
        }
    }
    return nm_v2_publish_pipeline(st, cacheKey, pso);
}
"""


def main() -> int:
    mod = load_prepare_frontend()
    assert hasattr(mod, "promote_non_iosurface_xr10_550"), "missing promote_non_iosurface_xr10_550()"

    for with_gl_flag in (False, True):
        out = mod.promote_non_iosurface_xr10_550(build_synthetic_frontend(with_gl_flag=with_gl_flag))
        for needle in (
            "nm_v2_should_promote_own550",
            "X1E_DISABLE_OWN550_FP16",
            "MTLPixelFormatRGBA16Float",
            "_sdsSlabFp16",
            "_fmt550MrtMask",
            "mrtExtOverride",
            "useFp16Sds",
        ):
            assert needle in out, f"missing expected symbol {needle} (with_gl_flag={with_gl_flag})"

    # 1. Single-MRT 550 PSO -> 'b3a8' swapchain IOSurface (BGR10A2): stays on primary SDS
    pso550 = [NM_FMT_BGR10A2_UNORM] + [NM_FMT_NONE] * 7
    att_swapchain = [NM_FMT_BGR10A2_UNORM] + [0] * 7
    mode, eff = select_draw_mrt_binding(pso550, 0x1, att_swapchain)
    assert mode == "primary_sds" and eff[0] == NM_FMT_BGR10A2_UNORM

    # 2. Same 550 PSO -> owned/MTLHeap 550 texture (promoted RGBA16Float): selects FP16 SDS
    att_owned_fp16 = [NM_FMT_RGBA16_FLOAT] + [0] * 7
    mode, eff = select_draw_mrt_binding(pso550, 0x1, att_owned_fp16)
    assert mode == "fp16_sds" and eff[0] == NM_FMT_RGBA16_FLOAT

    # 3. Multi-MRT 550 PSO with mixed swapchain (MRT0 BGR10A2) + owned (MRT1 RGBA16Float):
    #    must NOT use either SDS; falls back cleanly to inline SP_PS_MRT_REG emit.
    pso_mrt2 = [NM_FMT_BGR10A2_UNORM, NM_FMT_BGR10A2_UNORM] + [NM_FMT_NONE] * 6
    att_mixed = [NM_FMT_BGR10A2_UNORM, NM_FMT_RGBA16_FLOAT] + [0] * 6
    mode, eff = select_draw_mrt_binding(pso_mrt2, 0x3, att_mixed)
    assert mode == "inline" and eff[0] == NM_FMT_BGR10A2_UNORM and eff[1] == NM_FMT_RGBA16_FLOAT

    # 4. Multi-MRT 550 PSO where both MRT0 and MRT1 are promoted owned/heap 550: selects FP16 SDS
    att_both_fp16 = [NM_FMT_RGBA16_FLOAT, NM_FMT_RGBA16_FLOAT] + [0] * 6
    mode, eff = select_draw_mrt_binding(pso_mrt2, 0x3, att_both_fp16)
    assert mode == "fp16_sds" and eff[0] == NM_FMT_RGBA16_FLOAT and eff[1] == NM_FMT_RGBA16_FLOAT

    # 5. Ordinary BGRA8 PSO: completely untouched primary SDS
    pso_bgra = [NM_FMT_BGRA8_UNORM] + [NM_FMT_NONE] * 7
    att_bgra = [NM_FMT_BGRA8_UNORM] + [0] * 7
    mode, eff = select_draw_mrt_binding(pso_bgra, 0x0, att_bgra)
    assert mode == "primary_sds" and eff[0] == NM_FMT_BGRA8_UNORM

    # 6. Dynamic sample-mask override (from upgrade_gl_bgfx_compat): bypass both primary & FP16 SDS
    mode, eff = select_draw_mrt_binding(pso550, 0x1, att_owned_fp16, has_dynamic_sample_mask_override=True)
    assert mode == "inline" and eff[0] == NM_FMT_RGBA16_FLOAT
    mode, eff = select_draw_mrt_binding(pso550, 0x1, att_swapchain, has_dynamic_sample_mask_override=True)
    assert mode == "inline" and eff[0] == NM_FMT_BGR10A2_UNORM

    print("test_own550_fp16: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
