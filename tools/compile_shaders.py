#!/usr/bin/env python3
"""把 Vulkan 版 GLSL 着色器离线编译成 SPIR-V。

约定：
  - 源文件放在 shader/vk/（按扩展名区分阶段：.vert/.frag/.comp 等）
  - 产物写到 shader/spv/，保持与源目录相同的相对路径，文件名追加 .spv
    （如 skeleton.vert -> skeleton.vert.spv，避免同名的 .vert/.frag 互相覆盖）
  - 当前的 OpenGL 着色器仍在 shader/ 下，不使用本脚本（它们是 GL 风格 GLSL）

用法：
  python tools/compile_shaders.py                # 增量编译 shader/vk/ -> shader/spv/
  python tools/compile_shaders.py --force        # 忽略时间戳全量重编
  python tools/compile_shaders.py --release      # 额外开启 glslc -O 优化
  python tools/compile_shaders.py --shader-dir shader/vk --out-dir shader/spv

被 PropertySheet*.props 的 PreBuildEvent 调用：shader/vk/ 不存在或为空时
直接跳过并返回 0，所以只有 OpenGL 着色器的阶段不受影响。
"""

from __future__ import annotations

import argparse
import glob
import os
import shutil
import subprocess
import sys
from pathlib import Path

try:
    sys.stdout.reconfigure(encoding="utf-8")
except Exception:
    pass

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_SRC_DIR = REPO_ROOT / "shader" / "vk"
DEFAULT_OUT_DIR = REPO_ROOT / "shader" / "spv"

# 识别为着色器源文件的扩展名（与 glslc 的默认阶段推断一致）
SHADER_EXTS = (".vert", ".frag", ".comp", ".geom", ".tesc", ".tese",
               ".rgen", ".rchit", ".rmiss", ".rahit", ".rcall",
               ".mesh", ".task")
# 支持 #include 的 GLSL 头文件不单独编译
INCLUDE_EXTS = (".glsl", ".h", ".inc")


def find_glslc(explicit: str | None) -> Path | None:
    """按优先级查找 glslc：--glslc > 环境变量 GLSLC > VULKAN_SDK > PATH > 常见安装目录。"""
    if explicit:
        p = Path(explicit)
        return p if p.is_file() else None

    env_glslc = os.environ.get("GLSLC")
    if env_glslc and Path(env_glslc).is_file():
        return Path(env_glslc)

    sdk = os.environ.get("VULKAN_SDK")
    if sdk:
        cand = Path(sdk) / "Bin" / "glslc.exe"
        if cand.is_file():
            return cand

    found = shutil.which("glslc")
    if found:
        return Path(found)

    # 兜底：扫描常见 SDK 安装位置，优先取版本号最大的
    for pattern in (r"C:\VulkanSDK\*\Bin\glslc.exe", r"D:\VulkanSDK\*\Bin\glslc.exe"):
        matches = sorted(glob.glob(pattern), reverse=True)
        for m in matches:
            if Path(m).is_file():
                return Path(m)
    return None


def collect_sources(src_dir: Path) -> list[Path]:
    if not src_dir.is_dir():
        return []
    files: list[Path] = []
    for p in src_dir.rglob("*"):
        if p.is_file() and p.suffix.lower() in SHADER_EXTS:
            files.append(p)
    return sorted(files)


def _latest_header_mtime(src: Path, src_root: Path) -> float:
    """返回 src 可能 #include 的头文件（同目录 / 源根 / common 下 .glsl/.h/.inc）的最新 mtime。"""
    latest = 0.0
    dirs = {src.parent, src_root, src_root / "common"}
    for d in dirs:
        if not d.is_dir():
            continue
        for p in d.iterdir():
            if p.is_file() and p.suffix.lower() in INCLUDE_EXTS:
                try:
                    latest = max(latest, p.stat().st_mtime)
                except OSError:
                    pass
    return latest


def needs_rebuild(src: Path, dst: Path, force: bool, src_root: Path | None = None) -> bool:
    if force or not dst.is_file():
        return True
    try:
        src_mtime = src.stat().st_mtime
        if src_mtime > dst.stat().st_mtime:
            return True
        if src_root is not None and _latest_header_mtime(src, src_root) > dst.stat().st_mtime:
            return True
        return False
    except OSError:
        return True


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="编译 Vulkan GLSL 着色器为 SPIR-V（glslc）")
    ap.add_argument("--shader-dir", default=str(DEFAULT_SRC_DIR),
                    help="Vulkan GLSL 源目录（默认 shader/vk）")
    ap.add_argument("--out-dir", default=str(DEFAULT_OUT_DIR),
                    help="SPIR-V 输出目录（默认 shader/spv）")
    ap.add_argument("--glslc", default=None, help="显式指定 glslc 可执行文件路径")
    ap.add_argument("--target-env", default="vulkan1.3",
                    help="SPIR-V 目标环境（默认 vulkan1.3）")
    ap.add_argument("--force", action="store_true", help="忽略时间戳强制全部重编")
    ap.add_argument("--release", action="store_true", help="追加 glslc -O（优化）")
    args = ap.parse_args(argv)

    src_dir = Path(args.shader_dir)
    out_dir = Path(args.out_dir)
    if not src_dir.is_absolute():
        src_dir = REPO_ROOT / src_dir
    if not out_dir.is_absolute():
        out_dir = REPO_ROOT / out_dir

    sources = collect_sources(src_dir)
    if not sources:
        # 尚未迁移 Vulkan 着色器：静默跳过（PreBuildEvent 不会因此失败）
        return 0

    glslc = find_glslc(args.glslc)
    if glslc is None:
        print("[compile_shaders] 找不到 glslc.exe；请安装 Vulkan SDK 或设置 VULKAN_SDK/GLSLC",
              file=sys.stderr)
        return 1

    built = 0
    skipped = 0
    failed = 0
    for src in sources:
        rel = src.relative_to(src_dir)
        dst = out_dir / rel.parent / (rel.name + ".spv")
        if not needs_rebuild(src, dst, args.force, src_dir):
            skipped += 1
            continue
        dst.parent.mkdir(parents=True, exist_ok=True)

        cmd = [str(glslc), f"--target-env={args.target_env}"]
        if args.release:
            cmd.append("-O")
        # 允许着色器用 #include 引用同目录/根目录/公共目录下的 .glsl 头文件
        include_dirs = [src.parent, src_dir, src_dir / "common"]
        for inc in include_dirs:
            if inc.is_dir():
                cmd += ["-I", str(inc)]
        cmd += [str(src), "-o", str(dst)]

        proc = subprocess.run(cmd, capture_output=True, text=True,
                              encoding="utf-8", errors="replace")
        if proc.returncode != 0:
            failed += 1
            print(f"[compile_shaders] 编译失败: {rel}", file=sys.stderr)
            if proc.stdout:
                print(proc.stdout.rstrip(), file=sys.stderr)
            if proc.stderr:
                print(proc.stderr.rstrip(), file=sys.stderr)
        else:
            built += 1

    if failed:
        print(f"[compile_shaders] 完成: 成功 {built}, 跳过 {skipped}, 失败 {failed}",
              file=sys.stderr)
        return 1
    if built:
        print(f"[compile_shaders] 完成: 成功 {built}, 跳过 {skipped} -> {out_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
