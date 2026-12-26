# iMc 自动化测试 harness（P0 + P1）

目标：让 agent 在没有人工开世界、移动、截图的情况下，完成
**编译 → 启动世界 → 摆相机/等待收敛 → 截图/读运行数据 → 图像与指标分析 → 报告**。

当前覆盖 P0/P1：

- 引擎内 `127.0.0.1` JSON-lines 控制通道（默认关闭，`--automation` 开启）
- 相机/玩家控制、固定步长、冻结时间、等待区块/光照收敛
- 截图：最终图 + G-Buffer / 阴影可见度 / 光照 / AO / 深度等通道
- 运行数据：FPS、Profiler、区块管线计数、VSM 页统计、Vulkan Validation 错误（`gl_errors` 字段保留恒空）
- VSM CPU 状态导出（页表 / 每层矩阵 / valid / lastFrame / 统计）
- 场景 DSL、时序方差热力图、A/B 差分、report.md / verdict.json
- **新需求开跑前先看 [`GATE_DESIGN.md`](GATE_DESIGN.md)**：门禁设计、已知坏/已知好校准、
  性能帧时间分布、反作弊指标、门禁设计会话的提示词。

RenderDoc 抓帧与 GPU 分析已接入（P2）：`--renderdoc` 用 `renderdoccmd` 注入启动，
场景里 `{"renderdoc": ...}` 触发 in-app API 抓帧；`--rdoc-probe` / `rdoc` 用
**agentic-renderdoc** 的无头 qrenderdoc worker 读取 action/资源/RT；更深的交互式
查询走 `.mcp.json` 里的 `renderdoc` MCP（`Eval` / `Search-API` / `Get-Texture` / `Instance`）。

---

## 1. 快速开始

```powershell
# 编译（默认增量；改了代码没生效时用 --rebuild）
python tools/harness/imc_harness.py build

# 最小冒烟
python tools/harness/imc_harness.py run --scenario smoke

# 固定机位阴影体检
python tools/harness/imc_harness.py run --scenario shadow_static

# 360° 环绕（视角相关伪影）
python tools/harness/imc_harness.py run --scenario shadow_orbit

# CSM vs VSM 同机位 A/B
python tools/harness/imc_harness.py run --scenario vsm_ab

# RenderDoc：注入启动 + 抓帧 + 自动读取 GPU 数据
python tools/harness/imc_harness.py run --scenario renderdoc_shadow --renderdoc --rdoc-probe
python tools/harness/imc_harness.py run --scenario renderdoc_vsm    --renderdoc --rdoc-probe

# 只分析已有 .rdc
python tools/harness/imc_harness.py rdoc --capture tools/harness/runs/<id>/captures/imc_frameNNN.rdc
```

> **输入锁定**：`run`（场景/门禁/RenderDoc）默认给游戏传 `--lock-input`：
> 释放系统光标，并忽略物理鼠标/键盘。测试过程中误触鼠标不会改相机、破坏方块或
> 切换 hotbar。`session start` 默认不锁，方便手动走到异常点录 case；无人值守
> 诊断可加 `--lock-input`。

RenderDoc 产物：

```
tools/harness/runs/<id>/captures/*.rdc                 抓帧（RenderDoc 格式）
tools/harness/runs/<id>/renderdoc/<capture>/probe.json action/资源/最终 RT 摘要
tools/harness/runs/<id>/renderdoc/<capture>/textures/  导出的颜色/深度附件 PNG
tools/harness/runs/<id>/renderdoc/<capture>/probe_stdout.txt
```

### RenderDoc MCP（agent 交互式分析）

工具本体外置在 `G:\Data\MCP\agentic-renderdoc`（源码 + `run_mcp.py`），不在项目
或下载目录；项目根 `.mcp.json` 指向它。默认抓帧目录是项目的 `tools/harness/runs/`。

`.mcp.json` 已配置 `renderdoc` server：

- `Instance`：`action=open` 打开 `.rdc` 无头 worker；`list` / `discover` / `close`
- `Eval`：在 RenderDoc 内嵌 Python 里执行代码（查 pipeline state、buffer、页表纹理等）
- `Search-API`：按名字查 RenderDoc Python API
- `Get-Texture`：把任意纹理/RT 导出成 PNG 给模型看

**需要重启 Claude Code 会话**才会加载新的 `.mcp.json`。服务端依赖
`mcp[cli]` 和 `Pillow`（当前 Python 3.12 已装）。先做一次端到端自检：

```powershell
python tools/harness/mcp_smoke.py --capture tools/harness/runs/<id>/captures/imc_frameNNN.rdc
```

> 选型说明：`renderdoc-mcp-0.3.1` 是 C++ 源码，要求 RenderDoc **1.43 源码树 +
> renderdoc.lib**；本机只有安装版 **1.47**（没有源码/import lib），编译成本高且
> 版本不匹配。`agentic-renderdoc` 是纯 Python，Windows 下通过
> `qrenderdoc.exe --script embedded_headless.py` 无头回放，已在本机 1.47 上验证
> 可打开 Vulkan 抓帧、读取动作/资源/最终 RT，并导出颜色/深度附件 PNG。

运行产物在 `tools/harness/runs/<时间戳>_<场景>/`：

```
engine.log            游戏 stdout/stderr
build.json            编译结果（错误/警告/耗时）
commands.jsonl        每条命令与响应
metrics.jsonl         每次 stats 的原始数据
raw/*.ppm             引擎直接读回的截图
shots/*.png           转换后的截图（agent 直接看这些）
analysis/*.png|json   时序方差热力图 / A/B 差分
vsm/*.json            VSM CPU 侧状态导出
report.md             汇总报告（先读这个）
verdict.json          机器可读的 PASS/FAIL + 指标摘要
```

---

## 2. 会话式操作（agent 逐步探索）

`run` 是一次性场景；如果 agent 想“先看看 → 调整 → 再看”，保持游戏运行：

```powershell
python tools/harness/imc_harness.py session start --out tools/harness/runs/manual
# 输出端口和 run_dir；之后每条命令短连接
python tools/harness/imc_harness.py session stats --run tools/harness/runs/manual
# PowerShell 下 --json 的双引号容易被吞，推荐写文件后用 --json-file
python tools/harness/imc_harness.py session cmd --run tools/harness/runs/manual --json-file cmd.json
# cmd.json 内容：{"cmd":"camera.set","eye":[0,80,10],"look_at":[0,70,0],"spectator":true}
python tools/harness/imc_harness.py session shot --run tools/harness/runs/manual --name look1 --pass final --pass shadowvis
python tools/harness/imc_harness.py session cmd --run tools/harness/runs/manual --json '{"cmd":"wait","frames":30}'
python tools/harness/imc_harness.py session stats --run tools/harness/runs/manual
python tools/harness/imc_harness.py session stop --run tools/harness/runs/manual
```

`run --keep-running` 也会在场景结束后保留游戏并写 `session.json`。

### 用户现场 case（固定世界 + 手动相机）

```powershell
python tools/harness/imc_harness.py session start --out tools/harness/runs/manual --seed 12345
# 在游戏里走到异常位置/角度，停下
python tools/harness/imc_harness.py session case --run tools/harness/runs/manual --name wall_stripe --note-file note.txt
python tools/harness/imc_harness.py session stop --run tools/harness/runs/manual
python tools/harness/imc_harness.py run --case wall_stripe
```

保存后生成 `tools/harness/cases/<name>.json` 和 `tools/harness/scenarios/case_<name>.json`。
case 会记录 world/seed、时间、CSM/VSM、时域开关、相机 eye/yaw/pitch；`run --case` 自动复现。
`--case wall_stripe` 也会命中 `cases/case_wall_stripe.json`（自动补 `case_` 前缀）。
建议每个问题建一个 ASCII 命名的 case（墙面条纹、掠射地面、手持物闪烁、性能机位等）。
中文说明用 `--note-file`，避免 PowerShell 传参乱码。

当前固定的两个现场（**不要改**）：

| case | 内容 |
|---|---|
| `case_wall_stripe` | 近景墙面/石柱阴影边缘规则斜纹（45° 太阳） |
| `ground_grazing` | 低角度掠射地面 acne |

### 组合门禁：`vsm_stripe_regression`

近景条纹 + 静态性能 **A** 一起卡：

```powershell
python tools/harness/imc_harness.py run --scenario vsm_stripe_regression --config Debug --skip-build
```

流程：两个用户现场各跑 VSM/CSM 同机位对照（`final/shadowvis/lighting` + 8 帧时序 + 差分），
再做 5 次性能采样取中位数。断言：`fps_min >= 100`、`max_temporal_std <= 30`、
`min_chunks_loaded >= 25`、`no_gl_errors`、`not_black`、
`max_diff_mean <= 15`、`max_diff_changed_ratio <= 0.60`、
`max_shadowvis_stripe_ratio <= 4.0`、`max_shadowvis_delta <= 50`、
`vsm_csm_fps_ratio_min >= 1.0`（目标 A）。

**为什么加了 shadowvis 断言**：最终图与 CSM 的 diff 可以被“扩大 PCF 核”摊平，
VSM 的 `shadowvis` 里仍然有规则斜纹，而最终图只是把它糊成低对比噪声。
新断言对 `shadowvis` 分块做 FFT，检测 VSM/CSM 同机位的条纹尖峰比；
当前一个 5-texel 核的“修复”能让 final diff 过、但 shadowvis 比值 **16.4 > 4.0**，
会直接 FAIL。diff 阈值只是回归下限，**“通过”不代表没有条纹**，仍需看原图/差分图。

### 性能门禁（目标 A/B）

- `perf_static`：太阳冻结；目标 **A：VSM FPS >= CSM FPS**
- `perf_slow_sun`：太阳缓慢移动；目标 **B：VSM FPS >= 0.9 × CSM FPS**

两者每模式采样 5 次取中位数，避免单次 `stats` 噪声。断言：
`vsm_csm_fps_ratio_min` + `fps_min`。`vsm_regression` 只保留正确性/`fps_min`，
性能单独由 `perf_*` 负责。

### 回归基线

```powershell
# 把某次“已知良好”的截图存为基线
python tools/harness/imc_harness.py baseline save --run tools/harness/runs/shadow_static2 --name shadow_ref

# 新改动跑完后，与基线逐图差分 + 指标对比
python tools/harness/imc_harness.py baseline diff --run tools/harness/runs/shadow_static3 --name shadow_ref
```

基线文件在 `tools/harness/baselines/<name>/`（同名 PNG + metrics_summary.json）。
对比结果写到 `tools/harness/runs/<id>/analysis/baseline_<name>.json` 和热力图。

---

## 3. 命令协议

传输：TCP `127.0.0.1:<--automation 端口>`，UTF-8 JSON lines。
请求 `{"id":N,"cmd":"...", ...}`，响应 `{"id":N,"ok":true,"result":{...}}`。

| cmd | 参数 | 说明 |
|---|---|---|
| `ping` | — | 握手 |
| `camera.set` | `eye`/`offset`、`look_at`/`look_at_player`、`yaw`/`pitch`、`spectator` | 设置眼睛位置/朝向；`offset` 相对玩家位置 |
| `camera.animate` | `from_eye`/`to_eye`、`from_yaw`/`to_yaw`、`from_pitch`/`to_pitch`、`frames`、`look_at` | 跨帧平滑移动，完成才响应 |
| `player.spectator` | `enabled` | 无重力/无碰撞观察者模式 |
| `player.teleport` | `pos` | 设置碰撞箱中心 |
| `player.look` | `yaw`、`pitch` | 只改视线 |
| `wait` | `frames` | 等 N 个渲染帧 |
| `wait_until` | `loaded_chunks`、`mesh_in_flight`、`light_in_flight`、`pending_light_changes`、`timeout_ms` | 等管线收敛（超时返回 `satisfied:false`） |
| `time.set` | `hours`、`freeze` | 设置世界时间并冻结 |
| `config.set` | `key`、`value` 或 `json` 对象 | 运行时改配置；VSM 参数自动请求重建 |
| `screenshot` | `path`、`pass`（字符串/数组） | 读 FBO 写 PPM；pass：`final`/`lighting`/`position`/`normal`/`albedo`/`properties`/`depth`/`shadowvis`/`ao`。Vulkan 下 `lighting` 取正向叠加前的光照快照（不含 UI/手部/模型/描边），`depth` 取第一人称清深度前的场景深度快照；语义与 GL `readTextureToPPM` 对齐（RGBA16F 浮点做 gamma，RGBA8 原样输出） |
| `stats` | `reset_profiler` | FPS/Profiler/区块/VSM/GL 错误（`gl_errors`）/ Vulkan Validation 错误（`validation_errors`） |
| `vsm.dump` | `path` | VSM CPU 状态 JSON |
| `entity.add/remove/clear/list` | 同 M0 面板 | 测试点光/发光球 |
| `block.set` | `pos`、`type`、`orient` | 放置方块（`type` 支持名字或数字） |
| `block.fill` | `min`、`max`、`type` | 批量填充（做阴影遮挡墙） |
| `profiler.reset` | — | 清零 profiler 累计 |
| `gl.error` | — | 兼容旧脚本，恒返回空数组（仅 Vulkan 后端） |
| `quit` | — | 关闭世界并退出进程 |

---

## 4. 场景 DSL

见 `scenarios/*.json`。步骤类型：

- `{"cmd": "..."}`：直接发命令；`timeout` 可覆盖默认超时
- `{"screenshot": {"name": "...", "passes": [...]}}`
- `{"stats": {"name": "..."}}`
- `{"vsm.dump": "文件名.json"}`
- `{"temporal": {"name": "...", "frames": 16, "pass": "final"}}`：连拍 + 时序方差
- `{"orbit": {...}}`：绕玩家中心环形机位逐角度截图 + stats
- `{"views": {...}}`：一组可复用固定机位（支持逐 view 切 CSM/VSM、可选每视角 temporal）
- `{"path": {...}}`：沿一条直线偏移路径移动相机，在每个采样点截图 + stats
- `{"build": {...}}`：在玩家附近用方块造墙/柱等可控 caster（近景阴影测试）
- `{"diff": {"name": "...", "a": "{{run}}/shots/a.png", "b": "{{run}}/shots/b.png"}}`
- `{"sleep": 1.0}`
- `{"assert": {...}}`：`fps_min` / `not_black` / `vsm_overflow_max` /
  `max_temporal_std` / `max_temporal_p99` / `no_gl_errors` / `min_chunks_loaded` /
  `max_diff_mean` / `max_diff_changed_ratio` / `shadowvis_delta_max`
  （harness 层还会自动追加 `no_validation_errors` 断言：Vulkan `validation_errors`
  非空会直接让 verdict 失败；`no_gl_errors` 同时检查 `gl_errors` 与 `validation_errors`）

`{{run}}` 会替换为本次 run 目录。

---

## 5. 确定性说明

`--test-mode` 会自动：

- `time_scale = 0`（冻结时间；场景可再 `time.set`）
- `view_bob_enabled = false`
- `auto_save_interval_sec = 0`
- `disable_temporal_effects = true`（关闭 TAA / AO 累积 / 阴影累积）
- 固定模拟步长（`--fixed-dt`，默认 1/60）
- 独立 `--saves-root`（不污染用户存档）

如果场景要观察时域效果（闪烁），在场景里发：

```json
{"cmd": "config.set", "key": "disable_temporal_effects", "value": false}
```

---

## 6. 常见问题

**改了代码但行为没变？**
先跑 `build --rebuild`。MSVC 增量编译/增量链接偶发使用陈旧 `.obj`（CLAUDE.md 有记录）。
日常增量构建更快；只有怀疑陈旧时才全量。

**改了 shader 但画面没变？**
着色器缓存键现在包含「路径 + 文件内容 + 预定义宏」，正常会自动失效。
仍怀疑时可加 `--rebuild-shaders`（或 `force_recompile_shaders: true`）。

**游戏启动失败 / 端口连不上？**
看 `tools/harness/runs/<id>/engine.log`。常见原因：窗口/GPU 被占用、存档目录不可写、
`--automation` 端口被占（换 `--port`）。

**截图全黑？**
`_build` 期或着色器加载失败会全黑。看 `engine.log`、`report.md` 的错误信息，
以及 `stats.validation_errors`（`stats.gl_errors` 保留恒空）。

**`--vk-screenshot` 快速调试**：`iMc.exe --test-mode
--vk-screenshot out.ppm` 渲染几帧后读回 `final` 并退出；加
`--vk-screenshot-pass lighting`（或 `depth` / `shadowvis` 等任意支持 pass）
可改为读回指定 pass。

## 7. 无人值守循环（P3）

给一个任务，外部循环会自动开一个**全新**的 Claude 会话，完成一轮
“诊断 → 修改 → 编译 → 跑门禁 → 写报告”，然后根据结果继续下一轮，直到：

- 任务完成且门禁通过；
- agent 连续两轮声明无解；
- 连续多轮没有任何代码改动且门禁失败签名不变；
- 达到 `--max-iterations` / `--max-hours` / `--max-budget-usd`。

```powershell
python tools/harness/agent_loop.py `
  --task "修复 VSM 阴影大面积变暗/缺失" `
  --scenario vsm_regression `
  --max-hours 8 --max-iterations 30 --max-budget-usd 40
```

先看会发什么、不启动 agent：

```powershell
python tools/harness/agent_loop.py --task "..." --scenario smoke --dry-run
```

用假 agent 自测编排（不花 token）：

```powershell
python tools/harness/agent_loop.py --task test --scenario smoke `
  --test-agent tools/harness/fake_agent.py --max-iterations 1
```

### 目录与交接

```
tools/harness/agent_runs/<run_id>/
  state.json                 持久记忆（任务/历史/证据/预算/状态）
  FINAL_REPORT.md            最终汇总（含 Solution / Key changes / Sessions / Tools）
  sessions.json              每轮 session_id + claude --resume 命令
  final.diff                 未提交的完整 diff（含未跟踪源码文件，不会自动 commit）
  iter_00/
    prompt.md                本轮发给 agent 的完整提示词
    agent_stdout.jsonl       claude -p 的 JSON 输出
    agent_stderr.log
    session.txt              本轮 session_id + 精确 resume 命令
    agent_report.json        本轮结构化报告（solution/key_changes/tools_used/...）
    changes.json             本轮工作区实际改动（独立于 agent 报告）
    pre.diff / post.diff     本轮前后工作区 diff（含未跟踪源码）
    gate/                    外层门禁的场景产物（report.md/verdict.json/shots）
```

每个新会话只拿到：任务、验收标准、最近 4 轮摘要、最近证据路径、报告路径，
以及**工作区实际改动**（`actual_changed_files` / `iter_NN/changes.json`）。
实际改动由外层在每轮前后做文件内容快照得到，不依赖 agent 是否来得及写
`agent_report.json`；否则 agent 在 max_turns 前改了源码却没写报告，下一轮会误判
“没改动”并重复诊断。

> **`--max-turns` 默认不限（0）。** 这是一个防止 agent 空转烧钱的旧旋钮；
> 现在外层已经有 `--per-iter-budget`、`--max-hours`、`--max-budget-usd` 兜底，
> 没必要再用 turn 数把正常的长诊断切断。想临时硬顶可传 `--max-turns 500`；
> `0` 表示不把该参数传给 claude。

### 门禁与防作弊

外层**不信任** agent 的“完成了”，自己执行：

1. `imc_harness.py build`（增量；源码变了才重编）
2. `imc_harness.py run --scenario <gate>`，以 `verdict.json.ok` 为准

默认保护（哈希校验，被改则门禁失败）：

- 门禁场景 JSON
- `tools/harness/analysis.py` / `report.py` / `scenario.py` / `imc_harness.py`
- `agent_loop.py` / `agent_prompt.md`

如果任务本来就是改 harness，加 `--no-protect-tooling`。

> 改过 harness 脚本（`agent_loop.py` / `scenario.py` / `agent_prompt.md` 等）后，
> 旧 run 里记录的 `protected_hashes` 会失效；请**新建 run**，不要直接 `--resume`
> 旧 run，否则第一轮门禁会把你的修改误判成 agent 改门禁。

> **重要**：门禁场景必须能真正表达 bug。`vsm_ab` 只是诊断用，阈值很宽松，
> VSM 画面明显异常也可能 PASS。**近景条纹 + 静态性能 A 用 `vsm_stripe_regression`**：
> 它跑两个用户现场 case 的 VSM/CSM 对照 + 差分，再做 5 次性能采样；
> 断言 `max_diff_mean<=15`、`max_diff_changed_ratio<=0.60`、
> `vsm_csm_fps_ratio_min>=1.0`。`vsm_depth_bias=0.01` 的基线是
> `7.44/0.358`、`10.16/0.530`、FPS 比值 **0.793 FAIL**；
> 当前工作区把 bias 改成 `0.12` 后实测 `8.89/0.467`、`12.28/0.667`，
> 比值约 `0.89`。画面条纹变少，但 `changed_ratio` 反而超过 0.60、
> 性能 A 仍 FAIL——这正是当前修复目标，不要靠放宽阈值绕过。
> 大面积误遮挡回归用 `vsm_regression`（当前已 PASS，不要再把它弄坏）。
> 太阳角专项诊断：`shadow_sun_angles`（CSM 45/60/75°）和
> `vsm_sun_angles`（VSM 45/60/75° + 每角度 vsm.dump）。
> 其他任务也请先做一个“会 FAIL”的门禁场景，否则循环可能在门禁通过后提前结束。

### 权限、成本与安全

- 默认 `--permission-mode bypassPermissions`（无人值守需要）。只建议在
  自己的机器/专用虚拟机上跑；结束时**必须 review `final.diff`**。
- 每轮 `--per-iter-budget`，总计 `--max-budget-usd`；循环会从 `claude -p`
  的 JSON 中累加 `total_cost_usd`。**这是 Claude Code 的估算值**（字段
  `costBasis` 可能是 `unknown`），经第三方/DeepSeek 网关时实际账单以供应商为准，
  不要拿它核对余额。
- Windows 下通过 `cmd /c claude` 启动；超时会 `taskkill /T /F` 杀掉整棵
  进程树，避免夜里留下孤儿 node/claude。
- `tools/harness/agent_runs/` 已加入 `.gitignore`。
- 中断后继续：`python tools/harness/agent_loop.py --resume tools/harness/agent_runs/<run_id>`。
- 每轮 session ID 会打印在 `[loop] iter N: ... session=<uuid>`，并写入
  `iter_NN/session.txt`、`state.json`、`sessions.json`、`FINAL_REPORT.md`。
- **交互式 `/resume` 选择器可能不显示自动化会话**：它们是 `print/SDK` 模式
  （`entrypoint=sdk-cli`）。用精确 ID 直接 resume：
  `claude --resume <session_id>`（ID 见 `sessions.json` / `FINAL_REPORT.md`）。

### 典型夜间命令

当前 VSM 主体修复（大面积变暗/误遮挡）用 `vsm_regression`：

```powershell
python tools/harness/agent_loop.py --task-file tools/harness/tasks/vsm_shadow_bug.md --scenario vsm_regression --max-hours 8 --max-iterations 40 --max-budget-usd 60 --per-iter-budget 4 --iteration-timeout-min 40 --sleep-between 10 --stop-on-no-progress 3
```

近景阴影交界方块感/精度 + 静态性能 A，用组合门禁 `vsm_stripe_regression`
（两个用户现场 case + 5 次性能采样；`shadow_closeup` 作为补充视觉检查）：

```powershell
python tools/harness/agent_loop.py --task-file tools/harness/tasks/vsm_near_shadow.md --scenario vsm_stripe_regression --config Debug --max-hours 8 --max-iterations 30 --max-budget-usd 120 --per-iter-budget 10 --permission-mode bypassPermissions
```

只保留时间/轮次/总预算/单轮预算限制；`--max-turns` 用默认 0（不限），
不再额外压 `iteration-timeout` / `stop-on-no-progress`。

早上先看：

1. `tools/harness/agent_runs/<id>/FINAL_REPORT.md`
2. `tools/harness/agent_runs/<id>/final.diff`
3. 各轮 `iter_XX/agent_report.json` / `gate/report.md`

---

---

## 运动 / 时序 / 流式加载探针（Vulkan 迁移排查新增）

TestHarness 新增了以下命令（`src/debug/TestHarness.cpp`）：

- `trace.start` / `trace.stop`：在引擎侧记录逐帧真实帧时间（ms），`trace.stop` 返回
  `avg / p50 / p90 / p95 / p99 / max / fps_avg / over_20ms / over_33ms / over_50ms`，
  `include_samples=true` 时附带逐帧样本。不依赖客户端时钟，适合测卡顿/尖峰。
- `camera.animate` 支持 `"async": true`：非阻塞线性插值飞行，可在运动期间继续发
  trace / capture 命令；`stats` 返回 `anim_running` / `anim_frame` / `anim_total`。
- `capture.burst`：连续 N 帧在主线程渲染后读回最终画面（`prefix` + `_NNNN.ppm`，
  `every` 控制间隔，`pass` 可选 final/lighting 等）。相机动画按**帧**推进，即使读回
  拖慢实时节拍，抓到的仍是连续帧位姿。

现成脚本：

```powershell
# 静态抖动 / 运动模糊/鬼影 / 停止后残影（空中斜向下飞行 80 单位）
python tools/harness/motion_probe.py --config Debug --out tools/harness/runs/motion

# 长距离飞行 + 区块流式加载/卸载帧时间分布（500 单位，600 帧）
python tools/harness/flight_probe.py --config Debug --out tools/harness/runs/flight
```

注意：`run` 场景默认 `--no-temporal`（关闭时域做确定性截图）；测 TAA/AO/阴影时域
行为需加 `--allow-temporal` 或直接用上述探针（默认开启时域）。

### 远离原点长距离性能门禁（新增）

- 场景：`far_flight`（CSM）/ `far_flight_vsm`（VSM）。从 (-100,-100) 起飞沿 +X 真实时间 25s
  飞 500 单位（20 m/s，终点距原点 25 区块，满足 >20 区块要求），记录全路程帧时间与
  chunks 时间线，到达后观察 4s 恢复；断言 `flight_fps_min`、`flight_p99_ms_max`、
  `flight_recovery_fps_min`、`flight_settle_sec_max`、`flight_end_distance_chunks_min`。

```powershell
python tools/harness/imc_harness.py run --scenario far_flight --config Debug
python tools/harness/imc_harness.py run --scenario far_flight_vsm --config Debug
```

- 也可用 `flight_probe.py` 自定义路线/速度（`--start x,y,z --distance --duration-sec --shadow-mode`），
  或 `motion_probe.py` 做静态/运动/停机画质与帧时间对比。
