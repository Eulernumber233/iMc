"""场景 DSL 执行器。

一个场景是一串步骤（JSON）：
  {"cmd": "...", ...}                 直接发命令
  {"screenshot": {...}}               截图（自动 PPM→PNG）
  {"stats": {"name": "..."}}          采集一次 stats
  {"vsm.dump": "name.json"}           导出 VSM CPU 侧状态
  {"temporal": {...}}                 固定机位连拍 N 帧 + 时序方差
  {"orbit": {...}}                    绕玩家中心环形机位逐角度截图
  {"diff": {...}}                     A/B 差分
  {"sleep": 1.0}
  {"assert": {...}}                   场景结束后的客观门禁
"""

from __future__ import annotations

import json
import math
import time
from pathlib import Path
from typing import Any, Callable

import analysis

HERE = Path(__file__).resolve().parent
CASES_DIR = HERE / "cases"


class CommandError(RuntimeError):
    pass


def _subst(value: Any, run_dir: Path) -> Any:
    if isinstance(value, str):
        return value.replace("{{run}}", str(run_dir))
    if isinstance(value, list):
        return [_subst(v, run_dir) for v in value]
    if isinstance(value, dict):
        return {k: _subst(v, run_dir) for k, v in value.items()}
    return value


def _default_timeout(payload: dict[str, Any]) -> float:
    cmd = payload.get("cmd")
    if cmd == "wait":
        return max(30.0, float(payload.get("frames", 1)) / 10.0 + 30.0)
    if cmd == "wait_until":
        return float(payload.get("timeout_ms", 30000)) / 1000.0 + 30.0
    if cmd == "screenshot":
        return 60.0
    return 30.0


class ScenarioRunner:
    def __init__(self, session, run_dir: str | Path,
                 log: Callable[[str], None] = print):
        self.session = session
        self.run_dir = Path(run_dir)
        self.log = log
        self.raw_dir = self.run_dir / "raw"
        self.shot_dir = self.run_dir / "shots"
        self.vsm_dir = self.run_dir / "vsm"
        self.analysis_dir = self.run_dir / "analysis"
        for d in (self.raw_dir, self.shot_dir, self.vsm_dir, self.analysis_dir):
            d.mkdir(parents=True, exist_ok=True)

        self.commands_log = open(self.run_dir / "commands.jsonl", "a", encoding="utf-8")
        self.metrics_log = open(self.run_dir / "metrics.jsonl", "a", encoding="utf-8")

        self.command_count = 0
        self.metrics: list[dict[str, Any]] = []
        self.shots: list[dict[str, Any]] = []
        self.temporal: list[dict[str, Any]] = []
        self.diffs: list[dict[str, Any]] = []
        self.captures: list[dict[str, Any]] = []
        self.flights: list[dict[str, Any]] = []
        self.assertions: list[dict[str, Any]] = []
        self.assert_specs: list[dict[str, Any]] = []
        self.warnings: list[str] = []
        self.errors: list[str] = []
        # 相对机位/路径的固定原点：camera.set 会移动玩家碰撞中心，
        # 不能每次重新读 player.position，否则多视角会累积漂移。
        self._origin: list[float] | None = None

    def close(self) -> None:
        self.commands_log.close()
        self.metrics_log.close()

    # ---- 基础命令 ----
    def cmd(self, payload: dict[str, Any], timeout: float | None = None) -> dict[str, Any]:
        payload = _subst(dict(payload), self.run_dir)
        to = timeout if timeout is not None else _default_timeout(payload)
        reply = self.session.cmd(payload, timeout=to)
        self.command_count += 1
        self.commands_log.write(json.dumps({"payload": payload, "reply": reply},
                                           ensure_ascii=False) + "\n")
        self.commands_log.flush()
        if not reply.get("ok", False):
            raise CommandError(f"{payload.get('cmd')} 失败: {reply.get('error')}")
        result = reply.get("result", {})
        if payload.get("cmd") == "wait_until" and isinstance(result, dict):
            if not result.get("satisfied", True):
                msg = f"wait_until 超时: {json.dumps(result, ensure_ascii=False)}"
                self.warnings.append(msg)
                self.log("[warn] " + msg)
        return reply

    # ---- 截图 ----
    def screenshot(self, name: str, passes: list[str] | None = None) -> list[dict[str, Any]]:
        passes = passes or ["final"]
        base = self.raw_dir / f"{name}.ppm"
        reply = self.cmd({"cmd": "screenshot", "path": str(base), "pass": passes})
        files = reply.get("result", {}).get("files", [])
        out = []
        for f in files:
            ppm = Path(f["path"])
            png = self.shot_dir / f"{name}_{f['pass']}.png"
            if ppm.exists():
                analysis.ppm_to_png(ppm, png)
                st = analysis.frame_stats(png)
                # shadowvis 是阴影正确性的直接证据；最终画面会被大核模糊掩盖。
                if f["pass"] == "shadowvis":
                    st.update(analysis.stripe_score(png))
            else:
                st = {}
                self.errors.append(f"截图文件不存在: {ppm}")
            rec = {
                "name": name,
                "pass": f["pass"],
                "png": str(png),
                "ppm": str(ppm),
                "stats": st,
                "ok": bool(f.get("ok")),
            }
            out.append(rec)
            self.shots.append(rec)
            self.log(f"[shot] {name}/{f['pass']} -> {png}")
        return out

    def stats(self, name: str) -> dict[str, Any]:
        reply = self.cmd({"cmd": "stats"})
        rec = {"checkpoint": name, "result": reply.get("result", {})}
        self.metrics.append(rec)
        self.metrics_log.write(json.dumps(rec, ensure_ascii=False) + "\n")
        self.metrics_log.flush()
        return rec

    # ---- 步骤 ----
    def run_step(self, step: dict[str, Any]) -> None:
        if "assert" in step:
            self.assert_specs.append(step["assert"])
            return
        if "screenshot" in step:
            s = step["screenshot"]
            self.screenshot(s.get("name", f"shot_{len(self.shots)}"),
                            s.get("passes", ["final"]))
            return
        if "stats" in step:
            s = step["stats"] or {}
            self.stats(s.get("name", f"stats_{len(self.metrics)}"))
            return
        if "vsm.dump" in step:
            name = step["vsm.dump"]
            path = self.vsm_dir / name
            self.cmd({"cmd": "vsm.dump", "path": str(path)})
            self.log(f"[vsm] {path}")
            return
        if "temporal" in step:
            self.run_temporal(step["temporal"])
            return
        if "orbit" in step:
            self.run_orbit(step["orbit"])
            return
        if "views" in step:
            self.run_views(step["views"] or {})
            return
        if "path" in step:
            self.run_path(step["path"] or {})
            return
        if "flight" in step:
            self.run_flight(step["flight"] or {})
            return
        if "build" in step:
            self.run_build(step["build"] or {})
            return
        if "case" in step:
            self.run_case(step["case"] or {})
            return
        if "perf" in step:
            self.run_perf(step["perf"] or {})
            return
        if "diff" in step:
            self.run_diff(step["diff"])
            return
        if "renderdoc" in step:
            self.run_renderdoc(step["renderdoc"] or {})
            return
        if "sleep" in step:
            time.sleep(float(step["sleep"]))
            return
        if "cmd" in step:
            payload = {k: v for k, v in step.items() if k not in ("comment", "timeout")}
            timeout = step.get("timeout")
            self.cmd(payload, timeout=float(timeout) if timeout is not None else None)
            return
        raise ValueError(f"未知步骤: {step}")

    # ---- 时序方差 ----
    def run_temporal(self, spec: dict[str, Any]) -> None:
        name = spec.get("name", "temporal")
        frames = int(spec.get("frames", 16))
        pass_name = spec.get("pass", "final")
        settle = int(spec.get("settle_frames", 0))
        if settle:
            self.cmd({"cmd": "wait", "frames": settle})

        paths: list[Path] = []
        for i in range(frames):
            shot_name = f"{name}_{i:03d}"
            shots = self.screenshot(shot_name, [pass_name])
            if shots:
                paths.append(Path(shots[0]["png"]))
            # 每帧推进一帧；为了让截图画面对应不同帧，等待 1 帧即可
            self.cmd({"cmd": "wait", "frames": 1})

        if len(paths) >= 2:
            res = analysis.temporal_variance(paths, self.analysis_dir, name)
            self.temporal.append(res)
            self.log(f"[temporal] {name}: mean_std={res.get('mean_std'):.4f} "
                     f"max_std={res.get('max_std'):.4f} p99={res.get('p99_std'):.4f}")

    # ---- 环绕机位 ----
    def run_orbit(self, spec: dict[str, Any]) -> None:
        name = spec.get("name", "orbit")
        radius = float(spec.get("radius", 16.0))
        height = float(spec.get("height", 6.0))
        start = float(spec.get("start_yaw", 0.0))
        end = float(spec.get("end_yaw", 360.0))
        step = float(spec.get("step_yaw", 30.0))
        settle = int(spec.get("settle_frames", 30))
        passes = spec.get("passes", ["final"])
        center_off = spec.get("center_offset", [0.0, 1.0, 0.0])

        p = self._player_pos()
        cx, cy, cz = p[0] + center_off[0], p[1] + center_off[1], p[2] + center_off[2]

        yaw = start
        idx = 0
        while yaw <= end + 1e-6:
            rad = math.radians(yaw)
            eye = [cx + radius * math.cos(rad), cy + height, cz + radius * math.sin(rad)]
            self.cmd({
                "cmd": "camera.set",
                "eye": eye,
                "look_at": [cx, cy, cz],
                "spectator": True,
            })
            self.cmd({"cmd": "wait", "frames": settle})
            self.screenshot(f"{name}_{idx:02d}_yaw{int(yaw):03d}", passes)
            self.stats(f"{name}_{idx:02d}_yaw{int(yaw):03d}")
            idx += 1
            yaw += step

    # ---- 性能采样（同一模式多次 stats，取中位数） ----
    def run_perf(self, spec: dict[str, Any]) -> None:
        modes = spec.get("modes", [0, 1])
        samples = max(1, int(spec.get("samples", 5)))
        warmup = int(spec.get("warmup_frames", 180))
        interval = int(spec.get("interval_frames", 30))
        sample_sleep = float(spec.get("sample_sleep", 0.6))
        for mode in modes:
            label = "csm" if int(mode) == 0 else "vsm"
            self.cmd({"cmd": "config.set", "key": "shadow_mode", "value": int(mode)})
            self.cmd({"cmd": "wait", "frames": warmup})
            time.sleep(1.0)
            for _ in range(samples):
                self.stats(label)
                self.cmd({"cmd": "wait", "frames": interval})
                time.sleep(sample_sleep)

    # ---- 用户现场（固定相机 + 世界/时间/模式） ----
    def run_case(self, spec: dict[str, Any]) -> None:
        name = spec.get("name", "")
        path = CASES_DIR / f"{name}.json"
        if not path.exists() and not name.startswith("case_"):
            path = CASES_DIR / f"case_{name}.json"
            if path.exists():
                name = path.stem
        if not path.exists():
            raise FileNotFoundError(f"case 不存在: {path}")
        case = json.loads(path.read_text(encoding="utf-8-sig"))
        hours = float(case.get("time_hours", 9.0) or 9.0)
        sun = bool(case.get("sun_moving", False))
        self.cmd({"cmd": "time.set", "hours": hours, "freeze": not sun})
        if sun:
            self.cmd({"cmd": "config.set", "key": "time_scale",
                      "value": float(case.get("time_scale", 0.01) or 0.01)})
        changed = False
        mode = spec.get("shadow_mode", case.get("shadow_mode"))
        if mode is not None:
            self.cmd({"cmd": "config.set", "key": "shadow_mode",
                      "value": int(mode)})
            changed = True
        if case.get("disable_temporal_effects") is not None:
            self.cmd({"cmd": "config.set", "key": "disable_temporal_effects",
                      "value": bool(case["disable_temporal_effects"])})
            changed = True
        if changed:
            self.cmd({"cmd": "wait", "frames": int(spec.get("mode_settle_frames", 120))})

        cam = case.get("camera") or {}
        if not cam.get("eye"):
            raise ValueError(f"case {name} 缺少 camera.eye")
        self.cmd({"cmd": "camera.set", "eye": cam["eye"],
                  "yaw": cam.get("yaw", 0.0), "pitch": cam.get("pitch", 0.0),
                  "spectator": True})
        # 相机可能移动到远离出生点的区域；等该区域区块/光照收敛后再测。
        self.cmd({"cmd": "wait_until",
                  "loaded_chunks": int(spec.get("min_loaded_chunks", 25)),
                  "timeout_ms": int(spec.get("load_timeout_ms", 120000))})
        self.cmd({"cmd": "wait_until", "mesh_in_flight": 0,
                  "light_in_flight": 0, "pending_light_changes": 0,
                  "timeout_ms": int(spec.get("load_timeout_ms", 120000))})
        self.cmd({"cmd": "wait", "frames": int(spec.get("settle_frames", 300))})
        time.sleep(float(spec.get("settle_sleep", 0.8)))
        label = spec.get("label", f"case_{name}")
        self.screenshot(label, spec.get("passes", ["final", "shadowvis"]))
        self.stats(label)
        tf = int(spec.get("temporal_frames", 0))
        if tf >= 2:
            self.run_temporal({"name": label, "frames": tf, "pass": "final"})

    # ---- 多视角 / 移动路径 / 建造测试几何（可复用） ----
    def run_build(self, spec: dict[str, Any]) -> None:
        """在玩家附近用方块造一个可控 caster（墙/柱），用于近景阴影测试。"""
        player = self._player_pos()
        mn = spec.get("min_offset") or [2.0, -1.0, -3.0]
        mx = spec.get("max_offset") or [3.0, 4.0, 3.0]
        pmin = [int(round(player[i] + float(mn[i]))) for i in range(3)]
        pmax = [int(round(player[i] + float(mx[i]))) for i in range(3)]
        self.cmd({"cmd": "block.fill", "min": pmin, "max": pmax,
                  "type": spec.get("type", "stone")})
        self.cmd({"cmd": "wait_until", "mesh_in_flight": 0,
                  "light_in_flight": 0, "pending_light_changes": 0,
                  "timeout_ms": int(spec.get("timeout_ms", 60000))})
        self.cmd({"cmd": "wait", "frames": int(spec.get("settle_frames", 60))})
        self.stats(spec.get("name", "build"))

    def _player_pos(self) -> list[float]:
        if self._origin is not None:
            return list(self._origin)
        reply = self.cmd({"cmd": "stats"})
        res = reply.get("result", {})
        p = (res.get("player") or {}).get("position") or [0.0, 70.0, 0.0]
        self._origin = [float(p[0]), float(p[1]), float(p[2])]
        return list(self._origin)

    def _resolve_pos(self, view: dict[str, Any], key: str,
                     player: list[float], default_off: list[float]) -> list[float]:
        if view.get(key):
            return [float(x) for x in view[key]]
        off = view.get(key + "_offset") or default_off
        return [player[i] + float(off[i]) for i in range(3)]

    def run_views(self, spec: dict[str, Any]) -> None:
        """一组可复用的固定机位近景/远景：可逐 view 切换 CSM/VSM。"""
        name = spec.get("name", "views")
        views = spec.get("views") or []
        if not views:
            return
        player = self._player_pos()
        for i, v in enumerate(views):
            label = v.get("label") or f"{name}_{i:02d}"
            mode = v.get("shadow_mode")
            if mode is not None:
                self.cmd({"cmd": "config.set", "key": "shadow_mode", "value": int(mode)})
                self.cmd({"cmd": "wait", "frames": int(v.get("mode_settle_frames", 120))})

            eye = self._resolve_pos(v, "eye", player, [0.0, 2.0, 4.0])
            target = self._resolve_pos(v, "look_at", player, [0.0, 0.5, 0.0])
            self.cmd({"cmd": "camera.set", "eye": eye, "look_at": target,
                      "spectator": True})
            self.cmd({"cmd": "wait", "frames": int(v.get("settle_frames", 30))})
            self.screenshot(label, v.get("passes", ["final", "shadowvis"]))
            self.stats(label)

            tf = int(v.get("temporal_frames", 0))
            if tf >= 2:
                self.run_temporal({
                    "name": label,
                    "frames": tf,
                    "pass": v.get("temporal_pass", "final"),
                })

    def run_flight(self, spec: dict[str, Any]) -> None:
        """远离原点长距离直线飞行性能门禁：记录全路程帧时间 + 到达后恢复情况。

        spec: name, start[x,y,z], distance(沿 +X), duration_sec(真实时间推进，模拟移动速度)
              或 frames(按帧推进), recovery_sec, shadow_mode(-1保持默认), yaw/pitch,
              min_end_distance_chunks(默认20), recovery_fps_window_sec(default 1.0)。
        把飞行/恢复/最终稳态的 trace 写入 self.flights，并追加 metrics 记录供报告汇总。
        """
        name = spec.get("name", "flight")
        start = [float(x) for x in (spec.get("start") or [-100.0, 120.0, -100.0])]
        distance = float(spec.get("distance", 500.0))
        end = [start[0] + distance, start[1], start[2]]
        yaw = float(spec.get("yaw", 0.0))
        pitch = float(spec.get("pitch", -28.0))
        frames = int(spec.get("frames", 1200))
        duration_sec = float(spec.get("duration_sec", 0.0) or 0.0)
        recovery_sec = float(spec.get("recovery_sec", 4.0))
        shadow_mode = int(spec.get("shadow_mode", -1))
        min_end_chunks = float(spec.get("min_end_distance_chunks", 20.0))
        settle_timeout = float(spec.get("settle_timeout_sec", 20.0))

        self.cmd({"cmd": "wait_until", "loaded_chunks": 25, "timeout_ms": 120000})
        self.cmd({"cmd": "time.set", "hours": 9.0, "freeze": True})
        self.cmd({"cmd": "player.spectator", "enabled": True})
        if shadow_mode >= 0:
            self.cmd({"cmd": "config.set", "key": "shadow_mode", "value": shadow_mode})
            self.cmd({"cmd": "wait", "frames": 60})
        self.cmd({"cmd": "camera.set", "eye": start, "yaw": yaw, "pitch": pitch,
                  "spectator": True})
        # 等起点区域加载稳定
        self.cmd({"cmd": "wait_until", "loaded_chunks": int(spec.get("settle_chunks", 1089)),
                  "timeout_ms": int(settle_timeout * 1000)})
        self.cmd({"cmd": "wait_until", "mesh_in_flight": 0, "light_in_flight": 0,
                  "pending_light_changes": 0, "timeout_ms": int(settle_timeout * 1000)})
        self.cmd({"cmd": "wait", "frames": 30})
        st0 = self.cmd({"cmd": "stats"})["result"]
        t_start0 = time.time()
        self.metrics.append({"checkpoint": f"{name}_start", "result": st0})
        self.metrics_log.write(json.dumps({"checkpoint": f"{name}_start", "result": st0},
                                          ensure_ascii=False) + "\n")
        self.metrics_log.flush()

        # 飞行阶段
        self.cmd({"cmd": "trace.start"})
        anim = {"cmd": "camera.animate", "async": True, "frames": frames,
                "from_eye": start, "to_eye": end,
                "from_yaw": yaw, "to_yaw": yaw,
                "from_pitch": pitch, "to_pitch": pitch}
        if duration_sec > 0:
            anim["duration_sec"] = duration_sec
        self.cmd(anim)
        timeline = []
        last_sample = 0.0
        flight_start = time.time()
        while time.time() - flight_start < 600.0:
            st = self.cmd({"cmd": "stats"})["result"]
            now = time.time()
            if now - last_sample >= 1.0:
                last_sample = now
                timeline.append({"t": round(now - flight_start, 2),
                                 "fps": round(float(st.get("fps", 0.0)), 1),
                                 "chunks": st.get("chunks")})
            if not st.get("anim_running", False):
                break
            self.cmd({"cmd": "wait", "frames": 15})
        flight_trace = self.cmd({"cmd": "trace.stop", "include_samples": False})["result"]
        flight_sec = time.time() - flight_start
        self.log(f"[flight] {name}: flight {flight_sec:.2f}s fps={flight_trace.get('fps_avg', 0):.1f} "
                 f"avg={flight_trace.get('avg_ms', 0):.2f}ms p99={flight_trace.get('p99_ms', 0):.2f}ms "
                 f"max={flight_trace.get('max_ms', 0):.2f}ms over20={flight_trace.get('over_20ms')}")

        # 到达后恢复观察：每窗口统计 FPS 与 chunks；记录首次 active>=1089 的时间
        recovery = []
        settle_sec = None
        rec_start = time.time()
        while time.time() - rec_start < recovery_sec:
            w0 = time.time()
            self.cmd({"cmd": "trace.start"})
            while time.time() - w0 < 1.0:
                self.cmd({"cmd": "wait", "frames": 15})
            tr = self.cmd({"cmd": "trace.stop"})["result"]
            st = self.cmd({"cmd": "stats"})["result"]
            c = st.get("chunks", {})
            t_rel = time.time() - rec_start
            if settle_sec is None and int(c.get("active", 0)) >= int(spec.get("settle_chunks", 1089)):
                settle_sec = round(t_rel, 2)
            rec = {"t": round(t_rel, 2), "fps": round(float(tr.get("fps_avg", 0.0)), 1),
                   "avg_ms": round(float(tr.get("avg_ms", 0.0)), 2),
                   "p99_ms": round(float(tr.get("p99_ms", 0.0)), 2),
                   "max_ms": round(float(tr.get("max_ms", 0.0)), 2),
                   "chunks": c, "fps_stat": st.get("fps")}
            recovery.append(rec)
            self.metrics.append({"checkpoint": f"{name}_recovery_{len(recovery)}",
                                 "result": {**st, "fps": rec["fps"]}})
            self.metrics_log.write(json.dumps(
                {"checkpoint": f"{name}_recovery_{len(recovery)}",
                 "result": {"fps": rec["fps"], "chunks": c}}, ensure_ascii=False) + "\n")
            self.metrics_log.flush()
            self.log(f"[flight] {name}: recovery t={t_rel:.1f}s fps={rec['fps']:.1f} "
                     f"loaded={c.get('loaded')} active={c.get('active')} "
                     f"mesh_in_flight={c.get('mesh_in_flight')}")

        # 最终稳态 trace
        w0 = time.time()
        self.cmd({"cmd": "trace.start"})
        while time.time() - w0 < 2.0:
            self.cmd({"cmd": "wait", "frames": 15})
        final_trace = self.cmd({"cmd": "trace.stop"})["result"]
        stf = self.cmd({"cmd": "stats"})["result"]
        self.log(f"[flight] {name}: final fps={final_trace.get('fps_avg', 0):.1f} "
                 f"p99={final_trace.get('p99_ms', 0):.2f}ms")

        end_chunks_from_origin = max(abs(end[0]), abs(end[2])) / 16.0
        rec_fps = [r["fps"] for r in recovery]
        recov_min = min(rec_fps) if rec_fps else 0.0
        recov_last = rec_fps[-1] if rec_fps else 0.0
        record = {
            "name": name, "start": start, "end": end, "distance": distance,
            "duration_sec": duration_sec, "frames": frames, "shadow_mode": shadow_mode,
            "flight_sec": round(flight_sec, 2), "flight": flight_trace,
            "timeline": timeline, "recovery": recovery,
            "recovery_fps_min": recov_min, "recovery_fps_last": recov_last,
            "settle_sec": settle_sec, "final": final_trace,
            "final_stats": stf.get("chunks"),
            "end_distance_chunks": round(end_chunks_from_origin, 2),
        }
        self.flights.append(record)

    def run_path(self, spec: dict[str, Any]) -> None:
        """沿一条直线偏移路径移动相机，在每个采样点截图（抓移动中的阴影/条纹）。"""
        name = spec.get("name", "path")
        player = self._player_pos()
        mode = spec.get("shadow_mode")
        if mode is not None:
            self.cmd({"cmd": "config.set", "key": "shadow_mode", "value": int(mode)})
            self.cmd({"cmd": "wait", "frames": int(spec.get("mode_settle_frames", 120))})

        start = spec.get("start_offset") or [-5.0, 2.0, 5.0]
        end = spec.get("end_offset") or [5.0, 2.0, 5.0]
        look = spec.get("look_at_offset") or [0.0, 0.0, 10.0]
        shots = max(2, int(spec.get("shots", 5)))
        settle = int(spec.get("settle_frames", 10))
        passes = spec.get("passes", ["final", "shadowvis"])

        for i in range(shots):
            t = i / (shots - 1)
            eye = [player[j] + float(start[j]) * (1.0 - t) + float(end[j]) * t
                   for j in range(3)]
            target = [player[j] + float(look[j]) for j in range(3)]
            self.cmd({"cmd": "camera.set", "eye": eye, "look_at": target,
                      "spectator": True})
            self.cmd({"cmd": "wait", "frames": settle})
            label = f"{name}_{i:02d}"
            self.screenshot(label, passes)
            self.stats(label)

        tf = int(spec.get("temporal_frames", 0))
        if tf >= 2:
            self.run_temporal({"name": f"{name}_end", "frames": tf, "pass": "final"})

    def run_diff(self, spec: dict[str, Any]) -> None:
        name = spec.get("name", f"diff_{len(self.diffs)}")
        a = _subst(spec["a"], self.run_dir)
        b = _subst(spec["b"], self.run_dir)
        if not Path(a).exists() or not Path(b).exists():
            self.errors.append(f"diff 文件不存在: {a} / {b}")
            return
        res = analysis.diff_images(a, b, self.analysis_dir, name)
        self.diffs.append(res)
        self.log(f"[diff] {name}: mean={res['mean_abs_diff']:.3f} "
                 f"max={res['max_abs_diff']:.1f} changed={res['changed_ratio_gt_8']:.3%}")

    # ---- RenderDoc 抓帧 ----
    def run_renderdoc(self, spec: dict[str, Any]) -> None:
        settle = int(spec.get("settle_frames", 0))
        if settle > 0:
            self.cmd({"cmd": "wait", "frames": settle})
        frames = int(spec.get("frames", 1))
        reply = self.cmd({"cmd": "renderdoc.capture", "frames": frames}, timeout=30.0)
        res = reply.get("result", {})
        if not res.get("ok", False):
            self.errors.append(f"renderdoc.capture 失败: {res.get('error')}")
            self.log(f"[renderdoc] capture failed: {res.get('error')}")
            return

        wait_sec = float(spec.get("wait_sec", 2.0))
        time.sleep(wait_sec)

        cap_dir = self.run_dir / "captures"
        caps = sorted(cap_dir.glob("*.rdc")) if cap_dir.exists() else []
        if not caps:
            self.warnings.append("renderdoc.capture 已触发，但 captures/ 下没有 .rdc（看 engine.log）")
        for p in caps:
            rec = {"path": str(p), "size_bytes": p.stat().st_size}
            # 避免重复记录同一文件
            if not any(c["path"] == rec["path"] for c in self.captures):
                self.captures.append(rec)
            self.log(f"[renderdoc] {p} ({rec['size_bytes']} bytes)")

    # ---- 断言 ----
    def evaluate_assertions(self) -> None:
        summary = analysis.summarize_metrics(self.metrics)

        def add(name: str, ok: bool, detail: Any) -> None:
            self.assertions.append({"name": name, "ok": bool(ok), "detail": detail})
            self.log(f"[assert] {name}: {'PASS' if ok else 'FAIL'} ({detail})")

        for spec in self.assert_specs:
            if "fps_min" in spec:
                v = summary.get("fps")
                ok = bool(v and v["min"] >= float(spec["fps_min"]))
                add("fps_min", ok, {"required": spec["fps_min"], "actual": v})
            if "not_black" in spec:
                # 只检查正常颜色 pass；shadowvis/depth/ao 是单通道调试图，天然偏暗。
                bad = [s for s in self.shots
                       if s.get("pass") in ("final", "lighting") and s.get("stats")
                       and (s["stats"]["mean"] < 2.0 or s["stats"]["std"] < 1.0)]
                add("not_black", len(bad) == 0,
                    {"bad_shots": [f"{s['name']}/{s['pass']}" for s in bad]})
            if "vsm_overflow_max" in spec:
                v = summary.get("vsm_overflow_pages")
                ok = bool(v is None or v["max"] <= int(spec["vsm_overflow_max"]))
                add("vsm_overflow_max", ok, {"required": spec["vsm_overflow_max"], "actual": v})
            if "max_temporal_std" in spec:
                worst = max((t.get("max_std", 0.0) for t in self.temporal), default=0.0)
                add("max_temporal_std", worst <= float(spec["max_temporal_std"]),
                    {"required": spec["max_temporal_std"], "actual": worst})
            if "max_temporal_p99" in spec:
                worst = max((t.get("p99_std", 0.0) for t in self.temporal), default=0.0)
                add("max_temporal_p99", worst <= float(spec["max_temporal_p99"]),
                    {"required": spec["max_temporal_p99"], "actual": worst})
            if "no_gl_errors" in spec:
                n = summary.get("gl_error_count", 0)
                nv = summary.get("validation_error_count", 0)
                add("no_gl_errors", n == 0 and nv == 0,
                    {"gl_error_count": n, "validation_error_count": nv})
            if "min_chunks_loaded" in spec:
                v = summary.get("chunks_loaded")
                ok = bool(v and v["max"] >= int(spec["min_chunks_loaded"]))
                add("min_chunks_loaded", ok, {"required": spec["min_chunks_loaded"], "actual": v})
            if "max_diff_mean" in spec:
                worst = max((d.get("mean_abs_diff", 0.0) for d in self.diffs), default=0.0)
                add("max_diff_mean", worst <= float(spec["max_diff_mean"]),
                    {"required": spec["max_diff_mean"], "actual": worst})
            if "max_diff_changed_ratio" in spec:
                worst = max((d.get("changed_ratio_gt_8", 0.0) for d in self.diffs), default=0.0)
                add("max_diff_changed_ratio", worst <= float(spec["max_diff_changed_ratio"]),
                    {"required": spec["max_diff_changed_ratio"], "actual": worst})
            if ("max_shadowvis_stripe_ratio" in spec
                    or "max_shadowvis_delta" in spec):
                # 同机位 VSM/CSM shadowvis 配对。最终图 diff 会被大核 PCF 模糊欺骗；
                # shadowvis 的规则斜纹几乎不会被最终图 diff 抓住。
                shadow = [s for s in self.shots
                          if s.get("pass") == "shadowvis" and s.get("stats")]
                by_name = {s.get("name", ""): s for s in shadow}
                pairs = []
                for s in shadow:
                    nm = str(s.get("name", ""))
                    if "vsm" not in nm:
                        continue
                    csm_name = nm.replace("vsm", "csm", 1)
                    c = by_name.get(csm_name)
                    if not c:
                        continue
                    vst = s.get("stats") or {}
                    cst = c.get("stats") or {}
                    vm = float(vst.get("stripe_score_median", 0.0))
                    cm = float(cst.get("stripe_score_median", 0.0))
                    pairs.append({
                        "vsm": nm,
                        "csm": csm_name,
                        "vsm_stripe": vm,
                        "csm_stripe": cm,
                        "ratio": (vm / cm) if cm > 1e-9 else 0.0,
                        "vsm_mean": float(vst.get("mean", 0.0)),
                        "csm_mean": float(cst.get("mean", 0.0)),
                        "mean_delta": abs(float(vst.get("mean", 0.0)) - float(cst.get("mean", 0.0))),
                    })
                if "max_shadowvis_stripe_ratio" in spec:
                    limit = float(spec["max_shadowvis_stripe_ratio"])
                    worst = max((p["ratio"] for p in pairs), default=0.0)
                    add("max_shadowvis_stripe_ratio", bool(pairs) and worst <= limit,
                        {"required": limit, "actual": worst, "pairs": pairs})
                if "max_shadowvis_delta" in spec:
                    limit = float(spec["max_shadowvis_delta"])
                    worst = max((p["mean_delta"] for p in pairs), default=0.0)
                    add("max_shadowvis_delta", bool(pairs) and worst <= limit,
                        {"required": limit, "actual": worst, "pairs": pairs})
            if any(k in spec for k in ("flight_fps_min", "flight_p99_ms_max",
                                        "flight_recovery_fps_min", "flight_settle_sec_max",
                                        "flight_end_distance_chunks_min",
                                        "flight_max_ms_max")):
                fl = self.flights[-1] if self.flights else None
                if not fl:
                    add("flight_assertions", False, {"error": "no flight step executed"})
                else:
                    if "flight_fps_min" in spec:
                        v = float(fl["flight"].get("fps_avg", 0.0))
                        add("flight_fps_min", v >= float(spec["flight_fps_min"]),
                            {"required": spec["flight_fps_min"], "actual": round(v, 1)})
                    if "flight_p99_ms_max" in spec:
                        v = float(fl["flight"].get("p99_ms", 0.0))
                        add("flight_p99_ms_max", v <= float(spec["flight_p99_ms_max"]),
                            {"required": spec["flight_p99_ms_max"], "actual": round(v, 2)})
                    if "flight_max_ms_max" in spec:
                        v = float(fl["flight"].get("max_ms", 0.0))
                        add("flight_max_ms_max", v <= float(spec["flight_max_ms_max"]),
                            {"required": spec["flight_max_ms_max"], "actual": round(v, 2)})
                    if "flight_recovery_fps_min" in spec:
                        v = float(fl.get("recovery_fps_min", 0.0))
                        add("flight_recovery_fps_min", v >= float(spec["flight_recovery_fps_min"]),
                            {"required": spec["flight_recovery_fps_min"], "actual": round(v, 1),
                             "recovery": [r["fps"] for r in fl.get("recovery", [])]})
                    if "flight_settle_sec_max" in spec:
                        v = fl.get("settle_sec")
                        ok = v is not None and float(v) <= float(spec["flight_settle_sec_max"])
                        add("flight_settle_sec_max", ok,
                            {"required": spec["flight_settle_sec_max"], "actual": v})
                    if "flight_end_distance_chunks_min" in spec:
                        v = float(fl.get("end_distance_chunks", 0.0))
                        add("flight_end_distance_chunks_min",
                            v >= float(spec["flight_end_distance_chunks_min"]),
                            {"required": spec["flight_end_distance_chunks_min"],
                             "actual": v, "end": fl.get("end")})
            if "vsm_csm_fps_ratio_min" in spec:
                import statistics
                csm_vals, vsm_vals = [], []
                for m in self.metrics:
                    res = m.get("result") or {}
                    cp = str(m.get("checkpoint", ""))
                    if cp.startswith("csm"):
                        csm_vals.append(float(res.get("fps", 0.0)))
                    elif cp.startswith("vsm"):
                        vsm_vals.append(float(res.get("fps", 0.0)))
                csm_fps = statistics.median(csm_vals) if csm_vals else None
                vsm_fps = statistics.median(vsm_vals) if vsm_vals else None
                ratio = (vsm_fps / csm_fps) if (csm_fps and vsm_fps is not None) else 0.0
                add("vsm_csm_fps_ratio_min", ratio >= float(spec["vsm_csm_fps_ratio_min"]),
                    {"required": spec["vsm_csm_fps_ratio_min"], "actual": ratio,
                     "csm_fps": csm_fps, "vsm_fps": vsm_fps,
                     "csm_samples": csm_vals, "vsm_samples": vsm_vals})
            if "shadowvis_delta_max" in spec:
                # CSM/VSM 同机位的 shadowvis 均值差：VSM 大面积误遮挡时该值会非常大。
                csm = None
                vsm = None
                for s in self.shots:
                    if s.get("pass") != "shadowvis" or not s.get("stats"):
                        continue
                    nm = (s.get("name") or "").lower()
                    if nm.endswith("csm"):
                        csm = s
                    elif nm.endswith("vsm"):
                        vsm = s
                if csm and vsm:
                    delta = abs(float(csm["stats"]["mean"]) - float(vsm["stats"]["mean"]))
                    add("shadowvis_delta_max", delta <= float(spec["shadowvis_delta_max"]),
                        {"required": spec["shadowvis_delta_max"], "actual": delta,
                         "csm_mean": csm["stats"]["mean"], "vsm_mean": vsm["stats"]["mean"]})
                else:
                    add("shadowvis_delta_max", False,
                        {"error": "missing *_csm / *_vsm shadowvis shots"})

        # Vulkan Validation Error 在 harness 层统一视为门禁错误（GL 后端该列表恒空）
        vcount = summary.get("validation_error_count", 0)
        add("no_validation_errors", vcount == 0, {"validation_error_count": vcount})
        if vcount > 0:
            msgs = []
            for m in self.metrics:
                res = m.get("result") or {}
                ve = res.get("validation_errors")
                if isinstance(ve, list):
                    msgs.extend(str(x) for x in ve)
            detail = f"validation_errors 非空: {vcount} 条"
            if msgs:
                detail += f"（首条: {msgs[0]}）"
            self.errors.append(detail)

        # 没有显式断言时，至少保证不崩、不是黑屏
        if not self.assert_specs:
            self.evaluate_assertions_default()

    def evaluate_assertions_default(self) -> None:
        bad = [s for s in self.shots
               if s.get("pass") in ("final", "lighting") and s.get("stats")
               and (s["stats"]["mean"] < 2.0 or s["stats"]["std"] < 1.0)]
        self.assertions.append({
            "name": "not_black",
            "ok": len(bad) == 0,
            "detail": {"bad_shots": [f"{s['name']}/{s['pass']}" for s in bad]},
        })

    def result(self, scenario_name: str, started: float) -> dict[str, Any]:
        self.evaluate_assertions()
        ok = all(a["ok"] for a in self.assertions) and not self.errors
        return {
            "scenario": scenario_name,
            "run_dir": str(self.run_dir),
            "started": started,
            "duration_sec": round(time.time() - started, 2),
            "commands": self.command_count,
            "shots": self.shots,
            "metrics": self.metrics,
            "temporal": self.temporal,
            "diffs": self.diffs,
            "captures": self.captures,
            "flights": self.flights,
            "assertions": self.assertions,
            "warnings": self.warnings,
            "errors": self.errors,
            "ok": ok,
        }


def run_scenario(session, scenario: dict[str, Any], run_dir: str | Path,
                 log: Callable[[str], None] = print) -> dict[str, Any]:
    started = time.time()
    runner = ScenarioRunner(session, run_dir, log=log)
    name = scenario.get("name", "scenario")
    try:
        for step in scenario.get("steps", []):
            runner.run_step(step)
    except Exception as e:
        runner.errors.append(str(e))
        log(f"[error] {e}")
    finally:
        res = runner.result(name, started)
        runner.close()
        (Path(run_dir) / "scenario_result.json").write_text(
            json.dumps(res, ensure_ascii=False, indent=2), encoding="utf-8")
    return res
