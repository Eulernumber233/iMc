#pragma once
// ─────────────────────────────────────────────────────────────
// Vulkan 版 VSM 虚拟阴影（Step 6.2，对应 GL 的 src/render/VirtualShadowMap.*）。
// 方向光 clipmap：虚拟页 → 页表 → 共享物理页池；GPU 页标记 / 逐脏页深度渲染 /
// PCSS 可见度采样。CPU 页缓存逻辑（选层、滑窗、页缓存、动态 caster、静态早退）
// 与 GL 版逐项一致；GPU 资源全部为 Vulkan 实现：
//   - 物理页池：D32_SFLOAT 2D 纹理（poolRows*pageTexels 边长），按页 viewport+scissor
//     渲染并用 vkCmdClearAttachments 清页；采样器 LINEAR + CLAMP_TO_BORDER 白。
//   - 页表 / 页请求位图：每帧槽 SSBO（host 写页表；compute atomicOr 写请求位图）。
//   - GPU 页标记：vsm_mark.comp compute → 拷贝到本帧槽 host-visible 读回缓冲，
//     下次同一帧槽运行时消费（2 帧槽延迟，用保存的 basePage 平移重映射）。
//   - 页深度渲染：vsm_depth.vert/.frag，复用 VkChunkRenderer 的 arena/quad 缓冲与
//     逐页 indirect 子区间；lightSpace 走 push constant（mat4 + sectionBaseOffset）。
//   - 可见度：vsm_visibility.frag → 输出到 VkShadowPass 本帧槽单帧可见度图（R8），
//     下游时域累积 / 延迟光照绑定不变；支持半分辨率渲染 + vkCmdBlitImage 线性放大。
// ─────────────────────────────────────────────────────────────
#include "../util/VkResource.h"
#include "../util/VkUploadManager.h"
#include "../util/VkPipelineBuilder.h"
#include "../util/VkDescriptorAllocator.h"
#include "../VkShader.h"
#include "../chunk/VkChunkRenderer.h"
#include "../../ShadowConfig.h"
#include "../../../debug/TestHarnessConfig.h"

#include <glm/glm.hpp>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace render::vk {

class VkVirtualShadowMap {
public:
    static constexpr uint32_t kFrameOverlap = 2;
    static constexpr int kMaxLevels = IMC_VSM_MAX_LEVELS;

    struct Stats {
        uint32_t pagesRequested = 0;
        uint32_t pagesFrustum   = 0;
        uint32_t pagesReused    = 0;
        uint32_t pagesAllocated = 0;
        uint32_t pagesEvicted   = 0;
        uint32_t pagesRendered  = 0;
        uint32_t poolUsed       = 0;
        uint32_t overflowPages  = 0;   // 物理池缺少的空闲页数
        uint32_t drawCalls      = 0;   // drawcall 数量
        float    cacheHitRate   = 0.0f;
    };

    VkVirtualShadowMap() = default;
    ~VkVirtualShadowMap();

    VkVirtualShadowMap(const VkVirtualShadowMap&) = delete;
    VkVirtualShadowMap& operator=(const VkVirtualShadowMap&) = delete;

    bool initialize(VkUploadManager* uploadManager, VkExtent2D extent,
                    VkImageView blueNoiseView, VkSampler blueNoiseSampler,
                    std::string* err = nullptr);
    void shutdown();
    bool isInitialized() const { return m_initialized; }

    // 「Rebuild VSM」按钮 / 配置变更：下一次 prepareFrame 时重建页池与页表相关内容。
    void markDirty() { m_resourcesDirty = true; }

    // G-Buffer 目标创建/重建后更新本帧槽的深度/法线输入描述符。
    void updateGBufferInputs(uint32_t frameSlot, VkImageView depthView, VkImageView normalView);
    // 屏幕尺寸变化后重建半分辨率可见度目标（调用前须 vkDeviceWaitIdle）。
    bool resize(VkExtent2D extent, std::string* err = nullptr);

    // 每帧 CPU 准备（帧槽 fence 已等待、chunkRenderer.sync 之后、录制命令之前调用）。
    // 完成：资源/配置检查、矩阵更新、几何/动态 caster 失效、GPU 标记消费、
    // 选页/分桶/页缓存/脏页命令构建、写本帧槽 host-visible 缓冲与描述符。
    // view/geoProj/unjitteredProj 与 G-Buffer 写入所用投影一致；lightDir 为光线传播方向。
    void prepareFrame(uint32_t frameSlot, VkChunkRenderer& chunkRenderer,
                      const glm::vec3& camPos, const glm::mat4& view,
                      const glm::mat4& geoProj, const glm::mat4& unjitteredProj,
                      uint32_t frameIndex, const glm::vec3& lightDir, float sunIntensity);

    // 录制 GPU 页标记 compute + 请求位图拷贝到本帧槽读回缓冲（G-Buffer pass 之后调用；
    // 读取 G-Buffer 深度/法线，要求其已处于 SHADER_READ_ONLY_OPTIMAL）。
    void recordMarkPass(VkCommandBuffer cmd, uint32_t frameSlot);

    // 录制脏页深度渲染到物理页池（需要时调用；内部完成池布局转换与恢复）。
    // 要求已执行 recordMarkPass（或至少 G-Buffer pass 的 host 写屏障）。
    void recordPageDepth(VkCommandBuffer cmd, uint32_t frameSlot,
                         VkChunkRenderer& chunkRenderer);

    // 录制可见度 pass → outVisImage/outVisView（VkShadowPass 本帧槽单帧可见度图）。
    // 结束时该图处于 SHADER_READ_ONLY_OPTIMAL（供时域累积 / 光照采样）。
    void recordVisibility(VkCommandBuffer cmd, uint32_t frameSlot,
                          VkImage outVisImage, VkImageView outVisView,
                          VkExtent2D outExtent);

    // 动态 caster（玩家模型）：每帧传入世界 AABB；页渲染时对本帧覆盖的脏页调用回调
    using ExtraCasterDrawFn = std::function<void(VkCommandBuffer, const glm::mat4& pageVP)>;
    void setExtraShadowCasters(ExtraCasterDrawFn fn,
                               const std::vector<VkShadowGeometryChange>& bounds);

    const Stats& stats() const { return m_stats; }
    const Stats& levelStats(int level) const { return m_levels[level].stats; }
    int levelCount() const { return m_levelCount; }
    int pagesPerAxis() const { return m_pagesPerAxis; }

#if IMC_TEST_HARNESS
    // 导出 CPU 侧状态（与 GL VirtualShadowMap::dumpStateJson 相同 JSON 格式）
    bool dumpStateJson(const std::string& path) const;
#endif

private:
    struct PageRange {
        uint32_t offset = 0; // 绘制命令 m_pageCmds 起始序号
        uint32_t count = 0;  // 该组绘制命令数量
    };

    struct LevelState {
        float extent      = 1024.0f;
        float pageWorld   = 8.0f;
        float r           = 256.0f;
        float depthRange  = 1124.0f;
        float farDistance = 384.0f;
        float texelWorld  = 8.0f / 128.0f;

        glm::mat4 lightView{ 1.0f };
        glm::mat4 lightProj{ 1.0f };
        glm::mat4 levelVP{ 1.0f };
        glm::vec3 center{ 0.0f };
        bool      matrixReady = false;

        int basePageX = 0;
        int basePageY = 0;

        std::vector<int32_t>  vToPhys;
        std::vector<uint32_t> lastFrame;
        std::vector<uint8_t>  valid;
        std::vector<uint8_t>  dynamic;
        std::vector<uint32_t> requested;
        std::vector<uint32_t> dirty;
        std::vector<PageRange> ranges;
        std::vector<std::vector<uint32_t>> buckets;
        // 静态 caster 分桶缓存有效位：几何/光照变化才失效（动态 caster 帧只需复用现有桶）；
        // 避免移动时每帧对全部 caster 重新分桶。
        std::vector<uint8_t> bucketValid;
        bool tableDirty = true;

        Stats stats;
    };

    // 须与 shader/vk/passes/vsm_mark.comp 的 MarkUniforms（std140）一致
    struct MarkUniforms {
        glm::mat4 invViewProj;
        glm::mat4 vsmLevelVP[kMaxLevels];
        glm::vec4 camPos;
        glm::vec4 lightDir;
        glm::vec4 vsmLevelFar;
        glm::vec4 params;        // x = blendBand, y = pagesPerAxis, z = pixelStride, w = levelCount
        glm::ivec4 screenSize;   // xy = 屏幕尺寸
    };
    static_assert(sizeof(MarkUniforms) == 400,
                  "MarkUniforms 布局须与 std140 着色器结构体一致");

    // 须与 shader/vk/passes/vsm_visibility.frag 的 VsmVisUniforms（std140）一致
    struct VsmVisUniforms {
        glm::mat4 invProjection;
        glm::mat4 invView;
        glm::mat4 vsmLevelVP[kMaxLevels];
        glm::vec4 sunShineDirIntensity;   // xyz = 光线传播方向, w = 阳光强度
        glm::vec4 viewPosBlend;           // xyz = 相机位置, w = blendBand
        glm::vec4 levelParams[kMaxLevels]; // x=pageWorld, y=depthRange, z=texelWorld, w=farDistance
        glm::vec4 poolInvParams;          // xy = 1/池纹理边长
        glm::vec4 params;                 // x=P, y=pageTexels, z=levelCount, w=depthBias
        glm::vec4 pcssParams;             // x=lightSizeWorld, y=blockerSamples, z=filterSamples, w=debugView
        glm::ivec4 noiseParams;           // x=blueNoiseSize, y=frameIndex
    };
    static_assert(sizeof(VsmVisUniforms) == 544,
                  "VsmVisUniforms 布局须与 std140 着色器结构体一致");

    struct SlotData {
        GpuBuffer markUbo;
        GpuBuffer visUbo;
        GpuBuffer pageTableSSBO;   // host-visible：页表（配置重建时重建）
        GpuBuffer requestSSBO;     // device-local：compute atomicOr 写 + 拷贝到读回
        GpuBuffer markReadback;    // host-visible：异步读回（配置重建时重建）
        GpuBuffer indirect;        // host-visible：逐页绘制命令（按需增长）
        GpuBuffer sectionBases;    // host-visible：逐页 section 世界原点（按需增长）

        VkDescriptorSet markSet0 = VK_NULL_HANDLE;
        VkDescriptorSet markSet1 = VK_NULL_HANDLE;
        VkDescriptorSet visSet0 = VK_NULL_HANDLE;
        VkDescriptorSet visSet1 = VK_NULL_HANDLE;
        VkDescriptorSet depthSet = VK_NULL_HANDLE;

        VkImageView depthView = VK_NULL_HANDLE;
        VkImageView normalView = VK_NULL_HANDLE;
        GpuImage visHalf;          // 半分辨率可见度目标（屏幕尺寸相关）

        uint32_t uploadedTableVersion = 0;
        bool markPending = false;
        // 描述符缓存：仅在绑定的 buffer/view 句柄变化时重写（旧实现每帧 5 次 vkUpdateDescriptorSets）
        bool descCacheValid = false;
        VkBuffer dMarkUbo = VK_NULL_HANDLE, dVisUbo = VK_NULL_HANDLE;
        VkBuffer dPageTable = VK_NULL_HANDLE, dRequest = VK_NULL_HANDLE;
        VkBuffer dIndirect = VK_NULL_HANDLE, dBases = VK_NULL_HANDLE;
        VkBuffer dQuadTable = VK_NULL_HANDLE;
        VkDeviceSize dBasesSize = 0;
        VkImageView dDepth = VK_NULL_HANDLE, dNormal = VK_NULL_HANDLE, dPool = VK_NULL_HANDLE;
        int markBasePageX[kMaxLevels] = {};
        int markBasePageY[kMaxLevels] = {};
    };

    bool createShadersAndLayouts(std::string* err);
    bool createSamplers(std::string* err);
    bool createPipelines(std::string* err);
    void destroyPipelines();

    bool createSlotResources(std::string* err);
    void destroySlotResources();
    bool createScreenTargets(std::string* err);
    void destroyScreenTargets();

    bool ensureResources();
    void destroyConfigResources();

    void writeUbo(GpuBuffer& buffer, const void* data, size_t bytes);
    static bool ensureHostBuffer(GpuBuffer& buffer, VkDeviceSize needed,
                                 VkBufferUsageFlags usage, std::string* err);
    void writeMarkSet0(uint32_t slot);
    void writeMarkSet1(uint32_t slot);
    void writeVisSet0(uint32_t slot);
    void writeVisSet1(uint32_t slot);
    void writeDepthSet(uint32_t slot, const VkChunkRenderer& chunkRenderer);
    void finalizeSlot(uint32_t slot, const glm::mat4& view, const glm::mat4& geoProj,
                      const glm::vec4& viewPosBlend, const glm::vec4& sunDirIntensity,
                      uint32_t visFrame, VkChunkRenderer& chunkRenderer);

    // 矩阵 / 滑窗
    void rebuildLevelMatrix(LevelState& lv, const glm::vec3& center,
                            const glm::vec3& lightDir);
    void rebuildLevelMatrices(const glm::vec3& camPos, const glm::vec3& lightDir);
    void updateLevelMatrices(const glm::vec3& camPos, const glm::vec3& lightDir);
    void shiftLevel(LevelState& lv, int dxPages, int dyPages);

    // 选页
    bool computeFrustumPageRect(const LevelState& lv, const glm::mat4& view,
                                const glm::mat4& proj, float maxDistance,
                                int& px0, int& px1, int& py0, int& py1) const;
    void selectPagesFrustumAll(const glm::mat4& view, const glm::mat4& proj);
    void sortRequestedPagesByDistance(const glm::vec3& camPos);

    // 异步页标记消费
    bool consumeMark(uint32_t slot);
    void discardPendingMarks();

    // 页缓存
    void resetPageCache();
    void resetLevelCache(LevelState& lv);
    bool computeAABBPageRect(const LevelState& lv, const glm::vec3& lo, const glm::vec3& hi,
                             int& px0, int& px1, int& py0, int& py1) const;
    void invalidatePagesForAABB(const glm::vec3& lo, const glm::vec3& hi);
    void markDynamicPagesForAABB(const glm::vec3& lo, const glm::vec3& hi);
    void invalidateAllMappedPages();

    void updatePageCache();
    void rebuildPageTableCPU();
    void buildPageBuckets(const bool* levelNeedsWork);
    void buildDirtyPageCommands();
    void binSectionToPages(LevelState& lv, uint32_t casterIndex, const glm::vec3& worldOrigin);

    // 持久化资源
    VkUploadManager* m_uploadManager = nullptr;
    VkExtent2D m_extent{ 0, 0 };
    VkImageView m_blueNoiseView = VK_NULL_HANDLE;
    VkSampler m_blueNoiseSampler = VK_NULL_HANDLE;

    // 着色器 / 布局 / 管线
    ShaderModule m_markShader;
    ShaderModule m_depthVert;
    ShaderModule m_depthFrag;
    ShaderModule m_fsVert;
    ShaderModule m_visFrag;
    ReflectedLayout m_markLayout;
    ReflectedLayout m_depthLayout;
    ReflectedLayout m_visLayout;
    VkPipeline m_markPipeline = VK_NULL_HANDLE;
    VkPipeline m_depthPipeline = VK_NULL_HANDLE;
    VkPipeline m_visPipeline = VK_NULL_HANDLE;

    // 采样器
    VkSampler m_nearestSampler = VK_NULL_HANDLE; // G-Buffer 深度/法线
    VkSampler m_poolSampler = VK_NULL_HANDLE;    // 页池：LINEAR + CLAMP_TO_BORDER(白=1.0)

    // 描述符
    DescriptorAllocator m_allocator;
    SlotData m_slots[kFrameOverlap];

    // 物理页池（配置相关）
    GpuImage m_poolTex;

    // ── CPU 侧状态 ──
    int   m_pageTexels   = 128;
    int   m_poolRows     = 32;
    int   m_poolPagesEff = 1024;
    int   m_pagesPerAxis = 32;
    int   m_levelCount   = 3;
    float m_innerPageWorld = 8.0f;
    float m_outerExtent    = 1024.0f;
    float m_blendBand      = 8.0f;

    LevelState m_levels[kMaxLevels];
    bool m_matricesReady = false;
    glm::vec3 m_levelLightDir{ 0.0f, -1.0f, 0.0f };

    std::vector<uint32_t> m_pageTableCPU;
    std::vector<uint32_t> m_requestRaw;
    std::vector<uint8_t>  m_markMask;
    std::vector<uint32_t> m_freePhys;
    uint32_t m_frameCounter = 0;
    bool m_tableNeedsUpload = true;
    uint32_t m_tableVersion = 1;

    std::vector<ChunkDrawCommand> m_pageCmds;
    std::vector<glm::vec4> m_pageBases;

    std::vector<VkShadowCasterSection> m_casters;
    std::vector<VkShadowGeometryChange> m_dynamicCasterBounds;
    std::vector<VkShadowGeometryChange> m_prevDynBounds;
    ExtraCasterDrawFn m_extraCasterDraw;

    // 本帧准备结果（录制阶段消费）
    bool m_frameDispatchMark = false;
    bool m_frameHasDirtyPages = false;

    bool m_resourcesDirty = true;
    Stats m_stats;

    // 静态帧早退状态
    glm::vec3 m_lastCamPos{ 1e30f };
    glm::vec3 m_lastLightDir{ 0.0f };
    glm::mat4 m_lastView{ 1.0f };   // 上帧相机视图矩阵（静态早退需同时比较朝向）
    bool m_staticFrameValid = false;
    int  m_staticSkipFrames = 0;

    bool m_initialized = false;
};

} // namespace render::vk
