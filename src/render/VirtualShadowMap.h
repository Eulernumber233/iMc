#pragma once
// ─────────────────────────────────────────────────────────────
// VSM 移植 · M1–M4：方向光 Virtual Shadow Map（clipmap）
// 用途：用「虚拟页 → 页表 → 共享物理页池」替代太阳的 CSM 阴影生产与采样。
// M4：3–4 层 clipmap（每层 pagesPerAxis 相同，外层 extent/pageWorld 翻倍），
//     近处细层、远处粗层；按世界距离选层，层边界做过渡混合；共享一个物理页池。
// 主要结构：LevelState（每层矩阵/缓存/页桶/统计）、共享池与页表纹理数组、
//           GPU 页标记（异步 PBO）、几何/动态 caster 增量失效。
// 调用方：RenderSystem::render（生产）、RenderSystem::shadowVisibilityPass（消费）。
// ─────────────────────────────────────────────────────────────
#include "ShadowConfig.h"
#include "../debug/TestHarnessConfig.h"
#include "../core.h"
#include "gl/Shader.h"
#include "chunk/ChunkRenderer.h"   // DrawElementsIndirectCommand / ShadowCasterSection
#include <vector>
#include <cstdint>
#include <functional>

class BlockRenderer;
class ChunkRenderer;
class Section;

class VirtualShadowMap {
public:
    static constexpr int kMaxLevels = IMC_VSM_MAX_LEVELS;

    struct Stats {
        uint32_t pagesRequested = 0;
        uint32_t pagesFrustum   = 0;
        uint32_t pagesReused    = 0;
        uint32_t pagesAllocated = 0;
        uint32_t pagesEvicted   = 0;
        uint32_t pagesRendered  = 0;
        uint32_t poolUsed       = 0;
        uint32_t overflowPages  = 0;   // 物理池缺少的空闲页数
        uint32_t drawCalls      = 0;   // drawcall数量 
        float    cacheHitRate   = 0.0f;
    };

    bool initialize();
    void shutdown();

    // 「Rebuild VSM」按钮：下一次 render 时重建页池/页表纹理
    void markDirty() { m_resourcesDirty = true; }

    // 每帧生产：选页（M2 GPU 标记 / M1 CPU 视锥）→ 分配物理页 → 逐页渲染深度到池。
    void render(const ChunkRenderer& cr, BlockRenderer& blockRenderer,
                const glm::vec3& camPos,
                const glm::mat4& view, const glm::mat4& proj,
                const glm::mat4& jitteredProj, GLuint gDepth, GLuint gNormal,
                int screenWidth, int screenHeight,
                const glm::vec3& lightDir, float sunIntensity);

    // 动态 caster（玩家模型）：每帧传入世界 AABB（强制重画其覆盖的页）与绘制回调。
    // 回调额外收到「与本页光空间足迹相交的 caster 下标」列表（对应 bounds 下标），
    // 调用方据此只绘制本页真正有投影的模型。页本身没有动态 caster 时不会调用。
    using ExtraCasterDrawFn = std::function<void(const glm::mat4& pageVP, const uint32_t* casterIndices, int casterCount)>;
    void setExtraShadowCasters(ExtraCasterDrawFn fn, const std::vector<ShadowGeometryChange>& bounds);

    // 影子可见度：G-Buffer 深度/法线 → 选层 → 页表 → 池深度比较 → R8
    void visibilityPass(GLuint gDepth, GLuint gNormal, GLuint blueNoiseTex,
                        int blueNoiseSize, unsigned frameIndex,
                        const glm::vec3& lightDir, float sunIntensity,
                        const glm::vec3& viewPos,
                        const glm::mat4& view, const glm::mat4& proj,
                        GLuint outFBO, int screenWidth, int screenHeight,
                        GLuint quadVAO);

    const Stats& stats() const { return m_stats; }
    const Stats& levelStats(int level) const { return m_levels[level].stats; }
    int levelCount() const { return m_levelCount; }
    int pagesPerAxis() const { return m_pagesPerAxis; }

#if IMC_TEST_HARNESS
    // 导出 CPU 侧状态：每层配置/矩阵/页表/valid/lastFrame/统计，供自动化测试分析。
    bool dumpStateJson(const std::string& path) const;
#endif

private:
    struct PageRange { 
        uint32_t offset = 0; // 绘制命令m_pageCmds起始序号 
        uint32_t count = 0;  // 该组绘制命令数量
    };

    struct LevelState {
        // 配置（每次资源重建时计算）
        float extent      = 1024.0f;
        float pageWorld   = 8.0f;
        float r           = 256.0f;
        float depthRange  = 1124.0f;
        float farDistance = 384.0f;   // 选层距离阈值（世界米）
        float texelWorld  = 8.0f / 128.0f;

        // 矩阵（光向步进或滑窗时重建）
        glm::mat4 lightView { 1.0f };
        glm::mat4 lightProj { 1.0f };
        glm::mat4 levelVP   { 1.0f };
        glm::vec3 center    { 0.0f };
        bool      matrixReady = false;

        // 窗口原点对应的全局光照页坐标（用于 PBO 延迟读回时重映射）
        int basePageX = 0;
        int basePageY = 0;

        // 页缓存
        std::vector<int32_t>  vToPhys;   // 页表：虚拟空间到物理空间
        std::vector<uint32_t> lastFrame; // 上次写入时的帧号
        std::vector<uint8_t>  valid;     // 虚拟空间下标记无效page
        std::vector<uint8_t>  dynamic;   // 本页是否有动态 caster（玩家）
        std::vector<uint32_t> requested; // 屏幕空间里的页号
        std::vector<uint32_t> dirty;     // requested中的脏页（记录request序号）
        std::vector<PageRange> ranges;   // 偏移为全局命令数组下标（仅dirty页有数据，n == request.size()）
        std::vector<std::vector<uint32_t>> buckets;// 每页分桶，记录相关的m_casters的编号
        bool tableDirty = true;

        Stats stats;
    };

    bool ensureResources();
    void destroyResources();

    // 矩阵 / 滑窗
    void rebuildLevelMatrix(LevelState& lv, const glm::vec3& center,
                            const glm::vec3& lightDir);
    void rebuildLevelMatrices(const glm::vec3& camPos, const glm::vec3& lightDir);
    void updateLevelMatrices(const glm::vec3& camPos, const glm::vec3& lightDir);
    void shiftLevel(LevelState& lv, int dxPages, int dyPages);

    // 选页
    bool computeFrustumPageRect(const LevelState& lv,
                                const glm::mat4& view, const glm::mat4& proj,
                                float maxDistance,
                                int& px0, int& px1, int& py0, int& py1) const;
    void selectPagesFrustumAll(const glm::mat4& view, const glm::mat4& proj);
    void sortRequestedPagesByDistance(const glm::vec3& camPos);

    // M2 GPU 标记（PBO 双缓冲 + fence，延迟一帧消费）
    void dispatchPageMark(GLuint gDepth, GLuint gNormal,
                          const glm::mat4& invViewProj,
                          int screenWidth, int screenHeight,
                          const glm::vec3& camPos, const glm::vec3& lightDir);
    bool consumePageMark();
    void discardPendingMarks();

    // M3 页缓存
    void resetPageCache();
    void resetLevelCache(LevelState& lv);
    bool computeAABBPageRect(const LevelState& lv, const glm::vec3& lo, const glm::vec3& hi,
                             int& px0, int& px1, int& py0, int& py1) const;
    void invalidatePagesForAABB(const glm::vec3& lo, const glm::vec3& hi);
    void markDynamicPagesForAABB(const glm::vec3& lo, const glm::vec3& hi);
    void invalidateAllMappedPages();

    void updatePageCache();
    void uploadPageTable();          // 渲染后上传：valid 位反映“内容是否已重画”
    void buildPageBuckets(const bool* levelNeedsWork);
    void buildDynamicCasterRects();
    void buildDirtyPageCommands();
    void uploadPerPageBuffers();
    void renderPages(const ChunkRenderer& cr, BlockRenderer& blockRenderer);
    void binSectionToPages(LevelState& lv, uint32_t casterIndex,
                           const glm::vec3& worldOrigin);

    // ── 共享 GPU 资源 ──
    GLuint m_poolTex = 0;        // DEPTH_COMPONENT32F，物理页池
    GLuint m_poolFBO = 0;
    GLuint m_pageTable = 0;      // R32UI 2D array：每层一张 pagesPerAxis² 页表
    GLuint m_requestTex = 0;     // R32UI 2D array：每层的页请求位图
    GLuint m_cmdBuffer = 0;      // GL_DRAW_INDIRECT_BUFFER（所有层拼接）
    GLuint m_baseSSBO = 0;       // SSBO binding=0（所有层 sectionBases 拼接）

    // M2 异步读回：PBO 双缓冲 + fence（消费上一帧的标记结果）
    GLuint m_markPBO[2] = { 0, 0 };
    GLsync m_markFence[2] = { nullptr, nullptr };
    bool   m_markPending[2] = { false, false };
    int    m_markWriteIdx = 0;
    int    m_markBasePageX[2][kMaxLevels] = {};
    int    m_markBasePageY[2][kMaxLevels] = {};
    bool   m_markDelayValid = false;

    // ── 尺寸/配置 ──
    int   m_pageTexels   = 128;      // 每页像素数
    int   m_poolRows     = 32;       // 物理池每行、列页数
    int   m_poolPagesEff = 1024;
    int   m_pagesPerAxis = 32;       // clipmap每层每行、列页数
    int   m_levelCount   = 3;        // 层数
    float m_innerPageWorld = 8.0f;   // L0 的 pageWorld
    float m_outerExtent    = 1024.0f;// 最外层 extent
    float m_blendBand      = 8.0f;   // 选层过渡带（米）

    LevelState m_levels[kMaxLevels];
    bool m_matricesReady = false;
    glm::vec3 m_levelLightDir { 0.0f, -1.0f, 0.0f };

    // ── CPU 侧共享数组（索引 = level * P² + page）──
    std::vector<uint32_t> m_pageTableCPU;// CPU端页表，上传GPU前更新
    std::vector<uint32_t> m_requestRaw;  // CPU回读GPU标记的数据
    std::vector<uint8_t>  m_markMask;    // 标记屏幕空间需求页 TODO 改bool类型
    std::vector<uint32_t> m_freePhys;    // 空闲页记录 TODO 是否需要切换成队列
    uint32_t m_frameCounter = 0;         // 帧号
    bool m_tableNeedsUpload = true;      // 标记页表是否需要更新

    // 全局拼接的逐页绘制数据（所有层）
    std::vector<DrawElementsIndirectCommand> m_pageCmds;// 绘制命令
    std::vector<glm::vec4> m_pageBases;                 // 各section世界坐标
    std::vector<uint32_t> m_pageSectionIdx;
    std::vector<Section*> m_scratchSections;
    std::vector<uint32_t> m_dynamicDrawScratch;         // 逐页复用：本页相交的动态 caster 下标

    // caster（与相机视锥无关）与动态 caster
    std::vector<ShadowCasterSection> m_casters;
    std::vector<ShadowGeometryChange> m_dynamicCasterBounds;
    // 每层每个动态 caster 覆盖的页矩形：x=px0, y=py0, z=px1, w=py1；
    // z < x 表示该 caster 不在本层。每帧 buildDynamicCasterRects() 重建。
    std::vector<glm::ivec4> m_dynCasterRects[kMaxLevels];
    ExtraCasterDrawFn m_extraCasterDraw;

    bool m_resourcesDirty = true;
    Stats m_stats;

    // ── 静态帧早退：相机/太阳/几何/动态 caster 全部未变时，页表与页缓存仍有效，
    //    跳过整帧页管理（GPU 标记 / 消费 / 分桶 / 上传）。可见度 pass 仍每帧执行。
    glm::vec3 m_lastCamPos { 1e30f };
    glm::vec3 m_lastLightDir { 0.0f };
    std::vector<ShadowGeometryChange> m_prevDynBounds;
    bool m_staticFrameValid = false;
    int  m_staticSkipFrames = 0;   // 连续早退帧数；达上限强制完整刷新一次

    Shader m_depthShader{ {
        { GL_VERTEX_SHADER,   "shader/vsm_depth.vert" },
        { GL_FRAGMENT_SHADER, "shader/vsm_depth.frag" }
    } };

    Shader m_visibilityShader{ {
        { GL_VERTEX_SHADER,   "shader/deferred_lighting.vert" },
        { GL_FRAGMENT_SHADER, "shader/vsm_visibility.frag" }
    }, ShaderDefines{ { "MAX_VSM_LEVELS", IMC_SHADOW_STRINGIFY(IMC_VSM_MAX_LEVELS) } } };

    Shader m_markShader{ {
        { GL_COMPUTE_SHADER, "shader/vsm_mark.comp" }
    }, ShaderDefines{ { "MAX_VSM_LEVELS", IMC_SHADOW_STRINGIFY(IMC_VSM_MAX_LEVELS) } } };
};
