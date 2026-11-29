"""iMc 自动化测试 harness：构建、启动游戏、TCP JSON-lines 客户端。

设计要点：
- 构建默认走 MSBuild 增量；--rebuild 才全量重编（CLAUDE.md 提到的陈旧 .obj 兜底）。
- 游戏用 --automation 开启 127.0.0.1 控制通道，--test-mode 提供确定性。
- 一次只能连一个客户端：Session 内部保持一条连接；session 子命令每次短连接。
"""

from __future__ import annotations

import json
import os
import socket
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Optional


def repo_root() -> Path:
    return Path(__file__).resolve().parents[2]


HARNESS_ROOT = Path(__file__).resolve().parent


def find_msbuild() -> Path:
    env = os.environ.get("IMC_MSBUILD")
    if env and Path(env).exists():
        return Path(env)

    candidates = [
        Path(r"D:\visual studio\MSBuild\Current\Bin\MSBuild.exe"),
        Path(r"C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe"),
        Path(r"C:\Program Files\Microsoft Visual Studio\2022\Professional\MSBuild\Current\Bin\MSBuild.exe"),
        Path(r"C:\Program Files\Microsoft Visual Studio\2022\Enterprise\MSBuild\Current\Bin\MSBuild.exe"),
    ]
    for c in candidates:
        if c.exists():
            return c

    vswhere = Path(r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe")
    if vswhere.exists():
        try:
            out = subprocess.check_output(
                [str(vswhere), "-latest", "-requires", "Microsoft.Component.MSBuild",
                 "-find", r"MSBuild\**\Bin\MSBuild.exe"],
                text=True, encoding="utf-8", errors="replace",
            )
            for line in out.splitlines():
                p = Path(line.strip())
                if line.strip() and p.exists():
                    return p
        except Exception:
            pass

    raise FileNotFoundError("找不到 MSBuild；请设置环境变量 IMC_MSBUILD")


def _newest_source_mtime(root: Path) -> float:
    newest = 0.0
    paths = [root / "iMc.vcxproj", root / "iMc.vcxproj.filters",
             root / "PropertySheet.props", root / "PropertySheet_debug.props"]
    paths += list((root / "scr").rglob("*.cpp"))
    paths += list((root / "scr").rglob("*.h"))
    for p in paths:
        try:
            newest = max(newest, p.stat().st_mtime)
        except OSError:
            pass
    return newest


def build(config: str = "Debug", rebuild: bool = False, clean: bool = False,
          skip_if_unchanged: bool = False) -> dict[str, Any]:
    """调用 MSBuild。返回 {ok, skipped, command, duration_sec, errors, warnings, tail}。"""
    root = repo_root()
    msbuild = find_msbuild()
    exe = root / "x64" / config / "iMc.exe"

    if skip_if_unchanged and not rebuild and not clean and exe.exists():
        if exe.stat().st_mtime >= _newest_source_mtime(root):
            return {"ok": True, "skipped": True, "reason": "exe newer than sources",
                    "exe": str(exe), "errors": [], "warnings": [], "tail": ""}

    target = "Clean" if clean else ("Rebuild" if rebuild else "Build")
    cmd = [str(msbuild), str(root / "iMc.vcxproj"),
           f"/p:Configuration={config}", "/p:Platform=x64",
           f"/t:{target}", "/m", "/nologo", "/v:minimal"]

    started = time.time()
    try:
        proc = subprocess.run(cmd, cwd=str(root), capture_output=True, text=True,
                              encoding="utf-8", errors="replace", timeout=1800)
        output = (proc.stdout or "") + (proc.stderr or "")
        code = proc.returncode
    except subprocess.TimeoutExpired as e:
        output = (e.stdout or "") + (e.stderr or "")
        code = -1

    lines = output.splitlines()
    errors = [l for l in lines if ("error C" in l or "error LNK" in l or "fatal error" in l)]
    warnings = [l for l in lines if "warning C" in l]
    return {
        "ok": code == 0,
        "skipped": False,
        "command": " ".join(cmd),
        "duration_sec": round(time.time() - started, 2),
        "exit_code": code,
        "errors": errors,
        "warnings": warnings,
        "tail": "\n".join(lines[-40:]),
        "exe": str(exe),
    }


def find_renderdoccmd() -> Path:
    env = os.environ.get("IMC_RENDERDOCCMD")
    if env and Path(env).exists():
        return Path(env)
    candidates = [
        Path(r"G:\EnginSoft\RenderDoc\renderdoccmd.exe"),
        Path(r"C:\Program Files\RenderDoc\renderdoccmd.exe"),
        Path(os.path.join(os.environ.get("LOCALAPPDATA", ""),
                          "Programs", "RenderDoc", "renderdoccmd.exe")),
    ]
    for c in candidates:
        if c.exists():
            return c
    import shutil
    found = shutil.which("renderdoccmd")
    if found:
        return Path(found)
    raise FileNotFoundError("找不到 renderdoccmd；请设置 IMC_RENDERDOCCMD")


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


class HarnessClient:
    """到游戏内 AutomationServer 的 JSON-lines 客户端。"""

    def __init__(self, port: int, timeout: float = 30.0):
        self.port = port
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.sock.settimeout(timeout)
        self._buf = b""
        self._next_id = 1

    def cmd(self, payload: dict[str, Any], timeout: Optional[float] = None) -> dict[str, Any]:
        if timeout is not None:
            self.sock.settimeout(timeout)
        cid = int(payload.get("id", self._next_id))
        self._next_id = max(self._next_id, cid + 1)
        msg = dict(payload)
        msg["id"] = cid
        data = (json.dumps(msg, ensure_ascii=False) + "\n").encode("utf-8")
        self.sock.sendall(data)

        while True:
            while b"\n" not in self._buf:
                chunk = self.sock.recv(65536)
                if not chunk:
                    raise ConnectionError("游戏端关闭了连接")
                self._buf += chunk
            line, self._buf = self._buf.split(b"\n", 1)
            line = line.strip()
            if not line:
                continue
            reply = json.loads(line.decode("utf-8", errors="replace"))
            if reply.get("id") == cid:
                return reply
            # 其它 id 的迟到响应/事件：忽略

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


@dataclass
class GameProcess:
    repo: Path
    run_dir: Path
    port: int
    proc: Optional[subprocess.Popen] = None
    log_file: Any = None

    def start(self, config: str = "Debug", args: Optional[list[str]] = None,
              renderdoc: bool = False,
              renderdoc_cmd: Optional[Path] = None) -> None:
        exe = self.repo / "x64" / config / "iMc.exe"
        if not exe.exists():
            raise FileNotFoundError(f"找不到 {exe}，请先 build")
        self.run_dir.mkdir(parents=True, exist_ok=True)
        log_path = self.run_dir / "engine.log"
        self.log_file = open(log_path, "wb")

        cmd: list[str]
        if renderdoc:
            rd = Path(renderdoc_cmd) if renderdoc_cmd else find_renderdoccmd()
            captures = self.run_dir / "captures"
            captures.mkdir(parents=True, exist_ok=True)
            template = captures / "imc"
            # 注意：renderdoccmd capture 的用法是
            #   renderdoccmd capture [options] <executable> [program args]
            # 没有 "--" 分隔符；加了会被当成可执行文件名。
            cmd = [str(rd), "capture",
                   "-d", str(self.repo),          # 保持 cwd=仓库根（assert/shader 相对路径）
                   "-c", str(template), "-w",
                   str(exe), *(args or [])]
        else:
            cmd = [str(exe), *(args or [])]

        self.proc = subprocess.Popen(
            cmd,
            cwd=str(self.repo),
            stdout=self.log_file,
            stderr=subprocess.STDOUT,
        )

    def wait_port(self, timeout: float = 90.0) -> dict[str, Any]:
        deadline = time.time() + timeout
        last_err: Optional[Exception] = None
        while time.time() < deadline:
            if self.proc is not None and self.proc.poll() is not None:
                raise RuntimeError(
                    f"游戏提前退出 code={self.proc.returncode}，见 {self.run_dir / 'engine.log'}")
            try:
                c = HarnessClient(self.port, timeout=2.0)
                try:
                    return c.cmd({"cmd": "ping"}, timeout=5.0)
                finally:
                    c.close()
            except (OSError, ConnectionError, socket.timeout) as e:
                last_err = e
                time.sleep(0.25)
        raise TimeoutError(f"等待自动化端口 {self.port} 超时: {last_err}")

    def stop(self, graceful: bool = True) -> None:
        if graceful and self.proc is not None and self.proc.poll() is None:
            try:
                c = HarnessClient(self.port, timeout=3.0)
                try:
                    c.cmd({"cmd": "quit"}, timeout=5.0)
                finally:
                    c.close()
            except Exception:
                pass
        if self.proc is not None:
            try:
                self.proc.wait(timeout=20.0)
            except subprocess.TimeoutExpired:
                self.proc.terminate()
                try:
                    self.proc.wait(timeout=5.0)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
        if self.log_file is not None:
            try:
                self.log_file.close()
            except Exception:
                pass
            self.log_file = None


class Session:
    """一次游戏运行：构建、启动、保持控制连接。"""

    def __init__(self, repo: Optional[Path] = None, run_dir: Optional[Path] = None,
                 port: Optional[int] = None):
        self.repo = repo or repo_root()
        self.run_dir = run_dir or (HARNESS_ROOT / "runs" / time.strftime("%Y%m%d-%H%M%S"))
        self.port = port or free_port()
        self.game: Optional[GameProcess] = None
        self.client: Optional[HarnessClient] = None
        self.world_name: str = ""
        self.seed: int = 12345

    def start(self, config: str = "Debug", world: Optional[str] = None,
              seed: int = 12345, no_temporal: bool = True,
              fixed_dt: Optional[float] = 1.0 / 60.0,
              extra_args: Optional[list[str]] = None,
              renderdoc: bool = False,
              renderdoc_cmd: Optional[Path] = None,
              lock_input: bool = False) -> dict[str, Any]:
        self.run_dir.mkdir(parents=True, exist_ok=True)
        world = world or ("harness_" + time.strftime("%Y%m%d_%H%M%S"))
        self.world_name = world
        self.seed = seed
        saves_root = self.run_dir / "saves"

        args = [
            "--world", world,
            "--seed", str(seed),
            "--saves-root", str(saves_root),
            "--automation", str(self.port),
            "--test-mode",
            "--winpos", "40", "40",
        ]
        if fixed_dt:
            args += ["--fixed-dt", f"{fixed_dt:.9f}"]
        if no_temporal:
            args += ["--no-temporal"]
        if lock_input:
            # 自动化场景：忽略物理鼠标/键盘并释放光标，避免用户误触污染截图。
            args += ["--lock-input"]
        if extra_args:
            args += extra_args

        self.game = GameProcess(self.repo, self.run_dir, self.port)
        self.game.start(config=config, args=args, renderdoc=renderdoc,
                        renderdoc_cmd=renderdoc_cmd)
        ping = self.game.wait_port()
        self.client = HarnessClient(self.port, timeout=30.0)
        if not no_temporal:
            # --test-mode 默认关闭时域；显式允许时在这里改回来。
            self.client.cmd({"cmd": "config.set", "key": "disable_temporal_effects",
                             "value": False})
        return ping

    def cmd(self, payload: dict[str, Any], timeout: Optional[float] = None) -> dict[str, Any]:
        if self.client is None:
            raise RuntimeError("session 未启动")
        return self.client.cmd(payload, timeout=timeout)

    def detach_client(self) -> None:
        """关闭当前连接但保留游戏进程（供会话式 CLI 子命令逐条连接）。"""
        if self.client is not None:
            self.client.close()
            self.client = None

    def stop(self) -> None:
        if self.client is not None:
            self.client.close()
            self.client = None
        if self.game is not None:
            self.game.stop(graceful=True)
