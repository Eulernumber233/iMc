"""图像与指标分析：PPM→PNG、逐帧时序方差、A/B 差分、指标汇总。

这些是「客观门禁」：不依赖模型“看懂”图，先把闪烁/缺失/黑屏变成数字和热力图。
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any, Iterable

import numpy as np
from PIL import Image


def ppm_to_png(ppm_path: str | Path, png_path: str | Path | None = None) -> Path:
    ppm = Path(ppm_path)
    out = Path(png_path) if png_path else ppm.with_suffix(".png")
    out.parent.mkdir(parents=True, exist_ok=True)
    img = Image.open(ppm)
    img.save(out)
    return out


def load_rgb(path: str | Path) -> np.ndarray:
    img = Image.open(path).convert("RGB")
    return np.asarray(img, dtype=np.float32)


def frame_stats(path: str | Path) -> dict[str, float]:
    a = load_rgb(path)
    gray = a.mean(axis=2)
    # 高频能量：近景阴影条纹/acne 会让这个值明显升高。仅作参考指标，不做硬门禁。
    if gray.shape[0] > 2 and gray.shape[1] > 2:
        lap = (4.0 * gray[1:-1, 1:-1]
               - gray[:-2, 1:-1] - gray[2:, 1:-1]
               - gray[1:-1, :-2] - gray[1:-1, 2:])
        high_freq = float(np.mean(np.abs(lap)))
    else:
        high_freq = 0.0
    return {
        "mean": float(a.mean()),
        "std": float(a.std()),
        "min": float(a.min()),
        "max": float(a.max()),
        "high_freq": high_freq,
    }


def stripe_score(path: str | Path, tile: int = 256, stride: int = 128) -> dict[str, Any]:
    """检测 shadowvis 里的规则条纹/阴影 acne。

    只看最终画面会被“大核 PCF 模糊/两图整体亮度接近”骗过：VSM 可以把
    shadowvis 里的周期性斜纹糊成最终图的低对比噪声，而 A/B diff 仍然 PASS。
    这里直接对 shadowvis 做分块 FFT：正常阴影边缘/PCSS 噪声的频谱较宽，
    规则条纹会在某个频率形成尖峰。返回分块尖峰/中位数分数的 median/p90/max。

    这不是“越低越好”的绝对指标；门禁用 VSM/CSM 同机位比值，
    避免场景纹理/阴影边缘本身带来的基线差异。
    """
    img = Image.open(path).convert("L")
    a = np.asarray(img, dtype=np.float32) / 255.0
    h, w = a.shape
    tile = int(min(tile, h, w))
    if tile < 32:
        return {"stripe_score_median": 0.0, "stripe_score_p90": 0.0,
                "stripe_score_max": 0.0, "stripe_tiles": 0}

    stride = max(16, min(int(stride), tile // 2))
    ys = list(range(0, h - tile + 1, stride))
    xs = list(range(0, w - tile + 1, stride))
    if not ys or ys[-1] != h - tile:
        ys.append(h - tile)
    if not xs or xs[-1] != w - tile:
        xs.append(w - tile)

    win = np.hanning(tile)[:, None] * np.hanning(tile)[None, :]
    yy, xx = np.indices((tile, tile))
    cy = cx = tile // 2
    # 关注的周期约 6–64 像素；对应频率 1/64 .. 1/6 cycles/pixel
    rr = np.sqrt(((yy - cy) / tile) ** 2 + ((xx - cx) / tile) ** 2)
    band = (rr > 1.0 / 64.0) & (rr < 1.0 / 6.0)

    scores: list[float] = []
    for y in ys:
        for x in xs:
            t = a[y:y + tile, x:x + tile]
            t = t - float(t.mean())
            if float(t.std()) < 0.005:   # 纯黑/纯白 tile，没有可分析的条纹
                continue
            t = t * win
            power = np.fft.fftshift(np.abs(np.fft.fft2(t)) ** 2)
            vals = power[band]
            med = float(np.median(vals))
            if med <= 1e-12:
                continue
            scores.append(float(vals.max()) / med)

    if not scores:
        return {"stripe_score_median": 0.0, "stripe_score_p90": 0.0,
                "stripe_score_max": 0.0, "stripe_tiles": 0}
    arr = np.asarray(scores, dtype=np.float32)
    return {
        "stripe_score_median": float(np.median(arr)),
        "stripe_score_p90": float(np.percentile(arr, 90.0)),
        "stripe_score_max": float(arr.max()),
        "stripe_tiles": int(arr.size),
    }


def _heatmap(values: np.ndarray, out_path: Path, vmax: float | None = None) -> None:
    """把单通道强度映射成 黑→红→黄→白 热力图。"""
    v = values.astype(np.float32)
    if vmax is None or vmax <= 1e-9:
        vmax = float(v.max()) if v.size else 1.0
    n = np.clip(v / max(vmax, 1e-9), 0.0, 1.0)
    r = np.clip(n * 3.0, 0.0, 1.0)
    g = np.clip(n * 3.0 - 1.0, 0.0, 1.0)
    b = np.clip(n * 3.0 - 2.0, 0.0, 1.0)
    rgb = np.stack([r, g, b], axis=2)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    Image.fromarray((rgb * 255.0 + 0.5).astype(np.uint8)).save(out_path)


def temporal_variance(frames: Iterable[str | Path], out_dir: str | Path,
                      name: str) -> dict[str, Any]:
    """固定相机连拍 N 帧，逐像素计算时序标准差。

    闪烁/时域抖动会表现为局部高 std。输出统计 + 热力图（analysis/<name>_variance.png）。
    """
    paths = [Path(p) for p in frames]
    if len(paths) < 2:
        return {"name": name, "frames": len(paths), "error": "need >= 2 frames"}

    mean = None
    m2 = None
    n = 0
    h = w = 0
    for p in paths:
        img = load_rgb(p)
        gray = img.mean(axis=2)
        if mean is None:
            h, w = gray.shape
            mean = np.zeros_like(gray)
            m2 = np.zeros_like(gray)
        elif gray.shape != mean.shape:
            gray = np.asarray(Image.fromarray(gray.astype(np.uint8)).resize((w, h)),
                              dtype=np.float32)
        n += 1
        delta = gray - mean
        mean += delta / n
        m2 += delta * (gray - mean)

    std = np.sqrt(np.maximum(m2 / max(n, 1), 0.0))
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    heat = out_dir / f"{name}_variance.png"
    _heatmap(std, heat)

    flat = std.reshape(-1)
    result = {
        "name": name,
        "frames": n,
        "width": w,
        "height": h,
        "mean_std": float(flat.mean()),
        "max_std": float(flat.max()),
        "p99_std": float(np.percentile(flat, 99.0)),
        "p999_std": float(np.percentile(flat, 99.9)),
        "heatmap": str(heat),
    }
    (out_dir / f"{name}_variance.json").write_text(
        json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    return result


def diff_images(a: str | Path, b: str | Path, out_dir: str | Path,
                name: str) -> dict[str, Any]:
    """两张同尺寸图逐像素差分（A/B 对照）。"""
    ia = Image.open(a).convert("RGB")
    ib = Image.open(b).convert("RGB")
    if ia.size != ib.size:
        ib = ib.resize(ia.size)
    aa = np.asarray(ia, dtype=np.float32)
    bb = np.asarray(ib, dtype=np.float32)
    d = np.abs(aa - bb).mean(axis=2)

    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    heat = out_dir / f"{name}_diff.png"
    _heatmap(d, heat)

    result = {
        "name": name,
        "a": str(a),
        "b": str(b),
        "mean_abs_diff": float(d.mean()),
        "max_abs_diff": float(d.max()),
        "changed_pixels_gt_8": int((d > 8.0).sum()),
        "changed_ratio_gt_8": float((d > 8.0).mean()),
        "heatmap": str(heat),
    }
    (out_dir / f"{name}_diff.json").write_text(
        json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    return result


def summarize_metrics(records: list[dict[str, Any]]) -> dict[str, Any]:
    """从 stats 记录里提取常用门禁指标。"""
    fps = []
    vsm_overflow = []
    pages_rendered = []
    gl_errors = 0
    validation_errors = 0
    chunks_loaded = []
    for r in records:
        res = r.get("result", r)
        if not isinstance(res, dict):
            continue
        if "fps" in res:
            fps.append(float(res["fps"]))
        vsm = res.get("vsm") or {}
        if isinstance(vsm, dict):
            if "overflow_pages" in vsm:
                vsm_overflow.append(int(vsm["overflow_pages"]))
            if "pages_rendered" in vsm:
                pages_rendered.append(int(vsm["pages_rendered"]))
        ch = res.get("chunks") or {}
        if isinstance(ch, dict) and "loaded" in ch:
            chunks_loaded.append(int(ch["loaded"]))
        ge = res.get("gl_errors")
        if isinstance(ge, list):
            gl_errors += len(ge)
        ve = res.get("validation_errors")
        if isinstance(ve, list):
            validation_errors += len(ve)

    def _range(v):
        return {"min": min(v), "max": max(v), "avg": sum(v) / len(v)} if v else None

    return {
        "samples": len(records),
        "fps": _range(fps),
        "vsm_overflow_pages": _range(vsm_overflow),
        "vsm_pages_rendered": _range(pages_rendered),
        "chunks_loaded": _range(chunks_loaded),
        "gl_error_count": gl_errors,
        "validation_error_count": validation_errors,
    }
