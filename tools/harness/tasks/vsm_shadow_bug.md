# 任务：修复 iMc 的 VSM 阴影大面积变暗 / 误遮挡

## 目标

让 `tools/harness/scenarios/vsm_regression.json` 门禁 PASS，同时不破坏 CSM、体素光照、区块管线和其他渲染效果。

## 当前现象（同一机位、冻结时间）

VSM 的误差**随太阳角变化，方向会反转**：

| 名义太阳角 | 时间 | CSM final | VSM final | CSM shadowvis | VSM shadowvis | 表现 |
|---|---|---|---|---|---|---|
| 45° | 9:00 | 160.1 | 170.3 | 180.5 | **243.1** | VSM 偏亮 / 阴影大块缺失 |
| 60° | 10:00 | 166.7 | 170.7 | 199.5 | 225.1 | 差异变小 |
| 75° | 11:00 | 170.7 | 171.0 | 216.5 | 226.2 | 差异很小 |
| 90°（正午） | 12:00 | 171.7 | **129.0** | 189.6 | **15.7** | VSM 偏暗 / 大面积误遮挡 |

- 45° 主门禁 `vsm_regression`：`mean_abs_diff≈12.0`，`changed_ratio≈0.660`，
  `shadowvis_delta≈73.9`（后两项超过阈值）
- 正午旧门禁：`43.3 / 0.740 / 174.0`
- VSM 统计（45° 诊断）：`pages_requested≈34–38`、`pages_rendered=0`、
  `overflow_pages=0`；页表 16×16；页池 4096×4096
- 视觉：45° 阴影大块缺失/过亮；正午整体压暗/误遮挡。说明问题很可能在
  **随太阳角变化的选层/页表/可见度采样**，而不是固定的一张阴影图内容。

## 验收（硬性）

运行：

```powershell
python tools/harness/imc_harness.py run --scenario vsm_regression
```

必须得到 `verdict.json` 的 `ok == true`，其中三条严格断言：

- `max_diff_mean <= 30`
- `max_diff_changed_ratio <= 0.55`
- `shadowvis_delta_max <= 50`

**禁止修改 `tools/harness/scenarios/vsm_regression.json`，禁止放宽/删除断言。**
当前实现应当是 FAIL（45°：12.0 / 0.660 / 73.9；正午：43.3 / 0.740 / 174.0），
你的工作是让它 PASS。

## 已有证据（先读再改）

- `tools/harness/runs/rdoc_vsm1/report.md`
- `tools/harness/runs/rdoc_vsm1/captures/imc_frame1360.rdc`
- `tools/harness/runs/rdoc_vsm1/renderdoc/imc_frame1360/probe.json`
- `tools/harness/runs/rdoc_vsm1/renderdoc/imc_frame1360/textures/`
  - `tex3603_D32.png`：4096×4096 VSM 物理页池
  - `tex3605_R32_UINT.png` / `tex3606_R32_UINT.png`：16×16 页表 / 请求位图
  - `tex267_R8_UNORM.png`：1200×900 阴影可见度
  - `tex255_D32.png`：2048×2048 CSM（对照）
- `tools/harness/runs/vsm_regression_check/report.md`
- `tools/harness/runs/vsm_regression_45/report.md`（45° 门禁现场）
- `tools/harness/runs/shadow_sun_angles1/report.md`（CSM 45/60/75°）
- `tools/harness/runs/vsm_sun_angles1/report.md`（VSM 45/60/75° + 每角度 vsm.dump）

RenderDoc MCP 已可用：

- `Instance(action="open", file="<rdc>")`
- `Eval(code="...")`：查 pipeline state / buffer / 页表原始值
- `Get-Texture(resource_id, event_id)`：导出任意 RT/纹理
- 用完 `Instance(action="close", port=...)`

## 建议排查顺序（每轮只验证一个假设）

1. **先分叉点**：VSM 的 `shadowvis`（R8）和最终 lighting 的乘法关系。是可见度本身就是错的，还是 lighting 采样/偏移错了？
2. **页表 / 请求位图**：层选择、`basePageX/Y`、页分配/复用、GPU mark 的 PBO 延迟一帧消费是否正确。
3. **页池内容**：页是否渲染到正确的 page/viewport；深度范围、`vsm_depth_bias`、页膨胀是否合理。
4. **clipmap 层边界**：层选择距离、过渡混合、层矩阵 snap、太阳角量化。
5. **采样**：`vsm_visibility.frag` 的页表查找、4-tap PCF、深度比较、层过渡。
6. **A/B 对照**：用 CSM 输出和 VSM 的中间纹理逐 pass 对照，确认从哪个 pass 开始分叉。

## 约束

- 不要修改 CSM、TAA、HBAO、区块管线/洪水填充光照的逻辑。
- VSM 新代码保持 `#if IMC_SHADOW_VSM` 包裹；宏关闭必须能编译。
- 遵守 CLAUDE.md：CRLF + UTF-8 BOM；jsoncpp 老 API。
- 不要 `git commit` / `git push`；外部循环会保存 diff。
- 不要修改门禁场景和 harness 防作弊脚本。

## 每轮交付

- 一个最小、可解释的修改（或明确证伪一个假设）。
- 实际编译并跑一次 `vsm_regression`，把结果写进 `agent_report.json`。
- 报告里的 `evidence` 必须是可打开的路径（报告、截图、probe.json、MCP 导出的 PNG）。
- 如果确实无解，设置 `blocked=true` 并写清缺什么信息；不要空转。
