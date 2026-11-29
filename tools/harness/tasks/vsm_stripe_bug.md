# 任务：消除 VSM 近景阴影条纹 / acne

## 背景

远景的大面积阴影错误已经修复（页网格 floor 漂移 + caster 缓存陈旧）。现在：
远景看起来正常，但**凑近看地面/墙面阴影仍有条纹或细密斜纹**。
本轮不要重新动已经修好的页表/滑窗逻辑，重点查采样与深度偏移。

## 先跑这些（必须）

```powershell
python tools/harness/imc_harness.py run --scenario vsm_stripe_regression --config Debug --skip-build
```

这个门禁直接回放两个**用户现场 case**（固定世界/种子/相机）：

- `case_wall_stripe`：近景墙面/石柱阴影边缘的规则斜纹；
- `ground_grazing`：低角度掠射地面的 acne。

每个 case 分别跑 VSM 与 CSM 同机位对照，截图 `final / shadowvis / lighting` + 8 帧时序，
做差分；最后在同一机位做 5 次性能采样（取中位数）。

**基线 A（`vsm_depth_bias=0.01`，4-tap 已知良好版本，45° 太阳）**：

- `stripe_wall`：diff `mean=7.44 / changed=0.358`
- `stripe_ground`：diff `mean=10.16 / changed=0.530`
- 性能：CSM 中位数 `621.7 FPS`，VSM `492.8 FPS`，比值 **0.793 → 静态目标 A FAIL**
- `fps_min 250`，区块/光照/GL/temporal 断言均通过

**基线 B（当前工作区 `vsm_depth_bias=0.12`，上一轮 agent 唯一改动）**：

- `stripe_wall`：diff `mean=8.89 / changed=0.467`
- `stripe_ground`：diff `mean=12.28 / changed=0.667`
- 性能：CSM 中位数 `454.2 FPS`，VSM `405.3 FPS`，比值 **0.892 → 仍 FAIL A**
- 画面上的规则条纹/颗粒明显减少，但 `changed_ratio` 反而超过 0.60；
  需要判断这是“VSM 更平滑导致的正常差异”还是“bias 过大导致接触阴影偏移”，
  不能直接放宽阈值。

注意：diff 断言（`15 / 0.60`）只是防止明显回归的下限，**不代表“通过=没有条纹”**。
必须打开原图和差分图看。

**至少看这些图**：

- `shots/stripe_wall_vsm_final.png`（用户现场，近景墙面）
- `shots/stripe_wall_csm_final.png` + `analysis/stripe_wall_diff.png`
- `shots/stripe_ground_vsm_final.png` / `stripe_ground_csm_final.png` + `analysis/stripe_ground_diff.png`
- 对应 `*_shadowvis.png` / `*_lighting.png`
- 额外跑 `shadow_closeup`（合成平石台 + 石柱，多视角 + 移动路径）作为补充证据

只看一张远景图就判定完成是不允许的。

## 验收

- `vsm_stripe_regression` 的 `verdict.json.ok == true`：
  - `fps_min >= 100`、`max_temporal_std <= 30`、`min_chunks_loaded >= 25`、
    `no_gl_errors`、`not_black`
  - `max_diff_mean <= 15`、`max_diff_changed_ratio <= 0.60`（回归下限）
  - `max_shadowvis_stripe_ratio <= 4.0`、`max_shadowvis_delta <= 50`：
    直接检查 `shadowvis` 的规则斜纹/阴影缺失；**不要靠扩大 PCF 核把 final diff
    糊过去**，5-texel 核的实测 ratio 是 16.4 FAIL。
  - `vsm_csm_fps_ratio_min >= 1.0`（静态太阳目标 A；当前 0.793，必须提上来）
- 肉眼看 VSM 近景阴影边缘**没有规则条纹/acne**；与 CSM 的差异只应体现在软硬/半影，
  不应有整片斜纹。
- `shadow_closeup` 的 `fps_min >= 100`，且图像无明显条纹。
- 不要回归 `vsm_regression`：修完后再跑一次，必须仍然 PASS。
- 跑 `vsm_sun_angles`（45/60/75°）确认三个太阳角下都没有新的规则条纹；
  60/75° 的近景图也要看，不能只修 45°。
- 不能修改 `tools/harness/scenarios/*.json`、`tools/harness/cases/*.json` 或放宽断言。

## 性能约束（必须同时满足）

- `shadow_closeup` 的 `fps_min >= 100`（8-tap/重采样会直接 FAIL）。
- 静态太阳性能目标 **A**：VSM FPS >= CSM FPS。两处都要满足：
  - `vsm_stripe_regression` 自带 5 次采样（`case_wall_stripe` 机位）：
    基线 A **0.793**，当前工作区约 **0.892**，仍 FAIL；
  - `perf_static` 开阔地：当前约 0.969（A 尚未达标）。
- 缓慢移动太阳性能目标 **B**：`perf_slow_sun` 中 VSM FPS >= 0.9×CSM（当前约 1.01，B 达标）。
- 性能优化不能靠少画阴影/关页/降分辨率来“作弊”：条纹和阴影完整性优先，
  性能要在视觉不退化的前提下提。
- 任何 PCF 采样数/tap 数/kernel 半径的改动，都必须重新跑 `perf_static` 和 `perf_slow_sun`。
- 近景 VSM 比 CSM 慢这么多不正常（VSM 的理论优势是页复用/按需渲染）；
  优先查每帧页重建、页缓存命中、可见度 pass 是否每帧全量跑。

## 用户现场 case

门禁里的两个 case 是用户手动走到异常位置后保存的，**不要凭描述重建地形**：

```powershell
# 单独回放某个现场（VSM，截图/时序/断言）
python tools/harness/imc_harness.py run --case case_wall_stripe
python tools/harness/imc_harness.py run --case ground_grazing
```

case 固定了世界种子、相机位姿、时间、阴影模式；换种子会导致地形不同，无法对比。
case 和门禁场景都是输入，不允许改（外部循环会校验哈希）。

## 建议排查方向

1. **斜率相关 depth bias**：当前 `vsm_depth_bias` 是常数，掠射角下会 acne；
   可改为 `bias * tan(acos(NdotL))` 或按页 texel 世界尺寸缩放。
2. **PCF 核与页 texel 尺寸**：4-tap 核在近处是否足够；页分辨率与 CSM 半影是否对齐。
3. **法线偏移**：沿 G-Buffer 法线偏移采样点，减轻自阴影。
4. **页边界/层边界**：条纹是否只在页边缘/层过渡带出现（对照 `vsm_pageid` 或页表）。
5. **clipmap 层选择**：近景是否错误地用了粗层（L1/L2），导致 texel 过大。
6. **深度比较阈值**：`vsm_visibility.frag` 里的比较是否需要按 texel 世界尺寸归一化。

## 约束

- 不要动 CSM/TAA/HBAO/区块管线/洪水填充光照。
- VSM 改动保持 `#if IMC_SHADOW_VSM`；宏关闭可编译。
- 不改门禁场景/防作弊脚本；不 commit/push。
- CRLF + UTF-8 BOM。

## 报告要求

`agent_report.json` 必须写清：

- `solution`：最终怎么消除条纹的；
- `key_changes`：文件 + 函数/符号 + 改了什么；
- `tools_used`：是否用了 RenderDoc（`Eval`/`Get-Texture` 看页表/深度/可见度）；
- `remaining_issues`：如果还有轻微条纹，写清位置和程度；
- `evidence`：近景截图、diff 热力图、门禁 verdict 路径。
