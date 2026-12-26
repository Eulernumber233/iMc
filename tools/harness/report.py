"""把一次运行的结果整理成 agent 可读的 report.md + verdict.json。"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any, Optional

import analysis


def _read_text_safe(path: Path, max_bytes: int = 20000) -> str:
    if not path.exists():
        return ""
    data = path.read_bytes()[-max_bytes:]
    for enc in ("utf-8", "gbk", "latin-1"):
        try:
            return data.decode(enc)
        except UnicodeDecodeError:
            continue
    return data.decode("utf-8", errors="replace")


def _detect_fatal(log_text: str) -> list[str]:
    needles = [
        "Fatal exception",
        "returning to menu",
        "返回主菜单",
        "与服务端的连接已断开",
        "Failed to initialize render system",
        "Window creation failed",
        "Persistent GL context creation failed",
    ]
    return [n for n in needles if n in log_text]


def generate(run_dir: str | Path, build_result: Optional[dict[str, Any]] = None) -> dict[str, Any]:
    run_dir = Path(run_dir)
    result_path = run_dir / "scenario_result.json"
    if not result_path.exists():
        raise FileNotFoundError(f"缺少 {result_path}")
    result = json.loads(result_path.read_text(encoding="utf-8-sig"))

    # 引擎日志里的致命信息也进入门禁：崩溃回菜单 / 渲染系统初始化失败等。
    engine_log = _read_text_safe(run_dir / "engine.log", 100000)
    fatal = _detect_fatal(engine_log)
    if fatal:
        result.setdefault("errors", []).extend(f"engine fatal: {f}" for f in fatal)
        result["ok"] = False

    summary = analysis.summarize_metrics(result.get("metrics", []))

    if build_result is None:
        bp = run_dir / "build.json"
        if bp.exists():
            build_result = json.loads(bp.read_text(encoding="utf-8-sig"))
        else:
            build_result = {}

    lines: list[str] = []
    lines.append(f"# iMc harness report — {result.get('scenario')}")
    lines.append("")
    lines.append(f"- Run dir: `{run_dir}`")
    lines.append(f"- Duration: {result.get('duration_sec')} s")
    lines.append(f"- Commands: {result.get('commands')}")
    lines.append(f"- Overall: **{'PASS' if result.get('ok') else 'FAIL'}**")
    lines.append("")

    if build_result:
        lines.append("## Build")
        lines.append(f"- Command: `{build_result.get('command', '')}`")
        lines.append(f"- OK: {build_result.get('ok')}  "
                     f"Skipped: {build_result.get('skipped')}  "
                     f"Duration: {build_result.get('duration_sec')} s")
        errs = build_result.get("errors") or []
        if errs:
            lines.append("")
            lines.append("### Build errors")
            lines.extend(f"- `{e}`" for e in errs[:20])
        lines.append("")

    lines.append("## Objective gates")
    if result.get("assertions"):
        lines.append("| gate | result | detail |")
        lines.append("|---|---|---|")
        for a in result["assertions"]:
            detail = json.dumps(a.get("detail"), ensure_ascii=False)
            lines.append(f"| {a['name']} | {'PASS' if a['ok'] else 'FAIL'} | `{detail}` |")
    else:
        lines.append("(no assertions)")
    lines.append("")

    lines.append("## Metrics")
    lines.append("```json")
    lines.append(json.dumps(summary, ensure_ascii=False, indent=2))
    lines.append("```")
    lines.append("")

    if result.get("temporal"):
        lines.append("## Temporal stability (per-pixel std over frames)")
        lines.append("| name | frames | mean_std | max_std | p99_std | heatmap |")
        lines.append("|---|---|---|---|---|---|")
        for t in result["temporal"]:
            lines.append(f"| {t['name']} | {t['frames']} | {t['mean_std']:.4f} | "
                         f"{t['max_std']:.4f} | {t['p99_std']:.4f} | "
                         f"`{Path(t['heatmap']).name}` |")
        lines.append("")

    if result.get("flights"):
        lines.append("## Far-flight performance (movement & recovery)")
        lines.append("| name | flight_sec | flight_fps | avg_ms | p99_ms | max_ms | over20 | "
                     "end_dist_chunks | recovery_fps_min | settle_sec | final_fps |")
        lines.append("|---|---|---|---|---|---|---|---|---|---|---|")
        for fl in result["flights"]:
            ft = fl.get("flight", {}) or {}
            fv = fl.get("final", {}) or {}
            lines.append(
                f"| {fl.get('name')} | {fl.get('flight_sec')} | "
                f"{float(ft.get('fps_avg', 0)):.1f} | {float(ft.get('avg_ms', 0)):.2f} | "
                f"{float(ft.get('p99_ms', 0)):.2f} | {float(ft.get('max_ms', 0)):.2f} | "
                f"{ft.get('over_20ms')} | {fl.get('end_distance_chunks')} | "
                f"{float(fl.get('recovery_fps_min', 0)):.1f} | {fl.get('settle_sec')} | "
                f"{float(fv.get('fps_avg', 0)):.1f} |")
        lines.append("")

    if result.get("diffs"):
        lines.append("## A/B image diffs")
        lines.append("| name | mean_abs_diff | max_abs_diff | changed>8 ratio | heatmap |")
        lines.append("|---|---|---|---|---|")
        for d in result["diffs"]:
            lines.append(f"| {d['name']} | {d['mean_abs_diff']:.3f} | {d['max_abs_diff']:.1f} | "
                         f"{d['changed_ratio_gt_8']:.3%} | `{Path(d['heatmap']).name}` |")
        lines.append("")

    if result.get("captures"):
        lines.append("## RenderDoc captures")
        for c in result["captures"]:
            lines.append(f"- `{c['path']}` ({c.get('size_bytes', 0)} bytes)")
        lines.append("")

    # agentic-renderdoc 探针输出（.rdc -> action/资源/RT）
    probe_files = sorted((run_dir / "renderdoc").glob("*/probe.json"))
    if probe_files:
        lines.append("## RenderDoc analysis")
        for pf in probe_files:
            try:
                data = json.loads(pf.read_text(encoding="utf-8-sig"))
            except Exception:
                continue
            probe = data.get("probe", {}) or {}
            info = (data.get("instance_info") or {}).get("data", {}) or {}
            lines.append(f"### {pf.parent.name}")
            lines.append(f"- capture: `{data.get('capture')}`")
            lines.append(f"- API: {info.get('api_type')}  events: {info.get('event_count')}")
            lines.append(f"- draw_calls: {probe.get('draw_calls')}  "
                         f"textures: {probe.get('textures')}  buffers: {probe.get('buffers')}  "
                         f"last_event: {probe.get('last_event')}")
            for tex in data.get("textures", []) or []:
                if tex.get("png"):
                    lines.append(f"- texture: `{tex['png']}`")
            lines.append(f"- probe: `{pf}`")
            lines.append("")

    lines.append("## Screenshots")
    for s in result.get("shots", []):
        st = s.get("stats") or {}
        lines.append(f"- `{s['png']}` ({s['name']}/{s['pass']}) "
                     f"mean={st.get('mean', 0):.1f} std={st.get('std', 0):.1f}")
    lines.append("")

    if result.get("warnings"):
        lines.append("## Warnings")
        lines.extend(f"- {w}" for w in result["warnings"])
        lines.append("")
    if result.get("errors"):
        lines.append("## Errors")
        lines.extend(f"- {e}" for e in result["errors"])
        lines.append("")

    log_tail = engine_log[-12000:] if engine_log else ""
    if log_tail:
        lines.append("## Engine log tail")
        lines.append("```text")
        lines.append(log_tail.strip()[-6000:])
        lines.append("```")
        lines.append("")

    report_text = "\n".join(lines)
    (run_dir / "report.md").write_text(report_text, encoding="utf-8")

    verdict = {
        "ok": bool(result.get("ok")),
        "scenario": result.get("scenario"),
        "assertions": result.get("assertions", []),
        "metrics_summary": summary,
        "warnings": result.get("warnings", []),
        "errors": result.get("errors", []),
        "report": str(run_dir / "report.md"),
    }
    (run_dir / "verdict.json").write_text(
        json.dumps(verdict, ensure_ascii=False, indent=2), encoding="utf-8")
    return verdict
