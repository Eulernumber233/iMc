#pragma once
#include "../util/VkResource.h"
#include "../util/VkUploadManager.h"
#include "../util/VkPipelineBuilder.h"
#include "../util/VkDescriptorAllocator.h"
#include "../VkShader.h"

#include <glm/glm.hpp>
#include <cstdint>
#include <string>

// Vulkan 版 AO 管线（Step 5，对应 GL 的 hbaoPass / aoAccumulatePass / hbaoBlurPass）：
//   单帧 HBAO（蓝噪声抖动，noisy）→ 时域累积（motion vector 重投影 + 邻域 clamp）→
//   4x4 box blur → 延迟光照 pass 采样（set 1 binding 4）。
// 资源划分（2 帧槽重叠）：
//   - AO 目标为半分辨率（1/2 宽高）：HBAO RG16F（R=AO, G=天空标志）/ 累积历史 RG16F / 模糊输出 R16F；
//   - 每帧槽：HBAO 参数 UBO / 累积参数 UBO / HBAO 图 / 模糊输出图 / 描述符 set；
//   - 跨帧历史：累积 AO 的 ping-pong 两张 RG16F 图（curr 写、prev 读，帧末翻转）；
//   - 共享：64² 程序生成蓝噪声（R8，NEAREST + REPEAT）与三个采样器。
// 跨帧历史读写由调用方在提交时用信号量串行化（见 VkRenderSystem）。
namespace render::vk {

class VkAoPass {
public:
    static constexpr uint32_t kFrameOverlap = 2;
    static constexpr int kBlueNoiseSize = 64;

    VkAoPass() = default;
    ~VkAoPass();

    VkAoPass(const VkAoPass&) = delete;
    VkAoPass& operator=(const VkAoPass&) = delete;

    bool initialize(VkUploadManager* uploadManager, VkExtent2D extent, std::string* err = nullptr);
    void shutdown();
    bool isInitialized() const { return m_initialized; }

    // 交换链尺寸变化后重建全部尺寸相关目标（调用前须 vkDeviceWaitIdle）。
    bool resize(VkExtent2D extent, std::string* err = nullptr);

    // 每帧（帧槽 fence 已等待后）调用：写本帧 AO 参数 UBO、更新本帧槽描述符
    // （HBAO 输入 / 累积历史 / 模糊输入）。view = 相机视图矩阵；
    // geoProjection = 写入 G-Buffer 深度的投影（当前未抖动）；
    // unjitteredViewProj = 未抖动 proj*view（motion vector 重投影用）。
    void beginFrame(uint32_t frameSlot, const glm::mat4& view, const glm::mat4& geoProjection,
                    const glm::mat4& unjitteredViewProj, uint32_t frameIndex);

    // 帧槽对应 G-Buffer 目标创建/重建后调用，更新 HBAO 输入描述符（深度 / 法线）。
    void updateGBufferInputs(uint32_t frameSlot, VkImageView depthView, VkImageView normalView);

    // 在 G-Buffer pass 之后、延迟光照 pass 之前录制 AO 三连 pass。
    // 调用时 gDepth/gNormal 须已处于 SHADER_READ_ONLY_OPTIMAL。
    void record(VkCommandBuffer cmd, uint32_t frameSlot);

    // 帧末（提交成功后）推进历史状态：保存 prevViewProj、翻转累积 ping-pong。
    void endFrame(const glm::mat4& unjitteredViewProj);

    // 延迟光照 pass 的 set 1 binding 4 采样视图（该帧槽的模糊输出）。
    VkImageView blurView(uint32_t frameSlot) const { return m_slots[frameSlot].blur.view(); }
    GpuImage& blurImage(uint32_t frameSlot) { return m_slots[frameSlot].blur; }

    bool temporalActive() const { return m_temporal; }
    bool accumValid() const { return m_accumValid; }

    // 蓝噪声纹理视图与采样器（阴影 PCSS 抖动共用同一张 64² 蓝噪声）
    VkImageView blueNoiseView() const { return m_blueNoise.view(); }
    VkSampler blueNoiseSampler() const { return m_blueNoiseSampler; }

private:
    // 须与 shader/vk/passes/hbao.frag 的 HbaoUniforms（std140）一致
    struct HbaoUniforms {
        glm::mat4 view;
        glm::mat4 projection;
        glm::mat4 invProjection;
        glm::vec4 screenSize;   // xy = 屏幕尺寸
        glm::vec4 aoParams;     // x = radius, y = intensity, z = bias
        glm::ivec4 intParams;   // x = directions, y = steps, z = blueNoiseSize, w = frameIndex
    };
    static_assert(sizeof(HbaoUniforms) == 240,
                  "HbaoUniforms 布局须与 std140 着色器结构体一致");

    // 须与 shader/vk/passes/ao_accumulate.frag 的 AoAccumUniforms（std140）一致
    struct AoAccumUniforms {
        glm::mat4 invViewProj;
        glm::mat4 prevViewProj;
        glm::vec4 screenSize;   // xy = 屏幕尺寸, z = frameIndex（0 = 无历史）, w = 全局运动能量(px)
    };
    static_assert(sizeof(AoAccumUniforms) == 144,
                  "AoAccumUniforms 布局须与 std140 着色器结构体一致");

    struct SlotData {
        GpuBuffer hbaoUbo;
        GpuBuffer accumUbo;
        VkDescriptorSet hbaoSet0 = VK_NULL_HANDLE;
        VkDescriptorSet hbaoSet1 = VK_NULL_HANDLE;
        VkDescriptorSet accumSet0 = VK_NULL_HANDLE;
        VkDescriptorSet accumSet1 = VK_NULL_HANDLE;
        VkDescriptorSet blurSet1 = VK_NULL_HANDLE;
        GpuImage hbao;   // 单帧 HBAO（noisy），本帧槽专用
        GpuImage blur;   // 模糊后的 AO，供本帧槽延迟光照采样
        VkImageView depthView = VK_NULL_HANDLE;
        VkImageView normalView = VK_NULL_HANDLE;
        int currIdx = 0;
        bool temporal = true;
    };

    bool createShadersAndLayouts(std::string* err);
    bool createSamplers(std::string* err);
    bool createBlueNoise(std::string* err);
    bool createTargets(VkExtent2D extent, std::string* err);
    void destroyTargets();
    bool createPipelines(std::string* err);
    void destroyPipelines();

    void writeHbaoInputs(uint32_t slot);
    void writeAccumInputs(uint32_t slot);
    void writeBlurInput(uint32_t slot);
    void writeUbo(GpuBuffer& buffer, const void* data, size_t bytes);

    void beginFullscreenPass(VkCommandBuffer cmd, VkImage image, VkImageView view);
    void endFullscreenPass(VkCommandBuffer cmd, VkImage image);

    bool m_initialized = false;
    VkUploadManager* m_uploadManager = nullptr;
    VkExtent2D m_extent{ 0, 0 };       // AO 目标尺寸（半分辨率）
    VkExtent2D m_fullExtent{ 0, 0 };   // 屏幕/深度全分辨率尺寸

    // 着色器模块与反射布局
    ShaderModule m_hbaoVert;
    ShaderModule m_hbaoFrag;
    ShaderModule m_accumFrag;
    ShaderModule m_blurVert;
    ShaderModule m_blurFrag;
    ReflectedLayout m_hbaoLayout;
    ReflectedLayout m_accumLayout;
    ReflectedLayout m_blurLayout;
    VkPipeline m_hbaoPipeline = VK_NULL_HANDLE;
    VkPipeline m_accumPipeline = VK_NULL_HANDLE;
    VkPipeline m_blurPipeline = VK_NULL_HANDLE;

    // 采样器与蓝噪声
    VkSampler m_nearestSampler = VK_NULL_HANDLE;   // NEAREST + CLAMP（G-Buffer 深度/法线、HBAO）
    VkSampler m_linearSampler = VK_NULL_HANDLE;    // LINEAR + CLAMP（累积历史、累积后模糊）
    VkSampler m_blueNoiseSampler = VK_NULL_HANDLE; // NEAREST + REPEAT
    GpuImage m_blueNoise;

    // 描述符
    DescriptorAllocator m_allocator;
    SlotData m_slots[kFrameOverlap];

    // 历史 ping-pong（跨帧持续；resize 重建并失效）
    GpuImage m_accum[2];
    int m_accumCurrIdx = 0;
    bool m_accumValid = false;
    bool m_temporal = true;
    bool m_temporalPrev = true;
    glm::mat4 m_prevViewProj{ 1.0f };
    float m_motionEnergy = 0.0f;
};

} // namespace render::vk
