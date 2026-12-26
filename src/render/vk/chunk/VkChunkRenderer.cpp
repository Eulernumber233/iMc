#include "VkChunkRenderer.h"
#include "../VkContext.h"
#include "../util/VkUtils.h"
#include "../util/VkDebugLabels.h"
#include "../objects/VkTextureMgr.h"
#include "../../../chunk/ChunkManager.h"
#include "../../../chunk/Chunk.h"
#include "../../../chunk/Section.h"
#include "../../../chunk/BlockModel.h"
#include "../../../Camera.h"
#include "../../../RuntimeConfig.h"
#include "../../../chunk/light/LightCache.h"
#include "../../../debug/Profiler.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>

#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace render::vk {
namespace {

constexpr int kEvictMarginChunks = 2;

inline int lowestBitIndex(uint32_t v) {
#ifdef _MSC_VER
    unsigned long idx;
    _BitScanForward(&idx, v);
    return static_cast<int>(idx);
#else
    return __builtin_ctz(v);
#endif
}

struct ChunkFaceVertex {
    glm::vec3 position;
    glm::vec3 normal;
    glm::vec2 texCoord;
};
static_assert(sizeof(ChunkFaceVertex) == 32, "ChunkFaceVertex 布局须与顶点属性偏移一致");

void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

// 与 GL ChunkRenderer::uploadLightSSBOs 一致的光照 section 范围计算
void computeCameraLightRange(const ChunkManager& cm, glm::ivec3& outMin, glm::ivec3& outMax) {
    const glm::vec3 camPos = cm.getLastVisCameraPos();
    const int R = cm.getRenderRadius();
    const int camSecX = static_cast<int>(std::floor(camPos.x / 16.0f));
    const int camSecY = glm::clamp(static_cast<int>(std::floor(camPos.y / 16.0f)),
                                   0, Chunk::SECTION_COUNT - 1);
    const int camSecZ = static_cast<int>(std::floor(camPos.z / 16.0f));
    outMin = glm::ivec3(camSecX - R, 0, camSecZ - R);
    outMax = glm::ivec3(camSecX + R, Chunk::SECTION_COUNT - 1, camSecZ + R);
}

} // namespace

VkChunkRenderer::VkChunkRenderer() = default;

VkChunkRenderer::~VkChunkRenderer() {
    shutdown();
}

// ============================================================================
// 初始化 / 销毁
// ============================================================================

bool VkChunkRenderer::initialize(VkTextureMgr* textures, const std::vector<VkFormat>& colorFormats,
                                 VkFormat depthFormat, int renderRadius, std::string* err) {
    if (m_initialized) return true;
    if (!isContextInitialized()) {
        setError(err, "VkChunkRenderer::initialize: Vulkan 上下文未初始化");
        return false;
    }
    if (!textures || !textures->isInitialized() ||
        textures->blockArray().image == VK_NULL_HANDLE) {
        setError(err, "VkChunkRenderer::initialize: 方块纹理数组尚未初始化");
        return false;
    }
    m_textures = textures;
    m_renderRadius = renderRadius;

    do {
        if (!m_uploadManager.init(err)) break;

        if (!m_gbufferVert.init(device(), "shader/spv/chunk/g_buffer.vert.spv",
                                VK_SHADER_STAGE_VERTEX_BIT, err)) break;
        if (!m_gbufferFrag.init(device(), "shader/spv/chunk/g_buffer.frag.spv",
                                VK_SHADER_STAGE_FRAGMENT_BIT, err)) break;
        if (!m_cullShader.init(device(), "shader/spv/chunk/frustum_cull.comp.spv",
                               VK_SHADER_STAGE_COMPUTE_BIT, err)) break;
        if (!m_depthVert.init(device(), "shader/spv/passes/shadow_mapping_depth.vert.spv",
                              VK_SHADER_STAGE_VERTEX_BIT, err)) break;
        if (!m_depthFrag.init(device(), "shader/spv/passes/shadow_mapping_depth.frag.spv",
                              VK_SHADER_STAGE_FRAGMENT_BIT, err)) break;

        if (!buildReflectedLayout(device(), { &m_gbufferVert, &m_gbufferFrag },
                                  &m_gbufferLayout, err)) break;
        if (!buildReflectedLayout(device(), { &m_cullShader }, &m_cullLayout, err)) break;
        if (!buildReflectedLayout(device(), { &m_depthVert, &m_depthFrag },
                                  &m_depthLayout, err)) break;

        if (m_gbufferLayout.setLayouts.size() < 4) {
            setError(err, "区块 G-Buffer 着色器反射出的 set 数量不足（需要 set 0..3）");
            break;
        }
        if (m_cullLayout.setLayouts.empty()) {
            setError(err, "视锥剔除着色器反射失败（缺少 set 0）");
            break;
        }
        if (m_depthLayout.setLayouts.size() < 4 ||
            m_depthLayout.setLayouts[3] == VK_NULL_HANDLE) {
            setError(err, "阴影深度着色器反射失败（缺少 set 3）");
            break;
        }

        if (!createStaticBuffers(err)) break;
        if (!createDescriptors(err)) break;
        if (!createPipelines(colorFormats, depthFormat, err)) break;

        // 实例 arena：按 section 1.5x oversize 余量估算初始容量。
        // 旧估算 1024/chunk 在 render_radius=16、约 74 万实例时实际占用已逼近上限
        // （slot 分配自带 1.5x oversize），流式加载时会触发 arena.grow（vkDeviceWaitIdle +
        // 全缓冲拷贝，实测约 20ms 卡顿）。提高到 2048/chunk 留足余量（约 18MB）。
        const uint32_t initialInstances = std::max<uint32_t>(
            1u << 16, static_cast<uint32_t>((2 * renderRadius + 1) * (2 * renderRadius + 1) * 2048));
        if (!m_arena.initialize(initialInstances, &m_uploadManager, err)) break;
        if (!ensureLightBuffer(m_lightSSBO, 256 * SectionLightCache::BYTES,
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                               256 * SectionLightCache::BYTES)) {
            setError(err, "VkChunkRenderer: 创建光照 SSBO 失败");
            break;
        }
        if (!ensureLightBuffer(m_sectionMapSSBO, 256 * sizeof(int32_t),
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                               256 * sizeof(int32_t))) {
            setError(err, "VkChunkRenderer: 创建 section map SSBO 失败");
            break;
        }

        // 每帧槽固定尺寸 UBO 与小缓冲
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            FrameSlotData& fs = m_slots[slot];
            if (!ensureHostBuffer(fs.frameUniforms, sizeof(ChunkFrameGlobals),
                                  VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, err)) break;
            if (!ensureHostBuffer(fs.cullParams, sizeof(CullParams),
                                  VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, err)) break;
            if (!ensureHostBuffer(fs.sectionBases, 256,
                                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, err)) break;
            if (!ensureHostBuffer(fs.indirect, 256,
                                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, err)) break;
            fs.frameSet = m_allocator.allocate(m_gbufferLayout.setLayouts[0]);
            fs.sectionSet = m_allocator.allocate(m_gbufferLayout.setLayouts[3]);
            fs.cullSet = m_allocator.allocate(m_cullLayout.setLayouts[0]);
            fs.depthSet = m_allocator.allocate(m_depthLayout.setLayouts[3]);
            if (fs.frameSet == VK_NULL_HANDLE || fs.sectionSet == VK_NULL_HANDLE ||
                fs.cullSet == VK_NULL_HANDLE || fs.depthSet == VK_NULL_HANDLE) {
                setError(err, "VkChunkRenderer: 描述符 set 分配失败");
                break;
            }
            updateSlotDescriptors(slot);
        }
        if (err && !err->empty()) break;

        setObjectName(device(), VK_OBJECT_TYPE_PIPELINE, (uint64_t)m_gbufferPipeline,
                      "Pipeline_ChunkGBuffer");
        setObjectName(device(), VK_OBJECT_TYPE_PIPELINE, (uint64_t)m_cullPipeline,
                      "Pipeline_FrustumCull");
        setObjectName(device(), VK_OBJECT_TYPE_PIPELINE, (uint64_t)m_depthPipeline,
                      "Pipeline_ChunkShadowDepth");
        setObjectName(device(), VK_OBJECT_TYPE_BUFFER, (uint64_t)m_quadVertexBuffer.buffer(),
                      "ChunkQuadVB");
        setObjectName(device(), VK_OBJECT_TYPE_BUFFER, (uint64_t)m_quadIndexBuffer.buffer(),
                      "ChunkQuadIB");
        setObjectName(device(), VK_OBJECT_TYPE_BUFFER, (uint64_t)m_quadTable.buffer(),
                      "BlockQuadTable");
        setObjectName(device(), VK_OBJECT_TYPE_BUFFER, (uint64_t)m_endLayerLookup.buffer(),
                      "EndLayerLookup");

        m_initialized = true;
        std::cout << "[Vulkan] VkChunkRenderer 初始化完成（GPU 视锥剔除 + MDI/Indirect，arena 初始容量 "
                  << m_arena.capacity() << " 实例）" << std::endl;
        return true;
    } while (false);

    shutdown();
    return false;
}

void VkChunkRenderer::shutdown() {
    m_fullCommands.clear();
    m_sectionBases.clear();
    m_sectionSlots.clear();
    m_chunkManagerForQueries = nullptr;
    m_frameHasArenaUploads = false;
#if IMC_SHADOW_VSM
    m_shadowGeometryChanges.clear();
    m_shadowFullInvalidate = false;
#endif
    m_initialized = false;

    if (!isContextInitialized()) {
        for (auto& s : m_slots) s = FrameSlotData{};
        return;
    }

    // 调用方（VkRenderSystem::shutdown）已保证设备空闲
    destroyPipelines();
    destroyDescriptors();

    for (auto& s : m_slots) s = FrameSlotData{};
    m_quadVertexBuffer.destroy();
    m_quadIndexBuffer.destroy();
    m_quadTable.destroy();
    m_endLayerLookup.destroy();
    m_lightSSBO.destroy();
    m_sectionMapSSBO.destroy();
    m_lightSlotMap.clear();
    m_lightFreeSlots.clear();
    m_lightNextSlot = 0;
    m_arena.shutdown();
    m_uploadManager.shutdown();
    m_gbufferLayout.destroy(device());
    m_cullLayout.destroy(device());
    m_depthLayout.destroy(device());
    m_gbufferVert.destroy();
    m_gbufferFrag.destroy();
    m_cullShader.destroy();
    m_depthVert.destroy();
    m_depthFrag.destroy();
    m_textures = nullptr;
}

bool VkChunkRenderer::createStaticBuffers(std::string* err) {
    // 单位面片（+Z，局部 [-0.5,0.5]²），与 GL BlockRenderer::createFaceVertices 一致
    const ChunkFaceVertex vertices[4] = {
        { { -0.5f, -0.5f, 0.0f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 1.0f } },
        { {  0.5f, -0.5f, 0.0f }, { 0.0f, 0.0f, 1.0f }, { 1.0f, 1.0f } },
        { {  0.5f,  0.5f, 0.0f }, { 0.0f, 0.0f, 1.0f }, { 1.0f, 0.0f } },
        { { -0.5f,  0.5f, 0.0f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f } },
    };
    const uint32_t indices[6] = { 0, 1, 2, 0, 2, 3 };

    if (!m_quadVertexBuffer.create(sizeof(vertices),
                                   VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                   err)) {
        return false;
    }
    if (!m_uploadManager.uploadBuffer(m_quadVertexBuffer.buffer(), 0, vertices,
                                      sizeof(vertices), err)) {
        return false;
    }
    if (!m_quadIndexBuffer.create(sizeof(indices),
                                  VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                  err)) {
        return false;
    }
    if (!m_uploadManager.uploadBuffer(m_quadIndexBuffer.buffer(), 0, indices,
                                      sizeof(indices), err)) {
        return false;
    }

    // 模型 quad 表（BlockModelRegistry 烘焙，静态只读）
    const auto& quads = BlockModelRegistry::instance().gpuQuads();
    VkDeviceSize quadBytes = static_cast<VkDeviceSize>(quads.size()) * sizeof(GpuQuad);
    const VkDeviceSize quadAlloc = std::max<VkDeviceSize>(quadBytes, 128);
    if (!m_quadTable.create(quadAlloc,
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            err)) {
        return false;
    }
    if (quadBytes > 0) {
        if (!m_uploadManager.uploadBuffer(m_quadTable.buffer(), 0, quads.data(),
                                          quadBytes, err)) {
            return false;
        }
    } else {
        std::vector<uint8_t> zeros(static_cast<size_t>(quadAlloc), 0);
        if (!m_uploadManager.uploadBuffer(m_quadTable.buffer(), 0, zeros.data(),
                                          quadAlloc, err)) {
            return false;
        }
    }

    // 端面纹理层查表（int[256]）
    int lookup[256] = {};
    const int* srcLookup = BlockFaceType::getEndLayerLookup();
    if (srcLookup) {
        std::memcpy(lookup, srcLookup, sizeof(lookup));
    }
    if (!m_endLayerLookup.create(sizeof(lookup),
                                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                     VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 err)) {
        return false;
    }
    if (!m_uploadManager.uploadBuffer(m_endLayerLookup.buffer(), 0, lookup,
                                      sizeof(lookup), err)) {
        return false;
    }
    return true;
}

bool VkChunkRenderer::createDescriptors(std::string* err) {
    m_allocator.init(device(), 32,
                     { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2.0f },
                       { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6.0f },
                       { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1.0f } });

    m_textureSet = m_allocator.allocate(m_gbufferLayout.setLayouts[2]);
    if (m_textureSet == VK_NULL_HANDLE) {
        setError(err, "VkChunkRenderer: 纹理描述符 set 分配失败");
        return false;
    }

    const VkTextureMgr::BlockArrayInfo& block = m_textures->blockArray();
    VkDescriptorImageInfo imageInfo{};
    imageInfo.sampler = block.sampler;
    imageInfo.imageView = block.view;
    imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = m_textureSet;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &imageInfo;
    vkUpdateDescriptorSets(device(), 1, &write, 0, nullptr);
    return true;
}

void VkChunkRenderer::destroyDescriptors() {
    m_allocator.destroy();
    m_textureSet = VK_NULL_HANDLE;
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        m_slots[slot].frameSet = VK_NULL_HANDLE;
        m_slots[slot].sectionSet = VK_NULL_HANDLE;
        m_slots[slot].cullSet = VK_NULL_HANDLE;
        m_slots[slot].depthSet = VK_NULL_HANDLE;
    }
}

bool VkChunkRenderer::createPipelines(const std::vector<VkFormat>& colorFormats,
                                      VkFormat depthFormat, std::string* err) {
    // ---- G-Buffer 区块实例化管线 ----
    {
        GraphicsPipelineDesc desc;
        desc.layout = m_gbufferLayout.pipelineLayout;
        desc.shaders = { &m_gbufferVert, &m_gbufferFrag };
        desc.colorFormats = colorFormats;
        desc.depthFormat = depthFormat;

        VkVertexInputBindingDescription bindings[2]{};
        bindings[0].binding = 0;
        bindings[0].stride = sizeof(ChunkFaceVertex);
        bindings[0].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        bindings[1].binding = 1;
        bindings[1].stride = sizeof(InstanceData);
        bindings[1].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
        desc.vertexBindings.assign(bindings, bindings + 2);

        VkVertexInputAttributeDescription attrs[6]{};
        attrs[0].location = 0;
        attrs[0].binding = 0;
        attrs[0].format = VK_FORMAT_R32G32B32_SFLOAT;
        attrs[0].offset = static_cast<uint32_t>(offsetof(ChunkFaceVertex, position));
        attrs[1].location = 1;
        attrs[1].binding = 0;
        attrs[1].format = VK_FORMAT_R32G32B32_SFLOAT;
        attrs[1].offset = static_cast<uint32_t>(offsetof(ChunkFaceVertex, normal));
        attrs[2].location = 2;
        attrs[2].binding = 0;
        attrs[2].format = VK_FORMAT_R32G32_SFLOAT;
        attrs[2].offset = static_cast<uint32_t>(offsetof(ChunkFaceVertex, texCoord));
        attrs[3].location = 5;
        attrs[3].binding = 1;
        attrs[3].format = VK_FORMAT_R32_UINT;
        attrs[3].offset = static_cast<uint32_t>(offsetof(InstanceData, packed));
        attrs[4].location = 7;
        attrs[4].binding = 1;
        attrs[4].format = VK_FORMAT_R16_UINT;
        attrs[4].offset = static_cast<uint32_t>(offsetof(InstanceData, blockType));
        attrs[5].location = 8;
        attrs[5].binding = 1;
        attrs[5].format = VK_FORMAT_R16_UINT;
        attrs[5].offset = static_cast<uint32_t>(offsetof(InstanceData, textureLayer));
        desc.vertexAttributes.assign(attrs, attrs + 6);

        // 绕序约定（实测）：投影矩阵已做 Y 翻转 + Vulkan 帧缓冲 Y 向下，
        // 两次翻转抵消后与 GL 一致（CCW 为正面），故背面剔除使用 COUNTER_CLOCKWISE。
        desc.cullMode = VK_CULL_MODE_BACK_BIT;
        desc.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        desc.depthTestEnable = true;
        desc.depthWriteEnable = true;
        desc.depthCompareOp = VK_COMPARE_OP_LESS;

        m_gbufferPipeline = createGraphicsPipeline(device(), desc, VK_NULL_HANDLE, err);
        if (m_gbufferPipeline == VK_NULL_HANDLE) return false;
    }

    // ---- 视锥剔除 compute 管线 ----
    m_cullPipeline = createComputePipeline(device(), m_cullLayout.pipelineLayout, m_cullShader,
                                           VK_NULL_HANDLE, err);
    if (m_cullPipeline == VK_NULL_HANDLE) return false;

    // ---- CSM 阴影深度管线（无颜色附件，仅深度；lightSpaceMatrix 走 push constant）----
    {
        GraphicsPipelineDesc desc;
        desc.layout = m_depthLayout.pipelineLayout;
        desc.shaders = { &m_depthVert, &m_depthFrag };
        desc.colorFormats.clear();
        desc.depthFormat = depthFormat;

        VkVertexInputBindingDescription bindings[2]{};
        bindings[0].binding = 0;
        bindings[0].stride = sizeof(ChunkFaceVertex);
        bindings[0].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        bindings[1].binding = 1;
        bindings[1].stride = sizeof(InstanceData);
        bindings[1].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
        desc.vertexBindings.assign(bindings, bindings + 2);

        VkVertexInputAttributeDescription attrs[3]{};
        attrs[0].location = 0;
        attrs[0].binding = 0;
        attrs[0].format = VK_FORMAT_R32G32B32_SFLOAT;
        attrs[0].offset = static_cast<uint32_t>(offsetof(ChunkFaceVertex, position));
        attrs[1].location = 5;
        attrs[1].binding = 1;
        attrs[1].format = VK_FORMAT_R32_UINT;
        attrs[1].offset = static_cast<uint32_t>(offsetof(InstanceData, packed));
        attrs[2].location = 7;
        attrs[2].binding = 1;
        attrs[2].format = VK_FORMAT_R16_UINT;
        attrs[2].offset = static_cast<uint32_t>(offsetof(InstanceData, blockType));
        desc.vertexAttributes.assign(attrs, attrs + 3);

        desc.cullMode = VK_CULL_MODE_BACK_BIT;
        // 光空间矩阵由 glm::lookAt/orthoRH_ZO 直接构造（不含相机投影的 Y 翻转），
        // Vulkan 帧缓冲 Y 向下使绕序相对 GL 反转 → 受光面在此表现为 CW 正面。
        desc.frontFace = VK_FRONT_FACE_CLOCKWISE;
        desc.depthTestEnable = true;
        desc.depthWriteEnable = true;
        desc.depthCompareOp = VK_COMPARE_OP_LESS;

        m_depthPipeline = createGraphicsPipeline(device(), desc, VK_NULL_HANDLE, err);
        if (m_depthPipeline == VK_NULL_HANDLE) return false;
    }
    return true;
}

void VkChunkRenderer::destroyPipelines() {
    if (isContextInitialized()) {
        if (m_gbufferPipeline != VK_NULL_HANDLE) {
            vkDestroyPipeline(device(), m_gbufferPipeline, nullptr);
        }
        if (m_cullPipeline != VK_NULL_HANDLE) {
            vkDestroyPipeline(device(), m_cullPipeline, nullptr);
        }
        if (m_depthPipeline != VK_NULL_HANDLE) {
            vkDestroyPipeline(device(), m_depthPipeline, nullptr);
        }
    }
    m_gbufferPipeline = VK_NULL_HANDLE;
    m_cullPipeline = VK_NULL_HANDLE;
    m_depthPipeline = VK_NULL_HANDLE;
}

bool VkChunkRenderer::ensureHostBuffer(GpuBuffer& buffer, VkDeviceSize needed,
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

// ============================================================================
// 每帧 CPU 同步
// ============================================================================

void VkChunkRenderer::sync(ChunkManager& cm, uint32_t frameSlot,
                           const ChunkFrameGlobals& globals) {
    if (!m_initialized) return;
    m_renderRadius = cm.getRenderRadius();
    m_chunkManagerForQueries = &cm;
    FrameSlotData& fs = m_slots[frameSlot];
    fs.copies.clear();
    fs.stagedInstances.clear();
    m_frameHasArenaUploads = false;

    processReleasedSectionKeys(cm);
    // GPU slot 驱逐只在中心 chunk 变化时可能需要（新加载的 chunk 总在活跃半径内，
    // 不会一开始就超出驱逐半径）；避免静止时每帧遍历全部 loaded chunk × 16 sections。
    {
        const glm::ivec2 center = cm.getCurrentCenterChunk();
        if (!m_evictDoneOnce || center != m_lastEvictCenter) {
            evictFarChunkSlots(cm);
            m_lastEvictCenter = center;
            m_evictDoneOnce = true;
        }
    }

    if (cm.getActiveSetVersion() != m_lastActiveSetVersion) {
        m_lastActiveSetVersion = cm.getActiveSetVersion();
        m_drawListDirty = true;
    }

    int uploadBudget = RuntimeConfig::get().maxUploadsPerFrame;
    int uploadedCount = 0;
    {
        PROFILE_SCOPE("vk.chunk.uploadPass");
        for (Chunk* chunk : cm.getActiveChunks()) {
            uint32_t dirtyMask = chunk->getDirtySectionMask();
            if (dirtyMask == 0) continue;
            if (!chunk->isMeshReady()) continue;
            const glm::ivec2 cp = chunk->getPosition();
            while (dirtyMask) {
                const int sy = lowestBitIndex(dirtyMask);
                dirtyMask &= dirtyMask - 1u;
                Section& s = chunk->getSection(sy);
                if (!s.isDirty()) {
                    chunk->clearSectionDirtyBit(sy);
                    continue;
                }
                const int before = uploadBudget;
                uploadSection(cp.x, cp.y, sy, s, uploadBudget, fs);
                if (before != uploadBudget) {
                    ++uploadedCount;
                    chunk->clearSectionDirtyBit(sy);
                }
                if (uploadBudget <= 0) break;
            }
            if (uploadBudget <= 0) break;
        }
    }
    Profiler::addCounter("rdc.uploadCount", uploadedCount);
    if (uploadedCount > 0) m_drawListDirty = true;

    // 把本帧收集的实例数据写入 GPU staging buffer，并记录拷贝区域
    if (!fs.stagedInstances.empty()) {
        const VkDeviceSize bytes =
            static_cast<VkDeviceSize>(fs.stagedInstances.size()) * sizeof(InstanceData);
        std::string err;
        if (!ensureHostBuffer(fs.staging, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &err)) {
            std::cerr << "[VkChunkRenderer] staging buffer 创建失败: " << err << std::endl;
            fs.copies.clear();
        } else {
            if (void* dst = fs.staging.map()) {
                std::memcpy(dst, fs.stagedInstances.data(), static_cast<size_t>(bytes));
                fs.staging.flush(0, VK_WHOLE_SIZE);
            }
        }
    }

    // 体素块光照 SSBO 上传（与 GL 相同：map 脏或 section 脏时才写）
    updateLightSSBOs(cm);

    // draw list 重建（只在 dirty 或相机可见性代数变化时）
    std::shared_ptr<Camera> camPtr = cm.getCamera();
    const Camera* cam = camPtr.get();
    const uint32_t visGen = cm.getVisibilityGeneration();
    if (m_drawListDirty || visGen != m_lastBuiltVisGeneration) {
        rebuildFullDrawList(cm, cam);
        m_lastBuiltVisGeneration = visGen;
        m_drawListDirty = false;
    }

    // 静态帧跳过重复工作（Step 11）：
    //   - draw list 未变 → 不重写 sectionBases / indirect（compute 剔除按 sectionBases.w
    //     还原原始实例数，可重复执行）；
    //   - 剔除参数（相机/配置）与 draw list 都未变 → 本帧槽保留上次 cull 结果，
    //     跳过 cullParams 写入与 compute dispatch；
    //   - FrameUniforms UBO 逐字节比较，内容相同不写入。
    const int numCommands = static_cast<int>(m_fullCommands.size());
    const CullParams cullNow = buildCullParams(cam, numCommands);
    const bool drawListChanged = (fs.drawListGen != m_drawListGeneration);
    const bool cullParamsChanged = !fs.hasCullParams ||
        std::memcmp(&fs.lastCullParams, &cullNow, sizeof(CullParams)) != 0;
    const bool buffersInvalid = !fs.sectionBases.valid() || !fs.indirect.valid() ||
                                !fs.cullParams.valid();
    const bool needCull = drawListChanged || cullParamsChanged || buffersInvalid;

    writeSlotBuffers(fs, globals, drawListChanged || !fs.sectionBases.valid() ||
                                         !fs.indirect.valid());
    if (needCull) {
        if (fs.cullParams.valid() && fs.cullParams.mapped()) {
            std::memcpy(fs.cullParams.mapped(), &cullNow, sizeof(cullNow));
            fs.cullParams.flush(0, VK_WHOLE_SIZE);
        }
        fs.lastCullParams = cullNow;
        fs.hasCullParams = true;
        fs.cullThisFrame = true;
        fs.drawListGen = m_drawListGeneration;
    } else {
        fs.cullThisFrame = false;
    }

    // 仅当本帧 arena 写入区间与另一在途帧槽的顶点读取区间相交时，才需要等待另一帧槽完成；
    // 新分配 slot 的流式上传与在途帧读取区间不相交 → 无需等待，恢复 CPU/GPU 流水线重叠。
    {
        bool needWait = false;
        if (!fs.copies.empty()) {
            const FrameSlotData& other = m_slots[(frameSlot + 1) % kFrameOverlap];
            for (const VkBufferCopy& c : fs.copies) {
                const uint32_t b = static_cast<uint32_t>(
                    c.dstOffset / sizeof(InstanceData));
                const uint32_t e = b + static_cast<uint32_t>(c.size / sizeof(InstanceData));
                for (const auto& r : other.readRanges) {
                    if (b < r.second && r.first < e) { needWait = true; break; }
                }
                if (needWait) break;
            }
        }
        m_frameHasArenaUploads = needWait;
    }

    updateSlotDescriptors(frameSlot);
}

void VkChunkRenderer::processReleasedSectionKeys(ChunkManager& cm) {
    const auto& keys = cm.getReleasedSectionKeys();
    if (keys.empty()) return;
    for (uint64_t k : keys) {
        auto it = m_sectionSlots.find(k);
        if (it != m_sectionSlots.end()) {
            m_arena.free(it->second);
            m_sectionSlots.erase(it);
        }
#if IMC_SHADOW_VSM
        // 精确失效该 section 覆盖的 VSM 页（旧实现对任何卸载都置全量失效 →
        // 移动中每 0.25s 卸载一批旧区块就清空整个 VSM 页表、全量重渲染尖峰）。
        {
            const int sectionY = int(k & 0xFFu);
            const int chunkZ = int((k >> 8) & 0xFFFFFFu);
            const int chunkX = int((k >> 32) & 0xFFFFFFu);
            int cx = chunkX, cz = chunkZ;
            if (cx & 0x800000) cx |= ~0xFFFFFF;
            if (cz & 0x800000) cz |= ~0xFFFFFF;
            addShadowGeometryChange(cx, sectionY, cz);
        }
#endif
    }
    cm.clearReleasedSectionKeys();
    m_drawListDirty = true;
    ++m_geometryGeneration;
}

void VkChunkRenderer::evictFarChunkSlots(ChunkManager& cm) {
    PROFILE_SCOPE("vk.evictFarChunkSlots");
    const glm::ivec2 center = cm.getCurrentCenterChunk();
    const int r = m_renderRadius + kEvictMarginChunks;
    for (const auto& kv : cm.getLoadedChunks()) {
        Chunk* chunk = kv.second.get();
        if (!chunk) continue;
        const glm::ivec2 cp = chunk->getPosition();
        if (std::abs(cp.x - center.x) <= r && std::abs(cp.y - center.y) <= r) continue;

        for (int sy = 0; sy < Chunk::SECTION_COUNT; ++sy) {
            Section& sec = chunk->getSection(sy);
            const SectionGpuSlot slot = sec.getGpuSlot();
            if (!slot.valid()) continue;
            m_arena.free(slot);
            const uint64_t key = ChunkManager::makeSectionKey(cp.x, cp.y, sy);
            m_sectionSlots.erase(key);
            sec.notifyGpuSlotReleased();
            chunk->markSectionDirty(sy);
            m_drawListDirty = true;
            ++m_geometryGeneration;
#if IMC_SHADOW_VSM
            addShadowGeometryChange(cp.x, sy, cp.y);
#endif
        }
    }
}

void VkChunkRenderer::stageInstances(FrameSlotData& fs, const InstanceData* data,
                                     uint32_t count, uint32_t dstInstanceOffset) {
    if (!data || count == 0) return;
    const uint32_t srcInstanceOffset = static_cast<uint32_t>(fs.stagedInstances.size());
    fs.stagedInstances.insert(fs.stagedInstances.end(), data, data + count);
    VkBufferCopy copy{};
    copy.srcOffset = static_cast<VkDeviceSize>(srcInstanceOffset) * sizeof(InstanceData);
    copy.dstOffset = static_cast<VkDeviceSize>(dstInstanceOffset) * sizeof(InstanceData);
    copy.size = static_cast<VkDeviceSize>(count) * sizeof(InstanceData);
    fs.copies.push_back(copy);
}

void VkChunkRenderer::uploadSection(int chunkX, int chunkZ, int sectionY, Section& section,
                                    int& uploadBudget, FrameSlotData& fs) {
    if (uploadBudget <= 0) return;

    const uint64_t key = ChunkManager::makeSectionKey(chunkX, chunkZ, sectionY);
    const std::vector<InstanceData>& data = section.getInstanceData();
    const std::vector<uint32_t>& dirtyIdx = section.getDirtyIndices();
    const SectionGpuSlot oldSlot = section.getGpuSlot();

    const uint32_t count = static_cast<uint32_t>(data.size());
    // 空 section 且无旧 slot：无需任何 GPU 拷贝，不应占用每帧上传预算。
    // （新加载 chunk 的 16 个 section 全被标脏，地表 chunk 通常只有 4~6 个非空 section；
    // 旧逻辑每个空 section 也扣 1 个 budget，实际吞吐被放大 3 倍浪费，移动/加载时
    // 上传队列追不上导致 draw list 长时间为空。）
    if (count == 0 && !oldSlot.valid()) {
        section.clearDirty();
        return;
    }
    bool canIncremental = oldSlot.valid() && !section.fullRebuildPending() &&
                          !dirtyIdx.empty() && count <= oldSlot.capacity;
    if (canIncremental) {
        uint32_t minIdx = dirtyIdx[0];
        uint32_t maxIdx = dirtyIdx[0];
        for (uint32_t i = 1; i < dirtyIdx.size(); ++i) {
            const uint32_t v = dirtyIdx[i];
            if (v < minIdx) minIdx = v;
            if (v > maxIdx) maxIdx = v;
        }
        if (maxIdx >= oldSlot.capacity || maxIdx >= count) {
            canIncremental = false;
        } else {
            // 与 GL patch（INVALIDATE_RANGE 策略）一致：整段 [minIdx, maxIdx] 重写
            const uint32_t rangeCount = maxIdx - minIdx + 1;
            stageInstances(fs, data.data() + minIdx, rangeCount, oldSlot.offset + minIdx);
            SectionGpuSlot s = oldSlot;
            s.count = count;
            m_sectionSlots[key] = s;
            section.setGpuSlot(s);
        }
    }

    if (!canIncremental) {
        if (count == 0) {
            if (oldSlot.valid()) {
                m_arena.free(oldSlot);
                m_sectionSlots.erase(key);
            }
            section.setGpuSlot(SectionGpuSlot{});
        } else {
            SectionGpuSlot newSlot;
            if (oldSlot.valid() && count <= oldSlot.capacity) {
                newSlot = oldSlot;
            } else {
                if (oldSlot.valid()) m_arena.free(oldSlot);
                newSlot = m_arena.allocate(count);
            }
            if (newSlot.valid()) {
                newSlot.count = count;
                stageInstances(fs, data.data(), count, newSlot.offset);
                m_sectionSlots[key] = newSlot;
                section.setGpuSlot(newSlot);
            } else {
                std::cerr << "[VkChunkRenderer] arena allocate 失败 (count=" << count << ")"
                          << std::endl;
            }
        }
    }

    section.clearDirty();
    ++m_geometryGeneration;
    --uploadBudget;
#if IMC_SHADOW_VSM
    addShadowGeometryChange(chunkX, sectionY, chunkZ);
#endif
}

void VkChunkRenderer::rebuildFullDrawList(ChunkManager& cm, const Camera* camera) {
    PROFILE_SCOPE("vk.rebuildFullDrawList");
    ++m_drawListGeneration;
    m_fullCommands.clear();
    m_sectionBases.clear();
    m_visibleInstanceCount = 0;

    // 视锥平面每帧只算一次并复用给所有 chunk（旧实现在 Chunk 可见性里逐 chunk 重算）
    std::array<glm::vec4, 6> frustumPlanes{};
    const std::array<glm::vec4, 6>* planesPtr = nullptr;
    if (camera && camera->FrustumCullingEnabled) {
        frustumPlanes = camera->GetFrustumPlanes();
        planesPtr = &frustumPlanes;
    }
    const auto& activeChunks = cm.getActiveChunks();
    m_fullCommands.reserve(activeChunks.size() * 8);
    m_sectionBases.reserve(activeChunks.size() * 8);

    for (Chunk* chunk : activeChunks) {
        if (!chunk->isMeshReady()) continue;
        if (camera && !chunk->isChunkPotentiallyVisible(camera, planesPtr)) continue;
        uint32_t mask = chunk->getNonEmptyMask();
        const glm::ivec2 cp = chunk->getPosition();
        while (mask) {
            const int sy = lowestBitIndex(mask);
            mask &= mask - 1u;
            const SectionGpuSlot& slot = chunk->getSection(sy).getGpuSlot();
            if (!slot.valid() || slot.count == 0) continue;

            ChunkDrawCommand cmd{};
            cmd.indexCount = 6;
            cmd.instanceCount = slot.count;
            cmd.firstIndex = 0;
            cmd.vertexOffset = 0;
            cmd.firstInstance = slot.offset;
            m_fullCommands.push_back(cmd);

            // sectionBases.w 存原始 instanceCount 的 float 位模式（compute 剔除用）
            float countBits = 0.0f;
            const uint32_t countVal = slot.count;
            std::memcpy(&countBits, &countVal, sizeof(float));
            m_sectionBases.emplace_back(
                static_cast<float>(cp.x * Chunk::WIDTH),
                static_cast<float>(sy * Section::HEIGHT),
                static_cast<float>(cp.y * Chunk::DEPTH),
                countBits);
            m_visibleInstanceCount += static_cast<int>(slot.count);
        }
    }
}

void VkChunkRenderer::writeSlotBuffers(FrameSlotData& fs, const ChunkFrameGlobals& globals,
                                       bool rewriteGeometryBuffers) {
    std::string err;

    // ---- set 0: FrameUniforms UBO（逐字节比较，内容不变不写）----
    const bool uboChanged = !fs.hasLastGlobals ||
        std::memcmp(&fs.lastGlobals, &globals, sizeof(ChunkFrameGlobals)) != 0;
    if (uboChanged && fs.frameUniforms.valid() && fs.frameUniforms.mapped()) {
        std::memcpy(fs.frameUniforms.mapped(), &globals, sizeof(globals));
        fs.frameUniforms.flush(0, VK_WHOLE_SIZE);
        fs.lastGlobals = globals;
        fs.hasLastGlobals = true;
    }
    fs.frameUniformsDirty = uboChanged;

    if (!rewriteGeometryBuffers) return;

    // ---- set 3: SectionBases SSBO + Indirect 命令 ----
    const VkDeviceSize basesBytes =
        std::max<VkDeviceSize>(256, m_sectionBases.size() * sizeof(glm::vec4));
    const VkDeviceSize cmdBytes =
        std::max<VkDeviceSize>(256, m_fullCommands.size() * sizeof(ChunkDrawCommand));

    if (!ensureHostBuffer(fs.sectionBases, basesBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &err)) {
        std::cerr << "[VkChunkRenderer] sectionBases buffer 创建失败: " << err << std::endl;
    } else if (fs.sectionBases.mapped()) {
        if (!m_sectionBases.empty()) {
            std::memcpy(fs.sectionBases.mapped(), m_sectionBases.data(),
                        m_sectionBases.size() * sizeof(glm::vec4));
        }
        fs.sectionBases.flush(0, VK_WHOLE_SIZE);
    }

    if (!ensureHostBuffer(fs.indirect, cmdBytes,
                          VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                              VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, &err)) {
        std::cerr << "[VkChunkRenderer] indirect buffer 创建失败: " << err << std::endl;
    } else if (fs.indirect.mapped()) {
        if (!m_fullCommands.empty()) {
            std::memcpy(fs.indirect.mapped(), m_fullCommands.data(),
                        m_fullCommands.size() * sizeof(ChunkDrawCommand));
        }
        fs.indirect.flush(0, VK_WHOLE_SIZE);
        // 记录本帧槽 indirect 将来会读取的 arena 实例区间（跨帧上传冲突检测用）
        fs.readRanges.clear();
        fs.readRanges.reserve(m_fullCommands.size());
        for (const ChunkDrawCommand& c : m_fullCommands) {
            if (c.instanceCount == 0) continue;
            fs.readRanges.emplace_back(c.firstInstance, c.firstInstance + c.instanceCount);
        }
    }
}

bool VkChunkRenderer::lightBuffersNeedUpdate(ChunkManager& cm) const {
    // 没有任何已分配光照槽/带光缓存：无需上传，也无需等待另一帧槽完成
    // （旧实现相机移动导致 camChanged→mapDirty 每帧为真，空场景也每帧等 GPU）。
    bool anyLight = !m_lightSlotMap.empty();
    if (!anyLight) {
        for (const auto& kv : cm.getLightCaches()) {
            if (kv.second.hasAnyLight()) { anyLight = true; break; }
        }
    }
    if (!anyLight) return false;
    glm::ivec3 camMin, camMax;
    computeCameraLightRange(cm, camMin, camMax);
    const bool camChanged = (camMin != m_lightSecMin || camMax != m_lightSecMax);
    const bool mapDirty = cm.isLightSectionMapDirty() || camChanged;
    return mapDirty || !cm.getDirtyLightSections().empty();
}

bool VkChunkRenderer::ensureLightBuffer(GpuBuffer& buffer, VkDeviceSize needed,
                                        VkBufferUsageFlags usage,
                                        VkDeviceSize initialMinBytes) {
    if (buffer.valid() && buffer.size() >= needed) return true;

    VkDeviceSize cap = std::max(needed, initialMinBytes);
    if (buffer.valid()) cap = std::max(cap, buffer.size() * 2);
    if (cap < 256) cap = 256;

    GpuBuffer newBuffer;
    std::string err;
    if (!newBuffer.create(cap, usage, &err, VMA_MEMORY_USAGE_AUTO,
                          VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                              VMA_ALLOCATION_CREATE_MAPPED_BIT,
                          true)) {
        std::cerr << "[VkChunkRenderer] 光照缓冲扩容失败: " << err << std::endl;
        return false;
    }
    if (buffer.valid() && buffer.mapped() && newBuffer.mapped()) {
        const VkDeviceSize copyBytes = std::min(buffer.size(), newBuffer.size());
        std::memcpy(newBuffer.mapped(), buffer.mapped(), static_cast<size_t>(copyBytes));
        newBuffer.flush(0, VK_WHOLE_SIZE);
    }
    buffer = std::move(newBuffer);
    ++m_lightBufferGeneration;
    return true;
}

void VkChunkRenderer::updateLightSSBOs(ChunkManager& cm) {
    glm::ivec3 camMin, camMax;
    computeCameraLightRange(cm, camMin, camMax);
    const bool camChanged = (camMin != m_lightSecMin || camMax != m_lightSecMax);
    bool mapDirty = cm.isLightSectionMapDirty() || camChanged;
    if (camChanged) {
        m_lightSecMin = camMin;
        m_lightSecMax = camMax;
    }

    const auto& lightCaches = cm.getLightCaches();
    const auto& dirtySet = cm.getDirtyLightSections();
    if (!mapDirty && dirtySet.empty()) return;

    // 全场景没有任何带光 section 且从未分配过光照槽：无需建表/上传/等待另一帧槽。
    // （地形生成默认不含光源，旧实现每次 Task3 结果都标 mapDirty → 每帧白等 GPU fence）
    if (m_lightSlotMap.empty()) {
        bool anyLight = false;
        for (const auto& kv : lightCaches) {
            if (kv.second.hasAnyLight()) { anyLight = true; break; }
        }
        if (!anyLight) {
            cm.clearDirtyLightSections();
            cm.clearLightSectionMapDirty();
            return;
        }
    }

    const glm::ivec3 range = m_lightSecMax - m_lightSecMin + glm::ivec3(1);
    const int totalSlots = range.x * range.y * range.z;

    auto assignSlot = [&](uint64_t secKey) -> int {
        auto it = m_lightSlotMap.find(secKey);
        if (it != m_lightSlotMap.end()) return it->second;
        int slot;
        if (!m_lightFreeSlots.empty()) {
            slot = m_lightFreeSlots.back();
            m_lightFreeSlots.pop_back();
        } else {
            slot = m_lightNextSlot++;
        }
        m_lightSlotMap[secKey] = slot;
        ensureLightBuffer(m_lightSSBO,
                          static_cast<VkDeviceSize>(slot + 1) * SectionLightCache::BYTES,
                          VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                          256 * SectionLightCache::BYTES);
        return slot;
    };

    auto uploadDirtySection = [&](uint64_t secKey, const SectionLightCache& cache) {
        if (!cache.hasAnyLight()) return;
        const int slot = assignSlot(secKey);
        if (!m_lightSSBO.valid() || !m_lightSSBO.mapped()) return;
        const VkDeviceSize offset =
            static_cast<VkDeviceSize>(slot) * SectionLightCache::BYTES;
        std::memcpy(static_cast<uint8_t*>(m_lightSSBO.mapped()) + offset,
                    cache.rawData(), SectionLightCache::BYTES);
        m_lightSSBO.flush(offset, SectionLightCache::BYTES);
    };

    if (mapDirty) {
        // 回收已不存在/已无光的 section 槽位
        for (auto it = m_lightSlotMap.begin(); it != m_lightSlotMap.end();) {
            auto cit = lightCaches.find(it->first);
            if (cit == lightCaches.end() || !cit->second.hasAnyLight()) {
                m_lightFreeSlots.push_back(it->second);
                it = m_lightSlotMap.erase(it);
            } else {
                ++it;
            }
        }

        std::vector<int32_t> sectionMap(static_cast<size_t>(totalSlots), -1);
        for (const auto& kv : lightCaches) {
            const uint64_t key = kv.first;
            const SectionLightCache& cache = kv.second;
            if (!cache.hasAnyLight()) continue;
            int chunkX = int(int32_t((key >> 32) & 0xFFFFFFu));
            int chunkZ = int(int32_t((key >> 8) & 0xFFFFFFu));
            int sectionY = int(key & 0xFFu);
            if (chunkX & 0x800000) chunkX |= ~0xFFFFFF;
            if (chunkZ & 0x800000) chunkZ |= ~0xFFFFFF;
            const glm::ivec3 rel = glm::ivec3(chunkX, sectionY, chunkZ) - m_lightSecMin;
            if (rel.x < 0 || rel.x >= range.x || rel.y < 0 || rel.y >= range.y ||
                rel.z < 0 || rel.z >= range.z) {
                continue;
            }
            const int slot = assignSlot(key);
            const int mapIdx = rel.x + rel.y * range.x + rel.z * range.x * range.y;
            sectionMap[mapIdx] = slot * static_cast<int>(SectionLightCache::CELLS);
        }

        const VkDeviceSize mapBytes =
            static_cast<VkDeviceSize>(sectionMap.size()) * sizeof(int32_t);
        if (ensureLightBuffer(m_sectionMapSSBO, mapBytes,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                              256 * sizeof(int32_t)) &&
            m_sectionMapSSBO.valid() && m_sectionMapSSBO.mapped()) {
            std::memcpy(m_sectionMapSSBO.mapped(), sectionMap.data(),
                        static_cast<size_t>(mapBytes));
            m_sectionMapSSBO.flush(0, VK_WHOLE_SIZE);
        }
        for (uint64_t secKey : dirtySet) {
            auto it = lightCaches.find(secKey);
            if (it != lightCaches.end()) uploadDirtySection(secKey, it->second);
        }
        cm.clearDirtyLightSections();
        cm.clearLightSectionMapDirty();
    } else {
        for (uint64_t secKey : dirtySet) {
            auto it = lightCaches.find(secKey);
            if (it != lightCaches.end()) uploadDirtySection(secKey, it->second);
        }
        cm.clearDirtyLightSections();
    }
}

VkChunkRenderer::CullParams VkChunkRenderer::buildCullParams(const Camera* cam,
                                                           int numCommands) const {
    CullParams p{};
    const RuntimeConfig& cfg = RuntimeConfig::get();
    if (cam && cam->FrustumCullingEnabled) {
        const auto planes = cam->GetFrustumPlanes();
        for (int i = 0; i < 6; ++i) p.frustumPlanes[i] = planes[i];
    } else {
        for (int i = 0; i < 6; ++i) p.frustumPlanes[i] = glm::vec4(0.0f);
    }
    const glm::vec3 camPos = cam ? cam->Position : glm::vec3(0.0f);
    p.cameraPosDist = glm::vec4(camPos, 300.0f);
    const int cameraSectionY = static_cast<int>(camPos.y / Section::HEIGHT);
    const int maxDownSections = cfg.verticalCullRatio > 0.0f
        ? static_cast<int>(m_renderRadius * cfg.verticalCullRatio) : 0;
    p.cullSettings = glm::ivec4(maxDownSections, cameraSectionY, numCommands, 0);
    return p;
}

void VkChunkRenderer::writeCullParams(FrameSlotData& fs, const Camera* cam, int numCommands) {
    if (!fs.cullParams.valid() || !fs.cullParams.mapped()) return;
    const CullParams p = buildCullParams(cam, numCommands);
    std::memcpy(fs.cullParams.mapped(), &p, sizeof(p));
    fs.cullParams.flush(0, VK_WHOLE_SIZE);
}

void VkChunkRenderer::updateSlotDescriptors(uint32_t frameSlot) {
    FrameSlotData& fs = m_slots[frameSlot];
    if (!fs.frameSet || !fs.sectionSet || !fs.cullSet) return;

    // 描述符仅在缓冲重分配/尺寸变化时重写（Step 11：静态 set 一次写入）
    if (fs.descriptorsValid &&
        fs.descFrameUniforms == fs.frameUniforms.buffer() &&
        fs.descSectionBases == fs.sectionBases.buffer() &&
        fs.descIndirect == fs.indirect.buffer() &&
        fs.descCullParams == fs.cullParams.buffer() &&
        fs.descSectionBasesSize == fs.sectionBases.size() &&
        fs.descIndirectSize == fs.indirect.size()) {
        return;
    }

    // ---- set 0: FrameUniforms ----
    {
        VkDescriptorBufferInfo info{};
        info.buffer = fs.frameUniforms.buffer();
        info.offset = 0;
        info.range = sizeof(ChunkFrameGlobals);
        VkWriteDescriptorSet w{};
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = fs.frameSet;
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        w.pBufferInfo = &info;
        vkUpdateDescriptorSets(device(), 1, &w, 0, nullptr);
    }

    // ---- set 3: sectionBases / quad table / end layer lookup ----
    {
        VkDescriptorBufferInfo infos[3]{};
        infos[0].buffer = fs.sectionBases.buffer();
        infos[0].offset = 0;
        infos[0].range = fs.sectionBases.size();
        infos[1].buffer = m_quadTable.buffer();
        infos[1].offset = 0;
        infos[1].range = m_quadTable.size();
        infos[2].buffer = m_endLayerLookup.buffer();
        infos[2].offset = 0;
        infos[2].range = m_endLayerLookup.size();

        VkWriteDescriptorSet writes[3]{};
        for (uint32_t i = 0; i < 3; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = fs.sectionSet;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].pBufferInfo = &infos[i];
        }
        vkUpdateDescriptorSets(device(), 3, writes, 0, nullptr);
    }

    // ---- compute set 0: sectionBases / commands / cull params ----
    {
        VkDescriptorBufferInfo infos[3]{};
        infos[0].buffer = fs.sectionBases.buffer();
        infos[0].offset = 0;
        infos[0].range = fs.sectionBases.size();
        infos[1].buffer = fs.indirect.buffer();
        infos[1].offset = 0;
        infos[1].range = fs.indirect.size();
        infos[2].buffer = fs.cullParams.buffer();
        infos[2].offset = 0;
        infos[2].range = sizeof(CullParams);

        VkWriteDescriptorSet writes[3]{};
        for (uint32_t i = 0; i < 3; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = fs.cullSet;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType =
                (i == 2) ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].pBufferInfo = &infos[i];
        }
        vkUpdateDescriptorSets(device(), 3, writes, 0, nullptr);
    }

    // ---- 阴影深度 set 3: sectionBases / quad table ----
    if (fs.depthSet != VK_NULL_HANDLE) {
        VkDescriptorBufferInfo infos[2]{};
        infos[0].buffer = fs.sectionBases.buffer();
        infos[0].offset = 0;
        infos[0].range = fs.sectionBases.size();
        infos[1].buffer = m_quadTable.buffer();
        infos[1].offset = 0;
        infos[1].range = m_quadTable.size();

        VkWriteDescriptorSet writes[2]{};
        for (uint32_t i = 0; i < 2; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = fs.depthSet;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].pBufferInfo = &infos[i];
        }
        vkUpdateDescriptorSets(device(), 2, writes, 0, nullptr);
    }

    fs.descriptorsValid = true;
    fs.descFrameUniforms = fs.frameUniforms.buffer();
    fs.descSectionBases = fs.sectionBases.buffer();
    fs.descIndirect = fs.indirect.buffer();
    fs.descCullParams = fs.cullParams.buffer();
    fs.descSectionBasesSize = fs.sectionBases.size();
    fs.descIndirectSize = fs.indirect.size();
}

// ============================================================================
// 帧内录制
// ============================================================================

void VkChunkRenderer::recordPrePass(VkCommandBuffer cmd, uint32_t frameSlot) {
    if (!m_initialized) return;
    FrameSlotData& fs = m_slots[frameSlot];

    // 1) host 写入的 UBO/SSBO/indirect 对所有着色器阶段可见
    cmdMemoryBarrier(cmd, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                         VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                         VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                     VK_ACCESS_2_SHADER_READ_BIT);

    // 2) staging -> arena VBO 数据拷贝（本帧脏 section 的实例增量）
    if (!fs.copies.empty() && m_arena.valid() && fs.staging.valid()) {
        vkCmdCopyBuffer(cmd, fs.staging.buffer(), m_arena.buffer(),
                        static_cast<uint32_t>(fs.copies.size()), fs.copies.data());
        cmdBufferBarrier(cmd, m_arena.buffer(), 0, VK_WHOLE_SIZE,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT,
                         VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT);
    }

    // 3) GPU 视锥剔除（compute）：原位改写 indirect 命令的 instanceCount
    //    静态帧（相机/场景未变）跳过：本帧槽 indirect 保留上次剔除结果
    const int cmdCount = static_cast<int>(m_fullCommands.size());
    if (fs.cullThisFrame && cmdCount > 0 && m_cullPipeline != VK_NULL_HANDLE) {
        cmdBeginLabel(cmd, "FrustumCull");
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_cullPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                m_cullLayout.pipelineLayout, 0, 1, &fs.cullSet, 0, nullptr);
        vkCmdDispatch(cmd, static_cast<uint32_t>((cmdCount + 63) / 64), 1, 1);
        cmdEndLabel(cmd);

        cmdBufferBarrier(cmd, fs.indirect.buffer(), 0, fs.indirect.size(),
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                         VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    }
}

void VkChunkRenderer::recordGBufferDraw(VkCommandBuffer cmd, uint32_t frameSlot) {
    if (!m_initialized || m_fullCommands.empty()) return;
    FrameSlotData& fs = m_slots[frameSlot];

    cmdBeginLabel(cmd, "ChunkGBuffer");
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_gbufferPipeline);

    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            m_gbufferLayout.pipelineLayout, 0, 1, &fs.frameSet, 0, nullptr);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            m_gbufferLayout.pipelineLayout, 2, 1, &m_textureSet, 0, nullptr);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            m_gbufferLayout.pipelineLayout, 3, 1, &fs.sectionSet, 0, nullptr);

    const VkBuffer vertexBuffers[2] = { m_quadVertexBuffer.buffer(), m_arena.buffer() };
    const VkDeviceSize offsets[2] = { 0, 0 };
    vkCmdBindVertexBuffers(cmd, 0, 2, vertexBuffers, offsets);
    vkCmdBindIndexBuffer(cmd, m_quadIndexBuffer.buffer(), 0, VK_INDEX_TYPE_UINT32);

    vkCmdDrawIndexedIndirect(cmd, fs.indirect.buffer(), 0,
                             static_cast<uint32_t>(m_fullCommands.size()),
                             sizeof(ChunkDrawCommand));
    cmdEndLabel(cmd);
}

void VkChunkRenderer::recordDepthDraw(VkCommandBuffer cmd, uint32_t frameSlot,
                                      const glm::mat4& lightSpaceMatrix) {
    if (!m_initialized || m_fullCommands.empty() || m_depthPipeline == VK_NULL_HANDLE) return;
    FrameSlotData& fs = m_slots[frameSlot];

    cmdBeginLabel(cmd, "ChunkShadowDepth");
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_depthPipeline);
    vkCmdPushConstants(cmd, m_depthLayout.pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0,
                       sizeof(glm::mat4), &lightSpaceMatrix);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_depthLayout.pipelineLayout,
                            3, 1, &fs.depthSet, 0, nullptr);

    const VkBuffer vertexBuffers[2] = { m_quadVertexBuffer.buffer(), m_arena.buffer() };
    const VkDeviceSize offsets[2] = { 0, 0 };
    vkCmdBindVertexBuffers(cmd, 0, 2, vertexBuffers, offsets);
    vkCmdBindIndexBuffer(cmd, m_quadIndexBuffer.buffer(), 0, VK_INDEX_TYPE_UINT32);

    vkCmdDrawIndexedIndirect(cmd, fs.indirect.buffer(), 0,
                             static_cast<uint32_t>(m_fullCommands.size()),
                             sizeof(ChunkDrawCommand));
    cmdEndLabel(cmd);
}

#if IMC_SHADOW_VSM
void VkChunkRenderer::addShadowGeometryChange(int chunkX, int sectionY, int chunkZ) {
    if (m_shadowGeometryChanges.size() >= 512) {
        m_shadowFullInvalidate = true;
        m_shadowGeometryChanges.clear();
        return;
    }
    VkShadowGeometryChange c;
    c.min = glm::vec3(
        static_cast<float>(chunkX * Section::WIDTH),
        static_cast<float>(sectionY * Section::HEIGHT),
        static_cast<float>(chunkZ * Section::DEPTH));
    c.max = c.min + glm::vec3(static_cast<float>(Section::WIDTH),
                              static_cast<float>(Section::HEIGHT),
                              static_cast<float>(Section::DEPTH));
    m_shadowGeometryChanges.push_back(c);
}

void VkChunkRenderer::consumeShadowGeometryChanges(
    std::vector<VkShadowGeometryChange>& out, bool& fullInvalidate) const {
    out.swap(m_shadowGeometryChanges);
    m_shadowGeometryChanges.clear();
    fullInvalidate = m_shadowFullInvalidate;
    m_shadowFullInvalidate = false;
}

void VkChunkRenderer::collectShadowCasterSections(
    std::vector<VkShadowCasterSection>& out) const {
    out.clear();
    if (!m_chunkManagerForQueries) return;
    for (Chunk* chunk : m_chunkManagerForQueries->getActiveChunks()) {
        if (!chunk || !chunk->isMeshReady()) continue;
        const glm::ivec2 cp = chunk->getPosition();
        uint32_t mask = chunk->getNonEmptyMask();
        while (mask) {
            const int sy = lowestBitIndex(mask);
            mask &= mask - 1u;
            Section& sec = chunk->getSection(sy);
            const SectionGpuSlot& slot = sec.getGpuSlot();
            if (!slot.valid() || slot.count == 0) continue;
            VkShadowCasterSection c;
            c.origin = glm::vec3(
                static_cast<float>(cp.x * Section::WIDTH),
                static_cast<float>(sy * Section::HEIGHT),
                static_cast<float>(cp.y * Section::DEPTH));
            c.count = slot.count;
            c.baseInstance = slot.offset;
            out.push_back(c);
        }
    }
}

void VkChunkRenderer::recordIndirectRangeDepth(VkCommandBuffer cmd, VkPipeline pipeline,
                                               VkPipelineLayout layout,
                                               VkDescriptorSet depthSet, VkBuffer indirectBuffer,
                                               uint32_t firstCommand, uint32_t commandCount,
                                               const glm::mat4& lightSpaceMatrix,
                                               int sectionBaseOffset) {
    if (cmd == VK_NULL_HANDLE || pipeline == VK_NULL_HANDLE || indirectBuffer == VK_NULL_HANDLE ||
        commandCount == 0) {
        return;
    }
    struct DepthPush {
        glm::mat4 lightSpaceMatrix;
        int32_t sectionBaseOffset;
    } push{ lightSpaceMatrix, sectionBaseOffset };

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(push), &push);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 3, 1, &depthSet,
                            0, nullptr);

    const VkBuffer vertexBuffers[2] = { m_quadVertexBuffer.buffer(), m_arena.buffer() };
    const VkDeviceSize offsets[2] = { 0, 0 };
    vkCmdBindVertexBuffers(cmd, 0, 2, vertexBuffers, offsets);
    vkCmdBindIndexBuffer(cmd, m_quadIndexBuffer.buffer(), 0, VK_INDEX_TYPE_UINT32);

    vkCmdDrawIndexedIndirect(cmd, indirectBuffer,
                             static_cast<VkDeviceSize>(firstCommand) * sizeof(ChunkDrawCommand),
                             commandCount, sizeof(ChunkDrawCommand));
}
#endif

} // namespace render::vk
