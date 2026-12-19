#include "ChunkRenderer.h"
#include "../gl/BakedGpuMesh.h"
#include "../../chunk/ChunkManager.h"
#include "../../chunk/Chunk.h"
#include "../../chunk/Section.h"
#include "../../RuntimeConfig.h"
#include "../../Camera.h"
#include "../../debug/Profiler.h"
#include <array>
#include <algorithm>
#include <cstring>
#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace {
inline int lowestBitIndex(uint32_t v) {
#ifdef _MSC_VER
    unsigned long idx;
    _BitScanForward(&idx, v);
    return (int)idx;
#else
    return __builtin_ctz(v);
#endif
}

constexpr int kEvictMarginChunks = 2;
}

ChunkRenderer::ChunkRenderer() {}

ChunkRenderer::~ChunkRenderer() {
    shutdown();
}

bool ChunkRenderer::initialize(int renderRadius) {
    if (m_initialized) return true;
    m_renderRadius = renderRadius;

#ifndef IMC_BAKED_SECTION_MESH
    const uint32_t initialInstances = std::max<uint32_t>(1u << 16,
        (uint32_t)((2 * renderRadius + 1) * (2 * renderRadius + 1) * 1024));
    m_arena.initialize(initialInstances);
#endif

    int maxChunks = (2 * (m_renderRadius + 6) + 1);
    maxChunks = maxChunks * maxChunks + 64;
    m_sectionSlots.reserve(maxChunks * Chunk::SECTION_COUNT);

    glGenBuffers(1, &m_indirectBuffer);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, m_indirectBuffer);
    m_indirectBufferCapacityBytes = sizeof(DrawElementsIndirectCommand) * 256;
    glBufferData(GL_DRAW_INDIRECT_BUFFER, m_indirectBufferCapacityBytes, nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);

    glGenBuffers(1, &m_sectionBaseSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_sectionBaseSSBO);
    m_sectionBaseCapacityBytes = sizeof(glm::vec4) * 256;
    glBufferData(GL_SHADER_STORAGE_BUFFER, m_sectionBaseCapacityBytes, nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

#ifdef IMC_BAKED_SECTION_MESH
    glGenVertexArrays(1, &m_bakedUploadVAO);
#endif

    m_initialized = true;
    return true;
}

void ChunkRenderer::shutdown() {
    if (!m_initialized) return;
    if (m_indirectBuffer) { glDeleteBuffers(1, &m_indirectBuffer); m_indirectBuffer = 0; }
    if (m_sectionBaseSSBO) { glDeleteBuffers(1, &m_sectionBaseSSBO); m_sectionBaseSSBO = 0; }
    if (m_lightSSBO) { glDeleteBuffers(1, &m_lightSSBO); m_lightSSBO = 0; }
    if (m_sectionMapSSBO) { glDeleteBuffers(1, &m_sectionMapSSBO); m_sectionMapSSBO = 0; }
    if (m_cullParamsUBO) { glDeleteBuffers(1, &m_cullParamsUBO); m_cullParamsUBO = 0; }
#ifdef IMC_BAKED_SECTION_MESH
    if (m_bakedUploadVAO) { glDeleteVertexArrays(1, &m_bakedUploadVAO); m_bakedUploadVAO = 0; }
#endif
    m_arena.shutdown();
    m_sectionSlots.clear();
    m_drawCommands.clear();
    m_sectionBases.clear();
    m_lightSlotMap.clear();
    m_lightFreeSlots.clear();
    m_lightNextSlot = 0;
    m_lightSSBOSize = 0;
    m_sectionMapSSBOSize = 0;
    m_initialized = false;
}

void ChunkRenderer::sync(ChunkManager& cm) {
    if (!m_initialized) initialize(cm.getRenderRadius());
    m_renderRadius = cm.getRenderRadius();
    m_camera = cm.getCamera();
    m_chunkManagerForQueries = &cm;

    processReleasedSectionKeys(cm);
    evictFarChunkSlots(cm);

    if (cm.getActiveSetVersion() != m_lastActiveSetVersion) {
        m_lastActiveSetVersion = cm.getActiveSetVersion();
        m_drawListDirty = true;
    }

    int uploadBudget = RuntimeConfig::get().maxUploadsPerFrame;
    int uploadedCount = 0;
    {
        PROFILE_SCOPE("rdc.uploadPass");
        for (Chunk* chunk : cm.getActiveChunks()) {
            uint32_t dirtyMask = chunk->getDirtySectionMask();
            if (dirtyMask == 0) continue;
            if (!chunk->isMeshReady()) continue;
            glm::ivec2 cp = chunk->getPosition();
#ifdef IMC_BAKED_SECTION_MESH
            bool nonEmptyMaskStale = false;
#endif
            while (dirtyMask) {
                int sy = lowestBitIndex(dirtyMask);
                dirtyMask &= dirtyMask - 1u;
                Section& s = chunk->getSection(sy);
                if (!s.isDirty()) {
                    chunk->clearSectionDirtyBit(sy);
                    continue;
                }
                int before = uploadBudget;
                uploadSection(cm, cp.x, cp.y, sy, s, uploadBudget);
                if (before != uploadBudget) {
                    ++uploadedCount;
                    chunk->clearSectionDirtyBit(sy);
#ifdef IMC_BAKED_SECTION_MESH
                    nonEmptyMaskStale = true;
#endif
                }
                if (uploadBudget <= 0) break;
            }
#ifdef IMC_BAKED_SECTION_MESH
            if (nonEmptyMaskStale) chunk->refreshNonEmptyMask();
#endif
            if (uploadBudget <= 0) break;
        }
    }
    Profiler::addCounter("rdc.uploadCount", uploadedCount);
    if (uploadedCount > 0) m_drawListDirty = true;

    uploadLightSSBOs(cm);
    rebuildDrawCommands(cm);
}

void ChunkRenderer::processReleasedSectionKeys(ChunkManager& cm) {
    const auto& keys = cm.getReleasedSectionKeys();
    if (keys.empty()) return;
    for (uint64_t k : keys) {
        auto it = m_sectionSlots.find(k);
        if (it != m_sectionSlots.end()) {
            m_arena.free(it->second);
            m_sectionSlots.erase(it);
        }
    }
    cm.clearReleasedSectionKeys();
    m_drawListDirty = true;
#if IMC_SHADOW_VSM
    m_shadowFullInvalidate = true;
#endif
}

void ChunkRenderer::evictFarChunkSlots(ChunkManager& cm) {
    PROFILE_SCOPE("evictFarChunkSlots");
    glm::ivec2 center = cm.getCurrentCenterChunk();
    int r = m_renderRadius + kEvictMarginChunks;
    for (const auto& kv : cm.getLoadedChunks()) {
        Chunk* chunk = kv.second.get();
        if (!chunk) continue;
        glm::ivec2 cp = chunk->getPosition();
        if (std::abs(cp.x - center.x) <= r && std::abs(cp.y - center.y) <= r) continue;

#ifdef IMC_BAKED_SECTION_MESH
        for (int sy = 0; sy < Chunk::SECTION_COUNT; ++sy) {
            Section& sec = chunk->getSection(sy);
            if (!sec.bakedGpu().valid()) continue;
            sec.releaseBakedGpu();
            sec.notifyGpuSlotReleased();
            chunk->markSectionDirty(sy);
            m_drawListDirty = true;
#if IMC_SHADOW_VSM
            addShadowGeometryChange(cp.x, sy, cp.y);
#endif
        }
#else
        for (int sy = 0; sy < Chunk::SECTION_COUNT; ++sy) {
            Section& sec = chunk->getSection(sy);
            ChunkArena::Slot slot = sec.getGpuSlot();
            if (!slot.valid()) continue;
            m_arena.free(slot);
            uint64_t key = ChunkManager::makeSectionKey(cp.x, cp.y, sy);
            m_sectionSlots.erase(key);
            sec.notifyGpuSlotReleased();
            chunk->markSectionDirty(sy);
            m_drawListDirty = true;
#if IMC_SHADOW_VSM
            addShadowGeometryChange(cp.x, sy, cp.y);
#endif
        }
#endif
    }
}

void ChunkRenderer::releaseSectionSlot(uint64_t key) {
    auto it = m_sectionSlots.find(key);
    if (it == m_sectionSlots.end()) return;
    m_arena.free(it->second);
    m_sectionSlots.erase(it);
}

void ChunkRenderer::uploadSection(ChunkManager& cm, int chunkX, int chunkZ, int sectionY,
                                  Section& section, int& uploadBudget) {
    if (uploadBudget <= 0) return;

#ifdef IMC_BAKED_SECTION_MESH
    if (section.isBakedDirty()) {
        cm.rebuildBakedForSection(chunkX, chunkZ, sectionY, section);
    }
    uploadBakedMesh(section);
    section.clearDirty();
    --uploadBudget;
#if IMC_SHADOW_VSM
    addShadowGeometryChange(chunkX, sectionY, chunkZ);
#endif
    return;
#else
    uint64_t key = ChunkManager::makeSectionKey(chunkX, chunkZ, sectionY);
    const auto& data = section.getInstanceData();
    const auto& dirtyIdx = section.getDirtyIndices();

    ChunkArena::Slot oldSlot = section.getGpuSlot();
    bool canIncremental =
        oldSlot.valid()
        && !section.fullRebuildPending()
        && !dirtyIdx.empty()
        && (uint32_t)data.size() <= oldSlot.capacity;

    if (canIncremental) {
        ChunkArena::Slot s = oldSlot;
        m_arena.patch(s, data.data(), dirtyIdx.data(), (uint32_t)dirtyIdx.size(), (uint32_t)data.size());
        m_sectionSlots[key] = s;
        section.setGpuSlot(s);
    } else {
        ChunkArena::Slot newSlot = m_arena.reupload(oldSlot,
            data.empty() ? nullptr : data.data(), (uint32_t)data.size());
        if (data.empty()) {
            if (oldSlot.valid()) m_sectionSlots.erase(key);
            section.setGpuSlot(ChunkArena::Slot{});
        } else if (newSlot.valid()) {
            m_sectionSlots[key] = newSlot;
            section.setGpuSlot(newSlot);
        }
    }

    section.clearDirty();
    --uploadBudget;
#if IMC_SHADOW_VSM
    addShadowGeometryChange(chunkX, sectionY, chunkZ);
#endif
#endif
}

#ifdef IMC_BAKED_SECTION_MESH
void ChunkRenderer::uploadBakedMesh(Section& section) {
    const auto& verts = section.getBakedVertices();
    const auto& indices = section.getBakedIndices();
    BakedGpuMesh& gpu = section.bakedGpu();
    if (verts.empty() || indices.empty()) {
        gpu.release();
        return;
    }
    glBindVertexArray(m_bakedUploadVAO);
    if (gpu.vbo == 0) glGenBuffers(1, &gpu.vbo);
    if (gpu.ebo == 0) glGenBuffers(1, &gpu.ebo);
    glBindBuffer(GL_ARRAY_BUFFER, gpu.vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(verts.size() * sizeof(BakedVertex)),
                 verts.data(), GL_DYNAMIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gpu.ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(indices.size() * sizeof(uint32_t)),
                 indices.data(), GL_DYNAMIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindVertexArray(0);
    gpu.indexCount = (uint32_t)indices.size();
#if IMC_SHADOW_VSM
    addShadowGeometryChange(section.getChunkX(), section.getSectionY(), section.getChunkZ());
#endif
}
#endif

void ChunkRenderer::rebuildDrawCommands(ChunkManager& cm) {
    PROFILE_SCOPE("rebuildDrawCommands");
    const uint32_t visGeneration = cm.getVisibilityGeneration();

#ifdef IMC_BAKED_SECTION_MESH
    if (true) {
#else
    if (!kUseGpuFrustumCulling) {
#endif
        if (!m_drawListDirty && visGeneration == m_lastBuiltVisGeneration) {
            Profiler::addCounter("rdc.drawCmdCount", (int64_t)m_drawCommands.size());
            Profiler::addCounter("rdc.visibleInstances", (int64_t)m_visibleInstanceCount);
            Profiler::addCounter("rdc.rebuildSkipped", 1);
            return;
        }
        Profiler::addCounter("rdc.rebuildSkipped", 0);

        m_drawCommands.clear();
        m_sectionBases.clear();
#ifdef IMC_BAKED_SECTION_MESH
        m_visibleSections.clear();
#endif
        m_visibleInstanceCount = 0;

        {
            PROFILE_SCOPE("rdc.cullPass");
            const auto& cfg = RuntimeConfig::get();
            const bool detailed = cfg.profileDetailed;
            const Camera* cam = m_camera.get();
            if (!cam) return;
            int cameraSectionY = (int)(cam->Position.y / Section::HEIGHT);
            int maxDownSections = cfg.verticalCullRatio > 0.0f
                ? (int)(m_renderRadius * cfg.verticalCullRatio) : 0;

            std::array<glm::vec4, 6> frustumPlanes;
            const std::array<glm::vec4, 6>* pPlanes = nullptr;
            if (cam->FrustumCullingEnabled) {
                frustumPlanes = cam->GetFrustumPlanes();
                pPlanes = &frustumPlanes;
            }

            int chunkTotal = 0, chunkCoarseCull = 0;
            int64_t coarseVisUs = 0, getMaskUs = 0, emitCmdUs = 0;

            for (Chunk* chunk : cm.getActiveChunks()) {
                if (!chunk->isMeshReady()) continue;
                ++chunkTotal;
                std::chrono::steady_clock::time_point t0, t1, t2, t3;
                if (detailed) t0 = std::chrono::steady_clock::now();
                bool visible = chunk->isChunkPotentiallyVisible(cam);
                if (detailed) {
                    t1 = std::chrono::steady_clock::now();
                    coarseVisUs += std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
                }
                if (!visible) { ++chunkCoarseCull; continue; }

                uint32_t mask = chunk->getVisibleSectionMask(cam, cameraSectionY, maxDownSections, pPlanes, detailed);
                if (detailed) {
                    t2 = std::chrono::steady_clock::now();
                    getMaskUs += std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1).count();
                }
                while (mask) {
                    int sy = lowestBitIndex(mask);
                    mask &= mask - 1u;
                    Section& section = chunk->getSection(sy);
#ifdef IMC_BAKED_SECTION_MESH
                    if (!section.bakedGpu().valid()) continue;
                    m_visibleSections.push_back(&section);
                    m_visibleInstanceCount += (int)section.bakedGpu().indexCount;
#else
                    const ChunkArena::Slot& slot = section.getGpuSlot();
                    if (!slot.valid() || slot.count == 0) continue;
                    DrawElementsIndirectCommand cmd{};
                    cmd.count = 6;
                    cmd.instanceCount = slot.count;
                    cmd.firstIndex = 0;
                    cmd.baseVertex = 0;
                    cmd.baseInstance = slot.offset;
                    m_drawCommands.push_back(cmd);

                    glm::ivec2 cp = chunk->getPosition();
                    m_sectionBases.emplace_back(
                        float(cp.x * Chunk::WIDTH),
                        float(sy * Section::HEIGHT),
                        float(cp.y * Chunk::DEPTH),
                        0.0f);
                    m_visibleInstanceCount += slot.count;
#endif
                }
                if (detailed) {
                    t3 = std::chrono::steady_clock::now();
                    emitCmdUs += std::chrono::duration_cast<std::chrono::microseconds>(t3 - t2).count();
                }
            }
            if (detailed) {
                Profiler::addSample("rdc.cull.coarseVis", "rdc.cullPass", coarseVisUs);
                Profiler::addSample("rdc.cull.getMask", "rdc.cullPass", getMaskUs);
                Profiler::addSample("rdc.cull.emitCmd", "rdc.cullPass", emitCmdUs);
                Profiler::addCounter("rdc.chunkTotal", chunkTotal);
                Profiler::addCounter("rdc.chunkCoarseCull", chunkCoarseCull);
            }
        }
        Profiler::addCounter("rdc.drawCmdCount", (int64_t)m_drawCommands.size());
        Profiler::addCounter("rdc.visibleInstances", (int64_t)m_visibleInstanceCount);
        {
            PROFILE_SCOPE("rdc.syncGpuBuffers");
            syncIndirectBuffer();
            syncSectionBaseSSBO();
        }
        m_lastBuiltVisGeneration = visGeneration;
        m_drawListDirty = false;
        return;
    }

    bool cameraMoved = (visGeneration != m_lastBuiltVisGeneration);
    bool needRebuild = m_drawListDirty || cameraMoved;
    if (needRebuild) {
        PROFILE_SCOPE("rdc.rebuildFull");
        rebuildFullDrawList(cm);
        {
            PROFILE_SCOPE("rdc.syncGpuBuffers");
            syncIndirectBuffer();
            syncSectionBaseSSBO();
        }
    } else {
        Profiler::addCounter("rdc.drawCmdCount", (int64_t)m_drawCommands.size());
        Profiler::addCounter("rdc.visibleInstances", (int64_t)m_visibleInstanceCount);
        Profiler::addCounter("rdc.rebuildSkipped", 1);
        return;
    }
    Profiler::addCounter("rdc.rebuildSkipped", 0);

    if (!m_drawCommands.empty()) {
        PROFILE_SCOPE("rdc.gpuCull");
        dispatchGpuCull(m_camera.get());
    }
    Profiler::addCounter("rdc.drawCmdCount", (int64_t)m_drawCommands.size());
    Profiler::addCounter("rdc.visibleInstances", (int64_t)m_visibleInstanceCount);
    m_lastBuiltVisGeneration = visGeneration;
    m_drawListDirty = false;
}

void ChunkRenderer::rebuildFullDrawList(ChunkManager& cm) {
    PROFILE_SCOPE("rebuildFullDrawList");
    m_drawCommands.clear();
    m_sectionBases.clear();
    m_visibleInstanceCount = 0;
    const Camera* cam = m_camera.get();

    for (Chunk* chunk : cm.getActiveChunks()) {
        if (!chunk->isMeshReady()) continue;
        if (cam && !chunk->isChunkPotentiallyVisible(cam)) continue;
        uint32_t mask = chunk->getNonEmptyMask();
        while (mask) {
            int sy = lowestBitIndex(mask);
            mask &= mask - 1u;
            const ChunkArena::Slot& slot = chunk->getSection(sy).getGpuSlot();
            if (!slot.valid() || slot.count == 0) continue;
            DrawElementsIndirectCommand cmd{};
            cmd.count = 6;
            cmd.instanceCount = slot.count;
            cmd.firstIndex = 0;
            cmd.baseVertex = 0;
            cmd.baseInstance = slot.offset;
            m_drawCommands.push_back(cmd);

            glm::ivec2 cp = chunk->getPosition();
            float countBits;
            uint32_t countVal = slot.count;
            std::memcpy(&countBits, &countVal, sizeof(float));
            m_sectionBases.emplace_back(
                float(cp.x * Chunk::WIDTH),
                float(sy * Section::HEIGHT),
                float(cp.y * Chunk::DEPTH),
                countBits);
            m_visibleInstanceCount += slot.count;
        }
    }
}

void ChunkRenderer::dispatchGpuCull(const Camera* cam) {
    if (!cam) return;
    const auto& cfg = RuntimeConfig::get();
    const int numCommands = (int)m_drawCommands.size();
    if (m_cullParamsUBO == 0) {
        glGenBuffers(1, &m_cullParamsUBO);
        glBindBuffer(GL_UNIFORM_BUFFER, m_cullParamsUBO);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(GpuCullParams), nullptr, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
    }
    GpuCullParams cullParams{};
    if (cam->FrustumCullingEnabled) {
        auto planes = cam->GetFrustumPlanes();
        for (int i = 0; i < 6; ++i) cullParams.frustumPlanes[i] = planes[i];
    } else {
        for (int i = 0; i < 6; ++i) cullParams.frustumPlanes[i] = glm::vec4(0.0f);
    }
    cullParams.cameraPosDist = glm::vec4(cam->Position, 300.0f);
    int cameraSectionY = (int)(cam->Position.y / Section::HEIGHT);
    int maxDownSections = cfg.verticalCullRatio > 0.0f
        ? (int)(m_renderRadius * cfg.verticalCullRatio) : 0;
    cullParams.cullSettings = glm::ivec4(maxDownSections, cameraSectionY, numCommands, 0);

    glBindBuffer(GL_UNIFORM_BUFFER, m_cullParamsUBO);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(GpuCullParams), &cullParams);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);

    m_frustumCullShader.use();
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, m_sectionBaseSSBO);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, m_indirectBuffer);
    glBindBufferBase(GL_UNIFORM_BUFFER, 2, m_cullParamsUBO);
    GLuint numGroups = (GLuint)((numCommands + 63) / 64);
    glDispatchCompute(numGroups, 1, 1);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, 0);
    glBindBufferBase(GL_UNIFORM_BUFFER, 2, 0);
    glUseProgram(0);
}

void ChunkRenderer::syncIndirectBuffer() {
    if (!m_indirectBuffer || m_drawCommands.empty()) return;
    GLsizeiptr needed = (GLsizeiptr)m_drawCommands.size() * sizeof(DrawElementsIndirectCommand);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, m_indirectBuffer);
    if (needed > m_indirectBufferCapacityBytes) {
        m_indirectBufferCapacityBytes = needed * 2;
        glBufferData(GL_DRAW_INDIRECT_BUFFER, m_indirectBufferCapacityBytes, nullptr, GL_DYNAMIC_DRAW);
    }
    glBufferSubData(GL_DRAW_INDIRECT_BUFFER, 0, needed, m_drawCommands.data());
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
}

void ChunkRenderer::syncSectionBaseSSBO() {
    if (!m_sectionBaseSSBO || m_sectionBases.empty()) return;
    GLsizeiptr needed = (GLsizeiptr)m_sectionBases.size() * sizeof(glm::vec4);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_sectionBaseSSBO);
    if (needed > m_sectionBaseCapacityBytes) {
        m_sectionBaseCapacityBytes = needed * 2;
        glBufferData(GL_SHADER_STORAGE_BUFFER, m_sectionBaseCapacityBytes, nullptr, GL_DYNAMIC_DRAW);
    }
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, needed, m_sectionBases.data());
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

// ── 光照 SSBO ────────────────────────────────────────────────────

void ChunkRenderer::bindLightSSBOs() const {
    if (m_lightSSBO) glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, m_lightSSBO);
    if (m_sectionMapSSBO) glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, m_sectionMapSSBO);
}

void ChunkRenderer::uploadLightSSBOs(ChunkManager& cm) {
    auto camPos = cm.getLastVisCameraPos();
    int R = cm.getRenderRadius();
    int camSecX = (int)std::floor(camPos.x / 16.0f);
    int camSecY = glm::clamp((int)std::floor(camPos.y / 16.0f), 0, Chunk::SECTION_COUNT - 1);
    int camSecZ = (int)std::floor(camPos.z / 16.0f);
    glm::ivec3 camSecMin(camSecX - R, 0, camSecZ - R);
    glm::ivec3 camSecMax(camSecX + R, Chunk::SECTION_COUNT - 1, camSecZ + R);

    bool camChanged = (camSecMin != m_lightSecMin || camSecMax != m_lightSecMax);
    bool mapDirty = cm.isLightSectionMapDirty() || camChanged;
    if (camChanged) {
        m_lightSecMin = camSecMin;
        m_lightSecMax = camSecMax;
    }

    const auto& lightCaches = cm.getLightCaches();
    const auto& dirtySet = cm.getDirtyLightSections();
    if (!mapDirty && dirtySet.empty()) return;

    glm::ivec3 range = camSecMax - camSecMin + 1;
    int totalSlots = range.x * range.y * range.z;

    auto ensureSSBOCapacity = [this](GLsizeiptr neededBytes) {
        if (!m_lightSSBO) {
            glGenBuffers(1, &m_lightSSBO);
            GLsizeiptr initialSize = std::max(neededBytes,
                (GLsizeiptr)(256 * (GLsizeiptr)SectionLightCache::BYTES));
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_lightSSBO);
            glBufferData(GL_SHADER_STORAGE_BUFFER, initialSize, nullptr, GL_DYNAMIC_DRAW);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            m_lightSSBOSize = initialSize;
        }
        if (m_lightSSBOSize < neededBytes) {
            GLsizeiptr newSize = m_lightSSBOSize;
            while (newSize < neededBytes) newSize *= 2;
            GLuint newSSBO;
            glGenBuffers(1, &newSSBO);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, newSSBO);
            glBufferData(GL_SHADER_STORAGE_BUFFER, newSize, nullptr, GL_DYNAMIC_DRAW);
            if (m_lightSSBOSize > 0) {
                glBindBuffer(GL_COPY_READ_BUFFER, m_lightSSBO);
                glBindBuffer(GL_COPY_WRITE_BUFFER, newSSBO);
                glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, m_lightSSBOSize);
                glBindBuffer(GL_COPY_READ_BUFFER, 0);
                glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
                glDeleteBuffers(1, &m_lightSSBO);
            }
            m_lightSSBO = newSSBO;
            m_lightSSBOSize = newSize;
        }
    };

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
        GLsizeiptr needed = (GLsizeiptr)(slot + 1) * SectionLightCache::BYTES;
        ensureSSBOCapacity(needed);
        return slot;
    };

    auto uploadDirtySectionBound = [&](uint64_t secKey, const SectionLightCache& cache) {
        if (!cache.hasAnyLight()) return;
        int slot = assignSlot(secKey);
        GLintptr offset = (GLintptr)slot * SectionLightCache::BYTES;
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, offset,
                        (GLsizeiptr)SectionLightCache::BYTES, cache.rawData());
    };

    if (mapDirty) {
        // 回收已不存在/已无光的 section 槽位
        for (auto it = m_lightSlotMap.begin(); it != m_lightSlotMap.end(); ) {
            auto cit = lightCaches.find(it->first);
            if (cit == lightCaches.end() || !cit->second.hasAnyLight()) {
                m_lightFreeSlots.push_back(it->second);
                it = m_lightSlotMap.erase(it);
            } else ++it;
        }

        std::vector<int32_t> sectionMap(totalSlots, -1);
        for (const auto& [key, cache] : lightCaches) {
            if (!cache.hasAnyLight()) continue;
            int chunkX = int(int32_t((key >> 32) & 0xFFFFFFu));
            int chunkZ = int(int32_t((key >> 8)  & 0xFFFFFFu));
            int sectionY = int(key & 0xFFu);
            if (chunkX & 0x800000) chunkX |= ~0xFFFFFF;
            if (chunkZ & 0x800000) chunkZ |= ~0xFFFFFF;
            glm::ivec3 rel = glm::ivec3(chunkX, sectionY, chunkZ) - camSecMin;
            if (rel.x < 0 || rel.x >= range.x || rel.y < 0 || rel.y >= range.y ||
                rel.z < 0 || rel.z >= range.z) continue;
            int slot = assignSlot(key);
            int mapIdx = rel.x + rel.y * range.x + rel.z * range.x * range.y;
            sectionMap[mapIdx] = slot * (int)SectionLightCache::CELLS;
        }

        GLsizeiptr mapBytes = (GLsizeiptr)sectionMap.size() * sizeof(int32_t);
        if (!m_sectionMapSSBO || m_sectionMapSSBOSize < mapBytes) {
            if (!m_sectionMapSSBO) glGenBuffers(1, &m_sectionMapSSBO);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_sectionMapSSBO);
            glBufferData(GL_SHADER_STORAGE_BUFFER, mapBytes, sectionMap.data(), GL_DYNAMIC_DRAW);
            m_sectionMapSSBOSize = mapBytes;
        } else {
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_sectionMapSSBO);
            glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, mapBytes, sectionMap.data());
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

        glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_lightSSBO);
        for (uint64_t secKey : dirtySet) {
            auto it = lightCaches.find(secKey);
            if (it != lightCaches.end()) uploadDirtySectionBound(secKey, it->second);
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        cm.clearDirtyLightSections();
        cm.clearLightSectionMapDirty();
    } else {
        if (!dirtySet.empty()) {
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_lightSSBO);
            for (uint64_t secKey : dirtySet) {
                auto it = lightCaches.find(secKey);
                if (it != lightCaches.end()) uploadDirtySectionBound(secKey, it->second);
            }
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            cm.clearDirtyLightSections();
        }
    }
    m_drawListDirty = true;
}

#if IMC_SHADOW_VSM
void ChunkRenderer::addShadowGeometryChange(int chunkX, int sectionY, int chunkZ) {
    if (m_shadowGeometryChanges.size() >= 512) {
        m_shadowFullInvalidate = true;
        m_shadowGeometryChanges.clear();
        return;
    }
    ShadowGeometryChange c;
    c.min = glm::vec3(
        (float)(chunkX * Section::WIDTH),
        (float)(sectionY * Section::HEIGHT),
        (float)(chunkZ * Section::DEPTH));
    c.max = c.min + glm::vec3((float)Section::WIDTH,
                              (float)Section::HEIGHT,
                              (float)Section::DEPTH);
    m_shadowGeometryChanges.push_back(c);
}

void ChunkRenderer::consumeShadowGeometryChanges(std::vector<ShadowGeometryChange>& out,
                                                 bool& fullInvalidate) const {
    out.swap(m_shadowGeometryChanges);
    m_shadowGeometryChanges.clear();
    fullInvalidate = m_shadowFullInvalidate;
    m_shadowFullInvalidate = false;
}

void ChunkRenderer::collectShadowCasterSections(std::vector<ShadowCasterSection>& out) const {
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
            ShadowCasterSection c;
            c.origin = glm::vec3(
                (float)(cp.x * Section::WIDTH),
                (float)(sy * Section::HEIGHT),
                (float)(cp.y * Section::DEPTH));
#ifdef IMC_BAKED_SECTION_MESH
            if (!sec.bakedGpu().valid()) continue;
            c.count = sec.bakedGpu().indexCount;
            c.section = &sec;
#else
            const ChunkArena::Slot& slot = sec.getGpuSlot();
            if (!slot.valid() || slot.count == 0) continue;
            c.count = slot.count;
            c.baseInstance = slot.offset;
#endif
            out.push_back(c);
        }
    }
}
#endif
