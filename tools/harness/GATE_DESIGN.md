# 门禁设计指南（新需求开跑前）

这份文档解决一个核心问题：**自动化能不能发现真正的问题，几乎完全取决于门禁，而不是 agent 有多努力。**

门禁不是“跑一下截图看看”，而是一组**可复现、可校准、抗作弊**的客观判据。
新需求开跑前，先用一个独立的 Claude 会话设计门禁；不要让执行修复的同一个会话
既改代码又改门禁。

---

## 1. 两阶段流程

### 阶段 A：设计并校准门禁（不要开 agent_loop）

1. **录现场**（视觉/交互问题必须做）
   ```powershell
   python tools/harness/imc_harness.py session start --out tools/harness/runs/case_rec --seed 12345
   # 手动走到异常位置，然后
   python tools/harness/imc_harness.py session case --run tools/harness/runs/case_rec --name my_case --note-file note.txt
   python tools/harness/imc_harness.py session stop --run tools/harness/runs/case_rec
   ```
   `session start` 默认不锁输入，方便手动移动；`run` 会自动锁输入。

2. **先证明门禁会 FAIL**
   - 用当前有 bug 的代码跑一次门禁，必须 `ok=false`。
   - 如果当前代码也能 PASS，说明指标没打到 bug，不要开跑。

3. **再证明门禁能 PASS**
   - 用已知良好版本（或修复后的候选版本）跑一次，必须 `ok=true`。
   - 记录两边关键指标，阈值放在两者之间并留余量；
     不要用“刚好卡在 bug 数值上”的阈值。

4. **冻结门禁**
   - `scenarios/*.json`、`cases/*.json`、`analysis.py`、`scenario.py` 是输入；
     agent_loop 会保护它们。
   - 设计门禁的会话只输出门禁/任务/启动命令，**不要顺手改渲染代码**。

### 阶段 B：跑 agent_loop

```powershell
python tools/harness/agent_loop.py --task-file tools/harness/tasks/<task>.md --scenario <gate> --config Debug --max-hours 8 --max-iterations 30 --max-budget-usd 120 --per-iter-budget 20 --permission-mode bypassPermissions
```

- `--max-turns` 默认 0（不限）；外层用时间/预算兜底。
- 每轮结束看 `iter_NN/gate/verdict.json`，不要只看 agent 的 `done`。
- 结束后人工 review `FINAL_REPORT.md`、`final.diff`、`iter_NN/changes.json`。

---

## 2. 好门禁的四个条件

1. **可复现**：固定世界种子、时间、太阳角、相机、阴影模式、时域开关、输入锁定。
2. **打在 bug 上**：当前 bug 版本必须 FAIL；只测“整体看起来还行”的指标不够。
3. **不能靠糊弄通过**：例如最终图 diff 可以被更大 PCF 核糊过去，所以必须同时看
   `shadowvis`（`max_shadowvis_stripe_ratio` / `max_shadowvis_delta`）。
4. **失败信息可定位**：verdict 里要有实际数值、样本、截图路径，agent 才能下一轮收敛。

---

## 3. 正确性/画质门禁

- 至少包含：`fps_min`、`not_black`、`no_gl_errors`、`min_chunks_loaded`、
  `max_temporal_std`。
- 阴影类问题必须包含：
  - VSM/CSM 同机位 `final` + `shadowvis` + `lighting`；
  - `diff` 的 `mean` / `changed_ratio`；
  - `shadowvis` 的 `max_shadowvis_stripe_ratio` / `max_shadowvis_delta`；
  - 45/60/75° 太阳角 + 近景多视角（`shadow_closeup`）。
- 不要用“最终图全屏平均差”作为唯一条款；它会被模糊/整体亮度变化骗过。

---

## 4. 性能门禁：不要用单次 FPS 比值

单次 5 个 FPS 样本的中位数，在 1.0 附近会来回抖；同一份代码可能 0.95~1.05。
正确的性能描述应该是**一段时间的帧时间分布**，而不是一个点：

- 预热：先跑 180+ 帧，等着色器/页分配稳定；
- 持续采样：每个模式至少 20–30 秒；
- 交错/交替：不要 CSM 全跑完再 VSM 全跑完；至少做 ABBA 或随机顺序，抵消热漂移；
- 报告：
  - 帧时间 p50 / p95 / p99 / max；
  - 1% low FPS（慢帧集合的等效 FPS）；
  - stutter 次数（例如 > 2× 中位帧时间的帧数）；
  - 与 CSM 的**分布差**，不是只比中位数；
- 判定：
  - 目标 A（静态太阳）：VSM 的 p50 不显著差于 CSM，p95/p99/1% low 不出现
    明显新低谷；
  - 目标 B（慢速太阳）：允许 0.9× 左右的余量，但仍要看 p99。
- 一次 0.996 不应该让整个循环重跑；应重复测量/看分布，或把性能门禁从
  画质门禁里拆出去，单独用 `perf_static` / `perf_slow_sun` 判。

> 当前 `run_perf` 还是 5 次 `stats` 中位数；这是已知不足。新需求如果对性能敏感，
> 先把 `perf` 扩展成帧时间序列，再开跑。

---

## 5. 让 agent“自己发现问题”的正确方式

不要指望模型盯图发现所有问题；让脚本先发现异常，再让模型看**被标记的少数图**：

1. 固定机位 + 轨道/路径移动 + 多太阳角，自动生成截图；
2. 脚本计算：
   - 时序方差（闪烁/选中框脉冲）；
   - VSM/CSM 差分；
   - `shadowvis` 分块 FFT 条纹比；
   - 阴影覆盖率/均值差；
   - 帧时间 p95/p99（性能尖峰）；
3. 只有指标超阈值时，才把对应 1–2 张图交给模型；
4. 模型负责解释“这是什么视觉问题、下一步改哪里”，不负责从 100 张图里找异常。

---

## 6. 成本说明

`agent_loop` 里的 `spent_usd` 来自 `claude -p` 的 `total_cost_usd`，是 Claude Code
按其模型价格表做的**估算**；如果模型经第三方/DeepSeek 网关，实际账单以供应商为准。
它只适合做预算上限，不要拿它核对 DeepSeek 余额。
