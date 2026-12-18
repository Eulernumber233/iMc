#include "ChunkManager.h"
#include "Chunk.h"
#include "Section.h"
#include "../generate/TerrainGenerator.h"
#include "../RuntimeConfig.h"
#include "../save/ChunkSaveManager.h"
#include "../debug/Profiler.h"
#include <array>
#include <iostream>
#include <algorithm>
#include <cstring>
#include <thread>
#include <shared_mutex>
#include <GLFW/glfw3.h>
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
}

ChunkManager::ChunkManager(uint64_t seed)
    : m_renderRadius(8) {
    m_generator = std::make_shared<TerrainGenerator>();
    m_generator->setSeed(seed);
}

ChunkManager::~ChunkManager() {
    m_workerPool.stop();

    m_loadedChunks.clear();
    m_blockReady.clear();
    m_pendingBlockData.clear();
    m_pendingMeshResults.clear();
    m_activeChunks.clear();
    m_sectionSlots.clear();
    m_drawCommands.clear();
    m_inFlight.clear();
    m_meshInFlight.clear();

    if (m_indirectBuffer) {
        glDeleteBuffers(1, &m_indirectBuffer);
        m_indirectBuffer = 0;
    }
    if (m_sectionBaseSSBO) {
        glDeleteBuffers(1, &m_sectionBaseSSBO);
        m_sectionBaseSSBO = 0;
    }
    if (m_lightSSBO) {
        glDeleteBuffers(1, &m_lightSSBO);
        m_lightSSBO = 0;
    }
    if (m_sectionMapSSBO) {
        glDeleteBuffers(1, &m_sectionMapSSBO);
        m_sectionMapSSBO = 0;
    }
    if (m_cullParamsUBO) {
        glDeleteBuffers(1, &m_cullParamsUBO);
        m_cullParamsUBO = 0;
    }
#ifdef IMC_BAKED_SECTION_MESH
    if (m_bakedUploadVAO) {
        glDeleteVertexArrays(1, &m_bakedUploadVAO);
        m_bakedUploadVAO = 0;
    }
#endif
    m_lightCaches.clear();
    m_lightSlotMap.clear();
    m_lightFreeSlots.clear();
    m_dirtyLightSections.clear();
    m_lightNextSlot = 0;
    m_lightSSBOSize = 0;
    m_sectionMapSSBOSize = 0;
    m_arena.shutdown();
}

SectionKey ChunkManager::makeSectionKey(int chunkX, int chunkZ, int sectionY) {
    uint64_t ux = (uint32_t)chunkX & 0xFFFFFFu;
    uint64_t uz = (uint32_t)chunkZ & 0xFFFFFFu;
    uint64_t uy = (uint32_t)sectionY & 0xFFu;
    return (ux << 32) | (uz << 8) | uy;
}

void ChunkManager::initialize(int renderRadius, const glm::vec3& cameraPos) {
    m_renderRadius = renderRadius;
    m_maxUploadsPerFrame = RuntimeConfig::get().maxUploadsPerFrame;
    m_maxInflightRequests = RuntimeConfig::get().maxInflightRequests;
    m_autoSaveIntervalSec = RuntimeConfig::get().autoSaveIntervalSec;
    m_retainMargin = RuntimeConfig::get().retainMarginChunks;
    m_lastSaveCheckTime = glfwGetTime();
    m_currentCenterChunk = glm::ivec2(
        (int)std::floor(cameraPos.x / Chunk::WIDTH),
        (int)std::floor(cameraPos.z / Chunk::DEPTH)
    );

#ifndef IMC_BAKED_SECTION_MESH
    // 烘焙路径不经过 arena（每 section 自有 VBO/EBO），不预分配这块显存。
    const uint32_t initialInstances = std::max<uint32_t>(1u << 16,
        (uint32_t)((2 * renderRadius + 1) * (2 * renderRadius + 1) * 1024));
    m_arena.initialize(initialInstances);
#endif

    // 预分配 hash map 容量，防止 rehash 导致 BlockReadyEntry 地址变化
    // （MeshBuildInput 持有指向 BlockReadyEntry::blocks 的原始指针）
    int maxChunks = (2 * (m_renderRadius + m_retainMargin) + 1);
    maxChunks = maxChunks * maxChunks + 64; // 留余量
    m_loadedChunks.reserve(maxChunks);
    m_blockReady.reserve(maxChunks);
    m_inFlight.reserve(maxChunks);
    m_meshInFlight.reserve(maxChunks);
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
    // 烘焙路径：上传 EBO 时需要一个 VAO（core profile 下 VAO 0 不能绑定 EBO）。
    glGenVertexArrays(1, &m_bakedUploadVAO);
#endif

    // 初始化光照缓存 GPU 资源
    // 光照 SSBO 延迟初始化（首次 upload 时创建）

    int n = RuntimeConfig::get().workerThreads;
    if (n <= 0) {
        int hw = (int)std::thread::hardware_concurrency();
        n = std::max(2, std::min(8, hw - 2));
    }
    m_workerPool.start(m_generator.get(), n);

    updateActiveChunks(cameraPos);
}

void ChunkManager::update(std::shared_ptr<Camera> camera) {
    PROFILE_SCOPE("ChunkManager::update");
    m_camera = camera;
    glm::ivec2 cameraChunk(
        (int)std::floor(m_camera->Position.x / Chunk::WIDTH),
        (int)std::floor(m_camera->Position.z / Chunk::DEPTH)
    );
    if (cameraChunk != m_currentCenterChunk) {
        m_currentCenterChunk = cameraChunk;
        updateActiveChunks(m_camera->Position);
        m_needChunkScan = true;
    }

    float camDist = glm::distance(m_lastVisCameraPos, m_camera->Position);
    float YawDelta = std::abs(m_lastVisCameraYaw - m_camera->Yaw);
    float YawDelta_w = std::fmod(YawDelta, 360.0f);// 处理角度 wrap-around
    float PitchDelta = std::abs(m_lastVisCameraPitch - m_camera->Pitch);
    if (camDist > 1.0f || PitchDelta > 0.1f || (YawDelta > 1.0 && YawDelta_w > 1.0)) {
        m_lastVisCameraPos = m_camera->Position;
        m_lastVisCameraYaw = m_camera->Yaw;
        m_lastVisCameraPitch = m_camera->Pitch;
        ++m_visGeneration;
    }

    // Task 1 集成：block data 进入 BLOCK_READY，通知邻居，触发 Task 2 检查
    integrateBlockData();
    // Task 2 集成：mesh 结果进入 m_loadedChunks
    integrateMeshResults();
    // Task 3 集成：光照 BFS 结果写入 m_lightCaches
    drainLightResults();

    if (m_needChunkScan && (int)m_inFlight.size() < m_maxInflightRequests) {
        PROFILE_SCOPE("requestMissingChunks");
        requestMissingChunks();
    }

    rebuildDrawCommands();

    if (m_saveManager) {
        double now = glfwGetTime();
        float dt = (float)(now - m_lastSaveCheckTime);
        m_lastSaveCheckTime = now;

        m_autoSaveTimer += dt;
        if (m_autoSaveTimer >= (float)m_autoSaveIntervalSec) {
            doAutoSave();
            m_autoSaveTimer = 0.0f;
        }

        // 远距离卸载降频：每 UNLOAD_CHECK_INTERVAL_SEC 扫一次即可，
        // chunk 不会在一帧内从渲染半径冲到卸载半径外（边界在 render+UNLOAD_MARGIN 之外）。
        m_unloadTimer += dt;
        if (m_unloadTimer >= UNLOAD_CHECK_INTERVAL_SEC) {
            unloadDistantChunks();
            m_unloadTimer = 0.0f;
        }
    }
}

// ============================================================================
// Chunk 查询
// ============================================================================

Chunk* ChunkManager::getChunk(const glm::ivec2& chunkPos) {
    auto it = m_loadedChunks.find(chunkPosToKey(chunkPos));
    return it != m_loadedChunks.end() ? it->second.get() : nullptr;
}

Chunk* ChunkManager::getChunk(int x, int z) {
    return getChunk(glm::ivec2(x, z));
}

Chunk* ChunkManager::getChunkAnyState(const glm::ivec2& chunkPos) {
    ChunkKey key = chunkPosToKey(chunkPos);
    auto it = m_loadedChunks.find(key);
    if (it != m_loadedChunks.end()) return it->second.get();
    // BLOCK_READY 中的 chunk 有方块数据但无 mesh，仍返回 nullptr（调用方需要 Chunk*）
    return nullptr;
}

// 取某个 chunk 的 16 个 section BlockBox（数据 + 锁），填入 out（每个 shared_ptr +1 引用）。
// LOADED 从各 Section 取，BLOCK_READY 从 entry 取 —— 两者都是【同一份】数据源（无第二份快照）。
// 找到返回 true。out 里持有 shared_ptr 即保证 box 在调用方使用期间不被释放。
bool ChunkManager::getChunkBoxes(const glm::ivec2& chunkPos, ChunkBoxes& out) {
    ChunkKey key = chunkPosToKey(chunkPos);
    auto itBR = m_blockReady.find(key);
    if (itBR != m_blockReady.end()) {
        out = itBR->second.boxes;  // 拷 shared_ptr 数组，引用计数 +1
        return true;
    }
    auto itLoaded = m_loadedChunks.find(key);
    if (itLoaded != m_loadedChunks.end()) {
        for (int sy = 0; sy < CHUNK_SECTION_COUNT; ++sy) {
            out[sy] = itLoaded->second->getSectionBox(sy);
        }
        return true;
    }
    return false;
}

// 仅判断某 chunk 是否有方块数据（LOADED 或 BLOCK_READY）。
bool ChunkManager::hasBlockData(const glm::ivec2& chunkPos) const {
    ChunkKey key = chunkPosToKey(chunkPos);
    return m_blockReady.find(key) != m_blockReady.end()
        || m_loadedChunks.find(key) != m_loadedChunks.end();
}

std::vector<glm::ivec2> ChunkManager::getActiveChunkPositions() const {
    std::vector<glm::ivec2> ret;
    ret.reserve(m_activeChunks.size());
    for (auto chunk : m_activeChunks) ret.push_back(chunk->getPosition());
    return ret;
}

std::vector<glm::ivec2> ChunkManager::getLoadedChunkPositions() const {
    std::vector<glm::ivec2> ret;
    ret.reserve(m_loadedChunks.size());
    for (auto& kv : m_loadedChunks) ret.push_back(kv.second->getPosition());
    return ret;
}

std::vector<glm::ivec2> ChunkManager::getBlockReadyChunkPositions() const {
    std::vector<glm::ivec2> ret;
    ret.reserve(m_blockReady.size());
    for (auto& kv : m_blockReady) {
        int32_t cx = static_cast<int32_t>(kv.first >> 32);
        int32_t cz = static_cast<int32_t>(kv.first & 0xFFFFFFFFLL);
        ret.emplace_back(cx, cz);
    }
    return ret;
}

void ChunkManager::setTrackPromotions(bool v) {
    m_trackPromotions = v;
    if (!v) return;
    // 把当前已有的 block-ready / loaded chunk 一次性灌入晋升队列，
    // 让开启追踪之前就晋升的 chunk 也能走增量推送路径。
    m_promotedChunks.clear();
    m_promotedChunks.reserve(m_blockReady.size() + m_loadedChunks.size());
    for (auto& kv : m_blockReady) {
        int32_t cx = static_cast<int32_t>(kv.first >> 32);
        int32_t cz = static_cast<int32_t>(kv.first & 0xFFFFFFFFLL);
        m_promotedChunks.emplace_back(cx, cz);
    }
    for (auto& kv : m_loadedChunks) {
        m_promotedChunks.push_back(kv.second->getPosition());
    }
}

void ChunkManager::setRenderRadius(int radius) {
    if (radius > 0 && radius != m_renderRadius) {
        m_renderRadius = radius;
        updateActiveChunks(glm::vec3(
            m_currentCenterChunk.x * Chunk::WIDTH + Chunk::WIDTH / 2.0f,
            Chunk::HEIGHT / 2.0f,
            m_currentCenterChunk.y * Chunk::DEPTH + Chunk::DEPTH / 2.0f
        ));
    }
}

void ChunkManager::printStats() const {
    std::cout << "=== Chunk Manager Stats ===" << std::endl;
    std::cout << "Render Radius: " << m_renderRadius << std::endl;
    std::cout << "Loaded Chunks: " << getLoadedChunkCount() << std::endl;
    std::cout << "Block-Ready: " << getBlockReadyCount() << std::endl;
    std::cout << "Mesh In-Flight: " << getMeshInFlightCount() << std::endl;
    std::cout << "Active Chunks: " << getActiveChunkCount() << std::endl;
    std::cout << "Visible Instances: " << m_visibleInstanceCount << std::endl;
    std::cout << "InFlight: " << m_inFlight.size()
        << " / WorkerPending: " << m_workerPool.pendingCount() << std::endl;
    std::cout << "Arena: " << m_arena.getInUse() << " / " << m_arena.getCapacity()
        << " | freeBlocks=" << m_arena.getFreeBlockCount()
        << " largestFree=" << m_arena.getLargestFreeBlock() << std::endl;
    std::cout << "===========================" << std::endl;
}

ChunkKey ChunkManager::chunkPosToKey(const glm::ivec2& pos) const {
    return ((int64_t)(uint32_t)pos.x << 32) | (int64_t)(uint32_t)pos.y;
}

bool ChunkManager::isWithinActiveRadius(const glm::ivec2& chunkPos,
    const glm::ivec2& centerChunk) const {
    int dx = std::abs(chunkPos.x - centerChunk.x);
    int dz = std::abs(chunkPos.y - centerChunk.y);
    return dx <= m_renderRadius && dz <= m_renderRadius;
}

bool ChunkManager::isWithinEvictRadius(const glm::ivec2& chunkPos,
    const glm::ivec2& centerChunk) const {
    int dx = std::abs(chunkPos.x - centerChunk.x);
    int dz = std::abs(chunkPos.y - centerChunk.y);
    int r = m_renderRadius + EVICT_MARGIN_CHUNKS;
    return dx <= r && dz <= r;
}

bool ChunkManager::isDataRelevant(const glm::ivec2& chunkPos, int margin) const {
    // 加载中心为空（客户端/单机）→ 退化为只看本机相机中心 + 渲染半径
    if (m_loadCenters.empty()) {
        int r = m_renderRadius + margin;
        int dx = std::abs(chunkPos.x - m_currentCenterChunk.x);
        int dz = std::abs(chunkPos.y - m_currentCenterChunk.y);
        return dx <= r && dz <= r;
    }
    // per-center：每个中心用自己的半径 + margin
    for (const auto& c : m_loadCenters) {
        int r = c.radius + margin;
        int dx = std::abs(chunkPos.x - c.center.x);
        int dz = std::abs(chunkPos.y - c.center.y);
        if (dx <= r && dz <= r) return true;
    }
    return false;
}

void ChunkManager::updateActiveChunks(const glm::vec3& cameraPos) {
    m_activeChunks.clear();
    m_drawListDirty = true;  // active 集合变化 → draw list 需重建

    for (int dx = -m_renderRadius; dx <= m_renderRadius; ++dx) {
        for (int dz = -m_renderRadius; dz <= m_renderRadius; ++dz) {
            glm::ivec2 chunkPos(m_currentCenterChunk.x + dx, m_currentCenterChunk.y + dz);
            if (Chunk* chunk = getChunk(chunkPos)) {
                m_activeChunks.push_back(chunk);
            }
        }
    }

    // 重新检查 m_blockReady 中进入活跃半径的区块，尝试投递 mesh
    // （玩家移动到新位置后，之前为远程客户端生成而跳过 mesh 的区块可能需要 mesh 了）
    for (auto& [key, entry] : m_blockReady) {
        int cx = (int32_t)(key >> 32);
        int cz = (int32_t)(key & 0xFFFFFFFFLL);
        glm::ivec2 cp(cx, cz);
        if (isWithinActiveRadius(cp, m_currentCenterChunk)) {
            checkAndSubmitMesh(cp);
        }
    }

    if ((int)m_inFlight.size() < m_maxInflightRequests) {
        requestMissingChunks();
    }
    
    // 重新检查 m_loadedChunks 中的 chunk，踢出超出卸载半径的 GPU slot
    evictFarChunkSlots();
}

void ChunkManager::evictFarChunkSlots() {
    PROFILE_SCOPE("evictFarChunkSlots");
    for (auto& kv : m_loadedChunks) {
        Chunk* chunk = kv.second.get();
        if (!chunk) continue;
        glm::ivec2 cp = chunk->getPosition();
        if (isWithinEvictRadius(cp, m_currentCenterChunk)) continue;

#ifdef IMC_BAKED_SECTION_MESH
        // 烘焙模式没有 arena slot，驱逐对象是 section 自己的 VBO/EBO。
        // CPU 顶点流保留，重入渲染半径时由 uploadPass 重新上传。
        for (int sy = 0; sy < Chunk::SECTION_COUNT; ++sy) {
            Section& sec = chunk->getSection(sy);
            if (!sec.bakedGpu().valid()) continue;
            sec.releaseBakedGpu();
            sec.notifyGpuSlotReleased();  // 内部置 m_dirty，重入界时重新上传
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
            SectionKey key = makeSectionKey(cp.x, cp.y, sy);
            m_sectionSlots.erase(key);
            sec.notifyGpuSlotReleased();  // 内部置 m_dirty，重入界时强制全量重传
            chunk->markSectionDirty(sy);  // 同步脏掩码，重入 active 时 uploadPass 才会重传
            m_drawListDirty = true;  // 该 section 不再有 GPU slot → draw list 需重建
#if IMC_SHADOW_VSM
            addShadowGeometryChange(cp.x, sy, cp.y);
#endif
        }
#endif
    }
}

#if IMC_SHADOW_VSM
// VSM caster 集合：所有 loaded chunk 中 GPU 网格有效的 section，**与相机视锥无关**。
// 这样相机旋转不会改变 caster 集合，跨帧页缓存才不会被"新进入视锥的高塔"破坏。
void ChunkManager::collectShadowCasterSections(std::vector<ShadowCasterSection>& out) const {
    out.clear();
    // active 集合按距离选择、与相机朝向无关：转头不会改变 caster 集合。
    // active 半径（renderRadius×16m）大于 VSM 最外层阴影距离，边缘 caster 足够。
    for (Chunk* chunk : m_activeChunks) {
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
                (float)(cp.y * Section::DEPTH));// TODO 精度 后续解决，暂不做讨论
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

void ChunkManager::consumeShadowGeometryChanges(std::vector<ShadowGeometryChange>& out,
                                                bool& fullInvalidate) const {
    out.swap(m_shadowGeometryChanges);
    m_shadowGeometryChanges.clear();
    fullInvalidate = m_shadowFullInvalidate;
    m_shadowFullInvalidate = false;
}

void ChunkManager::addShadowGeometryChange(int chunkX, int sectionY, int chunkZ) {
    // 启动/传送时可能一次产生大量变更：超过阈值直接整层失效，避免列表膨胀。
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
#endif

// ============================================================================
// Task 1 投递：requestMissingChunks / requestChunkLoad / forceChunkLoad / importChunkData
// ============================================================================

void ChunkManager::requestMissingChunks() {
    // 网络客户端：清理超时的 in-flight 条目，避免僵尸请求占满槽位
    if (m_networkClient) {
        double now = glfwGetTime();
        for (auto it = m_inFlight.begin(); it != m_inFlight.end(); ) {
            if (now - it->second > INFLIGHT_TIMEOUT_SEC) {
                int cx = (int32_t)(it->first >> 32);
                int cz = (int32_t)(it->first & 0xFFFFFFFFLL);
                printf("[ChunkManager] inflight timeout for (%d,%d) after %.1fs, re-requesting\n",
                    cx, cz, now - it->second);
                it = m_inFlight.erase(it);
            } else {
                ++it;
            }
        }
    }

    // 所有模式：踢出"玩家已跑远"的在途请求（超出 render + retain）。
    for (auto it = m_inFlight.begin(); it != m_inFlight.end(); ) {
        int cx = (int32_t)(it->first >> 32);
        int cz = (int32_t)(it->first & 0xFFFFFFFFLL);
        if (!isDataRelevant(glm::ivec2(cx, cz), m_retainMargin)) {
            it = m_inFlight.erase(it);
        } else {
            ++it;
        }
    }

    // 网络客户端：通过回调发送 CHUNK_REQUEST
    if (m_networkClient) {
        if (!m_onRequestChunk) return;
        const int loadR = m_renderRadius + DATA_MARGIN;
        bool foundMissing = false;
        for (int r = 0; r <= loadR; ++r) {
            if ((int)m_inFlight.size() >= m_maxInflightRequests) return;
            for (int dx = -r; dx <= r; ++dx) {
                int absDx = std::abs(dx);
                for (int dz = -r; dz <= r; ++dz) {
                    if (std::max(absDx, std::abs(dz)) != r) continue;
                    glm::ivec2 chunkPos(m_currentCenterChunk.x + dx, m_currentCenterChunk.y + dz);
                    if (getChunk(chunkPos)) continue;
                    ChunkKey key = chunkPosToKey(chunkPos);
                    if (m_blockReady.find(key) != m_blockReady.end()) continue;
                    if (m_inFlight.find(key) != m_inFlight.end()) continue;
                    if ((int)m_inFlight.size() >= m_maxInflightRequests) return;
                    foundMissing = true;
                    m_inFlight[key] = glfwGetTime();
                    m_onRequestChunk(chunkPos.x, chunkPos.y);
                }
            }
        }
        if (!foundMissing) m_needChunkScan = false;
        return;
    }

    // 本地模式（含 Host）：投递 Task 1（方块数据生成/加载）。
    // per-center：围绕所有加载中心（Host + 远程玩家，各带自己的半径）补数据。
    //
    // 投递顺序 = 全局"由近及远"：外层环 r 从 0 递增，对每个 r 只处理"r 落在自己半径内"
    // 的中心的那一环。这样：
    //  - 整体上每个中心的近环都先于任何中心的远环投递（公平、玩家附近优先填满）；
    //  - 半径大的玩家的远环在大 r 时仍会被投递，不会被半径小的玩家饿死（其 ring 早已停发）。
    // 三道 guard（getChunk / m_blockReady / m_inFlight）天然去重，多中心重叠不会重复投递。

    // 加载中心列表：m_loadCenters 为空（单机/初始化）则退化为本机相机中心 + 本机渲染半径
    std::vector<LoadCenter> centers = m_loadCenters;
    if (centers.empty()) centers.push_back({ m_currentCenterChunk, m_renderRadius });

    // 全局最大环上界 = 各中心 (radius + DATA_MARGIN) 的最大值
    int maxLoadR = 0;
    for (const auto& c : centers) maxLoadR = std::max(maxLoadR, c.radius + DATA_MARGIN);

    bool foundMissing = false;
    for (int r = 0; r <= maxLoadR; ++r) {
        if ((int)m_inFlight.size() >= m_maxInflightRequests) {
            m_needChunkScan = true;  // 槽位满，下帧继续
            return;
        }
        for (const auto& c : centers) {
            const int centerLoadR = c.radius + DATA_MARGIN;
            if (r > centerLoadR) continue;   // 该中心半径已扫完，跳过它的这一远环
            for (int dx = -r; dx <= r; ++dx) {
                int absDx = std::abs(dx);
                for (int dz = -r; dz <= r; ++dz) {
                    if (std::max(absDx, std::abs(dz)) != r) continue;
                    glm::ivec2 chunkPos(c.center.x + dx, c.center.y + dz);
                    ChunkKey key = chunkPosToKey(chunkPos);
                    if (getChunk(chunkPos)) continue;
                    if (m_blockReady.find(key) != m_blockReady.end()) continue;
                    if (m_inFlight.find(key) != m_inFlight.end()) continue;
                    if ((int)m_inFlight.size() >= m_maxInflightRequests) {
                        m_needChunkScan = true;
                        return;
                    }
                    foundMissing = true;
                    requestChunkLoad(chunkPos);
                }
            }
        }
    }
    if (!foundMissing) m_needChunkScan = false;
}

void ChunkManager::requestChunkLoad(const glm::ivec2& chunkPos) {
    ChunkKey key = chunkPosToKey(chunkPos);
    if (m_loadedChunks.find(key) != m_loadedChunks.end()) return;
    if (m_blockReady.find(key) != m_blockReady.end()) return;
    if (m_inFlight.find(key) != m_inFlight.end()) return;
    m_inFlight[key] = glfwGetTime();
    m_workerPool.submitBuild(chunkPos);
}

void ChunkManager::forceChunkLoad(const glm::ivec2& chunkPos) {
    ChunkKey key = chunkPosToKey(chunkPos);
    if (m_loadedChunks.find(key) != m_loadedChunks.end()) return;
    if (m_blockReady.find(key) != m_blockReady.end()) return;
    if (m_inFlight.find(key) != m_inFlight.end()) return;
    m_inFlight[key] = glfwGetTime();
    m_workerPool.submitBuild(chunkPos);
}

void ChunkManager::submitNetworkChunkImport(int chunkX, int chunkZ,
                                            std::vector<uint8_t>&& serializedChunk) {
    glm::ivec2 pos(chunkX, chunkZ);
    ChunkKey key = chunkPosToKey(pos);

    // 已就绪则不必再投递（worker 解压是浪费）。整批晋升后的二次到达在这里就被挡掉；
    // 即便漏挡，integrateBlockData 也会再做一次同样的 dup-check（line ~559）。
    if (m_loadedChunks.find(key) != m_loadedChunks.end()) return;
    if (m_blockReady.find(key) != m_blockReady.end()) return;

    // 标记 in-flight（与本地生成的 JOB_BUILD 共用 m_inFlight 语义）。worker 解压完产出
    // BlockDataResult 进 block 完成队列，integrateBlockData 会 erase 掉这个标记。
    m_inFlight[key] = glfwGetTime();
    m_workerPool.submitNetImport(chunkX, chunkZ, std::move(serializedChunk));
}

// ============================================================================
// Task 1 集成：BlockDataResult → BLOCK_READY
// ============================================================================

void ChunkManager::integrateBlockData() {
    PROFILE_SCOPE("integrateBlockData");
    {
        PROFILE_SCOPE("ibd.drain");
        auto results = m_workerPool.drainBlockData();
        if (!results.empty()) {
            Profiler::addCounter("ibd.resultCount", (int64_t)results.size());
            for (auto& r : results) m_pendingBlockData.push_back(std::move(r));
        }
    }
    if (m_pendingBlockData.empty()) return;

    int budget = MAX_BLOCK_INTEGRATE_PER_FRAME;
    while (budget > 0 && !m_pendingBlockData.empty()) {
        auto r = std::move(m_pendingBlockData.front());
        m_pendingBlockData.pop_front();

        ChunkKey key = chunkPosToKey(r->pos);
        m_inFlight.erase(key);

        // 已存在（loaded 或 block-ready）→ 跳过
        if (m_loadedChunks.find(key) != m_loadedChunks.end()) continue;
        if (m_blockReady.find(key) != m_blockReady.end()) continue;

        // 进入 BLOCK_READY（直接 move worker 产出的 16 个 box + 光源缓存）
        BlockReadyEntry entry;
        entry.boxes = std::move(r->boxes);
        entry.lightSources = std::move(r->lightSources);
        m_blockReady[key] = std::move(entry);

        notePromotedChunk(r->pos);
        notifyNeighborsBlockReady(r->pos);
        checkAndSubmitMesh(r->pos);

        --budget;
    }
    Profiler::addCounter("ibd.queueDepth", (int64_t)m_pendingBlockData.size());
}

// ============================================================================
// 邻居标记 & Task 2 触发
// ============================================================================

void ChunkManager::notifyNeighborsBlockReady(const glm::ivec2& pos) {
    // 4 方向邻居偏移
    static const glm::ivec2 offsets[4] = {
        { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 }  // +X, -X, +Z, -Z
    };
    // 邻居视角下的"我"的方向：oppDir[d]
    static const int oppDir[4] = { 1, 0, 3, 2 };

    for (int d = 0; d < 4; ++d) {
        glm::ivec2 nbPos = pos + offsets[d];
        ChunkKey nbKey = chunkPosToKey(nbPos);

        // 邻居在 BLOCK_READY 中 → 标记它"我这一侧已就绪"
        auto itBR = m_blockReady.find(nbKey);
        if (itBR != m_blockReady.end()) {
            itBR->second.neighborBlockReady |= (uint8_t)(1u << oppDir[d]);
            // 检查邻居是否可投递 Task 2
            checkAndSubmitMesh(nbPos);
        }

        // 邻居在 LOADED 中 → 无需操作（loaded 不需要 mesh rebuild）
    }

    // 更新自身的 neighborBlockReady：扫 4 方向，如果邻居有方块数据则置位
    auto itSelf = m_blockReady.find(chunkPosToKey(pos));
    if (itSelf != m_blockReady.end()) {
        for (int d = 0; d < 4; ++d) {
            glm::ivec2 nbPos = pos + offsets[d];
            if (hasBlockData(nbPos)) {
                itSelf->second.neighborBlockReady |= (uint8_t)(1u << d);
            }
        }
    }
}

void ChunkManager::checkAndSubmitMesh(const glm::ivec2& pos) {
    // 服务端模式：只对活跃半径内的区块投递 mesh
    // 为远程客户端生成的区块只需停留在 m_blockReady，客户端拿到数据后自行 mesh
    if (!m_networkClient && !isWithinActiveRadius(pos, m_currentCenterChunk)) return;

    ChunkKey key = chunkPosToKey(pos);

    // 自身必须在 BLOCK_READY
    auto it = m_blockReady.find(key);
    if (it == m_blockReady.end()) return;

    // 已 loaded（stale BlockReadyEntry 尚未清理）→ 不需要重复 mesh
    if (m_loadedChunks.find(key) != m_loadedChunks.end()) return;

    // 已在 mesh 投递中
    if (m_meshInFlight.find(key) != m_meshInFlight.end()) return;

    // 检查 4 方向邻居是否都有方块数据
    static const glm::ivec2 offsets[4] = {
        { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 }
    };

    for (int d = 0; d < 4; ++d) {
        if (!(it->second.neighborBlockReady & (uint8_t)(1u << d))) {
            // 这个方向还没就绪，double-check
            if (hasBlockData(pos + offsets[d])) {
                it->second.neighborBlockReady |= (uint8_t)(1u << d);
            } else {
                return; // 有方向未就绪，不能投递
            }
        }
    }

    // 所有 4 方向 + 自身都就绪 → 投递 Task 2
    submitMeshTask(pos);
}

void ChunkManager::submitMeshTask(const glm::ivec2& pos) {
    ChunkKey key = chunkPosToKey(pos);
    auto it = m_blockReady.find(key);
    if (it == m_blockReady.end()) return;
    if (m_meshInFlight.find(key) != m_meshInFlight.end()) return;

    // 构建 MeshBuildInput
    MeshBuildInput input;
    input.pos = pos;
    // self：直接共享 block-ready entry 的 16 个 box（worker 把它们装入生成的 Section）
    input.self = it->second.boxes;

    static const glm::ivec2 offsets[4] = {
        { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 }
    };
    // 邻居：拷出 16 个 box 的 shared_ptr（引用计数 +1）。
    for (int d = 0; d < 4; ++d) {
        getChunkBoxes(pos + offsets[d], input.neighbors[d]);
    }

    m_meshInFlight.insert(key);
    m_workerPool.submitMeshBuild(input);
}

// ============================================================================
// Task 2 集成：ChunkBuildResult → m_loadedChunks
// ============================================================================

void ChunkManager::integrateMeshResults() {
    PROFILE_SCOPE("integrateMeshResults");
    {
        PROFILE_SCOPE("imr.drain");
        auto results = m_workerPool.drainMeshResults();
        if (!results.empty()) {
            Profiler::addCounter("imr.resultCount", (int64_t)results.size());
            for (auto& r : results) m_pendingMeshResults.push_back(std::move(r));
        }
    }
    if (m_pendingMeshResults.empty()) return;

    int budget = MAX_MESH_INTEGRATE_PER_FRAME;
    while (budget > 0 && !m_pendingMeshResults.empty()) {
        auto r = std::move(m_pendingMeshResults.front());
        m_pendingMeshResults.pop_front();

        ChunkKey key = chunkPosToKey(r->pos);
        m_meshInFlight.erase(key);

        if (m_loadedChunks.find(key) != m_loadedChunks.end()) continue;

        loadMeshResult(*r);

        --budget;
    }
    Profiler::addCounter("imr.queueDepth", (int64_t)m_pendingMeshResults.size());
}

void ChunkManager::loadMeshResult(ChunkBuildResult& result) {
    glm::ivec2 pos = result.pos;
    ChunkKey key = chunkPosToKey(pos);

    auto chunk = std::make_unique<Chunk>(pos, this);
    // adoptSections 把 worker 产出的 Section（已持有 self 的 BlockBox）move 进 chunk。
    // 方块数据的所有权从 block-ready entry 经 worker 一路 move 到这里，全程同一份 box。
    chunk->adoptSections(std::move(result.sections));

    // 转移光源缓存到 Section（供 Task 3 复用，避免重复扫描 9 区块）
    {
        auto brIt = m_blockReady.find(key);
        if (brIt != m_blockReady.end()) {
            for (int sy = 0; sy < CHUNK_SECTION_COUNT; ++sy) {
                if (brIt->second.lightSources[sy]) {
                    chunk->getSection(sy).setLightSources(
                        std::move(brIt->second.lightSources[sy]));
                }
            }
        }
    }

    // block-ready entry 的使命完成，清除（它持有的 box shared_ptr 释放，引用计数交给 Section）
    m_blockReady.erase(key);

    // 若该 chunk 在 block-ready 期间被网络改动过（待存盘），把脏标记交接给新 Chunk，
    // 由 loaded chunk 的常规存盘路径接管。
    if (m_blockReadyDirty.erase(key) > 0) {
        chunk->markSaveDirty();
    }

    Chunk* raw = chunk.get();
    m_loadedChunks[key] = std::move(chunk);

    // 记录晋升事件，供服务端增量推送（替代每帧全量扫描）。
    // loaded 数据比 block-ready 更"新"（含玩家/网络改动），所以晋升到 loaded 时
    // 也重新入队，pushChunks 会优先用 loaded 序列化覆盖之前推过的 block-ready 版本。
    notePromotedChunk(pos);

    // 连通邻居指针 + 8 邻域光照就绪追踪
    linkNeighbors(raw);

    // ── 检查该 chunk 及其 8 邻居是否满足 Task 3 光照 BFS 条件 ──
    checkAndSubmitLightBFS(raw);

    // 在活跃半径内 → 加入 active 列表
    if (isWithinActiveRadius(pos, m_currentCenterChunk)) {
        m_activeChunks.push_back(raw);
        m_drawListDirty = true;  // 新 chunk 进入 active → draw list 需重建
    }

    // 新 loaded chunk 出现 → 重新检查周围 BLOCK_READY chunk 是否可投递 Task 2
    // （它们之前可能缺这个方向）
    static const glm::ivec2 offsets[4] = {
        { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 }
    };
    for (int d = 0; d < 4; ++d) {
        glm::ivec2 nbPos = pos + offsets[d];
        ChunkKey nbKey = chunkPosToKey(nbPos);
        auto itNbrBR = m_blockReady.find(nbKey);
        if (itNbrBR != m_blockReady.end()) {
            // 标记该方向已就绪
            static const int oppDir[4] = { 1, 0, 3, 2 };
            itNbrBR->second.neighborBlockReady |= (uint8_t)(1u << oppDir[d]);
            checkAndSubmitMesh(nbPos);
        }
    }
}

void ChunkManager::linkNeighbors(Chunk* newChunk) {
    glm::ivec2 p = newChunk->getPosition();

    auto findLoaded = [this](const glm::ivec2& q) -> Chunk* {
        return getChunk(q);
    };

    Chunk* xp = findLoaded(glm::ivec2(p.x + 1, p.y));
    Chunk* xn = findLoaded(glm::ivec2(p.x - 1, p.y));
    Chunk* zp = findLoaded(glm::ivec2(p.x, p.y + 1));
    Chunk* zn = findLoaded(glm::ivec2(p.x, p.y - 1));

    newChunk->m_neighbors[0] = xp;
    newChunk->m_neighbors[1] = xn;
    newChunk->m_neighbors[2] = zp;
    newChunk->m_neighbors[3] = zn;

    if (xp) xp->m_neighbors[1] = newChunk;
    if (xn) xn->m_neighbors[0] = newChunk;
    if (zp) zp->m_neighbors[3] = newChunk;
    if (zn) zn->m_neighbors[2] = newChunk;

    // ── 8 邻域光照就绪追踪 ──
    // 新 chunk 加载后，双向更新其与 8 个 Moore 邻居的光照就绪位。
    for (int i = 0; i < 8; ++i) {
        glm::ivec2 nbPos(p.x + MOORE_OFFSETS[i].x, p.y + MOORE_OFFSETS[i].y);
        Chunk* nb = findLoaded(nbPos);
        if (nb) {
            newChunk->setLightNeighborReady(i);
            nb->setLightNeighborReady(Chunk::MOORE_REV[i]);  // 反方向
        }
    }
}

// ============================================================================
// 渲染指令构建 & GPU 上传
// ============================================================================

void ChunkManager::releaseSectionSlot(SectionKey key) {
    auto it = m_sectionSlots.find(key);
    if (it == m_sectionSlots.end()) return;
    m_arena.free(it->second);
    m_sectionSlots.erase(it);
}

void ChunkManager::uploadSection(int chunkX, int chunkZ, int sectionY,
    Section& section, int& uploadBudget) {
    if (uploadBudget <= 0) return;

#ifdef IMC_BAKED_SECTION_MESH
    // ── 烘焙路径 ──────────────────────────────────────────────────────
    // 与 GPU arena / 实例数据完全无关：
    //   1) CPU 顶点流过期的（玩家改过方块）先用当前方块数据整 section 重建；
    //   2) 把整条顶点/索引流上传到该 section 自己的 VBO/EBO。
    if (section.isBakedDirty()) {
        rebuildBakedForSection(chunkX, chunkZ, sectionY, section);
    }
    uploadBakedMesh(section);
    section.clearDirty();
    --uploadBudget;
#if IMC_SHADOW_VSM
    addShadowGeometryChange(chunkX, sectionY, chunkZ);
#endif
    return;
#else
    SectionKey key = makeSectionKey(chunkX, chunkZ, sectionY);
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
        m_arena.patch(s, data.data(),
            dirtyIdx.data(), (uint32_t)dirtyIdx.size(),
            (uint32_t)data.size());
        m_sectionSlots[key] = s;
        section.setGpuSlot(s);
    }
    else {
        ChunkArena::Slot newSlot = m_arena.reupload(oldSlot,
            data.empty() ? nullptr : data.data(),
            (uint32_t)data.size());

        if (data.empty()) {
            if (oldSlot.valid()) m_sectionSlots.erase(key);
            section.setGpuSlot(ChunkArena::Slot{});
        }
        else if (newSlot.valid()) {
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
void ChunkManager::rebuildBakedForSection(int chunkX, int chunkZ, int sectionY,
                                          Section& section) {
    // 上下 section：同一 chunk 内的相邻 section（可空 → 世界边界）。
    const BlockBox* above = nullptr;
    const BlockBox* below = nullptr;
    if (Chunk* chunk = getChunk(chunkX, chunkZ)) {
        if (sectionY + 1 < Chunk::SECTION_COUNT) above = chunk->getSectionBox(sectionY + 1).get();
        if (sectionY > 0)                         below = chunk->getSectionBox(sectionY - 1).get();
    }

    // 4 个横向邻居：优先 loaded，其次 block-ready（渲染半径外的预载数据），
    // 都没有就按世界边界（空气）处理。ChunkBoxes 持有 shared_ptr，保证重建期间
    // 邻居 box 不被释放。
    ChunkBoxes bxPosX, bxNegX, bxPosZ, bxNegZ;
    const bool okPosX = getChunkBoxes({ chunkX + 1, chunkZ }, bxPosX);
    const bool okNegX = getChunkBoxes({ chunkX - 1, chunkZ }, bxNegX);
    const bool okPosZ = getChunkBoxes({ chunkX, chunkZ + 1 }, bxPosZ);
    const bool okNegZ = getChunkBoxes({ chunkX, chunkZ - 1 }, bxNegZ);

    const BlockBox* nb[4] = {
        okPosX ? bxPosX[sectionY].get() : nullptr,
        okNegX ? bxNegX[sectionY].get() : nullptr,
        okPosZ ? bxPosZ[sectionY].get() : nullptr,
        okNegZ ? bxNegZ[sectionY].get() : nullptr,
    };

    section.rebuildBakedMeshFromBlocks(above, below, nb);
}

void ChunkManager::uploadBakedMesh(Section& section) {
    const auto& verts = section.getBakedVertices();
    const auto& indices = section.getBakedIndices();
    BakedGpuMesh& gpu = section.bakedGpu();

    if (verts.empty() || indices.empty()) {
        gpu.release();
        return;
    }

    // EBO 绑定属于 VAO 状态，core profile 下必须先绑一个 VAO。
    glBindVertexArray(m_bakedUploadVAO);

    if (gpu.vbo == 0) glGenBuffers(1, &gpu.vbo);
    if (gpu.ebo == 0) glGenBuffers(1, &gpu.ebo);

    glBindBuffer(GL_ARRAY_BUFFER, gpu.vbo);
    glBufferData(GL_ARRAY_BUFFER,
                 (GLsizeiptr)(verts.size() * sizeof(BakedVertex)),
                 verts.data(), GL_DYNAMIC_DRAW);

    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gpu.ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                 (GLsizeiptr)(indices.size() * sizeof(uint32_t)),
                 indices.data(), GL_DYNAMIC_DRAW);

    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindVertexArray(0);

    gpu.indexCount = (uint32_t)indices.size();

#if IMC_SHADOW_VSM
    // 新的 caster 网格刚到位：它覆盖的 VSM 页可能已用「缺这个 caster」的集合渲染过，
    // 且页缓存会把它当作 valid 一直复用。必须标脏，否则阴影会永久缺失。
    addShadowGeometryChange(section.getChunkX(), section.getSectionY(), section.getChunkZ());
#endif
}
#endif // IMC_BAKED_SECTION_MESH

void ChunkManager::rebuildDrawCommands() {
    PROFILE_SCOPE("rebuildDrawCommands");

    int uploadBudget = m_maxUploadsPerFrame;
    int uploadedCount = 0;

    {
        PROFILE_SCOPE("rdc.uploadPass");
        // 只遍历 active chunk（渲染半径内、会被实际绘制的）
        // 用 chunk 的脏掩码（getDirtySectionMask）跳过整块干净 chunk，
        // 稳态零脏时本 pass 每个 chunk 只做一次位运算判 0，整体接近 0 开销。
        // 非 active 的脏 section 不会被绘制，dirty 标记+掩码位都保留，待 chunk 进入
        for (Chunk* chunk : m_activeChunks) {
            uint32_t dirtyMask = chunk->getDirtySectionMask();
            if (dirtyMask == 0) continue;          // 整块干净 → 一次位运算跳过
            if (!chunk->isMeshReady()) continue;
            glm::ivec2 cp = chunk->getPosition();
#ifdef IMC_BAKED_SECTION_MESH
            bool nonEmptyMaskStale = false;
#endif
            while (dirtyMask) {
                int sy = lowestBitIndex(dirtyMask);
                dirtyMask &= dirtyMask - 1u;
                Section& s = chunk->getSection(sy);
                if (!s.isDirty()) {                 // 掩码是保守超集，实际已干净 → 清位
                    chunk->clearSectionDirtyBit(sy);
                    continue;
                }
                int before = uploadBudget;
                uploadSection(cp.x, cp.y, sy, s, uploadBudget);
                if (before != uploadBudget) {
                    ++uploadedCount;
                    chunk->clearSectionDirtyBit(sy);  // 上传成功 → 清掩码位
#ifdef IMC_BAKED_SECTION_MESH
                    // 烘焙模式 isEmpty() 看的是重建后的顶点流，掩码要在这之后刷新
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

    // 有 section 上传 → 可见 slot 的 count/offset 可能变了，draw list 需重建。
    if (uploadedCount > 0) m_drawListDirty = true;

    //
    // CPU 剔除路径（原始实现）
    // 烘焙路径也走这里：GPU 剔除只改写 indirect 命令的 instanceCount，
    // 而烘焙绘制需要 CPU 端可遍历的 section 列表。
#ifdef IMC_BAKED_SECTION_MESH
    if (true) {
#else
    if (!kUseGpuFrustumCulling) {
#endif
        // draw command 缓存：相机未移动（visGeneration 不变）且可见集合未变（!dirty）时，
        // m_drawCommands / m_sectionBases / GPU buffer 与上一帧完全相同，直接复用。
        if (!m_drawListDirty && m_visGeneration == m_lastBuiltVisGeneration) {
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
            int cameraSectionY = (int)(cam->Position.y / Section::HEIGHT);
            int maxDownSections = cfg.verticalCullRatio > 0.0f
                ? (int)(m_renderRadius * cfg.verticalCullRatio)
                : 0;

            std::array<glm::vec4, 6> frustumPlanes;
            const std::array<glm::vec4, 6>* pPlanes = nullptr;
            if (cam->FrustumCullingEnabled) {
                frustumPlanes = cam->GetFrustumPlanes();
                pPlanes = &frustumPlanes;
            }

            int chunkTotal = 0, chunkCoarseCull = 0;
            int64_t coarseVisUs = 0, getMaskUs = 0, emitCmdUs = 0;

            for (Chunk* chunk : m_activeChunks) {
                if (!chunk->isMeshReady()) continue;
                ++chunkTotal;

                // 细分计时仅在 detailed 时调 steady_clock::now()（否则每 chunk 4 次时钟读是纯开销）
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
                    // 烘焙路径的绘制单位：一个可见 section 一条 glDrawElements。
                    // 不看 arena slot —— 烘焙模式根本不做 arena 分配。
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

        m_lastBuiltVisGeneration = m_visGeneration;
        m_drawListDirty = false;
        return;
    }

    //
    // GPU 剔除路径
    // chunk 级粗剔（isChunkPotentiallyVisible）在 CPU 侧做，per-section 细剔
    // 留给 compute shader。全量模板在相机移动或 section 变动时均重建。
    // 静止帧（相机未动 + 无 mesh 变动）全跳过。
    bool cameraMoved = (m_visGeneration != m_lastBuiltVisGeneration);
    bool needRebuild = m_drawListDirty || cameraMoved;

    if (needRebuild) {
        PROFILE_SCOPE("rdc.rebuildFull");
        rebuildFullDrawList();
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
        dispatchGpuCull();
    }

    Profiler::addCounter("rdc.drawCmdCount", (int64_t)m_drawCommands.size());
    Profiler::addCounter("rdc.visibleInstances", (int64_t)m_visibleInstanceCount);

    m_lastBuiltVisGeneration = m_visGeneration;
    m_drawListDirty = false;
}

void ChunkManager::rebuildFullDrawList() {
    PROFILE_SCOPE("rebuildFullDrawList");

    m_drawCommands.clear();
    m_sectionBases.clear();
    m_visibleInstanceCount = 0;

    // 遍历所有活跃 chunk：chunk 级做视锥 + 距离粗剔（isChunkPotentiallyVisible，
    // 结果按 visGeneration 缓存，极便宜），per-section 细剔留给 compute shader。
    const Camera* cam = m_camera.get();

    for (Chunk* chunk : m_activeChunks) {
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
            // 把原始 instanceCount 的 uint32 位模式存进 float（floatBitsToUint 在 shader 端还原）
            float countBits;
            uint32_t countVal = slot.count;
            std::memcpy(&countBits, &countVal, sizeof(float));
            m_sectionBases.emplace_back(
                float(cp.x * Chunk::WIDTH),
                float(sy * Section::HEIGHT),
                float(cp.y * Chunk::DEPTH),
                countBits);   // .w = instanceCount 的 uint 位模式（compute shader 用 floatBitsToUint 还原）

            m_visibleInstanceCount += slot.count;
        }
    }
}

void ChunkManager::dispatchGpuCull() {
    const Camera* cam = m_camera.get();
    if (!cam) return;

    const auto& cfg = RuntimeConfig::get();
    const int numCommands = (int)m_drawCommands.size();

    // 准备 UBO
    if (m_cullParamsUBO == 0) {
        glGenBuffers(1, &m_cullParamsUBO);
        glBindBuffer(GL_UNIFORM_BUFFER, m_cullParamsUBO);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(GpuCullParams), nullptr, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
    }

    // 构建剔除参数
    GpuCullParams cullParams{};
    if (cam->FrustumCullingEnabled) {
        auto planes = cam->GetFrustumPlanes();
        for (int i = 0; i < 6; ++i)
            cullParams.frustumPlanes[i] = planes[i];
    } else {
        // 禁用视锥剔除：填充始终包含全空间的平面（normal=0 表示平面退化为无关）
        for (int i = 0; i < 6; ++i)
            cullParams.frustumPlanes[i] = glm::vec4(0.0f);
    }
    cullParams.cameraPosDist = glm::vec4(cam->Position, 300.0f); // w = maxRenderDistance

    int cameraSectionY = (int)(cam->Position.y / Section::HEIGHT);
    int maxDownSections = cfg.verticalCullRatio > 0.0f
        ? (int)(m_renderRadius * cfg.verticalCullRatio)
        : 0;
    cullParams.cullSettings = glm::ivec4(maxDownSections, cameraSectionY, numCommands, 0);

    // 上传 UBO
    glBindBuffer(GL_UNIFORM_BUFFER, m_cullParamsUBO);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(GpuCullParams), &cullParams);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);

    // Dispatch compute shader
    m_frustumCullShader.use();
    // binding=0: sectionBases SSBO（与顶点着色器共用，只读）
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, m_sectionBaseSSBO);
    // binding=1: indirect buffer（compute 写 instanceCount）
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, m_indirectBuffer);
    // binding=2: cull params UBO
    glBindBufferBase(GL_UNIFORM_BUFFER, 2, m_cullParamsUBO);

    GLuint numGroups = (GLuint)((numCommands + 63) / 64);
    glDispatchCompute(numGroups, 1, 1);

    // 生产者自保：全量解绑所有 binding，不假设下游会用什么
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, 0);
    glBindBufferBase(GL_UNIFORM_BUFFER, 2, 0);
    glUseProgram(0);
}

void ChunkManager::syncIndirectBuffer() {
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

void ChunkManager::syncSectionBaseSSBO() {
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

// ============================================================================
// 方块操作
// ============================================================================

bool ChunkManager::setBlock(const glm::ivec3& worldPos, BlockState state) {
    // 网络会话中：用户发起的方块修改不直接本地生效，而是交给 sink
    // （客户端发请求 / 服务端权威应用+广播）。非会话（单机）时 sink 为空，直接本地应用。
    // 注意：sink 内部最终通过 applyBlockChange→applyLocalSetBlock 落地，不会回到本函数，
    // 因此无递归。
    if (m_blockChangeSink) {
        m_blockChangeSink(worldPos, state);
        return true;
    }
    return applyLocalSetBlock(worldPos, state);
}

bool ChunkManager::applyLocalSetBlock(const glm::ivec3& worldPos, BlockState state) {
    glm::ivec2 chunkPos(
        (int)std::floor(worldPos.x / (float)Chunk::WIDTH),
        (int)std::floor(worldPos.z / (float)Chunk::DEPTH)
    );
    Chunk* chunk = getChunk(chunkPos);
    if (!chunk) return false;

    glm::ivec3 localPos(
        ((worldPos.x % Chunk::WIDTH) + Chunk::WIDTH) % Chunk::WIDTH,
        worldPos.y,
        ((worldPos.z % Chunk::DEPTH) + Chunk::DEPTH) % Chunk::DEPTH
    );
    if (localPos.y < 0 || localPos.y >= Chunk::HEIGHT) return false;

    // 读取旧方块状态（用于光源变动检测）
    BlockState oldState = chunk->getBlock(localPos.x, localPos.y, localPos.z);

    chunk->setBlockAndUpdate(localPos.x, localPos.y, localPos.z, state);

    // ── 方块变动：更新 Section 光源列表 + 触发增量光照重传播 ──
    if (oldState.type() != state.type()) {
        int sy = worldPos.y / Section::HEIGHT;
        Section& sec = chunk->getSection(sy);
        int lx = localPos.x;
        int lz = localPos.z;
        uint16_t packed = packChunkLightPos(lx, worldPos.y, lz);

        // 旧方块是发光方块 → 从 Section 光源列表移除（O(1) swap-and-pop）
        if (isEmissive(oldState.type())) {
            sec.removeLightSource(packed);
        }

        // 新方块是发光方块 → 加入 Section 光源列表
        if (isEmissive(state.type())) {
            sec.addLightSource(packed);
        }

        // 仅当变动影响光照时触发增量传播
        bool oldEmissive = isEmissive(oldState.type());
        bool newEmissive = isEmissive(state.type());
        bool oldOpaque = LightPropagation::blocksLight(oldState.type());
        bool newOpaque = LightPropagation::blocksLight(state.type());
        if (oldEmissive != newEmissive || oldOpaque != newOpaque) {
            notifyLightChange(worldPos, oldState.type(), state.type());
        }

        // 通知其他子系统（存档标记等）
        if (m_onBlockChanged) {
            m_onBlockChanged(worldPos, oldState, state);
        }
    }

    return true;
}

BlockState ChunkManager::getBlockAt(const glm::ivec3& worldPos) {
    glm::ivec2 chunkPos(
        (int)std::floor(worldPos.x / (float)Chunk::WIDTH),
        (int)std::floor(worldPos.z / (float)Chunk::DEPTH)
    );
    if (worldPos.y < 0 || worldPos.y >= Chunk::HEIGHT) return BlockState{};

    int lx = ((worldPos.x % Chunk::WIDTH) + Chunk::WIDTH) % Chunk::WIDTH;
    int lz = ((worldPos.z % Chunk::DEPTH) + Chunk::DEPTH) % Chunk::DEPTH;
    int sy = worldPos.y / Section::HEIGHT;   // 所属 section
    int ly = worldPos.y % Section::HEIGHT;   // section 内局部 y

    // 查询 loaded 或 block-ready 中的方块数据（碰撞检测需要 block-ready 的方块）。
    // 主线程内串行访问，与玩家修改不并发；与 worker 的读锁是读读共享，无需加锁。
    ChunkKey key = chunkPosToKey(chunkPos);
    auto itBR = m_blockReady.find(key);
    if (itBR != m_blockReady.end()) {
        const auto& box = itBR->second.boxes[sy];
        if (!box) return BlockState{};
        return box->blocks[(ly * Chunk::DEPTH + lz) * Chunk::WIDTH + lx];
    }
    auto itLoaded = m_loadedChunks.find(key);
    if (itLoaded != m_loadedChunks.end()) {
        return itLoaded->second->getBlock(lx, worldPos.y, lz);
    }
    return BlockState{};
}

bool ChunkManager::applyBlockChange(const glm::ivec3& worldPos, BlockState state) {
    glm::ivec2 chunkPos(
        (int)std::floor(worldPos.x / (float)Chunk::WIDTH),
        (int)std::floor(worldPos.z / (float)Chunk::DEPTH)
    );
    if (worldPos.y < 0 || worldPos.y >= Chunk::HEIGHT) return false;

    ChunkKey key = chunkPosToKey(chunkPos);

    // 1. LOADED：走完整本地应用路径（改面 + 标脏 + GPU 增量 patch）。
    //    注意用 applyLocalSetBlock 而非 setBlock，避免再次进入 sink 造成回环。
    if (m_loadedChunks.find(key) != m_loadedChunks.end()) {
        return applyLocalSetBlock(worldPos, state);
    }

    // 2. BLOCK_READY：没有 mesh，直接改对应 section 的 box
    auto itBR = m_blockReady.find(key);
    if (itBR != m_blockReady.end()) {
        int lx = ((worldPos.x % Chunk::WIDTH) + Chunk::WIDTH) % Chunk::WIDTH;
        int lz = ((worldPos.z % Chunk::DEPTH) + Chunk::DEPTH) % Chunk::DEPTH;
        int sy = worldPos.y / Section::HEIGHT;
        int ly = worldPos.y % Section::HEIGHT;
        auto& box = itBR->second.boxes[sy];
        if (!box) return false;
        {
            std::unique_lock<std::shared_mutex> lk(box->mutex);
            box->blocks[(ly * Chunk::DEPTH + lz) * Chunk::WIDTH + lx] = state;
        }
        // 仅服务端需要持久化；客户端 m_saveManager 为空，记了也不会落盘。
        if (m_saveManager) m_blockReadyDirty.insert(key);
        return true;
    }

    // 3. 不存在：丢弃（正常情况下服务端不会发给未加载该 chunk 的客户端）
    return false;
}

// ============================================================================
// 存档
// ============================================================================

void ChunkManager::setSaveManager(ChunkSaveManager* sm) {
    m_saveManager = sm;
    m_workerPool.setSaveManager(sm);
}


void ChunkManager::saveChunkToDisk(Chunk* chunk) {
    if (!m_saveManager || !chunk) return;

    constexpr int VOL = ChunkConstants::CHUNK_VOLUME;
    constexpr int W = Chunk::WIDTH;
    constexpr int D = Chunk::DEPTH;

    auto buf = std::make_unique<BlockState[]>(VOL);
    BlockState* dst = buf.get();
    for (int sy = 0; sy < Chunk::SECTION_COUNT; ++sy) {
        const Section& sec = chunk->getSection(sy);
        const BlockState* src = sec.stateData();
        int baseY = sy * Section::HEIGHT;
        for (int y = 0; y < Section::HEIGHT; ++y) {
            for (int z = 0; z < D; ++z) {
                for (int x = 0; x < W; ++x) {
                    dst[(baseY + y) * D * W + z * W + x] =
                        src[(y * Section::DEPTH + z) * Section::WIDTH + x];
                }
            }
        }
    }

    m_saveManager->saveChunk(chunk->getPosition(), dst);
    chunk->clearSaveDirty();
}

void ChunkManager::doAutoSave() {
    if (!m_saveManager) return;
    PROFILE_SCOPE("doAutoSave");
    int saved = 0;
    for (auto& kv : m_loadedChunks) {
        Chunk* c = kv.second.get();
        if (c && c->isSaveDirty()) {
            saveChunkToDisk(c);
            ++saved;
        }
    }
    saveDirtyBlockReadyChunks();
}

void ChunkManager::saveBlockReadyChunkToDisk(ChunkKey key, const ChunkBoxes& boxes) {
    if (!m_saveManager) return;
    constexpr int VOL = ChunkConstants::CHUNK_VOLUME;
    constexpr int W = Chunk::WIDTH;
    constexpr int D = Chunk::DEPTH;
    auto buf = std::make_unique<BlockState[]>(VOL);
    BlockState* dst = buf.get();

    for (int sy = 0; sy < Chunk::SECTION_COUNT; ++sy) {
        int baseY = sy * Section::HEIGHT;
        const auto& box = boxes[sy];
        if (!box) {
            // 该 section 无数据：填空气
            for (int y = 0; y < Section::HEIGHT; ++y)
                for (int z = 0; z < D; ++z)
                    for (int x = 0; x < W; ++x)
                        dst[((baseY + y) * D + z) * W + x] = BlockState{};
            continue;
        }
        std::shared_lock<std::shared_mutex> lk(box->mutex);
        const BlockState* src = box->blocks.data();
        for (int y = 0; y < Section::HEIGHT; ++y)
            for (int z = 0; z < D; ++z)
                for (int x = 0; x < W; ++x)
                    dst[((baseY + y) * D + z) * W + x] =
                        src[(y * D + z) * W + x];
    }

    int32_t cx = static_cast<int32_t>(key >> 32);
    int32_t cz = static_cast<int32_t>(key & 0xFFFFFFFFLL);
    m_saveManager->saveChunk(glm::ivec2(cx, cz), dst);
}

void ChunkManager::saveDirtyBlockReadyChunks() {
    if (!m_saveManager || m_blockReadyDirty.empty()) return;

    std::vector<ChunkKey> done;
    for (ChunkKey key : m_blockReadyDirty) {
        auto it = m_blockReady.find(key);
        if (it == m_blockReady.end()) {
            // 已不在 block-ready（可能已 loaded，脏标记已交接，或已卸载）→ 移除
            done.push_back(key);
            continue;
        }
        saveBlockReadyChunkToDisk(key, it->second.boxes);
        done.push_back(key);
    }

    for (ChunkKey key : done) m_blockReadyDirty.erase(key);
}

// ============================================================================
// Task 3 光照 BFS 管理
// ============================================================================

void ChunkManager::checkAndSubmitLightBFS(Chunk* newChunk) {
    if (!newChunk) return;

    // 收集需要检查的 chunk：新加载的 chunk + 其 8 个 Moore 邻居
    glm::ivec2 np = newChunk->getPosition();
    std::vector<glm::ivec2> toCheck;
    toCheck.push_back(np);

    for (int i = 0; i < 8; ++i) {
        glm::ivec2 nbPos(np.x + MOORE_OFFSETS[i].x, np.y + MOORE_OFFSETS[i].y);
        Chunk* nb = getChunk(nbPos);
        if (nb) toCheck.push_back(nbPos);
    }

    for (const auto& cp : toCheck) {
        Chunk* c = getChunk(cp);
        if (!c) continue;
        if (c->isLightBfsDone()) continue;

        ChunkKey key = chunkPosToKey(cp);
        if (m_lightInFlight.count(key)) continue;

        if (c->isLightBfsReady()) {
            submitLightBFS(cp);
        }
    }
}

void ChunkManager::submitLightBFS(const glm::ivec2& pos) {
    ChunkKey key = chunkPosToKey(pos);
    if (m_lightInFlight.count(key)) return;

    Chunk* center = getChunk(pos);
    if (!center) return;
    if (center->isLightBfsDone()) return;

    // 构建 LightBuildInput：收集 9 个 chunk 的 BlockBox + 光源缓存
    LightBuildInput input;
    input.pos = pos;

    // self boxes + 光源
    for (int sy = 0; sy < CHUNK_SECTION_COUNT; ++sy) {
        input.self[sy] = center->getSectionBox(sy);
        input.selfSources[sy] = center->getSection(sy).getLightSources();
    }

    // 8 Moore 邻居 boxes + 光源
    for (int mi = 0; mi < 8; ++mi) {
        glm::ivec2 nbPos(pos.x + MOORE_OFFSETS[mi].x, pos.y + MOORE_OFFSETS[mi].y);
        Chunk* nb = getChunk(nbPos);
        if (nb) {
            for (int sy = 0; sy < CHUNK_SECTION_COUNT; ++sy) {
                input.neighbors[mi][sy] = nb->getSectionBox(sy);
                input.neighborSources[mi][sy] = nb->getSection(sy).getLightSources();
            }
        }
        // 缺失的 chunk 留在 neighbors[mi] 全 nullptr → BFS 视为不透明墙
    }

    m_lightInFlight.insert(key);
    m_workerPool.submitLightBuild(std::move(input));
}

void ChunkManager::drainLightResults() {
    // ── 从 worker 取回已完成结果，追加到 pending 队列 ──
    {
        auto results = m_workerPool.drainLightResults();
        if (!results.empty()) {
            for (auto& r : results) {
                if (r) m_pendingLightResults.push_back(std::move(r));
            }
        }
    }

    if (m_pendingLightResults.empty()) return;

    // ── 按预算逐条消费（分摊多 worker 同时完成 Task 3 的尖峰）──
    int budget = MAX_LIGHT_INTEGRATE_PER_FRAME;
    while (budget > 0 && !m_pendingLightResults.empty()) {
        auto r = std::move(m_pendingLightResults.front());
        m_pendingLightResults.pop_front();

        ChunkKey key = chunkPosToKey(r->pos);
        m_lightInFlight.erase(key);

        auto it = m_loadedChunks.find(key);
        if (it == m_loadedChunks.end()) { --budget; continue; }  // chunk 已卸载

        Chunk* chunk = it->second.get();

        // 写入光照缓存
        for (int sy = 0; sy < CHUNK_SECTION_COUNT; ++sy) {
            if (r->sectionLightData[sy]) {
                SectionKey secKey = makeSectionKey(r->pos.x, r->pos.y, sy);
                // try_emplace 避免 operator[] 的额外默认构造+查找
                SectionLightCache* cache =
                    &m_lightCaches.try_emplace(secKey).first->second;
                cache->writeRawData(r->sectionLightData[sy]->data());
                cache->setHasLight(true);
                m_dirtyLightSections.insert(secKey);
            }
            // 设置 per-section 光源列表（供增量更新 sourceQuery 使用）
            if (r->sectionLightSources[sy] && !r->sectionLightSources[sy]->empty()) {
                chunk->getSection(sy).setLightSources(std::move(r->sectionLightSources[sy]));
            }
        }

        chunk->markLightBfsDone();
        --budget;
    }

    // Task 3 结果可能创建了新的光照缓存条目，section 查找表需要重建。
    if (budget < MAX_LIGHT_INTEGRATE_PER_FRAME) m_lightSectionMapDirty = true;
}

void ChunkManager::unloadDistantChunks() {
    if (!m_saveManager) return;
    PROFILE_SCOPE("unloadDistantChunks");

    // 阶段 B：卸载判定改为"对任一玩家都不数据相关"（isDataRelevant），
    // 而非仅本机相机。这样远程玩家正站着的 chunk（Host 看不到）不会被误卸。
    bool removedAny = false;

    // --- 1. loaded chunk ---
    std::vector<glm::ivec2> toRemove;
    for (auto& kv : m_loadedChunks) {
        Chunk* chunk = kv.second.get();
        if (!chunk) continue;
        glm::ivec2 cp = chunk->getPosition();
        if (!isDataRelevant(cp, m_retainMargin)) {
            if (chunk->isSaveDirty()) {
                saveChunkToDisk(chunk);
            }
            toRemove.push_back(cp);
        }
    }
    for (auto& cp : toRemove) {
        ChunkKey key = chunkPosToKey(cp);
        auto it = m_loadedChunks.find(key);
        if (it == m_loadedChunks.end()) continue;

        // 清理该 chunk 在 8 个邻居中的光照就绪位
        Chunk* dying = it->second.get();
        for (int i = 0; i < 8; ++i) {
            glm::ivec2 nbPos(cp.x + MOORE_OFFSETS[i].x, cp.y + MOORE_OFFSETS[i].y);
            Chunk* nb = getChunk(nbPos);
            if (nb) nb->clearLightNeighborReady(Chunk::MOORE_REV[i]);
        }

        // 移除光源注册 + 清理光照缓存
        unregisterChunkLightSources(cp);
        it->second->unload();
        m_loadedChunks.erase(it);
        m_lightInFlight.erase(key);  // 若正在 Task 3 途中则取消（结果回来时会被 discard）
        removedAny = true;
        if (m_onChunkUnloaded) m_onChunkUnloaded(cp.x, cp.y);
    }

    // --- 2. block-ready chunk（阶段 B 新增：代客保管的远程玩家 chunk 也要卸载）---
    // 跳过正在 mesh 投递中的（worker 还共享着 box，且 Task 2 结果回来要找归宿）。
    std::vector<ChunkKey> brRemove;
    for (auto& kv : m_blockReady) {
        ChunkKey key = kv.first;
        int32_t cx = static_cast<int32_t>(key >> 32);
        int32_t cz = static_cast<int32_t>(key & 0xFFFFFFFFLL);
        glm::ivec2 cp(cx, cz);
        if (m_meshInFlight.count(key)) continue;       // 过渡态，正在 mesh
        if (isDataRelevant(cp, m_retainMargin)) continue;
        // 卸载前若被改动过（在待存盘集合）则落盘
        if (m_blockReadyDirty.count(key)) {
            saveBlockReadyChunkToDisk(key, kv.second.boxes);
            m_blockReadyDirty.erase(key);
        }
        brRemove.push_back(key);
    }
    for (ChunkKey key : brRemove) {
        int32_t cx = static_cast<int32_t>(key >> 32);
        int32_t cz = static_cast<int32_t>(key & 0xFFFFFFFFLL);
        // 移除光源注册 + 清理光照缓存
        unregisterChunkLightSources(glm::ivec2(cx, cz));
        m_blockReady.erase(key);
        removedAny = true;
        if (m_onChunkUnloaded) {
            m_onChunkUnloaded(cx, cz);
        }
    }

    if (removedAny) {
        m_needChunkScan = true;
        m_drawListDirty = true;  // 有 chunk 卸载 → draw list 需重建（保险）
#if IMC_SHADOW_VSM
        m_shadowFullInvalidate = true;   // chunk 卸载：整层失效（罕见路径）
#endif
    }
}

void ChunkManager::saveAllDirtyChunks() {
    if (!m_saveManager) return;
    doAutoSave();
}

// ── 光源传播 ──────────────────────────────────────────────────────

// ── 光照缓存辅助 ──────────────────────────────────────────────────

const SectionLightCache* ChunkManager::getLightCache(uint64_t sectionKey) const {
    auto it = m_lightCaches.find(sectionKey);
    return (it != m_lightCaches.end()) ? &it->second : nullptr;
}

void ChunkManager::bindLightSSBOs() const {
    if (m_lightSSBO) {
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, m_lightSSBO);
    }
    if (m_sectionMapSSBO) {
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, m_sectionMapSSBO);
    }
}

void ChunkManager::uploadLightSSBOs(const glm::ivec3& camSecMin, const glm::ivec3& camSecMax) {
    bool camChanged = (camSecMin != m_lightSecMin || camSecMax != m_lightSecMax);
    if (camChanged) {
        m_lightSectionMapDirty = true;
        m_lightSecMin = camSecMin;
        m_lightSecMax = camSecMax;
    }

    // 无脏 section 且查找表未变 → O(1) 快速返回（原先要 O(N) 全量扫描）
    if (!m_lightSectionMapDirty && m_dirtyLightSections.empty()) return;

    glm::ivec3 range = camSecMax - camSecMin + 1;
    int totalSlots = range.x * range.y * range.z;

    // ── 辅助：确保 SSBO 容量足够（按需增长，保留旧数据）──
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
                glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER,
                    0, 0, m_lightSSBOSize);
                glBindBuffer(GL_COPY_READ_BUFFER, 0);
                glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
                glDeleteBuffers(1, &m_lightSSBO);
            }
            m_lightSSBO = newSSBO;
            m_lightSSBOSize = newSize;
        }
    };

    // ── 辅助：为新 section 分配槽位（优先回收空闲槽位，free list 空时才增长）──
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

    // ── 辅助：上传单个脏 section（无光则跳过；假设 SSBO 已绑定）──
    auto uploadDirtySectionBound = [&](uint64_t secKey, SectionLightCache& cache) {
        if (!cache.hasAnyLight()) return;
        int slot = assignSlot(secKey);
        GLintptr offset = (GLintptr)slot * SectionLightCache::BYTES;
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, offset,
                         (GLsizeiptr)SectionLightCache::BYTES, cache.rawData());
    };

    if (m_lightSectionMapDirty) {
        // ── 重建查找表（槽位按需追加，无全量重建）──
        std::vector<int32_t> sectionMap(totalSlots, -1);

        for (auto& [key, cache] : m_lightCaches) {
            if (!cache.hasAnyLight()) continue;

            int chunkX = int(int32_t((key >> 32) & 0xFFFFFFu));
            int chunkZ = int(int32_t((key >> 8)  & 0xFFFFFFu));
            int sectionY = int(key & 0xFFu);
            if (chunkX & 0x800000) chunkX |= ~0xFFFFFF;
            if (chunkZ & 0x800000) chunkZ |= ~0xFFFFFF;

            glm::ivec3 rel = glm::ivec3(chunkX, sectionY, chunkZ) - camSecMin;
            if (rel.x < 0 || rel.x >= range.x ||
                rel.y < 0 || rel.y >= range.y ||
                rel.z < 0 || rel.z >= range.z)
                continue;

            int slot = assignSlot(key);
            int mapIdx = rel.x + rel.y * range.x + rel.z * range.x * range.y;
            sectionMap[mapIdx] = slot * (int)SectionLightCache::CELLS;
        }

        // 上传查找表 SSBO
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

        // 上传脏 section（仅遍历脏集合，不扫全量 m_lightCaches）
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_lightSSBO);
        for (uint64_t secKey : m_dirtyLightSections) {
            auto it = m_lightCaches.find(secKey);
            if (it != m_lightCaches.end()) uploadDirtySectionBound(secKey, it->second);
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        m_dirtyLightSections.clear();

        m_lightSectionMapDirty = false;
    } else {
        // ── 查找表未变，仅增量上传脏 section ──
        if (!m_dirtyLightSections.empty()) {
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_lightSSBO);
            for (uint64_t secKey : m_dirtyLightSections) {
                auto it = m_lightCaches.find(secKey);
                if (it != m_lightCaches.end()) uploadDirtySectionBound(secKey, it->second);
            }
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            m_dirtyLightSections.clear();
        }
    }
    // 光照槽位变化后必须重建 draw list（sectionLightOffsets 依赖最新槽位映射）
    markDrawListDirty();
}

void ChunkManager::notifyLightChange(const glm::ivec3& worldPos,
                                     BlockType oldType, BlockType newType) {
    m_pendingLightChanges.push_back({ worldPos, oldType, newType });
}

void ChunkManager::updateLighting() {
    // ── 增量光照传播（主线程，仅处理方块变动引发的局部重传播）────
    // 统一策略：对于遮挡/去遮挡，清空受影响区域 + 找出所有邻近光源 + 重传播。
    // 不再使用估算方法（propagateDeocclusion 的虚拟光源 / propagateOcclusion 的阴影半径估算），
    // 因为从单一亮度值无法反推光源参数，估算在数学上就不可能是准确的。
    // 重传播 BFS 体积 ≤ (2×kMaxLightRadius+1)³ ≈ 36K 格，主线程耗时 <2ms，完全可接受。
    if (!m_pendingLightChanges.empty()) {
        constexpr float kRadius = kMaxLightRadius;
        int r = (int)std::ceil(kRadius);

        // ── 稠密 chunk 网格：替代 unordered_map，BFS 内零哈希查找 ──
        // 思路同 worker 端 ChunkGrid：将所有可能被 BFS 访问的 chunk 编入
        // 一个稠密二维数组，blockQuery 用纯算术 (cx-minCX)+(cz-minCZ)*cw 索引。
        int margin = (int)std::ceil(kMaxLightRadius / 16.0f) + 1;  // = 2
        int minCX = INT_MAX, maxCX = INT_MIN, minCZ = INT_MAX, maxCZ = INT_MIN;
        for (const auto& ch : m_pendingLightChanges) {
            int cx = (int)std::floor((float)ch.pos.x / 16.0f);
            int cz = (int)std::floor((float)ch.pos.z / 16.0f);
            minCX = std::min(minCX, cx - margin);
            maxCX = std::max(maxCX, cx + margin);
            minCZ = std::min(minCZ, cz - margin);
            maxCZ = std::max(maxCZ, cz + margin);
        }
        int cw = maxCX - minCX + 1;
        int cd = maxCZ - minCZ + 1;
        std::vector<ChunkBoxes> chunkStorage(cw * cd);        // 持有 shared_ptr 所有权
        std::vector<const ChunkBoxes*> grid(cw * cd, nullptr); // 稠密索引数组

        for (int cx = minCX; cx <= maxCX; ++cx) {
            for (int cz = minCZ; cz <= maxCZ; ++cz) {
                int gi = (cx - minCX) + (cz - minCZ) * cw;
                ChunkBoxes boxes;
                if (getChunkBoxes(glm::ivec2(cx, cz), boxes)) {
                    chunkStorage[gi] = std::move(boxes);
                    grid[gi] = &chunkStorage[gi];
                }
            }
        }

        // BFS 内方块查询：稠密数组索引（零哈希）+ last-chunk 缓存。
        // BFS 6-邻域访问约 63%+ 的水平步在同一 chunk 内，缓存消除重复数组解引用。
        auto blockQuery = [&](const glm::ivec3& pos) -> BlockState {
            if (pos.y < 0 || pos.y >= Chunk::HEIGHT) {
                return BlockState{ BLOCK_STONE, ORIENT_NONE };
            }
            int cx = (int)std::floor((float)pos.x / 16.0f);
            int cz = (int)std::floor((float)pos.z / 16.0f);
            if (cx < minCX || cx > maxCX || cz < minCZ || cz > maxCZ)
                return BlockState{ BLOCK_STONE, ORIENT_NONE };

            int gi = (cx - minCX) + (cz - minCZ) * cw;
            const ChunkBoxes* cb = grid[gi];  // 纯算术索引，零哈希！
            if (!cb) return BlockState{ BLOCK_STONE, ORIENT_NONE };

            int lx = ((pos.x % 16) + 16) % 16;
            int lz = ((pos.z % 16) + 16) % 16;
            int sy = pos.y / 16;
            if (pos.y < 0) sy--;
            if (sy < 0 || sy >= CHUNK_SECTION_COUNT) {
                return BlockState{ BLOCK_STONE, ORIENT_NONE };
            }
            int ly = pos.y - sy * 16;
            const auto& box = (*cb)[sy];
            if (!box) return BlockState{};
            return box->blocks[(ly * 16 + lz) * 16 + lx];
        };
        
        // 局部脏集合：BFS 过程中所有被访问（清空/写入）的 section 都会记录于此。
        // BFS 结束后合并到 m_dirtyLightSections，实现精确脏跟踪。
        std::unordered_set<uint64_t> bfsDirtySections;
        auto cacheGetter = [this, &bfsDirtySections](uint64_t sectionKey) -> SectionLightCache* {
            bfsDirtySections.insert(sectionKey);
            auto [it, _] = m_lightCaches.try_emplace(sectionKey);
            return &it->second;
        };

        // SourceQuery：仅用于删光源 / 增遮挡的回退路径
        auto sourceQuery = [this](const glm::ivec3& min, const glm::ivec3& max) -> std::vector<glm::ivec3> {
            std::vector<glm::ivec3> result;
            int cMinX = (int)std::floor((float)min.x / 16.0f);
            int cMinZ = (int)std::floor((float)min.z / 16.0f);
            int cMaxX = (int)std::floor((float)max.x / 16.0f);
            int cMaxZ = (int)std::floor((float)max.z / 16.0f);
            int sMinY = min.y / 16;
            int sMaxY = max.y / 16;
            for (int cx = cMinX; cx <= cMaxX; ++cx) {
                for (int cz = cMinZ; cz <= cMaxZ; ++cz) {
                    Chunk* chunk = getChunk(glm::ivec2(cx, cz));
                    if (!chunk) continue;
                    for (int sy = sMinY; sy <= sMaxY; ++sy) {
                        if (sy < 0 || sy >= Chunk::SECTION_COUNT) continue;
                        Section& sec = chunk->getSection(sy);
                        auto& sources = sec.getLightSources();
                        if (!sources || sources->empty()) continue;
                        for (uint16_t packed : *sources) {
                            glm::ivec3 wp = unpackLightWorld(packed, cx, cz);
                            if (wp.x >= min.x && wp.x <= max.x &&
                                wp.y >= min.y && wp.y <= max.y &&
                                wp.z >= min.z && wp.z <= max.z)
                                result.push_back(wp);
                        }
                    }
                }
            }
            return result;
        };
        
        
        // ── 按 8×8×8 网格去重后，逐条按类型分派 ──
        std::unordered_set<uint64_t> processed;
        for (const auto& ch : m_pendingLightChanges) {
            glm::ivec3 q(ch.pos.x / 8, ch.pos.y / 8, ch.pos.z / 8);
            uint64_t key = (uint64_t)(uint32_t)q.x
                         | ((uint64_t)(uint32_t)q.y << 22)
                         | ((uint64_t)(uint32_t)q.z << 44);
            if (processed.count(key)) continue;
            processed.insert(key);

            bool oldEmissive = isEmissive(ch.oldType);
            bool newEmissive = isEmissive(ch.newType);
            bool oldOpaque = LightPropagation::blocksLight(ch.oldType);
            bool newOpaque = LightPropagation::blocksLight(ch.newType);

            if (newEmissive && !oldEmissive) {
                // 情况 A：增光源（如火把）—— 仅从新光源 max-clamp 叠加 BFS
                LightPropagation::propagateSingle(ch.pos, blockQuery, cacheGetter);
            }
            else if (oldEmissive && !newEmissive) {
                // 情况 B：删光源 —— 清空旧范围 + 重传播邻近光源
                LightDef oldDef = getLightDefForBlock(ch.oldType);
                LightPropagation::removeAndReLight(ch.pos, oldDef.radius,
                                                    sourceQuery, blockQuery, cacheGetter);
            }
            else if (newOpaque && !oldOpaque) {
                // 情况 C：增遮挡物 —— 清空区域 + 重传播邻近光源（精确重传播）
                LightPropagation::propagateOcclusion(ch.pos,
                                                      sourceQuery, blockQuery, cacheGetter);
            }
            else if (oldOpaque && !newOpaque) {
                // 情况 D：删遮挡物（如破坏石头）—— 清空区域 + 重传播邻近光源（精确重传播）
                LightPropagation::propagateDeocclusion(ch.pos,
                    sourceQuery, blockQuery, cacheGetter);
            }
            // else: 纯透明→纯透明（如玻璃→空气），光照不变，跳过
        }
        m_pendingLightChanges.clear();

        // 将 BFS 过程中所有被修改的 section 标记为脏
        for (uint64_t sk : bfsDirtySections) m_dirtyLightSections.insert(sk);

        // 增量光照传播可能创建了新的缓存条目或修改了现有条目，
        // section 查找表需要重建以包含新条目的槽位映射。
        m_lightSectionMapDirty = true;
    }

    // ── 上传脏光照缓存到 GPU ─────────────────────────────────────
    int R = m_renderRadius;
    auto camPos = m_lastVisCameraPos;
    int camSecX = (int)std::floor(camPos.x / 16.0f);
    int camSecY = glm::clamp((int)std::floor(camPos.y / 16.0f), 0, Chunk::SECTION_COUNT - 1);
    int camSecZ = (int)std::floor(camPos.z / 16.0f);

    glm::ivec3 secMin(camSecX - R, 0, camSecZ - R);
    glm::ivec3 secMax(camSecX + R, Chunk::SECTION_COUNT - 1, camSecZ + R);

    uploadLightSSBOs(secMin, secMax);
}

// ── 区块光照：扫描 chunk 内所有发光方块并触发光照传播 ──────────

//void ChunkManager::registerChunkLightSources(Chunk* chunk) {
//    if (!chunk) return;
//    // 光源信息从方块数据派生，无需注册表。
//    // 扫描所有 section 找发光方块，触发增量光照传播。
//    glm::ivec2 cp = chunk->getPosition();
//    int midY = Chunk::HEIGHT / 2;
//    int cx = cp.x * Chunk::WIDTH + Chunk::WIDTH / 2;
//    int cz = cp.y * Chunk::DEPTH + Chunk::DEPTH / 2;
//    notifyLightChange(glm::ivec3(cx, midY, cz));
//}

void ChunkManager::unregisterChunkLightSources(const glm::ivec2& chunkPos) {
    int cx = chunkPos.x, cz = chunkPos.y;

    // 清理该 chunk 所有 section 的光照缓存和 SSBO 槽位。
    // 光源列表随 Section 生命周期自动释放（shared_ptr），无需单独清理。
    // 释放的槽位回收到 free list，供后续新 section 复用，避免 SSBO 无限增长。
    for (int sy = 0; sy < Chunk::SECTION_COUNT; ++sy) {
        uint64_t key = makeSectionKey(cx, cz, sy);
        m_lightCaches.erase(key);
        auto slotIt = m_lightSlotMap.find(key);
        if (slotIt != m_lightSlotMap.end()) {
            m_lightFreeSlots.push_back(slotIt->second);
            m_lightSlotMap.erase(slotIt);
        }
        m_lightSectionMapDirty = true;  // 槽位变化，下帧重建查找表
    }
}
