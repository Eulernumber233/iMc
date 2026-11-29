# 回归基线

每个子目录是一组“已知良好”的截图 + 指标摘要，由：

```powershell
python tools/harness/imc_harness.py baseline save --run runs/<id> --name <基线名>
```

生成；用：

```powershell
python tools/harness/imc_harness.py baseline diff --run runs/<新id> --name <基线名>
```

逐图差分并输出热力图。

建议每个稳定场景各存一份基线（例如 `shadow_static_ok`、`vsm_off_ok`）。
基线截图应与场景的固定机位/冻结时间严格对应；场景一改就重新存基线。
