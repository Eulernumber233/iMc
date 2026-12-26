#pragma once
#include "../util/VkResource.h"
#include "../util/VkUploadManager.h"
#include "../util/VkPipelineBuilder.h"
#include "../util/VkDescriptorAllocator.h"
#include "../VkShader.h"

#include <glm/glm.hpp>
#include <cstdint>
#include <string>

// Vulkan 版 CSM 级联阴影管线（Step 6.1，对应 GL 的 sunShineShadowMap / shadowVisibilityPass /
// shadowAccumulatePass 的 CSM 部分）：
//   - 4 级联深度纹理数组（D32_SFLOAT 2D array，每级联 layer 动态渲染写入）；
//   - 单帧 PCSS 可见度（R8，蓝噪声 + 帧序号抖动）；
//   - 时域累积（motion vector 重投影 + 邻域 clamp，ping-pong 两张 R8 历史）；
//   - 结果接入延迟光照 set 1 binding 5（shadowVisibility）。
// 资源划分沿用 VkAoPass：每帧槽独立 UBO/描述符/单帧可见度图；跨帧历史 ping-pong + 共享
// 信号量串行化（VkRenderSystem 提交端已无条件等待上一帧完成）。
namespace render::vk {

class VkShadowPass {
public:
    static constexpr uint32_t kFrameOverlap = 2;
    static constexpr int kCascadeCount = 4;   // 与 CASCADE_COUNT（Data.h）一致
    static constexpr int kBlueNoiseSize = 64;

    VkShadowPass() = default;
    ~VkShadowPass();

    VkShadowPass(const VkShadowPass&) = delete;
    VkShadowPass& operator=(const VkShadowPass&) = delete;

    // blueNoiseView / blueNoiseSampler 来自 VkAoPass（共享程序生成的 64² 蓝噪声）。
    bool initialize(VkUploadManager* uploadManager, VkExtent2D extent,
                    VkImageView blueNoiseView, VkSampler blueNoiseSampler,
                    std::string* err = nullptr);
    void shutdown();
    bool isInitialized() const { return m_initialized; }

    // 屏幕尺寸变化后重建可见度/累积目标（调用前须 vkDeviceWaitIdle）。
    bool resize(VkExtent2D extent, std::string* err = nullptr);

    // 每帧（帧槽 fence 已等待）调用：计算/缓存级联矩阵（含夜晚冻结）、
    // 写本帧槽参数 UBO、更新描述符（光照输入视图随之确定）。
    // camView = 相机视图矩阵；camProj = Vulkan 投影（未抖动，级联矩阵用）；
    // geoProj = 写入 G-Buffer 深度的投影（TAA 开启时为抖动投影，可见度重建用）；
    // lightTravelDir = 光线传播方向；sunIntensity ∈ [0,1]。
    void beginFrame(uint32_t frameSlot, const glm::mat4& camView, const glm::mat4& camProj,
                    const glm::mat4& geoProj, const glm::mat4& unjitteredViewProj,
                    uint32_t frameIndex, const glm::vec3& lightTravelDir, float sunIntensity);

    // G-Buffer 目标创建/重建后更新深度/法线输入描述符。
    void updateGBufferInputs(uint32_t frameSlot, VkImageView depthView, VkImageView normalView);

    // ---- CSM 深度渲染（调用方在各全屏 pass 之后逐级联调用 ChunkRenderer 绘制）----
    bool csmDepthNeedsRender() const { return m_renderCsmDepth; }
    // 静态帧（相机/太阳/几何/caster 均未变）跳过 CSM 深度重绘，复用上一帧阴影贴图。
    void setStaticCsmDepthSkip(bool skip) { if (skip) m_renderCsmDepth = false; }
    int activeCascadeCount() const { return m_cascadeCount; }
    int csmSize() const { return m_csmSize; }
    const glm::mat4& cascadeMatrix(int cascade) const { return m_cascadeLightMatrix[cascade]; }
    const glm::mat4* cascadeMatrices() const { return m_cascadeLightMatrix; }
    const float* cascadeSplitViews() const { return m_cascadeSplitView; }
    const float* cascadeWorldExtents() const { return m_cascadeWorldExtent; }
    VkImageView csmDepthView() const { return m_csmDepth.view(); }
    VkSampler shadowMapSampler() const { return m_shadowMapSampler; }

    void recordCsmDepthBegin(VkCommandBuffer cmd);
    void recordCascadeDepthBegin(VkCommandBuffer cmd, int cascade);
    void recordCascadeDepthEnd(VkCommandBuffer cmd);
    void recordCsmDepthEnd(VkCommandBuffer cmd);

    // 单帧 PCSS 可见度 +（时域开启时）时域累积。
    void recordVisibilityAndAccumulate(VkCommandBuffer cmd, uint32_t frameSlot);
    // 拆分接口：VSM 路径下由 VkVirtualShadowMap 写本帧槽可见度图，这里只做时域累积。
    void recordVisibility(VkCommandBuffer cmd, uint32_t frameSlot);
    void recordAccumulate(VkCommandBuffer cmd, uint32_t frameSlot);

    // 帧末（提交成功后）推进历史状态。
    void endFrame(const glm::mat4& unjitteredViewProj);

    // 延迟光照 set 1 binding 5 采样视图（时域开 = 累积结果；关 = 单帧可见度）。
    VkImageView lightingInputView(uint32_t frameSlot) const {
        return m_slots[frameSlot].lightingView;
    }
    // 可见度/累积目标为半分辨率（配合全分辨率 G-Buffer 深度做对齐采样）
    VkExtent2D visibilityExtent() const { return m_extent; }
    // 测试台 capturePassToPPM("shadowvis")：单帧可见度（半分辨率）。
    GpuImage& visibilityImage(uint32_t frameSlot) { return m_slots[frameSlot].visCurr; }
    VkImageView visibilityView(uint32_t frameSlot) const {
        return m_slots[frameSlot].visCurr.view();
    }
    VkImage visibilityImageView(uint32_t frameSlot) const {
        return m_slots[frameSlot].visCurr.image();
    }

private:
    // 须与 shader/vk/passes/shadow_visibility.frag 的 ShadowUniforms（std140）一致
    struct ShadowUniforms {
        glm::mat4 invProjection;
        glm::mat4 invView;
        glm::mat4 view;
        glm::mat4 cascadeLightMatrix[kCascadeCount];
        glm::vec4 cascadeSplitView;      // x..w = 各级联视空间远边界
        glm::vec4 cascadeWorldExtent;    // x..w = 各级联正交框世界跨度
        glm::vec4 sunShineDirIntensity;  // xyz = 光线传播方向, w = 阳光强度
        glm::vec4 params;                // x = refExtent, y = lightSizeUV, z = blueNoiseSize, w = frameIndex
        glm::ivec4 intParams;            // x = cascadeCount, y = blockerSamples, z = filterSamples
    };
    static_assert(sizeof(ShadowUniforms) == 528,
                  "ShadowUniforms 布局须与 std140 着色器结构体一致");

    // 须与 shader/vk/passes/shadow_accumulate.frag 的 ShadowAccumUniforms（std140）一致
    struct ShadowAccumUniforms {
        glm::mat4 invViewProj;
        glm::mat4 prevViewProj;
        glm::vec4 screenSize;   // xy = 屏幕尺寸, z = frameIndex（0 = 无历史）, w = 全局运动能量(px)
    };
    static_assert(sizeof(ShadowAccumUniforms) == 144,
                  "ShadowAccumUniforms 布局须与 std140 着色器结构体一致");

    struct SlotData {
        GpuBuffer visUbo;
        GpuBuffer accumUbo;
        VkDescriptorSet visSet0 = VK_NULL_HANDLE;
        VkDescriptorSet visSet1 = VK_NULL_HANDLE;
        VkDescriptorSet accumSet0 = VK_NULL_HANDLE;
        VkDescriptorSet accumSet1 = VK_NULL_HANDLE;
        GpuImage visCurr;              // 单帧可见度（本帧槽专用）
        VkImageView depthView = VK_NULL_HANDLE;
        VkImageView normalView = VK_NULL_HANDLE;
        VkImageView lightingView = VK_NULL_HANDLE;
        int currIdx = 0;
        bool temporal = true;
    };

    bool createShadersAndLayouts(std::string* err);
    bool createSamplers(std::string* err);
    bool createCsmDepth(std::string* err);
    void destroyCsmDepth();
    bool createScreenTargets(VkExtent2D extent, std::string* err);
    void destroyScreenTargets();
    bool createPipelines(std::string* err);
    void destroyPipelines();

    void writeVisInputs(uint32_t slot);
    void writeAccumInputs(uint32_t slot);
    void writeUbo(GpuBuffer& buffer, const void* data, size_t bytes);

    void computeCascadeSplits(float nearP, float farP, float lambda, int count,
                              float* outSplitView) const;
    glm::mat4 computeCascadeMatrix(float splitNear, float splitFar,
                                   const glm::mat4& camView, const glm::mat4& camProj,
                                   const glm::vec3& lightDirNorm, int cascadeSize,
                                   float& outWorldExtent) const;

    void beginFullscreenPass(VkCommandBuffer cmd, VkImage image, VkImageView view);
    void endFullscreenPass(VkCommandBuffer cmd, VkImage image);

    bool m_initialized = false;
    VkUploadManager* m_uploadManager = nullptr;
    VkExtent2D m_extent{ 0, 0 };       // 可见度/累积目标尺寸（半分辨率）
    VkExtent2D m_fullExtent{ 0, 0 };   // 全分辨率屏幕尺寸
    VkImageView m_blueNoiseView = VK_NULL_HANDLE;
    VkSampler m_blueNoiseSampler = VK_NULL_HANDLE;

    // 着色器模块与反射布局
    ShaderModule m_fsVert;
    ShaderModule m_visFrag;
    ShaderModule m_accumFrag;
    ReflectedLayout m_visLayout;
    ReflectedLayout m_accumLayout;
    VkPipeline m_visPipeline = VK_NULL_HANDLE;
    VkPipeline m_accumPipeline = VK_NULL_HANDLE;

    // 采样器
    VkSampler m_nearestSampler = VK_NULL_HANDLE;
    VkSampler m_linearSampler = VK_NULL_HANDLE;
    VkSampler m_shadowMapSampler = VK_NULL_HANDLE; // LINEAR + CLAMP_TO_BORDER(白=1.0)

    // CSM 深度纹理数组（跨帧共享；每帧重新渲染/清空各级联 layer）
    int m_csmSize = 2048;
    GpuImage m_csmDepth;
    VkImageView m_cascadeViews[kCascadeCount]{};

    // 描述符
    DescriptorAllocator m_allocator;
    SlotData m_slots[kFrameOverlap];

    // 可见度时域历史 ping-pong
    GpuImage m_accum[2];
    int m_accumCurrIdx = 0;
    bool m_accumValid = false;
    bool m_temporal = true;
    bool m_temporalPrev = true;
    glm::mat4 m_prevViewProj{ 1.0f };
    float m_motionEnergy = 0.0f;
    // 历史失效签名（模式/级联/PCSS 参数变化时丢弃历史，避免混用另一套算法的累积）
    int m_histShadowMode = -1;
    int m_histCascadeCount = -1;
    int m_histBlockerSamples = -1;
    int m_histFilterSamples = -1;
    float m_histLightSize = -1.0f;

    // 本帧级联状态（含夜晚冻结缓存）
    glm::mat4 m_cascadeLightMatrix[kCascadeCount]{};
    float m_cascadeSplitView[kCascadeCount]{};
    float m_cascadeWorldExtent[kCascadeCount]{};
    glm::mat4 m_cachedCascadeLightMatrix[kCascadeCount]{};
    float m_cachedCascadeSplitView[kCascadeCount]{};
    float m_cachedCascadeWorldExtent[kCascadeCount]{};
    bool m_hasCachedLightMatrix = false;
    int m_cascadeCount = kCascadeCount;
    bool m_renderCsmDepth = true;
};

} // namespace render::vk
