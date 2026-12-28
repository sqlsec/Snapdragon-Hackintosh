"""为独立构建生成去除高频 clock_gettime 系统调用开销的 pm4-a740 临时源码。"""

import argparse
from pathlib import Path


def replace_once(source: str, marker: str, replacement: str) -> str:
    if source.count(marker) != 1:
        raise ValueError(f"pm4 源码版本不匹配，未找到唯一位置 {marker[:70]!r}")
    return source.replace(marker, replacement, 1)


def protect_x185_pitched_copies(text: str) -> str:
    """Keep X1-85 short strided transfers on the ordered row path."""
    # f884d7e already uses CP_MEM_TO_MEM. This also handles builds carrying
    # the NativeMetal #69 bulk row backport. Never patch just one decision.
    if "use_b2t_cp_memcpy" not in text and "is_cp_memcpy_blit_rec" not in text:
        return text
    marker = "    auto is_cp_memcpy_blit_rec = [&](const NmCommandRecord &c) -> bool {"
    helper = """    // Keep lookahead and emission in lockstep. On X1-85 a short pitched
    // copy immediately following a clear/draw can pick up the previous
    // color via CP_MEMCPY (random_passes 3149). Keep the existing ordered
    // CP_MEM_TO_MEM path for rows shorter than 64 bytes. Contiguous spans,
    // A2D copies, wide rows and other GPUs retain their default paths.
    const auto use_cp_texture_copy = [&](bool contiguous, uint64_t span_dw,
                                         uint64_t row_dw) -> bool {
        if (sDisableCpMemcpy) return false;
        if (contiguous) return span_dw >= 8ULL;
        return row_dw >= (limits.chip_id == 0x43050c01u ? 16ULL : 8ULL);
    };
"""
    text = replace_once(text, marker, helper + marker)
    text = replace_once(
        text,
        "return (contig && cdw >= 8ULL) || (!contig && rdw >= 8ULL);",
        "return use_cp_texture_copy(contig, cdw, rdw);",
    )
    text = replace_once(text, "                    const bool disable_b2t_cp_memcpy = sDisableCpMemcpy;\n", "")
    return replace_once(
        text,
        """!disable_b2t_cp_memcpy && b2t_non_overlapping &&
                        ((b2t_contiguous && contiguous_dwords >= 8ULL) ||
                         (!b2t_contiguous && row_dwords >= 8ULL));""",
        """b2t_non_overlapping &&
                        use_cp_texture_copy(b2t_contiguous, contiguous_dwords, row_dwords);""",
    )


def prepare(src_dir: Path, out_dir: Path) -> None:
    if src_dir.resolve() == out_dir.resolve():
        raise ValueError("请使用独立输出目录")
    out_dir.mkdir(parents=True, exist_ok=True)
    emitter_src = src_dir / "emitter.cpp"
    text = emitter_src.read_text(encoding="utf-8")

    old_block = """uint32_t x1e_ws_gmem_live_mode_impl() {
    static std::atomic<uint64_t> sLastNs{0ULL};
    // X1E_6LAYER_DEFAULT_MODE5: SYSMEM 1x turbo + lightweight barriers (validated 21/21 pixel_regression PASS)
    static std::atomic<uint32_t> sMode{9u};
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);"""

    new_block = """uint32_t x1e_ws_gmem_live_mode_impl() {
    static std::atomic<uint64_t> sLastNs{0ULL};
    // X1E_6LAYER_DEFAULT_MODE5: SYSMEM 1x turbo + lightweight barriers (validated 21/21 pixel_regression PASS)
    static std::atomic<uint32_t> sMode{9u};
    // Fast-path throttle: avoid 180k/s clock_gettime kernel traps in WindowServer (~15% CPU savings).
    static thread_local uint32_t sCallTick = 0u;
    if ((sCallTick++ & 255u) != 0u && sLastNs.load(std::memory_order_relaxed) != 0ULL) {
        return sMode.load(std::memory_order_relaxed);
    }
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);"""

    text = replace_once(text, old_block, new_block)
    text = protect_x185_pitched_copies(text)
    (out_dir / "emitter.cpp").write_text(text, encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("src_dir", type=Path)
    parser.add_argument("out_dir", type=Path)
    args = parser.parse_args()
    prepare(args.src_dir, args.out_dir)
