#!/usr/bin/env python3
"""P3：无人值守 agent 外层循环。

职责：
  1. 维护 state.json（任务、历史、证据、预算、进度）。
  2. 每个迭代生成紧凑 prompt，启动一个**全新**的 claude -p 会话。
  3. agent 只做一轮：诊断 → 最小修改 → 编译 → 跑门禁 → 写 agent_report.json。
  4. 外层自己跑客观门禁（编译 + 场景 verdict），不信任 agent 的“完成了”。
  5. 未完成/失败则更新状态、sleep、开下一个会话；直到完成、无解、或预算/时间耗尽。

典型用法：
  python tools/harness/agent_loop.py \
      --task "修复 VSM 阴影大面积缺失/变暗" \
      --scenario vsm_ab \
      --max-hours 8 --max-iterations 30 --max-budget-usd 40

  # 先看将要发送的 prompt / 命令，不启动 agent：
  python tools/harness/agent_loop.py --task "..." --scenario smoke --dry-run

  # 用假 agent 自测编排（不花 token）：
  python tools/harness/agent_loop.py --task test --scenario smoke \
      --test-agent tools/harness/fake_agent.py --max-iterations 1
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time
import uuid
from datetime import datetime
from pathlib import Path
from typing import Any, Optional

import client

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
HARNESS = HERE / "imc_harness.py"
PROMPT_TEMPLATE = HERE / "agent_prompt.md"
RUNS_ROOT = HERE / "agent_runs"
LOCK_FILE = RUNS_ROOT / ".lock"


# ─────────────────────────────────────────────────────────────
# 基础工具
# ─────────────────────────────────────────────────────────────

def now_iso() -> str:
    return datetime.now().strftime("%Y-%m-%d %H:%M:%S")


def slugify(s: str, max_len: int = 40) -> str:
    s = re.sub(r"[^0-9A-Za-z一-鿿]+", "_", s).strip("_")
    return (s[:max_len] or "task")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def hash_file(path: Path) -> str:
    try:
        return sha256_bytes(path.read_bytes())
    except OSError:
        return ""


def read_json(path: Path, default: Any = None) -> Any:
    try:
        return json.loads(path.read_text(encoding="utf-8-sig"))
    except Exception:
        return default


def write_json(path: Path, obj: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(obj, ensure_ascii=False, indent=2), encoding="utf-8")


def git(*args: str) -> str:
    try:
        out = subprocess.run(["git", "-C", str(REPO), *args],
                             capture_output=True, text=True,
                             encoding="utf-8", errors="replace")
        return out.stdout
    except Exception:
        return ""


def git_head() -> str:
    return git("rev-parse", "HEAD").strip()


def git_changed_files() -> list[str]:
    out = git("status", "--porcelain")
    files = []
    for line in out.splitlines():
        if len(line) > 3:
            files.append(line[3:].strip())
    return files


def workspace_snapshot() -> dict[str, str]:
    """给「工作区里可能被 agent 改动的文本文件」做内容哈希。

    不能只看 agent_report.json 的 changed_files：agent 经常在写报告前就被
    max_turns/超时杀掉，但源码或 runtime_config.json 已经改了。下一轮如果只看
    报告，就会误判「没有改动」，重复诊断同一个问题。这里用工作区快照作为
    独立于 agent 自述的事实来源。
    """
    out = git("ls-files", "--modified", "--others", "--deleted", "--exclude-standard")
    snap: dict[str, str] = {}
    for raw in out.splitlines():
        p = raw.strip().replace("\\", "/")
        if not p:
            continue
        if any(s in ("/" + p) for s in _SNAPSHOT_SKIP):
            continue
        if Path(p).suffix.lower() not in _SNAPSHOT_EXTS:
            continue
        fp = REPO / p
        snap[p] = hash_file(fp) if fp.is_file() else "<deleted>"
    return snap


def snapshot_changes(before: dict[str, str], after: dict[str, str]) -> list[dict[str, str]]:
    changes: list[dict[str, str]] = []
    for p in sorted(set(before) | set(after)):
        if p not in before:
            changes.append({"file": p, "change": "added"})
        elif p not in after:
            changes.append({"file": p, "change": "deleted"})
        elif before[p] != after[p]:
            changes.append({"file": p, "change": "modified"})
    return changes


def is_substantive_change(path: str) -> bool:
    """只有源码 / shader / 运行配置算「实质进展」；临时场景、文档不算。"""
    p = path.replace("\\", "/")
    return p.startswith(("scr/", "shader/", "assert/"))


_SNAPSHOT_EXTS = {
    ".h", ".hpp", ".hh", ".c", ".cpp", ".cc", ".cxx",
    ".frag", ".vert", ".comp", ".geom", ".tesc", ".tese", ".glsl",
    ".json", ".md", ".py", ".txt", ".props", ".vcxproj", ".filters",
    ".sln", ".cmake", ".bat", ".ps1", ".yml", ".yaml", ".toml", ".ini", ".cfg",
}
_SNAPSHOT_SKIP = (
    "runs/", "agent_runs/", "cache/", "saves/", "x64/", "bin/",
    "temp/", ".vs/", "__pycache__/", ".claude/",
)


def save_git_diff(path: Path) -> None:
    """保存工作区快照：tracked diff + 未跟踪源码文件的完整 diff。

    本项目的 VSM 文件（VirtualShadowMap/TestLights/ShadowConfig/新 shader）都是
    untracked；只用 `git diff` 会漏掉它们，导致 review 看不到真正的修复。
    """
    path.parent.mkdir(parents=True, exist_ok=True)
    parts = ["# ===== tracked changes =====", git("diff")]
    untracked = git("ls-files", "--others", "--exclude-standard").splitlines()
    parts.append("\n# ===== untracked text files (full content) =====")
    for f in untracked:
        f = f.strip().replace("\\", "/")
        if not f:
            continue
        if any(f.startswith(p) or f"/{p}" in f for p in _SNAPSHOT_SKIP):
            continue
        if Path(f).suffix.lower() not in _SNAPSHOT_EXTS:
            continue
        try:
            out = subprocess.run(
                ["git", "-C", str(REPO), "diff", "--no-index", "--", "/dev/null", f],
                capture_output=True, text=True, encoding="utf-8", errors="replace")
            if out.stdout:
                parts.append(out.stdout)
        except Exception:
            pass
    path.write_text("\n".join(parts), encoding="utf-8")


def pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    if os.name == "nt":
        try:
            out = subprocess.run(["tasklist", "/FI", f"PID eq {pid}"],
                                 capture_output=True, text=True,
                                 encoding="utf-8", errors="replace").stdout
            return str(pid) in out
        except Exception:
            return False
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def acquire_lock(run_dir: Path, force: bool = False) -> None:
    RUNS_ROOT.mkdir(parents=True, exist_ok=True)
    if LOCK_FILE.exists() and not force:
        text = LOCK_FILE.read_text(encoding="utf-8", errors="replace").strip()
        try:
            pid = int(text.splitlines()[0])
        except Exception:
            pid = -1
        if pid_alive(pid):
            raise SystemExit(f"另一个 agent_loop 正在运行 (pid={pid}, lock={LOCK_FILE})；"
                             f"确认没有后在参数里加 --force-lock")
    LOCK_FILE.write_text(f"{os.getpid()}\n{run_dir}\n", encoding="utf-8")


def release_lock() -> None:
    try:
        if LOCK_FILE.exists():
            text = LOCK_FILE.read_text(encoding="utf-8", errors="replace").splitlines()
            if text and int(text[0]) == os.getpid():
                LOCK_FILE.unlink()
    except Exception:
        pass


# ─────────────────────────────────────────────────────────────
# 状态
# ─────────────────────────────────────────────────────────────

def runner_options(args) -> dict[str, Any]:
    """把影响循环行为的参数存进 state，供 --resume 继承。"""
    return {
        "scenario": args.scenario,
        "config": args.config,
        "max_iterations": args.max_iterations,
        "max_hours": args.max_hours,
        "max_budget_usd": args.max_budget_usd,
        "per_iter_budget": args.per_iter_budget,
        "max_turns": args.max_turns,
        "iteration_timeout_min": args.iteration_timeout_min,
        "gate_timeout_min": args.gate_timeout_min,
        "sleep_between": args.sleep_between,
        "stop_on_no_progress": args.stop_on_no_progress,
        "permission_mode": args.permission_mode,
        "model": args.model,
        "effort": args.effort,
        "seed": args.seed,
        "gate_renderdoc": args.gate_renderdoc,
        "gate_rdoc_probe": args.gate_rdoc_probe,
        "no_build_gate": args.no_build_gate,
        "claude": args.claude,
    }


def apply_resume_options(args, state: dict[str, Any]) -> None:
    """--resume 时，命令行没显式给的参数从 state["runner"] 继承。

    这样续接一个 `--scenario vsm_regression --max-hours 8 ...` 的 run 时，
    只需要 `--resume <run_dir>`；想临时改某个值再显式传。
    """
    runner = dict(state.get("runner") or {})
    # 兼容旧 state：把顶层字段补进 runner。
    for key in ("scenario", "config", "max_iterations", "max_hours", "max_budget_usd"):
        if key not in runner and key in state:
            runner[key] = state[key]

    explicit = set()
    for a in sys.argv[1:]:
        if a.startswith("--"):
            explicit.add(a.split("=", 1)[0])

    mapping = {
        "--scenario": "scenario",
        "--config": "config",
        "--max-iterations": "max_iterations",
        "--max-hours": "max_hours",
        "--max-budget-usd": "max_budget_usd",
        "--per-iter-budget": "per_iter_budget",
        "--max-turns": "max_turns",
        "--iteration-timeout-min": "iteration_timeout_min",
        "--gate-timeout-min": "gate_timeout_min",
        "--sleep-between": "sleep_between",
        "--stop-on-no-progress": "stop_on_no_progress",
        "--permission-mode": "permission_mode",
        "--model": "model",
        "--effort": "effort",
        "--seed": "seed",
        "--claude": "claude",
    }
    for flag, attr in mapping.items():
        if flag not in explicit and attr in runner and runner[attr] is not None:
            setattr(args, attr, runner[attr])

    for flag, attr in (("--gate-renderdoc", "gate_renderdoc"),
                       ("--gate-rdoc-probe", "gate_rdoc_probe"),
                       ("--no-build-gate", "no_build_gate")):
        if flag not in explicit and attr in runner:
            setattr(args, attr, bool(runner[attr]))

    state["runner"] = runner_options(args)


def default_state(args, run_dir: Path, protected: list[str]) -> dict[str, Any]:
    return {
        "run_id": run_dir.name,
        "task": args.task,
        "acceptance": args.acceptance,
        "repo": str(REPO),
        "scenario": args.scenario,
        "config": args.config,
        "runner": runner_options(args),
        "status": "running",
        "iteration": 0,
        "max_iterations": args.max_iterations,
        "max_hours": args.max_hours,
        "max_budget_usd": args.max_budget_usd,
        "spent_usd": 0.0,
        "started_at": time.time(),
        "started_iso": now_iso(),
        "last_update": now_iso(),
        "history": [],
        "last_evidence": {},
        "last_gate_signature": None,
        "no_progress_streak": 0,
        "blocked_streak": 0,
        "protected": protected,
        "blocked_reason": None,
        "stop_reason": None,
        "git_head": git_head(),
        "baseline_dirty": git_changed_files(),
        "workspace_snapshot": workspace_snapshot(),
        "last_actual_changes": [],
    }


def load_state(path: Path) -> dict[str, Any]:
    st = read_json(path)
    if not isinstance(st, dict):
        raise SystemExit(f"无法读取 state.json: {path}")
    return st


def save_state(path: Path, state: dict[str, Any]) -> None:
    state["last_update"] = now_iso()
    write_json(path, state)


# ─────────────────────────────────────────────────────────────
# Prompt
# ─────────────────────────────────────────────────────────────

def _trim_verdict(v: Any) -> Any:
    if not isinstance(v, dict):
        return v
    return {
        "ok": v.get("ok"),
        "assertions": v.get("assertions"),
        "errors": v.get("errors"),
        "warnings": v.get("warnings"),
        "metrics_summary": v.get("metrics_summary"),
    }


def _compact_verdict(v: Any) -> Any:
    """给历史摘要用：只保留失败断言和通过项名字，避免每轮 prompt 重复大段数值。"""
    if not isinstance(v, dict):
        return v
    assertions = [a for a in (v.get("assertions") or []) if isinstance(a, dict)]
    return {
        "ok": v.get("ok"),
        "failed": [{"name": a.get("name"), "detail": a.get("detail")}
                   for a in assertions if not a.get("ok")],
        "passed": [a.get("name") for a in assertions if a.get("ok")],
        "errors": v.get("errors"),
        "warnings": v.get("warnings"),
        "metrics_summary": v.get("metrics_summary"),
    }


def state_summary(state: dict[str, Any], args) -> str:
    history = []
    for h in state.get("history", [])[-4:]:
        history.append({
            "iteration": h.get("iteration"),
            "hypothesis": h.get("hypothesis"),
            "root_cause": h.get("root_cause"),
            "solution": h.get("solution"),
            "key_changes": h.get("key_changes"),
            "tools_used": h.get("tools_used"),
            "remaining_issues": h.get("remaining_issues"),
            "changed_files": h.get("changed_files"),
            "actual_changed_files": h.get("actual_changed_files"),
            "agent_subtype": h.get("agent_subtype"),
            "done": h.get("done"),
            "blocked": h.get("blocked"),
            "next_step": h.get("next_step"),
            "next_prompt_hint": h.get("next_prompt_hint"),
            "session_id": h.get("session_id"),
            "build_ok": h.get("build_ok"),
            "gate_ok": h.get("gate_ok"),
            "scenario_ok": h.get("scenario_ok"),
            "verdict": _compact_verdict(h.get("scenario_verdict")),
            "gate_report": h.get("gate_report"),
        })

    gate = (state.get("last_evidence") or {}).get("gate") or {}
    summary = {
        "iteration": state.get("iteration"),
        "status": state.get("status"),
        "spent_usd": round(float(state.get("spent_usd", 0.0)), 4),
        "scenario": args.scenario,
        "protected": state.get("protected", []),
        "last_actual_changes": state.get("last_actual_changes", []),
        "history": history,
        "last_gate": {
            "ok": gate.get("ok"),
            "build_ok": (gate.get("build") or {}).get("ok"),
            "build_errors": (gate.get("build") or {}).get("errors"),
            "scenario_ok": (gate.get("scenario") or {}).get("ok"),
            "verdict": _trim_verdict((gate.get("scenario") or {}).get("verdict")),
            "report": (gate.get("scenario") or {}).get("report"),
            "protected_changed": gate.get("protected_changed"),
        },
    }
    return json.dumps(summary, ensure_ascii=False, indent=2)


def evidence_summary(state: dict[str, Any]) -> str:
    gate = (state.get("last_evidence") or {}).get("gate") or {}
    scen = gate.get("scenario") or {}
    report = (state.get("last_evidence") or {}).get("report") or {}
    lines = []
    if scen.get("report"):
        lines.append(f"- 门禁报告: {scen['report']}")
    for e in report.get("evidence", [])[:8]:
        lines.append(f"- {e}")
    actual = state.get("last_actual_changes") or []
    if actual:
        lines.append("- 上一轮工作区实际改动（不依赖 agent 报告）: "
                     + ", ".join(f"{c.get('file')}({c.get('change')})" for c in actual[:20]))
    if not lines:
        lines.append("- （还没有证据；先跑一次门禁场景并读报告）")
    return "\n".join(lines)


def build_prompt(state: dict[str, Any], args, iter_dir: Path) -> str:
    template = PROMPT_TEMPLATE.read_text(encoding="utf-8")
    report_path = iter_dir / "agent_report.json"
    replacements = {
        "{{TASK}}": state.get("task", ""),
        "{{ACCEPTANCE}}": state.get("acceptance", ""),
        "{{CONFIG}}": args.config,
        "{{SCENARIO}}": args.scenario,
        "{{PROTECTED}}": "\n".join(f"- {p}" for p in state.get("protected", [])) or "- （无）",
        "{{STATE_SUMMARY}}": state_summary(state, args),
        "{{EVIDENCE}}": evidence_summary(state),
        "{{REPORT_PATH}}": str(report_path),
        "{{ITERATION}}": str(state.get("iteration", 0)),
    }
    for k, v in replacements.items():
        template = template.replace(k, v)
    return template


# ─────────────────────────────────────────────────────────────
# Agent 调用
# ─────────────────────────────────────────────────────────────

def run_agent(prompt: str, iter_dir: Path, state: dict[str, Any],
              args, state_path: Path) -> dict[str, Any]:
    prompt_path = iter_dir / "prompt.md"
    report_path = iter_dir / "agent_report.json"
    stdout_path = iter_dir / "agent_stdout.jsonl"
    stderr_path = iter_dir / "agent_stderr.log"
    prompt_path.write_text(prompt, encoding="utf-8")

    session_id: Optional[str] = None
    if args.test_agent:
        cmd = [sys.executable, str(Path(args.test_agent).resolve()),
               "--prompt-file", str(prompt_path),
               "--report-file", str(report_path),
               "--iter-dir", str(iter_dir),
               "--iteration", str(state.get("iteration", 0)),
               "--state-file", str(state_path)]
        timeout = 60.0
    else:
        session_id = str(uuid.uuid4())
        cmd = [
            args.claude, "-p",
            "--input-format", "text",
            "--output-format", "json",
            "--session-id", session_id,
            "--name", f"agent_loop iter {state.get('iteration', 0)}",
            "--max-budget-usd", f"{args.per_iter_budget:.2f}",
            "--permission-mode", args.permission_mode,
        ]
        # 0 = 不传 --max-turns，由 claude 自己决定；外层仍有
        # --per-iter-budget / --max-hours / --max-budget-usd 兜底。
        if args.max_turns and int(args.max_turns) > 0:
            cmd += ["--max-turns", str(args.max_turns)]
        mcp = REPO / ".mcp.json"
        if mcp.exists():
            cmd += ["--mcp-config", str(mcp)]
        if args.model:
            cmd += ["--model", args.model]
        if args.effort:
            cmd += ["--effort", args.effort]
        # Windows 上 claude 通常是 npm 的 claude.cmd；CreateProcess 不能直接执行 .cmd，
        # 需要经 cmd /c 解析。stdin 仍然透传给 claude。
        if os.name == "nt":
            cmd = ["cmd", "/c", subprocess.list2cmdline(cmd)]
        timeout = args.iteration_timeout_min * 60.0

    started = time.time()
    timed_out = False
    code = -1
    # 文件式 stdout/stderr：可以实时 tail，也避免 communicate() 在超时/孤儿进程上挂住。
    stdout_file = open(stdout_path, "wb")
    stderr_file = open(stderr_path, "wb")
    try:
        proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=stdout_file,
            stderr=stderr_file,
            cwd=str(REPO),
        )
        try:
            if proc.stdin is not None:
                if prompt:
                    proc.stdin.write(prompt.encode("utf-8"))
                proc.stdin.close()
        except Exception:
            pass
        # 墙钟 watchdog：即使机器睡眠/管道异常，也会在 timeout 后杀进程树。
        while proc.poll() is None:
            if time.time() - started > timeout:
                timed_out = True
                if os.name == "nt":
                    subprocess.run(["taskkill", "/PID", str(proc.pid), "/T", "/F"],
                                   capture_output=True)
                else:
                    proc.kill()
                break
            time.sleep(0.5)
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            try:
                proc.kill()
            except Exception:
                pass
        code = proc.returncode
    except FileNotFoundError as e:
        stderr_file.write(("[agent_loop] cannot start agent: " + str(e)).encode("utf-8"))
        code = -1
    finally:
        stdout_file.close()
        stderr_file.close()

    stdout = stdout_path.read_text(encoding="utf-8", errors="replace")
    stderr = stderr_path.read_text(encoding="utf-8", errors="replace")
    if timed_out:
        stderr += chr(10) + f"[agent_loop] iteration timeout after {timeout}s" + chr(10)
        code = -1
    if session_id:
        (iter_dir / "session.txt").write_text(
            session_id + "\n" + f"claude --resume {session_id}\n", encoding="utf-8")

    result: dict[str, Any] = {}
    for line in reversed(stdout.splitlines()):
        line = line.strip()
        if not line:
            continue
        try:
            obj = json.loads(line)
            if isinstance(obj, dict):
                result = obj
                break
        except Exception:
            continue

    cost = 0.0
    for key in ("total_cost_usd", "cost_usd", "total_cost"):
        try:
            cost = float(result.get(key) or 0.0)
            if cost:
                break
        except Exception:
            pass

    return {
        "ok": code == 0 and not bool(result.get("is_error", False)),
        "returncode": code,
        "duration_sec": round(time.time() - started, 2),
        "cost_usd": cost,
        "timeout": timed_out,
        "stdout": str(stdout_path),
        "stderr": str(stderr_path),
        "session_id": session_id,
        "result": result,
    }


def read_report(path: Path, iteration: int) -> dict[str, Any]:
    data = read_json(path)
    if not isinstance(data, dict):
        return {
            "iteration": iteration,
            "done": False,
            "blocked": False,
            "hypothesis": "(没有生成 agent_report.json)",
            "root_cause": "unknown",
            "changed_files": [],
            "commands_run": [],
            "evidence": [],
            "acceptance_checks": [],
            "solution": "",
            "key_changes": [],
            "tools_used": [],
            "remaining_issues": [],
            "next_step": "下一轮必须按模板写 agent_report.json",
            "next_prompt_hint": "missing report",
            "confidence": 0.0,
            "notes": f"missing or invalid report: {path}",
            "_invalid": True,
        }
    data.setdefault("iteration", iteration)
    data["done"] = bool(data.get("done", False))
    data["blocked"] = bool(data.get("blocked", False))
    for key in ("changed_files", "commands_run", "evidence", "acceptance_checks",
                "key_changes", "tools_used", "remaining_issues"):
        if not isinstance(data.get(key), list):
            data[key] = []
    if not isinstance(data.get("solution"), str):
        data["solution"] = str(data.get("solution") or data.get("root_cause") or "")
    if not isinstance(data.get("hypothesis"), str):
        data["hypothesis"] = str(data.get("hypothesis", ""))
    if not isinstance(data.get("next_step"), str):
        data["next_step"] = str(data.get("next_step", ""))
    return data


# ─────────────────────────────────────────────────────────────
# 门禁
# ─────────────────────────────────────────────────────────────

def resolve_scenario(name: str) -> Path:
    p = Path(name)
    if p.exists():
        return p.resolve()
    return (HERE / "scenarios" / f"{name}.json").resolve()


def scenario_is_renderdoc(name: str) -> bool:
    return Path(name).stem.startswith("renderdoc_")


def run_gates(state: dict[str, Any], args, iter_dir: Path) -> dict[str, Any]:
    gate_dir = iter_dir / "gate"
    gate_dir.mkdir(parents=True, exist_ok=True)

    # 1) 编译门禁
    build_res: dict[str, Any]
    if args.no_build_gate:
        build_res = {"ok": True, "skipped": True, "reason": "disabled"}
    else:
        try:
            build_res = client.build(args.config, skip_if_unchanged=True)
        except Exception as e:
            build_res = {"ok": False, "errors": [str(e)]}

    # 2) 场景门禁
    verdict: dict[str, Any] = {"ok": False, "errors": ["scenario not run"]}
    scenario_proc: Optional[subprocess.CompletedProcess] = None
    if build_res.get("ok"):
        cmd = [sys.executable, str(HARNESS), "run",
               "--scenario", args.scenario,
               "--skip-build",
               "--out", str(gate_dir),
               "--config", args.config,
               "--seed", str(args.seed)]
        if args.gate_renderdoc or scenario_is_renderdoc(args.scenario):
            cmd.append("--renderdoc")
            if args.gate_rdoc_probe:
                cmd.append("--rdoc-probe")
        try:
            scenario_proc = subprocess.run(
                cmd, cwd=str(REPO), capture_output=True, text=True,
                encoding="utf-8", errors="replace",
                timeout=args.gate_timeout_min * 60.0,
            )
            (gate_dir / "gate_stdout.txt").write_text(
                (scenario_proc.stdout or "") + (scenario_proc.stderr or ""),
                encoding="utf-8")
        except subprocess.TimeoutExpired as e:
            (gate_dir / "gate_stdout.txt").write_text(
                str(e.stdout or "") + "\n[gate timeout]\n", encoding="utf-8")
        verdict = read_json(gate_dir / "verdict.json", default=None) or {
            "ok": False,
            "errors": ["verdict.json missing (scenario run failed)"],
        }

    # 3) 受保护文件（门禁场景）不得被改
    protected_changed = []
    for p in state.get("protected", []):
        path = Path(p)
        if not path.is_absolute():
            path = REPO / path
        old = state.get("protected_hashes", {}).get(p)
        new = hash_file(path)
        if old is not None and old != new:
            protected_changed.append(p)

    scenario_ok = bool(verdict.get("ok"))
    ok = bool(build_res.get("ok")) and scenario_ok and not protected_changed

    # 进度签名只包含「失败身份」，不包含每次都会变的实际数值（FPS/耗时等），
    # 否则同一失败每轮签名都不同，no-progress 永远触发不了。
    def _normalize(s: Any) -> str:
        return re.sub(r"\d+", "#", str(s))[:240]

    stable_verdict = {
        "ok": verdict.get("ok"),
        "assertions": [
            {"name": a.get("name"), "ok": a.get("ok")}
            for a in (verdict.get("assertions") or [])
            if isinstance(a, dict)
        ],
        "errors": [_normalize(e) for e in (verdict.get("errors") or [])[:6]],
    }
    signature_payload = {
        "scenario": args.scenario,
        "build_ok": bool(build_res.get("ok")),
        "build_errors": [_normalize(e) for e in (build_res.get("errors") or [])[:12]],
        "scenario_ok": scenario_ok,
        "verdict": stable_verdict,
        "protected_changed": protected_changed,
    }
    signature = sha256_bytes(
        json.dumps(signature_payload, ensure_ascii=False, sort_keys=True).encode("utf-8"))

    report_md = gate_dir / "report.md"
    return {
        "ok": ok,
        "signature": signature,
        "build": {
            "ok": bool(build_res.get("ok")),
            "skipped": build_res.get("skipped"),
            "errors": (build_res.get("errors") or [])[:20],
            "tail": (build_res.get("tail") or "")[-2000:],
        },
        "scenario": {
            "ok": scenario_ok,
            "returncode": scenario_proc.returncode if scenario_proc else None,
            "verdict": _trim_verdict(verdict),
            "report": str(report_md) if report_md.exists() else None,
            "dir": str(gate_dir),
        },
        "protected_changed": protected_changed,
    }


# ─────────────────────────────────────────────────────────────
# 状态推进
# ─────────────────────────────────────────────────────────────

def update_state(state: dict[str, Any], args, report: dict[str, Any],
                 gate: dict[str, Any], agent_res: dict[str, Any],
                 actual_changes: Optional[list[dict[str, str]]] = None) -> None:
    prev_sig = state.get("last_gate_signature")
    state["spent_usd"] = round(float(state.get("spent_usd", 0.0)) +
                               float(agent_res.get("cost_usd", 0.0)), 4)

    actual_changes = actual_changes or []
    actual_files = [c.get("file", "") for c in actual_changes if c.get("file")]
    reported_files = [str(f) for f in (report.get("changed_files") or [])]
    all_changed = sorted(set(reported_files) | set(actual_files))
    result_meta = agent_res.get("result") or {}
    agent_subtype = result_meta.get("subtype") if isinstance(result_meta, dict) else None

    entry = {
        "iteration": state.get("iteration", 0),
        "hypothesis": report.get("hypothesis"),
        "root_cause": report.get("root_cause"),
        "solution": report.get("solution", ""),
        "key_changes": report.get("key_changes", []),
        "tools_used": report.get("tools_used", []),
        "remaining_issues": report.get("remaining_issues", []),
        "changed_files": all_changed,
        "actual_changes": actual_changes,
        "actual_changed_files": actual_files,
        "agent_subtype": agent_subtype,
        "commands_run": report.get("commands_run", []),
        "evidence": report.get("evidence", []),
        "acceptance_checks": report.get("acceptance_checks", []),
        "session_id": agent_res.get("session_id"),
        "done": report.get("done"),
        "blocked": report.get("blocked"),
        "next_step": report.get("next_step"),
        "next_prompt_hint": report.get("next_prompt_hint"),
        "confidence": report.get("confidence"),
        "notes": report.get("notes"),
        "agent_ok": agent_res.get("ok"),
        "agent_timeout": agent_res.get("timeout"),
        "agent_stdout": agent_res.get("stdout"),
        "agent_stderr": agent_res.get("stderr"),
        "cost_usd": agent_res.get("cost_usd", 0.0),
        "duration_sec": agent_res.get("duration_sec"),
        "build_ok": (gate.get("build") or {}).get("ok"),
        "build_errors": (gate.get("build") or {}).get("errors"),
        "scenario_ok": (gate.get("scenario") or {}).get("ok"),
        "scenario_verdict": (gate.get("scenario") or {}).get("verdict"),
        "gate_ok": gate.get("ok"),
        "gate_signature": gate.get("signature"),
        "gate_report": (gate.get("scenario") or {}).get("report"),
        "protected_changed": gate.get("protected_changed"),
        "timestamp": now_iso(),
    }
    state.setdefault("history", []).append(entry)
    state["iteration"] = int(state.get("iteration", 0)) + 1
    state["last_evidence"] = {
        "gate": gate,
        "report": {
            "iteration": entry["iteration"],
            "hypothesis": entry["hypothesis"],
            "root_cause": entry["root_cause"],
            "solution": entry["solution"],
            "key_changes": entry["key_changes"],
            "tools_used": entry["tools_used"],
            "remaining_issues": entry["remaining_issues"],
            "session_id": entry["session_id"],
            "next_step": entry["next_step"],
            "evidence": entry["evidence"],
        },
    }

    # 进度判断：门禁失败 + 没有「实质」文件改动 + 签名不变 → 空转。
    # 实质改动以工作区快照为准；即使 agent 没来得及写报告（max_turns/超时），
    # 只要 scr/shader/assert 真的变了，就不能判成空转。
    substantive = [f for f in actual_files if is_substantive_change(f)]
    no_changes = not substantive and not reported_files
    if (not gate.get("ok")) and no_changes and prev_sig == gate.get("signature"):
        state["no_progress_streak"] = int(state.get("no_progress_streak", 0)) + 1
    else:
        state["no_progress_streak"] = 0
    state["last_gate_signature"] = gate.get("signature")
    state["last_actual_changes"] = actual_changes

    # 终止/继续
    if report.get("done") and gate.get("ok") and not report.get("blocked"):
        state["status"] = "done"
        state["stop_reason"] = "agent reported done + objective gate passed"
    elif report.get("blocked"):
        state["blocked_streak"] = int(state.get("blocked_streak", 0)) + 1
        if state["blocked_streak"] >= 2:
            state["status"] = "blocked"
            state["blocked_reason"] = report.get("notes") or "agent blocked twice"
            state["stop_reason"] = "agent declared blocked twice"
    elif state.get("no_progress_streak", 0) >= args.stop_on_no_progress:
        state["status"] = "blocked"
        state["blocked_reason"] = (
            f"no progress for {state['no_progress_streak']} iterations "
            f"(same gate signature, no code changes)")
        state["stop_reason"] = "no-progress limit"
    else:
        state["blocked_streak"] = 0
        state["status"] = "running"


# ─────────────────────────────────────────────────────────────
# 收尾
# ─────────────────────────────────────────────────────────────

def finalize(run_dir: Path, state: dict[str, Any], args) -> dict[str, Any]:
    state["finished_at"] = time.time()
    state["finished_iso"] = now_iso()
    state["elapsed_hours"] = round((state["finished_at"] - state["started_at"]) / 3600.0, 3)
    save_state(run_dir / "state.json", state)

    save_git_diff(run_dir / "final.diff")
    diff_stat = git("diff", "--stat")

    history = state.get("history", [])
    sessions = []
    for h in history:
        sid = h.get("session_id")
        if sid:
            sessions.append({
                "iteration": h.get("iteration"),
                "session_id": sid,
                "resume": f"claude --resume {sid}",
            })
    write_json(run_dir / "sessions.json", sessions)

    # 最后一轮（优先取门禁通过的那轮）用来输出“解决方案 + 具体改动位置”。
    last = next((h for h in reversed(history) if h.get("gate_ok")), None)
    if last is None and history:
        last = history[-1]
    last = last or {}
    changed_union = sorted({
        f for h in history
        for f in ((h.get("changed_files") or []) + (h.get("actual_changed_files") or []))
    })

    lines = [
        f"# iMc Agent Loop — {state.get('run_id')}",
        "",
        f"- **Status**: `{state.get('status')}`",
        f"- **Reason**: {state.get('stop_reason') or state.get('blocked_reason') or '-'}",
        f"- **Task**: {state.get('task')}",
        f"- **Gate scenario**: `{state.get('scenario', args.scenario)}`",
        f"- **Iterations**: {state.get('iteration')} / {state.get('max_iterations')}",
        f"- **Spent**: ${state.get('spent_usd', 0):.4f} / ${state.get('max_budget_usd', 0):.2f}",
        f"- **Elapsed**: {state.get('elapsed_hours', 0):.2f} h",
        f"- **Started**: {state.get('started_iso')}",
        f"- **Finished**: {state.get('finished_iso')}",
        "",
        "## Solution",
        "",
    ]
    solution = last.get("solution") or last.get("root_cause") or "(agent 未提供)"
    lines.append(solution)
    lines.append("")
    key_changes = last.get("key_changes") or []
    if key_changes:
        lines.append("### Key changes")
        lines.append("")
        for kc in key_changes:
            if isinstance(kc, dict):
                lines.append(f"- `{kc.get('file', '?')}`"
                             f"{(' `' + str(kc.get('symbol')) + '`') if kc.get('symbol') else ''}: "
                             f"{kc.get('what', '')}")
            else:
                lines.append(f"- {kc}")
        lines.append("")
    tools_used = last.get("tools_used") or []
    if tools_used:
        lines.append("### Tools used")
        lines.append("")
        lines.extend(f"- {t}" for t in tools_used)
        lines.append("")
    remaining = last.get("remaining_issues") or []
    if remaining:
        lines.append("### Remaining issues")
        lines.append("")
        lines.extend(f"- {r}" for r in remaining)
        lines.append("")

    lines += [
        "## Iterations",
        "",
        "| # | hypothesis | changed | build | gate | done/blocked | next |",
        "|---|---|---|---|---|---|---|",
    ]
    for h in state.get("history", []):
        changed = ", ".join(sorted(set(
            (h.get("changed_files") or []) + (h.get("actual_changed_files") or [])
        ))) or "-"
        lines.append(
            f"| {h.get('iteration')} | {str(h.get('hypothesis'))[:60]} | "
            f"{str(changed)[:60]} | {h.get('build_ok')} | {h.get('scenario_ok')} | "
            f"{h.get('done')}/{h.get('blocked')} | {str(h.get('next_step'))[:60]} |")
    lines += [
        "",
        "## Sessions",
        "",
        "| iter | session id | resume |",
        "|---|---|---|",
    ]
    for s in sessions:
        lines.append(f"| {s['iteration']} | `{s['session_id']}` | "
                     f"`claude --resume {s['session_id']}` |")
    if not sessions:
        lines.append("| - | - | （test-agent / 无会话） |")

    lines += [
        "",
        "## Agent-reported changed files",
        "",
        "```text",
        "\n".join(changed_union) or "(none)",
        "```",
        "",
        "## Changed files (tracked working tree)",
        "",
        "```text",
        diff_stat.strip() or "(no tracked diff)",
        "```",
        "",
        "> `final.diff` 同时包含未跟踪源码文件的完整 diff（VSM/新 shader 等）。",
        "",
        "## Artifacts",
        "",
        f"- `state.json`: `{run_dir / 'state.json'}`",
        f"- `sessions.json`: `{run_dir / 'sessions.json'}`",
        f"- `final.diff`: `{run_dir / 'final.diff'}`",
    ]
    for i, h in enumerate(state.get("history", [])):
        if h.get("gate_report"):
            lines.append(f"- iter {h.get('iteration')} gate: `{h['gate_report']}`")
    lines += [
        "",
        "## Notes",
        "",
        "- 外层循环不会 commit/push；请 review `final.diff` 后自行提交。",
        "- 若 Status=running，说明达到 max_iterations / 时间 / 预算上限；可用 `--resume` 继续。",
        "- 若 Status=blocked，检查 `blocked_reason` 与最后一轮 `agent_report.json`。",
    ]
    (run_dir / "FINAL_REPORT.md").write_text("\n".join(lines), encoding="utf-8")
    return state


# ─────────────────────────────────────────────────────────────
# 主流程
# ─────────────────────────────────────────────────────────────

def init_protected(args, state: Optional[dict[str, Any]] = None) -> list[str]:
    scen = resolve_scenario(args.scenario)
    try:
        scen_rel = str(scen.relative_to(REPO))
    except Exception:
        scen_rel = str(scen)

    items = [scen_rel]
    # 如果门禁场景引用了用户现场 case，把 case JSON 也保护起来。
    try:
        import json as _json
        sc = _json.loads(scen.read_text(encoding="utf-8-sig"))
        for step in sc.get("steps", []):
            if isinstance(step, dict) and "case" in step:
                cn = (step.get("case") or {}).get("name")
                if cn:
                    items.append(f"tools/harness/cases/{cn}.json")
    except Exception:
        pass
    if not args.no_protect_tooling:
        # 防止 agent 通过改测试/分析脚本“伪造通过”。任务若是改 harness 本身，
        # 用 --no-protect-tooling。
        items += [
            "tools/harness/analysis.py",
            "tools/harness/report.py",
            "tools/harness/scenario.py",
            "tools/harness/imc_harness.py",
            "tools/harness/agent_loop.py",
            "tools/harness/agent_prompt.md",
        ]
    items += list(args.protect or [])
    out: list[str] = []
    for p in items:
        if p not in out:
            out.append(p)
    return out


def parse_args(argv=None):
    ap = argparse.ArgumentParser(description="iMc 无人值守 agent 外层循环")
    ap.add_argument("--task", default=None, help="任务描述")
    ap.add_argument("--task-file", default=None, help="从文件读任务描述")
    ap.add_argument("--acceptance", default="门禁场景 verdict.json 的 ok == true，且不修改门禁场景。")
    ap.add_argument("--scenario", default="smoke", help="门禁场景名或 json 路径")
    ap.add_argument("--config", default="Debug")
    ap.add_argument("--out", default=None, help="运行目录（默认 tools/harness/agent_runs/<时间>_<slug>）")
    ap.add_argument("--resume", default=None, help="从已有 run 目录的 state.json 继续")

    ap.add_argument("--max-iterations", type=int, default=30)
    ap.add_argument("--max-hours", type=float, default=8.0)
    ap.add_argument("--max-budget-usd", type=float, default=40.0)
    ap.add_argument("--per-iter-budget", type=float, default=3.0)
    ap.add_argument("--max-turns", type=int, default=0,
                    help="单个会话的最大 agent turn 数；0=不限制（默认），"
                         "仍受 --per-iter-budget / --max-hours 约束")
    ap.add_argument("--iteration-timeout-min", type=float, default=45.0)
    ap.add_argument("--gate-timeout-min", type=float, default=30.0)
    ap.add_argument("--sleep-between", type=float, default=10.0)
    ap.add_argument("--stop-on-no-progress", type=int, default=3)

    ap.add_argument("--model", default=None)
    ap.add_argument("--effort", default=None)
    ap.add_argument("--permission-mode", default="bypassPermissions",
                    help="claude --permission-mode；无人值守默认 bypassPermissions")
    ap.add_argument("--claude", default="claude", help="claude 可执行文件")
    ap.add_argument("--test-agent", default=None, help="测试用假 agent 脚本")

    ap.add_argument("--protect", action="append", default=None,
                    help="额外受保护文件（可重复）；默认门禁场景 + harness 工具脚本")
    ap.add_argument("--no-protect-tooling", action="store_true",
                    help="只保护门禁场景，不保护 harness 脚本（任务本身要改 harness 时用）")
    ap.add_argument("--gate-renderdoc", action="store_true",
                    help="门禁场景用 renderdoccmd 注入启动")
    ap.add_argument("--gate-rdoc-probe", action="store_true",
                    help="门禁场景额外跑 RenderDoc 探针")
    ap.add_argument("--no-build-gate", action="store_true")
    ap.add_argument("--seed", type=int, default=12345)
    ap.add_argument("--dry-run", action="store_true", help="只生成 state/prompt，不启动 agent")
    ap.add_argument("--force-lock", action="store_true")
    ap.add_argument("--force-resume", action="store_true",
                    help="--resume 时忽略 done/blocked 状态，强制继续")
    return ap.parse_args(argv)


def main(argv=None) -> int:
    args = parse_args(argv)

    if args.task_file and not args.task:
        args.task = Path(args.task_file).read_text(encoding="utf-8")
    if not args.task and not args.resume:
        raise SystemExit("需要 --task / --task-file（或 --resume <run_dir>）")

    if not args.test_agent and not shutil.which(args.claude) and not Path(args.claude).exists():
        raise SystemExit(f"找不到 claude 可执行文件: {args.claude}")

    # 目录 / 状态
    if args.resume:
        run_dir = Path(args.resume).resolve()
        state = load_state(run_dir / "state.json")
        args.task = args.task or state.get("task")
        apply_resume_options(args, state)
        # 让 state 顶层字段与本次实际使用的参数保持一致（便于 FINAL_REPORT / 下次续接）。
        state["scenario"] = args.scenario
        state["config"] = args.config
        state["max_iterations"] = args.max_iterations
        state["max_hours"] = args.max_hours
        state["max_budget_usd"] = args.max_budget_usd
        if int(state.get("iteration", 0)) >= args.max_iterations:
            print(f"[loop] 注意：已完成 iteration={state.get('iteration')}，"
                  f"达到 max_iterations={args.max_iterations}；"
                  f"要继续请显式传更大的 --max-iterations")
        if float(state.get("spent_usd", 0.0)) >= args.max_budget_usd:
            print(f"[loop] 注意：已花费 ${state.get('spent_usd', 0):.3f}，"
                  f"达到 max_budget_usd={args.max_budget_usd}；"
                  f"要继续请显式传更大的 --max-budget-usd")
        if state.get("status") in ("done", "blocked"):
            if not args.force_resume:
                print(f"[loop] 该 run 已结束: status={state.get('status')}；"
                      f"如需继续请加 --force-resume（或新建 run）")
                return 0
            print(f"[loop] --force-resume：忽略 status={state.get('status')}，继续循环")
        state["status"] = "running"
        state["stop_reason"] = None
        state["blocked_reason"] = None
        # 续接时开一个新的时间窗口；保留原始开始时间供审计。
        state.setdefault("original_started_at", state.get("started_at", time.time()))
        state["started_at"] = time.time()
    else:
        rid = time.strftime("%Y%m%d-%H%M%S") + "_" + slugify(args.task)
        run_dir = Path(args.out).resolve() if args.out else (RUNS_ROOT / rid)
        run_dir.mkdir(parents=True, exist_ok=True)
        protected = init_protected(args)
        state = default_state(args, run_dir, protected)
        state["protected_hashes"] = {
            p: hash_file((Path(p) if Path(p).is_absolute() else REPO / p))
            for p in protected
        }
        save_state(run_dir / "state.json", state)

    if "protected" not in state:
        state["protected"] = init_protected(args)
    if "protected_hashes" not in state:
        state["protected_hashes"] = {
            p: hash_file((Path(p) if Path(p).is_absolute() else REPO / p))
            for p in state["protected"]
        }

    acquire_lock(run_dir, force=args.force_lock)
    state_path = run_dir / "state.json"
    interrupted = False

    try:
        while True:
            if state.get("status") in ("done", "blocked"):
                break
            if int(state.get("iteration", 0)) >= args.max_iterations:
                state["status"] = "max_iterations"
                state["stop_reason"] = f"reached max_iterations={args.max_iterations}"
                break
            elapsed_h = (time.time() - float(state["started_at"])) / 3600.0
            if elapsed_h >= args.max_hours:
                state["status"] = "max_hours"
                state["stop_reason"] = f"reached max_hours={args.max_hours}"
                break
            if float(state.get("spent_usd", 0.0)) >= args.max_budget_usd:
                state["status"] = "max_budget"
                state["stop_reason"] = f"reached max_budget_usd={args.max_budget_usd}"
                break

            it = int(state["iteration"])
            iter_dir = run_dir / f"iter_{it:02d}"
            iter_dir.mkdir(parents=True, exist_ok=True)
            save_git_diff(iter_dir / "pre.diff")
            snap_before = workspace_snapshot()

            prompt = build_prompt(state, args, iter_dir)
            (iter_dir / "prompt.md").write_text(prompt, encoding="utf-8")

            print(f"[loop] iteration {it} | status={state.get('status')} "
                  f"| spent=${state.get('spent_usd', 0):.3f} | {iter_dir}", flush=True)

            if args.dry_run:
                print("[dry-run] prompt written to", iter_dir / "prompt.md")
                print("[dry-run] agent command would be:")
                if args.test_agent:
                    print(f"  python {args.test_agent} --prompt-file ... --report-file ...")
                else:
                    turns = (f"--max-turns {args.max_turns} "
                             if args.max_turns and int(args.max_turns) > 0 else "")
                    print(f"  {args.claude} -p --input-format text --output-format json "
                          f"{turns}--max-budget-usd {args.per_iter_budget} "
                          f"--permission-mode {args.permission_mode} --mcp-config {REPO/'.mcp.json'}")
                return 0

            try:
                agent_res = run_agent(prompt, iter_dir, state, args, state_path)
                report = read_report(iter_dir / "agent_report.json", it)
                gate = run_gates(state, args, iter_dir)
            except Exception as e:
                # 夜间无人值守：单轮异常不能让整个循环退出。
                import traceback
                tb = traceback.format_exc()
                (iter_dir / "loop_error.log").write_text(tb, encoding="utf-8")
                agent_res = {
                    "ok": False, "returncode": -1, "duration_sec": 0.0,
                    "cost_usd": 0.0, "timeout": False,
                    "stdout": str(iter_dir / "agent_stdout.jsonl"),
                    "stderr": str(iter_dir / "agent_stderr.log"),
                    "result": {"loop_error": str(e)},
                }
                report = read_report(iter_dir / "agent_report.json", it)
                gate = {
                    "ok": False,
                    "signature": sha256_bytes(str(e).encode("utf-8")),
                    "build": {"ok": False, "errors": [f"loop exception: {e}"]},
                    "scenario": {"ok": False,
                                 "verdict": {"ok": False, "errors": [str(e)]},
                                 "report": None},
                    "protected_changed": [],
                    "loop_error": tb[-4000:],
                }
                print(f"[loop] iteration {it} exception: {e} (see {iter_dir/'loop_error.log'})",
                      flush=True)

            snap_after = workspace_snapshot()
            actual_changes = snapshot_changes(snap_before, snap_after)
            write_json(iter_dir / "changes.json", actual_changes)
            state["workspace_snapshot"] = snap_after
            update_state(state, args, report, gate, agent_res, actual_changes)
            save_state(state_path, state)
            save_git_diff(iter_dir / "post.diff")

            sid = agent_res.get("session_id")
            print(f"[loop] iter {it}: build={gate['build']['ok']} "
                  f"scenario={gate['scenario']['ok']} gate={gate['ok']} "
                  f"done={report.get('done')} blocked={report.get('blocked')} "
                  f"cost=${agent_res.get('cost_usd', 0):.3f}"
                  + (f" session={sid}" if sid else ""), flush=True)

            if state.get("status") in ("done", "blocked"):
                break
            time.sleep(max(0.0, args.sleep_between))
    except KeyboardInterrupt:
        interrupted = True
        state["status"] = "interrupted"
        state["stop_reason"] = "KeyboardInterrupt"
    finally:
        final_state = state
        try:
            if interrupted:
                save_state(state_path, state)
            final_state = finalize(run_dir, state, args)
        finally:
            release_lock()
        print(f"[loop] finished: status={final_state.get('status')} "
              f"iterations={final_state.get('iteration')} "
              f"report={run_dir / 'FINAL_REPORT.md'}", flush=True)

    return 0 if state.get("status") == "done" else 2


if __name__ == "__main__":
    sys.exit(main())
