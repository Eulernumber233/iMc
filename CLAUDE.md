## 语言

我正在学习中文，请使用中文和我交流，我在编写项目的同时可以学习到中文的交流技巧。代码注释与提交信息使用简体中文。请遵循此约定。

# CLAUDE.md

本文件为 Claude Code (claude.ai/code) 在本仓库工作时提供指引。

## 项目概述

iMc 是一个用现代 Vulkan 1.3 和 C++20 编写的、受 Minecraft 启发的体素渲染引擎。核心特性：

- 基于 section 的区块架构（16×16×16 section，沿 Y 堆叠成 16×CHUNK_HEIGHT×16 的 chunk）
- 多线程区块管线：**三阶段任务**（Task 1 生成方块数据 → Task 2 用自身 + 4 邻居方块数据一次性构建含边界的完整 mesh → Task 3 用 9 区块（自身+8 Moore 邻居）做完整光照 BFS），由 worker 池执行
- GPU 实例 arena（size-class 分配器）+ GPU 视锥剔除 compute + `vkCmdDrawIndexedIndirect`
- 8 字节紧凑 `InstanceData`（`packed32 + blockType16 + textureLayer16`）；世界坐标在 shader 内由 `sectionBases[gl_DrawID]`（`shaderDrawParameters`）重建
- 区块增量上传：per-frame staging buffer + `vkCmdCopyBuffer`，单次改方块只拷贝变化的面；静态帧跳过重复 cull/上传/描述符更新
- 延迟渲染 + HBAO（蓝噪声 + 时域累积）+ 软阴影（PCSS+VSSM + TAA 降噪）+ 昼夜动态光照 + **体素洪水填充块光照**（多光源 BFS、透明方块衰减、RGBA8 距离缓存、增量精确重传播）
- 第一人称玩家控制、AABB 物理、地形生成、粒子、UI、第三人称玩家模型
- **物品系统**：数据/行为分离（`ItemDefinition` + `ItemStack` + 无状态 `Item` 行为），方块物品渲染成真立方体（背包图标 / 掉落物 / 手持），掉落物邻近同类堆叠 + 厚度可视化，背包「光标携带」拖拽（长按脱离 / 拖出丢弃），手持物品复用手臂挥手动画，支持自定义 OBJ 模型物品（如望远镜）
- **存档系统**：Minecraft Anvil 风格的 region 文件（`.mca`）+ LZ4 压缩 + 自动保存
- **局域网联机**：基于 ENet 的 Host/Join 架构，玩家位置同步 + 区块数据同步
- 逐 section 视锥/距离剔除；超出 `renderRadius + EVICT_MARGIN_CHUNKS` 的 GPU slot 驱逐

## 构建系统

- **IDE**：Visual Studio 2022，解决方案 `iMc.sln`
- **平台**：Windows x64，C++20（`stdcpp20`）
- **配置**：Debug 与 Release（x64 为主目标）
- **属性表**：`PropertySheet_debug.props`（Debug）/ `PropertySheet.props`（Release）定义 include/lib 路径与链接库
- **外部库**：GLFW、GLM、Assimp 从 `D:\library\` 链接；jsoncpp 0.5.0 的**头文件**保持外置（`D:\library\libjson\include`），其源码与其余仓库内第三方库（vulkan / enet / lz4 / entt / imgui / stb / renderdoc_app.h）统一放在 `third_party/`，说明见 `third_party/README.md`
- **链接的库**：`glfw3.lib`、`vulkan-1.lib`、`assimp-vc143-mt[d].lib`、`unit.lib`（Vulkan 函数主要经 volk 动态加载）
- **网络/压缩库**：ENet（`third_party/enet/enet.h`，header-only，`iMc.cpp` 里 `#define ENET_IMPLEMENTATION`）；LZ4（`third_party/lz4/lz4.h`）用于网络与存档的方块数据压缩。两者均随源码内置，无需外链。
- **调试/测试宏**：`PropertySheet_debug.props` / `PropertySheet.props` 分别定义 `IMC_TEST_HARNESS=1` / `0`。开启时编入自动化测试台、RenderDoc 抓帧、DebugUI/ImGui、TestLights 等调试代码；Release 关闭。
- **DLL**：预生成步骤把 `bin/debug/` 或 `bin/release/` 的 DLL 拷到输出目录
- **Vulkan 1.3**：仅 Vulkan 后端（OpenGL 已移除）。使用 `dynamicRendering`、`synchronization2`、`shaderDrawParameters`（`gl_DrawID` 等价）、`multiDrawIndirect`、`drawIndirectFirstInstance`、`samplerAnisotropy`、`shaderDemoteToHelperInvocation`。着色器源在 `shader/vk/`，构建期由 `tools/compile_shaders.py` 调用 `glslc --target-env=vulkan1.3` 编译到 `shader/spv/`（Release 加 `-O`）。`VkPipelineCache` 落盘 `cache/vk_pipeline_cache.bin`。
- **构建**：在 VS2022 打开 `iMc.sln`，选 x64 Debug/Release，编译运行
- **换行符**：所有源文件必须用 **CRLF**（Windows）换行。新建 `.h`/`.cpp` 时先转 CRLF（如 `unix2dos file.cpp`）再编译。纯 LF 文件会让 MSVC 误解析，报出诸如 "identifier undeclared"、"not a member of struct" 这类明明源码里有的符号的假错误。
- **文件编码**：含中文（注释）的文件优先 UTF-8 with BOM，与现有文件一致，避免 MSVC 当成 GBK。纯 ASCII 文件可用无 BOM 的 UTF-8。
- **⚠ Write 工具写入后必须修编码**：Claude Code 的 Write/Edit 工具写入的文件默认为 **LF 换行 + 无 BOM 的 UTF-8**，与 MSVC 要求的 CRLF + UTF-8 BOM 不兼容。含中文注释的新文件或大幅改动的文件写入后，**必须立即执行**：
  ```powershell
  # 一行修复 BOM + CRLF：
  $f="文件绝对路径"; $c=[IO.File]::ReadAllText($f); $u=New-Object Text.UTF8Encoding($true); [IO.File]::WriteAllText($f,$c,$u)
  ```
  验证方法：用 bash 的 `file` 命令检查，应显示 `UTF-8 (with BOM) text, with CRLF line terminators`。漏掉这一步 → 编译时大量 "语法错误:namespace" 从 `__msvc_int128.hpp` 开始级联爆出，或中文乱码导致标识符解析失败。
- **jsoncpp 注意**：内置的是老的 jsoncpp 0.5.0 API。用 `Json::Reader::parse(string, Value)` 和 `reader.getFormatedErrorMessages()`（注意拼写：单 t 的 "Formated"）。新版 `CharReaderBuilder` / `parseFromStream` **不可用**。
- **Windows `max`/`min` 宏**：`windows.h` 会定义函数式宏 `max`/`min`，间接包含它的 TU 里写 `std::max(...)` 会被展开成 `std::(...)`，报 C2589/C2062/C2059“`::` 右边非法标记 / 语法错误 )”。要么在包含前 `#define NOMINMAX`，要么写成 `(std::max)(...)` / `std::max<T>(...)`。2026-11-21 的 `RenderSystem.cpp` 半分辨率 VSM 代码就踩过这个坑。

## 架构

### 入口与会话流程

> **渲染层边界**：`src/render/vk/` 是唯一允许出现 Vulkan 类型/调用的地方；`src/render/vk/` 内部管理全部 GPU 资源（arena/SSBO/纹理/管线/模型/UI 渲染）。`src/core.h` 剥离了 GPU API 依赖，只保留 glm/STL/常量；上层通过 `src/Handles.h` 的 `TextureHandle` 等句柄与 `src/render/RenderSystem.h` 门面交互。

`src/iMc.cpp` —— 仅做最小工作：导出独显标志（`NvOptimusEnablement` / `AmdPowerXpressRequestHighPerformance`）、`#define ENET_IMPLEMENTATION` 引入 ENet 实现、`srand(13)`、构造 `CliManager`、解析命令行、`cli.run()`。

`src/CliManager.h/.cpp` —— 会话管理器，是真正的程序骨架：
- **持久化 Vulkan 上下文**：`initPersistentContext()` 经 `render/vk/VkApp` 初始化 GLFW 与持久 `VkContext`（Instance/Device/VMA/管线缓存），纹理等容器对象加载到 `VkTextureMgr` 单例；后续每个游戏窗口共享该设备，所以返回主菜单再开新世界不必重载纹理。
- **菜单循环**（`run()`）：New World / Load Save / LAN Join / Exit。世界选择、种子输入（FNV-1a 把字符串种子哈希成 64 位）、网络模式（Single / Host）都在这里交互式收集到 `SessionConfig`。
- **命令行直启**：支持 `--host [port]`、`--join <addr> [port]`、`--world <name>`、`--winpos <x> <y>`，跳过交互菜单（用于多开联机调试）。命令行默认端口 **60011**。`--render-backend` 仅兼容性保留（只支持 Vulkan）。
- 每个会话：`createWindow()` → 构造 `World` → 若联网调 `world.setupNetworking()` → `runWorldSafe()`（用 SEH `__try/__except` 包住 `world.run()`，崩溃时回菜单而非退出）→ `destroyWindow()`。

### 核心系统

- **World**（`src/World.h/.cpp`）—— 顶层编排器。拥有 Player、ChunkManager、RenderSystem、（联网时）NetManager、（非 Join 模式时）ChunkSaveManager。设置 GLFW 输入回调并转发给 Player。`NetMode` 枚举：`None`（单机）/ `Host`（开房）/ `Join`（加入）。
  - **构造**：Join 模式不创建存档（种子由服务端分发，客户端不本地持久化）；其余模式创建 `ChunkSaveManager` 并 `createWorld` 或 `openWorld`。
  - **`run()` 初始化顺序**：建 RenderSystem（栈上）→ 建 ChunkManager → **Join 模式必须在 `initialize()` 前 `setNetworkClient(true)`**（否则会走本地地形生成）→ `chunkManager->initialize()` → `netManager->setChunkManager()`。
    - Host：进 800ms 的 `netManager->update()` 循环消化握手（着色器编译等耗时操作期间客户端的 JOIN_REQUEST 不会超时）。
    - Join：进最多 15 秒的初始地形同步循环，直到 `getLoadedChunkCount() >= 25`（玩家周围 5×5）。
    - 读档玩家位置 / 皮肤。
  - **主循环**（每帧严格顺序）：`netManager->update()`（帧首 poll+dispatch）→ `player->update()` → 把本地玩家位置/朝向写入 `NetState` → **`chunkManager->update(camera)`**（CPU 侧 Task 1/2/3 集成与活跃区块更新）→ **`chunkManager->updateLighting()`**（CPU 增量光照传播，标记脏 section）→ 新世界出生点计算 → `renderSystem.render(..., netManager)`（开头 `ChunkRenderer::sync` 上传脏 section/光照 SSBO 并构建/剔除 draw list，然后执行各渲染 pass）→ swap + poll → `Profiler::frame()`。
  - **退出**：保存玩家状态 + `chunkManager->saveAllDirtyChunks()` + 关存档。

- **Player**（`src/Player.h/.cpp`）—— 整合相机、物理、移动（行走/奔跑/下蹲/观察者模式）、物品栏（hotbar）、方块交互（raycast 放置/破坏）、AABB 碰撞。三段速移动 + 双击冲刺。`getSaveData()` / `loadSaveData(PlayerSaveData)` 做存档；`getPosition()` / `setPosition()` 供网络同步（传送）。第三人称由 `toggleThirdPerson()`（F3）切换。
  - **走路镜头抖动**（`updateViewBob`）：仅本地第一人称叠加到相机（`m_viewBobOffset`，不改 `m_position`，故网络对端看不到；第三人称不加，同原版 MC）。相位按水平位移推进（步频同步），垂直 2× 频率、左右 1× 频率、前后随垂直同频；奔跑更强。参数 `view_bob_enabled/scale/run_scale`。
  - **贴地探测**（`updatePhysics`）：落地碰撞把玩家推到地面上方 `PHYSICS_BIAS`(0.001m)，而高帧率下每帧重力下坠量 g·dt² 小于此间隙 → 玩家悬空、`m_onGround` 反复 true/false 抖动（带动落地动画/镜头/模型抖动）。修复：上一帧着地且未上升时强制至少下探 `GROUND_STICK`(0.02m)，保证每帧稳定碰到地面。

- **ChunkManager**（`src/chunk/ChunkManager.h/.cpp`）—— 区块生命周期编排。**三阶段任务管线**（注意：与旧的 "build + 异步 stitch" 设计不同，已重构为下列三阶段）：
  - **Task 1（`JOB_BUILD`）**：worker 上跑 `TerrainGenerator::fillChunkBuffer`（或从磁盘 / 网络拿数据）填一个临时整 chunk buffer，再切片成 **16 个 section `BlockBox`**（`ChunkBoxes`），**不含任何 mesh**。结果进 `m_pendingBlockData`，主线程消化后存入 `m_blockReady`（`BlockReadyEntry`，持有 `ChunkBoxes` + 4-bit `neighborBlockReady` 标记哪些邻居方向已就绪）。
  - **Task 2（`JOB_MESH`）**：当一个 chunk **自身和 4 个横向邻居的方块数据都就绪**时，投递 mesh 任务。`MeshBuildInput` 携带自身 16 个 box（直接共享给生成出来的 Section，零拷贝）+ 4 邻居各 16 个 box（`shared_ptr`）。worker 把 self box `setBox` 进 Section，读邻居边界时对邻居对应 section 的 box **持读锁拷出一层**，一次性构建**含全部内部面 + 全部跨 chunk 边界面**的 16 个 section。结果进 `m_pendingMeshResults`。**没有独立的 stitch 阶段** —— 边界在 Task 2 里就一次缝好了，因为 worker 此时能（持读锁安全地）看到邻居方块数据。
  - **状态容器**：
    - `m_inFlight`（`ChunkKey → 时间戳`）：Task 1 在途（生成/磁盘/网络），带 `INFLIGHT_TIMEOUT_SEC = 5.0` 超时重试（主要服务网络客户端丢包重请求）。
    - `m_blockReady`（`ChunkKey → BlockReadyEntry`）：方块数据就绪、等邻居凑齐以投 Task 2。**这是 worker mesh 任务读取的方块数据来源**。
    - `m_meshInFlight`（`set<ChunkKey>`）：Task 2 在途。
    - `m_loadedChunks`（`ChunkKey → unique_ptr<Chunk>`）：mesh 完整，可渲染可交互。
    - `m_activeChunks`（`vector<Chunk*>`）：`m_loadedChunks` 中在玩家渲染半径内的子集，逻辑更新 + 渲染候选。
  - **不再持有任何 GPU 资源**：GPU arena / SSBO / indirect buffer / GPU 视锥剔除 / 光照 SSBO 全部在 `src/render/vk/chunk/VkChunkRenderer`；`ChunkManager` 只通过只读视图（`getActiveChunks` / `getLoadedChunks` / `getCamera` / `getLightCaches` 等）与版本号/释放事件向渲染层提供 CPU 数据。
  - **每帧流程（CPU 部分）**：`integrateBlockData`（drain Task 1 结果 → 存入 `m_blockReady` → `notifyNeighborsBlockReady` → `checkAndSubmitMesh` 投递够格的 Task 2，受 `MAX_BLOCK_INTEGRATE_PER_FRAME = 8` 配额）→ `integrateMeshResults`（drain Task 2 结果 → `loadMeshResult` 装入 Chunk 放进 `m_loadedChunks` → `linkNeighbors` → `checkAndSubmitLightBFS` 投递够格的 Task 3，受 `MAX_MESH_INTEGRATE_PER_FRAME = 4` 配额）→ `drainLightResults`（drain Task 3 结果 → 写入 `m_lightCaches` → 标记 dirty，受 `MAX_LIGHT_INTEGRATE_PER_FRAME = 2` 配额）→ `requestMissingChunks`（从中心向外按 Chebyshev 环补满在途队列）→ `updateActiveChunks`。GPU 上传与 draw command 构建由 `VkChunkRenderer::sync` 在 `VkRenderSystem::render` 开头完成：上传活跃 chunk 的脏 section（受 evict 半径与 `max_uploads_per_frame` 过滤）→ 上传脏光照 section/查找表到 SSBO → 构建/剔除 indirect 命令缓冲 + `sectionBases`（binding=0 SSBO，shader 内由 `gl_DrawID` 等价索引）→ 每 pass 发一次 `vkCmdDrawIndexedIndirect`。
  - **GPU slot 驱逐**：由 `VkChunkRenderer::sync` 执行；超出 `renderRadius + EVICT_MARGIN_CHUNKS` 的 chunk 释放其 section arena slot，CPU 数据保留；`Section::notifyGpuSlotReleased` 清增量状态，重新入界时强制全量重传。
  - **远距离卸载**：超出 `renderRadius + UNLOAD_MARGIN_CHUNKS` 的 chunk 整体卸载（`unloadDistantChunks`），卸载前 dirty chunk 会存盘。
  - **存档集成**：`setSaveManager()`、`saveAllDirtyChunks()`、`doAutoSave()`（按 `auto_save_interval_sec` 定时）。Task 1 在 worker 里会先尝试 `ChunkSaveManager::loadChunk`，磁盘没有才地形生成。
  - **网络集成**：`setNetworkClient(true)` 让客户端跳过本地地形生成；`setNetworkChunkRequester(fn)` 注册回调，缺 chunk 时发 `CHUNK_REQUEST`；`importChunkData(x, z, blocks)` 把网络收到的方块数据塞进管线（绕过生成）；`forceChunkLoad(pos)` 供服务端按需响应。
  - **光照系统集成**：
    - `m_lightCaches`（`unordered_map<uint64_t, SectionLightCache>`）—— CPU 端光照缓存，每 section（16³）存 RGBA8（R/G/B=光色 0–255，A=到最近光源的曼哈顿距离）。由 Task 3 和增量更新两路写入。
    - **GPU 光照 SSBO 已移入 `VkChunkRenderer`**（binding=2 光照数据 + binding=3 section→offset 查找表）；`VkChunkRenderer::sync` 读取 `ChunkManager` 暴露的光照缓存/脏集合并上传、管理槽位与按需扩容。延迟光照 pass 通过 `m_lightingSet3` 绑定（每帧槽描述符指向这两条 SSBO）。
    - `m_dirtyLightSections`（`unordered_set<uint64_t>`）—— 脏光照 section 集合，任何路径修改光照缓存后插入。替代 per-cache 脏标记，避免每帧 O(N) 全量扫描；由 `VkChunkRenderer` 消费后清空。
    - **Task 3（`JOB_LIGHT`）**：当 chunk 自身及 **8 个 Moore 邻居**全部 loaded 时投递。`LightBuildInput` 携带 9 个 chunk 的 BlockBox（shared_ptr 零拷贝），worker 做 3×3 区域完整 BFS，产出 `LightBuildResult`（中心 chunk 的 16 个 section 光照数据 + per-section 光源位置列表）。主线程 `drainLightResults` 消费（受 `MAX_LIGHT_INTEGRATE_PER_FRAME=2` 配额）。
    - **增量光照更新**（`updateLighting`）：`PendingLightChange` 记录方块变动的 old/new BlockType，区分四种情况：空气→光源（新增光源）、光源→空气（移除光源）、空气→不透明（遮挡）、不透明→空气（去遮挡）。统一策略：清空受影响区域 + 找出邻近光源 + 多源合并 BFS 重传播。稠密 chunk 网格 + last-chunk 缓存优化 BFS 内 blockQuery（零哈希查找）。
    - **光源管理**：光源属性从 `BlockType` 静态表派生（`getLightDefForBlock`），遵循「唯一数据源」原则，无独立的 `LightSource` 结构体或光源注册表。压缩光源坐标 16-bit（localX:4 + worldY:8 + localZ:4），存在 Section 的 `m_lightSources` 向量中供 `sourceQuery` 使用。

- **Chunk**（`src/chunk/Chunk.h/.cpp`）—— `SECTION_COUNT`（HEIGHT=256 时为 16）个 Section 的容器。持有 4 个横向邻居指针（`m_neighbors[4]`，±X/±Z）用于跨 chunk 交互路由，以及 8-bit `m_lightNeighborsReady` 位掩码追踪 Moore 邻居的 loaded 状态供 Task 3 就绪检测。`m_nonEmptyMask` 位掩码：第 i 位置 1 表示 section[i] 有可见面，每次改 mesh 后刷新。`setBlockAndUpdate` 路由到所属 section 并更新 6 邻居（处理跨 section + 跨 chunk）。`isMeshReady()` 区分"方块数据就绪" vs "mesh 完整"。`isLightBfsReady()` 当自身+8 Moore 邻居全部 loaded 时返回 true；`m_lightBfsDone` 标记 Task 3 已完成。

- **Section**（`src/chunk/Section.h/.cpp`）—— GPU mesh 存储单元。持有：
  - `m_box: std::shared_ptr<BlockBox>` —— section 的 16-bit/格 方块状态数据 + 一把读写锁，打包在 `BlockBox`（`src/chunk/BlockBox.h`）里（见下方「区块数据唯一来源」）。方块数组每格低 8 位 `BlockType`，bits 8–11 `orient`，bits 12–15 预留。公开 API **只认 `BlockState`** —— `getBlock` 返回 `BlockState`，`setBlock(x,y,z, BlockState)` 写完整状态（持 `m_box->mutex` 写锁）。`addFaceLocal(x,y,z, BlockFace, BlockState)` 同理（orient 从 state 读出后塞进 `InstanceData.packed`）。`shared_ptr` 让 `adoptFrom` / `setBox` 是指针移动而非拷贝。Section 显式禁拷贝（防两个 Section 共享同一 box）、保留 move。
  - `m_instanceData`（可见面向量）和 `m_PosToInstanceIndex`（`BlockFaceLocKey → index` 映射）。
  - `m_gpuSlot` 是 API 中立的 `SectionGpuSlot` POD（offset/capacity/count），真正 GPU 句柄和 arena 在 `render/vk/chunk/`。
  - `isEmpty()` 是"无可见面"的权威信号（查 index map，不查 vector）。
  - 增量上传状态机：`m_dirty`（本帧需上传）/ `m_dirtyIndices`（上次上传后改动的索引，供 `VkChunkRenderer` 增量 staging 拷贝）/ `m_freeSlots`（`BLOCK_ERRER` 占位位置，`addFaceLocal` 复用）/ `m_fullRebuildPending`（强制下次走全量 `reupload`）/ `clearDirty()`（上传成功后重置）。
  - **建图即 reserve**：`rebuildVisibilityInternal` 末尾为 `m_instanceData` 和 `m_PosToInstanceIndex` 各多 reserve 1024 项。这在 worker 线程做，使 Task 2 缝边界面（每 section 最多约 1024 个边界面）时不触发堆分配和 rehash —— 全局 malloc 锁下的堆分配曾是实测瓶颈。
  - **光照数据**：`m_lightData`（`shared_ptr<SectionLightData>`，16³ RGBA8 格，含 RGB + 曼哈顿距离）和 `m_lightSources`（`shared_ptr<vector<uint16_t>>`，压缩光源坐标）。由 Task 3 产出写入，增量更新时通过 swap-and-pop 维护光源列表。`m_lightDirty` 标记光照数据是否有待上传的变更。

- **VkChunkRenderer**（`src/render/vk/chunk/VkChunkRenderer.h/.cpp`）+ **VkChunkArena**（`VkChunkArena.h/.cpp`）—— 区块 GPU 渲染数据管理器。拥有 size-class GPU 实例 arena（区间空闲表，分配/释放 O(1)）、section→slot 映射、每帧槽 staging / indirect / sectionBases / cullParams 缓冲、光照 SSBO、GPU 视锥剔除 compute（`frustum_cull.comp`）与 VSM caster/几何变更队列。每帧由 `VkRenderSystem::render` 开头的 `sync` 拉取 CPU 状态：增量上传脏 section、更新光照 SSBO、重建 draw list；**静态帧跳过**（draw list 代与剔除参数未变时跳过 sectionBases/indirect/cullParams 写入、`recordPrePass` 不 dispatch compute，FrameUniforms UBO 逐字节比较后不变不写，描述符仅在缓冲重分配时重写）。

- **VkRenderSystem**（`src/render/vk/VkRenderSystem.*`，门面 `src/render/RenderSystem.*` 委托）—— Vulkan 延迟渲染管线（Vulkan 1.3、全 dynamic rendering、sync2）：
  1. **G-Buffer pass**（`g_buffer.*` + `VkChunkRenderer`）—— 4 颜色附件（position/normal RGBA16F、albedo/properties RGBA8）+ D32 深度；GPU 视锥剔除后一次 `vkCmdDrawIndexedIndirect` 画所有可见 section；
  2. **HBAO / 时域累积 / blur**（`VkAoPass`）；
  3. **阴影**：CSM 4 级联 + PCSS 可见度 + 时域累积（`VkShadowPass`），或 **VSM**（`VkVirtualShadowMap`：GPU 页标记 + 逐页深度 + 可见度，动态 caster 玩家 AABB 标脏）；`shadow_mode` 运行时切换；
  4. **延迟光照**（`deferred_lighting.*`）—— 输出到每帧槽 composite RGBA16F；结束前拷贝出 lighting 快照（测试读回）；组合阳光+环境光+块光照 SSBO+自发光+点光数组；
  5. **正向 pass**（`VkForwardRenderer`）—— 本机模型+手持物、远程玩家、掉落物、测试灯光、粒子、描边（composite 色 + 复用 G-Buffer 深度），并快照深度供测试读回；
  6. **TAA / 合成**（`VkTaaPass`）—— composite → TAA 历史 ping-pong → 拷贝到交换链；
  7. **第一人称 pass**（`VkForwardRenderer`，相机空间 70° 投影 + 镜头 bob，清深度后画到交换链）；
  8. **UI / ImGui pass**（`VkUIRenderer` + `VkImGuiBackend`）—— 准星/hotbar/背包/数字/图标与 F1 面板叠加到交换链；
  9. 拷到 `m_lastFrame`（测试读回）并 present。
  - **每帧槽（2 帧重叠）** 各自拥有命令缓冲/fence/信号量、G-Buffer、UBO/SSBO/描述符与光照快照；跨帧历史（AO/阴影/TAA）由提交端信号量串行化。
  - **昼夜动态光照**（太阳绕 YZ 平面旋转、`m_sunIntensity`/`m_sunWarmth`）与测试点光打包在 `VkRenderSystem` 内；`toggleWeather/emitBlockDebris/getParticleCount` 转发到 `VkForwardRenderer`。
  - **测试读回** `capturePassToPPM`：`final`（交换链拷贝）、`lighting`（光照快照）、`position/normal/albedo/properties/depth`（G-Buffer 或场景深度快照）、`ao`、`shadowvis`。

### 区块数据唯一来源（`BlockBox` + section 读写锁）

历史上 chunk 的方块数据曾有两份：玩家修改的 `Section::m_blocks` 和一份「为邻居 mesh 准备的快照」`Chunk::m_fullBlockData`。这会导致：玩家改了边界方块后，邻居做 Task 2 时读到过期快照，生成出错误的边界可见面（多面 / 缺面）—— 单人模式碰不到，多人服务端会暴露。现已重构为**唯一数据源**：

- **`BlockBox`**（`src/chunk/BlockBox.h`）：一个 section（16³）的 `std::array<BlockState, 4096> blocks` + 一把 `std::shared_mutex mutex`，打包在一起。含 `shared_mutex` 故不可移动 / 拷贝，**全程只通过 `std::shared_ptr<BlockBox>` 传递**（`ChunkBoxes = array<shared_ptr<BlockBox>, 16>`）。
- **唯一所有者**：Task 1 产出 box → `m_blockReady` 持有 → Task 2 把 self box 直接 `setBox` 进生成的 Section → `adoptSections` move 进 loaded chunk。**从生成到 loaded 全程同一份 box，无第二份快照。** 玩家修改、邻居读边界、网络序列化、存盘都走它。
- **锁规则**：
  - 玩家改方块 `Section::setBlock` 持 **写锁**（`unique_lock`）。
  - worker 读邻居边界（`ChunkWorkerPool` 内 `copyBoundaryLayerFromBox`）持 **读锁**（`shared_lock`）—— 两个邻居同时做 Task 2 都读同一 box 是读读共享、不互斥。
  - 网络 `serializeChunkFromBlocks` 持读锁拷 section 快照。
  - 主线程内部串行读（`getBlockAt` 碰撞 / raycast、`saveChunkToDisk` 存盘）**不加锁** —— 它们与玩家改方块同为主线程、天然串行，与 worker 的读锁是读读共享。
- **生命周期**：worker 投递时拷邻居 `shared_ptr`（引用计数 +1）。即使邻居 chunk 在 worker 读边界期间被卸载，box 也活到读取结束，**不会悬挂**。
- self box 在本 chunk LOADED 前玩家无法触碰，故 worker 读 / 写 self 不加锁。

### 网络模块（`src/net/`）

基于 **ENet**（UDP，可靠/不可靠通道分离）的客户端-服务端局域网联机。Host 是权威端（持有存档），Join 是纯客户端（不落盘，从服务端拿种子和区块）。

- **NetManager**（`NetManager.h/.cpp`）—— 顶层网络管理器。
  - `host(port, worldName, seed)` / `join(ip, port, playerName)` / `update()`（每帧 poll + dispatch + 发送本地脏属性）/ `leave()`。
  - 玩家管理：`getLocalPlayer()` / `getPlayer(id)` / `getPlayers()`（`id → unique_ptr<NetPlayer>`）。服务端维护 `m_peerToPlayer`（`ENetPeer* → playerId`）。
  - 状态：`isHosting()` / `isConnected()` / `getLocalPlayerId()` / `getWorldSeed()` / `getWorldName()` / `getLocalNetState()` / `getLocalSkinName()`。
  - 地形同步入口：`setChunkManager(cm)`（内部 `m_chunkSync.init`）、`sendChunkData` / `broadcastChunkData` / `sendChunkRequest`。
  - 消息分发 `dispatchMessage` 按 `NetMsgType` 路由到一组 handler（服务端 / 客户端各一套）。
- **NetTransport**（`NetTransport.h/.cpp`）—— ENet 薄封装。`createServer` / `createClient` / `connect` / `poll`（非阻塞收事件）/ `sendReliable` / `sendUnreliable` / `flush`。
- **NetMessage / NetCommon**（`NetMessage.h/.cpp`、`NetCommon.h`）—— 消息编解码与协议常量。
  - 消息格式：4 字节 header（`uint8 msgType` + `uint8 reserved` + `uint16 payloadLen`）+ payload。
  - 通道：`CHANNEL_RELIABLE=0`（可靠有序，JOIN/CHUNK/重要属性）、`CHANNEL_UNRELIABLE=1`（不可靠无序，高频位置同步）。
  - `MAX_MSG_PAYLOAD=32768`、`DEFAULT_MAX_CLIENTS=32`、`NetConstants::DEFAULT_PORT=60011`（与 CliManager 命令行/菜单默认端口一致）。
  - `NetMsgType`：`JOIN_REQUEST/ACCEPT/DENY`、`PLAYER_JOINED/LEFT/LIST`、`PROPERTY_SYNC`、`CHUNK_DATA/REQUEST/RESPONSE`、`BLOCK_CHANGE`（预留）、`CHAT_MESSAGE`（预留）、`PING`、`CUSTOM`。便捷工厂 `NetMessage::joinRequest(...)` 等。
- **NetObject / NetObjectManager**（`NetObject.h/.cpp`、`NetObjectManager.h/.cpp`）—— 属性复制框架。`NetObject` 用宏注册可复制属性（带可靠性级别 + `OnRep` 回调），脏标记驱动；`NetObjectManager` 管对象生命周期、每帧收集脏属性打包成 `PROPERTY_SYNC`。
- **NetPlayer**（`NetPlayer.h/.cpp`）—— 网络玩家对象，内含 `PlayerNetState`（`NetObject` 子类，复制 `position` / `yaw` / `pitch`，均为 Unreliable，`OnRep` 更新渲染缓存）。本地玩家每帧把位置/朝向写进它，远端收到后驱动 `RenderSystem::renderRemotePlayers`。
- **NetChunkSync**（`NetChunkSync.h/.cpp`）—— 地形同步。
  - 服务端：`pushChunks()`（增量推新晋升到 loaded 的 chunk）、`pushAllChunks(peer)`（新玩家加入时全量推、按距离排序）、`handleChunkRequest`（按需响应，优先从 loaded 序列化，否则从 block-ready 数据，没有则挂 pending 等就绪）。per-peer `m_sentChunks` 去重。
  - 客户端：`onChunkData(data, len)` 解析（可能是多 chunk 批量），逐 chunk 调 `ChunkManager::importChunkData`。
  - chunk 序列化：每 section 用 LZ4 压缩 4096 个 `BlockState`，`FLAG_HAS_DATA` 区分全空气 section。
- **NetSerializer**（`NetSerializer.h`）—— `MemoryStream` + 各类型读写（含 `glm::vec3`、`BlockState`）。

### 存档模块（`src/save/`）

Minecraft Anvil 风格的区块持久化。目录结构：`saves/<worldName>/world.json` + `saves/<worldName>/region/r.<rx>.<rz>.mca`。

- **ChunkSaveManager**（`ChunkSaveManager.h/.cpp`）—— 高层世界级存档。
  - 世界管理：`listWorlds(savesRoot="saves")`（静态，扫描返回 `WorldInfo{name, path, seed, lastPlayed}`）、`createWorld(name, seed)` / `openWorld(name)` / `closeWorld()`。
  - 区块 I/O（**线程安全**，`m_ioMutex` 串行化）：`loadChunk(pos, outBuf)` / `saveChunk(pos, buf)` / `chunkExists(pos)`，buffer 大小必须 = `CHUNK_VOLUME`（65536）。**worker 线程在 Task 1 里调 `loadChunk`，故必须线程安全。**
  - 玩家状态：`loadPlayerState(PlayerSaveData&)` / `savePlayerState(PlayerSaveData)`，存进 `world.json`。`PlayerSaveData = {posX/Y/Z, yaw, pitch}`。
  - region 缓存：`unordered_map<int64 key, unique_ptr<RegionFile>>`，key = `(rx<<32)|rz`。
  - chunk → region 定位：`regionX = floorDiv(chunkX, 32)`，本地坐标 `localX = chunkX - rx*32`。
  - chunk 内用 **TLV**（Tag-Length-Value）编码：header tag + 每 section 一个 blocks tag（LZ4 压缩的 4096 `BlockState`），便于将来扩展字段。
- **RegionFile**（`RegionFile.h/.cpp`）—— 底层 `.mca` 文件 I/O，格式借鉴 Minecraft Anvil。
  - 常量：`REGION_SIZE=32`（32×32=1024 chunk/region）、`SECTOR_SIZE=4096`、`HEADER_BYTES=8192`、`MAX_CHUNKS=1024`。
  - 8KB header：1024 个 offset（低 24bit = sector 起始偏移，高 8bit = sector 个数，0=未使用）+ 1024 个 timestamp。
  - chunk 数据：`4B uncompressed_size + 1B compression(0=none/1=zlib) + N 字节数据`，按 4KB sector 对齐。
  - `readChunk` / `writeChunk` / `hasChunk`；`allocateSectors` 用 best-fit 找空闲区间或追加到末尾。
  - 本类**不加锁**，由 `ChunkSaveManager` 的 `m_ioMutex` 负责串行化。

### 支撑系统

- **BlockType / BlockState**（`src/chunk/BlockType.h/.cpp`）—— `BlockType` 是 1 字节枚举（AIR/STONE/…）；`BlockProperties::hasAxis` 标记轴向感知方块（目前只有 `BLOCK_WOOD`）。`BlockState` 是 chunk 子系统通用的 2 字节每格记录：低 8 位 `BlockType`，bits 8–11 `BlockOrient`（`ORIENT_PX..ORIENT_NY`=0..5，`ORIENT_NONE=0xF`），bits 12–15 预留（未来水位/生长/光照）。**`BlockType` 是 chunk 子系统内部实现细节** —— Section / Chunk / ChunkManager / `Ray::HitResult::blockState` 都收发 `BlockState`（用 `.type()` 比对 `BLOCK_AIR` 等）；`BlockType` 只在非 chunk 子系统（物品栏、粒子碎屑、UI）露面。`InstanceData` 是 GPU 面向的 **8 字节** 结构：`uint32 packed`（bits 0–3 lx，4–7 ly，8–11 lz，12–14 face，15–18 orient，19–31 预留）+ `uint16 blockType` + `uint16 textureLayer`。用 `InstanceData::makePacked(...)` 编码、`unpackX/Y/Z/Face` 解码。世界坐标 shader 内重建，不存 CPU。
- **PlacementContext**（`src/item/Item.h`）—— `{adjacentPos, hitFace, playerForward}`，由 `Player::tryPlaceBlock` / `tryBreakBlock` 传入 `Item::onRightClick` / `onLeftClick`。`BlockItem::onRightClick` 用 `GetBlockProperties(type).hasAxis` 决定是否从 `hitFace` 推 orient（轴向块如木头）还是写 `ORIENT_NONE`。`BlockFace` 数值 0..5（RIGHT/LEFT/FRONT/BACK/UP/DOWN）刻意与 `BlockOrient` 0..5 相同，`orientFromHitFace` 就是个 `static_cast`。
- **TerrainGenerator**（`src/generate/`）—— Perlin 噪声地形。`fillChunkBuffer(BlockState*, ivec2)` 是 worker 用的线程安全路径（无共享可变状态），每格写 `ORIENT_NONE` —— 轴向块由放置侧代码产生，不由世界生成产生。
- **Collision**（`src/collision/`）—— `AABB`（玩家碰撞）、`Ray`（方块拾取）、`PhysicsConstants.h`。
- **Particle**（`src/render/vk/objects/VkForwardRenderer.*`）—— CPU 模拟天气雪 + 方块碎屑 + billboard 渲染（替代 GL 测试性 GPU compute 粒子）。
- **Model**（`src/model/` + `src/render/vk/objects/VkForwardRenderer.*`）—— `src/model/` 负责 CPU 模型/动画（`PlayerModel` 几何数据+挥手状态、`PlayerAnimator`、`SkinManager`、`PlayerHandConfig`）；Vulkan 正向渲染器用 Assimp 加载模型/皮肤纹理并按路径缓存材质，绘制本机/远程玩家、手持物、掉落物与 OBJ 自定义物品。
- **UI**（`src/UI/` + `src/render/vk/ui/VkUIRenderer.*`）—— `src/UI/` 只保留数据/布局/交互（`UIManager`、`UIHotbar`、`UIInventory`、`UISlot`、`UINumber` 像素缓冲，无 GPU API）；`VkUIRenderer` 遍历组件树做 2D quad 批处理（纹理来自 `VkTextureMgr`；UINumber/UIText 动态纹理按版本重建、旧图延迟 2 帧回收），在第一人称 pass 后画到交换链。`UISlot::setContent` 的 `iconTexOverride` 为 `TextureHandle`（方块物品等距立方体图标）。
- **Light**（`src/chunk/light/`）—— 体素洪水填充块光照系统（CPU 数据/算法，归在 chunk 下）：
  - `LightSource.h` —— 光源属性静态表（`LightDef`：color/intensity/radius），从 `BlockType` 派生（目前支持萤石和火把）。`kMaxLightRadius=16.0f`。压缩 16-bit 光源坐标（localX:4 + worldY:8 + localZ:4），存在 Section 的 `m_lightSources` 中。
  - `LightCache.h` —— `SectionLightCache`：每 section（16³=4096 格）RGBA8 缓存。`set`/`get`/`maxSet`（逐分量 max-clamp 写入，多源混合用）/`writeRawData`（Task 3 整块回填）。A 通道存到最近光源的**曼哈顿距离**（0=光源格，255=无光照），供增量更新精确计算衰减。
  - `LightPropagation.h/.cpp` —— 体素 BFS 传播引擎。`propagateMultiSource`（多光源同时入队，共享 visited+queue，每格仅访问一次）、`propagateSingle`/`propagateAll`/`propagateRegion`、`propagateOcclusion`/`propagateDeocclusion`（统一「清空+重传播」策略，不再依赖估算）。支持透明方块衰减（水+2，树叶+1 等效距离）。使用 `thread_local` ring buffer + per-source visited 数组。
- **Shader / 管线**（`src/render/vk/VkShader.*`、`util/VkPipelineBuilder.*`）—— 加载 `shader/spv/` 离线编译产物（`tools/compile_shaders.py` PreBuildEvent 调用 `glslc --target-env=vulkan1.3`，Release 加 `-O`）；SPIRV-Reflect 反射自动生成描述符 set 布局与 push constant 范围并构建 dynamic rendering 管线。`VkContext` 持有 **`VkPipelineCache` 磁盘缓存**（`cache/vk_pipeline_cache.bin`，shutdown 时保存）；`force_recompile_shaders`（或 `--rebuild-shaders`）忽略旧缓存。
- **DebugUI**（`src/debug/DebugUI.h/.cpp`）—— F1 开合的 Dear ImGui 调试面板（受 `IMC_TEST_HARNESS` 控制）；ImGui 后端为 `src/render/vk/ui/VkImGuiBackend.*`（`imgui_impl_glfw` + `imgui_impl_vulkan`，dynamic rendering，`imconfig.h` 定义 `IMGUI_IMPL_VULKAN_USE_VOLK`）。World 在渲染命令录制前构建 ImGui 帧，`VkRenderSystem::recordFrame` 在 UI 之后把 ImDrawData 录进同一命令缓冲。实时调整手持物品 TRS（`held_display.json`）、Shadow/VSM 面板、ImGui Demo。
- **TextureMgr**（`src/render/vk/objects/VkTextureMgr.*`）—— 从 `assets/textures/` 加载方块纹理数组（mip + 各向异性）、2D UI/图标纹理、Cube 纹理与采样器缓存，对外用 `TextureHandle`；提供 `loadItemIcons()` 与 `registerTexture2DFromRGBA()`（离屏图标注册）。
- **VkApp / VkContext / VkSwapchain**（`src/render/vk/`）—— 持久 Vulkan 上下文（Instance/PhysicalDevice/Device/GraphicsQueue/VMA/VkPipelineCache）、VkTextureMgr 加载、纹理层查表回调注册、物品图标加载、GLFW_NO_API 窗口与交换链生命周期；`CliManager`/`World`/`TestHarness`/`DebugUI` 只调用 `VkApp.h` / `RenderSystem` 门面。
- **RuntimeConfig**（`src/RuntimeConfig.h/.cpp`）—— 单例，首次访问时加载 `assets/runtime_config.json`。改 JSON 即可调参，不必重编。支持 **文件热重载**（`HotReload.h`）：每 0.25s 检测文件修改时间，变更时自动重新读入 JSON 覆盖运行时值，解析失败保留旧值自愈。仅对主线程消费的配置即时生效（渲染/光照/AO 等）；worker 线程读取的字段（线程数/渲染半径等启动期一次性值）重读后不生效。当前字段见下。
- **Profiler**（`src/debug/Profiler.h/.cpp`）—— 轻量 CPU 分析器。`PROFILE_SCOPE("name")` 计时一个块；`Profiler::frame()`（主循环每次调）在 RuntimeConfig 启用时每秒打印聚合的 top section。
- **HotReload**（`src/debug/HotReload.h`）—— 单例 header-only 通用文件热重载机制。`watch(path, callback)` 注册文件+变更回调，`poll()` 每帧主线程调用（0.25s 节流），文件修改时间变化时触发回调。用于 `runtime_config.json` 和 `held_display.json` 的改后即刻生效。

### 物品与掉落物系统（`src/item/`）

**数据 / 行为分离**（类 UE5 DataAsset）：

- **`ItemDefinition`**（`src/item/ItemDefinition.h`）—— 物品静态数据资产：id / 显示名 / 图标 / 类别 / 最大堆叠 / 耐久 / 模型类型 / 对应方块类型 / 行为标识。`ItemModelType` 枚举 `EXTRUDED_2D`（挤出 2D 图标）/ `BLOCK_CUBE` / `CUSTOM_MODEL`（外部 OBJ）。运行时字段 `iconTexture`（平面图标）与 `guiIconTexture`（方块等距立方体图标，非方块 = 无效），均为 API 中立的 `TextureHandle`。`isBlockItem()` = `category==BLOCK && blockType!=AIR`。
- **`ItemStack`**（`src/item/ItemStack.h`）—— 背包每格 / 掉落物运行时内容：`def` 指针 + count + durability。`empty()` / `sameItem()` / `maxStack()`。
- **`Item`**（`src/item/Item.h`）—— 无状态行为对象，`ItemFactory` 按 `behavior` 字段绑定；对 `ItemStack` 操作（放置减 count、使用减耐久）。
- **`ItemRegistry`**（`src/item/ItemRegistry.h/.cpp`）—— 单例，纯 JSON 加载 `assets/item_registry.json`（jsoncpp 0.5.0 老 API + 注释剥离），不涉及 GL。图标纹理由 `render/vk/objects/VkTextureMgr.cpp` 的 `loadItemIcons` 按 `debug_mode`/`load_in_debug` 过滤加载并回填 `TextureHandle iconTexture`；图标注册名带 `itemicon_` 前缀避免与方块纹理撞名。`forEachMutable` 供渲染层回填 `guiIconTexture`。加图标后跑 `python tools/gen_item_registry.py`（合并式，保留手工编辑）。

**方块物品立方体渲染**（`src/render/vk/objects/VkForwardRenderer.*`）：为 `category==block` 的物品建居中单位立方体，**逐面纹理层走 `BlockFaceType::getTextureLayer`（与地形同源）**，`block_item.vert/frag` 采样方块纹理数组（`sampler2DArray`）。三处使用：

1. **背包 / 快捷栏图标**：`VkForwardRenderer::generateBlockIcons()` 在 `initialize()` 末尾用离屏 dynamic rendering（RGBA8 + D32）**等距渲染**后读回像素，`VkTextureMgr::registerTexture2DFromRGBA` 注册并回填 `guiIconTexture`，UISlot 用 `iconTexOverride` 优先取用。**注意**：裁剪空间 Y 与行序约定 —— 正交投影用 `orthoRH_ZO(l,r,+h,-h,near,far)`（bottom/top 对调）保证图标正立。
2. **掉落物**（世界空间）；3. **手持**（相机空间）。
- `VkForwardRenderer::blockItemHasValidTextures` 兜底：`BlockFaceType` 里没注册纹理层的方块（如缺 sand 层）退回挤出 2D 图标，避免整块显示成错误纹理。
- 自定义 OBJ 物品（`model_type:custom_model` + `model_path`，如 spyglass）：`VkForwardRenderer::ensureObjModelGpu` 按路径懒加载缓存 `Model`（Assimp）并用 `mode.vert/frag` 渲染。

**掉落物**（`src/item/DroppedItem.h`、`DroppedItemManager.h/.cpp`）—— 单机本地实体（**不联网同步**）：重力 + AABB 落地 + 旋转/浮动动画 + 靠近玩家自动拾取。**堆叠**：同类掉落物先相互吸引（`ATTRACT_RANGE`）聚拢，再 `mergeNearby` 合并（上限 = `maxStack`）；渲染按 count 分 1~5 视觉层，立方体在 x/z 抖动叠高、挤出卡片沿本地 z 铺开，形成厚度感。破坏方块掉落 / F 键丢弃 / 拖拽丢弃都生成掉落物。

**背包「光标携带」拖拽**（`Player::m_cursorStack` + `World::updateInventory`）：鼠标本身作为一个物品格。长按某格 >0.18s → 该格整栈**脱离**到 `m_cursorStack`（**不占背包格**，源格清空 → 背包腾一格可继续吸附掉落物，故背包开时不再冻结掉落物 update）；光标图标（`UIInventory::m_cursorSlot`，含数量角标）随鼠标移动；释放落到目标格（放下 / 合并 / 交换）或**拖出面板外**（`panelContains` 判定）则丢弃到世界；关背包时 `returnCursorToInventory` 收尾（尽量塞回，塞不下丢出）。`Player` API：`pickUpToCursor` / `placeCursorToSlot` / `dropCursorStack` / `returnCursorToInventory`。

**手持物品（第一人称）**：持物时**隐藏手臂**（否则重叠），物品复用手臂挥手动画——CPU 侧 `PlayerModel::advanceHandSwing` 抽出挥手状态机返回 `HandSwing{pitch,roll,lift}`，`VkForwardRenderer::prepareFrame` 每帧推进一次，`recordFirstPersonPass` 绘制手臂/手持物并叠加挥手变换。破坏方块 = 长按左键 → 持续挥。

### 运行时配置（`assets/runtime_config.json`）

| JSON 字段 | 默认值 | 含义 |
|---|---|---|
| `render_radius` | 16 | 渲染半径（chunk），加载 (2r+1)² 个 chunk |
| `vertical_cull_ratio` | 0.5 | 下方 section 剔除比例：maxDownSections = render_radius × 此值 |
| `worker_threads` | 2 | worker 线程数，0=自动（hardware_concurrency） |
| `max_inflight_requests` | 32 | 同时在途的最大 build 任务数 |
| `max_uploads_per_frame` | 16 | 每帧最多上传多少脏 section 到 GPU arena |
| `auto_save_interval_sec` | 60 | 自动保存间隔（秒），0=禁用定时（卸载仍存盘） |
| `print_profile_every_second` | false | 每秒打印 profiler 汇总 |
| `profile_detailed` | false | 开启 cullPass/可见性的细粒度计时+计数（`rdc.cull.*` / `vis.*`）；关闭时这些热路径插桩完全绕过（零开销） |
| `verbose_texture_loading` | false | 输出纹理加载详情 |
| `verbose_shader_loading` | false | 输出着色器编译详情 |
| `view_bob_enabled` | true | 走路镜头抖动总开关（仅本地第一人称，第三人称不加，同原版 MC；只改相机不改玩家位置，网络对端看不到） |
| `view_bob_scale` | 1.0 | 镜头抖动幅度总比例（调试旋钮），0=关 |
| `view_bob_run_scale` | 1.6 | 奔跑时镜头抖动的额外幅度倍率 |
| `disable_ime` | true | 启动时禁用输入法(IME)：解除窗口与 IME 关联，避免进游戏后输入法切拼音吞掉 WASD、要先按 Shift 才能移动 |
| `light_budget` | 1.25 | 总光照预算（整体亮度旋钮），调大画面更亮 |
| `ambient_day` | 0.55 | 白天环境光占比（背阳面底光），调大阴影里更亮 |
| `ambient_night` | 0.40 | 夜晚环境光占比，调大夜里更亮 |
| `sun_strength` | 0.70 | 阳光直射功率，调大受光面更亮、明暗对比更强 |
| `time_scale` | 0.4 | 昼夜速度：1 现实秒 = 多少游戏小时（o/p 键运行时可调） |
| `net_send_rate` | 60 | 网络位置同步频率（Hz） |
| `net_interp_delay` | 0.10 | 远程玩家渲染落后最新快照的时间（秒） |

### 关键常量

- **区块几何**（`src/chunk/ChunkDimensions.h`）：`CHUNK_WIDTH=16`、`CHUNK_HEIGHT=256`、`CHUNK_DEPTH=16`、`CHUNK_VOLUME=65536`、`SECTION_HEIGHT=16`、`SECTION_COUNT=16`。**此头刻意独立于 `core.h`** 以最小化区块维度变动时的重编范围 —— 只有显式 include 它的文件受影响。
- **ChunkManager 半径余量**（`src/chunk/ChunkManager.h`）：`EVICT_MARGIN_CHUNKS=2`（超此释放 GPU slot，CPU 数据留）、`BLOCK_PRELOAD_MARGIN=1`（build 请求外扩一圈，让边缘 chunk 凑齐 4 邻居方块数据投 Task 2）、`UNLOAD_MARGIN_CHUNKS=6`（超此整体卸载 chunk）。
- **每帧消化预算**（`src/chunk/ChunkManager.h`）：`MAX_BLOCK_INTEGRATE_PER_FRAME=8`、`MAX_MESH_INTEGRATE_PER_FRAME=4`、`MAX_LIGHT_INTEGRATE_PER_FRAME=2`，把多 worker 同时完成的尖峰摊到多帧。`INFLIGHT_TIMEOUT_SEC=5.0`（在途超时重请求）。
- **光照**（`src/chunk/light/LightSource.h`）：`kMaxLightRadius=16.0f`（已知光源最大传播半径，增量更新安全界）。光源属性：萤石（暖黄，半径 15）、火把（暖橙，半径 14）。`SectionLightCache::BYTES=16384`（每 section 光照数据 16KB）。
- **World**（`src/core.h` 的 `WorldConstants`）：`WORLD_SEED=114514`、`RENDER_RADIUS=8`（默认，运行时由 RuntimeConfig 覆盖）。注：`RenderConstants::MAX_INSTANCES` 已弃用。
- **屏幕 / 阴影贴图**（`src/Data.h`）：`SCR_WIDTH×SCR_HEIGHT = 1200×900`，`SHADOW_WIDTH×SHADOW_HEIGHT = 4096×4096`，`MAX_SHADOW_DISTANCE=180.0`。
- **网络**（`src/net/NetCommon.h`）：`MAX_MSG_PAYLOAD=32768`、`DEFAULT_MAX_CLIENTS=32`、`DEFAULT_PORT=60011`（与 CliManager 命令行/菜单默认端口一致）。

### 着色器

GLSL 源全部在 `shader/vk/`（`#version 460`，显式 set/binding/location），构建期由 `tools/compile_shaders.py` 编译到 `shader/spv/`（对应相对路径 + `.spv`；`--release` 加 `-O`）。延迟管线文件：`deferred_lighting.*`、`chunk/g_buffer.*`、`chunk/frustum_cull.comp`、`passes/hbao.*`、`passes/ao_accumulate.frag`、`passes/hbao_blur.*`、`passes/shadow_mapping_depth.*`、`passes/shadow_visibility.frag`、`passes/shadow_accumulate.frag`、`passes/vsm_mark.comp`、`passes/vsm_depth.*`、`passes/vsm_visibility.frag`、`passes/taa_resolve.*`、`passes/swapchain_copy.frag`；正向/UI：`objects/mode.*`、`objects/model_depth.*`、`objects/block_item.*`、`objects/item.*`、`objects/outline.*`、`objects/test_light.*`、`objects/particle.*`、`ui/ui.*`。

- `chunk/g_buffer.vert` 与 `passes/shadow_mapping_depth.vert` 解包逐实例 `packed` 属性（x/y/z/face）并从 binding=0 的 SSBO 读 `sectionBases[gl_DrawID].xyz` 还原世界空间方块中心（`shaderDrawParameters`）。
- `chunk/g_buffer.frag` 丢弃 `BLOCK_ERRER` 占位面 —— section 复用/释放的面 slot 留在原地，由 `m_freeSlots` 回收。
- `deferred_lighting.frag` —— 深度重建、昼夜能量、块光照 SSBO（set3：光照数据 + section 查找表）、点光数组、自发光；`sampleLightCache(worldPos)` 按法线偏移 0.01 采样面外侧空气格光照。
- 坐标/投影约定：相机投影统一 `perspectiveVulkan`（`perspectiveRH_ZO` + Y 翻转 → CCW + BACK）；光空间矩阵用 `glm::lookAt`/`orthoRH_ZO`（CW + BACK，z 直接比较 [0,1]）；全屏 pass 深度直接取 [0,1]。

### 线程模型

- **主线程**：所有 Vulkan 调用与命令录制、`setBlockAndUpdate` / raycast / 碰撞 / arena/光照上传、`m_loadedChunks` / `m_blockReady` 容器变更、管线调度、网络 poll/dispatch、玩家更新。
- **Worker 线程**（ChunkWorkerPool）：
  - `JOB_BUILD`（Task 1）：`ChunkSaveManager::loadChunk`（线程安全）或 `TerrainGenerator::fillChunkBuffer`，切片产出 16 个 `BlockBox`。worker 看不到任何 `Chunk` 对象。
  - `JOB_MESH`（Task 2）：共享 self 的 16 个 box（无锁，self 还没 LOADED 玩家碰不到），对邻居 box **持读锁拷边界一层**构建含边界的完整 mesh，产 `ChunkBuildResult`。
  - `JOB_LIGHT`（Task 3）：收集 9 个 chunk 的 BlockBox（shared_ptr 零拷贝，含自身+8 Moore 邻居），扫描所有光源、per-source 独立 BFS（最多 31³ 格 visited，可跨邻居传播但仅写中心 chunk 结果）、max-clamp 多源混合写入 RGBA8 + 曼哈顿距离。走独立队列 `m_lightJobs` + `m_lightJobRunning` 原子互斥（同一时刻仅一个 worker 做 Task 3，避免多个 worker 同时竞争同一组光照缓存写入）。
- **方块数据并发**（见「区块数据唯一来源」）：玩家改方块持 section 写锁，worker 读邻居边界持读锁；二者互斥但临界区极短（写=改一格，读=拷一层 256 格），读读共享。主线程内部读不加锁。
- **无锁不变量**（设计快的根本）：
  - worker 永不触碰 `m_loadedChunks` 的 mesh；玩家交互与渲染只碰 `m_loadedChunks`。读写容器分离。worker 唯一会读到 LOADED chunk 数据的路径是「读邻居 box 边界」，已由 section 读写锁保护。
  - 重活（mesh 数据分配、Section 移动构造、`ChunkBuildResult` 构造）都在锁外；锁只保护 O(1)~O(一层) 的方块数据访问。
- **存档 I/O 线程安全**：`ChunkSaveManager` 用 `m_ioMutex` 串行化 `loadChunk`/`saveChunk`/region 缓存访问，因为 worker 线程会在 Task 1 里读盘。

### 帧序与同步不变量

`World::run` 每帧在 `renderSystem.render(...)` 之前调 `m_chunkManager->update(camera)` / `updateLighting()`（均纯 CPU），并在此之前构建 DebugUI（ImGui）帧；`VkRenderSystem::render` 流程：等待当前帧槽 fence → `VkChunkRenderer::sync` 完成上传/剔除参数/draw list → 各 pass `beginFrame`/`prepareFrame` → 录制 `recordFrame`（G-Buffer → AO → 阴影 → 光照+快照 → 正向+深度快照 → TAA/拷贝到交换链 → 第一人称 → UI/ImGui → 拷贝 lastFrame → PRESENT）→ `vkQueueSubmit2`。**不要在任何绘制 pass 之间调 `VkChunkRenderer::sync` / `ChunkManager::update`。**

### Vulkan 同步 / 布局约定

- 全部使用 **synchronization2**（`cmdImageBarrier` / `cmdBufferBarrier` / `cmdMemoryBarrier` / `vkQueueSubmit2`），禁止 legacy 屏障与 `VkRenderPass`（全 dynamic rendering）。
- 每次 layout 转换写明 src/dst stage 与 access；颜色/深度附件写完转到下游需要的布局（采样前 SHADER_READ，测试快照留在 TRANSFER_SRC 并在下一帧写回前正确转换）。
- 写深度的 dynamic rendering 显式设置 `loadOp/storeOp` 与深度附件 layout；全屏/UI/ImGui 等无深度 pass 不声明深度附件。
- 双帧槽（`kFrameOverlap=2`）各持独立命令缓冲/fence/信号量/附件/UBO/SSBO/描述符；跨帧历史（AO/阴影/TAA）提交间通过信号量同步；CPU 更新共享缓冲（光照/arena/ImGui 纹理）前按需等待另一帧槽 fence。
- Debug 构建开启 Validation Layer；错误经 `ValidationCollector` 收集到 `stats.validation_errors`，harness 自动断言 `no_validation_errors`（非空即门禁失败）。热路径禁止 `vkDeviceWaitIdle`（仅 resize/关闭/重建时允许）。

### 第三方库（`third_party/`）

详见 `third_party/README.md`（版本/来源/许可证/外部 `D:\library` 依赖清单）。

- `third_party/enet/enet.h` —— ENet（UDP 网络库，header-only，`iMc.cpp` 里 `#define ENET_IMPLEMENTATION`）
- `third_party/lz4/` —— LZ4 压缩（网络 + 存档的方块数据压缩）
- `third_party/entt/` —— EnTT ECS 库（header-only，粒子系统用，当前未启用）
- `third_party/imgui/` —— Dear ImGui 即时模式 GUI 库（调试面板用，含 GLFW + Vulkan 后端，`imconfig.h` 启用 `IMGUI_IMPL_VULKAN_USE_VOLK`）
- `third_party/stb/` —— stb_image 纹理加载（`stb_image.h` + `stb_image_impl.cpp`）
- `third_party/jsoncpp/` —— jsoncpp 0.5.0 源码（头文件保持外置在 `D:\library\libjson\include`）
- `third_party/renderdoc/renderdoc_app.h` —— RenderDoc in-app API header（`RenderDocCapture` 用）
- Vulkan 相关库（volk / VMA / VkBootstrap / SPIRV-Reflect）位于 `third_party/vulkan/`

## 自动化测试与调试工具（`tools/harness/`）

项目内置了一套可无人值守运行的测试/调试工具，普通问答和维护也应优先用它拿一手证据，
不要只靠“看代码猜”。完整说明见 `tools/harness/README.md`、`tools/harness/AGENT.md`、
`tools/harness/cases/README.md`；新需求开跑前先看 `tools/harness/GATE_DESIGN.md`。

### 常用命令

```powershell
# 编译（增量；怀疑 MSVC 陈旧 .obj 时加 --rebuild）
python tools/harness/imc_harness.py build --config Debug

# 跑场景门禁：启动游戏 → 等区块/光照 → 固定相机 → 截图/时序/差分/统计 → verdict.json
python tools/harness/imc_harness.py run --scenario vsm_regression --config Debug
python tools/harness/imc_harness.py run --scenario vsm_stripe_regression --config Debug
python tools/harness/imc_harness.py run --scenario shadow_closeup --config Debug

# 回放用户手动保存的现场（固定世界种子/相机/时间/阴影模式）
python tools/harness/imc_harness.py run --case case_wall_stripe
python tools/harness/imc_harness.py run --case ground_grazing

# 交互式会话：启动后可发 camera/config/wait/screenshot/vsm.dump/stats 等 JSON 命令
python tools/harness/imc_harness.py session start --out tools/harness/runs/manual
python tools/harness/imc_harness.py session cmd --run tools/harness/runs/manual --json-file cmd.json
python tools/harness/imc_harness.py session shot --run tools/harness/runs/manual --name look1 --pass final --pass shadowvis
python tools/harness/imc_harness.py session stop --run tools/harness/runs/manual

# RenderDoc：抓帧 + 探针；.rdc 可用根目录 .mcp.json 的 renderdoc MCP 深入查
python tools/harness/imc_harness.py run --scenario renderdoc_vsm --renderdoc --rdoc-probe
python tools/harness/imc_harness.py rdoc --capture tools/harness/runs/<id>/captures/imc_frameNNN.rdc
```

### 产物与判读

`run`/`session` 默认写在 `tools/harness/runs/<id>/`：

- `report.md` / `verdict.json`：一页汇总和机器可读 PASS/FAIL；**先读这里**。
- `shots/*_final.png` / `*_shadowvis.png` / `*_lighting.png` / `*_depth.png`：最终画面与中间 pass。
- `analysis/*_variance.png` / `*_diff.png`：时序闪烁热力图、A/B 差分热力图。
- `vsm/*.json`：VSM 页表、vToPhys、valid/lastFrame、页统计。
- `metrics.jsonl`：逐次采样的 FPS、区块数、VSM 统计、Profiler counter。
- `engine.log`：游戏 stdout/stderr 与崩溃信息。

自动化 `run` 默认传 `--lock-input`：释放系统光标并忽略物理鼠标/键盘，
避免测试时误触改变相机/方块；`session start` 默认不锁，手动录 case 时可正常操作。

判读要点：`vsm.overflow_pages > 0` 看页池；相机静止时页表仍变看页缓存/矩阵抖动；
`shadowvis` 均值远低于 CSM 看深度比较/选层/页表；时序热力图局部高亮看 TAA/阴影累积；
差分呈规则条带/网格看页/级联/层边界。**只读 PNG 颜色不够**，要结合 `stats`/`vsm.dump`/
RenderDoc `Eval` 的页表/SSBO 数据。

### 无人值守循环

```powershell
python tools/harness/agent_loop.py --task-file tools/harness/tasks/vsm_near_shadow.md --scenario vsm_stripe_regression --config Debug --max-hours 8 --max-iterations 30 --max-budget-usd 120 --per-iter-budget 10 --permission-mode bypassPermissions
```

- 任务文件在 `tools/harness/tasks/`；门禁场景/用户 case 是受保护输入，不要改。
- `agent_loop` 每轮开全新 `claude -p` 会话，靠 `state.json` + `agent_report.json` +
  工作区快照（`iter_NN/changes.json`）交接；不会因上下文耗尽中断。
- `--max-turns` 默认 0 = 不限；外层用 `--per-iter-budget` / `--max-hours` /
  `--max-budget-usd` 兜底。想硬顶可显式传 `--max-turns 500`。
  VSM 任务不要再用 30/80 这种会切断正常诊断的硬顶。
- 门禁场景必须能真正表达 bug；当前 VSM 相关门禁：
  - `vsm_regression`：大面积误遮挡回归（当前 PASS，不要弄坏）；
  - `vsm_stripe_regression`：近景条纹 + 静态性能 A（含 `shadowvis` 分块 FFT
    条纹比值；当前 FAIL，见任务文件基线）；
  - `perf_static` / `perf_slow_sun`：静态/慢速太阳性能目标 A/B；
  - `shadow_sun_angles` / `vsm_sun_angles`：45/60/75° 太阳角诊断。
- 循环结束看 `tools/harness/agent_runs/<run_id>/FINAL_REPORT.md`、`final.diff`、`sessions.json`；
  不会自动 commit/push，必须人工 review diff。

## MSVC 增量编译陈旧产物问题

**现象**：改了 `.cpp` 源码，重新编译运行后行为像没改 —— 新的 `printf` 不输出、逻辑修改不生效。但源码在 IDE 里明明是最新的。

**根因**：MSVC/Visual Studio 的增量链接（`/INCREMENTAL`）和最小重建（`/Gm`）在某些情况下会跳过实际重编译，继续使用过时的 `.obj` 文件：

1. **时间戳粒度** —— NTFS 时间戳精度 100ns，但 VS 可能用低精度比较。快速连续保存文件时，时间戳可能被视为"未变化"。
2. **仅函数体修改** —— 头文件（声明）没变时，IDE 的"最小依赖扫描"可能认为该 `.cpp` 不需要重编译（尤其当 `.obj` 已存在于中间目录时）。
3. **Clean 不完全** —— VS 的 Build → Clean Solution 只清理当前配置（Debug 或 Release），不清理另一个配置的中间文件。切换到另一配置增量编译时可能混入旧 `.obj`。
4. **预编译头缓存** —— `stdafx.h` / `pch.h` 的预编译结果缓存时间戳偏差会导致整个 TU 被跳过。

**你以为是逻辑 bug 排查半天，其实新代码根本没进 exe。**

### 避免措施（强制重编译）

| 方法 | 命令/操作 | 效果 |
|------|----------|------|
| **物理删除中间目录** | 删掉 `x64/Debug/` 和 `x64/Release/`（含所有 `.obj`）后 Rebuild | 最彻底 |
| **改头文件** | 在对应 `.h` 中加一行空注释 `// force rebuild` 再保存 | `.h` 变了 → 所有 include 它的 `.cpp` 全部重编译 |
| **改函数签名** | 加一个无用默认参数再删掉 | 签名变了 → 链接器拒绝旧 `.obj` → 强制重编译 |
| **Rebuild Solution** | VS: Build → Rebuild Solution（非 Build Solution） | 跳过增量检测，全部重编 |
| **关闭增量链接** | 项目属性 → Linker → General → Enable Incremental Linking → No | Debug 编译变慢，但杜绝链接级陈旧 |

**推荐实践**：
- 每次改完代码、准备测试之前：**先 Rebuild，不要用普通的 Build**。
- 如果 Rebuild 后仍有问题：手动删除 `x64/Debug/` 和 `x64/Release/` 目录再 Rebuild。
- 排查"改了代码但没生效"时，第一步就加一个必输出的 `printf`，确认新代码是否进了 exe。


