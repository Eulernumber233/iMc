# 用户现场 case（固定世界 + 手动相机）

用于解决“我口头描述的位置 agent 复现不了”的问题：你手动走到异常点，存下
世界种子、相机位姿、时间、阴影模式，自动生成可复现场景。

## 1. 保存现场

```powershell
# 启动一个可交互会话（默认测试模式：冻结时间/固定步长/时域关闭）
python tools/harness/imc_harness.py session start --out tools/harness/runs/manual --seed 12345

# 如果问题是第一人称手持物闪烁，需要保留 TAA：
python tools/harness/imc_harness.py session start --out tools/harness/runs/manual --seed 12345 --allow-temporal
```

在游戏窗口里手动走到异常位置/角度，停下来。然后用另一条命令保存：

```powershell
# 建议 case 名用 ASCII；中文说明写到 UTF-8 文件，避免 PowerShell 传参乱码
python tools/harness/imc_harness.py session case --run tools/harness/runs/manual --name wall_stripe --note-file note.txt
```

`note.txt` 示例：

```text
近景石墙阴影边缘有规则斜纹，45° 太阳，VSM，距离约 3 米
```

保存后结束会话：

```powershell
python tools/harness/imc_harness.py session stop --run tools/harness/runs/manual
```

## 2. 自动生成的文件

```text
tools/harness/cases/<name>.json           # 现场数据
tools/harness/scenarios/case_<name>.json  # 可直接跑的场景
```

`<name>.json` 包含：

- `world` / `seed`：固定世界
- `time_hours` / `sun_moving` / `time_scale`
- `shadow_mode`（CSM/VSM）
- `disable_temporal_effects`（TAA/AO/阴影累积开关）
- `camera.eye/yaw/pitch`（你停下时的相机）
- `player.position` / `note` / 捕获时 FPS

## 3. 回放

最简单：

```powershell
python tools/harness/imc_harness.py run --case wall_stripe
```

它会自动使用 case 里的 `seed`/`world`，固定相机/时间/模式，截图
`final/shadowvis/lighting/depth`，做 8 帧时序，并断言：

- `fps_min >= 100`
- 不黑屏、无 Vulkan Validation 错误
- `max_temporal_std <= 30`

也可以手动指定 seed/world：

```powershell
python tools/harness/imc_harness.py run --scenario case_wall_stripe --seed 12345 --world <world>
```

## 4. 建议建哪些 case

当前已固定（`vsm_stripe_regression` 门禁直接使用，**不要改**）：

| case | 场景 |
|---|---|
| `case_wall_stripe` | 近景墙面/石柱阴影边缘的规则斜纹 |
| `ground_grazing` | 低角度掠射地面的 acne |

其它建议新建：

| case | 场景 |
|---|---|
| `hand_flicker` | 第一人称手持物闪烁（`--allow-temporal` 保存） |
| `perf_open` | 开阔地固定机位，用于 CSM/VSM 性能对比 |
| `page_edge` | 页/层边界附近的阴影接缝 |

性能门禁另有独立场景：`perf_static`（目标 A）和 `perf_slow_sun`（目标 B）。

## 注意

- case 名用 ASCII（路径/命令更稳）；中文说明放 `note.txt`。
- `--case` 会自动用 case 的 seed/world；不要手动换种子，否则地形不同。
- case/生成场景是“门禁输入”，agent 不应修改；`agent_loop` 会保护门禁场景。
