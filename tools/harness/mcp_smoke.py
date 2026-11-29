#!/usr/bin/env python3
"""端到端验证 RenderDoc MCP（stdio）：Instance open -> Eval -> Get-Texture -> close。

用法：
  python tools/harness/mcp_smoke.py --capture runs/x/captures/imc_frameNNN.rdc
"""

from __future__ import annotations

import argparse
import asyncio
import base64
import json
import sys
from pathlib import Path

from mcp import ClientSession, StdioServerParameters
from mcp.client.stdio import stdio_client

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
from renderdoc_paths import run_mcp_script  # noqa: E402

SERVER = run_mcp_script()


def _texts(result) -> list[str]:
    out = []
    for c in getattr(result, "content", []) or []:
        t = getattr(c, "text", None)
        if t:
            out.append(t)
    return out


async def main(capture: Path, out_dir: Path) -> int:
    params = StdioServerParameters(
        command=sys.executable,
        args=[str(SERVER)],
        env=None,
    )
    async with stdio_client(params) as (read, write):
        async with ClientSession(read, write) as session:
            await session.initialize()
            tools = await session.list_tools()
            print("[mcp] tools:", [t.name for t in tools.tools], flush=True)

            opened = await session.call_tool("Instance", {
                "action": "open", "file": str(capture),
            })
            texts = _texts(opened)
            print("[mcp] open:", " | ".join(texts)[:1200], flush=True)
            port = None
            for t in texts:
                try:
                    obj = json.loads(t)
                    if isinstance(obj, dict) and obj.get("ok") and obj.get("port"):
                        port = obj["port"]
                except Exception:
                    pass

            ev = await session.call_tool("Eval", {
                "code": (
                    "def work(c):\n"
                    "    return {'textures': len(c.GetTextures()), "
                    "'buffers': len(c.GetBuffers()), "
                    "'root_actions': len(c.GetRootActions())}\n"
                    "ctx.replay(work)"
                )
            })
            print("[mcp] eval:", " | ".join(_texts(ev))[:1200], flush=True)

            # 最终 RT 在本次 capture 里的 resource id（来自 rdoc_probe）。
            tex = await session.call_tool("Get-Texture", {
                "resource_id": "1000000000000000529",
                "event_id": 5452,
                "max_size": 1200,
            })
            out_dir.mkdir(parents=True, exist_ok=True)
            saved = None
            for c in getattr(tex, "content", []) or []:
                data = getattr(c, "data", None)
                if data:
                    png = out_dir / "mcp_final_rt.png"
                    png.write_bytes(base64.b64decode(data))
                    saved = png
                    break
            print("[mcp] texture:", saved, flush=True)

            if port is not None:
                closed = await session.call_tool("Instance", {
                    "action": "close", "port": port,
                })
                print("[mcp] close:", " | ".join(_texts(closed))[:600], flush=True)
            return 0


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--capture", required=True)
    ap.add_argument("--out", default=None)
    args = ap.parse_args()
    cap = Path(args.capture).resolve()
    out = Path(args.out) if args.out else (cap.parent.parent / "renderdoc_mcp")
    sys.exit(asyncio.run(main(cap, out)))
