"""让 DVM 布局检查使用裁剪后的 KC 头部大小，保留原始文件的成员地址。"""
import runpy
import sys
from pathlib import Path

dvm = Path(sys.argv.pop(1))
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
runpy.run_path(str(dvm / "k27/kc27-layout.py"), run_name="__main__")
