#pragma once
#include "render/ShadowConfig.h"
#include <string>

// 运行时可调参数。第一次访问时延迟从 assets/runtime_config.json 加载；
// 文件缺失或字段缺失时回退到代码默认值。
//
class RuntimeConfig {
public:
    static const RuntimeConfig& get();

    // 调试面板 / 自动化测试需要就地修改配置。
    // 普通消费方仍应用 get()（const），避免无意改动配置。
    static RuntimeConfig& getMutable();

    // Vulkan Validation Layer 开关。
    // 默认 Debug 构建开启、Release 关闭；可在 runtime_config.json 用
    // "vulkan_validation" 覆盖（Layer 不可用时自动降级关闭）。
#if defined(_DEBUG)
    bool vulkanValidation = true;
#else
    bool vulkanValidation = false;
#endif
    // 窗口/渲染分辨率（仅启动创建窗口时读取一次，热重载不改变已建窗口）：
    //   useSystemResolution = true  → 使用当前主显示器分辨率（无边框全屏尺寸窗口），
    //                                  忽略 windowWidth/windowHeight；
    //   useSystemResolution = false → 使用下面配置的 windowWidth × windowHeight。
    // 窗口客户区、交换链/渲染分辨率、所有全屏 pass 图像尺寸统一为同一尺寸。
    bool useSystemResolution = true;
    int  windowWidth = 1200;
    int  windowHeight = 900;

    // Vulkan 垂直同步（present mode：true=FIFO，false=优先 IMMEDIATE，次选 MAILBOX/FIFO）。
    // 默认关闭：帧率不锁刷新率，帧间同步由渲染层手动管理（per-slot fence + semaphore）。
    bool vulkanVsync = false;

    int renderRadius = 8;                // 渲染半径（chunk），视野内加载 (2r+1)^2 个 chunk
    int maxInflightRequests = 32;        // 同时投递的最大 build 任务数，超过则暂停请求新 chunk
    int maxUploadsPerFrame = 16;          // 每帧最多上传多少个脏 section 到 GPU
    int workerThreads = 0;               // 0 = 由 hardware_concurrency 自动决定

    // 下方 section 剔除：maxDownSections = renderRadius × verticalCullRatio
    // 例：8×0.5=4 → 相机所在 section 向下 4 个以外的不渲染。0 或负值 = 不限制
    float verticalCullRatio = 0.5f;

    bool printProfileEverySecond = false; // 每秒输出 profiler 汇总
    // 细粒度计时/计数开关：关闭时（默认）完全绕过热路径里的细分插桩
    // （cullPass 每 chunk 的 rdc.cull.* 计时、getVisibleSectionMask 每 section 的 vis.* 计数），
    // 连 steady_clock::now() 都不调，零开销。需要排查 cullPass 内部分布时再开。
    bool profileDetailed = false;
    bool verboseTextureLoading = false;   // 输出纹理加载详情日志
    bool verboseShaderLoading = false;    // 输出着色器编译详情日志

    // 强制重新编译着色器：true 则忽略并删除磁盘缓存(cache/shaders/*.bin)，从源码重编后重写缓存。
    // 缓存键已包含「路径 + 文件内容 + 预定义宏」，正常情况下改源码会自动失效，无需置 true。
    // 注意：命令行 --rebuild-shaders / --no-rebuild-shaders 优先级高于此字段。
    bool forceRecompileShaders = false;

    // 关闭 TAA / AO 时域累积 / 阴影时域累积（测试确定性用）。
    // 关闭后：不做亚像素抖动、AO 直接走单帧 blur、阴影直接读单帧可见度，
    // 同一相机位姿下多次截图完全一致，便于自动差分与时序分析。
    bool disableTemporalEffects = false;

    // 注：方块几何渲染路径（实例化 / 烘焙）由编译期宏 IMC_BAKED_SECTION_MESH 选择
    // （VS 项目属性 → C/C++ → 预处理器定义），不在这里配置。

    // 调试模式：为 true 时物品注册表只加载标记了 load_in_debug 的物品图标，
    // 避免每次启动都加载 assets/minecraft/textures/item 下的全量图标（600+ 张）。
    // 正式发布时置 false 加载全量资源。
    bool debugMode = true;

    // 各向异性过滤等级（方块纹理数组）。去远处地形闪烁的核心手段。
    // <=0 或缺省 = 取硬件支持的最大值（通常 16）；填具体值则取 min(该值, 硬件最大)。
    float anisotropy = 0.0f;

    // 存档：自动保存间隔（秒）。设为 0 禁用定时自动保存（区块卸载时仍会保存）
    int autoSaveIntervalSec = 60;

    // ---- 阴影（阶段 2：PCSS/PCF + 蓝噪声 + TAA 降噪）----
    // 单帧故意少样本（噪声大但便宜），靠 TAA 跨帧累积变干净。调参不必重编。
    int   shadowBlockerSamples = 8;     // blocker search 抽样数（估遮挡物平均深度）
    int   shadowFilterSamples  = 8;     // PCF filter 抽样数（半影内可见度平均）
    float shadowLightSize      = 0.008f;// 光源"大小"（阴影贴图 UV），决定半影强度

    // ---- CSM 级联阴影（阶段 3）----
    // 把单张 shadow map 换成按视距分级的多张，根治远处阴影边缘随视角晃的"波浪"。
    // 级联数 / 分辨率改后需重建 CSM target（重启最稳）；lambda / 距离每帧重算即生效。
    int   csmCascadeCount = 4;          // 级联数（1~CASCADE_COUNT 编译期上限），超上限被截断
    float csmSplitLambda  = 0.7f;       // 切分混合：1=纯对数(近处极密)，0=纯均匀
    int   csmShadowSize   = 2048;       // 每级联分辨率（重建 target 才生效）
    float shadowMaxDistance = 180.0f;   // 阴影总覆盖距离（最远级联远边界，米）

    // ---- AO（阶段 2：HBAO + 蓝噪声 + 时域累积）----
    // 单帧少方向/少步数（噪声大但便宜），靠时域累积降噪。AO 纯几何恒定，收敛快。
    int   aoDirections = 4;             // HBAO 采样方向数
    int   aoSteps      = 4;             // 每方向步进次数
    float aoRadius     = 0.8f;          // 采样半径（世界尺度，米）
    float aoIntensity  = 1.5f;          // 遮蔽强度（指数，越大越黑）
    float aoBias       = 0.1f;          // 切线角 bias（弧度），抑制自遮挡暗带
    // AO 随昼夜淡出：白天 AO 全效(=1)，夜晚淡到此弱底值。解决"夜晚没光却有强阴影"的违和。
    // effectiveAO = mix(1.0, ao, aoStrength)，aoStrength = mix(aoNightStrength, 1.0, sunIntensity)
    float aoNightStrength = 0.25f;      // 夜晚 AO 强度底值（0=夜晚完全无 AO，1=不淡出）

    // ---- 直接光照能量分配（参考原版 MC：环境光 + 阳光两份，按昼夜分配）----
    // 模型：result = budget * (ambientWeight*albedo*ao + sunWeight*NdotL*visibility*albedo)
    //   ambientWeight = mix(ambientNight, ambientDay, sunIntensity)  —— 始终保留的底光，
    //     夜晚/清晨较大（保证未受阳光直射处也够亮），正午较小（让阳光主导）
    //   sunWeight     = sunStrength * sunIntensity                   —— 阳光份额，夜晚=0，
    //     地平线附近由 sunIntensity 平滑过渡（清晨/傍晚不突变）
    // 整体亮度调 lightBudget；嫌阴影处太黑调大 ambientDay/ambientNight；嫌阳光太弱调 sunStrength。
    // 近似能量守恒：ambientDay + sunStrength ≈ 1 时，正午完全受光面约等于 lightBudget。
    float lightBudget   = 1.25f;        // 总光照预算（整体亮度旋钮，>1 提亮）
    float ambientDay    = 0.55f;        // 白天环境光占比（未受阳光处的底光，调大→阴影更亮）
    float ambientNight  = 0.40f;        // 夜晚环境光占比（夜间底光）
    float sunStrength    = 0.55f;       // 阳光份额（正午满日照时的直射功率）

    // 时间比例：1 现实秒 = 多少游戏小时。默认 0.2 → 一整天 24h 约 120 现实秒。
    // o/p 键运行时可调（可负=时间倒流），此处是初值。
    float timeScale = 0.02f;   // 1 现实秒 = 0.02 游戏小时（约 20 分钟一昼夜）
    // 启动时的世界时间（0–24）。9.0 = 上午 9 点，太阳名义高度角 45°；
    // 10.0 / 11.0 ≈ 60° / 75°，12.0 = 正午（接近垂直）。
    float startTimeHours = 9.0f;

    // ---- 走路镜头抖动（view bobbing）----
    // 仅本地第一人称生效（第三人称不加，同原版 MC）；只改相机、不改玩家实际位置，
    // 故网络对端看不到。奔跑时更强。调 viewBobScale 即可整体加减，0 = 关闭。
    bool  viewBobEnabled  = true;   // 总开关
    float viewBobScale    = 1.0f;   // 幅度总比例（调试旋钮，0=无抖动）
    float viewBobRunScale = 1.6f;   // 奔跑时的额外幅度倍率

    // 启动时禁用输入法(IME)：解除游戏窗口与 IME 上下文的关联，避免进入游戏后
    // 输入法切到拼音吞掉 WASD、需先按一次 Shift 才能移动。默认开启。
    bool disableIme = true;

    // 温存/落盘半径余量：chunk 离开渲染半径后，在 renderRadius + retainMarginChunks 内
    // 仍保留在内存（不渲染、不卸载、不落盘），形成"温存区"吸收边界抖动；
    // 超出此半径才真正落盘 + 卸载。调大 = 更省磁盘 IO/地形重生成，但占更多内存。
    int retainMarginChunks = 6;

    // ---- 联机：远程玩家平滑（信任客户端模型的接收端插值）----
    // 二者都每帧读取，故支持热重载即时调参。
    // netSendRate：本地玩家位置/朝向/运动的网络发送频率（Hz，与帧率解耦）。太高浪费带宽、
    //   让接收端插值缓冲跨度过短；太低则每步位移大、外推更频繁。25 是较稳的默认。
    float netSendRate = 25.0f;
    // netInterpDelay：远程玩家渲染落后最新快照的时间（秒），在真实快照间夹住做插值。
    //   调大更抗网络抖动/丢包但对端显示更"过去"；约 2~3 个发送间隔为宜。
    float netInterpDelay = 0.10f;

#if IMC_SHADOW_VSM
    // ---- VSM（M0：只做配置骨架；M1 起被 VirtualShadowMap 消费）----
    // 详细含义见设计文档 §3.1。页尺寸/池容量改动在 M1 起需点「Rebuild VSM」重建纹理。
    int   shadowMode     = 0;        // 0=CSM，1=VSM（M0 里 VSM 暂时 fallback 到 CSM）
    float vsmPageWorld   = 8.0f;     // M4：最内层（L0）一页的世界边长；外层每层翻倍
    int   vsmPageTexels  = 128;      // 页的纹素边长（须为 2 的幂）
    float vsmLevelExtent = 512.0f;   // M4：最外层覆盖的世界边长（层 i = 外层 / 2^(N-1-i)）
                                     // 512 + 3 层 + pageWorld 8 → P=16，三层共 768 页 < 池 1024
    int   vsmPoolPages   = 1024;     // 物理页数（必须为完全平方数）
    float vsmDepthBias   = 0.01f;    // 深度比较偏移（世界米）
    int   vsmDebugView   = 0;        // 0=关，1=页 id 伪彩，2=请求未分配高亮
    bool  vsmGpuMark     = true;     // M2：true=GPU 页标记；false=回退 M1 CPU 视锥选页
    bool  vsmPageCache   = true;     // M3：true=跨帧页缓存（命中不重画）；false=每帧全量重画
    int   vsmPageRetentionFrames = 60; // M3：页未被请求多少帧后回收（≥60）
    float vsmSunAngleStep = 0.5f;    // M3：太阳方向变化超过此角度（度）才重建 level / 清空缓存
    int   vsmPageDilation = 1;       // M2：GPU 标记后的页膨胀半径（0=不膨胀）
    int   vsmClipmapLevels = 3;      // M4：clipmap 层数（1..4）；1 = 单层（M3 行为）
    float vsmLightSizeWorld = 2.9f;  // PCSS：光源世界尺寸（米），决定 VSM 半影宽度
                                     // 与 CSM 的 shadow_light_size × 最远级联世界跨度的语义对齐
    bool  vsmVisibilityHalfRes = false; // PCSS 可见度半分辨率（Vulkan 迁移新增，默认关：
                                         // 半像素采样偏移+线性放大导致 VSM 阴影边缘糊/偏移，GL 未启用）
                                       // （PCSS 是 VSM 静态帧唯一的每帧 GPU 成本，半分辨率省 4× 填充率）
#endif

private:
    RuntimeConfig() = default;
    void loadFrom(const std::string& path);
    // 内部可变单例：get() 返回它的 const 引用；热重载回调用它就地重读 JSON。
    static RuntimeConfig& mutableInstance();
};
