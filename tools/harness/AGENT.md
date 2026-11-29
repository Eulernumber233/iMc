# Agent 使用手册（iMc harness）

这份文档给“要改渲染/阴影/区块管线代码的 agent”看。目标：**每次改动后自己拿到一手证据**，
不要让人工开世界、移动、截图。

---

## 标准闭环

```powershell
# 1. 编译（改了 .cpp/.h）
python tools/harness/imc_harness.py build
# 若怀疑 MSVC 陈旧 .obj（改了代码行为没变），用：
python tools/harness/imc_harness.py build --rebuild

# 2. 跑最贴近改动的场景
python tools/harness/imc_harness.py run --scenario shadow_static
python tools/harness/imc_harness.py run --scenario vsm_ab
python tools/harness/imc_harness.py run --scenario shadow_orbit

# 3. 先读报告，再看图
#    tools/harness/runs/<id>/report.md
#    tools/harness/runs/<id>/verdict.json
#    tools/harness/runs/<id>/shots/*.png
#    tools/harness/runs/<id>/analysis/*_variance.png / *_diff.png

# 4. 回归对比（可选）
python tools/harness/imc_harness.py baseline diff --run tools/harness/runs/<新id> --name shadow_ref
```

`run` 的退出码：`0` = 所有客观门禁通过；`2` = 有门禁失败（但产物仍然完整，值得看）。

---

## 先看什么

| 文件 | 用途 |
|---|---|
| `report.md` | 一页汇总：编译、门禁、FPS、VSM 统计、时序/差分、截图列表、日志尾部 |
| `verdict.json` | 机器可读 PASS/FAIL + 指标摘要 |
| `shots/*_final.png` | 最终画面 |
| `shots/*_shadowvis.png` | 单帧阴影可见度（R8）：VSM/CSM 的核心中间结果 |
| `shots/*_lighting.png` | 延迟光照输出（未叠加 UI/手部） |
| `shots/*_depth.png` | G-Buffer 深度（近亮远暗） |
| `analysis/<name>_variance.png` | 固定机位 N 帧逐像素 std 热力图：闪烁/时域抖动的直接证据 |
| `analysis/<name>_diff.png` | A/B 差分热力图：缺失/多余/条带 |
| `vsm/*.json` | VSM CPU 状态：每层矩阵、页表、vToPhys、valid/lastFrame、统计 |
| `engine.log` | 游戏 stdout/stderr（崩溃/初始化失败也会进报告门禁） |

**判读建议**

- `vsm.overflow_pages > 0`：页池不足，优先看 `vsm_pool_pages` / clipmap 层数。
- 相机静止时 `pages_requested` / `pages_rendered` / 页表仍在变：页缓存或矩阵抖动。
- `shadowvis` 均值远低于 CSM 同机位：大面积误遮挡（先看深度比较 bias、层选择、页表）。
- 时序热力图局部高亮：该区域有逐帧不稳定（TAA/阴影累积/页分配/抖动）。
- 差分热力图呈规则条带/网格：页边界/级联边界/层边界对齐问题。

---

## 交互式探索（agent 边看边调）

```powershell
python tools/harness/imc_harness.py session start --out tools/harness/runs/manual
# 之后：
python tools/harness/imc_harness.py session stats --run tools/harness/runs/manual
python tools/harness/imc_harness.py session cmd   --run tools/harness/runs/manual --json-file cmd.json
python tools/harness/imc_harness.py session shot  --run tools/harness/runs/manual --name look1 --pass final --pass shadowvis
python tools/harness/imc_harness.py session stop  --run tools/harness/runs/manual
```

`cmd.json` 示例：

```json
{"cmd":"camera.set","eye":[0,80,10],"look_at":[0,70,0],"spectator":true}
{"cmd":"config.set","key":"vsm_debug_view","value":1}
{"cmd":"wait","frames":60}
{"cmd":"vsm.dump","path":"tools/harness/runs/manual/vsm/now.json"}
```

PowerShell 下 `--json` 的双引号容易被吞，**优先用 `--json-file`**。

---

## 常用命令速查

- 相机：`camera.set`（`eye`/`offset` + `look_at`/`look_at_player` + `yaw`/`pitch`）
- 平滑移动：`camera.animate`
- 等待：`wait`（帧）/ `wait_until`（区块、mesh、光照收敛）
- 时间：`time.set`（`hours` + `freeze`）
- 配置：`config.set`（VSM 参数会自动请求重建）
- 截图：`screenshot`（`pass` 可传数组）
- 数据：`stats` / `vsm.dump` / `gl.error`
- 测试实体：`entity.add/remove/clear/list`
- 造遮挡：`block.set` / `block.fill`

---

## 约束

- 测试存档写在 `tools/harness/runs/<id>/saves`，不要动用户的 `saves/`。
- 默认 `--test-mode` 关闭 TAA/AO/阴影时域并冻结时间；要测闪烁，在场景里
  `config.set disable_temporal_effects false`。
- 改了 shader 不需要手动清缓存：缓存键已包含文件内容。
- 每次结论至少附：场景名、run 目录、关键指标（FPS/overflow/temporal std/diff）、
  你看过的 1–3 张图路径。不要只说“看起来好了”。

---

## 无人值守循环的门禁场景

如果你是被 `agent_loop.py` 启动的，门禁场景由外层指定；**不要修改它**。
任务文件在 `tools/harness/tasks/`。`--max-turns` 默认不限（0），
外层用单轮预算/总预算/时间兜底，不需要再用 turn 数切断正常诊断。每轮先看上一轮实际改动
（`state.json` 的 `last_actual_changes` / `iter_NN/changes.json`），不要重复诊断。

当前“近景条纹 + 静态性能 A”的严格门禁是：

```powershell
python tools/harness/imc_harness.py run --scenario vsm_stripe_regression
```

它会：

1. 回放两个用户现场 case：`case_wall_stripe`（近景墙面/石柱斜纹）、
   `ground_grazing`（掠射地面 acne）；
2. 每个 case 分别跑 VSM 与 CSM，同机位截图 `final/shadowvis/lighting` +
   8 帧时序 + 差分；
3. 在墙面机位做 5 次性能采样取中位数。

基线 A（`vsm_depth_bias=0.01`）：`stripe_wall` diff `7.44 / 0.358`，
`stripe_ground` `10.16 / 0.530`，FPS 比值 **0.793（目标 A FAIL）**，`fps_min 250`。
当前工作区把 bias 改成 `0.12`：`8.89 / 0.467` 与 `12.28 / 0.667`，比值约 `0.89`；
画面条纹明显减少，但 `changed_ratio` 超阈值、性能 A 仍 FAIL。
目标是让 `verdict.json.ok == true`，不是放宽断言。注意 diff 阈值（15 / 0.60）
只是回归下限，**通过不代表条纹消失**，必须看原图和差分图。

门禁现在还会检查 `max_shadowvis_stripe_ratio <= 4.0` 和 `max_shadowvis_delta <= 50`：
`shadowvis` 的规则斜纹不会被 final diff 抓住（扩大 PCF 核会把最终图糊平），
但会在分块 FFT 里形成尖峰。已知反例：把 4-tap 核扩大到 5 texel 后，
final diff 只有 30–35%，`shadowvis_stripe_ratio` 仍是 **16.4** → FAIL。
不要用“更大的核/更糊的图”换 final diff。

旧的大面积误遮挡回归门禁仍要跑：

```powershell
python tools/harness/imc_harness.py run --scenario vsm_regression
```

---

## 近景 / 多视角 / 移动路径

只看远景会漏掉近景条纹/acne。需要：

```powershell
python tools/harness/imc_harness.py run --scenario shadow_closeup
```

该场景会造一个石柱，跑：
- `views`：近景地面、掠射、左右侧面、阴影侧；
- `path`：沿一条路径移动相机；
- VSM/CSM 同机位对照 + `analysis/close_*_diff.png`。

场景 DSL 新增可复用步骤：
- `{"build": {"min_offset":[...], "max_offset":[...], "type":"stone"}}`：造可控 caster；
- `{"views": {"views":[{"eye_offset":[...], "look_at_offset":[...], "shadow_mode":1, ...}]}}`；
- `{"path": {"start_offset":[...], "end_offset":[...], "look_at_offset":[...], "shots":5}}`。

## 报告必须写清“怎么修的 + 具体位置”

每轮 `agent_report.json` 必须包含：

- `solution`：修复方式与原因；
- `key_changes`：`[{file, symbol, what}]`，文件 + 函数/符号/行号 + 改了什么；
- `tools_used`：用了哪些工具，特别注明是否用了 RenderDoc（`Eval`/`Get-Texture`/`rdoc_probe`）；
- `remaining_issues`：还没解决的（例如近景仍有轻微条纹）。

外层会把最后一轮通过门禁的 `solution/key_changes` 汇总到
`FINAL_REPORT.md` 的 **Solution / Key changes**。

## 用户现场 case 与性能门禁

- 用户现场：`session case` 保存 `cases/<name>.json`，`run --case <name>` 复现；
  当前固定 `case_wall_stripe` / `ground_grazing`，不要改 case/生成场景。
- 性能目标：
  - 静态太阳目标 **A**：VSM FPS >= CSM FPS。
    组合门禁 `vsm_stripe_regression` 在墙面机位测（当前 0.793 FAIL）；
    `perf_static` 在开阔地测（当前约 0.969）。两处都要达标。
  - 缓慢移动太阳目标 **B**：`perf_slow_sun` 中 VSM >= 0.9×CSM（当前约 1.01）。
- 近景 VSM 比 CSM 慢这么多不正常；优先查每帧页重建、页缓存命中、
  可见度 pass 是否每帧全量跑，而不是先减采样。
- 任何改 PCF/采样/tap 数的改动，必须同时跑 `perf_static` 和 `perf_slow_sun`；
  并读 `metrics.jsonl` / `report.md` 的 FPS/Profiler，不能只看图像。
- `shadow_closeup` 的 `fps_min` 是 100，8-tap/重采样会直接 FAIL。

## RenderDoc（GPU 帧级证据）

```powershell
# 抓帧：必须 --renderdoc（用 renderdoccmd 注入启动）
python tools/harness/imc_harness.py run --scenario renderdoc_vsm --renderdoc --rdoc-probe

# 已有 .rdc 直接分析
python tools/harness/imc_harness.py rdoc --capture tools/harness/runs/<id>/captures/imc_frameNNN.rdc
```

产物：
- `tools/harness/runs/<id>/captures/*.rdc`
- `tools/harness/runs/<id>/renderdoc/<capture>/probe.json`（API、事件数、draw 数、资源数、最终 RT）
- `tools/harness/runs/<id>/renderdoc/<capture>/textures/*.png`（最终颜色/深度附件）

更深的交互式查询用项目根 `.mcp.json` 里的 `renderdoc` MCP 工具
（工具本体在 `G:\Data\MCP\agentic-renderdoc`，不在下载目录）：
- `Instance(action='open', file='...')` 打开无头 worker；用完 `Instance(action='close', port=...)`
- `Eval(code=...)`：在 RenderDoc 内嵌 Python 里查 pipeline state / buffer / 纹理。
  先用 `SetFrameEvent(eid, True)` 再 `GetPipelineState()`；一个 callback 只调一次
  `SetFrameEvent`（每次都是整帧重放，可能很慢）。
- `Get-Texture(resource_id, event_id)`：导出任意 RT/纹理 PNG。
- `Search-API(query)`：查 API 名字/签名。

典型用法：先用 `probe.json` 找到关键 draw 的 eventId 和 RT resource id，再
`Eval` 查该事件的 pipeline/页表纹理，或 `Get-Texture` 看中间 pass。

