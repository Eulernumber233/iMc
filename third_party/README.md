# third_party —— 仓库内第三方库

本目录统一收拢随仓库源码编译的第三方库。项目自己的代码在 `src/`，不要在这里放业务代码。

## 目录约定

- 每个库一个子目录：`third_party/<lib>/`，尽量保留上游原始目录结构。
- 后续 Vulkan 相关库（如 volk、VMA、SPIRV-Reflect 等）统一放到 `third_party/vulkan/` 下。
- 编译期 include 路径通过 `PropertySheet.props` / `PropertySheet_debug.props` 中的
  `$(ProjectDir)third_party` 提供（json 头文件额外通过外部路径提供，见下）。
- 新增/升级第三方库时，请同步更新本文件中的版本、来源与许可证信息。

## 仓库内第三方库清单

| 目录 | 库 / 版本 | 来源 | 许可证 | 用途 / 备注 |
|---|---|---|---|---|
| `jsoncpp/src/` | jsoncpp（0.5.0 老 API） | 原 `src/jsoncpp/` | MIT / Public Domain（见上游文件头） | JSON 解析/写出。**头文件保持外置**：来自 `D:\library\libjson\include\json\`（`#include <json/json.h>`，通过 `PropertySheet*.props` 的 `IncludePath` 引入） |
| `enet/enet.h` | ENet 2.7.0（header-only，`ENET_IMPLEMENTATION` 在 `src/iMc.cpp` 定义） | 原 `src/enet/enet.h` | MIT | 局域网联机 UDP 传输 |
| `lz4/lz4.c`、`lz4/lz4.h` | LZ4 | 原 `src/net/lz4.c/.h` | BSD 2-Clause | 网络与存档方块数据压缩 |
| `entt/` | EnTT 3.4.0（header-only） | 原 `src/entt/` | MIT | ECS 粒子系统（`ECSParticleSystem` 目前处于未启用状态，保留备用） |
| `imgui/` | Dear ImGui 1.88（含 GLFW/OpenGL3 后端） | 原 `src/imgui/` | MIT | 调试面板 `src/debug/DebugUI.*` 使用 |
| `stb/stb_image.h`、`stb/stb_image_impl.cpp` | stb_image v2.30 | 原 `src/stb_image.h`、`src/std_image.cpp` | Public Domain / MIT（见文件头） | 纹理加载（`STB_IMAGE_IMPLEMENTATION` 在 `stb_image_impl.cpp`） |
| `renderdoc/renderdoc_app.h` | RenderDoc in-app API header | 原 `src/debug/renderdoc_app.h`（RenderDoc 官方发行版） | MIT | `RenderDocCapture` 动态加载 `renderdoc.dll` 用（仅测试/调试） |

## 外部预编译依赖（保持在仓库外）

以下依赖保持在 `D:\library\`，不复制进仓库；路径由 `PropertySheet.props`（Release）与
`PropertySheet_debug.props`（Debug）配置：

| 库 | Include 路径 | Lib 路径（Release / Debug） | 链接 / DLL | 用途 |
|---|---|---|---|---|
| jsoncpp 头文件 | `D:\library\libjson\include` | `D:\library\libjson\lib`（未直接链接，源码在 `third_party/jsoncpp/src`） | — | `#include <json/json.h>` |
| Assimp 6.0.2 | `D:\library\assimp-6.0.2\include` | `D:\library\assimp-6.0.2\lib\Release` / `...\Debug` | `assimp-vc143-mt.lib` / `assimp-vc143-mtd.lib`；DLL 在 `bin/release/`、`bin/debug/` | OBJ/模型加载 |
| GLM | `D:\library\glm\glm-master` | —（header-only） | — | 数学库 |
| GLFW | `D:\library\glfw\bin\include` | `D:\library\glfw\bin\Release` / `...\Debug` | `glfw3.lib` | 窗口/输入 |
| GLEW 2.2.0 | `D:\library\glew-2.2.0\bin\include` | `D:\library\glew-2.2.0\bin\lib\Release` / `...\Debug` | `glew32.lib` / `glew32d.lib`；DLL 在 `bin/` | OpenGL 函数加载 |

> 说明：jsoncpp 的**头文件**按约定继续保持外置（`D:\library\libjson\include`），只有其 `.cpp/.h/.inl` 源码放入 `third_party/jsoncpp/src/`。
