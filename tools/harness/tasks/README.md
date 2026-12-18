# 任务文件

这些是 `agent_loop.py --task-file` 的输入，不是门禁场景。任务文件可以改；
`tools/harness/scenarios/*.json` 和 `tools/harness/cases/*.json` 才是受保护输入。

| 文件 | 用途 |
|---|---|
| `vsm_shadow_bug.md` | VSM 大面积变暗 / 误遮挡（`vsm_regression`） |
| `vsm_stripe_bug.md` | VSM 近景条纹 / acne + 静态性能 A（`vsm_stripe_regression`） |
| `vsm_near_shadow.md` | VSM 近景阴影交界方块感 / 精度 + 性能 A（`vsm_stripe_regression`） |

启动示例（完整参数见 `tools/harness/README.md`）：

```powershell
python tools/harness/agent_loop.py --task-file tools/harness/tasks/vsm_near_shadow.md --scenario vsm_stripe_regression --config Debug --max-hours 8 --max-iterations 30 --max-budget-usd 120 --per-iter-budget 10 --permission-mode bypassPermissions
```

注意：

- `--max-turns` 默认不限（0）；VSM 任务不要再用 30/80 这种会切断正常诊断的硬顶。
  外层预算/时间已经兜底；想硬顶可显式传 `--max-turns 500`。
- 任务里的基线数字要跟当前 `assets/runtime_config.json` 对应；改过参数后先重跑一次门禁再更新基线。
