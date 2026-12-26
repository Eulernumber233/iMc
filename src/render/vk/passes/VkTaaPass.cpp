#include "VkTaaPass.h"
#include "../VkContext.h"
#include "../util/VkUtils.h"
#include "../util/VkDebugLabels.h"
#include "../util/VkMotionEnergy.h"

#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>

namespace render::vk {
namespace {

void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

} // namespace

VkTaaPass::~VkTaaPass() {
    shutdown();
}

// ============================================================================
// 初始化 / 销毁
// ============================================================================

bool VkTaaPass::initialize(VkUploadManager* uploadManager, VkExtent2D extent,
                           VkFormat swapchainFormat, std::string* err) {
    if (m_initialized) return true;
    if (!isContextInitialized()) {
        setError(err, "VkTaaPass::initialize: Vulkan 上下文未初始化");
        return false;
    }
    if (!uploadManager || !uploadManager->isInitialized()) {
        setError(err, "VkTaaPass::initialize: 上传管理器未初始化");
        return false;
    }
    m_uploadManager = uploadManager;
    m_extent = extent;
    m_swapchainFormat = swapchainFormat;

    m_currIdx = 0;
    m_historyValid = false;
    m_temporalActive = true;
    m_temporalPrev = true;
    m_prevViewProj = glm::mat4(1.0f);
    m_motionEnergy = 0.0f;

    do {
        if (!createShadersAndLayouts(err)) break;
        if (!createSamplers(err)) break;

        m_allocator.init(device(), 16,
                         { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0.25f },
                           { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0.75f } });

        bool ok = true;
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            SlotData& s = m_slots[slot];
            if (!s.taaUbo.create(sizeof(TaaUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, err,
                                 VMA_MEMORY_USAGE_AUTO,
                                 VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                     VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                 true)) {
                setError(err, "VkTaaPass: 创建 TAA 参数 UBO 失败");
                ok = false;
                break;
            }
            s.taaSet0 = m_allocator.allocate(m_taaLayout.setLayouts[0]);
            s.taaSet1 = m_allocator.allocate(m_taaLayout.setLayouts[1]);
            s.copySet = m_allocator.allocate(m_copyLayout.setLayouts[0]);
            if (s.taaSet0 == VK_NULL_HANDLE || s.taaSet1 == VK_NULL_HANDLE ||
                s.copySet == VK_NULL_HANDLE) {
                setError(err, "VkTaaPass: 描述符 set 分配失败");
                ok = false;
                break;
            }
            // set 0 恒定指向本帧槽参数 UBO
            {
                VkDescriptorBufferInfo info{};
                info.buffer = s.taaUbo.buffer();
                info.offset = 0;
                info.range = sizeof(TaaUniforms);
                VkWriteDescriptorSet w{};
                w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                w.dstSet = s.taaSet0;
                w.dstBinding = 0;
                w.descriptorCount = 1;
                w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                w.pBufferInfo = &info;
                vkUpdateDescriptorSets(device(), 1, &w, 0, nullptr);
            }
        }
        if (!ok) break;

        if (!createTargets(err)) break;
        if (!createPipelines(err)) break;

        setObjectName(device(), VK_OBJECT_TYPE_PIPELINE, (uint64_t)m_taaPipeline,
                      "Pipeline_TaaResolve");
        setObjectName(device(), VK_OBJECT_TYPE_PIPELINE, (uint64_t)m_copyPipeline,
                      "Pipeline_SwapchainCopy");
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            setObjectName(device(), VK_OBJECT_TYPE_IMAGE,
                          (uint64_t)m_composite[slot].image(), "Composite_Color");
        }
        for (int i = 0; i < 2; ++i) {
            setObjectName(device(), VK_OBJECT_TYPE_IMAGE,
                          (uint64_t)m_history[i].image(), "Taa_History");
        }

        m_initialized = true;
        std::cout << "[Vulkan] VkTaaPass 初始化完成（composite RGBA16F + TAA 历史 ping-pong，"
                  << extent.width << "x" << extent.height << "）" << std::endl;
        return true;
    } while (false);

    shutdown();
    return false;
}

void VkTaaPass::shutdown() {
    destroyPipelines();
    if (isContextInitialized()) {
        destroyTargets();
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_slots[slot].taaUbo.destroy();
        }
        m_allocator.destroy();
        if (m_linearSampler != VK_NULL_HANDLE) vkDestroySampler(device(), m_linearSampler, nullptr);
        if (m_nearestSampler != VK_NULL_HANDLE) vkDestroySampler(device(), m_nearestSampler, nullptr);
    } else {
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_slots[slot].taaUbo = GpuBuffer{};
            m_composite[slot] = GpuImage{};
        }
        for (int i = 0; i < 2; ++i) m_history[i] = GpuImage{};
    }
    m_linearSampler = VK_NULL_HANDLE;
    m_nearestSampler = VK_NULL_HANDLE;
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        SlotData& s = m_slots[slot];
        s.taaSet0 = VK_NULL_HANDLE;
        s.taaSet1 = VK_NULL_HANDLE;
        s.copySet = VK_NULL_HANDLE;
        s.depthView = VK_NULL_HANDLE;
        s.currIdx = 0;
        s.temporal = true;
    }
    m_taaLayout.destroy(device());
    m_copyLayout.destroy(device());
    m_taaVert.destroy();
    m_taaFrag.destroy();
    m_copyFrag.destroy();
    m_taaPipeline = VK_NULL_HANDLE;
    m_copyPipeline = VK_NULL_HANDLE;
    m_allocator = DescriptorAllocator{};
    m_uploadManager = nullptr;
    m_extent = { 0, 0 };
    m_swapchainFormat = VK_FORMAT_UNDEFINED;
    m_currIdx = 0;
    m_historyValid = false;
    m_temporalActive = true;
    m_temporalPrev = true;
    m_prevViewProj = glm::mat4(1.0f);
    m_motionEnergy = 0.0f;
    m_initialized = false;
}

bool VkTaaPass::resize(VkExtent2D extent, VkFormat swapchainFormat, std::string* err) {
    if (!m_initialized) {
        m_extent = extent;
        m_swapchainFormat = swapchainFormat;
        return true;
    }
    m_extent = extent;
    destroyTargets();
    if (!createTargets(err)) return false;
    // 尺寸变化后历史失效
    m_historyValid = false;
    m_currIdx = 0;
    m_prevViewProj = glm::mat4(1.0f);
    m_motionEnergy = 0.0f;
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        m_slots[slot].currIdx = 0;
    }
    if (swapchainFormat != m_swapchainFormat) {
        m_swapchainFormat = swapchainFormat;
        if (!createPipelines(err)) return false;
    }
    return true;
}

bool VkTaaPass::createShadersAndLayouts(std::string* err) {
    if (!m_taaVert.init(device(), "shader/spv/passes/taa_resolve.vert.spv",
                        VK_SHADER_STAGE_VERTEX_BIT, err)) return false;
    if (!m_taaFrag.init(device(), "shader/spv/passes/taa_resolve.frag.spv",
                        VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;
    if (!m_copyFrag.init(device(), "shader/spv/passes/swapchain_copy.frag.spv",
                         VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;

    if (!buildReflectedLayout(device(), { &m_taaVert, &m_taaFrag }, &m_taaLayout, err))
        return false;
    if (!buildReflectedLayout(device(), { &m_taaVert, &m_copyFrag }, &m_copyLayout, err))
        return false;

    if (m_taaLayout.setLayouts.size() < 2 || m_copyLayout.setLayouts.empty()) {
        setError(err, "VkTaaPass: 着色器反射出的 set 数量不足");
        return false;
    }
    return true;
}

bool VkTaaPass::createSamplers(std::string* err) {
    SamplerDesc linear;
    linear.magFilter = VK_FILTER_LINEAR;
    linear.minFilter = VK_FILTER_LINEAR;
    linear.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    linear.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    linear.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    linear.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    linear.maxLod = 0.0f;
    m_linearSampler = createSampler(linear, err);
    if (m_linearSampler == VK_NULL_HANDLE) return false;

    SamplerDesc nearest = linear;
    nearest.magFilter = VK_FILTER_NEAREST;
    nearest.minFilter = VK_FILTER_NEAREST;
    m_nearestSampler = createSampler(nearest, err);
    return m_nearestSampler != VK_NULL_HANDLE;
}

bool VkTaaPass::createTargets(std::string* err) {
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        if (!m_composite[slot].create(
                kCompositeFormat, m_extent,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0, VK_IMAGE_LAYOUT_UNDEFINED, true, err)) {
            destroyTargets();
            return false;
        }
    }
    for (int i = 0; i < 2; ++i) {
        if (!m_history[i].create(
                kCompositeFormat, m_extent,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0, VK_IMAGE_LAYOUT_UNDEFINED, true, err)) {
            destroyTargets();
            return false;
        }
    }
    // 历史初始化为 SHADER_READ_ONLY：首帧 frameIndex=0 不采样历史，
    // 但描述符声明布局须与实际布局一致（Validation 要求）。
    if (!m_uploadManager->immediateSubmit([&](VkCommandBuffer cmd) {
            for (int i = 0; i < 2; ++i) {
                cmdImageBarrier(cmd, m_history[i].image(), VK_IMAGE_ASPECT_COLOR_BIT,
                                VK_IMAGE_LAYOUT_UNDEFINED,
                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                VK_ACCESS_2_SHADER_READ_BIT);
            }
        }, err)) {
        destroyTargets();
        return false;
    }
    return true;
}

void VkTaaPass::destroyTargets() {
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        m_composite[slot].destroy();
        m_slots[slot].depthView = VK_NULL_HANDLE;
    }
    for (int i = 0; i < 2; ++i) m_history[i].destroy();
}

bool VkTaaPass::createPipelines(std::string* err) {
    destroyPipelines();
    {
        GraphicsPipelineDesc desc;
        desc.layout = m_taaLayout.pipelineLayout;
        desc.shaders = { &m_taaVert, &m_taaFrag };
        // MRT：attachment0 = 交换链（直接上屏），attachment1 = RGBA16F 历史
        desc.colorFormats = { m_swapchainFormat, kCompositeFormat };
        desc.depthFormat = VK_FORMAT_UNDEFINED;
        desc.cullMode = VK_CULL_MODE_NONE;
        desc.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        desc.depthTestEnable = false;
        desc.depthWriteEnable = false;
        desc.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        m_taaPipeline = createGraphicsPipeline(device(), desc, VK_NULL_HANDLE, err);
        if (m_taaPipeline == VK_NULL_HANDLE) {
            destroyPipelines();
            return false;
        }
    }
    {
        GraphicsPipelineDesc desc;
        desc.layout = m_copyLayout.pipelineLayout;
        desc.shaders = { &m_taaVert, &m_copyFrag };
        desc.colorFormats = { m_swapchainFormat };
        desc.depthFormat = VK_FORMAT_UNDEFINED;
        desc.cullMode = VK_CULL_MODE_NONE;
        desc.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        desc.depthTestEnable = false;
        desc.depthWriteEnable = false;
        desc.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        m_copyPipeline = createGraphicsPipeline(device(), desc, VK_NULL_HANDLE, err);
        if (m_copyPipeline == VK_NULL_HANDLE) {
            destroyPipelines();
            return false;
        }
    }
    return true;
}

void VkTaaPass::destroyPipelines() {
    if (isContextInitialized()) {
        if (m_taaPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device(), m_taaPipeline, nullptr);
        if (m_copyPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device(), m_copyPipeline, nullptr);
    }
    m_taaPipeline = VK_NULL_HANDLE;
    m_copyPipeline = VK_NULL_HANDLE;
}

// ============================================================================
// 描述符写入
// ============================================================================

void VkTaaPass::writeUbo(GpuBuffer& buffer, const void* data, size_t bytes) {
    if (!buffer.valid() || !buffer.mapped()) return;
    std::memcpy(buffer.mapped(), data, bytes);
    buffer.flush(0, VK_WHOLE_SIZE);
}

void VkTaaPass::writeTaaInputs(uint32_t slot) {
    SlotData& s = m_slots[slot];
    if (s.taaSet1 == VK_NULL_HANDLE || s.depthView == VK_NULL_HANDLE ||
        !m_composite[slot].valid() || !m_history[1 - s.currIdx].valid()) {
        return;
    }
    VkDescriptorImageInfo infos[3]{};
    infos[0].sampler = m_linearSampler;
    infos[0].imageView = m_composite[slot].view();
    infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[1].sampler = m_linearSampler;
    infos[1].imageView = m_history[1 - s.currIdx].view();
    infos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[2].sampler = m_nearestSampler;
    infos[2].imageView = s.depthView;
    infos[2].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet writes[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = s.taaSet1;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device(), 3, writes, 0, nullptr);
}

void VkTaaPass::writeCopyInput(uint32_t slot) {
    SlotData& s = m_slots[slot];
    if (s.copySet == VK_NULL_HANDLE) return;
    const bool useHistory = s.temporal && m_history[s.currIdx].valid();
    if (!useHistory && !m_composite[slot].valid()) return;
    VkDescriptorImageInfo info{};
    info.sampler = m_linearSampler;
    info.imageView = useHistory ? m_history[s.currIdx].view() : m_composite[slot].view();
    info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = s.copySet;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &info;
    vkUpdateDescriptorSets(device(), 1, &w, 0, nullptr);
}

void VkTaaPass::updateGBufferInputs(uint32_t frameSlot, VkImageView depthView) {
    if (frameSlot >= kFrameOverlap) return;
    SlotData& s = m_slots[frameSlot];
    s.depthView = depthView;
    if (!m_initialized) return;
    s.currIdx = m_currIdx;
    writeTaaInputs(frameSlot);
    writeCopyInput(frameSlot);
}

// ============================================================================
// 每帧接口
// ============================================================================

void VkTaaPass::beginFrame(uint32_t frameSlot, const glm::mat4& unjitteredViewProj,
                           uint32_t frameIndex, bool temporalEnabled) {
    if (!m_initialized) return;
    const bool temporal = temporalEnabled;
    if (temporal != m_temporalPrev) {
        // 时域开关切换：历史失效，避免用不可比的旧历史
        m_historyValid = false;
        m_temporalPrev = temporal;
    }
    m_temporalActive = temporal;

    SlotData& s = m_slots[frameSlot];
    s.currIdx = m_currIdx;
    s.temporal = temporal;

    // 估算全局相机屏幕运动（像素），见 util/VkMotionEnergy.h
    float instantMotion = 0.0f;
    if (temporal && m_historyValid) {
        instantMotion = estimateGlobalMotionPixels(
            m_prevViewProj, unjitteredViewProj,
            static_cast<float>(m_extent.width), static_cast<float>(m_extent.height));
    }
    if (!temporal) {
        m_motionEnergy = 0.0f;
    } else {
        m_motionEnergy = std::max(instantMotion, m_motionEnergy * 0.50f);
        if (m_motionEnergy < 0.02f) m_motionEnergy = 0.0f;
    }

    TaaUniforms u{};
    u.invViewProj = glm::inverse(unjitteredViewProj);
    u.prevViewProj = m_prevViewProj;
    u.screenSize = glm::vec4(static_cast<float>(m_extent.width),
                             static_cast<float>(m_extent.height),
                             (temporal && m_historyValid) ? static_cast<float>(frameIndex) : 0.0f,
                             m_motionEnergy);
    writeUbo(s.taaUbo, &u, sizeof(u));

    writeTaaInputs(frameSlot);
    writeCopyInput(frameSlot);
}

void VkTaaPass::recordCompositeToSwapchain(VkCommandBuffer cmd, uint32_t frameSlot,
                                           VkImage swapImage, VkImageView swapView,
                                           VkExtent2D swapExtent) {
    if (!m_initialized) return;
    SlotData& s = m_slots[frameSlot];
    GpuImage& comp = m_composite[frameSlot];

    // composite：光照/正向写入后的 COLOR_ATTACHMENT → SHADER_READ
    cmdImageBarrier(cmd, comp.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_2_SHADER_READ_BIT);

    // 1) TAA resolve：一次渲染同时写交换链 + 历史（MRT），省掉独立 swapchain_copy pass
    const bool runTaa = s.temporal && m_taaPipeline != VK_NULL_HANDLE &&
                        m_history[s.currIdx].valid();
    if (runTaa) {
        GpuImage& dst = m_history[s.currIdx];
        cmdImageBarrier(cmd, dst.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
        cmdTransitionToColorAttachment(cmd, swapImage, VK_IMAGE_LAYOUT_UNDEFINED);

        VkRenderingAttachmentInfo atts[2]{};
        atts[0].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        atts[0].imageView = swapView;
        atts[0].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        atts[0].clearValue.color.float32[0] = 0.0f;
        atts[0].clearValue.color.float32[1] = 0.0f;
        atts[0].clearValue.color.float32[2] = 0.0f;
        atts[0].clearValue.color.float32[3] = 1.0f;
        atts[1].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        atts[1].imageView = dst.view();
        atts[1].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        atts[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        atts[1].clearValue.color.float32[0] = 0.0f;
        atts[1].clearValue.color.float32[1] = 0.0f;
        atts[1].clearValue.color.float32[2] = 0.0f;
        atts[1].clearValue.color.float32[3] = 1.0f;

        VkRenderingInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        info.renderArea.offset = { 0, 0 };
        info.renderArea.extent = swapExtent;
        info.layerCount = 1;
        info.colorAttachmentCount = 2;
        info.pColorAttachments = atts;
        vkCmdBeginRendering(cmd, &info);

        VkViewport vp{};
        vp.x = 0.0f;
        vp.y = 0.0f;
        vp.width = static_cast<float>(swapExtent.width);
        vp.height = static_cast<float>(swapExtent.height);
        vp.minDepth = 0.0f;
        vp.maxDepth = 1.0f;
        vkCmdSetViewport(cmd, 0, 1, &vp);
        VkRect2D sc{};
        sc.offset = { 0, 0 };
        sc.extent = swapExtent;
        vkCmdSetScissor(cmd, 0, 1, &sc);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_taaPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                m_taaLayout.pipelineLayout, 0, 1, &s.taaSet0, 0, nullptr);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                m_taaLayout.pipelineLayout, 1, 1, &s.taaSet1, 0, nullptr);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);

        cmdColorAttachmentToShaderRead(cmd, dst.image());
        return;  // 交换链图像已是 COLOR_ATTACHMENT_OPTIMAL（已含最终画面）
    }

    // 2) 最终拷贝到交换链图像（TAA 开启 → 历史；关闭 → composite）
    cmdTransitionToColorAttachment(cmd, swapImage, VK_IMAGE_LAYOUT_UNDEFINED);

    VkRenderingAttachmentInfo swapAtt{};
    swapAtt.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    swapAtt.imageView = swapView;
    swapAtt.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    swapAtt.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    swapAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    swapAtt.clearValue.color.float32[0] = 0.0f;
    swapAtt.clearValue.color.float32[1] = 0.0f;
    swapAtt.clearValue.color.float32[2] = 0.0f;
    swapAtt.clearValue.color.float32[3] = 1.0f;

    VkRenderingInfo swapInfo{};
    swapInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    swapInfo.renderArea.offset = { 0, 0 };
    swapInfo.renderArea.extent = swapExtent;
    swapInfo.layerCount = 1;
    swapInfo.colorAttachmentCount = 1;
    swapInfo.pColorAttachments = &swapAtt;
    vkCmdBeginRendering(cmd, &swapInfo);

    VkViewport vp{};
    vp.x = 0.0f;
    vp.y = 0.0f;
    vp.width = static_cast<float>(swapExtent.width);
    vp.height = static_cast<float>(swapExtent.height);
    vp.minDepth = 0.0f;
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &vp);
    VkRect2D sc{};
    sc.offset = { 0, 0 };
    sc.extent = swapExtent;
    vkCmdSetScissor(cmd, 0, 1, &sc);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_copyPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            m_copyLayout.pipelineLayout, 0, 1, &s.copySet, 0, nullptr);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRendering(cmd);
}

void VkTaaPass::endFrame(const glm::mat4& unjitteredViewProj) {
    m_prevViewProj = unjitteredViewProj;
    if (m_temporalActive) {
        m_historyValid = true;
        m_currIdx ^= 1;
    }
}

} // namespace render::vk
