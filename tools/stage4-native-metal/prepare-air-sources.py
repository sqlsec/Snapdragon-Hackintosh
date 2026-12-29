"""在独立构建目录生成 X1E 的 AIR 编译单元，保留上游源文件和缓存格式。"""

import argparse
from pathlib import Path


def replace_once(text, anchor, replacement):
    if text.count(anchor) != 1:
        raise ValueError(f"AIR 源文件版本不匹配，未找到唯一位置 {anchor[:70]!r}")
    return text.replace(anchor, replacement, 1)


def parser_source(text):
    anchor = "void sha256_bytes(const uint8_t *data, size_t len, uint8_t out[32]) {"
    return replace_once(text, anchor, anchor + """
    if (x1e_air::digest(data, len, nullptr, 0, out))
        return;""")


def cache_source(text):
    # What narrow_simdgroups and memory_tables change must not come from a cache that was written before it.
    for data, size in (("fe->bitcode_ptr", "fe->bitcode_size"), ("req->bitcode_bytes", "req->bitcode_size")):
        hashing = f"nm::air::sha256_bytes({data}, {size}, payload_hash);"
        text = replace_once(text, hashing, hashing + f"""
        if (memmem({data}, {size}, "air.simdgroup.barrier", 21)) payload_hash[0] ^= 1;
        if (memmem({data}, {size}, "air.indirect_buffer", 19)) payload_hash[0] ^= 2;""")
    for digest, header, payload, length in (
        ("file_sha", "file_buf.data()", "payload.data()", "payload.size()"),
        ("calc_sha", "raw_data", "raw_data + 128", "payload_bytes"),
    ):
        original = f"""    std::vector<uint8_t> auth_buf;
    auth_buf.reserve(96 + {length});
    put_bytes(auth_buf, {header}, 96);
    put_bytes(auth_buf, {payload}, {length});
    uint8_t {digest}[32]{{}};
    nm::air::sha256_bytes(auth_buf.data(), auth_buf.size(), {digest});"""
        revised = f"""    uint8_t {digest}[32]{{}};
    if (!x1e_air::digest({header}, 96, {payload}, {length}, {digest}))
        return NM_AIR_CACHE_ERR_IO;"""
        text = replace_once(text, original, revised)
    text = replace_once(
        text,
        """NmAirCacheStatus nm_air_cache_store(const char *cache_dir,
                                    const NmAirCacheKey *key,
                                    const NmAirCompiledShader *shader) {
    if (!cache_dir || !cache_dir[0] || !valid_hex_key(key) || !shader ||
        !shader->ir3_bytes || shader->ir3_byte_count == 0) {
        return NM_AIR_CACHE_ERR_INVALID;
    }""",
        """static NmAirCacheStatus encode_cache_blob(const NmAirCacheKey *key,
                                          const NmAirCompiledShader *shader,
                                          std::vector<uint8_t> &file_buf) {
    if (!valid_hex_key(key) || !shader ||
        !shader->ir3_bytes || shader->ir3_byte_count == 0) {
        return NM_AIR_CACHE_ERR_INVALID;
    }""",
    )
    text = replace_once(
        text,
        """    std::vector<uint8_t> file_buf;
    file_buf.reserve(128 + payload.size());""",
        """    file_buf.clear();
    file_buf.reserve(128 + payload.size());""",
    )
    text = replace_once(
        text,
        """    // Header must be exactly 128 bytes
    if (file_buf.size() != 128) return NM_AIR_CACHE_ERR_INVALID;
    put_bytes(file_buf, payload.data(), payload.size());

    const std::string sub = cache_subdir_path(cache_dir, *key);""",
        """    // Header must be exactly 128 bytes
    if (file_buf.size() != 128) return NM_AIR_CACHE_ERR_INVALID;
    put_bytes(file_buf, payload.data(), payload.size());
    return NM_AIR_CACHE_STORED;
}

NmAirCacheStatus nm_air_cache_encode_blob(const NmAirCacheKey *key,
                                          const NmAirCompiledShader *shader,
                                          uint8_t **out_bytes,
                                          size_t *out_size) {
    if (!out_bytes || !out_size) return NM_AIR_CACHE_ERR_INVALID;
    *out_bytes = nullptr;
    *out_size = 0;
    std::vector<uint8_t> file_buf;
    const NmAirCacheStatus st = encode_cache_blob(key, shader, file_buf);
    if (st != NM_AIR_CACHE_STORED) return st;
    auto *copy = static_cast<uint8_t *>(std::malloc(file_buf.size()));
    if (!copy) return NM_AIR_CACHE_ERR_OOM;
    std::memcpy(copy, file_buf.data(), file_buf.size());
    *out_bytes = copy;
    *out_size = file_buf.size();
    return NM_AIR_CACHE_STORED;
}

NmAirCacheStatus nm_air_cache_store(const char *cache_dir,
                                    const NmAirCacheKey *key,
                                    const NmAirCompiledShader *shader) {
    if (!cache_dir || !cache_dir[0]) {
        return NM_AIR_CACHE_ERR_INVALID;
    }
    std::vector<uint8_t> file_buf;
    const NmAirCacheStatus enc_st = encode_cache_blob(key, shader, file_buf);
    if (enc_st != NM_AIR_CACHE_STORED) return enc_st;

    const std::string sub = cache_subdir_path(cache_dir, *key);""",
    )
    text = replace_once(
        text,
        """    return NM_AIR_CACHE_HIT;
}

NmAirCacheStatus nm_air_cache_load(const char *cache_dir,""",
        """    return NM_AIR_CACHE_HIT;
}

NmAirCacheStatus nm_air_cache_decode_blob(const uint8_t *blob,
                                          size_t blob_size,
                                          uint32_t chip_id,
                                          const NmAirCacheKey *key,
                                          NmAirCompiledShader *out_shader) {
    if (!blob || blob_size < 128 || !valid_hex_key(key) || !out_shader) {
        return NM_AIR_CACHE_ERR_INVALID;
    }
    std::memset(out_shader, 0, sizeof(*out_shader));
    return decode_cache_blob(blob, blob_size, chip_id, key, out_shader);
}

NmAirCacheStatus nm_air_cache_load(const char *cache_dir,""",
    )
    return text


def cache_header_source(text):
    anchor = """NmAirCacheStatus nm_air_cache_store(const char *cache_dir,
                                    const NmAirCacheKey *key,
                                    const NmAirCompiledShader *shader);"""
    addition = """

/* Serialize a compiled IR3 shader + reflection into a self-authenticating .nmir3 blob.
 * On NM_AIR_CACHE_STORED, caller owns *out_bytes and frees it with free(). */
NmAirCacheStatus nm_air_cache_encode_blob(const NmAirCacheKey *key,
                                          const NmAirCompiledShader *shader,
                                          uint8_t **out_bytes,
                                          size_t *out_size);

/* Decode and SHA-256-validate a serialized .nmir3 blob.
 * On NM_AIR_CACHE_HIT, caller owns out_shader and frees it with nm_air_shader_free(). */
NmAirCacheStatus nm_air_cache_decode_blob(const uint8_t *blob,
                                          size_t blob_size,
                                          uint32_t chip_id,
                                          const NmAirCacheKey *key,
                                          NmAirCompiledShader *out_shader);"""
    return replace_once(text, anchor, anchor + addition)


def dynamic_threadgroup_source(text):
    # Keep the fixed stride for ordinary kernels. Only a scoped specialization
    # supplies a layout, and AIR must account for its own static allocations.
    member = "    std::vector<nir_load_const_instr *> dyn_tg_base_lcs_;"
    text = replace_once(text, member, member + "\n    std::vector<uint32_t> dyn_tg_indices_;")
    push = "                        dyn_tg_base_lcs_.push_back(base_lc);"
    text = replace_once(text, push, push + "\n                        dyn_tg_indices_.push_back(arg.location_index);")
    fallback = "        const uint64_t extra_bytes = (dyn_count - 1ULL) * 4096ULL;"
    text = replace_once(text, fallback, """        if (auto *request = x1e_tg::current(); request && entry_.stage == AirStage::Compute) {
            uint32_t offsets[x1e_tg::slots]{}, total = 0;
            if (dyn_count > x1e_tg::slots || dyn_tg_indices_.size() != dyn_count ||
                !x1e_tg::pack(request->layout, static_shared, dyn_tg_indices_.data(),
                              static_cast<uint32_t>(dyn_count), offsets, total)) {
                return fail(NM_AIR_ERR_UNSUPPORTED_OPCODE, "invalid dynamic threadgroup layout");
            }
            for (size_t i = 0; i < dyn_count; ++i)
                dyn_tg_base_lcs_[i]->value[0].u32 = offsets[i];
            b_.shader->info.shared_size = total;
            request->applied = true;
            return true;
        }
""" + fallback)
    return '#include "../X1EThreadgroup.hpp"\n' + text


def compute_mip_writes(text):
    # A740 typed image stores target the descriptor's base level. Dynamic and
    # non-zero LOD stores need one reflected table per direct compute texture.
    text = '#include "../X1EMipWrite.hpp"\n' + text
    member = "    bool uses_buffer_va_table_ = false;"
    text = replace_once(text, member, member + """
    x1e_mip::Layout mipWrites_{};
    uint8_t mipOrder_[x1e_mip::textures]{};""")
    anchor = "        out.status = NM_AIR_OK;\n        out.nir = b_.shader;\n        out.meta = std::move(meta_);\n        return out;\n    }\n\nprivate:"
    text = replace_once(text, anchor, """        for (uint32_t i = 0; i < mipWrites_.count; ++i) {
            NmAirBinding mb{};
            mb.kind = x1e_mip::binding;
            mb.access = NM_AIR_ACCESS_WRITE;
            mb.metal_index = mipOrder_[i];
            mb.desc_set = stage_desc_set();
            mb.desc_slot = mipWrites_.base[mb.metal_index];
            mb.buffer_size = x1e_mip::levels;
            std::snprintf(mb.name, sizeof(mb.name), "%s", "__nm_tex_mip_table");
            meta_.bindings.push_back(mb);
        }

""" + anchor)
    return replace_once(text, "                nir_def *h = make_tex_bindless_handle(tex_ptr);", """
                nir_def *h;
                uint64_t level = 0;
                if (entry_.stage == AirStage::Compute && tex_ptr.kind == PtrKind::Texture &&
                    tex_ptr.desc_slot == 32u + tex_ptr.metal_index &&
                    !(eval_const_u64(lod, level) && level == 0)) {
                    const uint32_t t = tex_ptr.metal_index;
                    if (t >= x1e_mip::textures) {
                        return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "invalid compute mip texture index");
                    }
                    if (!mipWrites_.base[t]) {
                        const uint32_t i = mipWrites_.count;
                        if (!mipWrites_.append(t, x1e_mip::slot(i), x1e_mip::levels)) {
                            return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "invalid compute mip layout");
                        }
                        mipOrder_[i] = static_cast<uint8_t>(t);
                    }
                    meta_.uses_bindless = true;
                    nir_def *mip = nir_umin(&b_, as_u32(lod), nir_imm_int(&b_, x1e_mip::levels - 1));
                    h = make_bindless_handle_dynamic(stage_desc_set(), nir_iadd_imm(&b_, mip, mipWrites_.base[t]));
                    lod = nir_imm_int(&b_, 0);
                } else {
                    h = make_tex_bindless_handle(tex_ptr);
                }""")



def math_intrinsics(text):
    # Shaders of the system use these (sincos and sinpi in Core Image and RealityKit, usub.sat in the local correlation of
    # Metal Performance Shaders). Without them the pipeline fails, which Metal Performance Shaders answers with abort().
    anchor = "        // Contract 7 strict honesty: never silently drop an unsupported intrinsic!"
    return replace_once(text, anchor, """        // Saturating and averaging integers, without the need for a wider type.
        const bool llvm_sat = contains(op, ".sat.") && (starts_with(op, "llvm.uadd.") || starts_with(op, "llvm.usub.") ||
                                                        starts_with(op, "llvm.sadd.") || starts_with(op, "llvm.ssub."));
        if ((llvm_sat || starts_with(op, "air.add_sat.") || starts_with(op, "air.sub_sat.")) && a0() && a1()) {
            nir_def *x = a0(), *y = a1();
            const uint32_t bs = x->bit_size;
            const bool is_signed = llvm_sat ? op[5] == 's' : contains(op, ".s.");
            const bool is_add = contains(op, "add");
            nir_def *r = is_add ? nir_iadd(&b_, x, y) : nir_isub(&b_, x, y);
            if (is_signed) {
                const int64_t top = int64_t((uint64_t(1) << (bs - 1)) - 1);
                nir_def *over = nir_iand(&b_, nir_ixor(&b_, x, r), nir_ixor(&b_, is_add ? y : x, is_add ? r : y));
                nir_def *limit = nir_ixor(&b_, nir_ishr_imm(&b_, x, static_cast<int>(bs - 1)), nir_imm_intN_t(&b_, top, bs));
                out.ssa = nir_bcsel(&b_, nir_ilt(&b_, over, nir_imm_intN_t(&b_, 0, bs)), limit, r);
            } else {
                out.ssa = is_add ? nir_bcsel(&b_, nir_ult(&b_, r, x), nir_imm_intN_t(&b_, -1, bs), r)
                                 : nir_bcsel(&b_, nir_ult(&b_, x, y), nir_imm_intN_t(&b_, 0, bs), r);
            }
            return true;
        }
        if ((starts_with(op, "air.hadd.") || starts_with(op, "air.rhadd.")) && a0() && a1()) {
            nir_def *x = a0(), *y = a1(), *d = nir_ixor(&b_, x, y);
            nir_def *half = contains(op, ".s.") ? nir_ishr_imm(&b_, d, 1) : nir_ushr_imm(&b_, d, 1);
            out.ssa = starts_with(op, "air.rhadd.") ? nir_isub(&b_, nir_ior(&b_, x, y), half)
                                                    : nir_iadd(&b_, nir_iand(&b_, x, y), half);
            return true;
        }
        if (starts_with(op, "air.mul_hi.") && a0() && a1() && a0()->bit_size <= 32) {
            const bool is_signed = contains(op, ".s.");
            nir_def *x = a0(), *y = a1();
            const uint32_t bs = x->bit_size;
            if (bs == 32) {
                out.ssa = is_signed ? nir_imul_high(&b_, x, y) : nir_umul_high(&b_, x, y);
            } else {
                x = is_signed ? nir_i2i32(&b_, x) : nir_u2u32(&b_, x);
                y = is_signed ? nir_i2i32(&b_, y) : nir_u2u32(&b_, y);
                out.ssa = nir_u2uN(&b_, nir_ushr_imm(&b_, nir_imul(&b_, x, y), static_cast<int>(bs)), bs);
            }
            return true;
        }
        if ((starts_with(op, "air.max3.") || starts_with(op, "air.min3.") || starts_with(op, "air.median3.")) &&
            a0() && a1() && a2()) {
            const bool is_signed = contains(op, ".s.");
            auto hi = [&](nir_def *x, nir_def *y) { return is_signed ? nir_imax(&b_, x, y) : nir_umax(&b_, x, y); };
            auto lo = [&](nir_def *x, nir_def *y) { return is_signed ? nir_imin(&b_, x, y) : nir_umin(&b_, x, y); };
            out.ssa = starts_with(op, "air.max3.")   ? hi(hi(a0(), a1()), a2())
                      : starts_with(op, "air.min3.") ? lo(lo(a0(), a1()), a2())
                                                     : hi(lo(a0(), a1()), lo(hi(a0(), a1()), a2()));
            return true;
        }
        if (starts_with(op, "llvm.copysign.") && a0() && a1()) {
            const uint32_t bs = a0()->bit_size;
            const int64_t top = int64_t((uint64_t(1) << (bs - 1)) - 1);
            out.ssa = nir_ior(&b_, nir_iand(&b_, a0(), nir_imm_intN_t(&b_, top, bs)),
                              nir_iand(&b_, a1(), nir_imm_intN_t(&b_, ~top, bs)));
            return true;
        }
        // The sine is the value, the cosine goes through the pointer.
        if (starts_with(op, "air.sincos.") && a0() && args.size() >= 2 && args[1].is_ptr) {
            out.ssa = nir_fsin(&b_, a0());
            AirVal cosine;
            cosine.type_id = inst.type_id;
            cosine.ssa = nir_fcos(&b_, a0());
            return lower_store(args[1].ptr, cosine, a0()->bit_size / 8);
        }
        const bool sinpi = starts_with(op, "air.sinpi."), cospi = starts_with(op, "air.cospi."), tanpi = starts_with(op, "air.tanpi.");
        if ((sinpi || cospi || tanpi) && a0() && a0()->bit_size <= 32) {
            const uint32_t bs = a0()->bit_size;
            nir_def *x = bs == 32 ? a0() : nir_f2f32(&b_, a0());
            // Whole turns go first, while they are exact.
            x = nir_fsub(&b_, x, nir_fmul_imm(&b_, nir_fround_even(&b_, nir_fmul_imm(&b_, x, 0.5)), 2.0));
            nir_def *a = nir_fmul_imm(&b_, x, 3.1415926535897932);
            nir_def *r = sinpi ? nir_fsin(&b_, a) : cospi ? nir_fcos(&b_, a) : nir_fdiv(&b_, nir_fsin(&b_, a), nir_fcos(&b_, a));
            out.ssa = bs == 32 ? r : nir_f2fN(&b_, r, bs);
            return true;
        }
        const bool asinh = starts_with(op, "air.asinh."), acosh = starts_with(op, "air.acosh."), atanh = starts_with(op, "air.atanh.");
        if ((asinh || acosh || atanh) && a0() && a0()->bit_size <= 32) {
            const uint32_t bs = a0()->bit_size;
            nir_def *x = bs == 32 ? a0() : nir_f2f32(&b_, a0());
            nir_def *ax = nir_fabs(&b_, x), *one = nir_imm_float(&b_, 1.0f), *x2 = nir_fmul(&b_, x, x);
            const double ln2 = 0.69314718055994531;
            nir_def *r;
            if (atanh) {
                r = nir_fmul_imm(&b_, nir_flog2(&b_, nir_fdiv(&b_, nir_fadd(&b_, one, x), nir_fsub(&b_, one, x))), 0.5 * ln2);
            } else {
                nir_def *root = asinh ? nir_fsqrt(&b_, nir_fadd(&b_, x2, one))
                                      : nir_fsqrt(&b_, nir_fmul(&b_, nir_fsub(&b_, x, one), nir_fadd(&b_, x, one)));
                nir_def *l = nir_flog2(&b_, nir_fadd(&b_, asinh ? ax : x, root));
                // The square would overflow.
                l = nir_bcsel(&b_, nir_flt(&b_, nir_imm_float(&b_, 1e9f), ax), nir_fadd(&b_, nir_flog2(&b_, ax), one), l);
                r = nir_fmul_imm(&b_, l, ln2);
                if (asinh) r = nir_bcsel(&b_, nir_flt(&b_, x, nir_imm_float(&b_, 0.0f)), nir_fneg(&b_, r), r);
            }
            if (!acosh) {
                // The logarithm of a number close to one loses the digits of a small x.
                static const double sinh_terms[] = {-15.0 / 336, 3.0 / 40, -1.0 / 6, 1}, tanh_terms[] = {1.0 / 7, 1.0 / 5, 1.0 / 3, 1};
                const double *k = asinh ? sinh_terms : tanh_terms;
                nir_def *p = nir_imm_float(&b_, float(k[0]));
                for (int i = 1; i < 4; ++i) p = nir_fmad(&b_, p, x2, nir_imm_float(&b_, float(k[i])));
                r = nir_bcsel(&b_, nir_flt(&b_, ax, nir_imm_float(&b_, 0.125f)), nir_fmul(&b_, x, p), r);
            }
            out.ssa = bs == 32 ? r : nir_f2fN(&b_, r, bs);
            return true;
        }

""" + anchor)


def narrow_simdgroups(text):
    # Kernels that reduce through threadgroup memory in steps of threads_per_simdgroup (half a thousand in Metal Performance
    # Shaders and Core Image) know widths up to 32 and leave out the rest of a wider group without an error. Their lanes only
    # meet at simdgroup barriers, so groups of 32 are correct whatever the width of the wave. Kernels with simd_ functions
    # work across the whole wave and keep its width.
    text = replace_once(text, """        std::unordered_set<const AirFunction *> vis{&entry_fn};
        while (!work.empty()) {
            const AirFunction *fn = work.back();""", """        std::unordered_set<const AirFunction *> vis{&entry_fn};
        bool barrier = false, lanes = false;
        while (!work.empty()) {
            const AirFunction *fn = work.back();""")
    return replace_once(text, """                        func_uses_sgm_ = true;
                        return;
                    }
                    if (!callee->is_declaration && vis.insert(callee).second) {
                        work.push_back(callee);
                    }
                }
            }
        }
""", """                        func_uses_sgm_ = true;
                        return;
                    }
                    barrier |= callee->name == "air.simdgroup.barrier";
                    lanes |= starts_with(callee->name, "air.simd_") || starts_with(callee->name, "air.quad_");
                    if (!callee->is_declaration && vis.insert(callee).second) {
                        work.push_back(callee);
                    }
                }
            }
        }
        func_uses_sgm_ = barrier && !lanes && entry_.stage == AirStage::Compute;
""")


def memory_tables(text):
    # Argument buffers hold GPU addresses and resource ids, whether an encoder or the program itself (DXMT) wrote them. Shaders
    # read them from there: nothing fills the slots that the descriptor table sets aside for them, so what came from those was
    # zero, and ids past 31 failed to compile. Function tables stay as they are, their calls are resolved at compile time.
    text = replace_once(text, "class AirToNirLowerer {\n", """static LoweringOptions with_memory_tables(LoweringOptions opts, const AirEntryPointMeta &entry) {
    bool resources = false, functions = false;
    for (const auto &arg : entry.inputs) {
        if (arg.kind != AirArgKind::ArgumentBuffer) continue;
        for (const auto &f : arg.argbuf_fields) {
            functions |= f.kind == AirArgKind::VisibleFunctionTable;
            resources |= f.kind != AirArgKind::Unknown;
        }
    }
    opts.tier2_argbuf |= resources && !functions;
    return opts;
}

class AirToNirLowerer {
""")
    text = replace_once(text, "entry_(entry), opts_(opts),", "entry_(entry), opts_(with_memory_tables(opts, entry)),")
    text = replace_once(text, "    const LoweringOptions &opts_;\n", "    const LoweringOptions opts_;\n")
    # A texture from a fixed place of the table is the same for the whole wave. Any other may differ from lane to lane.
    text = replace_once(text, "    nir_def *make_tex_bindless_handle(const PointerRef &p) {\n", """    bool varies(const PointerRef &p) {
        if (p.kind != PtrKind::GlobalAddr || !p.global_va) return false;
        nir_instr *pack = nir_def_instr(p.global_va);
        if (pack->type != nir_instr_type_alu || nir_instr_as_alu(pack)->op != nir_op_pack_64_2x32) return true;
        nir_instr *load = nir_def_instr(nir_instr_as_alu(pack)->src[0].src.ssa);
        uint64_t at = 0;
        return load->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(load)->intrinsic != nir_intrinsic_load_ubo ||
               !eval_const_u64(nir_instr_as_intrinsic(load)->src[1].ssa, at);
    }

    nir_def *make_tex_bindless_handle(const PointerRef &p) {
""")
    anchor = "            if (!opts_.bindless) tex->texture_index = rtex_ptr.metal_index;\n"
    text = replace_once(text, anchor, anchor + "            tex->texture_non_uniform = varies(rtex_ptr);\n")
    anchor = "                    tex->sampler_index = smp_ptr.metal_index;\n                }\n"
    text = replace_once(text, anchor, anchor + """                tex->texture_non_uniform = varies(stex_ptr);
                tex->sampler_non_uniform = varies(smp_ptr);
""")
    for call, indices in (("_nir_build_bindless_image_store(&b_, h,", "idx"),
                          ("old_scalar = _nir_build_bindless_image_atomic_swap(", "aidx"),
                          ("old_scalar = _nir_build_bindless_image_atomic(", "aidx")):
        text = replace_once(text, call, f"if (varies(tex_ptr)) {indices}.access = ACCESS_NON_UNIFORM;\n                " + call)
    return text


def lowering_source(text):
    text = memory_tables(text)
    text = math_intrinsics(text)
    text = narrow_simdgroups(text)
    text = compute_mip_writes(text)
    text = dynamic_threadgroup_source(text)
    text = replace_once(text, "            AirArgMeta arg = raw_arg;", """            const bool dynamic = raw_arg.fc_pred_global_val_id != UINT32_MAX ||
                                 raw_arg.location_index_global_val_id != UINT32_MAX ||
                                 raw_arg.array_length_global_val_id != UINT32_MAX;
            AirArgMeta resolved;
            if (dynamic)
                resolved = raw_arg;
            AirArgMeta &arg = resolved;""")
    text = replace_once(text, "const uint32_t vid = fn.arg_value_ids[arg.arg_index];\n"
                        "            const uint32_t tid = fn.arg_type_ids[arg.arg_index];",
                        "const uint32_t vid = fn.arg_value_ids[raw_arg.arg_index];\n"
                        "            const uint32_t tid = fn.arg_type_ids[raw_arg.arg_index];")
    text = replace_once(text, "bind_single_entry_arg(arg, tid, explicit_frag_vars,",
                        "bind_single_entry_arg(dynamic ? resolved : raw_arg, tid, explicit_frag_vars,")
    text = replace_once(text, """        std::string op = name;
        if (starts_with(op, "air.fast_")) {
            op = "air." + op.substr(9);
        }""", """        std::string normalized;
        if (starts_with(name, "air.fast_")) {
            normalized.reserve(name.size() - 5);
            normalized.assign("air.").append(name, 9, std::string::npos);
        }
        const std::string &op = normalized.empty() ? name : normalized;""")
    return replace_once(text, 'std::to_string(arg.arg_index) + " (" + arg.arg_name + ")");',
                        '''std::to_string(arg.arg_index) + " (" + arg.arg_name + ")" +
                                " phase=AIR-entry kind=" + std::to_string(static_cast<unsigned>(arg.kind)) +
                                " type=" + arg.type_name + " addrspace=" + std::to_string(arg.address_space) +
                                " size=" + std::to_string(arg.type_size) + " access=" + std::to_string(arg.access));''')


def cabi_source(text):
    text = replace_once(text, "v59-x1e-ro-tex-unroll4-t2-fp32div+mesa-",
                        "v59-x1e-ro-tex-unroll4-t2-fp32div-mipw-shro+mesa-")
    text = replace_once(
        text,
        """const char *nm_air_compiler_revision(void) {
    const char *no = std::getenv("NM_AIR_NO_WIDEN_F16_DIV");
    if (no && no[0] && no[0] != '0') {
        static const std::string native = std::string(kRevision) + "-nof16div";
        return native.c_str();
    }
    return kRevision;
}""",
        """const char *nm_air_compiler_revision(void) {
    const char *no = std::getenv("NM_AIR_NO_WIDEN_F16_DIV");
    const bool no_f16_div = (no && no[0] && no[0] != '0');
    const char *no_shro_env = std::getenv("X1E_DISABLE_SHARED_RO_ISAM");
    const bool no_shro = (no_shro_env && no_shro_env[0] == '1' && no_shro_env[1] == '\\0');
    if (no_f16_div && no_shro) {
        static const std::string both = std::string(kRevision) + "-nof16div-noshro";
        return both.c_str();
    }
    if (no_f16_div) {
        static const std::string native = std::string(kRevision) + "-nof16div";
        return native.c_str();
    }
    if (no_shro) {
        static const std::string fallback = std::string(kRevision) + "-noshro";
        return fallback.c_str();
    }
    return kRevision;
}""",
    )
    anchor = """    nm::air::AirModule mod;
    if (!nm::air::parse_air_bitcode(bc_ptr, bc_size, mod, err)) {"""
    replacement = """    struct X1EFcCache {
        std::mutex mu;
        std::unordered_map<std::string, std::vector<NmAirFuncConstInfo>> map;
    };
    static X1EFcCache &fc_cache = *new X1EFcCache();
    uint8_t bc_digest[32]{};
    (void)x1e_air::digest(bc_ptr, bc_size, nullptr, 0, bc_digest);
    std::string fc_key;
    fc_key.reserve(32 + sizeof(size_t) + 64);
    fc_key.append(reinterpret_cast<const char *>(bc_digest), 32);
    fc_key.append(reinterpret_cast<const char *>(&bc_size), sizeof(bc_size));
    if (function_name) fc_key.append(function_name);
    {
        std::lock_guard<std::mutex> lk(fc_cache.mu);
        auto it = fc_cache.map.find(fc_key);
        if (it != fc_cache.map.end()) {
            const auto &vec = it->second;
            if (vec.empty()) return NM_AIR_OK;
            auto *cached_arr = static_cast<NmAirFuncConstInfo *>(
                std::calloc(vec.size(), sizeof(NmAirFuncConstInfo)));
            if (!cached_arr) return NM_AIR_ERR_OUT_OF_MEMORY;
            std::memcpy(cached_arr, vec.data(), vec.size() * sizeof(NmAirFuncConstInfo));
            *out_fcs = cached_arr;
            *out_count = static_cast<uint32_t>(vec.size());
            return NM_AIR_OK;
        }
    }

    nm::air::AirModule mod;
    if (!nm::air::parse_air_bitcode(bc_ptr, bc_size, mod, err)) {"""
    text = replace_once(text, anchor, replacement)

    tail_anchor = """    if (mod.func_constants.empty()) {
        return NM_AIR_OK;
    }

    auto *arr = static_cast<NmAirFuncConstInfo *>(
        std::calloc(mod.func_constants.size(), sizeof(NmAirFuncConstInfo)));
    if (!arr) return NM_AIR_ERR_OUT_OF_MEMORY;

    for (size_t i = 0; i < mod.func_constants.size(); ++i) {
        const auto &fc = mod.func_constants[i];
        arr[i].index = fc.index;
        arr[i].type = nm::air::encode_air_fc_type_str(fc.type_name);
        arr[i].required = fc.required ? 1u : 0u;
        arr[i].specialized = 0u;
        std::snprintf(arr[i].name, sizeof(arr[i].name), "%s", fc.user_name.c_str());
    }

    *out_fcs = arr;
    *out_count = static_cast<uint32_t>(mod.func_constants.size());
    return NM_AIR_OK;"""
    tail_replacement = """    std::vector<NmAirFuncConstInfo> built(mod.func_constants.size());
    for (size_t i = 0; i < mod.func_constants.size(); ++i) {
        const auto &fc = mod.func_constants[i];
        built[i].index = fc.index;
        built[i].type = nm::air::encode_air_fc_type_str(fc.type_name);
        built[i].required = fc.required ? 1u : 0u;
        built[i].specialized = 0u;
        std::snprintf(built[i].name, sizeof(built[i].name), "%s", fc.user_name.c_str());
    }
    {
        std::lock_guard<std::mutex> lk(fc_cache.mu);
        if (fc_cache.map.size() >= 512u) fc_cache.map.clear();
        fc_cache.map.emplace(std::move(fc_key), built);
    }
    if (built.empty()) {
        return NM_AIR_OK;
    }

    auto *arr = static_cast<NmAirFuncConstInfo *>(
        std::calloc(built.size(), sizeof(NmAirFuncConstInfo)));
    if (!arr) return NM_AIR_ERR_OUT_OF_MEMORY;
    std::memcpy(arr, built.data(), built.size() * sizeof(NmAirFuncConstInfo));

    *out_fcs = arr;
    *out_count = static_cast<uint32_t>(built.size());
    return NM_AIR_OK;"""
    includes = "#include <mutex>\n#include <unordered_map>\n#include <vector>\n"
    return includes + replace_once(text, tail_anchor, tail_replacement)


def bitcode_reader_source(text):
    fn_anchor = "    bool parse_module_block(unsigned abbrev_w, size_t end_pos, std::string &err) {"
    sw_anchor = """                    case BLK_FUNCTION:
                        return parse_function_block(saw, sub_end, e);
                    default:
                        // PARAMATTR, PARAMATTR_GROUP, VALUE_SYMTAB, METADATA_ATTACHMENT, USELIST
                        return true;"""
    vst_helper = """    bool parse_value_symtab_block(unsigned abbrev_w, size_t end_pos, std::string &err) {
        return walk_block(
            BLK_VALUE_SYMTAB, abbrev_w, end_pos,
            [&](uint32_t, unsigned, size_t, std::string &) { return true; },
            [&](const Record &rec, std::string &) {
                // LLVM Bitcode v1 module VALUE_SYMTAB (LLVMBitCodes.h):
                //   VST_CODE_ENTRY   (1): [valueid, namechar x N] or blob
                //   VST_CODE_FNENTRY (3): [valueid, offset, namechar x N] or blob
                size_t name_start = 0;
                if (rec.code == 1) {
                    if (rec.vals.empty()) return true;
                    name_start = 1;
                } else if (rec.code == 3) {
                    if (rec.vals.size() < 2) return true;
                    name_start = 2;
                } else {
                    return true;
                }
                const uint64_t vid = rec.vals[0];
                if (vid >= mod_.values.size()) return true;
                std::string name;
                if (rec.blob_ptr && rec.blob_len > 0) {
                    name.assign(reinterpret_cast<const char *>(rec.blob_ptr), rec.blob_len);
                } else if (rec.vals.size() > name_start) {
                    name.reserve(rec.vals.size() - name_start);
                    for (size_t i = name_start; i < rec.vals.size(); ++i) {
                        name.push_back(static_cast<char>(rec.vals[i] & 0xFFu));
                    }
                }
                if (name.empty()) return true;
                const AirValueRef &ref = mod_.values[static_cast<size_t>(vid)];
                if (ref.kind == ValueKind::Function && ref.index < mod_.functions.size()) {
                    if (mod_.functions[ref.index].name.empty()) {
                        mod_.functions[ref.index].name = std::move(name);
                    }
                } else if (ref.kind == ValueKind::GlobalVar && ref.index < mod_.globals.size()) {
                    if (mod_.globals[ref.index].name.empty()) {
                        mod_.globals[ref.index].name = std::move(name);
                    }
                }
                return true;
            },
            err);
    }

"""
    sw_repl = """                    case BLK_FUNCTION:
                        return parse_function_block(saw, sub_end, e);
                    case BLK_VALUE_SYMTAB:
                        return parse_value_symtab_block(saw, sub_end, e);
                    default:
                        // PARAMATTR, PARAMATTR_GROUP, METADATA_ATTACHMENT, USELIST
                        return true;"""
    text = replace_once(text, fn_anchor, vst_helper + fn_anchor)
    # FUNC_CODE_DEBUG_LOC is 35. ANGLE's shaders come with debug locations.
    text = replace_once(text, "if (rec.code == 32 || rec.code == 33 ||", "if (rec.code == 32 || rec.code == 33 || rec.code == 35 ||")
    text = replace_once(text, sw_anchor, sw_repl)
    return text


def ir3_pipeline_source(text):
    """Per-SSBO-binding read-only analysis for TPL1 isam.v caching in shared-memory shaders.

    Previously promote_readonly_ssbo_can_reorder() throttled ALL 32-bit read-only SSBO loads to
    scalar (eff_max_comp=1) whenever nir->info.shared_size > 0 or shared memory intrinsics were
    present, stripping TPL1 isam.v L1 caching from strictly read-only `device const` inputs in
    Skia Graphite, WebGPU, and tiled SGEMM compute kernels.

    Replace that blanket throttle with per-binding static write/atomic/barrier safety:
    only keep the shared-memory throttle when X1E_DISABLE_SHARED_RO_ISAM=1 is set, when a
    device-scope SSBO/global barrier or global/unknown-slot write exists, or when the load's
    SSBO binding slot is non-constant or written/atomically-modified anywhere in the shader.
    """
    helper_anchor = "void promote_readonly_ssbo_can_reorder(nir_shader *nir, bool post_unroll = false) {"
    helper_code = """struct X1ERoSsboBindingAnalysis {
    uint64_t written_ssbo_slots = 0ULL;
    bool has_any_write = false;
    bool has_device_barrier = false;
    bool has_global_or_unknown_store = false;
    bool uses_shared_mem = false;
};

static inline bool x1e_disable_shared_ro_isam(const char *env) {
    return env && env[0] == '1' && env[1] == '\\0';
}

static inline bool x1e_shared_ro_ssbo_slot_safe(const X1ERoSsboBindingAnalysis &a,
                                                bool has_const_slot,
                                                uint32_t slot,
                                                bool disable_shared_ro_isam) {
    if (disable_shared_ro_isam) return false;
    if (a.has_device_barrier || a.has_global_or_unknown_store) return false;
    if (!has_const_slot || slot >= 64u) return false;
    return (a.written_ssbo_slots & (1ULL << slot)) == 0ULL;
}

"""
    text = replace_once(text, helper_anchor, helper_code + helper_anchor)

    old_promote_body = """    if (has_any_write &&
        (!allow_disjoint_ro_isam || has_device_barrier || has_global_or_unknown_store)) {
        return;
    }

    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic != nir_intrinsic_load_ssbo) continue;
                const enum gl_access_qualifier acc = nir_intrinsic_access(intr);
                if (!(acc & ACCESS_CAN_REORDER) && ((acc & ACCESS_NON_WRITEABLE) || allow_unwritten_ro_isam)) {
                    if (has_any_write || !(acc & ACCESS_NON_WRITEABLE)) {
                        uint32_t slot = 0u;
                        if (!extract_const_ssbo_slot(intr->src[0], slot) ||
                            (written_ssbo_slots & (1ULL << slot)) != 0ULL) {
                            continue;
                        }
                        uint32_t eff_max_comp = 1u;
                        if (has_env_maxc) {
                            eff_max_comp = max_isam_comp_env;
                        } else if (intr->def.bit_size <= 16u) {
                            eff_max_comp = (allow_fp16_outside_loop || block_is_inside_any_loop(block)) ? 4u : 1u;
                        } else if (intr->def.bit_size == 32u) {
                            if (allow_fp32_noshared && !uses_shared_mem &&
                                fp32_vec4_ro_loads <= fp32_vec4_max_loads) {
                                eff_max_comp = 4u;
                            } else if (post_unroll && allow_fp32_loop_noshared && !uses_shared_mem &&
                                       ((block_is_inside_any_loop(block) && fp32_vec4_ro_loads <= 8u) ||
                                        (allow_fp32_small_vec4 && fp32_vec4_ro_loads <= 2u))) {
                                eff_max_comp = 4u;
                            } else if (allow_wg_inv_isam &&
                                       nir->info.stage == MESA_SHADER_COMPUTE &&
                                       shader_uses_wg_xy &&
                                       !block_is_inside_any_loop(block)) {
                                std::unordered_set<uint64_t> wg_vis;
                                eff_max_comp = def_depends_on_workgroup_xy(intr->src[1].ssa, 1u, wg_vis, 0)
                                    ? (uses_shared_mem ? 1u : fp32_max_comp_env)
                                    : 4u;
                            } else {
                                eff_max_comp = uses_shared_mem ? 1u : fp32_max_comp_env;
                            }
                        } else {
                            eff_max_comp = fp32_max_comp_env;
                        }
                        if (intr->def.num_components > eff_max_comp) {
                            continue;
                        }
                    }
                    nir_intrinsic_set_access(intr, static_cast<enum gl_access_qualifier>(acc | ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER));
                }
            }
        }
    }"""

    new_promote_body = """    if (has_any_write &&
        (!allow_disjoint_ro_isam || has_device_barrier || has_global_or_unknown_store)) {
        return;
    }

    const bool disable_shared_ro_isam =
        x1e_disable_shared_ro_isam(std::getenv("X1E_DISABLE_SHARED_RO_ISAM"));
    const X1ERoSsboBindingAnalysis ro_analysis{
        written_ssbo_slots,
        has_any_write,
        has_device_barrier,
        has_global_or_unknown_store,
        uses_shared_mem,
    };

    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic != nir_intrinsic_load_ssbo) continue;
                const enum gl_access_qualifier acc = nir_intrinsic_access(intr);
                if (!(acc & ACCESS_CAN_REORDER) && ((acc & ACCESS_NON_WRITEABLE) || allow_unwritten_ro_isam)) {
                    if (has_any_write || !(acc & ACCESS_NON_WRITEABLE)) {
                        uint32_t slot = 0u;
                        const bool has_const_slot = extract_const_ssbo_slot(intr->src[0], slot);
                        if (!has_const_slot ||
                            (written_ssbo_slots & (1ULL << slot)) != 0ULL) {
                            continue;
                        }
                        const bool shared_mem_blocks_isam =
                            uses_shared_mem &&
                            !x1e_shared_ro_ssbo_slot_safe(
                                ro_analysis, has_const_slot, slot, disable_shared_ro_isam);
                        uint32_t eff_max_comp = 1u;
                        if (has_env_maxc) {
                            eff_max_comp = max_isam_comp_env;
                        } else if (intr->def.bit_size <= 16u) {
                            eff_max_comp = (allow_fp16_outside_loop || block_is_inside_any_loop(block)) ? 4u : 1u;
                        } else if (intr->def.bit_size == 32u) {
                            if (allow_fp32_noshared && !shared_mem_blocks_isam &&
                                fp32_vec4_ro_loads <= fp32_vec4_max_loads) {
                                eff_max_comp = 4u;
                            } else if (post_unroll && allow_fp32_loop_noshared && !shared_mem_blocks_isam &&
                                       ((block_is_inside_any_loop(block) && fp32_vec4_ro_loads <= 8u) ||
                                        (allow_fp32_small_vec4 && fp32_vec4_ro_loads <= 2u))) {
                                eff_max_comp = 4u;
                            } else if (allow_wg_inv_isam &&
                                       nir->info.stage == MESA_SHADER_COMPUTE &&
                                       shader_uses_wg_xy &&
                                       !block_is_inside_any_loop(block)) {
                                std::unordered_set<uint64_t> wg_vis;
                                eff_max_comp = def_depends_on_workgroup_xy(intr->src[1].ssa, 1u, wg_vis, 0)
                                    ? (shared_mem_blocks_isam ? 1u : fp32_max_comp_env)
                                    : 4u;
                            } else {
                                eff_max_comp = shared_mem_blocks_isam ? 1u : fp32_max_comp_env;
                            }
                        } else {
                            eff_max_comp = fp32_max_comp_env;
                        }
                        if (intr->def.num_components > eff_max_comp) {
                            continue;
                        }
                    }
                    nir_intrinsic_set_access(intr, static_cast<enum gl_access_qualifier>(acc | ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER));
                }
            }
        }
    }"""

    return replace_once(text, old_promote_body, new_promote_body)


def prepare(source, output):
    if source.resolve() == output.resolve():
        raise ValueError("请使用独立输出目录")
    output.mkdir(parents=True, exist_ok=True)
    for name, transform in (("air_to_nir.cpp", lowering_source),
                            ("air_to_nir_cabi.cpp", cabi_source),
                            ("air_cache.cpp", cache_source),
                            ("mtlb_parser.cpp", parser_source),
                            ("bitcode_reader.cpp", bitcode_reader_source),
                            ("ir3_pipeline.cpp", ir3_pipeline_source)):
        text = transform((source / name).read_text())
        if name not in ("air_to_nir.cpp", "bitcode_reader.cpp", "ir3_pipeline.cpp"):
            text = replace_once(text, '#include "air_to_nir/mtlb_parser.hpp"',
                                '#include "air_to_nir/mtlb_parser.hpp"\n#include "X1EAirDigest.hpp"')
        (output / name).write_text(text)
    header_in = source.parent / "include" / "air_to_nir" / "air_cache_cabi.h"
    if header_in.is_file():
        header_out = output / "air_to_nir" / "air_cache_cabi.h"
        header_out.parent.mkdir(parents=True, exist_ok=True)
        header_out.write_text(cache_header_source(header_in.read_text()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    prepare(args.source, args.output)
