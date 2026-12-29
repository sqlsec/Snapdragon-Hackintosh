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


def lowering_source(text):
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
    static const std::string sYogaRev = sRev + "+x1e-depth2-ordered-mips+loopfmad1";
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


def prepare(source, output):
    if source.resolve() == output.resolve():
        raise ValueError("请使用独立输出目录")
    output.mkdir(parents=True, exist_ok=True)
    for name, transform in (("air_to_nir.cpp", lowering_source),
                            ("air_to_nir_cabi.cpp", cabi_source),
                            ("air_cache.cpp", cache_source),
                            ("mtlb_parser.cpp", parser_source),
                            ("bitcode_reader.cpp", bitcode_reader_source)):
        text = transform((source / name).read_text())
        if name not in ("air_to_nir.cpp", "bitcode_reader.cpp"):
            text = replace_once(text, '#include "air_to_nir/mtlb_parser.hpp"',
                                '#include "air_to_nir/mtlb_parser.hpp"\n#include "X1EAirDigest.hpp"')
        (output / name).write_text(text)
    pipeline = (source / "ir3_pipeline.cpp").read_text()
    pipeline = replace_once(pipeline, "            promote_fp16_subnormal_chains(s);", '''
            // Both FTZ passes widen the runtime divisor. Preserve the local explicit opt-out.
            const char *opt_out = std::getenv("NM_AIR_NO_WIDEN_F16_DIV");
            if (!opt_out || !opt_out[0] || opt_out[0] == '0')
                promote_fp16_subnormal_chains(s);''')
    (output / "ir3_pipeline.cpp").write_text(pipeline)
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
