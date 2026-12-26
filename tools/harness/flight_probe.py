"""长距离飞行 + 到达后恢复观察探针（区块流式加载/卸载、延迟任务清理、VSM/CSM 性能）。

流程：
  1) 传送到起点（默认距原点约 9 区块），等待区块/光照收敛；
  2) 沿 +X 方向长距离飞行（默认 1600 单位 ≈ 100 区块，终点远离原点 >20 区块），
     期间引擎侧 trace.start/stop 记录每一帧真实帧时间，并按 1s 间隔采样 chunks 状态；
  3) 到达后持续观察 recovery_sec 秒：每秒统计一帧窗口 FPS 与 chunks 状态，
     观察延迟任务/卸载积压是否清理、帧率是否回升；
  4) 输出 summary.json（各阶段 trace、chunks 轨迹、总耗时）。

用法：
  python tools/harness/flight_probe.py --config Debug --out tools/harness/runs/flight_far
  python tools/harness/flight_probe.py --config Debug --shadow-mode 1 --out tools/harness/runs/flight_vsm
"""
from __future__ import annotations

import argparse
import json
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import client  # noqa: E402


def cmd(session, payload, timeout=180.0):
    rep = session.cmd(payload, timeout=timeout)
    if not rep.get("ok", False):
        raise RuntimeError(f"{payload.get('cmd')} 失败: {rep.get('error')}")
    return rep.get("result", {})


def chunk_summary(st: dict) -> dict:
    c = st.get("chunks", {})
    r = st.get("render", {})
    out = {
        "loaded": c.get("loaded"), "active": c.get("active"),
        "block_ready": c.get("block_ready"),
        "mesh_in_flight": c.get("mesh_in_flight"),
        "light_in_flight": c.get("light_in_flight"),
        "pending_light_changes": c.get("pending_light_changes"),
        "draw_calls": r.get("draw_calls"), "instances": r.get("instances"),
        "fps": round(float(st.get("fps", 0.0)), 1),
    }
    w = st.get("workers")
    if w:
        out["workers"] = {
            "bq": w.get("build_queue"), "mq": w.get("mesh_queue"),
            "lq": w.get("light_queue"), "build_ms": round(float(w.get("build_avg_ms", 0)), 1),
            "mesh_ms": round(float(w.get("mesh_avg_ms", 0)), 1),
            "light_ms": round(float(w.get("light_avg_ms", 0)), 2),
            "bc": int(w.get("build_count", 0)), "mc": int(w.get("mesh_count", 0)),
        }
    return out


def trace_and_wait(session, seconds: float, label: str) -> dict:
    cmd(session, {"cmd": "trace.start"})
    t0 = time.time()
    while time.time() - t0 < seconds:
        cmd(session, {"cmd": "wait", "frames": 20})
    tr = cmd(session, {"cmd": "trace.stop", "include_samples": True})
    print(f"[{label}] fps={tr.get('fps_avg', 0):.1f} avg={tr.get('avg_ms', 0):.2f}ms "
          f"p95={tr.get('p95_ms', 0):.2f} p99={tr.get('p99_ms', 0):.2f} "
          f"max={tr.get('max_ms', 0):.2f} over20={tr.get('over_20ms')} over33={tr.get('over_33ms')}")
    return tr


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--config", default="Debug")
    ap.add_argument("--out", default="")
    ap.add_argument("--seed", type=int, default=12345)
    ap.add_argument("--frames", type=int, default=1200)
    ap.add_argument("--distance", type=float, default=1600.0)
    ap.add_argument("--start", default="-150,120,-150",
                    help="起点 eye x,y,z（世界方块坐标）")
    ap.add_argument("--temporal", type=int, default=1)
    ap.add_argument("--shadow-mode", type=int, default=-1,
                    help="-1=保持配置默认，0=CSM，1=VSM")
    ap.add_argument("--recovery-sec", type=float, default=10.0)
    ap.add_argument("--duration-sec", type=float, default=0.0,
                    help=">0 时按真实时间推进相机（模拟真实移动速度 m/s = distance/duration）")
    ap.add_argument("--wait-settle-sec", type=float, default=20.0)
    args = ap.parse_args()

    out_dir = Path(args.out) if args.out else (
        HERE / "runs" / (time.strftime("%Y%m%d-%H%M%S") + "_flight"))
    out_dir.mkdir(parents=True, exist_ok=True)
    sx, sy, sz = [float(v) for v in args.start.split(",")]
    start = [sx, sy, sz]
    end = [sx + args.distance, sy, sz]
    yaw, pitch = 0.0, -28.0

    session = client.Session(repo=client.repo_root(), run_dir=out_dir)
    summary: dict = {"out": str(out_dir), "start": start, "end": end,
                     "distance": args.distance, "frames": args.frames,
                     "config": args.config, "shadow_mode": args.shadow_mode}
    try:
        print(f"[flight] starting ({args.config}, temporal={args.temporal})...")
        session.start(config=args.config, seed=args.seed,
                      no_temporal=not bool(args.temporal),
                      lock_input=True, fixed_dt=None)
        cmd(session, {"cmd": "wait_until", "loaded_chunks": 25, "timeout_ms": 180000})
        cmd(session, {"cmd": "time.set", "hours": 9.0, "freeze": True})
        cmd(session, {"cmd": "player.spectator", "enabled": True})
        if args.shadow_mode >= 0:
            cmd(session, {"cmd": "config.set", "key": "shadow_mode",
                          "value": int(args.shadow_mode)})
        cmd(session, {"cmd": "camera.set", "eye": start, "yaw": yaw, "pitch": pitch,
                      "spectator": True})

        # 等待起点附近区块加载完成
        t0 = time.time()
        while time.time() - t0 < args.wait_settle_sec:
            st = cmd(session, {"cmd": "stats"})
            c = st.get("chunks", {})
            if (int(c.get("loaded", 0)) >= 1089 and int(c.get("mesh_in_flight", 1)) == 0
                    and int(c.get("light_in_flight", 1)) == 0):
                break
            cmd(session, {"cmd": "wait", "frames": 30})
            time.sleep(0.2)
        cmd(session, {"cmd": "wait", "frames": 60})
        st0 = cmd(session, {"cmd": "stats"})
        summary["start_stats"] = chunk_summary(st0)
        summary["start_settle_sec"] = round(time.time() - t0, 2)
        print("[flight] start settled in", summary["start_settle_sec"], "s:",
              json.dumps(summary["start_stats"], ensure_ascii=False))

        # ---- 飞行阶段：trace 记录全路程帧时间 + 每秒采样 chunks ----
        cmd(session, {"cmd": "trace.start"})
        anim_cmd = {"cmd": "camera.animate", "async": True, "frames": args.frames,
                    "from_eye": start, "to_eye": end,
                    "from_yaw": yaw, "to_yaw": yaw,
                    "from_pitch": pitch, "to_pitch": pitch}
        if args.duration_sec > 0:
            anim_cmd["duration_sec"] = args.duration_sec
        cmd(session, anim_cmd)
        timeline = []
        last_sample = 0.0
        t_fly0 = time.time()
        while True:
            st = cmd(session, {"cmd": "stats"})
            now = time.time()
            if now - last_sample >= 1.0:
                last_sample = now
                timeline.append({"t": round(now - t_fly0, 2), **chunk_summary(st)})
            if not st.get("anim_running", False):
                break
            cmd(session, {"cmd": "wait", "frames": 15})
            if now - t_fly0 > 600:
                break
        fly_sec = time.time() - t_fly0
        trace = cmd(session, {"cmd": "trace.stop", "include_samples": True})
        summary["flight_sec"] = round(fly_sec, 3)
        summary["flight_trace"] = trace
        summary["flight_timeline"] = timeline
        print(f"[flight] flight done in {fly_sec:.2f}s: fps={trace.get('fps_avg', 0):.1f} "
              f"avg={trace.get('avg_ms', 0):.2f}ms p95={trace.get('p95_ms', 0):.2f} "
              f"p99={trace.get('p99_ms', 0):.2f} max={trace.get('max_ms', 0):.2f} "
              f"over20={trace.get('over_20ms')} over33={trace.get('over_33ms')}")
        for s in timeline:
            print("  fly:", json.dumps(s, ensure_ascii=False))

        # ---- 到达后恢复观察 ----
        rec = []
        t_rec0 = time.time()
        for sec in range(int(max(1, round(args.recovery_sec)))):
            ws0 = time.time()
            tr = {"fps_avg": 0.0}
            cmd(session, {"cmd": "trace.start"})
            while time.time() - ws0 < 1.0:
                cmd(session, {"cmd": "wait", "frames": 15})
            tr = cmd(session, {"cmd": "trace.stop"})
            st = cmd(session, {"cmd": "stats"})
            entry = {"t": round(time.time() - t_rec0, 2),
                     "fps": round(float(tr.get("fps_avg", 0.0)), 1),
                     "avg_ms": round(float(tr.get("avg_ms", 0.0)), 2),
                     "p99_ms": round(float(tr.get("p99_ms", 0.0)), 2),
                     "max_ms": round(float(tr.get("max_ms", 0.0)), 2),
                     **chunk_summary(st)}
            rec.append(entry)
            print("  recovery:", json.dumps(entry, ensure_ascii=False))
        summary["recovery"] = rec
        # 恢复期结束后再等一次完全空闲，并测最终稳态帧率
        t_idle0 = time.time()
        while time.time() - t_idle0 < 8.0:
            st = cmd(session, {"cmd": "stats"})
            c = st.get("chunks", {})
            if (int(c.get("mesh_in_flight", 1)) == 0 and int(c.get("light_in_flight", 1)) == 0
                    and int(c.get("loaded", 0)) <= 1089 + 980):
                break
            cmd(session, {"cmd": "wait", "frames": 20})
            time.sleep(0.25)
        summary["final_trace"] = trace_and_wait(session, 2.0, "final")
        stf = cmd(session, {"cmd": "stats"})
        summary["final_stats"] = chunk_summary(stf)
        print("[flight] final stats:", json.dumps(summary["final_stats"], ensure_ascii=False))
    finally:
        (out_dir / "summary.json").write_text(
            json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8")
        session.stop()
    print(f"[flight] summary -> {out_dir / 'summary.json'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
