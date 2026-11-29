# 任务：提升 VSM 近景阴影边界精度（消除方块感）

## 背景

`vsm_depth_bias=0.12` 已经明显压掉了之前的规则斜纹/颗粒，但近景（约 1–5m）阴影交界处
仍然有明显的**方块感/台阶感**：VSM 的边缘像由一格一格的 texel 拼出来，CSM 同机位则
是连续、柔和的半影。当前不是“整张图太糊”，而是**近层分辨率/采样核不够**。

当前工作区实测（`vsm_stripe_regression`）：

- 基线 A（bias 0.01）：`stripe_wall 7.44 / 0.358`，`stripe_ground 10.16 / 0.530`，FPS 比值 0.793
- 当前 B（bias 0.12）：`stripe_wall 8.89 / 0.467`，`stripe_ground 12.28 / 0.667`，FPS 比值 0.892
- 门禁仍 FAIL：`changed_ratio 0.667 > 0.60`，`vsm_csm_fps_ratio 0.892 < 1.0`

**2026-11-20 23:11 之后的两轮已经接近通过**：

- iter 0 找到地面条纹根因：最近邻 `texelFetch` 对线性深度场的量化锯齿；
  改成虚拟纹素双线性深度重建后，地面 stripe ratio 从 70/188 降到 **2.78**。
- iter 1 找到并修掉测试确定性泄漏：`disable_temporal_effects` 下
  `frameIndex` 仍在旋转采样盘、方块选中框仍在脉冲；冻结后 temporal std 从 97 降到 4.35。
- `gate_2` / `gate_3` 连续两次 `ok=true`；最终门禁只差 FPS 比值
  `0.99599`（要求 1.0），是采样噪声，不是阴影回归。

## 当前工作区参数（2026-11-20 23:11 之后）

`assert/runtime_config.json`：

- `vsm_page_world = 8.0`（iter 0 的 A/B 最终选回 8；pageWorld=4 反而让墙面条纹更差）
- `vsm_page_texels = 128`，L0 texel = 6.25cm
- `vsm_pool_pages = 2048`（45×45 = 2025 页池；pageWorld=8 时其实 1024 也够）
- `vsm_depth_bias = 0.0`
- `vsm_light_size_world = 2.9`

`shader/vsm_visibility.frag`：

- 新增 `fetchOccluderBilinear()`：虚拟纹素空间 4 邻域双线性深度重建，
  从源头消除最近邻 `texelFetch` 的量化锯齿（地面条纹根因）；
- PCF 采样盘改成黄金角向日葵分布；删掉了之前两处蓝噪声抖动；
- PCF 半影半径下限 1.5 → **3.0 texel**；
- `searchTexels` 上限 32 → 128 texel。

`scr/render/RenderSystem.cpp`：

- `disable_temporal_effects=true` 时把 `visFrame=0` 喂给 VSM/CSM 可见度，
  冻结 `frameIndex` 旋转；
- 同一测试模式下关闭方块选中框的 `enablePulse`。

## 最新门禁结果（重要）

iter 0 把地面 stripe ratio 从 70/188 降到 **2.78**，墙面 2.14；
iter 1 修掉测试确定性泄漏后，`gate_2` / `gate_3` 连续两次 `ok=true`：

- `stripe_ground ratio 3.076`、`stripe_wall 1.075`
- `max_temporal_std 4.35 / 4.47`
- `diff 5.88 / 0.253`、`delta 15.84`
- FPS 比值 1.0356 / 1.0035

但 iter 1 的**最终门禁**只差一项：
`vsm_csm_fps_ratio_min = 0.99599`（要求 1.0），属于 FPS 采样噪声；
其余断言全部 PASS。**这不是新的阴影问题。**

下一轮不要重新诊断 shader：先手动重跑一次 `vsm_stripe_regression`；
如果 FPS 比值过线，直接收工。若仍差 <1%，先重复 2–3 次判断是否噪声，
不要为了 0.4% 去改渲染。

## 先跑这些（必须）

```powershell
python tools/harness/imc_harness.py run --scenario vsm_stripe_regression --config Debug --skip-build
```

看：

- `shots/stripe_wall_vsm_final.png` / `stripe_wall_csm_final.png`
- `shots/stripe_ground_vsm_final.png` / `stripe_ground_csm_final.png`
- `analysis/stripe_wall_diff.png` / `stripe_ground_diff.png`
- `vsm/*.json` 和 `report.md` 里的 `pages_*` / FPS / Profiler
- 需要时跑 `shadow_closeup` 和 `vsm_sun_angles`（45/60/75°）

**先确认方块感的位置**：是只在近处 1–5m，还是整层；是沿页边界，还是所有阴影边缘；
是只在 VSM，还是 CSM 也有。把结论写进报告，不要直接开始大改。

## 建议的排查顺序（一次只验证一个假设）

1. **近层分辨率（已试，保留）**
   - `vsm_page_world=4.0`、`vsm_pool_pages=2048` 已经在当前工作区；iter 1 显示
     阴影恢复、`overflow_pages=0`、性能 A 过，但 shadowvis 条纹升到 188。
   - 先保留这两个值，不要再继续降 page_world 或加核来“压”条纹；下一步先隔离
     PCSS 16-tap / 抖动是否是条纹来源（回退到简单 4-tap 做 A/B）。
   - 如果确认不是 PCSS，再检查 32×32 页表的页边界/页分配是否形成斜向拍频。
2. **页 texel 数**
   - 若不想改页世界尺寸，可试 `vsm_page_texels=256`（texel 也减半），
     但物理池显存和页填充成本约 4×，必须同时看 FPS 和 `pool_used/overflow`。
3. **采样核**
   - 当前 `vsm_visibility.frag` 每层是 4-tap `texelFetch`；分辨率提高后仍有台阶，
     再考虑 8-tap/16-tap 旋转核、或对可见度做双线性重建。
   - 加 tap 数必须重跑 `perf_static` 和 `perf_slow_sun`，不能只看近景图。
4. **选层**
   - 用 `vsm.dump` / `vsm_debug_view` 确认 1–5m 确实走 L0，没有错误落到 L1/L2。
   - 检查层边界过渡带是否在近景产生双重采样/台阶。
5. **bias 与接触阴影**
   - `0.12` 可能偏大：它压掉了 acne，但也可能让阴影边缘整体偏移，形成“块状缺口”。
   - 试斜率相关 bias 或沿法线偏移，目标是既没有 acne 又没有明显 peter-panning；
     每次只改一个参数，记录 A/B。
6. **页边界**
   - 如果台阶只出现在页边界，检查页 dilation、页表 valid 位和页边缘采样 clamp；
     不要动已经修好的页表/滑窗逻辑，只查近层边界。

## 验收

- `vsm_stripe_regression` 的 `verdict.json.ok == true`：
  - `fps_min >= 100`、`max_temporal_std <= 30`、`min_chunks_loaded >= 25`、
    `no_gl_errors`、`not_black`
  - `max_diff_mean <= 15`、`max_diff_changed_ratio <= 0.60`（当前 0.667，必须解决）
  - `max_shadowvis_stripe_ratio <= 4.0`：VSM/CSM 同机位 shadowvis 分块 FFT
    条纹尖峰比；当前 page_world=4 + PCSS 方案实测 **118.7–188.3 FAIL**。
    这是本任务的主门禁，不要用更大的 PCF 核去摊平它。
  - `max_shadowvis_delta <= 50`：VSM/CSM shadowvis 均值差，防止“阴影消失/整体变亮”
    被误判为干净。
  - `vsm_csm_fps_ratio_min >= 1.0`（静态太阳目标 A；当前 0.892）
- 肉眼看近景阴影交界**没有明显方块/台阶**；与 CSM 的差异只应体现在半影软硬，
  不应有格子状边缘。
- 不回归条纹/acne；60/75° 太阳角也要看。
- `shadow_closeup` 的 `fps_min >= 100`，图像无明显台阶。
- `vsm_regression` 仍然 PASS。
- 性能：
  - 静态太阳 A：`vsm_stripe_regression` 和 `perf_static` 都要 VSM FPS >= CSM；
  - 慢速太阳 B：`perf_slow_sun` 中 VSM >= 0.9×CSM。
  - FPS 采样噪声很大（同一配置可能 0.89~1.0 波动），**至少重复跑两次门禁**，
    不要把一次偶然 >=1.0 当成稳定通过；报告里给出每次的样本。
- 不要修改 `tools/harness/scenarios/*.json`、`tools/harness/cases/*.json`、
  `analysis.py` / `scenario.py` 或放宽断言。若认为 0.60 的 diff 阈值与视觉目标冲突，
  先记录证据和理由，不要私自改阈值。

## 约束

- 不要动 CSM/TAA/HBAO/区块管线/洪水填充光照。
- VSM 改动保持 `#if IMC_SHADOW_VSM`；宏关闭可编译。
- 允许改 `assert/runtime_config.json` 的 VSM 参数；每次只改一个变量并记录。
- 不 commit/push；CRLF + UTF-8 BOM（新 C++ 文件）。

## 报告要求

`agent_report.json` 写清：

- `hypothesis`：这一轮验证的是“分辨率不足”还是“采样核不足”；
- `root_cause`：方块感的直接来源（texel 尺寸/4-tap/页边界/选层/bias）；
- `solution` + `key_changes`：文件 + 函数/符号 + 具体参数；
- `tools_used`：是否用了 `vsm.dump` / RenderDoc（`Eval` / `Get-Texture`）；
- `remaining_issues`：还有没有台阶、在哪个距离/太阳角；
- `evidence`：近景 VSM/CSM 截图、diff、verdict、`vsm/*.json`；
- `next_step`：如果没完全解决，下一轮最值得试的一个参数。
