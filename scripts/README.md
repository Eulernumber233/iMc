# scripts —— 联机测试脚本

原根目录下的 `test_*.bat` 统一移入本目录。脚本会先 `cd /d "%~dp0.."` 切到仓库根目录，再启动
`x64\Debug\iMc.exe` 或 `x64\Release\iMc.exe`，因此需要在仓库根目录下已有对应构建产物。

| 脚本 | 说明 |
|---|---|
| `test_host.bat` / `test_host_release.bat` | 启动一个 Host（房主），窗口在左上角，端口 60011 |
| `test_join.bat` / `test_join_release.bat` | 启动一个 Join 客户端，连接 `127.0.0.1:60011`，窗口在右上角 |
| `test_both.bat` / `test_both_release.bat` | 同时启动 Host + Join，窗口分别在左上 / 右上 |
| `test_multi.bat` / `test_multi_release.bat` | 三人联机：1 个 Host + 2 个客户端 |

> 这些 `.bat` 里的 `cd /d "%~dp0.."` 依赖当前所在目录：如果再次移动脚本，请同步调整相对层级。
