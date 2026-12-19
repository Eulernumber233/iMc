#pragma once
#include "../ShadowConfig.h"
#include "../gl/GLCommon.h"
#include "../gl/Shader.h"
#include "ChunkArena.h"
#include "../../chunk/SectionGpuSlot.h"
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <memory>
#include <glm/glm.hpp>

class ChunkManager;
class Chunk;
class Section;
class Camera;

// 与 OpenGL 4.3 的 DrawElementsIndirectCommand 二进制布局一致
struct DrawElementsIndirectCommand {
    GLuint count;
    GLuint instanceCount;
    GLuint firstIndex;
    GLint  baseVertex;
    GLuint baseInstance;
};

#if IMC_SHADOW_VSM
struct ShadowCasterSection {
    glm::vec3 origin { 0.0f };
    uint32_t count = 0;
    uint32_t baseInstance = 0;
    Section* section = nullptr;
};

struct ShadowGeometryChange {
    glm::vec3 min { 0.0f };
    glm::vec3 max { 0.0f };
};
#endif

// ── 区块 GPU 渲染数据管理（GL 实现）──────────────────────────────
// 从 ChunkManager 抽离的渲染侧职责：
//   - GPU 实例 arena 分配与上传（全量/增量 patch）
//   - GPU 视锥剔除（compute）与 indirect draw command / sectionBases SSBO
//   - 光照缓存的 SSBO 槽位分配与上传
//   - GPU slot 驱逐、VSM caster/几何变更通知
// ChunkManager 只保留 CPU 区块状态；本类每帧由 RenderSystem 在绘制前调用 sync()。
class ChunkRenderer {
public:
    ChunkRenderer();
    ~ChunkRenderer();

    bool initialize(int renderRadius);
    void shutdown();

    // 每帧绘制前同步：上传脏 section、上传光照 SSBO、重建/剔除 draw list。
    void sync(ChunkManager& chunkManager);

    static constexpr bool kUseGpuFrustumCulling = true;

    const std::vector<DrawElementsIndirectCommand>& getDrawCommands() const { return m_drawCommands; }
    GLuint getArenaVBO() const { return m_arena.getVBO(); }
    GLuint getIndirectBuffer() const { return m_indirectBuffer; }
    GLuint getSectionBaseSSBO() const { return m_sectionBaseSSBO; }
    int getVisibleInstanceCount() const { return m_visibleInstanceCount; }
#ifdef IMC_BAKED_SECTION_MESH
    const std::vector<Section*>& getVisibleSections() const { return m_visibleSections; }
#endif

    // 光照 SSBO
    void bindLightSSBOs() const;
    glm::ivec3 getCachedLightSecMin() const { return m_lightSecMin; }
    glm::ivec3 getCachedLightSecRange() const { return m_lightSecMax - m_lightSecMin + 1; }

#if IMC_SHADOW_VSM
    void collectShadowCasterSections(std::vector<ShadowCasterSection>& out) const;
    void consumeShadowGeometryChanges(std::vector<ShadowGeometryChange>& out,
                                      bool& fullInvalidate) const;
#endif

private:
    bool m_initialized = false;
    int m_renderRadius = 8;
    std::shared_ptr<Camera> m_camera;
    const ChunkManager* m_chunkManagerForQueries = nullptr;

    // ── GPU 实例缓冲 ─────────────────────────────────────────────
    ChunkArena m_arena;
    std::unordered_map<uint64_t, ChunkArena::Slot> m_sectionSlots;

    std::vector<DrawElementsIndirectCommand> m_drawCommands;
    GLuint m_indirectBuffer = 0;
    GLsizeiptr m_indirectBufferCapacityBytes = 0;
    int m_visibleInstanceCount = 0;

#ifdef IMC_BAKED_SECTION_MESH
    std::vector<Section*> m_visibleSections;
    GLuint m_bakedUploadVAO = 0;
#endif

    // ── GPU 视锥剔除 ─────────────────────────────────────────────
    Shader m_frustumCullShader{ { GL_COMPUTE_SHADER, "shader/frustum_cull.comp" } };
    GLuint m_cullParamsUBO = 0;
    struct GpuCullParams {
        glm::vec4 frustumPlanes[6];
        glm::vec4 cameraPosDist;
        glm::ivec4 cullSettings;
    };
    uint32_t m_lastBuiltVisGeneration = 0;
    bool m_drawListDirty = true;
    uint32_t m_lastActiveSetVersion = 0;

    std::vector<glm::vec4> m_sectionBases;
    GLuint m_sectionBaseSSBO = 0;
    GLsizeiptr m_sectionBaseCapacityBytes = 0;

    // ── 光照 SSBO ───────────────────────────────────────────────
    GLuint m_lightSSBO = 0;
    GLuint m_sectionMapSSBO = 0;
    GLsizeiptr m_lightSSBOSize = 0;
    GLsizeiptr m_sectionMapSSBOSize = 0;
    glm::ivec3 m_lightSecMin{ 0 };
    glm::ivec3 m_lightSecMax{ 0 };
    std::unordered_map<uint64_t, int> m_lightSlotMap;
    int m_lightNextSlot = 0;
    std::vector<int> m_lightFreeSlots;

#if IMC_SHADOW_VSM
    mutable std::vector<ShadowGeometryChange> m_shadowGeometryChanges;
    mutable bool m_shadowFullInvalidate = false;
    void addShadowGeometryChange(int chunkX, int sectionY, int chunkZ);
#endif

    void releaseSectionSlot(uint64_t key);
    void uploadSection(ChunkManager& cm, int chunkX, int chunkZ, int sectionY,
                       Section& section, int& uploadBudget);
#ifdef IMC_BAKED_SECTION_MESH
    void uploadBakedMesh(Section& section);
#endif
    void rebuildDrawCommands(ChunkManager& cm);
    void rebuildFullDrawList(ChunkManager& cm);
    void dispatchGpuCull(const Camera* cam);
    void syncIndirectBuffer();
    void syncSectionBaseSSBO();
    void evictFarChunkSlots(ChunkManager& cm);
    void uploadLightSSBOs(ChunkManager& cm);
    void processReleasedSectionKeys(ChunkManager& cm);
};
