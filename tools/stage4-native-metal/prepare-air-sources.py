"""在独立构建目录生成 X1E 的 AIR 编译单元，保留上游源文件和缓存格式。"""

import argparse
import hashlib
import io
import subprocess
import tarfile
import tempfile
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
    for marker in ("file_buf.data(), 96, payload.data(), payload.size(), file_sha",
                   "raw_data, 96, raw_data + 128, payload_bytes, calc_sha"):
        text = replace_once(text, "nm::air::sha256_bytes_two_part(" + marker + ")",
                            "x1e_air::digest(" + marker + ")")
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

    const bool metal_sandbox = is_metal_sandbox_cache_dir(cache_dir);""",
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

    const bool metal_sandbox = is_metal_sandbox_cache_dir(cache_dir);""",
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
    begin = "        if (dyn_count >= 2ULL && opts_.bindless && entry_.stage == AirStage::Compute) {"
    assert text.count(begin) == 1 and text.count(fallback) == 1
    offset_table = text[text.index(begin):text.index(fallback)]
    assert "256u + k * 4u" in offset_table
    text = replace_once(text, offset_table, "")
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
    text = dynamic_threadgroup_source(text)
    # Only compute encoders initialize slot 31 in the local descriptor contract.
    guard = "        if ((p.kind == PtrKind::DeviceBuffer || p.kind == PtrKind::ConstantBuffer ||"
    assert text.count(guard) == 2
    text = text.replace(guard, guard.replace("if ((", "if (entry_.stage == AirStage::Compute && ("))
    # Yoga binds descriptors by fixed slots. Densified scalar slots, inline ST6 UBOS
    # and TP-pointer promotion also require the newer PM4 and frontend wiring.
    for feature in ("can_compact_bindless_slots", "can_promote_argbuf_tp_in_stage", "can_use_direct_st6_ubo"):
        anchor = "    bool " + feature + "() const {"
        text = replace_once(text, anchor, anchor + "\n        return false; // X1E fixed descriptor contract")
    # Keep the upstream three-pass binding. Avoid copying unchanged metadata.
    text = replace_once(text, "            AirArgMeta arg;", "            const AirArgMeta *arg;")
    text = replace_once(text, "        std::vector<ResolvedEntryArg> resolved_args;", """
        std::vector<AirArgMeta> changed;
        changed.reserve(entry_.inputs.size());
        std::vector<ResolvedEntryArg> resolved_args;""")
    text = replace_once(text, "            AirArgMeta arg = raw_arg;", """            const bool needs_copy =
                raw_arg.fc_pred_global_val_id != UINT32_MAX ||
                raw_arg.location_index_global_val_id != UINT32_MAX ||
                raw_arg.array_length_global_val_id != UINT32_MAX ||
                (raw_arg.kind == AirArgKind::Buffer && raw_arg.address_space == 2 &&
                 !(raw_arg.access & NM_AIR_ACCESS_WRITE) && raw_arg.buffer_size == 0u);
            if (needs_copy) changed.push_back(raw_arg);
            const AirArgMeta &arg = needs_copy ? changed.back() : raw_arg;""")
    first = text.index("            if (arg.fc_pred_global_val_id", text.index("const bool needs_copy ="))
    last = text.index("            uint8_t pass = 0u;", first)
    span = text[first:last]
    for field in ("unused", "location_index", "has_location_index", "array_length", "buffer_size"):
        span = span.replace("arg." + field + " = ", "changed.back()." + field + " = ")
    text = text[:first] + span + text[last:]
    text = replace_once(text, "ResolvedEntryArg{std::move(arg), vid, tid, pass}",
                        "ResolvedEntryArg{&arg, vid, tid, pass}")
    text = replace_once(text, "bind_single_entry_arg(ra.arg, ra.tid,", "bind_single_entry_arg(*ra.arg, ra.tid,")
    assert "std::string normalized;" in text and "phase=AIR-entry" in text
    return text


def cabi_source(text):
    assert "fc_cache.map.size() >= 512u" in text
    return replace_once(text, "    return sRev.c_str();", """
    static const std::string sYogaRev = sRev + "+x1e-air349-memtable-simd32-shortloops1";
    return sYogaRev.c_str();""")


def bitcode_reader_source(text):
    # AIR 349bfcf already dispatches the module-level symbol table, but
    # its reader accepts only inline name bytes. Keep the Yoga parser for
    # both inline and blob names without adding a duplicate switch case.
    if text.count("case BLK_VALUE_SYMTAB:") != 1 or "return parse_value_symtab_block(saw, sub_end, e);" not in text:
        raise ValueError("AIR import lacks the module-level value symbol table parser")
    start = text.index("    bool parse_value_symtab_block(")
    end = text.index("    bool parse_module_block(", start)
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
    return text[:start] + vst_helper + text[end:]


# Use the same static transport, PM4 and frontend as the mainline build. Only
# AIR compilation inputs come from this independent, immutable source revision.
AIR_REV = "349bfcfeed21fd55cd4c430c852b0ff76539a725"


def stage_air(source, scratch):
    tools = Path(__file__).resolve().parent
    # On the builder the two files are copied next to this script, independently
    # of any stale files under the shared prepare-sources patches directory.
    patches = tools if (tools / "NativeMetal-air-x185.patch").is_file() else tools / "patches"
    archive = subprocess.check_output(
        ["git", "-C", str(source.parents[2]), "archive", "--format=tar", AIR_REV, "--",
         "cpp/air-to-nir/include", "cpp/air-to-nir/src"])
    with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
        for member in tar:
            if member.isdir():
                continue
            path = scratch / member.name
            if not member.isfile() or not path.resolve().is_relative_to(scratch.resolve()):
                raise ValueError("Unexpected AIR archive entry")
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(tar.extractfile(member).read())
    subprocess.run(["git", "-c", "core.autocrlf=false", "apply", "--whitespace=nowarn", str(patches / "NativeMetal-air-x185.patch")],
                   cwd=scratch, check=True)
    expected = dict(line.split("  ", 1)[::-1] for line in (patches / "NativeMetal-x185.sha256").read_text().splitlines())
    actual = {p.relative_to(scratch).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
              for p in scratch.rglob("*") if p.is_file()}
    if not expected or expected != actual:
        raise ValueError("AIR source digest mismatch")
    return scratch / "cpp/air-to-nir"


def pipeline_source(text, main):
    # Reuse the exact short-loop passes staged by prepare-sources. Keep the
    # X1-85 instruction budget check ahead of the actual unroll operation.
    first = main.index("bool canonicalize_first_iteration_loops(nir_shader *nir) {")
    end = main.index("bool run_frontend_nir_passes(", first)
    anchor = "bool run_frontend_nir_passes("
    text = replace_once(text, anchor, main[first:end] + anchor)
    text = replace_once(text, "        ir3_nir_cap_icache_loop_unroll(nir);", """        progress |= canonicalize_first_iteration_loops(nir);
        unroll_short_loops_over_local_arrays(nir);
        ir3_nir_cap_icache_loop_unroll(nir);""")
    return replace_once(text, "            promote_fp16_subnormal_chains(s);", """
            // Both FTZ passes widen the runtime divisor. Preserve the local explicit opt-out.
            const char *opt_out = std::getenv("NM_AIR_NO_WIDEN_F16_DIV");
            if (!opt_out || !opt_out[0] || opt_out[0] == '0')
                promote_fp16_subnormal_chains(s);""")


def prepare(source, output):
    if source.resolve() == output.resolve():
        raise ValueError("请使用独立输出目录")
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as work:
        air = stage_air(source.resolve(), Path(work))
        for name, transform in (("air_to_nir.cpp", lowering_source),
                                ("air_to_nir_cabi.cpp", cabi_source),
                                ("air_cache.cpp", cache_source),
                                ("mtlb_parser.cpp", parser_source),
                                ("bitcode_reader.cpp", bitcode_reader_source)):
            text = transform((air / "src" / name).read_text())
            if name not in ("air_to_nir.cpp", "bitcode_reader.cpp"):
                text = replace_once(text, '#include "air_to_nir/mtlb_parser.hpp"',
                                    '#include "air_to_nir/mtlb_parser.hpp"\n#include "X1EAirDigest.hpp"')
            (output / name).write_text(text)
        for name in ("air_metadata.cpp", "air_imageblock.inc", "air_to_nir_internal.hpp"):
            (output / name).write_bytes((air / "src" / name).read_bytes())
        pipeline = pipeline_source((air / "src/ir3_pipeline.cpp").read_text(), (source / "ir3_pipeline.cpp").read_text())
        (output / "ir3_pipeline.cpp").write_text(pipeline)
        headers = output / "air_to_nir"
        headers.mkdir(exist_ok=True)
        for header in (air / "include/air_to_nir").iterdir():
            text = header.read_text()
            if header.name == "air_cache_cabi.h":
                text = cache_header_source(text)
            elif header.name == "air_to_nir.hpp":
                # Match the Yoga compile budget for HEIC preview.
                text = replace_once(text, "kIr3PostFinalizeBlockDefLimit = 67108864ull;",
                                    "kIr3PostFinalizeBlockDefLimit = 50331648ull;")
            (headers / header.name).write_text(text)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    prepare(args.source, args.output)
