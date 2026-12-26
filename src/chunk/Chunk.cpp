#include "Chunk.h"
#include "../debug/Profiler.h"
#include <iostream>
#include <algorithm>
#ifdef _MSC_VER
#include <intrin.h>
#endif

Chunk::Chunk(const glm::ivec2& position, ChunkManager* chunkManager)
    : m_chunkManager(chunkManager), m_position(position) {
    m_minPos = glm::vec3(m_position.x * WIDTH, 0.0f, m_position.y * DEPTH);
    m_maxPos = m_minPos + glm::vec3(WIDTH, HEIGHT, DEPTH);

    for (int sy = 0; sy < SECTION_COUNT; ++sy) {
        m_sections[sy].setCoords(m_position.x, m_position.y, sy);
    }
}

Chunk::~Chunk() {
    unload();
}

glm::vec3 Chunk::getCenter() const {
    return glm::vec3(
        m_position.x * WIDTH + WIDTH / 2.0f,
        HEIGHT / 2.0f,
        m_position.y * DEPTH + DEPTH / 2.0f
    );
}

BlockState Chunk::getBlock(int x, int y, int z) const {
    if (x < 0 || x >= WIDTH || y < 0 || y >= HEIGHT || z < 0 || z >= DEPTH) {
        return BlockState{};
    }
    int sy = y / Section::HEIGHT;
    int ly = y % Section::HEIGHT;
    return m_sections[sy].getBlock(x, ly, z);
}

void Chunk::setBlock(int x, int y, int z, BlockState s) {
    if (x < 0 || x >= WIDTH || y < 0 || y >= HEIGHT || z < 0 || z >= DEPTH) return;
    int sy = y / Section::HEIGHT;
    int ly = y % Section::HEIGHT;
    m_sections[sy].setBlock(x, ly, z, s);
    markSectionDirty(sy);
}

void Chunk::markAllDirty() {
    for (auto& s : m_sections) s.markDirty();
    markAllSectionsDirtyMask();
}

void Chunk::adoptSections(std::array<Section, SECTION_COUNT>&& sections) {
    for (int sy = 0; sy < SECTION_COUNT; ++sy) {
        m_sections[sy].setCoords(m_position.x, m_position.y, sy);
        m_sections[sy].adoptFrom(std::move(sections[sy]));
    }
    m_isLoaded = true;
    m_meshReady = true;
    // 新加载/生成的区块不标脏：未修改内容可由种子重建或已存在于磁盘；
    // 真正修改时由 setBlockAndUpdate 标脏（避免卸载/自动存档时无谓同步写盘）。
    m_saveDirty = false;
    refreshNonEmptyMask();
    markAllDirty();
}

void Chunk::unload() {
    if (!m_isLoaded) return;
    // 把邻居反向指针清掉，避免悬挂引用
    // slot 映射：0(+X)<->1(-X), 2(+Z)<->3(-Z)
    static constexpr int oppSlot[4] = { 1, 0, 3, 2 };
    for (int i = 0; i < 4; ++i) {
        if (m_neighbors[i] && m_neighbors[i]->m_neighbors[oppSlot[i]] == this) {
            m_neighbors[i]->m_neighbors[oppSlot[i]] = nullptr;
        }
        m_neighbors[i] = nullptr;
    }
    m_isLoaded = false;
    m_meshReady = false;
}

Chunk* Chunk::getNeighborChunk(int nx, int nz) const {
    if (nx < 0)        return m_neighbors[1]; // -X
    if (nx >= WIDTH)   return m_neighbors[0]; // +X
    if (nz < 0)        return m_neighbors[3]; // -Z
    if (nz >= DEPTH)   return m_neighbors[2]; // +Z
    return nullptr;
}

BlockState Chunk::neighborBlock(int x, int y, int z, BlockFace face) const {
    int nx = x, ny = y, nz = z;
    switch (face) {
    case RIGHT: nx++; break;
    case LEFT:  nx--; break;
    case UP:    ny++; break;
    case DOWN:  ny--; break;
    case FRONT: nz++; break;
    case BACK:  nz--; break;
    }
    if (ny < 0 || ny >= HEIGHT) return BlockState{}; // 顶/底视为透空
    if (nx < 0 || nx >= WIDTH || nz < 0 || nz >= DEPTH) {
        Chunk* nc = getNeighborChunk(nx, nz);
        if (!nc) return BlockState{};
        int lx = (nx + WIDTH) % WIDTH;
        int lz = (nz + DEPTH) % DEPTH;
        return nc->getBlock(lx, ny, lz);
    }
    return getBlock(nx, ny, nz);
}

void Chunk::updateFaceAt(int x, int y, int z, BlockFace face) {
    if (x < 0 || x >= WIDTH || y < 0 || y >= HEIGHT || z < 0 || z >= DEPTH) return;
    int sy = y / Section::HEIGHT;
    int ly = y % Section::HEIGHT;
    BlockState nb = neighborBlock(x, y, z, face);
    m_sections[sy].updateFaceWithNeighbor(x, ly, z, face, nb);
    markSectionDirty(sy);
}

// 未来进一步优化：TODO
// 持久映射（GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT）
// addFaceLocal/removeFaceLocal 直接写映射内存，省掉 staging vector。
BlockState Chunk::setBlockAndUpdate(int x, int y, int z, BlockState newState) {
    BlockState oldState = getBlock(x, y, z);
    if (oldState == newState) return oldState;

#ifndef IMC_BAKED_SECTION_MESH
    BlockType oldType = oldState.type();
    BlockType newType = newState.type();
#endif

    setBlock(x, y, z, newState);

    int sy = y / Section::HEIGHT;
    int ly = y % Section::HEIGHT;
    Section& s = m_sections[sy];

#ifdef IMC_BAKED_SECTION_MESH
    // ── 烘焙路径 ──────────────────────────────────────────────────────
    // 没有实例列表要维护：只把受影响的 section 标脏，下一次上传时用当前
    // 方块数据整 section 重建顶点流。模型方块也不再有逐 quad 的哈希增删。
    (void)ly;
    s.markDirty();
    s.markBakedDirty();
    markSectionDirty(sy);

    // 6 个邻居格所在的 section 也要重建（自身 section / 同 chunk 邻 section /
    // 相邻 chunk 的同 sy section —— 它们的烘焙网格包含对着这一格的面）。
    // 多标脏是安全的，漏标才是 bug，所以不做精确判定。
    glm::ivec3 dirs[6] = {
        {x + 1,y,z}, {x - 1,y,z}, {x,y,z + 1}, {x,y,z - 1}, {x,y + 1,z}, {x,y - 1,z}
    };
    for (int i = 0; i < 6; ++i) {
        int nx = dirs[i].x, ny = dirs[i].y, nz = dirs[i].z;
        if (ny < 0 || ny >= HEIGHT) continue;
        int nsy = ny / Section::HEIGHT;
        if (nx < 0 || nx >= WIDTH || nz < 0 || nz >= DEPTH) {
            Chunk* nc = getNeighborChunk(nx, nz);
            if (!nc) continue;
            Section& nsec = nc->getSection(nsy);
            nsec.markDirty();
            nsec.markBakedDirty();
            nc->markSectionDirty(nsy);
        } else {
            Section& nsec = m_sections[nsy];
            nsec.markDirty();
            nsec.markBakedDirty();
            markSectionDirty(nsy);
        }
    }

    m_saveDirty = true;  // 方块变更，标记需要存档
    // 非空 mask 等烘焙网格重建后再刷新（ChunkManager 上传后调用）。
    return oldState;
#else
    // 1. 删除旧方块产生的所有实例（立方体 6 面 / 模型 quad 列表）
    if (oldType != BLOCK_AIR) {
        s.removeBlockInstances(x, ly, z, oldState);
    }

    // 2. 添加新方块的可见实例。邻居遮挡规则：只有不透明满方块才挡面，
    //    所以火把/水/树叶旁边的方块面不会被误删。
    if (newType != BLOCK_AIR) {
        auto neighborFn = [&](BlockFace f) { return neighborBlock(x, y, z, f); };
        s.addBlockInstances(x, ly, z, newState, neighborFn);
    }

    // 3. 6 邻居的反向面也要重新算
    glm::ivec3 dirs[6] = {
        {x + 1,y,z}, {x - 1,y,z}, {x,y,z + 1}, {x,y,z - 1}, {x,y + 1,z}, {x,y - 1,z}
    };
    BlockFace neighborFaces[6] = { LEFT, RIGHT, BACK, FRONT, DOWN, UP };
    Chunk* touchedNeighbors[2] = { nullptr, nullptr };  // 至多 2 个跨 chunk 邻居 (X 向 + Z 向)
    int tnCount = 0;
    for (int i = 0; i < 6; ++i) {
        int nx = dirs[i].x, ny = dirs[i].y, nz = dirs[i].z;
        if (ny < 0 || ny >= HEIGHT) continue;
        if (nx < 0 || nx >= WIDTH || nz < 0 || nz >= DEPTH) {
            Chunk* nc = getNeighborChunk(nx, nz);
            if (!nc) continue;
            int lx = (nx + WIDTH) % WIDTH;
            int lz = (nz + DEPTH) % DEPTH;
            nc->updateFaceAt(lx, ny, lz, neighborFaces[i]);
            // 记录被动邻居以便循环外刷新它的 mask
            if (tnCount < 2 && touchedNeighbors[0] != nc && touchedNeighbors[1] != nc) {
                touchedNeighbors[tnCount++] = nc;
            }
        } else {
            updateFaceAt(nx, ny, nz, neighborFaces[i]);
        }
    }
    for (int i = 0; i < tnCount; ++i) touchedNeighbors[i]->refreshNonEmptyMask();

    // 4. 阈值压缩自己这个 section
    if (s.getErrerCount() > (int)s.getInstanceCount() / 4) {
        s.compact();
    }

    m_saveDirty = true;  // 方块变更，标记需要存档
    refreshNonEmptyMask();
    return oldState;
#endif
}

bool Chunk::aabbInFrustum(const glm::vec3& min, const glm::vec3& max,
    const std::array<glm::vec4, 6>& planes) {
    for (const auto& plane : planes) {
        glm::vec3 p = min;
        if (plane.x >= 0) p.x = max.x;
        if (plane.y >= 0) p.y = max.y;
        if (plane.z >= 0) p.z = max.z;
        if (glm::dot(glm::vec3(plane), p) + plane.w < 0) return false;
    }
    return true;
}

bool Chunk::isChunkPotentiallyVisible(
    const Camera* camera, const std::array<glm::vec4, 6>* precomputedPlanes) {
    if (!camera) return true;
    if (!m_chunkManager) return true;

    // ChunkManager 统一追踪相机移动，递增 visGeneration；
    // chunk 只需比较本地记录的版本号，省掉原先每 chunk 各自 glm::distance 的 284 次 sqrt/帧。
    uint32_t curGen = m_chunkManager->getVisibilityGeneration();
    if (m_cachedVisGeneration == curGen) {
        return m_cachedVisibility;
    }
    m_cachedVisGeneration = curGen;

    const bool frustumEnabled = camera->FrustumCullingEnabled;
    if (frustumEnabled) {
        if (precomputedPlanes) {
            if (!aabbInFrustum(m_minPos, m_maxPos, *precomputedPlanes)) {
                m_cachedVisibility = false;
                return false;
            }
        } else {
            auto planes = camera->GetFrustumPlanes();
            if (!aabbInFrustum(m_minPos, m_maxPos, planes)) {
                m_cachedVisibility = false;
                return false;
            }
        }
    }
    glm::vec3 d = getCenter() - camera->Position;
    const float MAX_RENDER_DISTANCE_SQ = 300.0f * 300.0f;
    m_cachedVisibility = (glm::dot(d, d) <= MAX_RENDER_DISTANCE_SQ);
    return m_cachedVisibility;
}

bool Chunk::isSectionVisible(int sectionY, const Camera* camera) const {
    if (!camera) return true;

    // section AABB
    glm::vec3 smin(
        m_position.x * (float)WIDTH,
        sectionY * (float)Section::HEIGHT,
        m_position.y * (float)DEPTH
    );
    glm::vec3 smax = smin + glm::vec3((float)Section::WIDTH, (float)Section::HEIGHT, (float)Section::DEPTH);

    if (camera->FrustumCullingEnabled) {
        auto planes = camera->GetFrustumPlanes();
        if (!aabbInFrustum(smin, smax, planes)) return false;
    }
    // 距离用 section 中心
    glm::vec3 center = (smin + smax) * 0.5f;
    const float MAX_RENDER_DISTANCE = 300.0f;
    return glm::distance(center, camera->Position) <= MAX_RENDER_DISTANCE;
}

uint32_t Chunk::getVisibleSectionMask(const Camera* camera,
                                       int cameraSectionY, int maxDownSections,
                                       const std::array<glm::vec4, 6>* frustumPlanes,
                                       bool detailed) const {
    uint32_t mask = m_nonEmptyMask;
    if (mask == 0) return 0;
    if (!camera) return mask;

    const bool frustumEnabled = camera->FrustumCullingEnabled;
    const std::array<glm::vec4, 6>* planes = frustumPlanes;
    std::array<glm::vec4, 6> localPlanes;
    if (frustumEnabled && !planes) {
        localPlanes = camera->GetFrustumPlanes();
        planes = &localPlanes;
    }

    const int minSectionY = (maxDownSections > 0)
        ? cameraSectionY - maxDownSections
        : 0; // 0 或负值：不限制下方

    const float chunkBaseX = m_position.x * (float)WIDTH;
    const float chunkBaseZ = m_position.y * (float)DEPTH;
    const float MAX_RENDER_DISTANCE_SQ = 300.0f * 300.0f;
    const float secHalf = Section::HEIGHT * 0.5f;
    const float chalfX = chunkBaseX + WIDTH * 0.5f;
    const float chalfZ = chunkBaseZ + DEPTH * 0.5f;

    int secTested = 0, secVertCull = 0, secFrustCull = 0, secDistCull = 0;

    uint32_t result = 0;
    while (mask) {
        int sy = 0;
#ifdef _MSC_VER
        unsigned long idx;
        _BitScanForward(&idx, mask);
        sy = (int)idx;
#else
        sy = __builtin_ctz(mask);
#endif
        mask &= mask - 1u;
        ++secTested;

        // 纵向剔除：太靠下的 section 不渲染
        if (sy < minSectionY) { ++secVertCull; continue; }

        // 视锥 + 距离剔除
        if (frustumEnabled && planes) {
            float sy0 = sy * (float)Section::HEIGHT;
            glm::vec3 smin(chunkBaseX, sy0, chunkBaseZ);
            glm::vec3 smax(chunkBaseX + (float)Section::WIDTH,
                           sy0 + (float)Section::HEIGHT,
                           chunkBaseZ + (float)Section::DEPTH);
            if (!aabbInFrustum(smin, smax, *planes)) { ++secFrustCull; continue; }
        }

        // 距离剔除：用平方距离避免 sqrt
        float cy = sy * (float)Section::HEIGHT + secHalf;
        float dx = chalfX - camera->Position.x;
        float dy = cy - camera->Position.y;
        float dz = chalfZ - camera->Position.z;
        if (dx * dx + dy * dy + dz * dz > MAX_RENDER_DISTANCE_SQ) { ++secDistCull; continue; }

        result |= (1u << sy);
    }

    if (detailed) {
        Profiler::addCounter("vis.secTested", secTested);
        Profiler::addCounter("vis.secVertCull", secVertCull);
        Profiler::addCounter("vis.secFrustCull", secFrustCull);
        Profiler::addCounter("vis.secDistCull", secDistCull);
    }
    return result;
}
