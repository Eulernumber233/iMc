#include "VkVirtualShadowMap.h"
#include "../VkContext.h"
#include "../util/VkUtils.h"
#include "../util/VkDebugLabels.h"
#include "../../../RuntimeConfig.h"
#include "../../../debug/Profiler.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace render::vk {
namespace {

constexpr float kLevelPad      = 50.0f;  // 沿光向包住 caster 的余量
constexpr int   kPageExpansion = 2;      // 视锥页集合外扩（caster 余量）
constexpr int   kMarkStride    = 1;      // 标记抽稀步长（先用 1 验证正确性）
constexpr float kBlendBand     = 8.0f;   // 层切换过渡带（米）
constexpr float kPageSlideDeadZonePages = 0.25f;
constexpr int   kBlueNoiseSize = 64;     // 与 VkAoPass / VkShadowPass 一致

// 页网格吸附必须容忍浮点误差（见 GL 版同样注释）
inline float snapToPageGrid(float v, float pageWorld) {
    return std::floor(v / pageWorld + 1e-3f) * pageWorld;
}

void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

} // namespace

VkVirtualShadowMap::~VkVirtualShadowMap() {
    shutdown();
}

// ============================================================================
// 初始化 / 销毁
// ============================================================================

bool VkVirtualShadowMap::initialize(VkUploadManager* uploadManager, VkExtent2D extent,
                                    VkImageView blueNoiseView, VkSampler blueNoiseSampler,
                                    std::string* err) {
    if (m_initialized) return true;
    if (!isContextInitialized()) {
        setError(err, "VkVirtualShadowMap::initialize: Vulkan 上下文未初始化");
        return false;
    }
    if (!uploadManager || !uploadManager->isInitialized()) {
        setError(err, "VkVirtualShadowMap::initialize: 上传管理器未初始化");
        return false;
    }
    if (blueNoiseView == VK_NULL_HANDLE || blueNoiseSampler == VK_NULL_HANDLE) {
        setError(err, "VkVirtualShadowMap::initialize: 蓝噪声纹理尚未就绪");
        return false;
    }
    m_uploadManager = uploadManager;
    m_blueNoiseView = blueNoiseView;
    m_blueNoiseSampler = blueNoiseSampler;
    m_extent = extent;

    m_resourcesDirty = true;
    m_staticFrameValid = false;
    m_staticSkipFrames = 0;
    m_matricesReady = false;
    m_tableVersion = 1;
    m_frameDispatchMark = false;
    m_frameHasDirtyPages = false;

    do {
        if (!createShadersAndLayouts(err)) break;
        if (!createSamplers(err)) break;

        m_allocator.init(device(), 32,
                         { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0.25f },
                           { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0.5f },
                           { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0.5f } });

        if (!createSlotResources(err)) break;
        if (!createScreenTargets(err)) break;
        if (!createPipelines(err)) break;
        if (!ensureResources()) {
            setError(err, "VkVirtualShadowMap: 创建默认 VSM 资源失败");
            break;
        }

        setObjectName(device(), VK_OBJECT_TYPE_PIPELINE, (uint64_t)m_markPipeline,
                      "Pipeline_VsmPageMark");
        setObjectName(device(), VK_OBJECT_TYPE_PIPELINE, (uint64_t)m_depthPipeline,
                      "Pipeline_VsmPageDepth");
        setObjectName(device(), VK_OBJECT_TYPE_PIPELINE, (uint64_t)m_visPipeline,
                      "Pipeline_VsmVisibility");

        m_initialized = true;
        std::cout << "[Vulkan] VkVirtualShadowMap 初始化完成（GPU 页标记 + 逐页深度 + PCSS 可见度）"
                  << std::endl;
        return true;
    } while (false);

    shutdown();
    return false;
}

void VkVirtualShadowMap::shutdown() {
    destroyPipelines();
    if (isContextInitialized()) {
        vkDeviceWaitIdle(device());
        destroyScreenTargets();
        destroySlotResources();
        destroyConfigResources();
        m_allocator.destroy();
        if (m_nearestSampler != VK_NULL_HANDLE) {
            vkDestroySampler(device(), m_nearestSampler, nullptr);
        }
        if (m_poolSampler != VK_NULL_HANDLE) {
            vkDestroySampler(device(), m_poolSampler, nullptr);
        }
        m_markLayout.destroy(device());
        m_depthLayout.destroy(device());
        m_visLayout.destroy(device());
    } else {
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            SlotData& s = m_slots[slot];
            s.markUbo = GpuBuffer{};
            s.visUbo = GpuBuffer{};
            s.pageTableSSBO = GpuBuffer{};
            s.requestSSBO = GpuBuffer{};
            s.markReadback = GpuBuffer{};
            s.indirect = GpuBuffer{};
            s.sectionBases = GpuBuffer{};
            s.visHalf = GpuImage{};
        }
        m_poolTex = GpuImage{};
    }
    m_markShader.destroy();
    m_depthVert.destroy();
    m_depthFrag.destroy();
    m_fsVert.destroy();
    m_visFrag.destroy();

    m_nearestSampler = VK_NULL_HANDLE;
    m_poolSampler = VK_NULL_HANDLE;
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        SlotData& s = m_slots[slot];
        s.descCacheValid = false;
        s.markSet0 = VK_NULL_HANDLE;
        s.markSet1 = VK_NULL_HANDLE;
        s.visSet0 = VK_NULL_HANDLE;
        s.visSet1 = VK_NULL_HANDLE;
        s.depthSet = VK_NULL_HANDLE;
        s.depthView = VK_NULL_HANDLE;
        s.normalView = VK_NULL_HANDLE;
        s.uploadedTableVersion = 0;
        s.markPending = false;
        for (int i = 0; i < kMaxLevels; ++i) {
            s.markBasePageX[i] = 0;
            s.markBasePageY[i] = 0;
        }
    }
    m_markPipeline = VK_NULL_HANDLE;
    m_depthPipeline = VK_NULL_HANDLE;
    m_visPipeline = VK_NULL_HANDLE;
    m_allocator = DescriptorAllocator{};
    m_uploadManager = nullptr;
    m_extent = { 0, 0 };
    m_blueNoiseView = VK_NULL_HANDLE;
    m_blueNoiseSampler = VK_NULL_HANDLE;

    for (int i = 0; i < kMaxLevels; ++i) m_levels[i] = LevelState{};
    m_poolTex = GpuImage{};
    m_pageTableCPU.clear();
    m_requestRaw.clear();
    m_markMask.clear();
    m_freePhys.clear();
    m_pageCmds.clear();
    m_pageBases.clear();
    m_casters.clear();
    m_dynamicCasterBounds.clear();
    m_prevDynBounds.clear();
    m_extraCasterDraw = nullptr;
    m_matricesReady = false;
    m_tableNeedsUpload = true;
    m_tableVersion = 1;
    m_frameCounter = 0;
    m_resourcesDirty = true;
    m_stats = Stats{};
    m_frameDispatchMark = false;
    m_frameHasDirtyPages = false;
    m_staticFrameValid = false;
    m_staticSkipFrames = 0;
    m_lastCamPos = glm::vec3(1e30f);
    m_lastLightDir = glm::vec3(0.0f);
    m_lastView = glm::mat4(1.0f);
    m_initialized = false;
}

bool VkVirtualShadowMap::createShadersAndLayouts(std::string* err) {
    if (!m_markShader.init(device(), "shader/spv/passes/vsm_mark.comp.spv",
                           VK_SHADER_STAGE_COMPUTE_BIT, err)) return false;
    if (!m_depthVert.init(device(), "shader/spv/passes/vsm_depth.vert.spv",
                          VK_SHADER_STAGE_VERTEX_BIT, err)) return false;
    if (!m_depthFrag.init(device(), "shader/spv/passes/vsm_depth.frag.spv",
                          VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;
    if (!m_fsVert.init(device(), "shader/spv/passes/hbao.vert.spv",
                       VK_SHADER_STAGE_VERTEX_BIT, err)) return false;
    if (!m_visFrag.init(device(), "shader/spv/passes/vsm_visibility.frag.spv",
                        VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;

    if (!buildReflectedLayout(device(), { &m_markShader }, &m_markLayout, err)) return false;
    if (!buildReflectedLayout(device(), { &m_depthVert, &m_depthFrag }, &m_depthLayout, err))
        return false;
    if (!buildReflectedLayout(device(), { &m_fsVert, &m_visFrag }, &m_visLayout, err))
        return false;

    if (m_markLayout.setLayouts.size() < 2) {
        setError(err, "VSM 页标记着色器反射出的 set 数量不足（需要 set 0 与 set 1）");
        return false;
    }
    if (m_depthLayout.setLayouts.size() < 4 ||
        m_depthLayout.setLayouts[3] == VK_NULL_HANDLE) {
        setError(err, "VSM 页深度着色器反射出的 set 数量不足（需要 set 3）");
        return false;
    }
    if (m_visLayout.setLayouts.size() < 2) {
        setError(err, "VSM 可见度着色器反射出的 set 数量不足（需要 set 0 与 set 1）");
        return false;
    }
    return true;
}

bool VkVirtualShadowMap::createSamplers(std::string* err) {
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

    // 页池采样：与 GL 一致 LINEAR + CLAMP_TO_BORDER（边界值 1.0 = 最远/无遮挡）
    SamplerDesc pool = nearest;
    pool.magFilter = VK_FILTER_LINEAR;
    pool.minFilter = VK_FILTER_LINEAR;
    pool.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    pool.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    pool.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    pool.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    m_poolSampler = createSampler(pool, err);
    return m_poolSampler != VK_NULL_HANDLE;
}

bool VkVirtualShadowMap::createPipelines(std::string* err) {
    destroyPipelines();

    // ---- GPU 页标记 compute ----
    m_markPipeline = createComputePipeline(device(), m_markLayout.pipelineLayout, m_markShader,
                                           VK_NULL_HANDLE, err);
    if (m_markPipeline == VK_NULL_HANDLE) {
        destroyPipelines();
        return false;
    }

    // ---- 页深度渲染管线（无颜色附件，仅深度；push constant = mat4 + sectionBaseOffset）----
    {
        GraphicsPipelineDesc desc;
        desc.layout = m_depthLayout.pipelineLayout;
        desc.shaders = { &m_depthVert, &m_depthFrag };
        desc.colorFormats.clear();
        desc.depthFormat = VK_FORMAT_D32_SFLOAT;

        VkVertexInputBindingDescription bindings[2]{};
        bindings[0].binding = 0;
        bindings[0].stride = 32; // 与 VkChunkRenderer::ChunkFaceVertex 一致
        bindings[0].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        bindings[1].binding = 1;
        bindings[1].stride = 8;  // sizeof(InstanceData)
        bindings[1].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
        desc.vertexBindings.assign(bindings, bindings + 2);

        VkVertexInputAttributeDescription attrs[3]{};
        attrs[0].location = 0;
        attrs[0].binding = 0;
        attrs[0].format = VK_FORMAT_R32G32B32_SFLOAT;
        attrs[0].offset = 0;
        attrs[1].location = 5;
        attrs[1].binding = 1;
        attrs[1].format = VK_FORMAT_R32_UINT;
        attrs[1].offset = 0; // InstanceData.packed
        attrs[2].location = 7;
        attrs[2].binding = 1;
        attrs[2].format = VK_FORMAT_R16_UINT;
        attrs[2].offset = 4; // InstanceData.blockType
        desc.vertexAttributes.assign(attrs, attrs + 3);

        desc.cullMode = VK_CULL_MODE_BACK_BIT;
        // 光空间矩阵由 glm::lookAt / orthoRH_ZO 构造（不含相机投影 Y 翻转），
        // 与 CSM 深度管线一致：受光面表现为 CW 正面。
        desc.frontFace = VK_FRONT_FACE_CLOCKWISE;
        desc.depthTestEnable = true;
        desc.depthWriteEnable = true;
        desc.depthCompareOp = VK_COMPARE_OP_LESS;

        m_depthPipeline = createGraphicsPipeline(device(), desc, VK_NULL_HANDLE, err);
        if (m_depthPipeline == VK_NULL_HANDLE) {
            destroyPipelines();
            return false;
        }
    }

    // ---- 可见度全屏管线（输出 R8）----
    {
        GraphicsPipelineDesc desc;
        desc.layout = m_visLayout.pipelineLayout;
        desc.shaders = { &m_fsVert, &m_visFrag };
        desc.colorFormats = { VK_FORMAT_R8_UNORM };
        desc.depthFormat = VK_FORMAT_UNDEFINED;
        desc.cullMode = VK_CULL_MODE_NONE;
        desc.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        desc.depthTestEnable = false;
        desc.depthWriteEnable = false;
        desc.depthCompareOp = VK_COMPARE_OP_ALWAYS;

        m_visPipeline = createGraphicsPipeline(device(), desc, VK_NULL_HANDLE, err);
        if (m_visPipeline == VK_NULL_HANDLE) {
            destroyPipelines();
            return false;
        }
    }
    return true;
}

void VkVirtualShadowMap::destroyPipelines() {
    if (isContextInitialized()) {
        if (m_markPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device(), m_markPipeline, nullptr);
        if (m_depthPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device(), m_depthPipeline, nullptr);
        if (m_visPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device(), m_visPipeline, nullptr);
    }
    m_markPipeline = VK_NULL_HANDLE;
    m_depthPipeline = VK_NULL_HANDLE;
    m_visPipeline = VK_NULL_HANDLE;
}

bool VkVirtualShadowMap::createSlotResources(std::string* err) {
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        SlotData& s = m_slots[slot];
        if (!s.markUbo.create(sizeof(MarkUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, err,
                              VMA_MEMORY_USAGE_AUTO,
                              VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                  VMA_ALLOCATION_CREATE_MAPPED_BIT,
                              true) ||
            !s.visUbo.create(sizeof(VsmVisUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, err,
                             VMA_MEMORY_USAGE_AUTO,
                             VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                 VMA_ALLOCATION_CREATE_MAPPED_BIT,
                             true)) {
            setError(err, "VkVirtualShadowMap: 创建参数 UBO 失败");
            return false;
        }
        if (!ensureHostBuffer(s.indirect, 256, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, err) ||
            !ensureHostBuffer(s.sectionBases, 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, err)) {
            setError(err, "VkVirtualShadowMap: 创建逐页缓冲失败");
            return false;
        }
        s.markSet0 = m_allocator.allocate(m_markLayout.setLayouts[0]);
        s.markSet1 = m_allocator.allocate(m_markLayout.setLayouts[1]);
        s.visSet0 = m_allocator.allocate(m_visLayout.setLayouts[0]);
        s.visSet1 = m_allocator.allocate(m_visLayout.setLayouts[1]);
        s.depthSet = m_allocator.allocate(m_depthLayout.setLayouts[3]);
        if (s.markSet0 == VK_NULL_HANDLE || s.markSet1 == VK_NULL_HANDLE ||
            s.visSet0 == VK_NULL_HANDLE || s.visSet1 == VK_NULL_HANDLE ||
            s.depthSet == VK_NULL_HANDLE) {
            setError(err, "VkVirtualShadowMap: 描述符 set 分配失败");
            return false;
        }
    }
    return true;
}

void VkVirtualShadowMap::destroySlotResources() {
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        SlotData& s = m_slots[slot];
        s.markUbo.destroy();
        s.visUbo.destroy();
        s.pageTableSSBO.destroy();
        s.requestSSBO.destroy();
        s.markReadback.destroy();
        s.indirect.destroy();
        s.sectionBases.destroy();
        s.descCacheValid = false;
    }
}

bool VkVirtualShadowMap::createScreenTargets(std::string* err) {
    const uint32_t halfW = (std::max)(1u, m_extent.width / 2u);
    const uint32_t halfH = (std::max)(1u, m_extent.height / 2u);
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        SlotData& s = m_slots[slot];
        if (!s.visHalf.create(VK_FORMAT_R8_UNORM, VkExtent2D{ halfW, halfH },
                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                              VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0,
                              VK_IMAGE_LAYOUT_UNDEFINED, true, err)) {
            destroyScreenTargets();
            return false;
        }
        setObjectName(device(), VK_OBJECT_TYPE_IMAGE, (uint64_t)s.visHalf.image(),
                      "Vsm_VisibilityHalf");
    }
    return true;
}

void VkVirtualShadowMap::destroyScreenTargets() {
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        m_slots[slot].visHalf.destroy();
    }
}

bool VkVirtualShadowMap::resize(VkExtent2D extent, std::string* err) {
    if (!m_initialized) {
        m_extent = extent;
        return true;
    }
    m_extent = extent;
    destroyScreenTargets();
    if (!createScreenTargets(err)) return false;
    return true;
}

void VkVirtualShadowMap::updateGBufferInputs(uint32_t frameSlot, VkImageView depthView,
                                             VkImageView normalView) {
    if (frameSlot >= kFrameOverlap) return;
    SlotData& s = m_slots[frameSlot];
    s.depthView = depthView;
    s.normalView = normalView;
    if (!m_initialized) return;
    if (s.markSet1 != VK_NULL_HANDLE) writeMarkSet1(frameSlot);
    if (s.visSet1 != VK_NULL_HANDLE) writeVisSet1(frameSlot);
}

void VkVirtualShadowMap::destroyConfigResources() {
    if (isContextInitialized()) {
        m_poolTex.destroy();
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_slots[slot].pageTableSSBO.destroy();
            m_slots[slot].requestSSBO.destroy();
            m_slots[slot].markReadback.destroy();
            m_slots[slot].uploadedTableVersion = 0;
            m_slots[slot].markPending = false;
            m_slots[slot].descCacheValid = false;
        }
    } else {
        m_poolTex = GpuImage{};
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            SlotData& s = m_slots[slot];
            s.pageTableSSBO = GpuBuffer{};
            s.requestSSBO = GpuBuffer{};
            s.markReadback = GpuBuffer{};
        }
    }
    for (int i = 0; i < kMaxLevels; ++i) m_levels[i] = LevelState{};
    m_pageTableCPU.clear();
    m_requestRaw.clear();
    m_markMask.clear();
    m_freePhys.clear();
    m_pageCmds.clear();
    m_pageBases.clear();
    m_casters.clear();
    m_tableNeedsUpload = true;
    m_matricesReady = false;
    m_staticFrameValid = false;
    m_frameHasDirtyPages = false;
    m_stats = Stats{};
}

// 读 RuntimeConfig；层数 / 页尺寸 / 池容量 / 层大小变化或 markDirty() 时重建。
bool VkVirtualShadowMap::ensureResources() {
    const RuntimeConfig& rc = RuntimeConfig::get();

    const int rawTexels = rc.vsmPageTexels;
    int texels = std::max(16, std::min(1024, rawTexels));
    int pow2 = 1;
    while (pow2 < texels) pow2 <<= 1;
    texels = std::min(pow2, 1024);

    const int rawLevels = rc.vsmClipmapLevels;
    const int levels = std::max(1, std::min(rawLevels, kMaxLevels));

    const float innerPageWorld = std::max(1.0f, rc.vsmPageWorld);
    const float outerMin = innerPageWorld * (float)(1 << (levels - 1));
    const float rawOuter = std::max(outerMin, rc.vsmLevelExtent);
    int pagesPerAxis = (int)std::floor(rawOuter / outerMin + 0.5f);
    pagesPerAxis = std::max(1, std::min(pagesPerAxis, 512));
    const float outerExtent = outerMin * (float)pagesPerAxis;

    const int poolPages = std::max(1, rc.vsmPoolPages);
    const int rawPoolRows = (int)std::sqrt((double)poolPages);
    int poolRows = std::max(1, std::min(rawPoolRows, 255));
    const int poolPagesEff = poolRows * poolRows;

    bool changed = m_resourcesDirty
        || !m_poolTex.valid()
        || texels != m_pageTexels
        || poolRows != m_poolRows
        || levels != m_levelCount
        || pagesPerAxis != m_pagesPerAxis
        || std::abs(innerPageWorld - m_innerPageWorld) > 1e-4f
        || std::abs(outerExtent - m_outerExtent) > 1e-3f;
    if (!changed) return true;

    if (!m_uploadManager) return false;

    if (rawTexels != texels)
        std::cout << "[VSM][Vk] clamp page_texels " << rawTexels << " -> " << texels
                  << " (power of two, 16..1024)\n";
    if (rawLevels != levels)
        std::cout << "[VSM][Vk] clamp clipmap_levels " << rawLevels << " -> " << levels
                  << " (1.." << kMaxLevels << ")\n";
    if (pagesPerAxis != (int)std::floor(rawOuter / outerMin + 0.5f))
        std::cout << "[VSM][Vk] clamp pages_per_axis -> " << pagesPerAxis << " (1..512)\n";
    if (rawPoolRows != poolRows || poolPages != poolPagesEff)
        std::cout << "[VSM][Vk] clamp pool_pages " << poolPages << " -> " << poolPagesEff
                  << " (" << poolRows << "x" << poolRows << ", rows 1..255)\n";
    if (pagesPerAxis > 256)
        std::cout << "[VSM][Vk] warning: pagesPerAxis=" << pagesPerAxis
                  << " → page buckets need " << (size_t)pagesPerAxis * pagesPerAxis
                  << " vectors per level; consider increasing page_world\n";

    // 重建会销毁已被在途帧引用的页池/SSBO：先等 GPU 空闲
    if (isContextInitialized()) vkDeviceWaitIdle(device());
    destroyConfigResources();

    m_pageTexels     = texels;
    m_poolRows       = poolRows;
    m_poolPagesEff   = poolPagesEff;
    m_pagesPerAxis   = pagesPerAxis;
    m_levelCount     = levels;
    m_innerPageWorld = innerPageWorld;
    m_outerExtent    = outerExtent;
    m_blendBand      = kBlendBand;
    m_resourcesDirty = false;
    m_staticFrameValid = false;

    for (int i = 0; i < m_levelCount; ++i) {
        LevelState& lv = m_levels[i];
        lv.pageWorld   = innerPageWorld * (float)(1 << i);
        lv.extent      = lv.pageWorld * (float)m_pagesPerAxis;
        lv.r           = lv.extent * 0.25f;
        lv.depthRange  = 4.0f * lv.r + 2.0f * kLevelPad;
        lv.texelWorld  = lv.pageWorld / (float)m_pageTexels;
        lv.farDistance = 0.375f * lv.extent;
        lv.matrixReady = false;
        lv.basePageX = lv.basePageY = 0;
        lv.tableDirty = true;

        const size_t n = (size_t)m_pagesPerAxis * m_pagesPerAxis;
        lv.vToPhys.assign(n, -1);
        lv.lastFrame.assign(n, 0u);
        lv.valid.assign(n, 0);
        lv.dynamic.assign(n, 0);
        lv.requested.clear();
        lv.dirty.clear();
        lv.ranges.clear();
        lv.buckets.assign(n, std::vector<uint32_t>());
        lv.bucketValid.assign(n, (uint8_t)0);
        lv.stats = Stats{};
    }

    const uint32_t poolSize = (uint32_t)(m_poolRows * m_pageTexels);
    std::string err;

    // ── 物理页池（D32_SFLOAT，深度附件 + 采样）──
    if (!m_poolTex.create(VK_FORMAT_D32_SFLOAT, VkExtent2D{ poolSize, poolSize },
                          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                              VK_IMAGE_USAGE_SAMPLED_BIT,
                          VK_IMAGE_ASPECT_DEPTH_BIT, 1, 1, 0,
                          VK_IMAGE_LAYOUT_UNDEFINED, true, &err)) {
        std::cerr << "[VSM][Vk] 创建页池纹理失败: " << err << std::endl;
        return false;
    }
    setObjectName(device(), VK_OBJECT_TYPE_IMAGE, (uint64_t)m_poolTex.image(), "Vsm_PoolDepth");

    const size_t totalPages = (size_t)m_levelCount * m_pagesPerAxis * m_pagesPerAxis;
    const VkDeviceSize reqBytes =
        std::max<VkDeviceSize>(4, (VkDeviceSize)totalPages * sizeof(uint32_t));

    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        SlotData& s = m_slots[slot];
        if (!s.pageTableSSBO.create(reqBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &err,
                                    VMA_MEMORY_USAGE_AUTO,
                                    VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                        VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                    true) ||
            !s.requestSSBO.create(reqBytes,
                                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                  &err) ||
            !s.markReadback.create(reqBytes,
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT, &err,
                                   VMA_MEMORY_USAGE_AUTO,
                                   VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
                                       VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                   true)) {
            std::cerr << "[VSM][Vk] 创建页表/页请求缓冲失败: " << err << std::endl;
            return false;
        }
        s.uploadedTableVersion = 0;
        s.markPending = false;
        for (int i = 0; i < kMaxLevels; ++i) {
            s.markBasePageX[i] = 0;
            s.markBasePageY[i] = 0;
        }
    }

    // 页池初始布局转 SHADER_READ_ONLY；页请求位图清零
    if (!m_uploadManager->immediateSubmit([&](VkCommandBuffer cmd) {
            cmdImageBarrier(cmd, m_poolTex.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                            VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                            VK_ACCESS_2_SHADER_READ_BIT);
            for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
                SlotData& s = m_slots[slot];
                if (s.requestSSBO.valid()) {
                    vkCmdFillBuffer(cmd, s.requestSSBO.buffer(), 0, reqBytes, 0u);
                }
            }
            cmdMemoryBarrier(cmd, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                             VK_ACCESS_2_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                             VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
        }, &err)) {
        std::cerr << "[VSM][Vk] 页池初始化提交失败: " << err << std::endl;
        return false;
    }

    m_pageTableCPU.assign(totalPages, 0u);
    m_requestRaw.assign(totalPages, 0u);
    m_markMask.assign(totalPages, 0u);
    m_freePhys.clear();
    m_freePhys.reserve((size_t)m_poolPagesEff);
    for (int i = 0; i < m_poolPagesEff; ++i) m_freePhys.push_back((uint32_t)i);

    m_matricesReady = false;
    m_tableNeedsUpload = true;
    ++m_tableVersion;

    // 刷新依赖池视图 / 页表缓冲的描述符 set
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        if (m_slots[slot].markSet0 != VK_NULL_HANDLE) writeMarkSet0(slot);
        if (m_slots[slot].visSet0 != VK_NULL_HANDLE) writeVisSet0(slot);
        if (m_slots[slot].visSet1 != VK_NULL_HANDLE) writeVisSet1(slot);
    }

    std::cout << "[VSM][Vk] resources: levels=" << m_levelCount
              << " pagesPerAxis=" << m_pagesPerAxis
              << " pageTexels=" << m_pageTexels
              << " poolRows=" << m_poolRows
              << " poolPages=" << m_poolPagesEff << "\n";
    for (int i = 0; i < m_levelCount; ++i) {
        const LevelState& lv = m_levels[i];
        std::cout << "        L" << i << ": extent=" << lv.extent
                  << " pageWorld=" << lv.pageWorld
                  << " texel=" << lv.texelWorld
                  << " far=" << lv.farDistance << "\n";
    }
    return true;
}

// ============================================================================
// 描述符写入 / 缓冲辅助
// ============================================================================

void VkVirtualShadowMap::writeUbo(GpuBuffer& buffer, const void* data, size_t bytes) {
    if (!buffer.valid() || !buffer.mapped()) return;
    std::memcpy(buffer.mapped(), data, bytes);
    buffer.flush(0, VK_WHOLE_SIZE);
}

bool VkVirtualShadowMap::ensureHostBuffer(GpuBuffer& buffer, VkDeviceSize needed,
                                          VkBufferUsageFlags usage, std::string* err) {
    if (needed < 256) needed = 256;
    if (buffer.valid() && buffer.size() >= needed) return true;
    buffer.destroy();
    const VkDeviceSize cap = std::max(needed, needed * 2);
    return buffer.create(cap, usage, err, VMA_MEMORY_USAGE_AUTO,
                         VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                             VMA_ALLOCATION_CREATE_MAPPED_BIT,
                         true);
}

void VkVirtualShadowMap::writeMarkSet0(uint32_t slot) {
    SlotData& s = m_slots[slot];
    if (s.markSet0 == VK_NULL_HANDLE || !s.markUbo.valid() || !s.requestSSBO.valid()) return;
    VkDescriptorBufferInfo infos[2]{};
    infos[0].buffer = s.markUbo.buffer();
    infos[0].offset = 0;
    infos[0].range = sizeof(MarkUniforms);
    infos[1].buffer = s.requestSSBO.buffer();
    infos[1].offset = 0;
    infos[1].range = s.requestSSBO.size();

    VkWriteDescriptorSet writes[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = s.markSet0;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType =
            (i == 0) ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device(), 2, writes, 0, nullptr);
}

void VkVirtualShadowMap::writeMarkSet1(uint32_t slot) {
    SlotData& s = m_slots[slot];
    if (s.markSet1 == VK_NULL_HANDLE || s.depthView == VK_NULL_HANDLE ||
        s.normalView == VK_NULL_HANDLE) {
        return;
    }
    VkDescriptorImageInfo infos[2]{};
    infos[0].sampler = m_nearestSampler;
    infos[0].imageView = s.depthView;
    infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[1].sampler = m_nearestSampler;
    infos[1].imageView = s.normalView;
    infos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet writes[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = s.markSet1;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device(), 2, writes, 0, nullptr);
}

void VkVirtualShadowMap::writeVisSet0(uint32_t slot) {
    SlotData& s = m_slots[slot];
    if (s.visSet0 == VK_NULL_HANDLE || !s.visUbo.valid() || !s.pageTableSSBO.valid() ||
        !s.requestSSBO.valid()) {
        return;
    }
    VkDescriptorBufferInfo infos[3]{};
    infos[0].buffer = s.visUbo.buffer();
    infos[0].offset = 0;
    infos[0].range = sizeof(VsmVisUniforms);
    infos[1].buffer = s.pageTableSSBO.buffer();
    infos[1].offset = 0;
    infos[1].range = s.pageTableSSBO.size();
    infos[2].buffer = s.requestSSBO.buffer();
    infos[2].offset = 0;
    infos[2].range = s.requestSSBO.size();

    VkWriteDescriptorSet writes[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = s.visSet0;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType =
            (i == 0) ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device(), 3, writes, 0, nullptr);
}

void VkVirtualShadowMap::writeVisSet1(uint32_t slot) {
    SlotData& s = m_slots[slot];
    if (s.visSet1 == VK_NULL_HANDLE || s.depthView == VK_NULL_HANDLE ||
        s.normalView == VK_NULL_HANDLE || !m_poolTex.valid() ||
        m_blueNoiseView == VK_NULL_HANDLE) {
        return;
    }
    VkDescriptorImageInfo infos[4]{};
    infos[0].sampler = m_nearestSampler;
    infos[0].imageView = s.depthView;
    infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[1].sampler = m_nearestSampler;
    infos[1].imageView = s.normalView;
    infos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[2].sampler = m_poolSampler;
    infos[2].imageView = m_poolTex.view();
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

void VkVirtualShadowMap::writeDepthSet(uint32_t slot, const VkChunkRenderer& chunkRenderer) {
    SlotData& s = m_slots[slot];
    if (s.depthSet == VK_NULL_HANDLE || !s.sectionBases.valid() ||
        chunkRenderer.quadTableBuffer() == VK_NULL_HANDLE) {
        return;
    }
    VkDescriptorBufferInfo infos[2]{};
    infos[0].buffer = s.sectionBases.buffer();
    infos[0].offset = 0;
    infos[0].range = s.sectionBases.size();
    infos[1].buffer = chunkRenderer.quadTableBuffer();
    infos[1].offset = 0;
    infos[1].range = VK_WHOLE_SIZE;

    VkWriteDescriptorSet writes[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = s.depthSet;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device(), 2, writes, 0, nullptr);
}

void VkVirtualShadowMap::finalizeSlot(uint32_t slot, const glm::mat4& view,
                                      const glm::mat4& geoProj,
                                      const glm::vec4& viewPosBlend,
                                      const glm::vec4& sunDirIntensity, uint32_t visFrame,
                                      VkChunkRenderer& chunkRenderer) {
    SlotData& s = m_slots[slot];
    const RuntimeConfig& rc = RuntimeConfig::get();

    VsmVisUniforms vu{};
    vu.invProjection = glm::inverse(geoProj);
    vu.invView = glm::inverse(view);
    for (int i = 0; i < kMaxLevels; ++i) {
        if (i < m_levelCount) {
            const LevelState& lv = m_levels[i];
            vu.vsmLevelVP[i] = lv.levelVP;
            vu.levelParams[i] = glm::vec4(lv.pageWorld, lv.depthRange, lv.texelWorld,
                                          lv.farDistance);
        } else {
            vu.vsmLevelVP[i] = glm::mat4(1.0f);
            vu.levelParams[i] = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
        }
    }
    vu.sunShineDirIntensity = sunDirIntensity;
    vu.viewPosBlend = viewPosBlend;
    const float poolSize = float(std::max(1, m_poolRows * m_pageTexels));
    vu.poolInvParams = glm::vec4(1.0f / poolSize, 1.0f / poolSize, 0.0f, 0.0f);
    vu.params = glm::vec4(float(m_pagesPerAxis), float(m_pageTexels), float(m_levelCount),
                          rc.vsmDepthBias);
    vu.pcssParams = glm::vec4(std::max(0.0f, rc.vsmLightSizeWorld),
                              float(std::max(1, rc.shadowBlockerSamples)),
                              float(std::max(1, rc.shadowFilterSamples)),
                              float(rc.vsmDebugView));
    vu.noiseParams = glm::ivec4(kBlueNoiseSize, static_cast<int>(visFrame), 0, 0);
    writeUbo(s.visUbo, &vu, sizeof(vu));

    // 页表 SSBO 与当前 CPU 版本同步
    if (s.uploadedTableVersion != m_tableVersion && s.pageTableSSBO.valid() &&
        s.pageTableSSBO.mapped() && !m_pageTableCPU.empty()) {
        const size_t bytes = m_pageTableCPU.size() * sizeof(uint32_t);
        std::memcpy(s.pageTableSSBO.mapped(), m_pageTableCPU.data(), bytes);
        s.pageTableSSBO.flush(0, VK_WHOLE_SIZE);
        s.uploadedTableVersion = m_tableVersion;
    }

    // 描述符只在绑定句柄变化时重写（每帧写 5 个 set 在 Debug/Validation 下开销可观）
    const VkBuffer quadBuf = chunkRenderer.quadTableBuffer();
    const VkImageView poolView = m_poolTex.valid() ? m_poolTex.view() : VK_NULL_HANDLE;
    const bool descChanged = !s.descCacheValid
        || s.dMarkUbo != s.markUbo.buffer() || s.dVisUbo != s.visUbo.buffer()
        || s.dPageTable != s.pageTableSSBO.buffer() || s.dRequest != s.requestSSBO.buffer()
        || s.dIndirect != s.indirect.buffer() || s.dBases != s.sectionBases.buffer()
        || s.dBasesSize != s.sectionBases.size() || s.dQuadTable != quadBuf
        || s.dDepth != s.depthView || s.dNormal != s.normalView || s.dPool != poolView;
    if (descChanged) {
        writeMarkSet0(slot);
        writeMarkSet1(slot);
        writeVisSet0(slot);
        writeVisSet1(slot);
        writeDepthSet(slot, chunkRenderer);
        s.dMarkUbo = s.markUbo.buffer(); s.dVisUbo = s.visUbo.buffer();
        s.dPageTable = s.pageTableSSBO.buffer(); s.dRequest = s.requestSSBO.buffer();
        s.dIndirect = s.indirect.buffer(); s.dBases = s.sectionBases.buffer();
        s.dBasesSize = s.sectionBases.size(); s.dQuadTable = quadBuf;
        s.dDepth = s.depthView; s.dNormal = s.normalView; s.dPool = poolView;
        s.descCacheValid = true;
    }
}

// ============================================================================
// 矩阵 / 滑窗（与 GL 版逐行一致）
// ============================================================================

void VkVirtualShadowMap::rebuildLevelMatrix(LevelState& lv, const glm::vec3& centerIn,
                                            const glm::vec3& lightDir) {
    const float pad = kLevelPad;
    glm::vec3 up(0.0f, 1.0f, 0.0f);
    if (std::abs(glm::dot(lightDir, up)) > 0.999f) up = glm::vec3(0.0f, 0.0f, 1.0f);

    glm::mat4 view = glm::lookAt(centerIn - lightDir * (2.0f * lv.r + pad), centerIn, up);

    glm::vec3 centerLS = glm::vec3(view * glm::vec4(centerIn, 1.0f));
    centerLS.x = snapToPageGrid(centerLS.x, lv.pageWorld);
    centerLS.y = snapToPageGrid(centerLS.y, lv.pageWorld);
    glm::vec3 center = glm::vec3(glm::inverse(view) * glm::vec4(centerLS, 1.0f));

    lv.lightView = glm::lookAt(center - lightDir * (2.0f * lv.r + pad), center, up);
    // Vulkan 裁剪空间深度 [0,1]：使用 RH + ZO 正交投影（与 GL 的 glm::ortho z∈[-1,1]
    // 不同——后者在 Vulkan 下会被裁剪掉近半光锥）。
    lv.lightProj = glm::orthoRH_ZO(-2.0f * lv.r, 2.0f * lv.r,
                                   -2.0f * lv.r, 2.0f * lv.r,
                                   0.0f, lv.depthRange);
    lv.levelVP = lv.lightProj * lv.lightView;
    lv.center = center;
    lv.matrixReady = true;
}

void VkVirtualShadowMap::rebuildLevelMatrices(const glm::vec3& camPos,
                                              const glm::vec3& lightDir) {
    for (int i = 0; i < m_levelCount; ++i) {
        rebuildLevelMatrix(m_levels[i], camPos, lightDir);
        m_levels[i].basePageX = 0;
        m_levels[i].basePageY = 0;
        std::fill(m_levels[i].bucketValid.begin(), m_levels[i].bucketValid.end(), (uint8_t)0);
    }
    m_matricesReady = true;
}

void VkVirtualShadowMap::updateLevelMatrices(const glm::vec3& camPos,
                                             const glm::vec3& lightDir) {
    const float stepDeg = std::max(0.05f, RuntimeConfig::get().vsmSunAngleStep);
    const float cosStep = std::cos(glm::radians(stepDeg));

    if (!m_matricesReady) {
        rebuildLevelMatrices(camPos, lightDir);
        m_levelLightDir = lightDir;
        resetPageCache();
        return;
    }

    if (glm::dot(lightDir, m_levelLightDir) < cosStep) {
        rebuildLevelMatrices(camPos, lightDir);
        m_levelLightDir = lightDir;
        invalidateAllMappedPages();
        return;
    }

    for (int i = 0; i < m_levelCount; ++i) {
        LevelState& lv = m_levels[i];
        const glm::vec3 camLS = glm::vec3(lv.lightView * glm::vec4(camPos, 1.0f));
        const float offX = camLS.x / lv.pageWorld;
        const float offY = camLS.y / lv.pageWorld;

        const float slideThreshold = 0.5f + kPageSlideDeadZonePages;
        int sx = 0, sy = 0;
        if (offX >  slideThreshold) sx = (int)std::lround(offX);
        else if (offX < -slideThreshold) sx = (int)std::lround(offX);
        if (offY >  slideThreshold) sy = (int)std::lround(offY);
        else if (offY < -slideThreshold) sy = (int)std::lround(offY);
        if (sx == 0 && sy == 0) continue;
        const glm::vec3 right(lv.lightView[0][0], lv.lightView[1][0], lv.lightView[2][0]);
        const glm::vec3 upv  (lv.lightView[0][1], lv.lightView[1][1], lv.lightView[2][1]);
        const glm::vec3 newCenter = lv.center
            + right * ((float)sx * lv.pageWorld)
            + upv   * ((float)sy * lv.pageWorld);

        shiftLevel(lv, sx, sy);
        rebuildLevelMatrix(lv, newCenter, m_levelLightDir);
    }
}

void VkVirtualShadowMap::shiftLevel(LevelState& lv, int dxPages, int dyPages) {
    if (dxPages == 0 && dyPages == 0) return;
    if (lv.vToPhys.empty()) return;

    const int P = m_pagesPerAxis;
    const std::vector<int32_t>  oldPhys  = lv.vToPhys;
    const std::vector<uint32_t> oldLast  = lv.lastFrame;
    const std::vector<uint8_t>  oldValid = lv.valid;

    std::fill(lv.vToPhys.begin(), lv.vToPhys.end(), -1);
    std::fill(lv.lastFrame.begin(), lv.lastFrame.end(), 0u);
    std::fill(lv.valid.begin(), lv.valid.end(), 0);

    std::vector<uint8_t> kept((size_t)P * P, 0);
    for (int y = 0; y < P; ++y) {
        const int oy = y + dyPages;
        if (oy < 0 || oy >= P) continue;
        for (int x = 0; x < P; ++x) {
            const int ox = x + dxPages;
            if (ox < 0 || ox >= P) continue;
            const size_t oi = (size_t)oy * P + ox;
            const size_t ni = (size_t)y * P + x;
            lv.vToPhys[ni]   = oldPhys[oi];
            lv.lastFrame[ni] = oldLast[oi];
            lv.valid[ni]     = oldValid[oi];
            kept[oi] = 1;
        }
    }

    for (size_t oi = 0; oi < kept.size(); ++oi) {
        if (!kept[oi] && oldPhys[oi] >= 0)
            m_freePhys.push_back((uint32_t)oldPhys[oi]);
    }

    lv.basePageX += dxPages;
    lv.basePageY += dyPages;
    std::fill(lv.bucketValid.begin(), lv.bucketValid.end(), (uint8_t)0);
    lv.tableDirty = true;
    m_tableNeedsUpload = true;
}

// ============================================================================
// 选页
// ============================================================================

bool VkVirtualShadowMap::computeFrustumPageRect(const LevelState& lv,
                                                const glm::mat4& view,
                                                const glm::mat4& proj, float maxDistance,
                                                int& px0, int& px1, int& py0, int& py1) const {
    const float p11 = std::abs(proj[1][1]);
    const float p00 = std::abs(proj[0][0]);
    if (p11 < 1e-6f || p00 < 1e-6f) return false;

    const float fov    = 2.0f * std::atan(1.0f / p11);
    const float aspect = p11 / p00;
    const float nearP  = 0.1f;
    const float farP   = std::max(maxDistance, nearP + 10.0f);

    glm::mat4 cappedProj = glm::perspective(fov, aspect, nearP, farP);
    glm::mat4 invVP = glm::inverse(cappedProj * view);

    float minU = 1e30f, maxU = -1e30f, minV = 1e30f, maxV = -1e30f;
    for (int x = 0; x < 2; ++x)
        for (int y = 0; y < 2; ++y)
            for (int z = 0; z < 2; ++z) {
                glm::vec4 pt = invVP * glm::vec4(
                    2.0f * x - 1.0f, 2.0f * y - 1.0f, 2.0f * z - 1.0f, 1.0f);
                glm::vec3 world = glm::vec3(pt) / pt.w;
                glm::vec4 clip = lv.levelVP * glm::vec4(world, 1.0f);
                glm::vec3 ndc = glm::vec3(clip) / clip.w;
                float u = ndc.x * 0.5f + 0.5f;
                float v = ndc.y * 0.5f + 0.5f;
                minU = std::min(minU, u); maxU = std::max(maxU, u);
                minV = std::min(minV, v); maxV = std::max(maxV, v);
            }

    const float pad = (float)kPageExpansion / (float)m_pagesPerAxis;
    minU = glm::clamp(minU - pad, 0.0f, 1.0f);
    maxU = glm::clamp(maxU + pad, 0.0f, 1.0f);
    minV = glm::clamp(minV - pad, 0.0f, 1.0f);
    maxV = glm::clamp(maxV + pad, 0.0f, 1.0f);
    if (maxU < minU || maxV < minV) return false;

    px0 = glm::clamp((int)std::floor(minU * m_pagesPerAxis), 0, m_pagesPerAxis - 1);
    px1 = glm::clamp((int)std::ceil (maxU * m_pagesPerAxis) - 1, 0, m_pagesPerAxis - 1);
    py0 = glm::clamp((int)std::floor(minV * m_pagesPerAxis), 0, m_pagesPerAxis - 1);
    py1 = glm::clamp((int)std::ceil (maxV * m_pagesPerAxis) - 1, 0, m_pagesPerAxis - 1);
    return true;
}

void VkVirtualShadowMap::selectPagesFrustumAll(const glm::mat4& view, const glm::mat4& proj) {
    for (int i = 0; i < m_levelCount; ++i) {
        LevelState& lv = m_levels[i];
        lv.requested.clear();
        int px0, px1, py0, py1;
        if (!computeFrustumPageRect(lv, view, proj, lv.extent * 0.5f,
                                    px0, px1, py0, py1)) continue;
        for (int py = py0; py <= py1; ++py)
            for (int px = px0; px <= px1; ++px)
                lv.requested.push_back((uint32_t)(py * m_pagesPerAxis + px));
    }
}

void VkVirtualShadowMap::sortRequestedPagesByDistance(const glm::vec3& camPos) {
    // 距离在排序前只算一次（旧实现比较器里反复做矩阵变换，O(N log N) 次）
    std::vector<std::pair<float, uint32_t>> keyed;
    for (int i = 0; i < m_levelCount; ++i) {
        LevelState& lv = m_levels[i];
        const size_t n = lv.requested.size();
        if (n < 2) continue;
        const float halfExtent = lv.extent * 0.5f;
        const glm::mat4 invView = glm::inverse(lv.lightView);
        keyed.clear();
        keyed.reserve(n);
        for (uint32_t page : lv.requested) {
            const int px = (int)(page % m_pagesPerAxis);
            const int py = (int)(page / m_pagesPerAxis);
            const glm::vec3 ls(
                -halfExtent + ((float)px + 0.5f) * lv.pageWorld,
                -halfExtent + ((float)py + 0.5f) * lv.pageWorld,
                0.0f);
            const glm::vec3 wp = glm::vec3(invView * glm::vec4(ls, 1.0f));
            const glm::vec3 d = wp - camPos;
            keyed.emplace_back(glm::dot(d, d), page);
        }
        std::sort(keyed.begin(), keyed.end(),
                  [](const std::pair<float, uint32_t>& a, const std::pair<float, uint32_t>& b) {
                      return a.first < b.first;
                  });
        for (size_t k = 0; k < n; ++k) lv.requested[k] = keyed[k].second;
    }
}

// ============================================================================
// 异步页标记消费
// ============================================================================

bool VkVirtualShadowMap::consumeMark(uint32_t slot) {
    PROFILE_SCOPE("vsm.consumeMark");
    SlotData& s = m_slots[slot];
    if (!s.markPending) return false;
    s.markPending = false;

    const size_t P2 = (size_t)m_pagesPerAxis * m_pagesPerAxis;
    const size_t reqBytes = (size_t)m_levelCount * P2 * sizeof(uint32_t);
    if (!s.markReadback.valid() || !s.markReadback.mapped() ||
        s.markReadback.size() < reqBytes || m_requestRaw.size() * sizeof(uint32_t) < reqBytes) {
        return false;
    }
    s.markReadback.invalidate(0, VK_WHOLE_SIZE);
    std::memcpy(m_requestRaw.data(), s.markReadback.mapped(), reqBytes);

    const int P = m_pagesPerAxis;
    const int dilation = std::max(0, RuntimeConfig::get().vsmPageDilation);

    // 相机/太阳大幅跳变（传送、快速飞行）时旧标记整体越界：放弃消费，
    // 让调用方回退到 CPU 视锥选页（否则 requested 变空 + 静态早退会持续缺页）。
    for (int L = 0; L < m_levelCount; ++L) {
        const int dx = s.markBasePageX[L] - m_levels[L].basePageX;
        const int dy = s.markBasePageY[L] - m_levels[L].basePageY;
        if (std::abs(dx) >= P || std::abs(dy) >= P) return false;
    }

    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        const uint32_t* raw = m_requestRaw.data() + (size_t)L * P2;
        uint8_t* mask = m_markMask.data() + (size_t)L * P2;
        std::fill(mask, mask + P2, (uint8_t)0);

        const int dx = s.markBasePageX[L] - lv.basePageX;
        const int dy = s.markBasePageY[L] - lv.basePageY;

        for (int oy = 0; oy < P; ++oy) {
            for (int ox = 0; ox < P; ++ox) {
                if ((raw[(size_t)oy * P + ox] & 1u) == 0u) continue;
                const int cx = ox + dx;
                const int cy = oy + dy;
                if (cx < 0 || cx >= P || cy < 0 || cy >= P) continue;
                for (int yy = -dilation; yy <= dilation; ++yy)
                    for (int xx = -dilation; xx <= dilation; ++xx) {
                        const int nx = glm::clamp(cx + xx, 0, P - 1);
                        const int ny = glm::clamp(cy + yy, 0, P - 1);
                        mask[(size_t)ny * P + nx] = 1;
                    }
            }
        }

        lv.requested.clear();
        for (int i = 0; i < P * P; ++i)
            if (mask[i]) lv.requested.push_back((uint32_t)i);
    }
    return true;
}

void VkVirtualShadowMap::discardPendingMarks() {
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        m_slots[slot].markPending = false;
    }
}

// ============================================================================
// 页缓存
// ============================================================================

void VkVirtualShadowMap::resetLevelCache(LevelState& lv) {
    const size_t n = (size_t)m_pagesPerAxis * m_pagesPerAxis;
    lv.vToPhys.assign(n, -1);
    lv.lastFrame.assign(n, 0u);
    lv.valid.assign(n, 0);
    lv.dynamic.assign(n, 0);
    lv.requested.clear();
    lv.dirty.clear();
    lv.ranges.clear();
    lv.tableDirty = true;
}

void VkVirtualShadowMap::resetPageCache() {
    for (int i = 0; i < m_levelCount; ++i) {
        std::fill(m_levels[i].bucketValid.begin(), m_levels[i].bucketValid.end(), (uint8_t)0);
    }
    for (int i = 0; i < m_levelCount; ++i) resetLevelCache(m_levels[i]);
    m_freePhys.clear();
    m_freePhys.reserve((size_t)m_poolPagesEff);
    for (int i = 0; i < m_poolPagesEff; ++i) m_freePhys.push_back((uint32_t)i);
    std::fill(m_pageTableCPU.begin(), m_pageTableCPU.end(), 0u);
    std::fill(m_requestRaw.begin(), m_requestRaw.end(), 0u);
    std::fill(m_markMask.begin(), m_markMask.end(), 0u);
    m_pageCmds.clear();
    m_pageBases.clear();
    m_tableNeedsUpload = true;
    ++m_tableVersion;
}

bool VkVirtualShadowMap::computeAABBPageRect(const LevelState& lv,
                                             const glm::vec3& lo, const glm::vec3& hi,
                                             int& px0, int& px1, int& py0, int& py1) const {
    glm::vec3 lsLo(1e30f), lsHi(-1e30f);
    for (int c = 0; c < 8; ++c) {
        glm::vec3 p((c & 1) ? hi.x : lo.x,
                    (c & 2) ? hi.y : lo.y,
                    (c & 4) ? hi.z : lo.z);
        glm::vec3 l = glm::vec3(lv.lightView * glm::vec4(p, 1.0f));
        lsLo = glm::min(lsLo, l);
        lsHi = glm::max(lsHi, l);
    }
    const float halfExtent = lv.extent * 0.5f;
    const float x0 = lsLo.x + halfExtent;
    const float x1 = lsHi.x + halfExtent;
    const float y0 = lsLo.y + halfExtent;
    const float y1 = lsHi.y + halfExtent;
    if (x1 < 0.0f || y1 < 0.0f || x0 > lv.extent || y0 > lv.extent) return false;

    px0 = glm::clamp((int)std::floor(x0 / lv.pageWorld), 0, m_pagesPerAxis - 1);
    px1 = glm::clamp((int)std::floor(x1 / lv.pageWorld), 0, m_pagesPerAxis - 1);
    py0 = glm::clamp((int)std::floor(y0 / lv.pageWorld), 0, m_pagesPerAxis - 1);
    py1 = glm::clamp((int)std::floor(y1 / lv.pageWorld), 0, m_pagesPerAxis - 1);
    return true;
}

void VkVirtualShadowMap::invalidatePagesForAABB(const glm::vec3& lo, const glm::vec3& hi) {
    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        int px0, px1, py0, py1;
        if (!computeAABBPageRect(lv, lo, hi, px0, px1, py0, py1)) continue;
        for (int py = py0; py <= py1; ++py)
            for (int px = px0; px <= px1; ++px) {
                const size_t v = (size_t)py * m_pagesPerAxis + px;
                if (v < lv.bucketValid.size()) lv.bucketValid[v] = 0;  // 几何变化 → 需重建静态桶
                if (lv.vToPhys[v] >= 0) {
                    lv.valid[v] = 0;
                    m_tableNeedsUpload = true;
                }
            }
    }
}

void VkVirtualShadowMap::markDynamicPagesForAABB(const glm::vec3& lo, const glm::vec3& hi) {
    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        if (lv.dynamic.empty()) continue;
        int px0, px1, py0, py1;
        if (!computeAABBPageRect(lv, lo, hi, px0, px1, py0, py1)) continue;
        for (int py = py0; py <= py1; ++py)
            for (int px = px0; px <= px1; ++px) {
                const size_t v = (size_t)py * m_pagesPerAxis + px;
                lv.dynamic[v] = 1;
                if (lv.vToPhys[v] >= 0) {
                    lv.valid[v] = 0;
                    m_tableNeedsUpload = true;
                }
            }
    }
}

void VkVirtualShadowMap::setExtraShadowCasters(
    ExtraCasterDrawFn fn, const std::vector<VkShadowGeometryChange>& bounds) {
    m_extraCasterDraw = std::move(fn);
    m_dynamicCasterBounds = bounds;
}

void VkVirtualShadowMap::invalidateAllMappedPages() {
    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        for (size_t v = 0; v < lv.vToPhys.size(); ++v)
            if (lv.vToPhys[v] >= 0) lv.valid[v] = 0;
    }
    m_tableNeedsUpload = true;
    discardPendingMarks();
}

void VkVirtualShadowMap::updatePageCache() {
    PROFILE_SCOPE("vsm.updatePageCache");

    const RuntimeConfig& rc = RuntimeConfig::get();
    const uint32_t frame = m_frameCounter;
    const uint32_t retention = (uint32_t)std::max(1, rc.vsmPageRetentionFrames);

    const uint32_t frustumPages = m_stats.pagesFrustum;
    m_stats = Stats{};
    m_stats.pagesFrustum = frustumPages;

    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        lv.stats = Stats{};
        lv.dirty.clear();
        lv.ranges.assign(lv.requested.size(), PageRange{});

        uint32_t reused = 0, dirtyWithCasters = 0;
        for (size_t pi = 0; pi < lv.requested.size(); ++pi) {
            const uint32_t page = lv.requested[pi];
            // valid 页的 buckets 本帧不重建（为空），直接视为有 caster（仅用于 reused 统计）
            const bool hasCasters = lv.valid[page]
                || !lv.buckets[page].empty() || lv.dynamic[page] != 0;
            int32_t phys = lv.vToPhys[page];

            if (phys >= 0) {
                lv.lastFrame[page] = frame;
                if (lv.valid[page]) {
                    if (hasCasters) ++reused;
                    continue;
                }
                if (hasCasters) ++dirtyWithCasters;
                lv.dirty.push_back((uint32_t)pi);
                continue;
            }

            if (!hasCasters) continue;
            if (m_freePhys.empty()) { ++lv.stats.overflowPages; continue; }

            phys = (int32_t)m_freePhys.back();
            m_freePhys.pop_back();
            lv.vToPhys[page]   = phys;
            lv.valid[page]     = 0;
            lv.lastFrame[page] = frame;
            lv.tableDirty      = true;
            ++lv.stats.pagesAllocated;
            ++dirtyWithCasters;
            lv.dirty.push_back((uint32_t)pi);
            m_tableNeedsUpload = true;
        }

        if (rc.vsmPageCache) {
            const size_t n = (size_t)m_pagesPerAxis * m_pagesPerAxis;
            for (size_t v = 0; v < n; ++v) {
                const int32_t phys = lv.vToPhys[v];
                if (phys < 0) continue;
                if (frame - lv.lastFrame[v] > retention) {
                    m_freePhys.push_back((uint32_t)phys);
                    lv.vToPhys[v] = -1;
                    lv.valid[v] = 0;
                    lv.tableDirty = true;
                    m_tableNeedsUpload = true;
                    ++lv.stats.pagesEvicted;
                }
            }
        }

        lv.stats.pagesRequested = (uint32_t)lv.requested.size();
        lv.stats.pagesReused    = reused;
        lv.stats.pagesRendered  = dirtyWithCasters;
        lv.stats.poolUsed       = 0;
        const uint32_t denom = reused + dirtyWithCasters;
        lv.stats.cacheHitRate = denom ? (100.0f * (float)reused / (float)denom) : 0.0f;
    }

    for (int L = 0; L < m_levelCount; ++L) {
        const Stats& s = m_levels[L].stats;
        m_stats.pagesRequested += s.pagesRequested;
        m_stats.pagesReused    += s.pagesReused;
        m_stats.pagesAllocated += s.pagesAllocated;
        m_stats.pagesEvicted   += s.pagesEvicted;
        m_stats.pagesRendered  += s.pagesRendered;
        m_stats.overflowPages  += s.overflowPages;
    }
    m_stats.poolUsed = (uint32_t)(m_poolPagesEff - (int)m_freePhys.size());
    const uint32_t denom = m_stats.pagesReused + m_stats.pagesRendered;
    m_stats.cacheHitRate = denom
        ? (100.0f * (float)m_stats.pagesReused / (float)denom) : 0.0f;
}

// 重建 CPU 页表（valid 位 = 映射存在且内容已重画）并推进版本号。
void VkVirtualShadowMap::rebuildPageTableCPU() {
    const size_t P2 = (size_t)m_pagesPerAxis * m_pagesPerAxis;
    std::fill(m_pageTableCPU.begin(), m_pageTableCPU.end(), 0u);

    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        uint32_t* table = m_pageTableCPU.data() + (size_t)L * P2;
        for (size_t v = 0; v < P2; ++v) {
            const int32_t phys = lv.vToPhys[v];
            if (phys < 0 || !lv.valid[v]) continue;
            const uint32_t px = (uint32_t)phys % (uint32_t)m_poolRows;
            const uint32_t py = (uint32_t)phys / (uint32_t)m_poolRows;
            table[v] = px | (py << 10) | 0x80000000u;
        }
        lv.tableDirty = false;
    }
    ++m_tableVersion;
    m_tableNeedsUpload = false;
}

void VkVirtualShadowMap::binSectionToPages(LevelState& lv, uint32_t casterIndex,
                                           const glm::vec3& worldOrigin) {
    constexpr float kHalfDiagonal = 8.0f * 1.7320508f;
    const glm::vec3 center = worldOrigin + glm::vec3(8.0f);

    const glm::vec3 lc = glm::vec3(lv.lightView * glm::vec4(center, 1.0f));
    const float halfExtent = lv.extent * 0.5f;
    const float x0 = lc.x - kHalfDiagonal + halfExtent;
    const float x1 = lc.x + kHalfDiagonal + halfExtent;
    const float y0 = lc.y - kHalfDiagonal + halfExtent;
    const float y1 = lc.y + kHalfDiagonal + halfExtent;
    if (x1 < 0.0f || y1 < 0.0f || x0 > lv.extent || y0 > lv.extent) return;

    const int px0 = glm::clamp((int)std::floor(x0 / lv.pageWorld), 0, m_pagesPerAxis - 1);
    const int px1 = glm::clamp((int)std::floor(x1 / lv.pageWorld), 0, m_pagesPerAxis - 1);
    const int py0 = glm::clamp((int)std::floor(y0 / lv.pageWorld), 0, m_pagesPerAxis - 1);
    const int py1 = glm::clamp((int)std::floor(y1 / lv.pageWorld), 0, m_pagesPerAxis - 1);

    for (int py = py0; py <= py1; ++py)
        for (int px = px0; px <= px1; ++px)
            lv.buckets[(size_t)py * m_pagesPerAxis + px].push_back(casterIndex);
}

void VkVirtualShadowMap::buildPageBuckets(const bool* levelNeedsWork) {
    PROFILE_SCOPE("vsm.buildPageBuckets");
    constexpr float kHalfDiagonal = 8.0f * 1.7320508f;
    const int P = m_pagesPerAxis;
    std::vector<uint32_t> needed;
    std::vector<glm::vec2> casterXY;
    for (int L = 0; L < m_levelCount; ++L) {
        if (!levelNeedsWork[L]) continue;
        LevelState& lv = m_levels[L];
        for (auto& bucket : lv.buckets) bucket.clear();
        if (m_casters.empty()) continue;

        // 只有「尚未映射 or 已失效」的请求页需要重建桶；已 valid 的页本帧复用缓存，
        // 不需要知道它有哪些 caster（updatePageCache 对 valid 页直接计 reused）。
        needed.clear();
        for (uint32_t page : lv.requested) {
            if (lv.vToPhys[page] >= 0 && lv.valid[page]) continue;
            if (page < lv.bucketValid.size() && lv.bucketValid[page]) continue;
            needed.push_back(page);
            if (page < lv.buckets.size()) lv.buckets[page].clear();
        }
        if (needed.empty()) continue;

        const float halfExtent = lv.extent * 0.5f;
        const float pw = lv.pageWorld;
        const size_t casterCount = m_casters.size();

        // caster 中心到光空间的变换每级每帧只算一次（旧逐页循环里重复做矩阵乘法）
        casterXY.resize(casterCount);
        for (size_t i = 0; i < casterCount; ++i) {
            const glm::vec3 center = m_casters[i].origin + glm::vec3(8.0f);
            const glm::vec3 lc = glm::vec3(lv.lightView * glm::vec4(center, 1.0f));
            casterXY[i] = glm::vec2(lc.x, lc.y);
        }

        if (needed.size() <= 8) {
            // 少量缺页（移动中的常态，典型 1~5 页）：逐页遍历 caster 的预变换坐标做 AABB 测试，
            // 只做 neededPages × casters 次轻量比较，避免每帧把全部 caster 分桶到所有页。
            for (uint32_t page : needed) {
                const int px = (int)(page % (uint32_t)P);
                const int py = (int)(page / (uint32_t)P);
                const float x0 = -halfExtent + (float)px * pw;
                const float y0 = -halfExtent + (float)py * pw;
                const float x1 = x0 + pw;
                const float y1 = y0 + pw;
                std::vector<uint32_t>& bucket = lv.buckets[page];
                for (size_t i = 0; i < casterCount; ++i) {
                    const glm::vec2 lc = casterXY[i];
                    if (lc.x + kHalfDiagonal < x0 || lc.x - kHalfDiagonal >= x1) continue;
                    if (lc.y + kHalfDiagonal < y0 || lc.y - kHalfDiagonal >= y1) continue;
                    bucket.push_back((uint32_t)i);
                }
            }
        } else {
            // 大量缺页（初始加载/传送）：一次分桶，但只写入 needed 页
            std::vector<uint8_t> isNeeded((size_t)P * P, 0);
            for (uint32_t page : needed) isNeeded[page] = 1;
            for (size_t i = 0; i < casterCount; ++i) {
                const glm::vec2 lc = casterXY[i];
                const float fx0 = lc.x - kHalfDiagonal + halfExtent;
                const float fx1 = lc.x + kHalfDiagonal + halfExtent;
                const float fy0 = lc.y - kHalfDiagonal + halfExtent;
                const float fy1 = lc.y + kHalfDiagonal + halfExtent;
                if (fx1 < 0.0f || fy1 < 0.0f || fx0 > lv.extent || fy0 > lv.extent) continue;
                const int px0 = glm::clamp((int)std::floor(fx0 / pw), 0, P - 1);
                const int px1 = glm::clamp((int)std::floor(fx1 / pw), 0, P - 1);
                const int py0 = glm::clamp((int)std::floor(fy0 / pw), 0, P - 1);
                const int py1 = glm::clamp((int)std::floor(fy1 / pw), 0, P - 1);
                for (int py = py0; py <= py1; ++py)
                    for (int px = px0; px <= px1; ++px) {
                        const uint32_t page = (uint32_t)(py * P + px);
                        if (isNeeded[page]) lv.buckets[page].push_back((uint32_t)i);
                    }
            }
        }
        for (uint32_t page : needed)
            if (page < lv.bucketValid.size()) lv.bucketValid[page] = 1;
    }
}

void VkVirtualShadowMap::buildDirtyPageCommands() {
    PROFILE_SCOPE("vsm.buildDirtyPageCommands");

    m_pageCmds.clear();
    m_pageBases.clear();

    uint32_t drawCalls = 0;
    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        for (uint32_t pi : lv.dirty) {
            const std::vector<uint32_t>& bucket = lv.buckets[lv.requested[pi]];
            if (bucket.empty()) continue;   // 脏页但无方块 caster：只需清空

            PageRange range;
            range.offset = (uint32_t)m_pageCmds.size();
            for (uint32_t idx : bucket) {
                const VkShadowCasterSection& c = m_casters[idx];
                ChunkDrawCommand cmd{};
                cmd.indexCount = 6;
                cmd.instanceCount = c.count;
                cmd.firstIndex = 0;
                cmd.vertexOffset = 0;
                cmd.firstInstance = c.baseInstance;
                m_pageCmds.push_back(cmd);
                m_pageBases.push_back(glm::vec4(c.origin, 0.0f));
            }
            drawCalls += 1;
            range.count = (uint32_t)bucket.size();
            lv.ranges[pi] = range;
        }
    }
    m_stats.drawCalls = drawCalls;
}

// ============================================================================
// 每帧 CPU 准备
// ============================================================================

void VkVirtualShadowMap::prepareFrame(uint32_t frameSlot, VkChunkRenderer& chunkRenderer,
                                      const glm::vec3& camPos, const glm::mat4& view,
                                      const glm::mat4& geoProj, const glm::mat4& unjitteredProj,
                                      uint32_t frameIndex, const glm::vec3& lightDir,
                                      float sunIntensity) {
    PROFILE_SCOPE("vsm.prepare");
    m_frameDispatchMark = false;
    m_frameHasDirtyPages = false;
    if (!m_initialized) return;
    if (!ensureResources()) return;

    const RuntimeConfig& rc = RuntimeConfig::get();
    const glm::vec3 L = glm::normalize(lightDir);
    const bool temporal = !rc.disableTemporalEffects;
    const uint32_t visFrame = temporal ? frameIndex : 0u;

    updateLevelMatrices(camPos, L);

    const glm::vec3 viewPos = glm::vec3(glm::inverse(view)[3]);
    const glm::vec4 viewPosBlend(viewPos, m_blendBand);
    const glm::vec4 sunDirIntensity(L, sunIntensity);

    if (sunIntensity <= 0.001f) {
        // 夜晚：丢弃未消费标记并排空几何变更（避免在途 mark / 变更累积到日出后误用）
        discardPendingMarks();
        {
            std::vector<VkShadowGeometryChange> changes;
            bool fullInvalidate = false;
            chunkRenderer.consumeShadowGeometryChanges(changes, fullInvalidate);
        }
        m_staticFrameValid = false;
        m_stats = Stats{};
        for (int i = 0; i < m_levelCount; ++i) m_levels[i].stats = Stats{};
        finalizeSlot(frameSlot, view, geoProj, viewPosBlend, sunDirIntensity, visFrame,
                     chunkRenderer);
        return;
    }

    // 几何增量失效
    bool changesEmpty = false;
    {
        std::vector<VkShadowGeometryChange> changes;
        bool fullInvalidate = false;
        chunkRenderer.consumeShadowGeometryChanges(changes, fullInvalidate);
        changesEmpty = changes.empty() && !fullInvalidate;

        if (!rc.vsmPageCache || fullInvalidate || changes.size() > 256) {
            resetPageCache();
        } else {
            for (const VkShadowGeometryChange& ch : changes)
                invalidatePagesForAABB(ch.min, ch.max);
        }
    }

    // 动态 caster（玩家模型）AABB 是否与上帧完全一致
    bool dynSame = m_dynamicCasterBounds.size() == m_prevDynBounds.size();
    if (dynSame) {
        for (size_t i = 0; i < m_dynamicCasterBounds.size(); ++i) {
            const VkShadowGeometryChange& a = m_dynamicCasterBounds[i];
            const VkShadowGeometryChange& b = m_prevDynBounds[i];
            if (a.min != b.min || a.max != b.max) { dynSame = false; break; }
        }
    }

    const int maxStaticSkip = m_dynamicCasterBounds.empty() ? 1000000000 : 60;
    // 注意必须比较相机朝向（view 矩阵）：原地转头时 camPos/lightDir 不变，
    // 旧条件误判静态 → 丢弃标记、跳过视锥选页 → 新视野页未分配、整片无阴影。
    bool viewSame = true;
    for (int r = 0; r < 4 && viewSame; ++r) {
        for (int c = 0; c < 4; ++c) {
            if (view[r][c] != m_lastView[r][c]) { viewSame = false; break; }
        }
    }
    const bool inputStatic = m_staticFrameValid && rc.vsmPageCache
        && changesEmpty && dynSame && !m_tableNeedsUpload
        && m_staticSkipFrames < maxStaticSkip
        && viewSame
        && glm::distance(camPos, m_lastCamPos) < 1e-6f
        && glm::dot(L, m_lastLightDir) > 0.999999f;
    if (inputStatic) {
        discardPendingMarks();
        ++m_staticSkipFrames;
        finalizeSlot(frameSlot, view, geoProj, viewPosBlend, sunDirIntensity, visFrame,
                     chunkRenderer);
        return;
    }

    // 动态 caster（玩家）：每层强制标脏其覆盖页；先失效上一帧位置覆盖页
    for (int Lv = 0; Lv < m_levelCount; ++Lv)
        std::fill(m_levels[Lv].dynamic.begin(), m_levels[Lv].dynamic.end(), (uint8_t)0);
    for (const VkShadowGeometryChange& b : m_prevDynBounds)
        invalidatePagesForAABB(b.min, b.max);
    for (const VkShadowGeometryChange& b : m_dynamicCasterBounds)
        markDynamicPagesForAABB(b.min, b.max);

    ++m_frameCounter;

    // 视锥页数统计
    m_stats.pagesFrustum = 0;
    for (int Lv = 0; Lv < m_levelCount; ++Lv) {
        int px0, px1, py0, py1;
        if (computeFrustumPageRect(m_levels[Lv], view, unjitteredProj,
                                   m_levels[Lv].extent * 0.5f, px0, px1, py0, py1)) {
            m_stats.pagesFrustum += (uint32_t)((px1 - px0 + 1) * (py1 - py0 + 1));
        }
    }

    // 选页：GPU 标记（异步延迟，下次同一帧槽运行时消费）或 CPU 视锥回退
    const bool useGpuMark = rc.vsmGpuMark;
    bool consumed = false;
    SlotData& slotData = m_slots[frameSlot];
    if (useGpuMark) {
        // 先消费本帧槽上一次投递的标记结果
        consumed = consumeMark(frameSlot);

        // 记录本帧新标记的元数据（本帧命令稍后写入读回缓冲）
        slotData.markPending = true;
        for (int i = 0; i < kMaxLevels; ++i) {
            slotData.markBasePageX[i] = (i < m_levelCount) ? m_levels[i].basePageX : 0;
            slotData.markBasePageY[i] = (i < m_levelCount) ? m_levels[i].basePageY : 0;
        }
        m_frameDispatchMark = true;

        MarkUniforms mu{};
        mu.invViewProj = glm::inverse(geoProj * view);
        float farArr[kMaxLevels] = {};
        for (int i = 0; i < kMaxLevels; ++i) {
            if (i < m_levelCount) {
                mu.vsmLevelVP[i] = m_levels[i].levelVP;
                farArr[i] = m_levels[i].farDistance;
            } else {
                mu.vsmLevelVP[i] = glm::mat4(1.0f);
                farArr[i] = 0.0f;
            }
        }
        mu.camPos = glm::vec4(camPos, 0.0f);
        mu.lightDir = glm::vec4(L, 0.0f);
        mu.vsmLevelFar = glm::vec4(farArr[0], farArr[1], farArr[2], farArr[3]);
        mu.params = glm::vec4(m_blendBand, float(m_pagesPerAxis), float(kMarkStride),
                              float(m_levelCount));
        mu.screenSize = glm::ivec4((int)m_extent.width, (int)m_extent.height, 0, 0);
        writeUbo(slotData.markUbo, &mu, sizeof(mu));
    } else {
        discardPendingMarks();
    }
    if (!consumed) selectPagesFrustumAll(view, unjitteredProj);
    sortRequestedPagesByDistance(camPos);

    bool levelNeedsWork[kMaxLevels] = {};
    bool anyNeedsWork = false;
    for (int Lv = 0; Lv < m_levelCount; ++Lv) {
        LevelState& lv = m_levels[Lv];
        for (uint32_t page : lv.requested) {
            if (lv.vToPhys[page] < 0 || !lv.valid[page]) {
                levelNeedsWork[Lv] = true;
                anyNeedsWork = true;
                break;
            }
        }
    }
    // 只对「尚未映射/失效 且 静态桶未缓存」的请求页才需要重建桶；动态 caster 标脏的页
    // 仅令 valid=0 而桶仍有效，无需每帧重收集/重分桶全部 caster。
    bool bucketNeedsWork[kMaxLevels] = {};
    bool anyBucketWork = false;
    for (int Lv = 0; Lv < m_levelCount; ++Lv) {
        if (!levelNeedsWork[Lv]) continue;
        LevelState& lv = m_levels[Lv];
        for (uint32_t page : lv.requested) {
            if (lv.vToPhys[page] >= 0 && lv.valid[page]) continue;
            if (page < lv.bucketValid.size() && lv.bucketValid[page]) continue;
            bucketNeedsWork[Lv] = true;
            anyBucketWork = true;
            break;
        }
    }
    if (anyBucketWork) {
        PROFILE_SCOPE("vsm.collectCasters");
        chunkRenderer.collectShadowCasterSections(m_casters);
    }
    buildPageBuckets(bucketNeedsWork);
    updatePageCache();
    buildDirtyPageCommands();

    // 脏页在录制阶段会被清空并写入新内容：CPU 侧同步置 valid（供页表上传）
    m_frameHasDirtyPages = false;
    for (int Lv = 0; Lv < m_levelCount; ++Lv) {
        LevelState& lv = m_levels[Lv];
        if (!lv.dirty.empty()) m_frameHasDirtyPages = true;
        for (uint32_t pi : lv.dirty) {
            const uint32_t page = lv.requested[pi];
            const int32_t phys = lv.vToPhys[page];
            if (phys >= 0) {
                lv.valid[page] = 1;
                m_tableNeedsUpload = true;
            }
        }
    }
    if (m_tableNeedsUpload) rebuildPageTableCPU();

    // 写本帧槽逐页间接命令 / sectionBases 缓冲
    {
        std::string err;
        if (!m_pageCmds.empty()) {
            const VkDeviceSize bytes =
                (VkDeviceSize)m_pageCmds.size() * sizeof(ChunkDrawCommand);
            if (ensureHostBuffer(slotData.indirect, bytes,
                                 VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, &err) &&
                slotData.indirect.mapped()) {
                std::memcpy(slotData.indirect.mapped(), m_pageCmds.data(),
                            (size_t)bytes);
                slotData.indirect.flush(0, VK_WHOLE_SIZE);
            }
        }
        if (!m_pageBases.empty()) {
            const VkDeviceSize bytes = (VkDeviceSize)m_pageBases.size() * sizeof(glm::vec4);
            if (ensureHostBuffer(slotData.sectionBases, bytes,
                                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &err) &&
                slotData.sectionBases.mapped()) {
                std::memcpy(slotData.sectionBases.mapped(), m_pageBases.data(),
                            (size_t)bytes);
                slotData.sectionBases.flush(0, VK_WHOLE_SIZE);
            }
        }
    }

    Profiler::addCounter("vsm.pagesFrustum",   (int64_t)m_stats.pagesFrustum);
    Profiler::addCounter("vsm.pagesRequested", (int64_t)m_stats.pagesRequested);
    Profiler::addCounter("vsm.pagesReused",    (int64_t)m_stats.pagesReused);
    Profiler::addCounter("vsm.pagesAllocated", (int64_t)m_stats.pagesAllocated);
    Profiler::addCounter("vsm.pagesEvicted",   (int64_t)m_stats.pagesEvicted);
    Profiler::addCounter("vsm.pagesRendered",  (int64_t)m_stats.pagesRendered);
    Profiler::addCounter("vsm.poolUsed",       (int64_t)m_stats.poolUsed);
    Profiler::addCounter("vsm.overflowPages",  (int64_t)m_stats.overflowPages);
    Profiler::addCounter("vsm.drawCalls",      (int64_t)m_stats.drawCalls);

    m_lastCamPos = camPos;
    m_lastLightDir = L;
    m_lastView = view;
    m_prevDynBounds = m_dynamicCasterBounds;
    m_staticFrameValid = true;
    m_staticSkipFrames = 0;

    finalizeSlot(frameSlot, view, geoProj, viewPosBlend, sunDirIntensity, visFrame,
                 chunkRenderer);
}

// ============================================================================
// 录制
// ============================================================================

void VkVirtualShadowMap::recordMarkPass(VkCommandBuffer cmd, uint32_t frameSlot) {
    if (!m_initialized || !m_frameDispatchMark) return;
    if (frameSlot >= kFrameOverlap) return;
    SlotData& s = m_slots[frameSlot];
    if (m_markPipeline == VK_NULL_HANDLE || !s.requestSSBO.valid() ||
        !s.markReadback.valid() || s.markSet0 == VK_NULL_HANDLE ||
        s.markSet1 == VK_NULL_HANDLE) {
        return;
    }

    const size_t P2 = (size_t)m_pagesPerAxis * m_pagesPerAxis;
    const VkDeviceSize reqBytes =
        std::max<VkDeviceSize>(4, (VkDeviceSize)m_levelCount * P2 * sizeof(uint32_t));

    cmdBeginLabel(cmd, "VsmPageMark");

    // 1) 清零页请求位图
    vkCmdFillBuffer(cmd, s.requestSSBO.buffer(), 0, reqBytes, 0u);
    cmdBufferBarrier(cmd, s.requestSSBO.buffer(), 0, VK_WHOLE_SIZE,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                     VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);

    // 2) compute 标记
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_markPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            m_markLayout.pipelineLayout, 0, 1, &s.markSet0, 0, nullptr);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            m_markLayout.pipelineLayout, 1, 1, &s.markSet1, 0, nullptr);
    const uint32_t gx = (m_extent.width + 7u) / 8u;
    const uint32_t gy = (m_extent.height + 7u) / 8u;
    vkCmdDispatch(cmd, gx, gy, 1);

    // 3) 屏障：compute 写 → 拷贝读 + 可见度调试读
    cmdBufferBarrier(cmd, s.requestSSBO.buffer(), 0, VK_WHOLE_SIZE,
                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                     VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);

    // 4) 拷贝到本帧槽读回缓冲（下一次同帧槽运行时 CPU 消费）
    VkBufferCopy region{};
    region.srcOffset = 0;
    region.dstOffset = 0;
    region.size = reqBytes;
    vkCmdCopyBuffer(cmd, s.requestSSBO.buffer(), s.markReadback.buffer(), 1, &region);
    cmdBufferBarrier(cmd, s.markReadback.buffer(), 0, VK_WHOLE_SIZE,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);

    cmdEndLabel(cmd);
}

void VkVirtualShadowMap::recordPageDepth(VkCommandBuffer cmd, uint32_t frameSlot,
                                         VkChunkRenderer& chunkRenderer) {
    if (!m_initialized || !m_frameHasDirtyPages || !m_poolTex.valid()) return;
    if (frameSlot >= kFrameOverlap) return;
    SlotData& s = m_slots[frameSlot];
    if (m_depthPipeline == VK_NULL_HANDLE || !s.indirect.valid()) return;

    const uint32_t poolSize = (uint32_t)(m_poolRows * m_pageTexels);
    const VkPipelineStageFlags2 depthStages =
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;

    cmdBeginLabel(cmd, "VsmPageDepth");

    // 页池：SHADER_READ -> DEPTH_ATTACHMENT（保留其它页内容）
    cmdImageBarrier(cmd, m_poolTex.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                    depthStages,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
                    0, 1, 0, 1);

    // 本帧 host 写入的 per-page 间接命令/基址缓冲对绘制可见
    cmdBufferBarrier(cmd, s.indirect.buffer(), 0, VK_WHOLE_SIZE,
                     VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                     VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    cmdBufferBarrier(cmd, s.sectionBases.buffer(), 0, VK_WHOLE_SIZE,
                     VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                     VK_ACCESS_2_SHADER_READ_BIT);

    VkRenderingAttachmentInfo depthAttachment{};
    depthAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    depthAttachment.imageView = m_poolTex.view();
    depthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

    VkRenderingInfo info{};
    info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    info.renderArea.offset = { 0, 0 };
    info.renderArea.extent = { poolSize, poolSize };
    info.layerCount = 1;
    info.colorAttachmentCount = 0;
    info.pDepthAttachment = &depthAttachment;

    vkCmdBeginRendering(cmd, &info);

    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        const float halfExtent = lv.extent * 0.5f;

        for (uint32_t pi : lv.dirty) {
            const uint32_t page = lv.requested[pi];
            const int32_t phys = lv.vToPhys[page];
            if (phys < 0) continue;

            const int physX = (int)phys % m_poolRows;
            const int physY = (int)phys / m_poolRows;
            const int32_t vx = physX * m_pageTexels;
            const int32_t vy = physY * m_pageTexels;

            VkViewport vp{};
            vp.x = (float)vx;
            vp.y = (float)vy;
            vp.width = (float)m_pageTexels;
            vp.height = (float)m_pageTexels;
            vp.minDepth = 0.0f;
            vp.maxDepth = 1.0f;
            vkCmdSetViewport(cmd, 0, 1, &vp);

            VkRect2D sc{};
            sc.offset = { vx, vy };
            sc.extent = { (uint32_t)m_pageTexels, (uint32_t)m_pageTexels };
            vkCmdSetScissor(cmd, 0, 1, &sc);

            // 清该页深度区域到 1.0（其余页保持缓存内容）
            VkClearAttachment clearAtt{};
            clearAtt.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            clearAtt.clearValue.depthStencil.depth = 1.0f;
            clearAtt.clearValue.depthStencil.stencil = 0;
            VkClearRect clearRect{};
            clearRect.rect = sc;
            clearRect.baseArrayLayer = 0;
            clearRect.layerCount = 1;
            vkCmdClearAttachments(cmd, 1, &clearAtt, 1, &clearRect);

            const int px = (int)page % m_pagesPerAxis;
            const int py = (int)page / m_pagesPerAxis;
            const float x0 = -halfExtent + px * lv.pageWorld;
            const float y0 = -halfExtent + py * lv.pageWorld;
            // Vulkan 裁剪空间深度 [0,1]：RH + ZO 正交投影（与 levelProj 一致）
            glm::mat4 pageProj = glm::orthoRH_ZO(x0, x0 + lv.pageWorld,
                                                 y0, y0 + lv.pageWorld,
                                                 0.0f, lv.depthRange);
            glm::mat4 pageVP = pageProj * lv.lightView;

            const PageRange& range = lv.ranges[pi];
            if (range.count > 0) {
                chunkRenderer.recordIndirectRangeDepth(
                    cmd, m_depthPipeline, m_depthLayout.pipelineLayout, s.depthSet,
                    s.indirect.buffer(), range.offset, range.count, pageVP,
                    (int)range.offset);
            }

            // 动态 caster（玩家模型）：本页被玩家 AABB 覆盖时绘制（页正交投影自动裁剪）
            if (m_extraCasterDraw && lv.dynamic[page]) {
                m_extraCasterDraw(cmd, pageVP);
            }
        }
    }

    vkCmdEndRendering(cmd);

    // 页池：DEPTH_ATTACHMENT -> SHADER_READ
    cmdImageBarrier(cmd, m_poolTex.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                    VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    depthStages, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_2_SHADER_READ_BIT,
                    0, 1, 0, 1);

    cmdEndLabel(cmd);
}

void VkVirtualShadowMap::recordVisibility(VkCommandBuffer cmd, uint32_t frameSlot,
                                          VkImage outVisImage, VkImageView outVisView,
                                          VkExtent2D outExtent) {
    if (!m_initialized || m_visPipeline == VK_NULL_HANDLE) return;
    if (frameSlot >= kFrameOverlap) return;
    SlotData& s = m_slots[frameSlot];

    const RuntimeConfig& rc = RuntimeConfig::get();
    // outVisImage 现在由 VkShadowPass 提供（已经是半分辨率可见度目标），
    // 不再需要 VSM 内部再降一次分辨率 + blit；直接渲染到 outVisImage。
    const bool useHalf = false;
    const VkImage targetImage = outVisImage;
    const VkImageView targetView = outVisView;
    const VkExtent2D targetExtent = outExtent;

    cmdBeginLabel(cmd, "VsmVisibility");

    cmdImageBarrier(cmd, targetImage, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    VkRenderingAttachmentInfo att{};
    att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    att.imageView = targetView;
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
    info.renderArea.extent = targetExtent;
    info.layerCount = 1;
    info.colorAttachmentCount = 1;
    info.pColorAttachments = &att;

    vkCmdBeginRendering(cmd, &info);

    VkViewport vp{};
    vp.x = 0.0f;
    vp.y = 0.0f;
    vp.width = (float)targetExtent.width;
    vp.height = (float)targetExtent.height;
    vp.minDepth = 0.0f;
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &vp);

    VkRect2D sc{};
    sc.offset = { 0, 0 };
    sc.extent = targetExtent;
    vkCmdSetScissor(cmd, 0, 1, &sc);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_visPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_visLayout.pipelineLayout,
                            0, 1, &s.visSet0, 0, nullptr);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_visLayout.pipelineLayout,
                            1, 1, &s.visSet1, 0, nullptr);
    vkCmdDraw(cmd, 3, 1, 0, 0);

    vkCmdEndRendering(cmd);

    if (useHalf) {
        // 半分辨率：TRANSFER_SRC，线性 blit 放大到全分辨率可见度图
        cmdImageBarrier(cmd, targetImage, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);

        cmdImageBarrier(cmd, outVisImage, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

        VkImageBlit blit{};
        blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.srcSubresource.mipLevel = 0;
        blit.srcSubresource.baseArrayLayer = 0;
        blit.srcSubresource.layerCount = 1;
        blit.srcOffsets[0] = { 0, 0, 0 };
        blit.srcOffsets[1] = { (int32_t)targetExtent.width, (int32_t)targetExtent.height, 1 };
        blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.dstSubresource.mipLevel = 0;
        blit.dstSubresource.baseArrayLayer = 0;
        blit.dstSubresource.layerCount = 1;
        blit.dstOffsets[0] = { 0, 0, 0 };
        blit.dstOffsets[1] = { (int32_t)outExtent.width, (int32_t)outExtent.height, 1 };
        vkCmdBlitImage(cmd, targetImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       outVisImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                       VK_FILTER_LINEAR);

        cmdImageBarrier(cmd, outVisImage, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT);
    } else {
        cmdColorAttachmentToShaderRead(cmd, outVisImage);
    }

    cmdEndLabel(cmd);
}

#if IMC_TEST_HARNESS
// ============================================================================
// 自动化测试：导出 CPU 侧 VSM 状态（与 GL 版 dumpStateJson 相同 JSON 格式）
// ============================================================================

bool VkVirtualShadowMap::dumpStateJson(const std::string& path) const {
    std::error_code ec;
    std::filesystem::path out(std::u8string(path.begin(), path.end()));
    if (out.has_parent_path()) std::filesystem::create_directories(out.parent_path(), ec);

    std::ofstream f(out, std::ios::binary);
    if (!f) return false;

    auto writeMat = [&](const glm::mat4& m) {
        f << "[";
        bool first = true;
        for (int c = 0; c < 4; ++c) {
            for (int r = 0; r < 4; ++r) {
                if (!first) f << ",";
                first = false;
                f << m[c][r];
            }
        }
        f << "]";
    };

    auto writeStats = [&](const Stats& s) {
        f << "{\"pagesRequested\":" << s.pagesRequested
          << ",\"pagesFrustum\":" << s.pagesFrustum
          << ",\"pagesReused\":" << s.pagesReused
          << ",\"pagesAllocated\":" << s.pagesAllocated
          << ",\"pagesEvicted\":" << s.pagesEvicted
          << ",\"pagesRendered\":" << s.pagesRendered
          << ",\"poolUsed\":" << s.poolUsed
          << ",\"overflowPages\":" << s.overflowPages
          << ",\"drawCalls\":" << s.drawCalls
          << ",\"cacheHitRate\":" << s.cacheHitRate << "}";
    };

    auto writeU32Vec = [&](const std::vector<uint32_t>& v) {
        f << "[";
        for (size_t i = 0; i < v.size(); ++i) {
            if (i) f << ",";
            f << v[i];
        }
        f << "]";
    };

    auto writeU8Vec = [&](const std::vector<uint8_t>& v) {
        f << "[";
        for (size_t i = 0; i < v.size(); ++i) {
            if (i) f << ",";
            f << (int)v[i];
        }
        f << "]";
    };

    auto writeI32Vec = [&](const std::vector<int32_t>& v) {
        f << "[";
        for (size_t i = 0; i < v.size(); ++i) {
            if (i) f << ",";
            f << v[i];
        }
        f << "]";
    };

    f << "{";
    f << "\"pageTexels\":" << m_pageTexels
      << ",\"poolRows\":" << m_poolRows
      << ",\"poolPagesEffective\":" << m_poolPagesEff
      << ",\"pagesPerAxis\":" << m_pagesPerAxis
      << ",\"levelCount\":" << m_levelCount
      << ",\"innerPageWorld\":" << m_innerPageWorld
      << ",\"outerExtent\":" << m_outerExtent
      << ",\"blendBand\":" << m_blendBand
      << ",\"frameCounter\":" << m_frameCounter
      << ",\"matricesReady\":" << (m_matricesReady ? 1 : 0)
      << ",\"levelLightDir\":[" << m_levelLightDir.x << "," << m_levelLightDir.y
      << "," << m_levelLightDir.z << "]"
      << ",\"resourcesDirty\":" << (m_resourcesDirty ? 1 : 0)
      << ",\"globalStats\":";
    writeStats(m_stats);
    f << ",\"pageTableCPU\":";
    writeU32Vec(m_pageTableCPU);
    f << ",\"requestRaw\":";
    writeU32Vec(m_requestRaw);
    f << ",\"markMask\":";
    writeU8Vec(m_markMask);
    f << ",\"freePhys\":";
    writeU32Vec(m_freePhys);
    f << ",\"levels\":[";

    for (int i = 0; i < m_levelCount; ++i) {
        const LevelState& lv = m_levels[i];
        if (i) f << ",";
        f << "{";
        f << "\"level\":" << i
          << ",\"extent\":" << lv.extent
          << ",\"pageWorld\":" << lv.pageWorld
          << ",\"r\":" << lv.r
          << ",\"depthRange\":" << lv.depthRange
          << ",\"farDistance\":" << lv.farDistance
          << ",\"texelWorld\":" << lv.texelWorld
          << ",\"basePageX\":" << lv.basePageX
          << ",\"basePageY\":" << lv.basePageY
          << ",\"matrixReady\":" << (lv.matrixReady ? 1 : 0)
          << ",\"tableDirty\":" << (lv.tableDirty ? 1 : 0)
          << ",\"center\":[" << lv.center.x << "," << lv.center.y << "," << lv.center.z << "]"
          << ",\"lightView\":";
        writeMat(lv.lightView);
        f << ",\"lightProj\":";
        writeMat(lv.lightProj);
        f << ",\"levelVP\":";
        writeMat(lv.levelVP);
        f << ",\"stats\":";
        writeStats(lv.stats);
        f << ",\"vToPhys\":";
        writeI32Vec(lv.vToPhys);
        f << ",\"lastFrame\":";
        writeU32Vec(lv.lastFrame);
        f << ",\"valid\":";
        writeU8Vec(lv.valid);
        f << ",\"dynamic\":";
        writeU8Vec(lv.dynamic);
        f << ",\"requested\":";
        writeU32Vec(lv.requested);
        f << ",\"dirty\":";
        writeU32Vec(lv.dirty);
        f << "}";
    }
    f << "]";
    f << "}";
    return true;
}
#endif // IMC_TEST_HARNESS

} // namespace render::vk
