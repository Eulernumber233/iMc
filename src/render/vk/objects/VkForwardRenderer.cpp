#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "VkForwardRenderer.h"
#include "../VkContext.h"
#include "../util/VkUtils.h"
#include "../util/VkDebugLabels.h"
#include "../passes/VkTaaPass.h"
#include "../../../RuntimeConfig.h"
#include "../../../Player.h"
#include "../../../item/ItemDefinition.h"
#include "../../../item/ItemStack.h"
#include "../../../item/ItemRegistry.h"
#include "../../../item/HeldDisplayRegistry.h"
#include "../../../item/DroppedItemManager.h"
#include "../../../item/DroppedItem.h"
#include "../../../net/NetManager.h"
#include "../../../net/NetPlayer.h"
#include "../../../net/NetCommon.h"
#include "../../../model/SkinManager.h"
#include "../../../collision/PhysicsConstants.h"
#include "../../../chunk/BlockType.h"
#include "../../debug/TestLights.h"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/constants.hpp>
#include <assimp/Importer.hpp>
#include <assimp/postprocess.h>
#include <assimp/scene.h>
#include <assimp/material.h>
#include "stb/stb_image.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>

namespace render::vk {
namespace {

void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

struct ModelVertex {
    glm::vec3 position;
    glm::vec3 normal;
    glm::vec2 texCoord;
    glm::vec3 tangent;
    glm::vec3 bitangent;
};
static_assert(sizeof(ModelVertex) == 56, "ModelVertex 须与 PlayerModel::Vertex / 顶点属性一致");

struct CubeVertex {
    glm::vec3 pos;
    glm::vec3 normal;
    glm::vec2 uv;
    float layer;
};
static_assert(sizeof(CubeVertex) == 36, "CubeVertex 布局须与 block_item 顶点属性一致");

struct ItemVertex {
    glm::vec3 pos;
    glm::vec3 normal;
    glm::vec2 uv;
};

struct SphereVertex {
    glm::vec3 position;
    glm::vec3 normal;
};

bool createBufferWithData(VkUploadManager* um, GpuBuffer& buffer, VkBufferUsageFlags usage,
                          const void* data, VkDeviceSize bytes) {
    if (!um || bytes == 0) return false;
    std::string err;
    VkBufferUsageFlags flags = usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (!buffer.create(bytes, flags, &err)) {
        std::cerr << "[VkForwardRenderer] 创建缓冲失败: " << err << std::endl;
        return false;
    }
    return um->uploadBuffer(buffer.buffer(), 0, data, bytes, &err);
}

void addCubeFace(std::vector<CubeVertex>& v,
                 const glm::vec3& p0, const glm::vec3& p1,
                 const glm::vec3& p2, const glm::vec3& p3,
                 const glm::vec3& n, float layer) {
    v.push_back({ p0, n, { 0.0f, 1.0f }, layer });
    v.push_back({ p1, n, { 1.0f, 1.0f }, layer });
    v.push_back({ p2, n, { 1.0f, 0.0f }, layer });
    v.push_back({ p0, n, { 0.0f, 1.0f }, layer });
    v.push_back({ p2, n, { 1.0f, 0.0f }, layer });
    v.push_back({ p3, n, { 0.0f, 0.0f }, layer });
}

void addItemQuad(std::vector<ItemVertex>& v, std::vector<uint32_t>& idx,
                 const glm::vec3& p0, const glm::vec3& p1,
                 const glm::vec3& p2, const glm::vec3& p3,
                 const glm::vec3& n,
                 const glm::vec2& uv0, const glm::vec2& uv1,
                 const glm::vec2& uv2, const glm::vec2& uv3) {
    uint32_t base = static_cast<uint32_t>(v.size());
    v.push_back({ p0, n, uv0 });
    v.push_back({ p1, n, uv1 });
    v.push_back({ p2, n, uv2 });
    v.push_back({ p3, n, uv3 });
    idx.push_back(base + 0); idx.push_back(base + 1); idx.push_back(base + 2);
    idx.push_back(base + 0); idx.push_back(base + 2); idx.push_back(base + 3);
}

VkVertexInputBindingDescription binding(uint32_t bind, uint32_t stride, bool instance,
                                        uint32_t divisor = 0) {
    (void)divisor;
    VkVertexInputBindingDescription b{};
    b.binding = bind;
    b.stride = stride;
    b.inputRate = instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
    return b;
}

VkVertexInputAttributeDescription attr(uint32_t loc, uint32_t bind, VkFormat fmt, uint32_t off) {
    VkVertexInputAttributeDescription a{};
    a.location = loc;
    a.binding = bind;
    a.format = fmt;
    a.offset = off;
    return a;
}

} // namespace

VkForwardRenderer::VkForwardRenderer() = default;

VkForwardRenderer::~VkForwardRenderer() {
    shutdown();
}

// ============================================================================
// 初始化 / 销毁
// ============================================================================

bool VkForwardRenderer::createShadersAndLayouts(std::string* err) {
    if (!m_modeVert.init(device(), "shader/spv/objects/mode.vert.spv",
                         VK_SHADER_STAGE_VERTEX_BIT, err)) return false;
    if (!m_modeFrag.init(device(), "shader/spv/objects/mode.frag.spv",
                         VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;
    if (!m_depthVert.init(device(), "shader/spv/objects/model_depth.vert.spv",
                          VK_SHADER_STAGE_VERTEX_BIT, err)) return false;
    if (!m_depthFrag.init(device(), "shader/spv/objects/model_depth.frag.spv",
                          VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;
    if (!m_blockItemVert.init(device(), "shader/spv/objects/block_item.vert.spv",
                              VK_SHADER_STAGE_VERTEX_BIT, err)) return false;
    if (!m_blockItemFrag.init(device(), "shader/spv/objects/block_item.frag.spv",
                              VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;
    if (!m_itemVert.init(device(), "shader/spv/objects/item.vert.spv",
                         VK_SHADER_STAGE_VERTEX_BIT, err)) return false;
    if (!m_itemFrag.init(device(), "shader/spv/objects/item.frag.spv",
                         VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;
    if (!m_outlineVert.init(device(), "shader/spv/objects/outline.vert.spv",
                            VK_SHADER_STAGE_VERTEX_BIT, err)) return false;
    if (!m_outlineFrag.init(device(), "shader/spv/objects/outline.frag.spv",
                            VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;
    if (!m_testLightVert.init(device(), "shader/spv/objects/test_light.vert.spv",
                              VK_SHADER_STAGE_VERTEX_BIT, err)) return false;
    if (!m_testLightFrag.init(device(), "shader/spv/objects/test_light.frag.spv",
                              VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;
    if (!m_particleVert.init(device(), "shader/spv/objects/particle.vert.spv",
                             VK_SHADER_STAGE_VERTEX_BIT, err)) return false;
    if (!m_particleFrag.init(device(), "shader/spv/objects/particle.frag.spv",
                             VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;

    if (!buildReflectedLayout(device(),
                              { &m_modeVert, &m_modeFrag, &m_blockItemVert, &m_blockItemFrag,
                                &m_itemVert, &m_itemFrag, &m_outlineVert, &m_outlineFrag,
                                &m_testLightVert, &m_testLightFrag,
                                &m_particleVert, &m_particleFrag },
                              &m_fwdLayout, err)) {
        return false;
    }
    if (!buildReflectedLayout(device(), { &m_depthVert, &m_depthFrag }, &m_depthLayout, err))
        return false;

    if (m_fwdLayout.setLayouts.size() < 3) {
        setError(err, "VkForwardRenderer: 正向着色器反射出的 set 数量不足（需要 set 0..2）");
        return false;
    }
    return true;
}

bool VkForwardRenderer::createSamplers(std::string* err) {
    SamplerDesc nearest;
    nearest.magFilter = VK_FILTER_NEAREST;
    nearest.minFilter = VK_FILTER_NEAREST;
    nearest.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    nearest.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    nearest.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    nearest.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    nearest.maxLod = 0.0f;
    m_nearestClampSampler = createSampler(nearest, err);
    if (m_nearestClampSampler == VK_NULL_HANDLE) return false;

    SamplerDesc repeat = nearest;
    repeat.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    repeat.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    m_nearestRepeatSampler = createSampler(repeat, err);
    if (m_nearestRepeatSampler == VK_NULL_HANDLE) return false;

    SamplerDesc linear = nearest;
    linear.magFilter = VK_FILTER_LINEAR;
    linear.minFilter = VK_FILTER_LINEAR;
    m_linearClampSampler = createSampler(linear, err);
    return m_linearClampSampler != VK_NULL_HANDLE;
}

void VkForwardRenderer::createFallbackTextures(std::string* err) {
    // 1x1 黑色纹理：缺失法线贴图的兜底（采样 rgb=0 → length=0 回退几何法线）
    const uint8_t black[4] = { 0, 0, 0, 255 };
    if (!m_blackImage.create(VK_FORMAT_R8G8B8A8_UNORM, VkExtent2D{ 1, 1 },
                             VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                             VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0,
                             VK_IMAGE_LAYOUT_UNDEFINED, true, err)) {
        if (err) *err = "VkForwardRenderer: 创建黑色兜底纹理失败";
        return;
    }
    if (!m_uploadManager->uploadImage(m_blackImage.image(), VkExtent3D{ 1, 1, 1 },
                                      VK_IMAGE_ASPECT_COLOR_BIT, black, sizeof(black), 0, 0,
                                      VK_IMAGE_LAYOUT_UNDEFINED,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, err)) {
        return;
    }
}

VkDescriptorSet VkForwardRenderer::createMaterialSet(VkImageView diffuseView,
                                                     VkSampler diffuseSampler,
                                                     VkImageView normalView,
                                                     VkSampler normalSampler) {
    if (m_fwdLayout.setLayouts.size() < 2) return VK_NULL_HANDLE;
    VkDescriptorSet set = m_persistentAllocator.allocate(m_fwdLayout.setLayouts[1]);
    if (set == VK_NULL_HANDLE) return VK_NULL_HANDLE;

    VkDescriptorImageInfo infos[2]{};
    infos[0].sampler = diffuseSampler;
    infos[0].imageView = diffuseView;
    infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[1].sampler = normalSampler ? normalSampler : m_nearestClampSampler;
    infos[1].imageView = normalView ? normalView : m_blackImage.view();
    infos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet writes[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device(), 2, writes, 0, nullptr);
    return set;
}

void VkForwardRenderer::writeShadowSet() {
    if (m_shadowSet == VK_NULL_HANDLE) return;
    VkDescriptorImageInfo infos[2]{};
    infos[0].sampler = m_shadowMapSampler;
    infos[0].imageView = m_shadowMapView;
    infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[1].sampler = m_blueNoiseSampler;
    infos[1].imageView = m_blueNoiseView;
    infos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet writes[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = m_shadowSet;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device(), 2, writes, 0, nullptr);
}

void VkForwardRenderer::writeFrameSet(uint32_t slot, VkDescriptorSet set, GpuBuffer& ubo,
                                      const ForwardUniforms& u) {
    (void)u;
    if (set == VK_NULL_HANDLE || !ubo.valid()) return;
    VkDescriptorBufferInfo info{};
    info.buffer = ubo.buffer();
    info.offset = 0;
    info.range = sizeof(ForwardUniforms);
    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = set;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    w.pBufferInfo = &info;
    vkUpdateDescriptorSets(device(), 1, &w, 0, nullptr);
}

bool VkForwardRenderer::createPipelines(std::string* err) {
    destroyPipelines();

    auto makeFwdDesc = [&](VkFormat colorFormat, std::vector<const ShaderModule*> shaders,
                           bool addDepth) {
        GraphicsPipelineDesc d;
        d.layout = m_fwdLayout.pipelineLayout;
        d.shaders = std::move(shaders);
        d.colorFormats = { colorFormat };
        d.depthFormat = addDepth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_UNDEFINED;
        d.depthTestEnable = addDepth;
        d.depthWriteEnable = addDepth;
        d.depthCompareOp = VK_COMPARE_OP_LESS;
        d.cullMode = VK_CULL_MODE_NONE;
        d.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        return d;
    };

    // 顶点布局
    VkVertexInputBindingDescription modeBindings[] = { binding(0, sizeof(ModelVertex), false) };
    VkVertexInputAttributeDescription modeAttrs[] = {
        attr(0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0),
        attr(1, 0, VK_FORMAT_R32G32B32_SFLOAT, 12),
        attr(2, 0, VK_FORMAT_R32G32_SFLOAT, 24),
        attr(3, 0, VK_FORMAT_R32G32B32_SFLOAT, 32),
        attr(4, 0, VK_FORMAT_R32G32B32_SFLOAT, 44),
    };
    VkVertexInputBindingDescription cubeBindings[] = { binding(0, sizeof(CubeVertex), false) };
    VkVertexInputAttributeDescription cubeAttrs[] = {
        attr(0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0),
        attr(1, 0, VK_FORMAT_R32G32B32_SFLOAT, 12),
        attr(2, 0, VK_FORMAT_R32G32_SFLOAT, 24),
        attr(3, 0, VK_FORMAT_R32_SFLOAT, 32),
    };
    VkVertexInputBindingDescription itemBindings[] = { binding(0, sizeof(ItemVertex), false) };
    VkVertexInputAttributeDescription itemAttrs[] = {
        attr(0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0),
        attr(1, 0, VK_FORMAT_R32G32B32_SFLOAT, 12),
        attr(2, 0, VK_FORMAT_R32G32_SFLOAT, 24),
    };
    VkVertexInputBindingDescription outlineBindings[] = { binding(0, sizeof(glm::vec3), false) };
    VkVertexInputAttributeDescription outlineAttrs[] = {
        attr(0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0),
    };
    VkVertexInputBindingDescription sphereBindings[] = {
        binding(0, sizeof(SphereVertex), false)
    };
    VkVertexInputAttributeDescription sphereAttrs[] = {
        attr(0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0),
        attr(1, 0, VK_FORMAT_R32G32B32_SFLOAT, 12),
    };

    // ---- mode：世界 / 手部 ----
    for (int variant = 0; variant < 2; ++variant) {
        GraphicsPipelineDesc d = makeFwdDesc(
            variant == 0 ? VkTaaPass::kCompositeFormat : m_swapchainFormat,
            { &m_modeVert, &m_modeFrag }, true);
        d.cullMode = VK_CULL_MODE_BACK_BIT;
        d.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        d.vertexBindings.assign(modeBindings, modeBindings + 1);
        d.vertexAttributes.assign(modeAttrs, modeAttrs + 5);
        VkPipeline p = createGraphicsPipeline(device(), d, VK_NULL_HANDLE, err);
        if (p == VK_NULL_HANDLE) { destroyPipelines(); return false; }
        if (variant == 0) m_modeWorld = p; else m_modeHand = p;
    }

    // ---- block_item：世界 / 手部 / 图标(RGBA8) ----
    for (int variant = 0; variant < 3; ++variant) {
        VkFormat fmt = variant == 0 ? VkTaaPass::kCompositeFormat
                      : (variant == 1 ? m_swapchainFormat : VK_FORMAT_R8G8B8A8_UNORM);
        GraphicsPipelineDesc d = makeFwdDesc(fmt, { &m_blockItemVert, &m_blockItemFrag }, true);
        d.vertexBindings.assign(cubeBindings, cubeBindings + 1);
        d.vertexAttributes.assign(cubeAttrs, cubeAttrs + 4);
        VkPipeline p = createGraphicsPipeline(device(), d, VK_NULL_HANDLE, err);
        if (p == VK_NULL_HANDLE) { destroyPipelines(); return false; }
        if (variant == 0) m_blockItemWorld = p;
        else if (variant == 1) m_blockItemHand = p;
        else m_blockItemIcon = p;
    }

    // ---- item（挤出模型）：世界 / 手部 ----
    for (int variant = 0; variant < 2; ++variant) {
        GraphicsPipelineDesc d = makeFwdDesc(
            variant == 0 ? VkTaaPass::kCompositeFormat : m_swapchainFormat,
            { &m_itemVert, &m_itemFrag }, true);
        d.vertexBindings.assign(itemBindings, itemBindings + 1);
        d.vertexAttributes.assign(itemAttrs, itemAttrs + 3);
        VkPipeline p = createGraphicsPipeline(device(), d, VK_NULL_HANDLE, err);
        if (p == VK_NULL_HANDLE) { destroyPipelines(); return false; }
        if (variant == 0) m_itemWorld = p; else m_itemHand = p;
    }

    // ---- outline（LINE_LIST，LEQUAL，不写深度）----
    {
        GraphicsPipelineDesc d = makeFwdDesc(VkTaaPass::kCompositeFormat,
                                             { &m_outlineVert, &m_outlineFrag }, true);
        d.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        d.depthWriteEnable = false;
        d.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
        d.vertexBindings.assign(outlineBindings, outlineBindings + 1);
        d.vertexAttributes.assign(outlineAttrs, outlineAttrs + 1);
        m_outlinePipeline = createGraphicsPipeline(device(), d, VK_NULL_HANDLE, err);
        if (m_outlinePipeline == VK_NULL_HANDLE) { destroyPipelines(); return false; }
    }

    // ---- test_light：自发光（不透明写深度）/ gizmo（半透明不写深度）----
    {
        GraphicsPipelineDesc d = makeFwdDesc(VkTaaPass::kCompositeFormat,
                                             { &m_testLightVert, &m_testLightFrag }, true);
        d.vertexBindings.assign(sphereBindings, sphereBindings + 1);
        d.vertexAttributes.assign(sphereAttrs, sphereAttrs + 2);
        m_testLightEmissive = createGraphicsPipeline(device(), d, VK_NULL_HANDLE, err);
        if (m_testLightEmissive == VK_NULL_HANDLE) { destroyPipelines(); return false; }

        d.depthWriteEnable = false;
        d.blendEnable = true;
        m_testLightGizmo = createGraphicsPipeline(device(), d, VK_NULL_HANDLE, err);
        if (m_testLightGizmo == VK_NULL_HANDLE) { destroyPipelines(); return false; }
    }

    // ---- 粒子（alpha 混合、不写深度、深度测试开）----
    {
        GraphicsPipelineDesc d = makeFwdDesc(VkTaaPass::kCompositeFormat,
                                             { &m_particleVert, &m_particleFrag }, true);
        d.depthWriteEnable = false;
        d.blendEnable = true;
        VkVertexInputBindingDescription pb[] = { binding(0, sizeof(ParticleVertex), false) };
        VkVertexInputAttributeDescription pa[] = {
            attr(0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0),
            attr(1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 12),
        };
        d.vertexBindings.assign(pb, pb + 1);
        d.vertexAttributes.assign(pa, pa + 2);
        m_particlePipeline = createGraphicsPipeline(device(), d, VK_NULL_HANDLE, err);
        if (m_particlePipeline == VK_NULL_HANDLE) { destroyPipelines(); return false; }
    }

    // ---- 模型阴影深度（仅深度；光空间 CW + BACK）----
    {
        GraphicsPipelineDesc d;
        d.layout = m_depthLayout.pipelineLayout;
        d.shaders = { &m_depthVert, &m_depthFrag };
        d.colorFormats.clear();
        d.depthFormat = VK_FORMAT_D32_SFLOAT;
        d.depthTestEnable = true;
        d.depthWriteEnable = true;
        d.depthCompareOp = VK_COMPARE_OP_LESS;
        d.cullMode = VK_CULL_MODE_BACK_BIT;
        d.frontFace = VK_FRONT_FACE_CLOCKWISE;
        VkVertexInputBindingDescription db[] = { binding(0, sizeof(PlayerModel::Vertex), false) };
        VkVertexInputAttributeDescription da[] = {
            attr(0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0),
        };
        d.vertexBindings.assign(db, db + 1);
        d.vertexAttributes.assign(da, da + 1);
        m_modelDepthPipeline = createGraphicsPipeline(device(), d, VK_NULL_HANDLE, err);
        if (m_modelDepthPipeline == VK_NULL_HANDLE) { destroyPipelines(); return false; }
    }
    return true;
}

void VkForwardRenderer::destroyPipelines() {
    if (isContextInitialized()) {
        auto kill = [&](VkPipeline& p) {
            if (p != VK_NULL_HANDLE) vkDestroyPipeline(device(), p, nullptr);
            p = VK_NULL_HANDLE;
        };
        kill(m_modeWorld); kill(m_modeHand);
        kill(m_blockItemWorld); kill(m_blockItemHand); kill(m_blockItemIcon);
        kill(m_itemWorld); kill(m_itemHand);
        kill(m_outlinePipeline);
        kill(m_testLightEmissive); kill(m_testLightGizmo);
        kill(m_modelDepthPipeline);
        kill(m_particlePipeline);
    } else {
        m_modeWorld = m_modeHand = VK_NULL_HANDLE;
        m_blockItemWorld = m_blockItemHand = m_blockItemIcon = VK_NULL_HANDLE;
        m_itemWorld = m_itemHand = VK_NULL_HANDLE;
        m_outlinePipeline = VK_NULL_HANDLE;
        m_testLightEmissive = m_testLightGizmo = VK_NULL_HANDLE;
        m_modelDepthPipeline = VK_NULL_HANDLE;
        m_particlePipeline = VK_NULL_HANDLE;
    }
}

bool VkForwardRenderer::initialize(VkUploadManager* uploadManager, VkExtent2D extent,
                                   VkFormat swapchainFormat, VkImageView shadowMapView,
                                   VkSampler shadowMapSampler, VkImageView blueNoiseView,
                                   VkSampler blueNoiseSampler, std::string* err) {
    if (m_initialized) return true;
    if (!isContextInitialized()) {
        setError(err, "VkForwardRenderer::initialize: Vulkan 上下文未初始化");
        return false;
    }
    if (!uploadManager || !uploadManager->isInitialized()) {
        setError(err, "VkForwardRenderer::initialize: 上传管理器未初始化");
        return false;
    }
    m_uploadManager = uploadManager;
    m_extent = extent;
    m_swapchainFormat = swapchainFormat;
    m_shadowMapView = shadowMapView;
    m_shadowMapSampler = shadowMapSampler;
    m_blueNoiseView = blueNoiseView;
    m_blueNoiseSampler = blueNoiseSampler;
    m_textures = &VkTextureMgr::instance();

    do {
        if (!createSamplers(err)) break;
        if (!createShadersAndLayouts(err)) break;
        createFallbackTextures(err);
        if (err && !err->empty()) break;

        m_frameAllocator.init(device(), 8,
                              { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1.0f } });
        m_persistentAllocator.init(device(), 128,
                                   { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2.0f } });

        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            if (!m_worldUbo[slot].create(sizeof(ForwardUniforms),
                                         VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, err,
                                         VMA_MEMORY_USAGE_AUTO,
                                         VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                             VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                         true) ||
                !m_handUbo[slot].create(sizeof(ForwardUniforms),
                                        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, err,
                                        VMA_MEMORY_USAGE_AUTO,
                                        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                            VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                        true)) {
                setError(err, "VkForwardRenderer: 创建正向 UBO 失败");
                break;
            }
            m_worldSet0[slot] = m_frameAllocator.allocate(m_fwdLayout.setLayouts[0]);
            m_handSet0[slot] = m_frameAllocator.allocate(m_fwdLayout.setLayouts[0]);
            if (m_worldSet0[slot] == VK_NULL_HANDLE || m_handSet0[slot] == VK_NULL_HANDLE) {
                setError(err, "VkForwardRenderer: 帧 UBO 描述符分配失败");
                break;
            }
            ForwardUniforms dummy{};
            writeFrameSet(slot, m_worldSet0[slot], m_worldUbo[slot], dummy);
            writeFrameSet(slot, m_handSet0[slot], m_handUbo[slot], dummy);
        }
        if (err && !err->empty()) break;

        // 材质兜底（黑）与方块纹理数组材质
        m_fallbackMaterial = createMaterialSet(m_blackImage.view(), m_nearestClampSampler,
                                               m_blackImage.view(), m_nearestClampSampler);
        const VkTextureMgr::BlockArrayInfo& ba = m_textures->blockArray();
        if (ba.view != VK_NULL_HANDLE) {
            m_blockArrayMaterial = createMaterialSet(ba.view, ba.sampler,
                                                     m_blackImage.view(), m_nearestClampSampler);
        }

        m_shadowSet = m_persistentAllocator.allocate(m_fwdLayout.setLayouts[2]);
        if (m_shadowSet == VK_NULL_HANDLE) {
            setError(err, "VkForwardRenderer: 阴影描述符 set 分配失败");
            break;
        }
        writeShadowSet();

        if (!createPipelines(err)) break;
        if (!m_modelTemplate.initialize()) {
            setError(err, "VkForwardRenderer: PlayerModel CPU 几何初始化失败");
            break;
        }
        m_modelTemplateReady = true;
        m_initialized = true;

        generateBlockIcons(nullptr);
        std::cout << "[Vulkan] VkForwardRenderer 初始化完成（模型/物品/掉落物/描边/测试灯光）"
                  << std::endl;
        return true;
    } while (false);

    shutdown();
    return false;
}

void VkForwardRenderer::shutdown() {
    destroyPipelines();
    if (isContextInitialized()) {
        vkDeviceWaitIdle(device());
        for (auto& kv : m_blockCubes) {
            if (kv.second) { kv.second->vertexBuffer.destroy(); kv.second->indexBuffer.destroy(); }
        }
        m_blockCubes.clear();
        for (auto& kv : m_itemMeshes) {
            if (kv.second) { kv.second->vertexBuffer.destroy(); kv.second->indexBuffer.destroy(); }
        }
        m_itemMeshes.clear();
        for (auto& kv : m_objModels) {
            if (kv.second) { kv.second->vertexBuffer.destroy(); kv.second->indexBuffer.destroy(); }
        }
        m_objModels.clear();
        m_objMaterials.clear();
        for (int i = 0; i < PlayerModel::PART_COUNT; ++i) {
            m_playerParts[i].vertexBuffer.destroy();
            m_playerParts[i].indexBuffer.destroy();
        }
        m_playerPartsReady = false;
        m_sphereMesh.vertexBuffer.destroy();
        m_sphereMesh.indexBuffer.destroy();
        m_outlineMesh.vertexBuffer.destroy();
        m_outlineMesh.indexBuffer.destroy();
        m_staticMeshesReady = false;

        for (auto& kv : m_skinTextures) {
            if (kv.second) {
                if (kv.second->sampler != VK_NULL_HANDLE && kv.second->sampler != m_nearestClampSampler)
                    vkDestroySampler(device(), kv.second->sampler, nullptr);
                kv.second->image.destroy();
            }
        }
        m_skinTextures.clear();
        for (auto& kv : m_objTextures) {
            if (kv.second) {
                if (kv.second->sampler != VK_NULL_HANDLE && kv.second->sampler != m_nearestRepeatSampler)
                    vkDestroySampler(device(), kv.second->sampler, nullptr);
                kv.second->image.destroy();
            }
        }
        m_objTextures.clear();
        m_iconMaterials.clear();

        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_worldUbo[slot].destroy();
            m_handUbo[slot].destroy();
            m_particleVb[slot].destroy();
            m_particleVbCount[slot] = 0;
        }
        m_particles.clear();
        m_weatherActive = false;
        m_weatherAccum = 0.0f;
        m_blackImage.destroy();
        m_blackSampler = VK_NULL_HANDLE;
        m_persistentAllocator.destroy();
        m_frameAllocator.destroy();
        if (m_nearestClampSampler != VK_NULL_HANDLE)
            vkDestroySampler(device(), m_nearestClampSampler, nullptr);
        if (m_nearestRepeatSampler != VK_NULL_HANDLE)
            vkDestroySampler(device(), m_nearestRepeatSampler, nullptr);
        if (m_linearClampSampler != VK_NULL_HANDLE)
            vkDestroySampler(device(), m_linearClampSampler, nullptr);
        m_fwdLayout.destroy(device());
        m_depthLayout.destroy(device());
    } else {
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_worldUbo[slot] = GpuBuffer{};
            m_handUbo[slot] = GpuBuffer{};
        }
        m_blackImage = GpuImage{};
    }
    m_modeVert.destroy(); m_modeFrag.destroy();
    m_depthVert.destroy(); m_depthFrag.destroy();
    m_blockItemVert.destroy(); m_blockItemFrag.destroy();
    m_itemVert.destroy(); m_itemFrag.destroy();
    m_outlineVert.destroy(); m_outlineFrag.destroy();
    m_testLightVert.destroy(); m_testLightFrag.destroy();
    m_particleVert.destroy(); m_particleFrag.destroy();

    m_nearestClampSampler = m_nearestRepeatSampler = m_linearClampSampler = VK_NULL_HANDLE;
    m_blackSampler = VK_NULL_HANDLE;
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        m_worldSet0[slot] = VK_NULL_HANDLE;
        m_handSet0[slot] = VK_NULL_HANDLE;
    }
    m_shadowSet = VK_NULL_HANDLE;
    m_blockArrayMaterial = VK_NULL_HANDLE;
    m_fallbackMaterial = VK_NULL_HANDLE;
    m_frameAllocator = DescriptorAllocator{};
    m_persistentAllocator = DescriptorAllocator{};
    m_fwdLayout = ReflectedLayout{};
    m_depthLayout = ReflectedLayout{};
    m_uploadManager = nullptr;
    m_textures = nullptr;
    m_shadowMapView = VK_NULL_HANDLE;
    m_shadowMapSampler = VK_NULL_HANDLE;
    m_blueNoiseView = VK_NULL_HANDLE;
    m_blueNoiseSampler = VK_NULL_HANDLE;
    m_extent = { 0, 0 };
    m_swapchainFormat = VK_FORMAT_UNDEFINED;
    m_prepared = PreparedFrame{};
    m_initialized = false;
}

bool VkForwardRenderer::resize(VkExtent2D extent, VkFormat swapchainFormat, std::string* err) {
    m_extent = extent;
    if (swapchainFormat != m_swapchainFormat) {
        m_swapchainFormat = swapchainFormat;
        if (m_initialized) {
            if (!createPipelines(err)) return false;
        }
    }
    return true;
}

// ============================================================================
// 材质 / 网格懒加载
// ============================================================================

bool VkForwardRenderer::blockItemHasValidTextures(BlockType type) {
    const BlockFace faces[6] = { RIGHT, LEFT, FRONT, BACK, UP, DOWN };
    for (BlockFace f : faces)
        if (BlockFaceType::getTextureLayer({ type, f }) >= 0) return true;
    return false;
}

VkForwardRenderer::LoadedTexture2D* VkForwardRenderer::loadFileTexture(
    const std::string& cacheKey, const std::string& path, VkFilter filter,
    VkSamplerAddressMode wrap) {
    auto& cache = (wrap == VK_SAMPLER_ADDRESS_MODE_REPEAT) ? m_objTextures : m_skinTextures;
    auto it = cache.find(cacheKey);
    if (it != cache.end()) return it->second.get();

    int w = 0, h = 0, channels = 0;
    stbi_set_flip_vertically_on_load(false);
    unsigned char* data = stbi_load(path.c_str(), &w, &h, &channels, 4);
    if (!data || w <= 0 || h <= 0) {
        if (data) stbi_image_free(data);
        std::cerr << "[VkForwardRenderer] 加载纹理失败: " << path << std::endl;
        return nullptr;
    }
    auto entry = std::make_unique<LoadedTexture2D>();
    std::string err;
    if (!entry->image.create(VK_FORMAT_R8G8B8A8_UNORM,
                             VkExtent2D{ (uint32_t)w, (uint32_t)h },
                             VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                             VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0,
                             VK_IMAGE_LAYOUT_UNDEFINED, true, &err)) {
        stbi_image_free(data);
        std::cerr << "[VkForwardRenderer] 创建纹理图像失败: " << err << std::endl;
        return nullptr;
    }
    const size_t bytes = (size_t)w * h * 4;
    if (!m_uploadManager->uploadImage(entry->image.image(), VkExtent3D{ (uint32_t)w, (uint32_t)h, 1 },
                                      VK_IMAGE_ASPECT_COLOR_BIT, data, bytes, 0, 0,
                                      VK_IMAGE_LAYOUT_UNDEFINED,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, &err)) {
        stbi_image_free(data);
        entry->image.destroy();
        std::cerr << "[VkForwardRenderer] 上传纹理失败: " << err << std::endl;
        return nullptr;
    }
    stbi_image_free(data);

    SamplerDesc sd;
    sd.magFilter = filter;
    sd.minFilter = filter;
    sd.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sd.addressModeU = wrap;
    sd.addressModeV = wrap;
    sd.addressModeW = wrap;
    sd.maxLod = 0.0f;
    entry->sampler = createSampler(sd, &err);
    if (entry->sampler == VK_NULL_HANDLE) entry->sampler = m_nearestClampSampler;
    entry->material = createMaterialSet(entry->image.view(), entry->sampler,
                                        m_blackImage.view(), m_nearestClampSampler);
    LoadedTexture2D* raw = entry.get();
    cache.emplace(cacheKey, std::move(entry));
    return raw;
}

VkDescriptorSet VkForwardRenderer::materialForSkinPath(const std::string& path) {
    if (path.empty()) return m_fallbackMaterial;
    LoadedTexture2D* t = loadFileTexture("skin:" + path, path, VK_FILTER_NEAREST,
                                         VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    return t ? t->material : m_fallbackMaterial;
}

VkDescriptorSet VkForwardRenderer::materialForIcon(const ItemDefinition& def) {
    if (!def.iconTexture.valid()) return m_fallbackMaterial;
    auto it = m_iconMaterials.find(def.iconTexture.id);
    if (it != m_iconMaterials.end()) return it->second;
    VkTextureMgr::Texture2DInfo info{};
    if (!m_textures || !m_textures->getTexture2DInfo(def.iconTexture, &info) ||
        info.view == VK_NULL_HANDLE) {
        return m_fallbackMaterial;
    }
    VkDescriptorSet set = createMaterialSet(info.view, info.sampler,
                                            m_blackImage.view(), m_nearestClampSampler);
    if (set == VK_NULL_HANDLE) return m_fallbackMaterial;
    m_iconMaterials[def.iconTexture.id] = set;
    return set;
}

bool VkForwardRenderer::ensurePlayerPartsGpu() {
    if (m_playerPartsReady) return true;
    for (int p = 0; p < PlayerModel::PART_COUNT; ++p) {
        const PlayerModel::PartData& data = m_modelTemplate.part(p);
        if (data.vertices.empty() || data.indices.empty()) continue;
        GpuMesh& g = m_playerParts[p];
        if (!createBufferWithData(m_uploadManager, g.vertexBuffer, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                  data.vertices.data(),
                                  data.vertices.size() * sizeof(PlayerModel::Vertex)) ||
            !createBufferWithData(m_uploadManager, g.indexBuffer, VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                                  data.indices.data(),
                                  data.indices.size() * sizeof(uint32_t))) {
            return false;
        }
        g.vertexCount = (uint32_t)data.vertices.size();
        g.indexCount = (uint32_t)data.indices.size();
    }
    m_playerPartsReady = true;
    return true;
}

bool VkForwardRenderer::ensureBlockCubeGpu(BlockType type) {
    int key = (int)type;
    if (m_blockCubes.find(key) != m_blockCubes.end()) return m_blockCubes[key] != nullptr;
    auto layerOf = [&](BlockFace f) -> float {
        int l = BlockFaceType::getTextureLayer({ type, f });
        return (l >= 0) ? (float)l : 0.0f;
    };
    const float hh = 0.5f;
    glm::vec3 v000(-hh, -hh, -hh), v100(+hh, -hh, -hh), v110(+hh, +hh, -hh), v010(-hh, +hh, -hh);
    glm::vec3 v001(-hh, -hh, +hh), v101(+hh, -hh, +hh), v111(+hh, +hh, +hh), v011(-hh, +hh, +hh);
    std::vector<CubeVertex> verts;
    verts.reserve(36);
    addCubeFace(verts, v101, v100, v110, v111, glm::vec3(1, 0, 0), layerOf(RIGHT));
    addCubeFace(verts, v000, v001, v011, v010, glm::vec3(-1, 0, 0), layerOf(LEFT));
    addCubeFace(verts, v001, v101, v111, v011, glm::vec3(0, 0, 1), layerOf(FRONT));
    addCubeFace(verts, v100, v000, v010, v110, glm::vec3(0, 0, -1), layerOf(BACK));
    addCubeFace(verts, v011, v111, v110, v010, glm::vec3(0, 1, 0), layerOf(UP));
    addCubeFace(verts, v000, v100, v101, v001, glm::vec3(0, -1, 0), layerOf(DOWN));

    auto mesh = std::make_unique<GpuMesh>();
    if (!createBufferWithData(m_uploadManager, mesh->vertexBuffer,
                              VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, verts.data(),
                              verts.size() * sizeof(CubeVertex))) {
        m_blockCubes[key] = nullptr;
        return false;
    }
    mesh->vertexCount = (uint32_t)verts.size();
    m_blockCubes[key] = std::move(mesh);
    return true;
}

bool VkForwardRenderer::ensureItemExtrudeGpu(const ItemDefinition& def) {
    if (m_itemMeshes.find(def.id) != m_itemMeshes.end()) return m_itemMeshes[def.id] != nullptr;
    if (def.iconPath.empty()) {
        m_itemMeshes[def.id] = nullptr;
        return false;
    }
    int w = 0, h = 0, n = 0;
    stbi_set_flip_vertically_on_load(false);
    unsigned char* pixels = stbi_load(def.iconPath.c_str(), &w, &h, &n, 4);
    if (!pixels || w <= 0 || h <= 0) {
        if (pixels) stbi_image_free(pixels);
        m_itemMeshes[def.id] = nullptr;
        return false;
    }
    auto alphaAt = [&](int px, int py) -> int {
        if (px < 0 || py < 0 || px >= w || py >= h) return 0;
        return pixels[(py * w + px) * 4 + 3];
    };
    const int kOpaqueAlpha = 128;
    const float pixelSize = 1.0f / (float)std::max(w, h);
    const float halfW = w * pixelSize * 0.5f;
    const float halfH = h * pixelSize * 0.5f;
    const float halfD = pixelSize * 0.5f;

    std::vector<ItemVertex> verts;
    std::vector<uint32_t> idx;
    verts.reserve((size_t)w * 4);
    idx.reserve((size_t)w * 6);

    glm::vec3 TL(-halfW, +halfH, +halfD), TR(+halfW, +halfH, +halfD);
    glm::vec3 BR(+halfW, -halfH, +halfD), BL(-halfW, -halfH, +halfD);
    addItemQuad(verts, idx, TL, TR, BR, BL, glm::vec3(0, 0, 1),
                {0, 0}, {1, 0}, {1, 1}, {0, 1});
    glm::vec3 tl(-halfW, +halfH, -halfD), tr(+halfW, +halfH, -halfD);
    glm::vec3 br(+halfW, -halfH, -halfD), bl(-halfW, -halfH, -halfD);
    addItemQuad(verts, idx, tr, tl, bl, br, glm::vec3(0, 0, -1),
                {1, 0}, {0, 0}, {0, 1}, {1, 1});

    for (int py = 0; py < h; ++py) {
        for (int px = 0; px < w; ++px) {
            if (alphaAt(px, py) < kOpaqueAlpha) continue;
            float x0 = px * pixelSize - halfW;
            float x1 = x0 + pixelSize;
            float yT = halfH - py * pixelSize;
            float yB = yT - pixelSize;
            glm::vec2 uv((px + 0.5f) / (float)w, (py + 0.5f) / (float)h);
            if (alphaAt(px - 1, py) < kOpaqueAlpha)
                addItemQuad(verts, idx,
                    {x0, yT, +halfD}, {x0, yT, -halfD}, {x0, yB, -halfD}, {x0, yB, +halfD},
                    glm::vec3(-1, 0, 0), uv, uv, uv, uv);
            if (alphaAt(px + 1, py) < kOpaqueAlpha)
                addItemQuad(verts, idx,
                    {x1, yT, -halfD}, {x1, yT, +halfD}, {x1, yB, +halfD}, {x1, yB, -halfD},
                    glm::vec3(1, 0, 0), uv, uv, uv, uv);
            if (alphaAt(px, py - 1) < kOpaqueAlpha)
                addItemQuad(verts, idx,
                    {x0, yT, -halfD}, {x1, yT, -halfD}, {x1, yT, +halfD}, {x0, yT, +halfD},
                    glm::vec3(0, 1, 0), uv, uv, uv, uv);
            if (alphaAt(px, py + 1) < kOpaqueAlpha)
                addItemQuad(verts, idx,
                    {x0, yB, +halfD}, {x1, yB, +halfD}, {x1, yB, -halfD}, {x0, yB, -halfD},
                    glm::vec3(0, -1, 0), uv, uv, uv, uv);
        }
    }
    stbi_image_free(pixels);

    auto mesh = std::make_unique<GpuMesh>();
    if (verts.empty() || idx.empty() ||
        !createBufferWithData(m_uploadManager, mesh->vertexBuffer,
                              VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, verts.data(),
                              verts.size() * sizeof(ItemVertex)) ||
        !createBufferWithData(m_uploadManager, mesh->indexBuffer,
                              VK_BUFFER_USAGE_INDEX_BUFFER_BIT, idx.data(),
                              idx.size() * sizeof(uint32_t))) {
        m_itemMeshes[def.id] = nullptr;
        return false;
    }
    mesh->vertexCount = (uint32_t)verts.size();
    mesh->indexCount = (uint32_t)idx.size();
    m_itemMeshes[def.id] = std::move(mesh);
    return true;
}

bool VkForwardRenderer::ensureObjModelGpu(const std::string& path) {
    if (m_objModels.find(path) != m_objModels.end()) return m_objModels[path] != nullptr;

    Assimp::Importer importer;
    const aiScene* scene = importer.ReadFile(path, aiProcess_Triangulate | aiProcess_FlipUVs);
    if (!scene || (scene->mFlags & AI_SCENE_FLAGS_INCOMPLETE) || !scene->mRootNode) {
        std::cerr << "[VkForwardRenderer] OBJ 加载失败: " << path << " ("
                  << importer.GetErrorString() << ")" << std::endl;
        m_objModels[path] = nullptr;
        return false;
    }
    std::vector<ModelVertex> verts;
    std::vector<uint32_t> indices;
    for (unsigned mi = 0; mi < scene->mNumMeshes; ++mi) {
        const aiMesh* mesh = scene->mMeshes[mi];
        uint32_t base = (uint32_t)verts.size();
        for (unsigned vi = 0; vi < mesh->mNumVertices; ++vi) {
            ModelVertex v{};
            v.position = glm::vec3(mesh->mVertices[vi].x, mesh->mVertices[vi].y,
                                   mesh->mVertices[vi].z);
            if (mesh->mNormals) {
                v.normal = glm::vec3(mesh->mNormals[vi].x, mesh->mNormals[vi].y,
                                     mesh->mNormals[vi].z);
            } else {
                v.normal = glm::vec3(0.0f, 1.0f, 0.0f);
            }
            if (mesh->mTextureCoords[0]) {
                v.texCoord = glm::vec2(mesh->mTextureCoords[0][vi].x,
                                       mesh->mTextureCoords[0][vi].y);
            } else {
                v.texCoord = glm::vec2(0.0f);
            }
            v.tangent = glm::vec3(1.0f, 0.0f, 0.0f);
            v.bitangent = glm::vec3(0.0f, 1.0f, 0.0f);
            verts.push_back(v);
        }
        for (unsigned fi = 0; fi < mesh->mNumFaces; ++fi) {
            const aiFace& face = mesh->mFaces[fi];
            for (unsigned k = 0; k < face.mNumIndices; ++k)
                indices.push_back(base + face.mIndices[k]);
        }
    }
    if (verts.empty() || indices.empty()) {
        m_objModels[path] = nullptr;
        return false;
    }

    auto mesh = std::make_unique<GpuMesh>();
    if (!createBufferWithData(m_uploadManager, mesh->vertexBuffer,
                              VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, verts.data(),
                              verts.size() * sizeof(ModelVertex)) ||
        !createBufferWithData(m_uploadManager, mesh->indexBuffer,
                              VK_BUFFER_USAGE_INDEX_BUFFER_BIT, indices.data(),
                              indices.size() * sizeof(uint32_t))) {
        m_objModels[path] = nullptr;
        return false;
    }
    mesh->vertexCount = (uint32_t)verts.size();
    mesh->indexCount = (uint32_t)indices.size();
    m_objModels[path] = std::move(mesh);

    // 材质：取第一个有 diffuse 贴图的材质；没有则用黑色兜底
    VkDescriptorSet material = m_fallbackMaterial;
    if (scene->mNumMaterials > 0) {
        aiMaterial* mat = scene->mMaterials[0];
        aiString texPath;
        if (mat && aiGetMaterialTexture(mat, aiTextureType_DIFFUSE, 0, &texPath) == AI_SUCCESS) {
            std::string dir = path.substr(0, path.find_last_of('/'));
            std::string full = dir + "/" + std::string(texPath.C_Str());
            LoadedTexture2D* t = loadFileTexture("obj:" + full, full, VK_FILTER_NEAREST,
                                                 VK_SAMPLER_ADDRESS_MODE_REPEAT);
            if (t) material = t->material;
        }
    }
    m_objMaterials[path] = material;
    return true;
}

bool VkForwardRenderer::ensureItemModelGpu(const ItemDefinition& def) {
    bool ok = false;
    if (def.modelType == ItemModelType::CUSTOM_MODEL && !def.modelPath.empty()) {
        ok = ensureObjModelGpu(def.modelPath);
    } else if (def.isBlockItem() && blockItemHasValidTextures(def.blockType)) {
        ok = ensureBlockCubeGpu(def.blockType);
    } else if (!def.iconPath.empty() && def.iconTexture.valid()) {
        ok = ensureItemExtrudeGpu(def);
        if (ok) materialForIcon(def);
    }
    return ok;
}

bool VkForwardRenderer::ensureShadowCasterForItem(const ItemDefinition* def) {
    return def ? ensureItemModelGpu(*def) : false;
}

void VkForwardRenderer::buildSphereGpu() {
    if (m_sphereMesh.vertexBuffer.valid()) return;
    constexpr int kSeg = 32, kStacks = 16;
    std::vector<SphereVertex> vertices;
    std::vector<uint32_t> indices;
    vertices.reserve((kSeg + 1) * (kStacks + 1));
    const float PI = glm::pi<float>();
    for (int i = 0; i <= kStacks; ++i) {
        float v = (float)i / (float)kStacks;
        float phi = v * PI;
        for (int j = 0; j <= kSeg; ++j) {
            float u = (float)j / (float)kSeg;
            float theta = u * 2.0f * PI;
            glm::vec3 n(std::sin(phi) * std::cos(theta), std::cos(phi),
                        std::sin(phi) * std::sin(theta));
            vertices.push_back({ n, n });
        }
    }
    for (int i = 0; i < kStacks; ++i) {
        for (int j = 0; j < kSeg; ++j) {
            uint32_t a = (uint32_t)(i * (kSeg + 1) + j);
            uint32_t b = a + (uint32_t)(kSeg + 1);
            indices.push_back(a); indices.push_back(b); indices.push_back(a + 1);
            indices.push_back(a + 1); indices.push_back(b); indices.push_back(b + 1);
        }
    }
    if (createBufferWithData(m_uploadManager, m_sphereMesh.vertexBuffer,
                             VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, vertices.data(),
                             vertices.size() * sizeof(SphereVertex)) &&
        createBufferWithData(m_uploadManager, m_sphereMesh.indexBuffer,
                             VK_BUFFER_USAGE_INDEX_BUFFER_BIT, indices.data(),
                             indices.size() * sizeof(uint32_t))) {
        m_sphereMesh.vertexCount = (uint32_t)vertices.size();
        m_sphereMesh.indexCount = (uint32_t)indices.size();
    }
}

void VkForwardRenderer::buildOutlineGpu() {
    if (m_outlineMesh.vertexBuffer.valid()) return;
    std::vector<glm::vec3> verts = {
        {-0.5f, -0.5f,  0.5f}, { 0.5f, -0.5f,  0.5f},
        { 0.5f,  0.5f,  0.5f}, {-0.5f,  0.5f,  0.5f},
        {-0.5f, -0.5f, -0.5f}, { 0.5f, -0.5f, -0.5f},
        { 0.5f,  0.5f, -0.5f}, {-0.5f,  0.5f, -0.5f},
    };
    std::vector<uint32_t> idx = {
        0,1, 1,2, 2,3, 3,0,
        4,5, 5,6, 6,7, 7,4,
        0,4, 1,5, 2,6, 3,7,
    };
    if (createBufferWithData(m_uploadManager, m_outlineMesh.vertexBuffer,
                             VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, verts.data(),
                             verts.size() * sizeof(glm::vec3)) &&
        createBufferWithData(m_uploadManager, m_outlineMesh.indexBuffer,
                             VK_BUFFER_USAGE_INDEX_BUFFER_BIT, idx.data(),
                             idx.size() * sizeof(uint32_t))) {
        m_outlineMesh.vertexCount = (uint32_t)verts.size();
        m_outlineMesh.indexCount = (uint32_t)idx.size();
    }
}

// ============================================================================
// 每帧准备
// ============================================================================

void VkForwardRenderer::writeWorldUniforms(uint32_t slot, const FrameContext& ctx) {
    const RuntimeConfig& rc = RuntimeConfig::get();
    ForwardUniforms u{};
    u.view = ctx.view;
    u.projection = ctx.geoProj;
    u.viewProj = ctx.geoProj * ctx.view;
    u.cameraPos = glm::vec4(ctx.camPos, 1.0f);
    const glm::vec3 sunDir = glm::length(ctx.lightDir) > 1e-5f
        ? glm::normalize(ctx.lightDir) : glm::vec3(0.0f, -1.0f, 0.0f);
    u.sunDir = glm::vec4(sunDir, 0.0f);

    const float ambientWeight =
        rc.lightBudget * glm::mix(rc.ambientNight, rc.ambientDay, ctx.sunIntensity);
    const float sunWeight = rc.lightBudget * rc.sunStrength * ctx.sunIntensity;
    const glm::vec3 ambientColor =
        glm::mix(glm::vec3(0.64f, 0.73f, 1.00f), glm::vec3(1.0f, 1.0f, 1.0f), ctx.sunIntensity) *
        ambientWeight;
    u.sunAmbient = glm::vec4(ambientColor, 0.0f);
    u.sunDiffuse = glm::vec4(ctx.sunDiffuseColor * sunWeight, 0.0f);
    u.sunParams = glm::vec4(ctx.sunIntensity, (rc.shadowMode == 0 ? 1.0f : 0.0f), 0.0f, 0.0f);

    for (int i = 0; i < 4; ++i) {
        u.cascadeLightMatrix[i] = ctx.cascadeLightMatrix[i];
    }
    u.cascadeSplitView = glm::vec4(ctx.cascadeSplitView[0], ctx.cascadeSplitView[1],
                                   ctx.cascadeSplitView[2], ctx.cascadeSplitView[3]);
    u.cascadeWorldExtent = glm::vec4(ctx.cascadeWorldExtent[0], ctx.cascadeWorldExtent[1],
                                     ctx.cascadeWorldExtent[2], ctx.cascadeWorldExtent[3]);
    const int cc = glm::clamp(ctx.cascadeCount, 1, 4);
    // 关闭时域时冻结蓝噪声帧号，保证模型阴影确定性
    u.shadowParams = glm::vec4((float)ctx.blueNoiseSize,
                               ctx.temporal ? (float)ctx.frameIndex : 0.0f,
                               ctx.csmShadowSize, ctx.cascadeWorldExtent[cc - 1]);
    u.pcssParams = glm::vec4(ctx.shadowLightSize, (float)ctx.blockerSamples,
                             (float)ctx.filterSamples, (float)cc);

    if (m_worldUbo[slot].valid() && m_worldUbo[slot].mapped()) {
        std::memcpy(m_worldUbo[slot].mapped(), &u, sizeof(u));
        m_worldUbo[slot].flush(0, VK_WHOLE_SIZE);
    }
}

void VkForwardRenderer::writeHandUniforms(uint32_t slot, const FrameContext& ctx) {
    const RuntimeConfig& rc = RuntimeConfig::get();
    ForwardUniforms u{};
    u.view = ctx.handView;
    u.projection = ctx.handProj;
    u.viewProj = ctx.handProj * ctx.handView;
    u.cameraPos = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
    u.sunDir = glm::vec4(glm::normalize(glm::vec3(0.3f, -0.6f, -0.7f)), 0.0f);

    const float ambientWeight =
        rc.lightBudget * glm::mix(rc.ambientNight, rc.ambientDay, ctx.sunIntensity);
    const float sunWeight = rc.lightBudget * rc.sunStrength * ctx.sunIntensity;
    const glm::vec3 ambientColor =
        glm::mix(glm::vec3(0.64f, 0.73f, 1.00f), glm::vec3(1.0f, 1.0f, 1.0f), ctx.sunIntensity) *
        ambientWeight;
    u.sunAmbient = glm::vec4(ambientColor, 0.0f);
    u.sunDiffuse = glm::vec4(ctx.sunDiffuseColor * sunWeight, 0.0f);
    // 手在相机空间，不参与场景 CSM 阴影
    u.sunParams = glm::vec4(0.0f, 0.0f, 0.0f, 0.0f);
    for (int i = 0; i < 4; ++i) {
        u.cascadeLightMatrix[i] = glm::mat4(1.0f);
        u.cascadeSplitView[i] = 1e9f;
        u.cascadeWorldExtent[i] = 1.0f;
    }
    u.cascadeSplitView = glm::vec4(1e9f);
    u.cascadeWorldExtent = glm::vec4(1.0f);
    u.shadowParams = glm::vec4((float)ctx.blueNoiseSize, 0.0f, ctx.csmShadowSize, 1.0f);
    u.pcssParams = glm::vec4(ctx.shadowLightSize, 1.0f, 1.0f, 1.0f);
    if (m_handUbo[slot].valid() && m_handUbo[slot].mapped()) {
        std::memcpy(m_handUbo[slot].mapped(), &u, sizeof(u));
        m_handUbo[slot].flush(0, VK_WHOLE_SIZE);
    }
}

bool VkForwardRenderer::prepareFrame(const FrameContext& ctx) {
    if (!m_initialized) return false;
    m_prepared = PreparedFrame{};
    PreparedFrame& pf = m_prepared;
    pf.frameSlot = ctx.frameSlot;
    pf.valid = true;
    pf.hasSelectedBlock = ctx.hasSelectedBlock;
    pf.selectedBlockPos = ctx.selectedBlockPos;
    pf.worldTime = ctx.worldTime;
    pf.freezePulse = !ctx.temporal;
    pf.droppedItems = ctx.droppedItems;
    pf.blockArrayMaterial = m_blockArrayMaterial;
#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
    pf.testLights = ctx.testLights;
#endif

    ensurePlayerPartsGpu();
    buildSphereGpu();
    buildOutlineGpu();

    const RuntimeConfig& rc = RuntimeConfig::get();

    // ---- 本地玩家 ----
    if (ctx.player) {
        Player* p = ctx.player;
        PlayerModel* model = p->getModel();
        if (model) model->handConfig = HeldDisplayRegistry::instance().armConfig();
        pf.localShowModel = p->shouldRenderOwnModel();
        pf.localFoot = p->getModelFootPosition();
        pf.localPose = p->getPose();
        pf.localSkinMaterial = materialForSkinPath(p->getSkinPath());

        ItemStack* held = p->getSelectedStack();
        const ItemDefinition* heldDef = (held && !held->empty()) ? held->def : nullptr;
        pf.localHeldDef = heldDef;
        if (heldDef) ensureItemModelGpu(*heldDef);

        if (pf.localShowModel && pf.localSkinMaterial != VK_NULL_HANDLE) {
            pf.casters.push_back({ pf.localFoot, pf.localPose });
        }

        // 第一人称手臂 / 手持物
        pf.firstPersonActive = !p->isThirdPerson();
        if (pf.firstPersonActive) {
            pf.handCfg = HeldDisplayRegistry::instance().armConfig();
            if (model) {
                model->handConfig = pf.handCfg;
                pf.swing = model->advanceHandSwing(p->isLeftMousePressed(), ctx.deltaTime);
            }
            pf.holdingItem = (heldDef != nullptr);
            pf.heldDef = heldDef;
        }
    }

    // ---- 远程玩家 ----
    if (ctx.netManager && ctx.netManager->isConnected()) {
        const auto& players = ctx.netManager->getPlayers();
        const uint16_t localId = ctx.netManager->getLocalPlayerId();
        const double interpDelay = rc.netInterpDelay;
        for (const auto& kv : players) {
            const uint16_t id = kv.first;
            NetPlayer* player = kv.second.get();
            if (!player || id == localId) continue;

            glm::vec3 pos, vel;
            float yawDeg = 0.0f, pitchDeg = 0.0f;
            NetPlayer::InterpSample s;
            if (player->hasInterpData() &&
                player->sampleInterpolated(netNowSeconds() - interpDelay, s)) {
                pos = s.pos; yawDeg = s.yaw; pitchDeg = s.pitch; vel = s.vel;
            } else {
                pos = player->getRenderPosition();
                yawDeg = player->getRenderYaw();
                pitchDeg = player->getRenderPitch();
                vel = player->getRenderVelocity();
            }
            if (pos.x == 0.0f && pos.y == 0.0f && pos.z == 0.0f) continue;

            PlayerAnimator::Input in;
            in.horizontalVelocity = glm::vec3(vel.x, 0.0f, vel.z);
            in.onGround = player->isOnGround();
            in.crouching = player->isCrouching();
            in.running = player->isRunning();
            in.cameraYaw = yawDeg;
            in.cameraPitch = pitchDeg;
            player->animator.update(ctx.deltaTime, in);

            glm::vec3 footPos = pos;
            footPos.y -= PhysicsConstants::PLAYER_HEIGHT_STANDING * 0.5f;

            std::string path = SkinManager::instance().getSkinPath(player->skinName);
            if (path.empty()) path = "assets/model/player/wide/steve.png";

            RemoteDrawItem item;
            item.footPos = footPos;
            item.pose = player->animator.getPose();
            item.skinMaterial = materialForSkinPath(path);
            const std::string& heldId = player->getHeldItemId();
            if (!heldId.empty()) {
                const ItemDefinition* def = ItemRegistry::instance().get(heldId);
                if (def) {
                    item.heldDef = def;
                    ensureItemModelGpu(*def);
                }
            }
            if (item.skinMaterial != VK_NULL_HANDLE) {
                pf.casters.push_back({ footPos, item.pose });
            }
            pf.remotes.push_back(item);
        }
    }

    // ---- 掉落物：预构建网格 / 材质 ----
    if (ctx.droppedItems) {
        for (const DroppedItem& it : ctx.droppedItems->items()) {
            const ItemDefinition* def = it.stack.def;
            if (!def) continue;
            ensureItemModelGpu(*def);
        }
    }

    updateParticles(ctx);
    writeWorldUniforms(ctx.frameSlot, ctx);
    writeHandUniforms(ctx.frameSlot, ctx);
    return true;
}

// ============================================================================
// 绘制辅助
// ============================================================================

void VkForwardRenderer::pushModel(VkCommandBuffer cmd, const glm::mat4& model,
                                  const glm::vec4& p0, const glm::vec4& p1) {
    PushConstants pc{ model, p0, p1 };
    vkCmdPushConstants(cmd, m_fwdLayout.pipelineLayout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(pc), &pc);
}

void VkForwardRenderer::bindForwardSets(VkCommandBuffer cmd, uint32_t frameSlot,
                                        bool handContext, VkDescriptorSet material) {
    VkDescriptorSet set0 = handContext ? m_handSet0[frameSlot] : m_worldSet0[frameSlot];
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_fwdLayout.pipelineLayout,
                            0, 1, &set0, 0, nullptr);
    if (material != VK_NULL_HANDLE) {
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                m_fwdLayout.pipelineLayout, 1, 1, &material, 0, nullptr);
    }
    if (m_shadowSet != VK_NULL_HANDLE) {
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                m_fwdLayout.pipelineLayout, 2, 1, &m_shadowSet, 0, nullptr);
    }
}

glm::mat4 VkForwardRenderer::partModelMatrix(const PlayerPose& pose, const glm::vec3& worldPos,
                                             int part) const {
    glm::mat4 root(1.0f);
    root = glm::translate(root, worldPos + pose.rootOffset);
    root = glm::rotate(root, pose.bodyYaw, glm::vec3(0, 1, 0));

    const glm::vec3 hipPivot = glm::vec3(0.0f, 12.0f / 16.0f, 0.0f);
    glm::mat4 bodyTilt(1.0f);
    if (pose.bodyPitch != 0.0f) {
        bodyTilt = glm::translate(bodyTilt, hipPivot);
        bodyTilt = glm::rotate(bodyTilt, pose.bodyPitch, glm::vec3(1, 0, 0));
        bodyTilt = glm::translate(bodyTilt, -hipPivot);
    }

    const PlayerModel::PartData& pd = m_modelTemplate.part(part);
    glm::mat4 model = root * bodyTilt;
    model = glm::translate(model, pd.origin);

    glm::vec3 pv = pd.pivot;
    auto applyJointRotation = [&](float pitch, float roll, float yaw) {
        if (pitch == 0.0f && roll == 0.0f && yaw == 0.0f) return;
        model = glm::translate(model, pv);
        if (yaw != 0.0f)   model = glm::rotate(model, yaw,   glm::vec3(0, 1, 0));
        if (pitch != 0.0f) model = glm::rotate(model, pitch, glm::vec3(1, 0, 0));
        if (roll != 0.0f)  model = glm::rotate(model, roll,  glm::vec3(0, 0, 1));
        model = glm::translate(model, -pv);
    };
    switch (part) {
    case PlayerModel::HEAD:
        applyJointRotation(pose.headPitch, 0.0f, pose.headYaw);
        break;
    case PlayerModel::RIGHT_ARM:
        applyJointRotation(pose.rightArmPitch, pose.rightArmRoll, 0.0f);
        break;
    case PlayerModel::LEFT_ARM:
        applyJointRotation(pose.leftArmPitch, pose.leftArmRoll, 0.0f);
        break;
    case PlayerModel::RIGHT_LEG:
        applyJointRotation(pose.rightLegPitch, 0.0f, 0.0f);
        break;
    case PlayerModel::LEFT_LEG:
        applyJointRotation(pose.leftLegPitch, 0.0f, 0.0f);
        break;
    default:
        break;
    }
    return model;
}

void VkForwardRenderer::drawPlayerPosed(VkCommandBuffer cmd, VkPipeline pipeline,
                                        VkDescriptorSet skinMaterial,
                                        const glm::vec3& footPos, const PlayerPose& pose,
                                        uint32_t frameSlot, bool handContext) {
    if (pipeline == VK_NULL_HANDLE || skinMaterial == VK_NULL_HANDLE) return;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    bindForwardSets(cmd, frameSlot, handContext, skinMaterial);
    for (int i = 0; i < PlayerModel::PART_COUNT; ++i) {
        const GpuMesh& g = m_playerParts[i];
        if (!g.vertexBuffer.valid() || g.indexCount == 0) continue;
        glm::mat4 model = partModelMatrix(pose, footPos, i);
        pushModel(cmd, model);
        VkBuffer vb = g.vertexBuffer.buffer();
        VkDeviceSize off = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &off);
        vkCmdBindIndexBuffer(cmd, g.indexBuffer.buffer(), 0, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cmd, g.indexCount, 1, 0, 0, 0);
    }
}

void VkForwardRenderer::drawItemModel(VkCommandBuffer cmd, const ItemDefinition* def,
                                      const glm::mat4& model, uint32_t frameSlot,
                                      bool handContext) {
    if (!def) return;
    if (def->modelType == ItemModelType::CUSTOM_MODEL && !def->modelPath.empty()) {
        auto mit = m_objModels.find(def->modelPath);
        if (mit == m_objModels.end() || !mit->second) {
            ensureObjModelGpu(def->modelPath);
            mit = m_objModels.find(def->modelPath);
        }
        if (mit == m_objModels.end() || !mit->second) return;
        const GpuMesh& g = *mit->second;
        VkDescriptorSet material = m_fallbackMaterial;
        auto matIt = m_objMaterials.find(def->modelPath);
        if (matIt != m_objMaterials.end()) material = matIt->second;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          handContext ? m_modeHand : m_modeWorld);
        bindForwardSets(cmd, frameSlot, handContext, material);
        pushModel(cmd, model);
        VkBuffer vb = g.vertexBuffer.buffer();
        VkDeviceSize off = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &off);
        vkCmdBindIndexBuffer(cmd, g.indexBuffer.buffer(), 0, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cmd, g.indexCount, 1, 0, 0, 0);
    } else if (def->isBlockItem() && blockItemHasValidTextures(def->blockType)) {
        ensureBlockCubeGpu(def->blockType);
        auto it = m_blockCubes.find((int)def->blockType);
        if (it == m_blockCubes.end() || !it->second) return;
        const GpuMesh& g = *it->second;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          handContext ? m_blockItemHand : m_blockItemWorld);
        bindForwardSets(cmd, frameSlot, handContext, m_blockArrayMaterial);
        pushModel(cmd, model);
        VkBuffer vb = g.vertexBuffer.buffer();
        VkDeviceSize off = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &off);
        vkCmdDraw(cmd, g.vertexCount, 1, 0, 0);
    } else if (def->iconTexture.valid() && !def->iconPath.empty()) {
        ensureItemExtrudeGpu(*def);
        auto it = m_itemMeshes.find(def->id);
        if (it == m_itemMeshes.end() || !it->second) return;
        const GpuMesh& g = *it->second;
        VkDescriptorSet material = materialForIcon(*def);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          handContext ? m_itemHand : m_itemWorld);
        bindForwardSets(cmd, frameSlot, handContext, material);
        pushModel(cmd, model);
        VkBuffer vb = g.vertexBuffer.buffer();
        VkDeviceSize off = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &off);
        vkCmdBindIndexBuffer(cmd, g.indexBuffer.buffer(), 0, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cmd, g.indexCount, 1, 0, 0, 0);
    }
}

void VkForwardRenderer::drawHeldItem(VkCommandBuffer cmd, const ItemDefinition* def,
                                     const glm::mat4& model, uint32_t frameSlot,
                                     bool handContext) {
    drawItemModel(cmd, def, model, frameSlot, handContext);
}

void VkForwardRenderer::drawDroppedItems(VkCommandBuffer cmd, uint32_t frameSlot) {
    DroppedItemManager* items = m_prepared.droppedItems;
    if (!items || items->count() == 0) return;

    auto stackLayers = [](int count) {
        int n = 1;
        if (count > 1)  ++n;
        if (count > 15) ++n;
        if (count > 31) ++n;
        if (count > 47) ++n;
        return n;
    };
    auto layerOffset = [](int k) {
        float a = std::sin((float)k * 12.9898f) * 43758.5453f;
        float b = std::sin((float)k * 78.233f) * 12345.6789f;
        a -= std::floor(a); b -= std::floor(b);
        return glm::vec2(a - 0.5f, b - 0.5f);
    };

    for (const DroppedItem& it : items->items()) {
        const ItemDefinition* def = it.stack.def;
        if (!def) continue;
        float bob = 0.08f * std::sin(it.bob * 2.0f);
        int layers = stackLayers(it.stack.count);

        if (def->isBlockItem() && (m_blockArrayMaterial != VK_NULL_HANDLE) &&
            blockItemHasValidTextures(def->blockType)) {
            ensureBlockCubeGpu(def->blockType);
            auto cit = m_blockCubes.find((int)def->blockType);
            if (cit == m_blockCubes.end() || !cit->second) continue;
            for (int k = 0; k < layers; ++k) {
                glm::vec2 off = layerOffset(k);
                glm::vec3 local(off.x * 0.16f, k * 0.09f, off.y * 0.16f);
                glm::mat4 m(1.0f);
                m = glm::translate(m, it.pos + glm::vec3(0.0f, 0.22f + bob, 0.0f));
                m = glm::rotate(m, it.spin, glm::vec3(0.0f, 1.0f, 0.0f));
                m = glm::translate(m, local);
                m = glm::scale(m, glm::vec3(0.4f));
                drawItemModel(cmd, def, m, frameSlot, false);
            }
        } else {
            if (!def->iconTexture.valid() || def->iconPath.empty()) continue;
            ensureItemExtrudeGpu(*def);
            if (m_itemMeshes.find(def->id) == m_itemMeshes.end() ||
                !m_itemMeshes[def->id]) continue;
            for (int k = 0; k < layers; ++k) {
                glm::vec2 off = layerOffset(k);
                float zc = (layers > 1) ? ((float)k - (layers - 1) * 0.5f) : 0.0f;
                glm::vec3 local(off.x * 0.06f, off.y * 0.04f, zc * 0.12f);
                glm::mat4 m(1.0f);
                m = glm::translate(m, it.pos + glm::vec3(0.0f, 0.22f + bob, 0.0f));
                m = glm::rotate(m, it.spin, glm::vec3(0.0f, 1.0f, 0.0f));
                m = glm::translate(m, local);
                m = glm::scale(m, glm::vec3(0.5f));
                drawItemModel(cmd, def, m, frameSlot, false);
            }
        }
    }
}

// ============================================================================
// 录制
// ============================================================================

void VkForwardRenderer::recordWorldPass(VkCommandBuffer cmd, uint32_t frameSlot) {
    if (!m_prepared.valid) return;
    PreparedFrame& pf = m_prepared;

    // 1) 本机玩家模型（第三人称）+ 手持物
    if (pf.localShowModel && pf.localSkinMaterial != VK_NULL_HANDLE) {
        drawPlayerPosed(cmd, m_modeWorld, pf.localSkinMaterial, pf.localFoot, pf.localPose,
                        frameSlot, false);
        if (pf.localHeldDef) {
            const HeldItemDisplay& disp =
                HeldDisplayRegistry::instance().resolve(*pf.localHeldDef);
            glm::mat4 armMat = m_modelTemplate.rightHandMatrix(pf.localFoot, pf.localPose) *
                               disp.thirdPerson.matrix();
            drawHeldItem(cmd, pf.localHeldDef, armMat, frameSlot, false);
        }
    }

    // 2) 远程玩家模型 + 手持物
    for (const RemoteDrawItem& r : pf.remotes) {
        if (r.skinMaterial == VK_NULL_HANDLE) continue;
        drawPlayerPosed(cmd, m_modeWorld, r.skinMaterial, r.footPos, r.pose, frameSlot, false);
        if (r.heldDef) {
            const HeldItemDisplay& disp = HeldDisplayRegistry::instance().resolve(*r.heldDef);
            glm::mat4 armMat = m_modelTemplate.rightHandMatrix(r.footPos, r.pose) *
                               disp.thirdPerson.matrix();
            drawHeldItem(cmd, r.heldDef, armMat, frameSlot, false);
        }
    }

    // 3) 掉落物
    drawDroppedItems(cmd, frameSlot);

#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
    // 4) 测试灯光实体（自发光球写深度；点光 gizmo 半透明不写深度）
    if (pf.testLights && m_sphereMesh.vertexBuffer.valid() &&
        m_sphereMesh.indexCount > 0 && m_fallbackMaterial != VK_NULL_HANDLE) {
        const std::vector<TestLight>& lights = pf.testLights->lights();
        VkBuffer vb = m_sphereMesh.vertexBuffer.buffer();
        VkDeviceSize off = 0;
        VkBuffer ib = m_sphereMesh.indexBuffer.buffer();

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_testLightEmissive);
        bindForwardSets(cmd, frameSlot, false, m_fallbackMaterial);
        vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &off);
        vkCmdBindIndexBuffer(cmd, ib, 0, VK_INDEX_TYPE_UINT32);
        for (const TestLight& l : lights) {
            if (!l.enabled || l.kind != TestLightKind::EmissiveObject) continue;
            glm::mat4 model = glm::translate(glm::mat4(1.0f), l.position);
            model = glm::scale(model, glm::vec3(l.sphereRadius));
            pushModel(cmd, model, glm::vec4(l.color, l.intensity), glm::vec4(0.0f));
            vkCmdDrawIndexed(cmd, m_sphereMesh.indexCount, 1, 0, 0, 0);
        }

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_testLightGizmo);
        bindForwardSets(cmd, frameSlot, false, m_fallbackMaterial);
        vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &off);
        vkCmdBindIndexBuffer(cmd, ib, 0, VK_INDEX_TYPE_UINT32);
        for (const TestLight& l : lights) {
            if (!l.enabled || l.kind != TestLightKind::PointLight) continue;
            glm::mat4 model = glm::translate(glm::mat4(1.0f), l.position);
            model = glm::scale(model, glm::vec3(l.sphereRadius));
            pushModel(cmd, model, glm::vec4(l.color, l.intensity), glm::vec4(1.0f, 0.0f, 0.0f, 0.0f));
            vkCmdDrawIndexed(cmd, m_sphereMesh.indexCount, 1, 0, 0, 0);
        }
    }
#endif

    // 4.5) 粒子（半透明 billboard，深度测试开、不写深度）
    if (m_particlePipeline != VK_NULL_HANDLE && pf.particleVertexCount > 0 &&
        m_particleVb[frameSlot].valid()) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_particlePipeline);
        bindForwardSets(cmd, frameSlot, false, m_fallbackMaterial);
        pushModel(cmd, glm::mat4(1.0f));
        VkBuffer vb = m_particleVb[frameSlot].buffer();
        VkDeviceSize off = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &off);
        vkCmdDraw(cmd, pf.particleVertexCount, 1, 0, 0);
    }

    // 5) 选中方块描边（脉冲在 disable_temporal_effects 下冻结，保证测试确定性）
    if (pf.hasSelectedBlock && m_outlinePipeline != VK_NULL_HANDLE &&
        m_outlineMesh.vertexBuffer.valid() && m_outlineMesh.indexCount > 0) {
        const bool enablePulse = !pf.freezePulse;
        glm::mat4 model = glm::translate(glm::mat4(1.0f),
                                         glm::vec3(pf.selectedBlockPos) + glm::vec3(0.5f));
        model = glm::scale(model, glm::vec3(1.0f));
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_outlinePipeline);
        bindForwardSets(cmd, frameSlot, false, m_fallbackMaterial);
        pushModel(cmd, model, glm::vec4(10.0f, 10.0f, 10.0f, 0.0f),
                  glm::vec4(pf.worldTime, 2.0f, 0.15f, enablePulse ? 1.0f : 0.0f));
        VkBuffer vb = m_outlineMesh.vertexBuffer.buffer();
        VkDeviceSize off = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &off);
        vkCmdBindIndexBuffer(cmd, m_outlineMesh.indexBuffer.buffer(), 0, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cmd, m_outlineMesh.indexCount, 1, 0, 0, 0);
    }
}

void VkForwardRenderer::recordFirstPersonPass(VkCommandBuffer cmd, uint32_t frameSlot) {
    if (!m_prepared.valid || !m_prepared.firstPersonActive) return;
    PreparedFrame& pf = m_prepared;

    if (pf.holdingItem && pf.heldDef) {
        glm::mat4 swingMat(1.0f);
        swingMat = glm::translate(swingMat, glm::vec3(0.0f, pf.swing.lift, 0.0f));
        swingMat = glm::rotate(swingMat, pf.swing.pitch, glm::vec3(1, 0, 0));
        swingMat = glm::rotate(swingMat, pf.swing.roll, glm::vec3(0, 0, 1));
        const HeldItemDisplay& disp = HeldDisplayRegistry::instance().resolve(*pf.heldDef);
        glm::mat4 handMat = swingMat * disp.firstPerson.matrix();
        drawHeldItem(cmd, pf.heldDef, handMat, frameSlot, true);
        return;
    }

    // 空手：画第一人称右臂
    const GpuMesh& arm = m_playerParts[PlayerModel::RIGHT_ARM];
    if (!arm.vertexBuffer.valid() || arm.indexCount == 0 || pf.localSkinMaterial == VK_NULL_HANDLE) {
        return;
    }
    const FirstPersonHandConfig& c = pf.handCfg;
    glm::mat4 m(1.0f);
    m = glm::translate(m, c.offset + glm::vec3(0.0f, pf.swing.lift, 0.0f));
    m = glm::rotate(m, glm::radians(c.roll) + pf.swing.roll, glm::vec3(0, 0, 1));
    m = glm::rotate(m, glm::radians(c.yaw), glm::vec3(0, 1, 0));
    m = glm::rotate(m, glm::radians(c.pitch) + pf.swing.pitch, glm::vec3(1, 0, 0));
    m = glm::scale(m, glm::vec3(c.scale));

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_modeHand);
    bindForwardSets(cmd, frameSlot, true, pf.localSkinMaterial);
    pushModel(cmd, m);
    VkBuffer vb = arm.vertexBuffer.buffer();
    VkDeviceSize off = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &off);
    vkCmdBindIndexBuffer(cmd, arm.indexBuffer.buffer(), 0, VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(cmd, arm.indexCount, 1, 0, 0, 0);
}

void VkForwardRenderer::recordShadowDepth(VkCommandBuffer cmd, const glm::mat4& lightVP) {
    if (!m_prepared.valid || m_prepared.casters.empty() || m_modelDepthPipeline == VK_NULL_HANDLE)
        return;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_modelDepthPipeline);
    for (const CasterData& c : m_prepared.casters) {
        for (int i = 0; i < PlayerModel::PART_COUNT; ++i) {
            const GpuMesh& g = m_playerParts[i];
            if (!g.vertexBuffer.valid() || g.indexCount == 0) continue;
            glm::mat4 model = partModelMatrix(c.pose, c.footPos, i);
            PushConstants pc{ lightVP * model, glm::vec4(0.0f), glm::vec4(0.0f) };
            vkCmdPushConstants(cmd, m_depthLayout.pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT,
                               0, sizeof(pc), &pc);
            VkBuffer vb = g.vertexBuffer.buffer();
            VkDeviceSize off = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &off);
            vkCmdBindIndexBuffer(cmd, g.indexBuffer.buffer(), 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cmd, g.indexCount, 1, 0, 0, 0);
        }
    }
}

uint64_t VkForwardRenderer::getShadowCasterSignature() const {
    uint64_t h = 1469598103934665603ull;
    if (!m_prepared.valid) return h;
    auto mix = [&h](const void* data, size_t bytes) {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < bytes; ++i) {
            h ^= p[i];
            h *= 1099511628211ull;
        }
    };
    for (const CasterData& c : m_prepared.casters) {
        mix(&c.footPos, sizeof(c.footPos));
        mix(&c.pose, sizeof(c.pose));
    }
    return h;
}

void VkForwardRenderer::getShadowCasterBounds(std::vector<glm::vec3>& mins,
                                              std::vector<glm::vec3>& maxs) const {
    mins.clear();
    maxs.clear();
    if (!m_prepared.valid) return;
    for (const CasterData& c : m_prepared.casters) {
        glm::vec3 lo = c.footPos - glm::vec3(0.4f, 0.0f, 0.4f);
        glm::vec3 hi = c.footPos + glm::vec3(0.4f, PhysicsConstants::PLAYER_HEIGHT_STANDING + 0.1f, 0.4f);
        mins.push_back(lo);
        maxs.push_back(hi);
    }
}

void VkForwardRenderer::toggleWeather() {
    if (!m_weatherActive) {
        m_weatherActive = true;
        m_weatherAccum = 0.0f;
    } else {
        m_weatherActive = false;
        m_particles.clear();
    }
}

int VkForwardRenderer::getParticleCount() const {
    int n = 0;
    for (const CpuParticle& p : m_particles) if (p.active) ++n;
    return n;
}

void VkForwardRenderer::emitBlockDebris(const glm::vec3& blockPosition, BlockType blockType,
                                        int count) {
    if (count <= 0) return;
    if (m_particles.size() + (size_t)count > 4096) {
        count = (int)(4096 - std::min<size_t>(m_particles.size(), 4096));
    }
    std::uniform_real_distribution<float> dist01(0.0f, 1.0f);
    glm::vec4 cStart(0.8f, 0.8f, 0.8f, 1.0f), cEnd(0.4f, 0.4f, 0.4f, 0.0f);
    switch (blockType) {
    case BLOCK_STONE: cStart = {0.5f,0.5f,0.5f,1.0f}; cEnd = {0.3f,0.3f,0.3f,0.0f}; break;
    case BLOCK_DIRT:  cStart = {0.4f,0.3f,0.2f,1.0f}; cEnd = {0.2f,0.15f,0.1f,0.0f}; break;
    case BLOCK_GRASS: cStart = {0.2f,0.6f,0.3f,1.0f}; cEnd = {0.1f,0.3f,0.15f,0.0f}; break;
    default: break;
    }
    for (int i = 0; i < count; ++i) {
        CpuParticle p;
        p.pos = blockPosition + glm::vec3(dist01(m_rng) - 0.5f, dist01(m_rng) - 0.5f,
                                          dist01(m_rng) - 0.5f);
        p.vel = glm::vec3(-2.0f + 4.0f * dist01(m_rng), 2.0f + 3.0f * dist01(m_rng),
                          -2.0f + 4.0f * dist01(m_rng));
        p.gravity = glm::vec3(0.0f, -9.8f, 0.0f);
        p.colorStart = cStart;
        p.colorEnd = cEnd;
        p.sizeStart = 0.08f;
        p.sizeEnd = 0.04f;
        p.age = 0.0f;
        p.life = 1.5f + 1.5f * dist01(m_rng);
        p.active = true;
        m_particles.push_back(p);
    }
}

void VkForwardRenderer::updateParticles(const FrameContext& ctx) {
    const float dt = glm::clamp(ctx.deltaTime, 0.0f, 0.1f);
    std::uniform_real_distribution<float> dist01(0.0f, 1.0f);

    if (m_weatherActive) {
        const float spawnRate = 500.0f;
        m_weatherAccum += dt * spawnRate;
        int spawn = (int)m_weatherAccum;
        m_weatherAccum -= (float)spawn;
        if (spawn > 64) spawn = 64;
        for (int i = 0; i < spawn && m_particles.size() < 3500; ++i) {
            CpuParticle p;
            p.pos = glm::vec3(ctx.camPos.x + (dist01(m_rng) - 0.5f) * 48.0f,
                              ctx.camPos.y + 4.0f + dist01(m_rng) * 20.0f,
                              ctx.camPos.z + (dist01(m_rng) - 0.5f) * 48.0f);
            p.vel = glm::vec3(-0.2f + 0.4f * dist01(m_rng),
                              -1.5f + 1.0f * dist01(m_rng),
                              -0.2f + 0.4f * dist01(m_rng));
            p.gravity = glm::vec3(0.0f, -1.0f, 0.0f);
            p.colorStart = glm::vec4(1.0f, 1.0f, 1.0f, 0.8f);
            p.colorEnd = glm::vec4(1.0f, 1.0f, 1.0f, 0.2f);
            p.sizeStart = 0.08f;
            p.sizeEnd = 0.04f;
            p.age = 0.0f;
            p.life = 8.0f + 7.0f * dist01(m_rng);
            p.active = true;
            m_particles.push_back(p);
        }
    }

    for (CpuParticle& p : m_particles) {
        if (!p.active) continue;
        p.age += dt;
        if (p.age >= p.life) { p.active = false; continue; }
        p.vel += p.gravity * dt;
        p.pos += p.vel * dt;
    }
    m_particles.erase(std::remove_if(m_particles.begin(), m_particles.end(),
                                     [](const CpuParticle& p) { return !p.active; }),
                      m_particles.end());

    // 生成 billboard 顶点（相机 right/up 来自 view 旋转矩阵的行）
    const glm::vec3 right(ctx.view[0][0], ctx.view[1][0], ctx.view[2][0]);
    const glm::vec3 up(ctx.view[0][1], ctx.view[1][1], ctx.view[2][1]);
    std::vector<ParticleVertex> verts;
    verts.reserve(m_particles.size() * 6);
    static const glm::vec2 kCorners[6] = {
        {-0.5f, 0.5f}, {-0.5f, -0.5f}, {0.5f, -0.5f},
        {-0.5f, 0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f},
    };
    for (const CpuParticle& p : m_particles) {
        const float lf = glm::clamp(1.0f - p.age / p.life, 0.0f, 1.0f);
        glm::vec4 color = glm::mix(p.colorEnd, p.colorStart, lf);
        const float size = glm::mix(p.sizeEnd, p.sizeStart, lf);
        const float fadeIn = glm::smoothstep(0.0f, 0.2f, lf);
        const float t = glm::clamp((lf - 1.0f) / (0.8f - 1.0f), 0.0f, 1.0f);
        const float fadeOut = t * t * (3.0f - 2.0f * t);
        color.a *= fadeIn * fadeOut;
        for (int k = 0; k < 6; ++k) {
            ParticleVertex v;
            v.pos = p.pos + right * (kCorners[k].x * size) + up * (kCorners[k].y * size);
            v.color = color;
            verts.push_back(v);
        }
    }

    const uint32_t slot = ctx.frameSlot;
    const uint32_t vertexCount = (uint32_t)verts.size();
    const VkDeviceSize bytes = (VkDeviceSize)vertexCount * sizeof(ParticleVertex);
    if (vertexCount > 0) {
        if (!m_particleVb[slot].valid() || m_particleVb[slot].size() < bytes) {
            m_particleVb[slot].destroy();
            const VkDeviceSize cap = std::max<VkDeviceSize>(bytes, bytes * 2);
            std::string err;
            if (!m_particleVb[slot].create(cap, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &err,
                                           VMA_MEMORY_USAGE_AUTO,
                                           VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                               VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                           true)) {
                std::cerr << "[VkForwardRenderer] 粒子缓冲创建失败: " << err << std::endl;
                m_prepared.particleVertexCount = 0;
                return;
            }
        }
        if (m_particleVb[slot].mapped()) {
            std::memcpy(m_particleVb[slot].mapped(), verts.data(), (size_t)bytes);
            m_particleVb[slot].flush(0, VK_WHOLE_SIZE);
        }
    }
    m_particleVbCount[slot] = vertexCount;
    m_prepared.particleVertexCount = vertexCount;
}

bool VkForwardRenderer::generateBlockIcons(std::string* err) {
    if (!m_uploadManager || m_blockItemIcon == VK_NULL_HANDLE ||
        m_blockArrayMaterial == VK_NULL_HANDLE) {
        return false;
    }
    constexpr int ICON = 96;
    GpuImage color, depth;
    if (!color.create(VK_FORMAT_R8G8B8A8_UNORM, VkExtent2D{ ICON, ICON },
                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0,
                      VK_IMAGE_LAYOUT_UNDEFINED, true, err)) {
        return false;
    }
    if (!depth.create(VK_FORMAT_D32_SFLOAT, VkExtent2D{ ICON, ICON },
                      VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                      VK_IMAGE_ASPECT_DEPTH_BIT, 1, 1, 0,
                      VK_IMAGE_LAYOUT_UNDEFINED, true, err)) {
        color.destroy();
        return false;
    }
    GpuBuffer readback;
    const VkDeviceSize bytes = (VkDeviceSize)ICON * ICON * 4;
    if (!readback.create(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, err,
                         VMA_MEMORY_USAGE_AUTO,
                         VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
                             VMA_ALLOCATION_CREATE_MAPPED_BIT,
                         true)) {
        color.destroy();
        depth.destroy();
        return false;
    }

    // 等距投影 + 旋转（与 GL generateBlockIcons 相同摆位；Vulkan 行 0 为顶部）
    const glm::mat4 proj = glm::orthoRH_ZO(-0.72f, 0.72f, 0.72f, -0.72f, -4.0f, 4.0f);
    const glm::mat4 rot =
        glm::rotate(glm::mat4(1.0f), glm::radians(30.0f), glm::vec3(1, 0, 0)) *
        glm::rotate(glm::mat4(1.0f), glm::radians(-45.0f), glm::vec3(0, 1, 0));

    ForwardUniforms u{};
    u.view = glm::mat4(1.0f);
    u.projection = proj;
    u.viewProj = proj;
    u.cameraPos = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
    u.sunDir = glm::vec4(glm::normalize(glm::vec3(-0.4f, -0.9f, -0.3f)), 0.0f);
    if (m_worldUbo[0].valid() && m_worldUbo[0].mapped()) {
        std::memcpy(m_worldUbo[0].mapped(), &u, sizeof(u));
        m_worldUbo[0].flush(0, VK_WHOLE_SIZE);
    }

    ItemRegistry::instance().forEachMutable([&](ItemDefinition& def) {
        if (!def.isBlockItem() || !blockItemHasValidTextures(def.blockType)) return;
        if (!ensureBlockCubeGpu(def.blockType)) return;
        auto it = m_blockCubes.find((int)def.blockType);
        if (it == m_blockCubes.end() || !it->second) return;
        const GpuMesh& cube = *it->second;

        const bool rendered = m_uploadManager->immediateSubmit([&](VkCommandBuffer cmd) {
            cmdImageBarrier(cmd, color.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            cmdImageBarrier(cmd, depth.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT);

            VkRenderingAttachmentInfo ca{};
            ca.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            ca.imageView = color.view();
            ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            ca.clearValue.color.float32[3] = 0.0f;
            VkRenderingAttachmentInfo da{};
            da.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            da.imageView = depth.view();
            da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
            da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            da.clearValue.depthStencil.depth = 1.0f;

            VkRenderingInfo ri{};
            ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
            ri.renderArea.offset = { 0, 0 };
            ri.renderArea.extent = { ICON, ICON };
            ri.layerCount = 1;
            ri.colorAttachmentCount = 1;
            ri.pColorAttachments = &ca;
            ri.pDepthAttachment = &da;
            vkCmdBeginRendering(cmd, &ri);

            VkViewport vp{};
            vp.width = (float)ICON;
            vp.height = (float)ICON;
            vp.maxDepth = 1.0f;
            vkCmdSetViewport(cmd, 0, 1, &vp);
            VkRect2D sc{};
            sc.extent = { ICON, ICON };
            vkCmdSetScissor(cmd, 0, 1, &sc);

            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_blockItemIcon);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                    m_fwdLayout.pipelineLayout, 0, 1, &m_worldSet0[0], 0, nullptr);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                    m_fwdLayout.pipelineLayout, 1, 1, &m_blockArrayMaterial,
                                    0, nullptr);
            if (m_shadowSet != VK_NULL_HANDLE) {
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                        m_fwdLayout.pipelineLayout, 2, 1, &m_shadowSet,
                                        0, nullptr);
            }
            PushConstants pc{ rot, glm::vec4(0.0f), glm::vec4(0.0f) };
            vkCmdPushConstants(cmd, m_fwdLayout.pipelineLayout,
                               VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof(pc), &pc);
            VkBuffer vb = cube.vertexBuffer.buffer();
            VkDeviceSize off = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &off);
            vkCmdDraw(cmd, cube.vertexCount, 1, 0, 0);
            vkCmdEndRendering(cmd);

            cmdImageBarrier(cmd, color.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            VkBufferImageCopy region{};
            region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            region.imageSubresource.layerCount = 1;
            region.imageExtent = { ICON, ICON, 1 };
            vkCmdCopyImageToBuffer(cmd, color.image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   readback.buffer(), 1, &region);
            cmdBufferBarrier(cmd, readback.buffer(), 0, VK_WHOLE_SIZE,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        }, err);
        if (!rendered) return;

        readback.invalidate(0, VK_WHOLE_SIZE);
        const void* pixels = readback.mapped();
        if (!pixels) return;
        const std::string texName = "guiicon_" + def.id;
        TextureHandle h = VkTextureMgr::instance().registerTexture2DFromRGBA(
            texName, ICON, ICON, pixels, false);
        if (h.valid()) def.guiIconTexture = h;
    });

    color.destroy();
    depth.destroy();
    readback.destroy();
    return true;
}

} // namespace render::vk
