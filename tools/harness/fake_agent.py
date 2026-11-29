#!/usr/bin/env python3
"""测试用假 agent：不调用 Claude，只写一份报告。

仅供 agent_loop.py 自测：
  FAKE_AGENT_MODE=done|fail|blocked|noop
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--prompt-file", required=True)
    ap.add_argument("--report-file", required=True)
    ap.add_argument("--iter-dir", required=True)
    ap.add_argument("--iteration", type=int, required=True)
    ap.add_argument("--state-file", required=True)
    args = ap.parse_args()

    mode = os.environ.get("FAKE_AGENT_MODE", "done")
    report = {
        "iteration": args.iteration,
        "done": mode == "done",
        "blocked": mode == "blocked",
        "hypothesis": f"fake agent mode={mode}",
        "root_cause": "fake",
        "changed_files": [],
        "commands_run": [],
        "evidence": [str(Path(args.prompt_file))],
        "acceptance_checks": [],
        "next_step": "none" if mode == "done" else "try again",
        "next_prompt_hint": "fake",
        "confidence": 0.0,
        "notes": "fake agent",
    }
    Path(args.report_file).parent.mkdir(parents=True, exist_ok=True)
    Path(args.report_file).write_text(
        json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    print(json.dumps({
        "type": "result",
        "is_error": False,
        "total_cost_usd": 0.0,
        "num_turns": 1,
        "duration_ms": 1,
    }))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
