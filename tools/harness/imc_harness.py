#!/usr/bin/env python3
"""iMc 自动化测试 harness 命令行入口。

常用：
  python tools/harness/imc_harness.py build --rebuild
  python tools/harness/imc_harness.py run --scenario shadow_static
  python tools/harness/imc_harness.py run --scenario shadow_orbit --keep-running
  python tools/harness/imc_harness.py session stats --run runs/<id>
  python tools/harness/imc_harness.py session shot --run runs/<id> --pass final --name look1
  python tools/harness/imc_harness.py session stop --run runs/<id>
"""

from __future__ import annotations

import argparse
import json
import shutil
import subprocess
import sys
import time
from pathlib import Path

import analysis
import client
import report
import scenario as scenario_mod


HERE = Path(__file__).resolve().parent
SCENARIO_DIR = HERE / "scenarios"
CASES_DIR = HERE / "cases"
BASELINE_DIR = HERE / "baselines"


def log(msg: str) -> None:
    print(msg, flush=True)


def _fix_cli_text(s: str) -> str:
    """PowerShell 5.1 有时把 UTF-8 参数按 GBK 解码；这里做一次可逆修复。"""
    if not s:
        return s
    try:
        return s.encode("gbk").decode("utf-8")
    except Exception:
        return s


def load_scenario(name_or_path: str) -> dict:
    p = Path(name_or_path)
    if not p.exists():
        p = SCENARIO_DIR / f"{name_or_path}.json"
    if not p.exists():
        raise FileNotFoundError(f"找不到场景: {name_or_path}（也查了 {SCENARIO_DIR}）")
    return json.loads(p.read_text(encoding="utf-8-sig"))


def write_json(path: Path, obj) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(obj, ensure_ascii=False, indent=2), encoding="utf-8")


def cmd_build(args) -> int:
    res = client.build(args.config, rebuild=args.rebuild, clean=args.clean,
                       skip_if_unchanged=args.skip_if_unchanged)
    if args.json:
        print(json.dumps(res, ensure_ascii=False, indent=2))
    else:
        log(f"[build] ok={res['ok']} skipped={res.get('skipped')} "
            f"duration={res.get('duration_sec')}s")
        for e in res.get("errors", []):
            log("  " + e)
    return 0 if res["ok"] else 1


def cmd_run(args) -> int:
    if args.case:
        cp = CASES_DIR / f"{args.case}.json"
        if not cp.exists():
            # 允许 --case wall_stripe 命中 cases/case_wall_stripe.json
            alt = CASES_DIR / f"case_{args.case}.json"
            if alt.exists():
                cp = alt
                args.case = cp.stem
        if not cp.exists():
            raise SystemExit(f"找不到 case: {cp}")
        case = json.loads(cp.read_text(encoding="utf-8-sig"))
        args.seed = int(case.get("seed", args.seed))
        args.world = case.get("world", args.world)
        scen = {
            "name": f"case_{args.case}",
            "description": case.get("note", ""),
            "steps": [
                {"case": {"name": args.case, "settle_frames": 300,
                          "settle_sleep": 1.0,
                          "passes": ["final", "shadowvis", "lighting", "depth"],
                          "temporal_frames": 8}},
                {"assert": {"fps_min": 100, "not_black": True,
                            "no_gl_errors": True, "max_temporal_std": 30}},
            ],
        }
    else:
        if not args.scenario:
            raise SystemExit("需要 --scenario 或 --case")
        scen = load_scenario(args.scenario)
    name = scen.get("name", "case" if args.case else Path(args.scenario).stem)
    repo = client.repo_root()
    run_dir = Path(args.out) if args.out else (
        HERE / "runs" / f"{time.strftime('%Y%m%d-%H%M%S')}_{name}")

    build_res = None
    if not args.skip_build:
        log("[build] building...")
        build_res = client.build(args.config, rebuild=args.rebuild,
                                 skip_if_unchanged=not args.rebuild)
        write_json(run_dir / "build.json", build_res)
        if not build_res["ok"]:
            log("[build] FAILED")
            for e in build_res.get("errors", []):
                log("  " + e)
            return 1
        log(f"[build] ok ({'skipped' if build_res.get('skipped') else build_res.get('duration_sec')})")

    run_dir.mkdir(parents=True, exist_ok=True)
    write_json(run_dir / "scenario.json", scen)

    session = client.Session(repo=repo, run_dir=run_dir, port=args.port)
    keep = False
    try:
        ping = session.start(config=args.config, world=args.world, seed=args.seed,
                             no_temporal=not args.allow_temporal,
                             fixed_dt=None if args.no_fixed_dt else args.fixed_dt,
                             renderdoc=args.renderdoc,
                             renderdoc_cmd=Path(args.renderdoc_cmd) if args.renderdoc_cmd else None,
                             lock_input=True)
        log(f"[game] ready: {ping.get('result', ping)}")
        res = scenario_mod.run_scenario(session, scen, run_dir, log=log)
        if args.rdoc_probe:
            probe_captures(run_dir, res.get("captures", []), log)
        verdict = report.generate(run_dir, build_res)
        log(f"[report] {run_dir / 'report.md'}")
        log(f"[verdict] ok={verdict['ok']}")
        if args.keep_running:
            keep = True
            session.detach_client()
            write_json(run_dir / "session.json", {
                "run_dir": str(run_dir),
                "port": session.port,
                "pid": session.game.proc.pid if session.game and session.game.proc else None,
                "config": args.config,
                "scenario": name,
                "seed": args.seed,
                "started": time.time(),
            })
            log(f"[session] 游戏保持运行，端口 {session.port}；用 session 子命令继续操作")
        return 0 if verdict["ok"] else 2
    finally:
        if not keep:
            session.stop()


def _pid_alive(pid) -> bool:
    if not pid:
        return False
    try:
        out = subprocess.run(["tasklist", "/FI", f"PID eq {int(pid)}"],
                             capture_output=True, text=True,
                             encoding="utf-8", errors="replace").stdout
        return str(int(pid)) in out
    except Exception:
        return False


def _session_status(st: dict) -> str:
    """alive=端口可 ping；unresponsive=PID 在但端口不通；stale=进程/端口都没了。"""
    port = st.get("port")
    if port:
        try:
            c = client.HarnessClient(int(port), timeout=1.5)
            try:
                r = c.cmd({"cmd": "ping"}, timeout=2.0)
                if r.get("ok"):
                    return "alive"
            finally:
                c.close()
        except Exception:
            pass
    if _pid_alive(st.get("pid")):
        return "unresponsive"
    return "stale"


def _load_session(run_dir: str, require_alive: bool = True) -> dict:
    p = Path(run_dir) / "session.json"
    if not p.exists():
        lines = [
            f"没有 session.json: {p}",
            "先启动一个可交互会话：",
            f"  python tools/harness/imc_harness.py session start --out {run_dir} --seed 12345",
        ]
        existing = sorted((HERE / "runs").glob("*/session.json"))
        if existing:
            lines.append("当前已有的会话：")
            for q in existing:
                lines.append(f"  --run {q.parent}")
        raise FileNotFoundError("\n".join(lines))
    st = json.loads(p.read_text(encoding="utf-8-sig"))
    if require_alive:
        status = _session_status(st)
        if status != "alive":
            hint = ("进程还在但端口不通；可运行 session stop --run " + run_dir
                    if status == "unresponsive"
                    else "进程和端口都已不存在；这是残留 session.json")
            raise FileNotFoundError(
                f"会话不可用（{status}）：{hint}\n"
                f"重新启动：python tools/harness/imc_harness.py session start --out {run_dir} --seed 12345")
    return st


def _short_cmd(port: int, payload: dict, timeout: float = 60.0) -> dict:
    c = client.HarnessClient(port, timeout=timeout)
    try:
        return c.cmd(payload, timeout=timeout)
    finally:
        c.close()


def cmd_session(args) -> int:
    if args.session_cmd == "start":
        repo = client.repo_root()
        run_dir = Path(args.out) if args.out else (
            HERE / "runs" / f"{time.strftime('%Y%m%d-%H%M%S')}_session")
        existing = run_dir / "session.json"
        if existing.exists():
            try:
                old = json.loads(existing.read_text(encoding="utf-8-sig"))
                status = _session_status(old)
            except Exception:
                status = "stale"
            if status in ("alive", "unresponsive"):
                raise SystemExit(
                    f"该目录已有会话（{status}）：{run_dir}\n"
                    f"先运行 session stop --run {run_dir}，或换一个 --out")
            stale = run_dir / f"session.stale.{time.strftime('%Y%m%d-%H%M%S')}.json"
            existing.rename(stale)
            log(f"[session] 清理残留会话 -> {stale.name}")
        build_res = None
        if not args.skip_build:
            build_res = client.build(args.config, rebuild=args.rebuild)
            write_json(run_dir / "build.json", build_res)
            if not build_res["ok"]:
                log("[build] FAILED")
                return 1
        session = client.Session(repo=repo, run_dir=run_dir, port=args.port)
        ping = session.start(config=args.config, world=args.world, seed=args.seed,
                             no_temporal=not args.allow_temporal,
                             renderdoc=args.renderdoc,
                             renderdoc_cmd=Path(args.renderdoc_cmd) if args.renderdoc_cmd else None,
                             lock_input=args.lock_input)
        session.detach_client()
        write_json(run_dir / "session.json", {
            "run_dir": str(run_dir),
            "port": session.port,
            "pid": session.game.proc.pid if session.game and session.game.proc else None,
            "config": args.config,
            "world": session.world_name,
            "seed": session.seed,
            "started": time.time(),
        })
        log(f"[session] ready on port {session.port}, run_dir={run_dir}")
        log("[session] 游戏已启动并保持运行。现在去游戏窗口手动移动/观察。")
        log("[session] 到达异常位置后，在命令行运行：")
        log(f"  python tools/harness/imc_harness.py session case --run {run_dir} --name ground_grazing --note \"近景地面条纹\"")
        log("[session] 结束游戏：")
        log(f"  python tools/harness/imc_harness.py session stop --run {run_dir}")
        log(json.dumps(ping.get("result", ping), ensure_ascii=False))
        return 0

    if args.session_cmd == "list":
        found = sorted((HERE / "runs").glob("*/session.json"))
        if not found:
            log("没有可用的会话；先运行 session start")
            return 0
        for q in found:
            try:
                st = json.loads(q.read_text(encoding="utf-8-sig"))
            except Exception:
                continue
            status = _session_status(st)
            log(f"{q.parent}	{status}	port={st.get('port')} pid={st.get('pid')} world={st.get('world')} seed={st.get('seed')}")
            if status == "stale" and getattr(args, "clean", False):
                dst = q.parent / f"session.stale.{time.strftime('%Y%m%d-%H%M%S')}.json"
                q.rename(dst)
                log(f"  [clean] stale -> {dst.name}")
        return 0

    if args.session_cmd == "stop":
        st = _load_session(args.run, require_alive=False)
        status = _session_status(st)
        if status == "alive":
            try:
                _short_cmd(st["port"], {"cmd": "quit"}, timeout=10.0)
            except Exception as e:
                log(f"[session] quit 失败（可能已退出）: {e}")
            time.sleep(1.0)
        pid = st.get("pid")
        if _pid_alive(pid):
            subprocess.run(["taskkill", "/PID", str(pid), "/T", "/F"],
                           capture_output=True)
        p = Path(args.run) / "session.json"
        if p.exists():
            p.unlink()
        log(f"[session] stopped ({status})；session.json 已清理")
        return 0

    if args.session_cmd == "cmd":
        st = _load_session(args.run)
        if args.json_file:
            text = Path(args.json_file).read_text(encoding="utf-8-sig")
        else:
            text = args.json
        if not text:
            raise SystemExit("session cmd 需要 --json 或 --json-file")
        payload = json.loads(text.lstrip("﻿"))
        reply = _short_cmd(st["port"], payload, timeout=args.timeout)
        print(json.dumps(reply, ensure_ascii=False, indent=2))
        return 0 if reply.get("ok") else 2

    if args.session_cmd == "shot":
        st = _load_session(args.run)
        run_dir = Path(st["run_dir"])
        raw = run_dir / "raw" / f"{args.name}.ppm"
        passes = args.pass_ or ["final"]
        reply = _short_cmd(st["port"], {"cmd": "screenshot", "path": str(raw),
                                        "pass": passes}, timeout=args.timeout)
        print(json.dumps(reply, ensure_ascii=False, indent=2))
        if not reply.get("ok"):
            return 2
        out_dir = run_dir / "shots"
        out_dir.mkdir(parents=True, exist_ok=True)
        for f in reply.get("result", {}).get("files", []):
            ppm = Path(f["path"])
            if ppm.exists():
                png = out_dir / f"{args.name}_{f['pass']}.png"
                analysis.ppm_to_png(ppm, png)
                log(str(png))
        return 0

    if args.session_cmd == "stats":
        st = _load_session(args.run)
        reply = _short_cmd(st["port"], {"cmd": "stats"}, timeout=args.timeout)
        print(json.dumps(reply, ensure_ascii=False, indent=2))
        return 0 if reply.get("ok") else 2

    if args.session_cmd == "case":
        st = _load_session(args.run)
        reply = _short_cmd(st["port"], {"cmd": "stats"}, timeout=args.timeout)
        if not reply.get("ok"):
            print(json.dumps(reply, ensure_ascii=False, indent=2))
            return 2
        r = reply.get("result", {})
        time_info = r.get("time") or {}
        vsm = r.get("vsm") or {}
        h = r.get("harness") or {}
        note = _fix_cli_text(args.note or "")
        if getattr(args, "note_file", None):
            note = Path(args.note_file).read_text(encoding="utf-8-sig")
        sun_moving = bool(time_info.get("sun_moving")) and float(time_info.get("scale") or 0.0) != 0.0
        case = {
            "name": args.name,
            "note": note,
            "created_at": time.time(),
            "world": st.get("world"),
            "seed": st.get("seed"),
            "config": st.get("config", "Debug"),
            "time_hours": time_info.get("hours"),
            "sun_moving": sun_moving,
            "time_scale": time_info.get("scale"),
            "shadow_mode": vsm.get("shadow_mode"),
            "disable_temporal_effects": h.get("disable_temporal_effects"),
            "camera": r.get("camera"),
            "player": r.get("player"),
            "fps": r.get("fps"),
        }
        CASES_DIR.mkdir(parents=True, exist_ok=True)
        case_path = CASES_DIR / f"{args.name}.json"
        write_json(case_path, case)
        scen = {
            "name": f"case_{args.name}",
            "description": note or f"用户现场: {args.name}",
            "steps": [
                {"case": {"name": args.name, "settle_frames": 300,
                          "settle_sleep": 1.0,
                          "passes": ["final", "shadowvis", "lighting", "depth"],
                          "temporal_frames": 8}},
                {"assert": {"fps_min": 100, "not_black": True,
                            "no_gl_errors": True, "max_temporal_std": 30}},
            ],
        }
        scen_path = SCENARIO_DIR / f"case_{args.name}.json"
        write_json(scen_path, scen)
        log(f"[case] saved {case_path}")
        log(f"[case] scenario {scen_path}")
        log(f"[case] run: python tools/harness/imc_harness.py run --scenario case_{args.name} --seed {case.get('seed')} --world {case.get('world')}")
        return 0

    raise ValueError(args.session_cmd)


def probe_captures(run_dir: Path, captures: list[dict], log=log) -> None:
    """对场景产生的 .rdc 逐个跑 agentic-renderdoc 探针，输出到 renderdoc/<stem>/。"""
    for cap in captures:
        cap_path = Path(cap.get("path", ""))
        if not cap_path.exists():
            continue
        out = run_dir / "renderdoc" / cap_path.stem
        out.mkdir(parents=True, exist_ok=True)
        log(f"[rdoc] probing {cap_path.name} ...")
        try:
            proc = subprocess.run(
                [sys.executable, str(HERE / "rdoc_probe.py"),
                 "--capture", str(cap_path), "--out", str(out)],
                capture_output=True, text=True, encoding="utf-8", errors="replace",
                timeout=900,
            )
            (out / "probe_stdout.txt").write_text(
                (proc.stdout or "") + (proc.stderr or ""), encoding="utf-8")
            if proc.returncode != 0:
                log(f"[rdoc] probe failed (exit {proc.returncode}); see {out / 'probe_stdout.txt'}")
            else:
                log(f"[rdoc] probe -> {out / 'probe.json'}")
        except subprocess.TimeoutExpired:
            log("[rdoc] probe timeout")


def cmd_rdoc(args) -> int:
    cap = Path(args.capture).resolve()
    out = Path(args.out) if args.out else (cap.parent.parent / "renderdoc" / cap.stem)
    proc = subprocess.run(
        [sys.executable, str(HERE / "rdoc_probe.py"),
         "--capture", str(cap), "--out", str(out)],
        text=True, encoding="utf-8", errors="replace",
    )
    return proc.returncode


def cmd_diff(args) -> int:
    out = Path(args.out) if args.out else Path(args.a).parent / "analysis"
    res = analysis.diff_images(args.a, args.b, out, args.name)
    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0


def cmd_baseline(args) -> int:
    if args.baseline_cmd == "save":
        run = Path(args.run)
        dst = BASELINE_DIR / args.name
        dst.mkdir(parents=True, exist_ok=True)
        shots = list((run / "shots").glob("*.png"))
        for png in shots:
            shutil.copy2(png, dst / png.name)
        result = json.loads((run / "scenario_result.json").read_text(encoding="utf-8-sig"))
        summary = analysis.summarize_metrics(result.get("metrics", []))
        write_json(dst / "metrics_summary.json", summary)
        write_json(dst / "meta.json", {
            "name": args.name,
            "source_run": str(run),
            "scenario": result.get("scenario"),
            "saved_at": time.time(),
            "shots": [p.name for p in shots],
        })
        log(f"[baseline] saved {len(shots)} shots -> {dst}")
        return 0

    if args.baseline_cmd == "diff":
        run = Path(args.run)
        base = BASELINE_DIR / args.name
        if not base.exists():
            raise FileNotFoundError(f"基线不存在: {base}")
        out = Path(args.out) if args.out else (run / "analysis" / "baseline")
        out.mkdir(parents=True, exist_ok=True)

        diffs = []
        missing = []
        for png in sorted((run / "shots").glob("*.png")):
            ref = base / png.name
            if not ref.exists():
                missing.append(png.name)
                continue
            diffs.append(analysis.diff_images(ref, png, out, f"baseline_{png.stem}"))

        cur_result = json.loads((run / "scenario_result.json").read_text(encoding="utf-8-sig"))
        cur_summary = analysis.summarize_metrics(cur_result.get("metrics", []))
        base_summary_path = base / "metrics_summary.json"
        base_summary = (json.loads(base_summary_path.read_text(encoding="utf-8-sig"))
                        if base_summary_path.exists() else {})

        compare = {
            "baseline": args.name,
            "run": str(run),
            "images": diffs,
            "missing_in_baseline": missing,
            "metrics_current": cur_summary,
            "metrics_baseline": base_summary,
        }
        write_json(run / "analysis" / f"baseline_{args.name}.json", compare)
        log(f"[baseline] diff {len(diffs)} images, missing {len(missing)} "
            f"-> {out}")
        if diffs:
            worst = max(diffs, key=lambda d: d["mean_abs_diff"])
            log(f"[baseline] worst: {worst['name']} mean={worst['mean_abs_diff']:.3f}")
        print(json.dumps(compare, ensure_ascii=False, indent=2))
        return 0

    raise ValueError(args.baseline_cmd)


def cmd_report(args) -> int:
    v = report.generate(args.run)
    log(f"[verdict] ok={v['ok']} report={v['report']}")
    print(json.dumps(v, ensure_ascii=False, indent=2))
    return 0 if v["ok"] else 2


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="iMc automation harness")
    sub = ap.add_subparsers(dest="command", required=True)

    b = sub.add_parser("build", help="编译 iMc")
    b.add_argument("--config", default="Debug")
    b.add_argument("--rebuild", action="store_true", help="全量重编（兜底陈旧 obj）")
    b.add_argument("--clean", action="store_true")
    b.add_argument("--skip-if-unchanged", action="store_true")
    b.add_argument("--json", action="store_true")
    b.set_defaults(func=cmd_build)

    r = sub.add_parser("run", help="构建并执行一个场景（或 --case 回放用户现场）")
    r.add_argument("--scenario", default=None)
    r.add_argument("--case", default=None, help="回放 tools/harness/cases/<name>.json")
    r.add_argument("--out", default=None)
    r.add_argument("--config", default="Debug")
    r.add_argument("--port", type=int, default=None)
    r.add_argument("--seed", type=int, default=12345)
    r.add_argument("--world", default=None)
    r.add_argument("--skip-build", action="store_true")
    r.add_argument("--rebuild", action="store_true")
    r.add_argument("--fixed-dt", type=float, default=1.0 / 60.0)
    r.add_argument("--no-fixed-dt", action="store_true")
    r.add_argument("--allow-temporal", action="store_true",
                   help="不强制关闭 TAA/AO/阴影时域（场景可再 config.set 覆盖）")
    r.add_argument("--keep-running", action="store_true")
    r.add_argument("--renderdoc", action="store_true",
                   help="用 renderdoccmd capture 启动游戏（启用 GPU 抓帧）")
    r.add_argument("--renderdoc-cmd", default=None, help="renderdoccmd.exe 路径")
    r.add_argument("--rdoc-probe", action="store_true",
                   help="抓帧后自动用 agentic-renderdoc 读取 action/资源/RT")
    r.set_defaults(func=cmd_run)

    s = sub.add_parser("session", help="会话式操作（start/cmd/shot/stats/case/stop）")
    ss = s.add_subparsers(dest="session_cmd", required=True)
    st = ss.add_parser("start")
    st.add_argument("--out", default=None)
    st.add_argument("--config", default="Debug")
    st.add_argument("--port", type=int, default=None)
    st.add_argument("--seed", type=int, default=12345)
    st.add_argument("--world", default=None)
    st.add_argument("--skip-build", action="store_true")
    st.add_argument("--rebuild", action="store_true")
    st.add_argument("--allow-temporal", action="store_true")
    st.add_argument("--renderdoc", action="store_true",
                    help="用 renderdoccmd capture 启动游戏（启用 GPU 抓帧）")
    st.add_argument("--renderdoc-cmd", default=None, help="renderdoccmd.exe 路径")
    st.add_argument("--lock-input", action="store_true",
                    help="忽略物理鼠标/键盘并释放光标（自动化诊断用；手动录 case 不要加）")
    for name in ("cmd", "shot", "stats", "stop"):
        p = ss.add_parser(name)
        p.add_argument("--run", required=True, help="run 目录（含 session.json）")
        p.add_argument("--timeout", type=float, default=60.0)
        if name == "cmd":
            p.add_argument("--json", default=None,
                           help="命令 JSON（PowerShell 下双引号易被吞，推荐 --json-file）")
            p.add_argument("--json-file", default=None, help="从文件读取命令 JSON")
        if name == "shot":
            p.add_argument("--name", required=True)
            p.add_argument("--pass", dest="pass_", action="append",
                           help="可重复；默认 final")
    lp = ss.add_parser("list", help="列出当前可用的 session start 会话")
    lp.add_argument("--clean", action="store_true", help="清理 stale 的 session.json")
    cp = ss.add_parser("case", help="保存当前相机/世界/时间/模式为用户可复现场景")
    cp.add_argument("--run", required=True, help="run 目录（含 session.json）")
    cp.add_argument("--name", required=True, help="case 名称（也用作场景名）")
    cp.add_argument("--note", default="", help="一句话问题描述（PowerShell 中文可能乱码）")
    cp.add_argument("--note-file", default=None, help="从 UTF-8 文件读问题描述")
    cp.add_argument("--timeout", type=float, default=60.0)
    s.set_defaults(func=cmd_session)

    d = sub.add_parser("diff", help="两张图 A/B 差分")
    d.add_argument("--a", required=True)
    d.add_argument("--b", required=True)
    d.add_argument("--out", default=None)
    d.add_argument("--name", default="diff")
    d.set_defaults(func=cmd_diff)

    rp = sub.add_parser("report", help="从 run 目录重新生成报告")
    rp.add_argument("--run", required=True)
    rp.set_defaults(func=cmd_report)

    rd = sub.add_parser("rdoc", help="用 agentic-renderdoc 探针分析一个 .rdc")
    rd.add_argument("--capture", required=True)
    rd.add_argument("--out", default=None)
    rd.set_defaults(func=cmd_rdoc)

    bl = sub.add_parser("baseline", help="保存/对比回归基线")
    bss = bl.add_subparsers(dest="baseline_cmd", required=True)
    bs = bss.add_parser("save")
    bs.add_argument("--run", required=True)
    bs.add_argument("--name", required=True)
    bd = bss.add_parser("diff")
    bd.add_argument("--run", required=True)
    bd.add_argument("--name", required=True)
    bd.add_argument("--out", default=None)
    bl.set_defaults(func=cmd_baseline)

    args = ap.parse_args(argv)
    try:
        return args.func(args)
    except FileNotFoundError as e:
        log(str(e))
        return 2


if __name__ == "__main__":
    sys.exit(main())
