#!/usr/bin/env python3
"""用 agentic-renderdoc 的无头 qrenderdoc worker 读取一个 .rdc 抓帧。

输出：
  <out>/probe.json          实例信息 + action/资源/最终 RT 摘要
  <out>/textures/*.png      最终 draw 的颜色/深度附件（可解码的格式）

用法：
  python tools/harness/rdoc_probe.py --capture runs/x/captures/imc_frame1.rdc \
      --out runs/x/renderdoc

说明：这是自动化用的“一次性探针”；更深的交互式查询走 .mcp.json 里的
renderdoc MCP（Eval / Get-Texture / Search-API / Instance）。
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
from renderdoc_paths import agentic_src  # noqa: E402

AGENTIC_SRC = agentic_src()
sys.path.insert(0, str(AGENTIC_SRC))

_RD_HOME = os.environ.get("IMC_RENDERDOC_HOME", r"G:\EnginSoft\RenderDoc")
if _RD_HOME:
    os.environ["PATH"] = _RD_HOME + os.pathsep + os.environ.get("PATH", "")

from server.client import RenderDocClient  # noqa: E402


PROBE_CODE = r'''
def work(controller):
    draws = []

    def walk(a):
        if int(a.flags) & int(rd.ActionFlags.Drawcall):
            draws.append(a)
        for ch in a.children:
            walk(ch)

    for a in controller.GetRootActions():
        walk(a)

    textures = []
    for t in controller.GetTextures():
        name = ""
        try:
            name = get_resource_name(t.resourceId)
        except Exception:
            pass
        textures.append({
            "id": str(int(t.resourceId)),
            "name": name,
            "w": t.width,
            "h": t.height,
            "depth": t.depth,
            "mips": t.mips,
            "format": serialize.format_description(t.format),
        })

    buffers = []
    for b in controller.GetBuffers():
        name = ""
        try:
            name = get_resource_name(b.resourceId)
        except Exception:
            pass
        buffers.append({
            "id": str(int(b.resourceId)),
            "name": name,
            "size": b.length,
        })

    res = {
        "draw_calls": len(draws),
        "textures": len(textures),
        "buffers": len(buffers),
        "texture_inventory": textures,
        "buffer_inventory": buffers,
        "actions": [],
    }

    # 只导出前 80 个 draw call，避免 JSON 过大。
    for a in draws[:80]:
        res["actions"].append({
            "eventId": a.eventId,
            "actionId": a.actionId,
            "name": a.customName,
            "flags": int(a.flags),
            "numIndices": a.numIndices,
            "numInstances": a.numInstances,
        })

    last = draws[-1] if draws else None
    if last:
        res["last_event"] = last.eventId
        controller.SetFrameEvent(last.eventId, True)
        pipe = controller.GetPipelineState()

        rts = []
        for i, d in enumerate(pipe.GetOutputTargets()):
            rts.append({
                "slot": i,
                "resource": str(int(d.resource)),
                "format": serialize.format_description(d.format),
            })
        res["output_targets"] = rts

        ds = pipe.GetDepthTarget()
        res["depth_target"] = {
            "resource": str(int(ds.resource)),
            "format": serialize.format_description(ds.format),
        }

        try:
            res["viewport"] = {
                "x": pipe.GetViewport(0).x,
                "y": pipe.GetViewport(0).y,
                "w": pipe.GetViewport(0).width,
                "h": pipe.GetViewport(0).height,
            }
        except Exception as e:
            res["viewport_error"] = str(e)

    return res

ctx.replay(work)
'''


def _decode_any(raw: bytes, width: int, height: int, fmt: dict):
    """先用 agentic 的解码器；失败则补上 depth / uint 格式。"""
    from server.tools import _decode_texture
    from PIL import Image
    import numpy as np

    img = _decode_texture(raw, width, height, fmt, 0.0, 1.0)
    if img is not None:
        return img

    name = (fmt or {}).get("name", "")
    comp_type = (fmt or {}).get("component_type", "")
    comp_bytes = int((fmt or {}).get("component_byte_width", 0) or 0)

    # 深度格式：D16 / D32 / D24S8
    if comp_type == "Depth" or name.startswith("D"):
        if comp_bytes == 4:
            need = width * height * 4
            if len(raw) < need:
                return None
            arr = np.frombuffer(raw[:need], dtype="<f4").reshape(height, width)
            arr = np.nan_to_num(arr, nan=1.0, posinf=1.0, neginf=0.0)
            v = 1.0 - np.clip(arr, 0.0, 1.0)
        elif comp_bytes == 2:
            need = width * height * 2
            if len(raw) < need:
                return None
            arr = np.frombuffer(raw[:need], dtype="<u2").reshape(height, width).astype(np.float32)
            v = 1.0 - arr / 65535.0
        else:
            return None
        return Image.fromarray((v * 255.0 + 0.5).astype(np.uint8), "L")

    # 整数纹理（VSM 页表 R32UI 等）：非零热力，log 压缩动态范围
    if comp_type in ("UInt", "SInt") and comp_bytes == 4:
        need = width * height * 4
        if len(raw) < need:
            return None
        arr = np.frombuffer(raw[:need], dtype="<u4").reshape(height, width).astype(np.float64)
        v = np.log1p(arr)
        mx = float(v.max())
        if mx > 1e-9:
            v = v / mx
        else:
            v = np.zeros_like(v)
        n = np.clip(v, 0.0, 1.0)
        r = np.clip(n * 3.0, 0.0, 1.0)
        g = np.clip(n * 3.0 - 1.0, 0.0, 1.0)
        b = np.clip(n * 3.0 - 2.0, 0.0, 1.0)
        rgb = np.stack([r, g, b], axis=2)
        return Image.fromarray((rgb * 255.0 + 0.5).astype(np.uint8))

    return None


def _save_texture(client: RenderDocClient, resource_id: str, event_id, out_path: Path,
                  max_size: int = 1024) -> dict:
    from PIL import Image
    resp = client.send("get_texture", {
        "resource_id": resource_id, "event_id": event_id,
        "mip": 0, "slice": 0, "sample": 0,
    })
    rec = {"resource": resource_id, "ok": bool(resp.get("ok"))}
    if not resp.get("ok"):
        rec["error"] = resp.get("error")
        return rec
    data = resp["data"]
    img = _decode_any(base64.b64decode(data["raw"]),
                      data["mip_width"], data["mip_height"], data["format"])
    if img is None:
        rec["error"] = "unsupported format"
        return rec
    if max_size > 0 and max(img.size) > max_size:
        scale = max_size / max(img.size)
        img = img.resize((max(1, int(img.size[0] * scale)),
                          max(1, int(img.size[1] * scale))))
        rec["scaled_to"] = list(img.size)
    elif max(img.size) < 128:
        # 页表/请求位图只有 16x16；最近邻放大，便于模型直接看。
        scale = 128.0 / max(img.size)
        img = img.resize((max(1, int(img.size[0] * scale)),
                          max(1, int(img.size[1] * scale))), Image.NEAREST)
        rec["upscaled_to"] = list(img.size)
    img.save(out_path)
    rec["png"] = str(out_path)
    rec["format"] = data.get("format")
    rec["size"] = list(img.size)
    return rec


def export_notable(client: RenderDocClient, probe: dict, out_dir: Path,
                   limit: int = 8) -> list[dict]:
    """导出阴影相关的关键中间纹理：D32/D16 深度、R32UI 页表、R8/R16 可见度。"""
    inventory = probe.get("texture_inventory") or []
    targets = {t.get("resource") for t in (probe.get("output_targets") or [])}
    event_id = probe.get("last_event")

    notable = []
    for t in inventory:
        rid = t.get("id")
        fname = (t.get("format") or {}).get("name", "")
        w, h = int(t.get("w", 0)), int(t.get("h", 0))
        if not rid or rid == "0" or rid in targets:
            continue
        if "Backbuffer" in (t.get("name") or ""):
            continue
        if w < 4 or h < 4:
            continue
        is_depth = fname.startswith("D")
        is_uint = "UINT" in fname
        is_vis = fname in ("R8_UNORM", "R16_FLOAT") and w >= 512
        if is_depth or is_uint or is_vis:
            notable.append((0 if is_depth else (1 if is_uint else 2), -w * h, t))
    notable.sort(key=lambda x: (x[0], x[1]))

    tex_dir = out_dir / "textures"
    tex_dir.mkdir(parents=True, exist_ok=True)
    out = []
    for _, _, t in notable[:limit]:
        png = tex_dir / f"tex{t['id']}_{(t.get('format') or {}).get('name','?')}.png"
        rec = _save_texture(client, t["id"], event_id, png)
        rec["name"] = t.get("name")
        rec["dims"] = [t.get("w"), t.get("h"), t.get("depth")]
        out.append(rec)
    return out


def export_textures(client: RenderDocClient, probe: dict, out_dir: Path) -> list[dict]:
    """把最终 draw 的颜色附件导出为 PNG（尽力而为）。"""
    from server.tools import _decode_texture
    from PIL import Image

    event_id = probe.get("last_event")
    targets = probe.get("output_targets") or []
    result = []
    tex_dir = out_dir / "textures"
    tex_dir.mkdir(parents=True, exist_ok=True)

    for t in targets[:4]:
        rid = t.get("resource")
        if not rid or rid == "0":
            continue
        resp = client.send("get_texture", {
            "resource_id": rid,
            "event_id": event_id,
            "mip": 0, "slice": 0, "sample": 0,
        })
        rec = {"slot": t.get("slot"), "resource": rid, "ok": bool(resp.get("ok"))}
        if not resp.get("ok"):
            rec["error"] = resp.get("error")
            result.append(rec)
            continue
        data = resp["data"]
        raw = base64.b64decode(data["raw"])
        img = _decode_texture(raw, data["mip_width"], data["mip_height"],
                              data["format"], 0.0, 1.0)
        if img is None:
            rec["error"] = "unsupported texture format"
            result.append(rec)
            continue
        png = tex_dir / f"rt{t.get('slot')}_{rid}.png"
        img.save(png)
        rec["png"] = str(png)
        rec["format"] = data.get("format")
        result.append(rec)

    # 深度附件
    dt = probe.get("depth_target") or {}
    drid = dt.get("resource")
    if drid and drid != "0":
        resp = client.send("get_texture", {
            "resource_id": drid, "event_id": event_id,
            "mip": 0, "slice": 0, "sample": 0,
        })
        rec = {"slot": "depth", "resource": drid, "ok": bool(resp.get("ok"))}
        if resp.get("ok"):
            data = resp["data"]
            raw = base64.b64decode(data["raw"])
            img = _decode_texture(raw, data["mip_width"], data["mip_height"],
                                  data["format"], 0.0, 1.0)
            if img is not None:
                png = tex_dir / f"depth_{drid}.png"
                img.save(png)
                rec["png"] = str(png)
                rec["format"] = data.get("format")
            else:
                rec["error"] = "unsupported depth format"
        else:
            rec["error"] = resp.get("error")
        result.append(rec)

    return result


def main(argv=None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--capture", required=True, help=".rdc 文件")
    ap.add_argument("--out", required=True, help="输出目录")
    ap.add_argument("--no-textures", action="store_true")
    ap.add_argument("--notable-limit", type=int, default=8,
                    help="额外导出多少张阴影相关中间纹理（深度/页表/可见度）")
    args = ap.parse_args(argv)

    capture = Path(args.capture).resolve()
    if not capture.exists():
        print(f"capture not found: {capture}", file=sys.stderr)
        return 2
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    client = RenderDocClient()
    spawn = None
    try:
        print(f"[rdoc] spawning headless worker for {capture} ...", flush=True)
        spawn = client.spawn_headless_worker(str(capture))
        print(f"[rdoc] worker port={spawn['port']} pid={spawn['pid']}", flush=True)
        client.connect(spawn["port"])

        instance_info = client.send("instance_info", {})
        print("[rdoc] instance_info ok", flush=True)
        probe_resp = client.send("eval", {"code": PROBE_CODE})
        if not probe_resp.get("ok"):
            print("[rdoc] eval failed:", json.dumps(probe_resp, ensure_ascii=False)[:2000],
                  file=sys.stderr)
            return 3
        probe = probe_resp.get("data", {})

        tex_results = []
        if not args.no_textures:
            tex_results = export_textures(client, probe, out)
            tex_results += export_notable(client, probe, out, limit=args.notable_limit)

        bundle = {
            "capture": str(capture),
            "spawn": spawn,
            "instance_info": instance_info,
            "probe": probe,
            "textures": tex_results,
        }
        (out / "probe.json").write_text(
            json.dumps(bundle, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"[rdoc] wrote {out / 'probe.json'}", flush=True)
        return 0
    finally:
        if spawn is not None:
            try:
                client.close_headless_worker(spawn["port"])
            except Exception as e:
                print(f"[rdoc] close worker failed: {e}", file=sys.stderr)


if __name__ == "__main__":
    sys.exit(main())
