#!/usr/bin/env python3
"""让 DVM 布局检查使用裁剪后的 KC 头部大小，并按条件压缩 __PRELINK_DATA 预留。

默认只生成 DVM kc27-layout.py 的原始布局；仅当构建环境为
X1E_KC_PROFILE=26C62、KERNEL_CONFIG=DEVELOPMENT（或未设置）且 X1E_USB4=1
时，才从 __BOOTDATA 的增长预留 margin 末尾借出少量页给 native kext 的 __DATA：
空的 __PRELINK_DATA 标记从预留末尾下移 X1E_KC_PRELINK_BORROW_PAGES 页
（默认 2 页），其余空段标记保持原位置（__PRELINK_INFO 仍在
reserved_end + 0x4000）。对齐、大小、可用页数和布局格式都严格校验，未知布局拒绝。
"""
import os
import re
import runpy
import sys
from pathlib import Path

PAGE = 0x4000
DEFAULT_BORROW_PAGES = 2
ALL_MARKERS = (
    "__PRELINK_DATA",
    "__PRELINK_INFO",
    "__PLK_TEXT_EXEC",
    "__PLK_DATA_CONST",
    "__PLK_LLVM_COV",
    "__PLK_LINKEDIT",
)
OTHER_MARKERS = ALL_MARKERS[1:]
BORROW_ENV = "X1E_KC_PRELINK_BORROW_PAGES"


class LayoutError(ValueError):
    """布局输入不符合预期或无法安全压缩预留。"""


_BOOT_RE = re.compile(r"(?<![A-Za-z0-9_])a __BOOTDATA (0x[0-9a-fA-F]+);")
_FRESH_LOOP_RE = re.compile(
    r"(?m)^o=(0x[0-9a-fA-F]+); for n in (__PRELINK_DATA(?: __[A-Z0-9_]+)*); "
    r"do a \$n \$o; o=\$\(\(o\+(0x[0-9a-fA-F]+)\)\); done$"
)
_ADJUSTED_LOOP_RE = re.compile(
    r"(?m)^a __PRELINK_DATA (0x[0-9a-fA-F]+); o=(0x[0-9a-fA-F]+); "
    r"for n in (__PRELINK_INFO(?: __[A-Z0-9_]+)*); "
    r"do a \$n \$o; o=\$\(\(o\+(0x[0-9a-fA-F]+)\)\); done$"
)


def compressed_reservation_enabled(env) -> bool:
    """只有 26C62 DEVELOPMENT USB4=1 启用 __PRELINK_DATA 预留压缩。"""
    profile = env.get("X1E_KC_PROFILE", "")
    config = env.get("KERNEL_CONFIG", "DEVELOPMENT") or "DEVELOPMENT"
    return profile == "26C62" and config == "DEVELOPMENT" and env.get("X1E_USB4") == "1"


def borrow_pages_from_env(env) -> int:
    """读取可选借页数覆盖值；默认 2 页，正整数校验在布局函数中完成。"""
    raw = env.get(BORROW_ENV, "").strip()
    if not raw:
        return DEFAULT_BORROW_PAGES
    try:
        value = int(raw, 0)
    except ValueError as exc:
        raise LayoutError(f"{BORROW_ENV}: not an integer: {raw!r}") from exc
    if value < 1:
        raise LayoutError(f"{BORROW_ENV}: must be >= 1, got {value}")
    return value


def _page_value(value: int, label: str) -> int:
    if not isinstance(value, int) or isinstance(value, bool) or value <= 0:
        raise LayoutError(f"{label} must be a positive integer, got {value!r}")
    if value % PAGE:
        raise LayoutError(f"{label} {value:#x} is not {PAGE:#x}-aligned")
    return value


def _marker_sequence(names: str, expected, label: str) -> None:
    actual = tuple(names.split())
    if actual != tuple(expected):
        raise LayoutError(f"{label}: unexpected marker list {actual!r}")


def rewrite_segaddrs(text: str, *, boot_size: int, borrow_pages: int = DEFAULT_BORROW_PAGES,
                     enabled: bool = True) -> str:
    """纯函数：按借页数改写 segaddrs.sh，或原样返回未启用时的文本。

    fresh 布局必须只含一个 `a __BOOTDATA` 和一条从 __PRELINK_DATA 开始的空段循环；
    已改写布局仅在同一 borrow_pages 下幂等接受。任何格式、对齐、大小或页数越界
    都抛出 LayoutError。
    """
    if not enabled:
        return text
    _page_value(boot_size, "__BOOTDATA size")
    if not isinstance(borrow_pages, int) or isinstance(borrow_pages, bool) or borrow_pages < 1:
        raise LayoutError(f"borrow_pages must be a positive integer, got {borrow_pages!r}")
    if len(_BOOT_RE.findall(text)) != 1:
        raise LayoutError("expected exactly one 'a __BOOTDATA <hex>;' placement")
    if len(re.findall(r"(?<![A-Za-z0-9_])__PRELINK_DATA(?![A-Za-z0-9_])", text)) != 1:
        raise LayoutError("expected exactly one __PRELINK_DATA marker")
    boot_place = int(_BOOT_RE.search(text).group(1), 16)
    _page_value(boot_place, "__BOOTDATA placement")
    boot_end = boot_place + boot_size
    if boot_end % PAGE:
        raise LayoutError(f"__BOOTDATA end {boot_end:#x} is not {PAGE:#x}-aligned")

    fresh = list(_FRESH_LOOP_RE.finditer(text))
    adjusted = list(_ADJUSTED_LOOP_RE.finditer(text))
    if len(fresh) + len(adjusted) != 1:
        raise LayoutError("expected exactly one known empty-segment marker loop")

    if fresh:
        match = fresh[0]
        reserved_end = int(match.group(1), 16)
        _page_value(reserved_end, "reserved marker start")
        _marker_sequence(match.group(2), ALL_MARKERS, "empty-segment loop")
        if int(match.group(3), 16) != PAGE:
            raise LayoutError(f"unexpected marker step {match.group(3)}")
        current_marker = reserved_end
        loop_o_expected = reserved_end + PAGE
        replacement_span = match.span()
        rewrite_needed = True
    else:
        match = adjusted[0]
        current_marker = int(match.group(1), 16)
        loop_o = int(match.group(2), 16)
        _page_value(current_marker, "adjusted __PRELINK_DATA")
        _page_value(loop_o, "adjusted marker start")
        _marker_sequence(match.group(3), OTHER_MARKERS, "adjusted empty-segment loop")
        if int(match.group(4), 16) != PAGE:
            raise LayoutError(f"unexpected marker step {match.group(4)}")
        if loop_o < 2 * PAGE:
            raise LayoutError("adjusted marker start leaves no reserved margin")
        reserved_end = loop_o - PAGE
        loop_o_expected = loop_o
        replacement_span = match.span()
        rewrite_needed = False

    if boot_end >= reserved_end:
        raise LayoutError(
            f"__BOOTDATA end {boot_end:#x} leaves no reserved margin before {reserved_end:#x}"
        )
    available_pages = (reserved_end - boot_end) // PAGE
    if borrow_pages > available_pages:
        raise LayoutError(
            f"borrow_pages {borrow_pages} exceeds available reserved pages {available_pages} "
            f"(margin {boot_end:#x}-{reserved_end:#x})"
        )
    marker = reserved_end - borrow_pages * PAGE
    if marker < boot_end or marker % PAGE:
        raise LayoutError(
            f"invalid __PRELINK_DATA marker {marker:#x} for boot end {boot_end:#x}, "
            f"reserved end {reserved_end:#x}"
        )
    if adjusted:
        if current_marker != marker:
            raise LayoutError(
                f"unexpected adjusted __PRELINK_DATA marker {current_marker:#x}, expected {marker:#x}"
            )
        return text
    if marker == current_marker:
        return text

    line = (
        f"a __PRELINK_DATA {marker:#x}; o={loop_o_expected:#x}; "
        f"for n in {' '.join(OTHER_MARKERS)}; do a $n $o; o=$((o+{PAGE:#x})); done"
    )
    return text[:replacement_span[0]] + line + text[replacement_span[1]:]


def main(argv=None):
    argv = list(sys.argv if argv is None else argv)
    dvm = Path(argv.pop(1))
    sys.argv = argv
    sys.path.insert(0, str(dvm / "scripts"))
    import fileset_kc

    class OutputLayout(fileset_kc.Kernelcache):
        def __init__(self, data):
            super().__init__(data)
            # 27.3 vma2（26C60/26C62）的 218 个成员占两页头。kc-build.py 重建一页头，
            # 最终命令超出 0x4000 时会拒绝输出。末端和所有 kext 的占用区间照旧。
            text = next(s for s in self.segments if s["name"] == "__TEXT")
            prelink = next(s for s in self.segments if s["name"] == "__PRELINK_TEXT")
            if text["size"] not in (0x4000, 0x8000) or prelink["va"] != self.base + text["size"]:
                raise ValueError("Unexpected KC header layout")
            prelink["size"] += text["size"] - 0x4000
            prelink["va"] = self.base + 0x4000
            text["size"] = 0x4000

    fileset_kc.Kernelcache = OutputLayout
    args = list(sys.argv)
    write = Path(args[args.index("--write") + 1]) if "--write" in args else None
    kernel_arg = Path(args[2]) if len(args) > 2 and not args[2].startswith("-") else None
    ns = runpy.run_path(str(dvm / "k27/kc27-layout.py"), run_name="__main__")

    env = os.environ
    if write and kernel_arg and compressed_reservation_enabled(env):
        try:
            sizes = ns["kernel_sizes"](kernel_arg)
            if "__BOOTDATA" not in sizes:
                raise LayoutError("kernel has no __BOOTDATA segment")
            borrow_pages = borrow_pages_from_env(env)
            text = write.read_text()
            adjusted = rewrite_segaddrs(
                text, boot_size=sizes["__BOOTDATA"], borrow_pages=borrow_pages, enabled=True
            )
        except LayoutError as exc:
            raise SystemExit(f"kc_layout_x1e: {exc}")
        if adjusted != text:
            write.write_text(adjusted)
        print(f"kc_layout_x1e: borrowed {borrow_pages} page(s) for __PRELINK_DATA")


if __name__ == "__main__":
    main()
