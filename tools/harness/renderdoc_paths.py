"""外部 RenderDoc MCP 的位置解析。

agentic-renderdoc 不再放在项目目录或下载目录，而是外置在：
    G:\\Data\\MCP\\agentic-renderdoc

可用环境变量 IMC_AGENTIC_RENDERDOC_ROOT 覆盖（指向包含 src/ 和 run_mcp.py 的目录）。
"""

from __future__ import annotations

import os
from pathlib import Path

DEFAULT_ROOT = Path(r"G:\Data\MCP\agentic-renderdoc")


def agentic_root() -> Path:
    return Path(os.environ.get("IMC_AGENTIC_RENDERDOC_ROOT", str(DEFAULT_ROOT)))


def agentic_src() -> Path:
    return agentic_root() / "src"


def run_mcp_script() -> Path:
    return agentic_root() / "run_mcp.py"
