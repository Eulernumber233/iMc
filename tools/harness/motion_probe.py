"""运动/时序问题探针：静态抖动、移动掉帧、TAA 鬼影/模糊。

用 TestHarness 的 trace.start/trace.stop（逐帧真实 dt）与 capture.burst（连续帧
读回）在真实世界里做定量测量：
  - 静态机位：对比 temporal ON/OFF 的逐帧时间与连续帧差分（抖动）
  - 空中斜向下匀速移动：逐帧时间（掉帧/卡顿）与连续帧截图（鬼影/模糊）
用法：
  python tools/harness/motion_probe.py --config Debug --out tools/harness/runs/motion_probe
"""
from __future__ import annotations

import argparse
import json
import math
import sys
import time
from pathlib import Path

import numpy as np
from PIL import Image

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import client  # noqa: E402
import analysis  # noqa: E402


def cmd(session: client.Session, payload: dict, timeout: float = 120.0):
    rep = session.cmd(payload, timeout=timeout)
    if not rep.get("ok", False):
        raise RuntimeError(f"{payload.get('cmd')} 失败: {rep.get('error')}")
    return rep.get("result", {})


def burst(session: client.Session, out_dir: Path, name: str, count: int,
          every: int = 1, timeout: float = 300.0) -> list[Path]:
    raw = out_dir / "raw"
    raw.mkdir(parents=True, exist_ok=True)
    prefix = raw / f"{name}_"
    res = cmd(session, {"cmd": "capture.burst", "count": count, "every": every,
                        "prefix": str(prefix), "pass": "final"}, timeout=timeout)
    files = [Path(f) for f in res.get("files", [])]
    print(f"[burst] {name}: captured={len(files)} ok={res.get('ok')} err={res.get('error')}")
    return files


def frame_diffs(files: list[Path]) -> dict:
    if len(files) < 2:
        return {}
    arrs = [np.asarray(Image.open(f).convert("RGB"), dtype=np.float32) for f in files]
    diffs = []
    for a, b in zip(arrs[:-1], arrs[1:]):
        d = np.abs(a - b)
        diffs.append({
            "mean": float(d.mean()),
            "max": float(d.max()),
            "changed_gt4": float((d.max(axis=2) > 4).mean()),
            "changed_gt16": float((d.max(axis=2) > 16).mean()),
        })
    return {
        "frames": len(files),
        "mean_abs_diff": float(np.mean([x["mean"] for x in diffs])),
        "max_abs_diff_avg": float(np.mean([x["max"] for x in diffs])),
        "changed_gt4_avg": float(np.mean([x["changed_gt4"] for x in diffs])),
        "changed_gt16_avg": float(np.mean([x["changed_gt16"] for x in diffs])),
        "per_pair": diffs,
    }


def save_pngs(files: list[Path], out_dir: Path, name: str, indices=None) -> None:
    out = out_dir / "shots"
    out.mkdir(parents=True, exist_ok=True)
    for i, f in enumerate(files):
        if indices is not None and i not in indices:
            continue
        analysis.ppm_to_png(f, out / f"{name}_{i:04d}.png")


def run_static(session, out_dir: Path, label: str, temporal: bool) -> dict:
    cmd(session, {"cmd": "config.set", "key": "disable_temporal_effects",
                  "value": not temporal})
    cmd(session, {"cmd": "wait", "frames": 90})
    cmd(session, {"cmd": "trace.start"})
    cmd(session, {"cmd": "wait", "frames": 180})
    trace = cmd(session, {"cmd": "trace.stop", "include_samples": True})
    files = burst(session, out_dir, f"static_{label}", 12, 1)
    save_pngs(files, out_dir, f"static_{label}", indices=[0, 1, 11])
    d = frame_diffs(files)
    d.pop("per_pair", None)
    st = cmd(session, {"cmd": "stats"})
    print(f"[static {label}] fps={trace.get('fps_avg', 0):.1f} "
          f"avg={trace.get('avg_ms', 0):.2f}ms p99={trace.get('p99_ms', 0):.2f}ms "
          f"frame_diff_mean={d.get('mean_abs_diff', 0):.4f}")
    return {"trace": trace, "frame_diff": d, "stats": st}


def run_motion(session, out_dir: Path, label: str, temporal: bool,
               start_eye, end_eye, yaw: float, pitch: float,
               frames: int = 240, burst_frames: int = 32) -> dict:
    cmd(session, {"cmd": "config.set", "key": "disable_temporal_effects",
                  "value": not temporal})
    cmd(session, {"cmd": "wait", "frames": 90})
    cmd(session, {"cmd": "camera.set", "eye": start_eye, "yaw": yaw, "pitch": pitch,
                  "spectator": True})
    cmd(session, {"cmd": "wait", "frames": 150})

    # 1) 纯性能追踪（无读回干扰）
    cmd(session, {"cmd": "trace.start"})
    cmd(session, {"cmd": "camera.animate", "async": True, "frames": frames,
                  "from_eye": start_eye, "to_eye": end_eye,
                  "from_yaw": yaw, "to_yaw": yaw,
                  "from_pitch": pitch, "to_pitch": pitch})
    cmd(session, {"cmd": "wait", "frames": frames + 5})
    trace = cmd(session, {"cmd": "trace.stop", "include_samples": True})

    # 2) 连续帧截图（相机逐帧推进；读回会拖慢节拍但姿态按帧确定）
    cmd(session, {"cmd": "camera.set", "eye": start_eye, "yaw": yaw, "pitch": pitch,
                  "spectator": True})
    cmd(session, {"cmd": "wait", "frames": 60})
    cmd(session, {"cmd": "camera.animate", "async": True, "frames": burst_frames * 2,
                  "from_eye": start_eye, "to_eye": end_eye,
                  "from_yaw": yaw, "to_yaw": yaw,
                  "from_pitch": pitch, "to_pitch": pitch})
    files = burst(session, out_dir, f"motion_{label}", burst_frames, 1)
    save_pngs(files, out_dir, f"motion_{label}",
              indices=[0, 4, 8, 12, 16, 20, 24, 31])
    d = frame_diffs(files)
    # 图像锐度指标（拉普拉斯高频能量）：移动时 TAA 累积模糊会让它下降
    sharp = []
    for f in files:
        st = analysis.frame_stats(f)
        sharp.append(st.get("high_freq", 0.0))
    d_sharp = {"high_freq_mean": float(np.mean(sharp)) if sharp else 0.0,
               "high_freq_first": sharp[0] if sharp else 0.0,
               "high_freq_last": sharp[-1] if sharp else 0.0}
    print(f"[motion {label}] fps={trace.get('fps_avg', 0):.1f} "
          f"avg={trace.get('avg_ms', 0):.2f}ms p99={trace.get('p99_ms', 0):.2f}ms "
          f"max={trace.get('max_ms', 0):.2f}ms over33={trace.get('over_33ms', 0)} "
          f"frame_diff_mean={d.get('mean_abs_diff', 0):.3f} sharp={d_sharp['high_freq_mean']:.2f}")
    return {"trace": trace, "frame_diff": d, "sharpness": d_sharp}


def run_stop_ghost(session, out_dir: Path, label: str, start_eye, end_eye,
                   yaw: float, pitch: float, move_frames: int = 40,
                   capture_frames: int = 64) -> dict:
    """移动后立即停下，检查残影/模糊随时间消退（TAA 历史滞后）。"""
    cmd(session, {"cmd": "config.set", "key": "disable_temporal_effects", "value": False})
    cmd(session, {"cmd": "wait", "frames": 90})
    cmd(session, {"cmd": "camera.set", "eye": start_eye, "yaw": yaw, "pitch": pitch,
                  "spectator": True})
    cmd(session, {"cmd": "wait_until", "mesh_in_flight": 0, "light_in_flight": 0,
                  "pending_light_changes": 0, "timeout_ms": 120000})
    cmd(session, {"cmd": "wait", "frames": 150})
    # 运动 40 帧后停住（动画只覆盖前 40 帧，但 burst 从第 1 帧开始）
    cmd(session, {"cmd": "camera.animate", "async": True, "frames": move_frames,
                  "from_eye": start_eye, "to_eye": end_eye,
                  "from_yaw": yaw, "to_yaw": yaw,
                  "from_pitch": pitch, "to_pitch": pitch})
    files = burst(session, out_dir, f"stop_{label}", capture_frames, 1)
    save_pngs(files, out_dir, f"stop_{label}",
              indices=[0, 10, 20, 30, 40, 45, 50, 63])
    arrs = [np.asarray(Image.open(f).convert("RGB"), dtype=np.float32) for f in files]
    # 停下后的帧（>= move_frames+1）之间差异应逐帧收敛到 0
    settle = []
    for i in range(move_frames, len(arrs) - 1):
        d = np.abs(arrs[i] - arrs[i + 1])
        settle.append(float(d.mean()))
    # 最后一帧 vs 停下瞬间第一帧：残影总量
    tail = float(np.abs(arrs[-1] - arrs[min(len(arrs) - 1, move_frames + 1)]).mean())
    print(f"[stop {label}] settle diffs after motion: "
          f"{[round(x, 3) for x in settle[:12]]} tail={tail:.3f}")
    return {"settle_diffs": settle, "tail_diff": tail, "files": [str(f) for f in files]}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--config", default="Debug")
    ap.add_argument("--out", default="")
    ap.add_argument("--seed", type=int, default=12345)
    ap.add_argument("--stages", default="static,motion,stop")
    args = ap.parse_args()

    out_dir = Path(args.out) if args.out else (
        HERE / "runs" / (time.strftime("%Y%m%d-%H%M%S") + "_motion_probe"))
    out_dir.mkdir(parents=True, exist_ok=True)

    session = client.Session(repo=client.repo_root(), run_dir=out_dir)
    summary: dict = {"out": str(out_dir)}
    try:
        print("[probe] starting game (temporal allowed)...")
        session.start(config=args.config, seed=args.seed, no_temporal=False,
                      lock_input=True, fixed_dt=None)
        cmd(session, {"cmd": "wait_until", "loaded_chunks": 25, "timeout_ms": 180000})
        cmd(session, {"cmd": "time.set", "hours": 9.0, "freeze": True})
        cmd(session, {"cmd": "player.spectator", "enabled": True})

        # 空中斜向下前方：看向 +x+z、向下约 31°，沿 +x+z 平移
        start_eye = [-40.0, 105.0, -40.0]
        end_eye = [40.0, 105.0, 40.0]
        yaw = 45.0
        pitch = -31.0
        cmd(session, {"cmd": "camera.set", "eye": start_eye, "yaw": yaw, "pitch": pitch,
                      "spectator": True})
        cmd(session, {"cmd": "wait_until", "mesh_in_flight": 0, "light_in_flight": 0,
                      "pending_light_changes": 0, "timeout_ms": 180000})
        cmd(session, {"cmd": "wait", "frames": 120})
        time.sleep(1.0)
        st0 = cmd(session, {"cmd": "stats"})
        summary["start_stats"] = {
            "chunks": st0.get("chunks"), "camera": st0.get("camera"),
            "render": st0.get("render"),
        }
        print("[probe] start:", json.dumps(summary["start_stats"], ensure_ascii=False))

        stages = [s.strip() for s in args.stages.split(",") if s.strip()]
        if "static" in stages:
            summary["static_on"] = run_static(session, out_dir, "on", True)
            summary["static_off"] = run_static(session, out_dir, "off", False)
        if "motion" in stages:
            summary["motion_on"] = run_motion(session, out_dir, "on", True,
                                              start_eye, end_eye, yaw, pitch)
            summary["motion_off"] = run_motion(session, out_dir, "off", False,
                                               start_eye, end_eye, yaw, pitch)
        if "stop" in stages:
            # 短距离（已加载区域内）运动后停下：避免区块流式加载污染残影测量
            stop_start = [-20.0, 105.0, -20.0]
            stop_end = [-12.0, 105.0, -12.0]
            summary["stop"] = run_stop_ghost(session, out_dir, "on", stop_start, stop_end,
                                             yaw, pitch)
    finally:
        (out_dir / "summary.json").write_text(
            json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8")
        session.stop()
    print(f"[probe] summary -> {out_dir / 'summary.json'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
