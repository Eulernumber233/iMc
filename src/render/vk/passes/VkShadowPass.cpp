#include "VkShadowPass.h"
#include "../VkContext.h"
#include "../util/VkUtils.h"
#include "../util/VkDebugLabels.h"
#include "../util/VkMotionEnergy.h"
#include "../../../RuntimeConfig.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <vector>

namespace render::vk {
namespace {

void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

} // namespace

VkShadowPass::~VkShadowPass() {
    shutdown();
}

// ============================================================================
// 初始化 / 销毁
// ============================================================================

bool VkShadowPass::initialize(VkUploadManager* uploadManager, VkExtent2D extent,
                              VkImageView blueNoiseView, VkSampler blueNoiseSampler,
                              std::string* err) {
    if (m_initialized) return true;
    if (!isContextInitialized()) {
        setError(err, "VkShadowPass::initialize: Vulkan 上下文未初始化");
        return false;
    }
    if (!uploadManager || !uploadManager->isInitialized()) {
        setError(err, "VkShadowPass::initialize: 上传管理器未初始化");
        return false;
    }
    if (blueNoiseView == VK_NULL_HANDLE || blueNoiseSampler == VK_NULL_HANDLE) {
        setError(err, "VkShadowPass::initialize: 蓝噪声纹理尚未就绪");
        return false;
    }
    m_uploadManager = uploadManager;
    m_blueNoiseView = blueNoiseView;
    m_blueNoiseSampler = blueNoiseSampler;

    m_accumCurrIdx = 0;
    m_accumValid = false;
    m_temporal = !RuntimeConfig::get().disableTemporalEffects;
    m_temporalPrev = m_temporal;
    m_prevViewProj = glm::mat4(1.0f);
    m_hasCachedLightMatrix = false;
    m_cascadeCount = kCascadeCount;
    m_renderCsmDepth = true;

    do {
        if (!createShadersAndLayouts(err)) break;
        if (!createSamplers(err)) break;
        if (!createCsmDepth(err)) break;

        m_allocator.init(device(), 32,
                         { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0.25f },
                           { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0.75f } });

        bool ok = true;
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            SlotData& s = m_slots[slot];
            if (!s.visUbo.create(sizeof(ShadowUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, err,
                                 VMA_MEMORY_USAGE_AUTO,
                                 VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                     VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                 true) ||
                !s.accumUbo.create(sizeof(ShadowAccumUniforms),
                                   VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, err, VMA_MEMORY_USAGE_AUTO,
                                   VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                       VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                   true)) {
                setError(err, "VkShadowPass: 创建阴影参数 UBO 失败");
                ok = false;
                break;
            }
            s.visSet0 = m_allocator.allocate(m_visLayout.setLayouts[0]);
            s.visSet1 = m_allocator.allocate(m_visLayout.setLayouts[1]);
            s.accumSet0 = m_allocator.allocate(m_accumLayout.setLayouts[0]);
            s.accumSet1 = m_allocator.allocate(m_accumLayout.setLayouts[1]);
            if (s.visSet0 == VK_NULL_HANDLE || s.visSet1 == VK_NULL_HANDLE ||
                s.accumSet0 == VK_NULL_HANDLE || s.accumSet1 == VK_NULL_HANDLE) {
                setError(err, "VkShadowPass: 描述符 set 分配失败");
                ok = false;
                break;
            }
            // set 0 恒定指向本帧槽参数 UBO
            {
                VkDescriptorBufferInfo infos[2]{};
                infos[0].buffer = s.visUbo.buffer();
                infos[0].offset = 0;
                infos[0].range = sizeof(ShadowUniforms);
                infos[1].buffer = s.accumUbo.buffer();
                infos[1].offset = 0;
                infos[1].range = sizeof(ShadowAccumUniforms);
                VkWriteDescriptorSet writes[2]{};
                writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[0].dstSet = s.visSet0;
                writes[0].dstBinding = 0;
                writes[0].descriptorCount = 1;
                writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                writes[0].pBufferInfo = &infos[0];
                writes[1] = writes[0];
                writes[1].dstSet = s.accumSet0;
                writes[1].pBufferInfo = &infos[1];
                vkUpdateDescriptorSets(device(), 2, writes, 0, nullptr);
            }
        }
        if (!ok) break;

        if (!createScreenTargets(extent, err)) break;
        if (!createPipelines(err)) break;

        setObjectName(device(), VK_OBJECT_TYPE_IMAGE, (uint64_t)m_csmDepth.image(),
                      "Shadow_CsmDepthArray");
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            setObjectName(device(), VK_OBJECT_TYPE_IMAGE, (uint64_t)m_slots[slot].visCurr.image(),
                          "Shadow_VisibilitySingle");
        }
        for (int i = 0; i < 2; ++i) {
            setObjectName(device(), VK_OBJECT_TYPE_IMAGE, (uint64_t)m_accum[i].image(),
                          "Shadow_VisibilityAccum");
        }
        setObjectName(device(), VK_OBJECT_TYPE_PIPELINE, (uint64_t)m_visPipeline,
                      "Pipeline_ShadowVisibility");
        setObjectName(device(), VK_OBJECT_TYPE_PIPELINE, (uint64_t)m_accumPipeline,
                      "Pipeline_ShadowAccumulate");

        m_initialized = true;
        std::cout << "[Vulkan] VkShadowPass 初始化完成（CSM " << m_csmSize << "x" << m_csmSize
                  << " x " << kCascadeCount << " 级联 + 半分辨率 PCSS 时域累积 "
                  << m_extent.width << "x" << m_extent.height << "）" << std::endl;
        return true;
    } while (false);

    shutdown();
    return false;
}

void VkShadowPass::shutdown() {
    destroyPipelines();
    if (isContextInitialized()) {
        destroyScreenTargets();
        destroyCsmDepth();
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            SlotData& s = m_slots[slot];
            s.visUbo.destroy();
            s.accumUbo.destroy();
        }
        m_allocator.destroy();
        if (m_nearestSampler != VK_NULL_HANDLE) {
            vkDestroySampler(device(), m_nearestSampler, nullptr);
        }
        if (m_linearSampler != VK_NULL_HANDLE) {
            vkDestroySampler(device(), m_linearSampler, nullptr);
        }
        if (m_shadowMapSampler != VK_NULL_HANDLE) {
            vkDestroySampler(device(), m_shadowMapSampler, nullptr);
        }
        m_visLayout.destroy(device());
        m_accumLayout.destroy(device());
        m_fsVert.destroy();
        m_visFrag.destroy();
        m_accumFrag.destroy();
    } else {
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            SlotData& s = m_slots[slot];
            s.visCurr = GpuImage{};
            s.visUbo = GpuBuffer{};
            s.accumUbo = GpuBuffer{};
        }
        for (int i = 0; i < 2; ++i) m_accum[i] = GpuImage{};
    }
    m_nearestSampler = VK_NULL_HANDLE;
    m_linearSampler = VK_NULL_HANDLE;
    m_shadowMapSampler = VK_NULL_HANDLE;
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        SlotData& s = m_slots[slot];
        s.visSet0 = VK_NULL_HANDLE;
        s.visSet1 = VK_NULL_HANDLE;
        s.accumSet0 = VK_NULL_HANDLE;
        s.accumSet1 = VK_NULL_HANDLE;
        s.depthView = VK_NULL_HANDLE;
        s.normalView = VK_NULL_HANDLE;
        s.lightingView = VK_NULL_HANDLE;
        s.currIdx = 0;
        s.temporal = true;
    }
    for (int i = 0; i < kCascadeCount; ++i) m_cascadeViews[i] = VK_NULL_HANDLE;
    m_csmDepth = GpuImage{};
    m_csmSize = 2048;
    m_visPipeline = VK_NULL_HANDLE;
    m_accumPipeline = VK_NULL_HANDLE;
    m_allocator = DescriptorAllocator{};
    m_uploadManager = nullptr;
    m_extent = { 0, 0 };
    m_fullExtent = { 0, 0 };
    m_blueNoiseView = VK_NULL_HANDLE;
    m_blueNoiseSampler = VK_NULL_HANDLE;
    m_accumCurrIdx = 0;
    m_accumValid = false;
    m_temporal = true;
    m_temporalPrev = true;
    m_prevViewProj = glm::mat4(1.0f);
    m_hasCachedLightMatrix = false;
    m_cascadeCount = kCascadeCount;
    m_renderCsmDepth = true;
    m_initialized = false;
}

bool VkShadowPass::resize(VkExtent2D extent, std::string* err) {
    if (!m_initialized) {
        setError(err, "VkShadowPass::resize: 尚未初始化");
        return false;
    }
    destroyScreenTargets();
    if (!createScreenTargets(extent, err)) return false;
    // 屏幕尺寸变化后时域历史失效
    m_accumValid = false;
    m_accumCurrIdx = 0;
    m_prevViewProj = glm::mat4(1.0f);
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        m_slots[slot].currIdx = 0;
    }
    return true;
}

bool VkShadowPass::createShadersAndLayouts(std::string* err) {
    // 全屏三角形顶点着色器与 HBAO 共用同一份源码
    if (!m_fsVert.init(device(), "shader/spv/passes/hbao.vert.spv",
                       VK_SHADER_STAGE_VERTEX_BIT, err)) return false;
    if (!m_visFrag.init(device(), "shader/spv/passes/shadow_visibility.frag.spv",
                        VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;
    if (!m_accumFrag.init(device(), "shader/spv/passes/shadow_accumulate.frag.spv",
                          VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;

    if (!buildReflectedLayout(device(), { &m_fsVert, &m_visFrag }, &m_visLayout, err))
        return false;
    if (!buildReflectedLayout(device(), { &m_fsVert, &m_accumFrag }, &m_accumLayout, err))
        return false;

    if (m_visLayout.setLayouts.size() < 2 || m_accumLayout.setLayouts.size() < 2) {
        setError(err, "VkShadowPass: 着色器反射出的 set 数量不足（需要 set 0 与 set 1）");
        return false;
    }
    return true;
}

bool VkShadowPass::createSamplers(std::string* err) {
    SamplerDesc nearest;
    nearest.magFilter = VK_FILTER_NEAREST;
    nearest.minFilter = VK_FILTER_NEAREST;
    nearest.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    nearest.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    nearest.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    nearest.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    nearest.maxLod = 0.0f;
    m_nearestSampler = createSampler(nearest, err);
    if (m_nearestSampler == VK_NULL_HANDLE) return false;

    SamplerDesc linear = nearest;
    linear.magFilter = VK_FILTER_LINEAR;
    linear.minFilter = VK_FILTER_LINEAR;
    m_linearSampler = createSampler(linear, err);
    if (m_linearSampler == VK_NULL_HANDLE) return false;

    // CSM 深度数组采样：与 GL 一致 LINEAR + CLAMP_TO_BORDER，边界深度 = 1.0（最远）
    SamplerDesc shadowMap = linear;
    shadowMap.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    shadowMap.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    shadowMap.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    shadowMap.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    m_shadowMapSampler = createSampler(shadowMap, err);
    return m_shadowMapSampler != VK_NULL_HANDLE;
}

bool VkShadowPass::createCsmDepth(std::string* err) {
    const RuntimeConfig& rc = RuntimeConfig::get();
    m_csmSize = (rc.csmShadowSize > 0) ? rc.csmShadowSize : 2048;
    if (!m_csmDepth.create(
            VK_FORMAT_D32_SFLOAT,
            VkExtent2D{ static_cast<uint32_t>(m_csmSize), static_cast<uint32_t>(m_csmSize) },
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_DEPTH_BIT, 1, kCascadeCount, 0,
            VK_IMAGE_LAYOUT_UNDEFINED, true, err)) {
        return false;
    }
    for (int i = 0; i < kCascadeCount; ++i) {
        m_cascadeViews[i] = m_csmDepth.createLayerView(static_cast<uint32_t>(i), err);
        if (m_cascadeViews[i] == VK_NULL_HANDLE) {
            destroyCsmDepth();
            return false;
        }
    }
    // 初始布局转 SHADER_READ_ONLY：首帧夜晚/跳过着色前描述符布局保持合法
    if (!m_uploadManager->immediateSubmit([&](VkCommandBuffer cmd) {
            cmdImageBarrier(cmd, m_csmDepth.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                            VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                            VK_ACCESS_2_SHADER_READ_BIT,
                            0, 1, 0, kCascadeCount);
        }, err)) {
        destroyCsmDepth();
        return false;
    }
    return true;
}

void VkShadowPass::destroyCsmDepth() {
    if (isContextInitialized()) {
        for (int i = 0; i < kCascadeCount; ++i) {
            if (m_cascadeViews[i] != VK_NULL_HANDLE) {
                vkDestroyImageView(device(), m_cascadeViews[i], nullptr);
            }
            m_cascadeViews[i] = VK_NULL_HANDLE;
        }
    }
    m_csmDepth.destroy();
}

bool VkShadowPass::createScreenTargets(VkExtent2D extent, std::string* err) {
    // 可见度 + 时域累积改为半分辨率（PCSS 软阴影低频，可用双边上/双线性采样）；
    // m_extent 保存可见度目标尺寸（= 全分辨率的一半），深度/运动量仍按全分辨率。
    m_fullExtent = extent;
    m_extent = VkExtent2D{ (std::max)(1u, extent.width / 2u),
                           (std::max)(1u, extent.height / 2u) };
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        SlotData& s = m_slots[slot];
        if (!s.visCurr.create(VK_FORMAT_R8_UNORM, m_extent,
                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                              VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0,
                              VK_IMAGE_LAYOUT_UNDEFINED, true, err)) {
            destroyScreenTargets();
            return false;
        }
    }
    for (int i = 0; i < 2; ++i) {
        if (!m_accum[i].create(VK_FORMAT_R8_UNORM, m_extent,
                               VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                               VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0,
                               VK_IMAGE_LAYOUT_UNDEFINED, true, err)) {
            destroyScreenTargets();
            return false;
        }
    }
    if (!m_uploadManager->immediateSubmit([&](VkCommandBuffer cmd) {
            for (int i = 0; i < 2; ++i) {
                cmdImageBarrier(cmd, m_accum[i].image(), VK_IMAGE_ASPECT_COLOR_BIT,
                                VK_IMAGE_LAYOUT_UNDEFINED,
                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                VK_ACCESS_2_SHADER_READ_BIT);
            }
        }, err)) {
        destroyScreenTargets();
        return false;
    }
    return true;
}

void VkShadowPass::destroyScreenTargets() {
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        SlotData& s = m_slots[slot];
        s.visCurr.destroy();
        s.depthView = VK_NULL_HANDLE;
        s.normalView = VK_NULL_HANDLE;
        s.lightingView = VK_NULL_HANDLE;
    }
    for (int i = 0; i < 2; ++i) {
        m_accum[i].destroy();
    }
}

bool VkShadowPass::createPipelines(std::string* err) {
    destroyPipelines();
    auto makeDesc = [](VkPipelineLayout layout, std::vector<const ShaderModule*> shaders) {
        GraphicsPipelineDesc desc;
        desc.layout = layout;
        desc.shaders = std::move(shaders);
        desc.colorFormats = { VK_FORMAT_R8_UNORM };
        desc.depthFormat = VK_FORMAT_UNDEFINED;
        desc.cullMode = VK_CULL_MODE_NONE;
        desc.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        desc.depthTestEnable = false;
        desc.depthWriteEnable = false;
        desc.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        return desc;
    };
    m_visPipeline = createGraphicsPipeline(
        device(), makeDesc(m_visLayout.pipelineLayout, { &m_fsVert, &m_visFrag }),
        VK_NULL_HANDLE, err);
    if (m_visPipeline == VK_NULL_HANDLE) { destroyPipelines(); return false; }

    m_accumPipeline = createGraphicsPipeline(
        device(), makeDesc(m_accumLayout.pipelineLayout, { &m_fsVert, &m_accumFrag }),
        VK_NULL_HANDLE, err);
    if (m_accumPipeline == VK_NULL_HANDLE) { destroyPipelines(); return false; }
    return true;
}

void VkShadowPass::destroyPipelines() {
    if (isContextInitialized()) {
        if (m_visPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device(), m_visPipeline, nullptr);
        if (m_accumPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device(), m_accumPipeline, nullptr);
    }
    m_visPipeline = VK_NULL_HANDLE;
    m_accumPipeline = VK_NULL_HANDLE;
}

// ============================================================================
// 描述符写入
// ============================================================================

void VkShadowPass::writeVisInputs(uint32_t slot) {
    SlotData& s = m_slots[slot];
    if (s.visSet1 == VK_NULL_HANDLE || s.depthView == VK_NULL_HANDLE ||
        s.normalView == VK_NULL_HANDLE || m_blueNoiseView == VK_NULL_HANDLE ||
        !m_csmDepth.valid()) {
        return;
    }
    VkDescriptorImageInfo infos[4]{};
    infos[0].sampler = m_nearestSampler;
    infos[0].imageView = s.depthView;
    infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[1].sampler = m_nearestSampler;
    infos[1].imageView = s.normalView;
    infos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[2].sampler = m_shadowMapSampler;
    infos[2].imageView = m_csmDepth.view();
    infos[2].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[3].sampler = m_blueNoiseSampler;
    infos[3].imageView = m_blueNoiseView;
    infos[3].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet writes[4]{};
    for (uint32_t i = 0; i < 4; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = s.visSet1;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device(), 4, writes, 0, nullptr);
}

void VkShadowPass::writeAccumInputs(uint32_t slot) {
    SlotData& s = m_slots[slot];
    if (s.accumSet1 == VK_NULL_HANDLE || s.depthView == VK_NULL_HANDLE || !s.visCurr.valid() ||
        !m_accum[1 - s.currIdx].valid()) {
        return;
    }
    VkDescriptorImageInfo infos[3]{};
    infos[0].sampler = m_nearestSampler;
    infos[0].imageView = s.visCurr.view();
    infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[1].sampler = m_linearSampler;
    infos[1].imageView = m_accum[1 - s.currIdx].view();
    infos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[2].sampler = m_nearestSampler;
    infos[2].imageView = s.depthView;
    infos[2].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet writes[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = s.accumSet1;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device(), 3, writes, 0, nullptr);
}

void VkShadowPass::writeUbo(GpuBuffer& buffer, const void* data, size_t bytes) {
    if (!buffer.valid() || !buffer.mapped()) return;
    std::memcpy(buffer.mapped(), data, bytes);
    buffer.flush(0, VK_WHOLE_SIZE);
}

// ============================================================================
// CSM 级联矩阵（与 GL GlRenderSystem::computeCascadeSplits / computeCascadeMatrix 一致，
// 仅按 Vulkan 投影深度 [0,1] 调整子视锥角点的 NDC z 采样）
// ============================================================================

void VkShadowPass::computeCascadeSplits(float nearP, float farP, float lambda, int count,
                                        float* outSplitView) const {
    for (int i = 0; i < count; ++i) {
        float p = float(i + 1) / float(count);
        float logSplit = nearP * std::pow(farP / nearP, p);   // 对数：近处密
        float uniSplit = nearP + (farP - nearP) * p;          // 均匀
        outSplitView[i] = lambda * logSplit + (1.0f - lambda) * uniSplit;
    }
}

glm::mat4 VkShadowPass::computeCascadeMatrix(float splitNear, float splitFar,
                                             const glm::mat4& camView, const glm::mat4& camProj,
                                             const glm::vec3& lightDirNorm, int cascadeSize,
                                             float& outWorldExtent) const {
    // 1. 取相机子视锥 8 角点：Vulkan 投影 NDC z ∈ [0,1]（0=近，1=远），y ∈ [-1,1]
    glm::mat4 invCamVP = glm::inverse(camProj * camView);
    glm::vec3 frustumCorners[8];
    int ci = 0;
    for (int x = 0; x < 2; ++x) {
        for (int y = 0; y < 2; ++y) {
            for (int z = 0; z < 2; ++z) {
                glm::vec4 pt = invCamVP * glm::vec4(
                    2.0f * x - 1.0f, 2.0f * y - 1.0f, static_cast<float>(z), 1.0f);
                frustumCorners[ci++] = glm::vec3(pt) / pt.w;
            }
        }
    }
    // z 最内层 → 偶数=near 面、奇数=far 面，相邻配对是同一条棱的两端
    glm::vec3 splitCorners[8];
    {
        glm::vec3 n0 = frustumCorners[0], f0 = frustumCorners[1];
        float realNear = -(camView * glm::vec4(n0, 1.0f)).z;
        float realFar = -(camView * glm::vec4(f0, 1.0f)).z;
        float tNear = (splitNear - realNear) / (realFar - realNear);
        float tFar = (splitFar - realNear) / (realFar - realNear);
        for (int i = 0; i < 4; ++i) {
            glm::vec3 nearC = frustumCorners[i * 2];
            glm::vec3 farC = frustumCorners[i * 2 + 1];
            glm::vec3 dir = farC - nearC;
            splitCorners[i] = nearC + dir * tNear;
            splitCorners[i + 4] = nearC + dir * tFar;
        }
    }

    // 2. 包围球：中心 = 8 角质心，半径 = 到质心最大距离（取整减少微抖）
    glm::vec3 center(0.0f);
    for (int i = 0; i < 8; ++i) center += splitCorners[i];
    center /= 8.0f;
    float radius = 0.0f;
    for (int i = 0; i < 8; ++i) {
        float d = glm::length(splitCorners[i] - center);
        if (d > radius) radius = d;
    }
    radius = std::ceil(radius);

    const float pad = 50.0f;
    glm::vec3 lightEye = center - lightDirNorm * (radius + pad);
    glm::mat4 lightView = glm::lookAt(lightEye, center, glm::vec3(0.0f, 1.0f, 0.0f));

    // 3. snap-to-texel（本级联自己的 texel 尺度），XYZ 都 snap
    {
        const float worldUnitsPerTexel = (2.0f * radius) / float(cascadeSize);
        glm::vec4 centerLS = lightView * glm::vec4(center, 1.0f);
        glm::vec3 snappedLS = glm::vec3(
            std::floor(centerLS.x / worldUnitsPerTexel) * worldUnitsPerTexel,
            std::floor(centerLS.y / worldUnitsPerTexel) * worldUnitsPerTexel,
            std::floor(centerLS.z / worldUnitsPerTexel) * worldUnitsPerTexel);
        glm::mat4 invLightView = glm::inverse(lightView);
        glm::vec4 snappedWS = invLightView * glm::vec4(snappedLS, 1.0f);
        glm::vec3 newCenter = glm::vec3(snappedWS);
        lightEye = newCenter - lightDirNorm * (radius + pad);
        lightView = glm::lookAt(lightEye, newCenter, glm::vec3(0.0f, 1.0f, 0.0f));
    }

    // 4. 正交框 [-radius, radius]，near=0、far=2*radius+pad（包住 caster 到 receiver 全程）。
    //    Vulkan 裁剪空间深度为 [0,1]：使用 RH + ZO（near→0, far→1），
    //    与 GL 的 glm::ortho（z ∈ [-1,1]）不同——后者在 Vulkan 下会被裁剪掉近半光锥。
    glm::mat4 lightProjection = glm::orthoRH_ZO(-radius, radius, -radius, radius,
                                                0.0f, 2.0f * radius + pad);
    outWorldExtent = 2.0f * radius;
    return lightProjection * lightView;
}

// ============================================================================
// 每帧接口
// ============================================================================

void VkShadowPass::updateGBufferInputs(uint32_t frameSlot, VkImageView depthView,
                                       VkImageView normalView) {
    SlotData& s = m_slots[frameSlot];
    s.depthView = depthView;
    s.normalView = normalView;
    if (!m_initialized) return;
    s.currIdx = m_accumCurrIdx;
    s.temporal = m_temporal;
    s.lightingView = m_temporal ? m_accum[s.currIdx].view() : s.visCurr.view();
    writeVisInputs(frameSlot);
    writeAccumInputs(frameSlot);
}

void VkShadowPass::beginFrame(uint32_t frameSlot, const glm::mat4& camView,
                              const glm::mat4& camProj, const glm::mat4& geoProj,
                              const glm::mat4& unjitteredViewProj,
                              uint32_t frameIndex, const glm::vec3& lightTravelDir,
                              float sunIntensity) {
    if (!m_initialized) return;

    const RuntimeConfig& rc = RuntimeConfig::get();
    const bool temporal = !rc.disableTemporalEffects;
    if (temporal != m_temporalPrev) {
        m_accumValid = false;
        m_temporalPrev = temporal;
    }
    // CSM/VSM 切换或 PCSS 参数热改：可见度分布不同，旧历史不可复用
    if (rc.shadowMode != m_histShadowMode || rc.csmCascadeCount != m_histCascadeCount ||
        rc.shadowBlockerSamples != m_histBlockerSamples ||
        rc.shadowFilterSamples != m_histFilterSamples ||
        rc.shadowLightSize != m_histLightSize) {
        m_accumValid = false;
        m_histShadowMode = rc.shadowMode;
        m_histCascadeCount = rc.csmCascadeCount;
        m_histBlockerSamples = rc.shadowBlockerSamples;
        m_histFilterSamples = rc.shadowFilterSamples;
        m_histLightSize = rc.shadowLightSize;
    }
    m_temporal = temporal;

    // ---- 级联矩阵（含夜晚冻结缓存）----
    const int cascadeCount = glm::clamp(rc.csmCascadeCount, 1, kCascadeCount);
    m_renderCsmDepth = true;
    if (sunIntensity <= 0.001f && m_hasCachedLightMatrix) {
        // 夜晚：冻结上一帧级联矩阵，不渲染阴影深度
        for (int i = 0; i < kCascadeCount; ++i) {
            m_cascadeLightMatrix[i] = m_cachedCascadeLightMatrix[i];
            m_cascadeSplitView[i] = m_cachedCascadeSplitView[i];
            m_cascadeWorldExtent[i] = m_cachedCascadeWorldExtent[i];
        }
        m_renderCsmDepth = false;
    } else {
        const float nearP = 0.1f;
        const float farP = rc.shadowMaxDistance;
        float splits[kCascadeCount] = {};
        computeCascadeSplits(nearP, farP, rc.csmSplitLambda, cascadeCount, splits);
        const glm::vec3 lightDirNorm = glm::normalize(lightTravelDir);
        float prevSplit = nearP;
        for (int i = 0; i < cascadeCount; ++i) {
            m_cascadeSplitView[i] = splits[i];
            m_cascadeLightMatrix[i] = computeCascadeMatrix(
                prevSplit, splits[i], camView, camProj, lightDirNorm, m_csmSize,
                m_cascadeWorldExtent[i]);
            prevSplit = splits[i];
        }
        for (int i = cascadeCount; i < kCascadeCount; ++i) {
            m_cascadeSplitView[i] = 1e9f;
            m_cascadeWorldExtent[i] = m_cascadeWorldExtent[cascadeCount - 1];
        }
        for (int i = 0; i < kCascadeCount; ++i) {
            m_cachedCascadeLightMatrix[i] = m_cascadeLightMatrix[i];
            m_cachedCascadeSplitView[i] = m_cascadeSplitView[i];
            m_cachedCascadeWorldExtent[i] = m_cascadeWorldExtent[i];
        }
        m_hasCachedLightMatrix = true;
    }
    m_cascadeCount = cascadeCount;

    SlotData& s = m_slots[frameSlot];
    s.currIdx = m_accumCurrIdx;
    s.temporal = temporal;
    s.lightingView = temporal ? m_accum[s.currIdx].view() : s.visCurr.view();

    // 测试确定性：关闭时域时冻结可见度 shader 的噪声帧序号（恒 0），
    // 与 GL shadowVisibilityPass 的 visFrame 语义一致。
    const uint32_t visFrame = temporal ? frameIndex : 0u;

    ShadowUniforms su{};
    // 可见度 shader 用与 G-Buffer 深度一致的投影重建世界位置（可含 TAA 抖动）
    su.invProjection = glm::inverse(geoProj);
    su.invView = glm::inverse(camView);
    su.view = camView;
    for (int i = 0; i < kCascadeCount; ++i) su.cascadeLightMatrix[i] = m_cascadeLightMatrix[i];
    su.cascadeSplitView = glm::vec4(m_cascadeSplitView[0], m_cascadeSplitView[1],
                                    m_cascadeSplitView[2], m_cascadeSplitView[3]);
    su.cascadeWorldExtent = glm::vec4(m_cascadeWorldExtent[0], m_cascadeWorldExtent[1],
                                      m_cascadeWorldExtent[2], m_cascadeWorldExtent[3]);
    su.sunShineDirIntensity = glm::vec4(lightTravelDir, sunIntensity);
    su.params = glm::vec4(m_cascadeWorldExtent[cascadeCount - 1], rc.shadowLightSize,
                          static_cast<float>(kBlueNoiseSize), static_cast<float>(visFrame));
    su.intParams = glm::ivec4(cascadeCount, rc.shadowBlockerSamples, rc.shadowFilterSamples, 0);
    writeUbo(s.visUbo, &su, sizeof(su));

    float instantMotion = 0.0f;
    if (temporal && m_accumValid) {
        instantMotion = estimateGlobalMotionPixels(
            m_prevViewProj, unjitteredViewProj,
            static_cast<float>(m_fullExtent.width), static_cast<float>(m_fullExtent.height));
    }
    if (!temporal) {
        m_motionEnergy = 0.0f;
    } else {
        m_motionEnergy = std::max(instantMotion, m_motionEnergy * 0.50f);
        if (m_motionEnergy < 0.02f) m_motionEnergy = 0.0f;
    }
    ShadowAccumUniforms au{};
    au.invViewProj = glm::inverse(unjitteredViewProj);
    au.prevViewProj = m_prevViewProj;
    au.screenSize = glm::vec4(static_cast<float>(m_fullExtent.width),
                              static_cast<float>(m_fullExtent.height),
                              (temporal && m_accumValid) ? static_cast<float>(frameIndex) : 0.0f,
                              m_motionEnergy);
    writeUbo(s.accumUbo, &au, sizeof(au));

    writeVisInputs(frameSlot);
    writeAccumInputs(frameSlot);
}

void VkShadowPass::endFrame(const glm::mat4& unjitteredViewProj) {
    m_prevViewProj = unjitteredViewProj;
    if (m_temporal) {
        m_accumValid = true;
        m_accumCurrIdx ^= 1;
    }
}

// ============================================================================
// CSM 深度渲染辅助
// ============================================================================

void VkShadowPass::recordCsmDepthBegin(VkCommandBuffer cmd) {
    const VkPipelineStageFlags2 depthStages =
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    cmdImageBarrier(cmd, m_csmDepth.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                    depthStages,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
                    0, 1, 0, kCascadeCount);
}

void VkShadowPass::recordCascadeDepthBegin(VkCommandBuffer cmd, int cascade) {
    VkRenderingAttachmentInfo depthAttachment{};
    depthAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    depthAttachment.imageView = m_cascadeViews[cascade];
    depthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depthAttachment.clearValue.depthStencil.depth = 1.0f;
    depthAttachment.clearValue.depthStencil.stencil = 0;

    VkRenderingInfo info{};
    info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    info.renderArea.offset = { 0, 0 };
    info.renderArea.extent = { static_cast<uint32_t>(m_csmSize),
                               static_cast<uint32_t>(m_csmSize) };
    info.layerCount = 1;
    info.colorAttachmentCount = 0;
    info.pDepthAttachment = &depthAttachment;

    vkCmdBeginRendering(cmd, &info);

    VkViewport vp{};
    vp.x = 0.0f;
    vp.y = 0.0f;
    vp.width = static_cast<float>(m_csmSize);
    vp.height = static_cast<float>(m_csmSize);
    vp.minDepth = 0.0f;
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &vp);

    VkRect2D sc{};
    sc.offset = { 0, 0 };
    sc.extent = { static_cast<uint32_t>(m_csmSize), static_cast<uint32_t>(m_csmSize) };
    vkCmdSetScissor(cmd, 0, 1, &sc);
}

void VkShadowPass::recordCascadeDepthEnd(VkCommandBuffer cmd) {
    vkCmdEndRendering(cmd);
}

void VkShadowPass::recordCsmDepthEnd(VkCommandBuffer cmd) {
    const VkPipelineStageFlags2 depthStages =
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    cmdImageBarrier(cmd, m_csmDepth.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                    VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    depthStages, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_2_SHADER_READ_BIT,
                    0, 1, 0, kCascadeCount);
}

// ============================================================================
// 可见度 + 时域累积
// ============================================================================

void VkShadowPass::beginFullscreenPass(VkCommandBuffer cmd, VkImage image, VkImageView view) {
    cmdImageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    VkRenderingAttachmentInfo att{};
    att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    att.imageView = view;
    att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.clearValue.color.float32[0] = 1.0f;
    att.clearValue.color.float32[1] = 1.0f;
    att.clearValue.color.float32[2] = 1.0f;
    att.clearValue.color.float32[3] = 1.0f;

    VkRenderingInfo info{};
    info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    info.renderArea.offset = { 0, 0 };
    info.renderArea.extent = m_extent;
    info.layerCount = 1;
    info.colorAttachmentCount = 1;
    info.pColorAttachments = &att;

    vkCmdBeginRendering(cmd, &info);

    VkViewport vp{};
    vp.x = 0.0f;
    vp.y = 0.0f;
    vp.width = static_cast<float>(m_extent.width);
    vp.height = static_cast<float>(m_extent.height);
    vp.minDepth = 0.0f;
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &vp);

    VkRect2D sc{};
    sc.offset = { 0, 0 };
    sc.extent = m_extent;
    vkCmdSetScissor(cmd, 0, 1, &sc);
}

void VkShadowPass::endFullscreenPass(VkCommandBuffer cmd, VkImage image) {
    vkCmdEndRendering(cmd);
    cmdColorAttachmentToShaderRead(cmd, image);
}

void VkShadowPass::recordVisibility(VkCommandBuffer cmd, uint32_t frameSlot) {
    if (!m_initialized) return;
    SlotData& s = m_slots[frameSlot];

    // 单帧 PCSS 可见度 → s.visCurr（R8）
    beginFullscreenPass(cmd, s.visCurr.image(), s.visCurr.view());
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_visPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            m_visLayout.pipelineLayout, 0, 1, &s.visSet0, 0, nullptr);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            m_visLayout.pipelineLayout, 1, 1, &s.visSet1, 0, nullptr);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    endFullscreenPass(cmd, s.visCurr.image());
}

void VkShadowPass::recordAccumulate(VkCommandBuffer cmd, uint32_t frameSlot) {
    if (!m_initialized) return;
    SlotData& s = m_slots[frameSlot];

    // 时域累积 → m_accum[currIdx]
    if (s.temporal) {
        GpuImage& accum = m_accum[s.currIdx];
        beginFullscreenPass(cmd, accum.image(), accum.view());
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_accumPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                m_accumLayout.pipelineLayout, 0, 1, &s.accumSet0, 0, nullptr);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                m_accumLayout.pipelineLayout, 1, 1, &s.accumSet1, 0, nullptr);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        endFullscreenPass(cmd, accum.image());
    }
}

void VkShadowPass::recordVisibilityAndAccumulate(VkCommandBuffer cmd, uint32_t frameSlot) {
    recordVisibility(cmd, frameSlot);
    recordAccumulate(cmd, frameSlot);
}

} // namespace render::vk
