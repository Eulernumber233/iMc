# RenderDoc MCP（外置）

本项目使用的 RenderDoc MCP 工具不放在仓库或下载目录，而是：

```
G:\Data\MCP\agentic-renderdoc\
  src\                 agentic-renderdoc 源码
  run_mcp.py           MCP stdio 启动包装
  LICENSE              MIT
```

项目根 `.mcp.json` 已指向 `G:/Data/MCP/agentic-renderdoc/run_mcp.py`。
重启 Claude Code 后会出现 `renderdoc` MCP 工具：`Instance` / `Eval` /
`Search-API` / `Get-Texture`。

默认抓帧目录是 `G:\Data\opengl\iMc\runs`；可用 `IMC_CAPTURE_DIRS` 覆盖。
RenderDoc 安装目录默认 `G:\EnginSoft\RenderDoc`；可用 `IMC_RENDERDOC_HOME` 覆盖。
如果工具换了位置，设置 `IMC_AGENTIC_RENDERDOC_ROOT`，并同步 `.mcp.json` 的 args。

相关：
- 抓帧：`python tools/harness/imc_harness.py run --scenario renderdoc_vsm --renderdoc --rdoc-probe`
- 一次性探针：`python tools/harness/imc_harness.py rdoc --capture <rdc>`
- MCP 自检：`python tools/harness/mcp_smoke.py --capture <rdc>`
- 许可证/来源：`THIRD_PARTY_NOTICE.md`
