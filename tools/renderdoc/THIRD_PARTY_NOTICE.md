# 第三方代码说明

## agentic-renderdoc

- 来源：https://github.com/EdenLabs/agentic-renderdoc
- 版本：1.0.0
- **安装位置（外置，不在项目/下载目录）**：`G:\Data\MCP\agentic-renderdoc`
  - `src/`：上游源码快照
  - `run_mcp.py`：启动包装（sys.path / PATH / 抓帧目录）
  - `LICENSE`：MIT
- 用途：RenderDoc MCP server + qrenderdoc 内嵌扩展。Windows 上通过
  `qrenderdoc.exe --script embedded_headless.py` 做无头回放，提供 `Eval` /
  `Search-API` / `Get-Texture` / `Instance` 四个 MCP 工具。
- 本地改动：仅新增 `run_mcp.py` 启动包装，未修改上游源码。
- 可用环境变量：
  - `IMC_AGENTIC_RENDERDOC_ROOT` 覆盖工具根目录
  - `IMC_CAPTURE_DIRS` 覆盖 `Instance(discover)` 扫描的抓帧目录
  - `IMC_RENDERDOC_HOME` 覆盖 RenderDoc 安装目录（默认 `G:\EnginSoft\RenderDoc`）

项目根 `.mcp.json` 指向 `G:/Data/MCP/agentic-renderdoc/run_mcp.py`。

## RenderDoc in-app API header

- `third_party/renderdoc/renderdoc_app.h`
- 来源：RenderDoc 官方发行版（本机 `G:\EnginSoft\RenderDoc\renderdoc_app.h`）
- 许可证：MIT（文件头保留）
- 用途：`RenderDocCapture` 动态加载 `renderdoc.dll` 并调用 `RENDERDOC_GetAPI`；
  只有进程被 `renderdoccmd capture` 注入时 API 才可用。
