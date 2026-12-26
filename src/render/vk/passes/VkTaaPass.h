#pragma once
// ─────────────────────────────────────────────────────────────
// Vulkan 版 TAA / 合成 pass（Step 7，对应 GL 的 compositeFBO / createTAATargets /
// taaResolvePass / 末尾 blit 到默认帧缓冲）：
//   - composite 颜色目标（每帧槽，R16G16B16A16_SFLOAT，与 GL composite/lighting 一致）；
//     延迟光照 pass 输出到此目标（后续正向 pass 也将写入/复用这里）。
//   - TAA resolve：currColor(composite) + 历史(prev, RGBA16F) + G-Buffer 深度 →
//     历史 ping-pong 目标（curr）；`disable_temporal_effects` 时跳过 resolve，
//     直接拷贝 composite（与 GL useTaa = m_taaEnabled && temporal 一致）。
//   - 最终拷贝：全屏三角形把 TAA 历史（或 composite）输出到交换链图像。
// 跨帧历史读写由调用方提交端等待上一帧完成（现有 ALL_COMMANDS 历史信号量）保证。
// ─────────────────────────────────────────────────────────────
#include "../util/VkResource.h"
#include "../util/VkUploadManager.h"
#include "../util/VkPipelineBuilder.h"
#include "../util/VkDescriptorAllocator.h"
#include "../VkShader.h"

#include <glm/glm.hpp>
#include <cstdint>
#include <string>

namespace render::vk {

class VkTaaPass {
public:
    static constexpr uint32_t kFrameOverlap = 2;
    static constexpr VkFormat kCompositeFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

    VkTaaPass() = default;
    ~VkTaaPass();

    VkTaaPass(const VkTaaPass&) = delete;
    VkTaaPass& operator=(const VkTaaPass&) = delete;

    bool initialize(VkUploadManager* uploadManager, VkExtent2D extent,
                    VkFormat swapchainFormat, std::string* err = nullptr);
    void shutdown();
    bool isInitialized() const { return m_initialized; }

    // 交换链/屏幕尺寸变化后重建 composite 与历史目标（调用前须 vkDeviceWaitIdle）。
    bool resize(VkExtent2D extent, VkFormat swapchainFormat, std::string* err = nullptr);

    // G-Buffer 目标创建/重建后更新本帧槽的深度输入描述符。
    void updateGBufferInputs(uint32_t frameSlot, VkImageView depthView);

    // 每帧（帧槽 fence 已等待后）调用：写本帧槽 TAA UBO、更新描述符。
    // temporalEnabled = !disable_temporal_effects；启用时本帧使用抖动投影。
    void beginFrame(uint32_t frameSlot, const glm::mat4& unjitteredViewProj,
                    uint32_t frameIndex, bool temporalEnabled);

    // 录制：composite →（TAA resolve → 历史）→ 交换链图像。
    // 调用前 composite 处于 COLOR_ATTACHMENT_OPTIMAL（延迟光照/正向刚写完），
    // 结束时交换链图像处于 COLOR_ATTACHMENT_OPTIMAL（随后由调用方转 TRANSFER_SRC）。
    void recordCompositeToSwapchain(VkCommandBuffer cmd, uint32_t frameSlot,
                                    VkImage swapImage, VkImageView swapView,
                                    VkExtent2D swapExtent);

    // 帧末（提交成功后）推进历史状态。
    void endFrame(const glm::mat4& unjitteredViewProj);

    // 延迟光照 pass 的输出目标（每帧槽）。
    VkImage compositeImage(uint32_t slot) const { return m_composite[slot].image(); }
    VkImageView compositeView(uint32_t slot) const { return m_composite[slot].view(); }
    GpuImage& compositeTarget(uint32_t slot) { return m_composite[slot]; }
    // 测试读回用
    GpuImage& historyTarget(int index) { return m_history[index]; }
    bool temporalActive() const { return m_temporalActive; }
    bool historyValid() const { return m_historyValid; }
    int historyCurrIdx() const { return m_currIdx; }

private:
    // 须与 shader/vk/passes/taa_resolve.frag 的 TaaUniforms（std140）一致
    struct TaaUniforms {
        glm::mat4 invViewProj;
        glm::mat4 prevViewProj;
        glm::vec4 screenSize; // xy = 屏幕尺寸, z = frameIndex（0 = 无历史）, w = 全局相机运动能量(px)
    };
    static_assert(sizeof(TaaUniforms) == 144,
                  "TaaUniforms 布局须与 std140 着色器结构体一致");

    struct SlotData {
        GpuBuffer taaUbo;
        VkDescriptorSet taaSet0 = VK_NULL_HANDLE;
        VkDescriptorSet taaSet1 = VK_NULL_HANDLE;
        VkDescriptorSet copySet = VK_NULL_HANDLE;
        VkImageView depthView = VK_NULL_HANDLE;
        int currIdx = 0;
        bool temporal = true;
    };

    bool createShadersAndLayouts(std::string* err);
    bool createSamplers(std::string* err);
    bool createPipelines(std::string* err);
    void destroyPipelines();
    bool createTargets(std::string* err);
    void destroyTargets();

    void writeUbo(GpuBuffer& buffer, const void* data, size_t bytes);
    void writeTaaInputs(uint32_t slot);
    void writeCopyInput(uint32_t slot);

    bool m_initialized = false;
    VkUploadManager* m_uploadManager = nullptr;
    VkExtent2D m_extent{ 0, 0 };
    VkFormat m_swapchainFormat = VK_FORMAT_UNDEFINED;

    // 着色器 / 布局 / 管线
    ShaderModule m_taaVert;
    ShaderModule m_taaFrag;
    ShaderModule m_copyFrag;
    ReflectedLayout m_taaLayout;
    ReflectedLayout m_copyLayout;
    VkPipeline m_taaPipeline = VK_NULL_HANDLE;
    VkPipeline m_copyPipeline = VK_NULL_HANDLE;

    VkSampler m_linearSampler = VK_NULL_HANDLE;
    VkSampler m_nearestSampler = VK_NULL_HANDLE;

    DescriptorAllocator m_allocator;
    SlotData m_slots[kFrameOverlap];

    GpuImage m_composite[kFrameOverlap];
    GpuImage m_history[2];
    int m_currIdx = 0;
    bool m_historyValid = false;
    bool m_temporalActive = true;
    bool m_temporalPrev = true;
    glm::mat4 m_prevViewProj{ 1.0f };
    // 全局相机运动能量（像素/帧，按帧衰减）：用于在相机刚停下的若干帧里保持高当前帧权重，
    // 快速冲掉运动期残留的历史拖影；静止收敛后再回落到低权重做超采样累积。
    float m_motionEnergy = 0.0f;
};

} // namespace render::vk
