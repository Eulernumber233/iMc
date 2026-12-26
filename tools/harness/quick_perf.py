"""快速分辨率性能探针：静态/运动 × temporal ON/OFF trace + GPU 时间戳（配合 IMC_VK_GPUTIME=1）。"""
import sys, json, time
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import client

def main():
    cfg = sys.argv[1] if len(sys.argv) > 1 else "Debug"
    out = Path(sys.argv[2]) if len(sys.argv) > 2 else Path(__file__).resolve().parent / "runs" / "quick_perf"
    out.mkdir(parents=True, exist_ok=True)
    s = client.Session(repo=client.repo_root(), run_dir=out)
    def cmd(p, t=180):
        r = s.cmd(p, timeout=t)
        if not r.get("ok"): raise RuntimeError(r)
        return r.get("result", {})
    def tr(n, label):
        cmd({"cmd": "trace.start"})
        cmd({"cmd": "wait", "frames": n})
        v = cmd({"cmd": "trace.stop"})
        print(f"{label}: fps={v['fps_avg']:.1f} avg={v['avg_ms']:.2f}ms p50={v['p50_ms']:.2f} p95={v['p95_ms']:.2f} p99={v['p99_ms']:.2f} max={v['max_ms']:.2f}")
        return v
    res = {}
    try:
        s.start(config=cfg, seed=12345, no_temporal=False, lock_input=True, fixed_dt=None)
        cmd({"cmd": "wait_until", "loaded_chunks": 1089, "timeout_ms": 90000})
        cmd({"cmd": "wait_until", "mesh_in_flight": 0, "light_in_flight": 0, "pending_light_changes": 0, "timeout_ms": 60000})
        cmd({"cmd": "time.set", "hours": 9.0, "freeze": True})
        cmd({"cmd": "player.spectator", "enabled": True})
        start = [-40.0, 105.0, -40.0]; end = [40.0, 105.0, 40.0]; yaw = 45.0; pitch = -31.0
        cmd({"cmd": "camera.set", "eye": start, "yaw": yaw, "pitch": pitch, "spectator": True})
        cmd({"cmd": "wait", "frames": 150})
        st = cmd({"cmd": "stats"}); res["render"] = st.get("render")
        print("render:", json.dumps(res["render"]))
        res["static_on"] = tr(240, "static_on")
        cmd({"cmd": "camera.animate", "async": True, "frames": 240,
             "from_eye": start, "to_eye": end, "from_yaw": yaw, "to_yaw": yaw,
             "from_pitch": pitch, "to_pitch": pitch})
        res["motion_on"] = tr(245, "motion_on")
        cmd({"cmd": "config.set", "key": "disable_temporal_effects", "value": True})
        cmd({"cmd": "camera.set", "eye": start, "yaw": yaw, "pitch": pitch, "spectator": True})
        cmd({"cmd": "wait", "frames": 150})
        res["static_off"] = tr(240, "static_off")
        cmd({"cmd": "camera.animate", "async": True, "frames": 240,
             "from_eye": start, "to_eye": end, "from_yaw": yaw, "to_yaw": yaw,
             "from_pitch": pitch, "to_pitch": pitch})
        res["motion_off"] = tr(245, "motion_off")
    finally:
        (out / "summary.json").write_text(json.dumps(res, ensure_ascii=False, indent=2), encoding="utf-8")
        s.stop()

if __name__ == "__main__":
    main()
