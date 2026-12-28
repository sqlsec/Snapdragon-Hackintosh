# SPDX-License-Identifier: BSD-2-Clause-Patent
"""python3 test_pitched_copy.py [path/to/NativeMetal/cpp/pm4-a740/src/emitter.cpp]"""
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile

protect = runpy.run_path(str(Path(__file__).with_name("prepare-pm4-sources.py")))["protect_x185_pitched_copies"]

# In the pinned backend the copy is already ordered. Mixed versions must
# either transform both the lookahead and the packet writer, or stop.
ordered = "writer.emit_pkt7(CP_MEM_TO_MEM, pkt, 5);"
assert protect(ordered) == ordered
sample = """    auto is_cp_memcpy_blit_rec = [&](const NmCommandRecord &c) -> bool {
            return (contig && cdw >= 8ULL) || (!contig && rdw >= 8ULL);
    };
                    const bool disable_b2t_cp_memcpy = sDisableCpMemcpy;
                    const bool use_b2t_cp_memcpy =
                        !disable_b2t_cp_memcpy && b2t_non_overlapping &&
                        ((b2t_contiguous && contiguous_dwords >= 8ULL) ||
                         (!b2t_contiguous && row_dwords >= 8ULL));
"""
for bad in [sample.replace("rdw >= 8", "rdw >= 16"), sample.replace("row_dwords >=", "row_dwords >"), sample * 2]:
    try:
        protect(bad)
    except ValueError:
        continue
    raise AssertionError("unexpected or partial conversion")

converted = protect(sample)
assert "return use_cp_texture_copy(contig, cdw, rdw);" in converted
assert "b2t_non_overlapping &&" in converted
assert "use_cp_texture_copy(b2t_contiguous, contiguous_dwords, row_dwords);" in converted
selector = converted[converted.index("const auto use_cp_texture_copy"):converted.index("    auto is_cp_memcpy")]
if len(sys.argv) > 1:
    source = Path(sys.argv[1]).read_text(encoding="utf-8")
    result = protect(source)
    if "use_b2t_cp_memcpy" in source:
        assert selector in result and result.count("use_cp_texture_copy(") == 2
    else:
        assert result == source and "CP_MEM_TO_MEM" in source

with tempfile.TemporaryDirectory() as scratch:
    folder = Path(scratch)
    (folder / "selector.inc").write_text(selector, encoding="utf-8")
    source = folder / "check.cpp"
    source.write_text("""
#include <cassert>
#include <initializer_list>
#include <cstdint>
int main() {
    struct { unsigned chip_id; } limits;
    for (bool x185 : {false, true}) {
        limits.chip_id = x185 ? 0x43050c01u : 0x43050a01u;
        for (bool sDisableCpMemcpy : {false, true}) {
#include "selector.inc"
            for (unsigned row = 0; row <= 128; ++row) {
                for (unsigned span = 0; span <= 129; ++span) {
                    assert(use_cp_texture_copy(true, span, row) == (!sDisableCpMemcpy && span >= 8));
                    assert(use_cp_texture_copy(false, span, row) ==
                           (!sDisableCpMemcpy && row * 4 >= (x185 ? 64 : 32)));
                }
            }
        }
    }
}
""", encoding="utf-8")
    exe = folder / ("check.exe" if os.name == "nt" else "check")
    subprocess.run([os.getenv("CXX", "clang++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS 134160 selector checks and paired conversion")
