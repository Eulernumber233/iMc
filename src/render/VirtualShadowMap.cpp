#include "ShadowConfig.h"
#if IMC_SHADOW_VSM
#include "VirtualShadowMap.h"

#include "gl/GlRenderSystem.h"   // BlockRenderer 完整类型
#include "../chunk/Section.h"
#include "../RuntimeConfig.h"
#include "../debug/Profiler.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace {
    constexpr float kLevelPad      = 50.0f;  // 沿光向包住 caster 的余量
    constexpr int   kPageExpansion = 2;      // 视锥页集合外扩（caster 余量）
    constexpr int   kMarkStride    = 1;      // 标记抽稀步长（先用 1 验证正确性）
    constexpr float kBlendBand     = 8.0f;   // 层切换过渡带（米）

    // 滑窗死区（页单位）：相机相对窗口中心的偏移超过 0.5 + 该值页才翻页
    constexpr float kPageSlideDeadZonePages = 0.25f;

    // 页网格吸附必须容忍浮点误差：已经在网格上的值（误差 ~1e-6）
    // 若被 floor 向下取到相邻页，shiftLevel 会把页内容整体挪一页而重建矩阵又吸附回
    // 原位 —— 矩阵不动、映射动了，缓存页内容与世界永久错位（静态相机也会每帧漂移）。
    inline float snapToPageGrid(float v, float pageWorld) {
        return std::floor(v / pageWorld + 1e-3f) * pageWorld;
    }
}

bool VirtualShadowMap::initialize() {
    m_resourcesDirty = true;
    return ensureResources();
}

void VirtualShadowMap::shutdown() {
    destroyResources();
}

void VirtualShadowMap::destroyResources() {
    if (m_poolFBO)    { glDeleteFramebuffers(1, &m_poolFBO);    m_poolFBO = 0; }
    if (m_poolTex)    { glDeleteTextures(1, &m_poolTex);        m_poolTex = 0; }
    if (m_pageTable)  { glDeleteTextures(1, &m_pageTable);      m_pageTable = 0; }
    if (m_requestTex) { glDeleteTextures(1, &m_requestTex);     m_requestTex = 0; }
    if (m_cmdBuffer)  { glDeleteBuffers(1, &m_cmdBuffer);       m_cmdBuffer = 0; }
    if (m_baseSSBO)   { glDeleteBuffers(1, &m_baseSSBO);        m_baseSSBO = 0; }
    for (int i = 0; i < 2; ++i) {
        if (m_markFence[i]) { glDeleteSync(m_markFence[i]); m_markFence[i] = nullptr; }
        if (m_markPBO[i])   { glDeleteBuffers(1, &m_markPBO[i]); m_markPBO[i] = 0; }
        m_markPending[i] = false;
    }
    m_markDelayValid = false;

    for (int i = 0; i < kMaxLevels; ++i) {
        m_levels[i] = LevelState{};
    }
    m_pageTableCPU.clear();
    m_requestRaw.clear();
    m_markMask.clear();
    m_freePhys.clear();
    m_pageCmds.clear();
    m_pageBases.clear();
    m_pageSectionIdx.clear();
    m_scratchSections.clear();
    m_dynamicDrawScratch.clear();
    m_casters.clear();
    m_dynamicCasterBounds.clear();
    for (auto& rects : m_dynCasterRects) rects.clear();
    m_extraCasterDraw = nullptr;
    m_matricesReady = false;
    m_stats = Stats{};
}

// 读 RuntimeConfig；层数 / 页尺寸 / 池容量 / 层大小变化或 markDirty() 时重建。
bool VirtualShadowMap::ensureResources() {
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
    const float outerExtent = outerMin * (float)pagesPerAxis; // 保证每层 extent/pageWorld 整数

    const int poolPages = std::max(1, rc.vsmPoolPages);
    const int rawPoolRows = (int)std::sqrt((double)poolPages);
    int poolRows = std::max(1, std::min(rawPoolRows, 255));
    const int poolPagesEff = poolRows * poolRows;

    bool changed = m_resourcesDirty
        || m_poolTex == 0 || m_pageTable == 0
        || texels != m_pageTexels
        || poolRows != m_poolRows
        || levels != m_levelCount
        || pagesPerAxis != m_pagesPerAxis
        || std::abs(innerPageWorld - m_innerPageWorld) > 1e-4f
        || std::abs(outerExtent - m_outerExtent) > 1e-3f;
    if (!changed) return true; //TODO 能不能把这个change判断移动到前面，不然每帧都得跑上面那一块东西，虽然不会有太大性能损耗，但是还是比较碍眼

    if (rawTexels != texels)
        std::cout << "[VSM] clamp page_texels " << rawTexels << " -> " << texels
                  << " (power of two, 16..1024)\n";
    if (rawLevels != levels)
        std::cout << "[VSM] clamp clipmap_levels " << rawLevels << " -> " << levels
                  << " (1.." << kMaxLevels << ")\n";
    if (pagesPerAxis != (int)std::floor(rawOuter / outerMin + 0.5f))
        std::cout << "[VSM] clamp pages_per_axis -> " << pagesPerAxis << " (1..512)\n";
    if (rawPoolRows != poolRows || poolPages != poolPagesEff)
        std::cout << "[VSM] clamp pool_pages " << poolPages << " -> " << poolPagesEff
                  << " (" << poolRows << "x" << poolRows << ", rows 1..255)\n";
    if (pagesPerAxis > 256)
        std::cout << "[VSM] warning: pagesPerAxis=" << pagesPerAxis
                  << " → page buckets need " << (size_t)pagesPerAxis * pagesPerAxis
                  << " vectors per level; consider increasing page_world\n";

    destroyResources();

    m_pageTexels    = texels;
    m_poolRows      = poolRows;
    m_poolPagesEff  = poolPagesEff;
    m_pagesPerAxis  = pagesPerAxis;
    m_levelCount    = levels;
    m_innerPageWorld = innerPageWorld;
    m_outerExtent   = outerExtent;
    m_blendBand     = kBlendBand;
    m_resourcesDirty = false;
    m_staticFrameValid = false;   // 资源重建后页缓存失效，禁止静态早退

    // 每层：外层 extent/pageWorld 翻倍，pagesPerAxis 相同；选层阈值取半宽的 75%
    for (int i = 0; i < m_levelCount; ++i) {
        LevelState& lv = m_levels[i];
        lv.pageWorld   = innerPageWorld * (float)(1 << i);
        lv.extent      = lv.pageWorld * (float)m_pagesPerAxis;
        lv.r           = lv.extent * 0.25f;
        lv.depthRange  = 4.0f * lv.r + 2.0f * kLevelPad;
        lv.texelWorld  = lv.pageWorld / (float)m_pageTexels;
        lv.farDistance = 0.375f * lv.extent;   // 半宽 * 0.75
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
        lv.stats = Stats{};
    }

    const int poolSize = m_poolRows * m_pageTexels;

    // ── 物理页池 ──
    glGenTextures(1, &m_poolTex);
    glBindTexture(GL_TEXTURE_2D, m_poolTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, poolSize, poolSize, 0,
                 GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
    // 线性过滤：可见度着色器的 PCF 用硬件双线性重建遮挡深度（一次 texture() 取
    // 4 邻域，替代手工 4 次 texelFetch，省 3/4 的池采样）。texelFetch 不受过滤
    // 模式影响，故页渲染 / blocker search 的最近邻语义不变。GL_DEPTH_COMPONENT32F
    // 在桌面 GL 是可过滤格式；池只被纹理采样，不参与深度测试自动过滤。
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
    const GLfloat border[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border);
    glBindTexture(GL_TEXTURE_2D, 0);

    glGenFramebuffers(1, &m_poolFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_poolFBO);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, m_poolTex, 0);
    glDrawBuffer(GL_NONE);
    glReadBuffer(GL_NONE);
    const bool fboOk = (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (!fboOk) {
        std::cerr << "[VSM] pool FBO incomplete!" << std::endl;
        return false;
    }

    // ── 页表 / 页请求纹理数组（每层一层）──
    glGenTextures(1, &m_pageTable);
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_pageTable);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_R32UI, m_pagesPerAxis, m_pagesPerAxis,
                 m_levelCount, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, nullptr);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);

    glGenTextures(1, &m_requestTex);
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_requestTex);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_R32UI, m_pagesPerAxis, m_pagesPerAxis,
                 m_levelCount, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, nullptr);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);

    // ── M2 异步读回 PBO ──
    {
        const GLsizeiptr reqBytes = (GLsizeiptr)((size_t)m_levelCount *
            m_pagesPerAxis * m_pagesPerAxis * sizeof(uint32_t));
        for (int i = 0; i < 2; ++i) {
            glGenBuffers(1, &m_markPBO[i]);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, m_markPBO[i]);
            glBufferData(GL_PIXEL_PACK_BUFFER, reqBytes, nullptr, GL_STREAM_READ);
            m_markPending[i] = false;
            m_markFence[i] = nullptr;
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        m_markWriteIdx = 0;
        m_markDelayValid = false;
    }

    glGenBuffers(1, &m_cmdBuffer);
    glGenBuffers(1, &m_baseSSBO);

    const size_t totalPages = (size_t)m_levelCount * m_pagesPerAxis * m_pagesPerAxis;
    m_pageTableCPU.assign(totalPages, 0u);
    m_requestRaw.assign(totalPages, 0u);
    m_markMask.assign(totalPages, 0u);
    m_freePhys.clear();
    m_freePhys.reserve((size_t)m_poolPagesEff);
    for (int i = 0; i < m_poolPagesEff; ++i) m_freePhys.push_back((uint32_t)i);

    m_matricesReady = false;

    std::cout << "[VSM] resources: levels=" << m_levelCount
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

// ─────────────────────────────────────────────────────────────
// 矩阵 / 滑窗
// ─────────────────────────────────────────────────────────────

void VirtualShadowMap::rebuildLevelMatrix(LevelState& lv, const glm::vec3& centerIn,
                                          const glm::vec3& lightDir) {
    // TODO 可以根据太阳角进行动态变化，因为早晨和黄昏太阳较斜，可能需要的更大深度范围才能包含
    const float pad = kLevelPad; 
                        
    glm::vec3 up(0.0f, 1.0f, 0.0f);
    if (std::abs(glm::dot(lightDir, up)) > 0.999f) up = glm::vec3(0.0f, 0.0f, 1.0f);

    glm::mat4 view = glm::lookAt(centerIn - lightDir * (2.0f * lv.r + pad), centerIn, up);

    // 中心在该层 pageWorld 网格上吸附
    glm::vec3 centerLS = glm::vec3(view * glm::vec4(centerIn, 1.0f));
    centerLS.x = snapToPageGrid(centerLS.x, lv.pageWorld);
    centerLS.y = snapToPageGrid(centerLS.y, lv.pageWorld);
    glm::vec3 center = glm::vec3(glm::inverse(view) * glm::vec4(centerLS, 1.0f));

    lv.lightView = glm::lookAt(center - lightDir * (2.0f * lv.r + pad), center, up);
    // TODO 有个问题，如果太阳角太斜，如早晨和黄昏，此时一页覆盖的范围深度变化比较大呀
    // 更关键的是，此时，整个clipmap都是特别倾斜的，导致虽然都是同一层，但不同页跨越水平方向的世界距离变大了呀，导致平地精度可能不够（不够相应的和太阳光倾角接近垂直的倾斜山峰的精度提高了）
    // 似乎也不是一个影响很大的问题，因为到了一定倾角就没有太阳光光了，不过我还是想有没有解决这个问题的方法，可以查查ue的实现方式，或者网上的文档看看。
    lv.lightProj = glm::ortho(-2.0f * lv.r, 2.0f * lv.r,
                              -2.0f * lv.r, 2.0f * lv.r,
                              0.0f, lv.depthRange);
    // ds：
    //1. 接受现状 + 验证：低太阳时阳光本来就弱；用 vsm_sun_angles（45 / 60 / 75°）和低太阳机位对比 CSM，确认没有「比 CSM
    //    明显差」的块状 / 条纹即可。CSM 同样会被拉长，A / B 应该一致。
    //    2. 按屏幕纹素密度选层（UE 的 LodScale 思路）：把固定的 farDistance = 0.375·extent
    //    换成「阴影纹素投影到屏幕的密度」的函数。它会在足迹被拉伸时自动落到更细的层。代价：阈值随视角变，marker 和
    //    visibility 必须用同一套值（现在都走 uniform，可行），层切换要更宽的过渡带，复杂度不低。
    //    3. 低成本近似：低太阳时把 farDistance 乘 1 / clamp(sinθ, 0.5,
    //        1)（即最多收紧一半），让近处接收点落到更细的层。层足迹在方位方向本来就被拉长
    //    1 / sinθ，收紧后正好抵消一部分；代价是世界覆盖缩小，可能需要多一层 / 更大
    //    extent，页数上升。建议做成实验开关，不要默认开。
    //    4. 不要做的事：旋转光空间 X / Y 基。正交方向固定为 L，旋转只是把拉伸的平行四边形转个方向，面积和密度都不变。
    //    5. 学术上的「receiver - plane aligned / slope - space shadow map」可以解决，但改动量和收益不成比例，不建议在这个项目里做。

    lv.levelVP = lv.lightProj * lv.lightView;
    lv.center = center;
    lv.matrixReady = true;
}

void VirtualShadowMap::rebuildLevelMatrices(const glm::vec3& camPos,
                                            const glm::vec3& lightDir) {
    for (int i = 0; i < m_levelCount; ++i) {
        rebuildLevelMatrix(m_levels[i], camPos, lightDir);
        m_levels[i].basePageX = 0;
        m_levels[i].basePageY = 0;
    }
    m_matricesReady = true;
}

void VirtualShadowMap::updateLevelMatrices(const glm::vec3& camPos,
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
        // 光向步进：所有层重建矩阵，只把已映射页标脏（保留物理页映射）。
        rebuildLevelMatrices(camPos, lightDir);
        m_levelLightDir = lightDir;
        invalidateAllMappedPages();
        return;
    }

    // 每层按自己的 pageWorld 滑动窗口；物理页内容对应同一世界区域。
    //
    // 死区：相机相对窗口中心的偏移超过 0.5 + kPageSlideDeadZonePages 页才翻页，
    // 翻页量按 round 取整，把相机放回距中心 ≤ 0.5 页处。旧实现在偏移穿过 0 附近
    // （floor(+ε)=0 / floor(-ε)=-1）会反复翻页；加死区后，同向再翻至少要走
    // ~0.5 页，反向约 1 页，避免边界抖动导致的页反复分配/重画。
    for (int i = 0; i < m_levelCount; ++i) {
        LevelState& lv = m_levels[i];
        const glm::vec3 camLS = glm::vec3(lv.lightView * glm::vec4(camPos, 1.0f));
        const float offX = camLS.x / lv.pageWorld;   // 相对窗口中心的偏移（页）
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

        // 翻页只改窗口位置，不改光向。
        shiftLevel(lv, sx, sy);
        rebuildLevelMatrix(lv, newCenter, m_levelLightDir);
    }
}

void VirtualShadowMap::shiftLevel(LevelState& lv, int dxPages, int dyPages) {
    if (dxPages == 0 && dyPages == 0) return;
    if (lv.vToPhys.empty()) return;

    const int P = m_pagesPerAxis;
    const std::vector<int32_t>  oldPhys  = lv.vToPhys;
    const std::vector<uint32_t> oldLast  = lv.lastFrame;
    const std::vector<uint8_t>  oldValid = lv.valid;

    std::fill(lv.vToPhys.begin(), lv.vToPhys.end(), -1);// TODO指针切换减少拷贝，不知是否可行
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

    // 只回收本层移出窗口的物理页
    for (size_t oi = 0; oi < kept.size(); ++oi) {
        if (!kept[oi] && oldPhys[oi] >= 0)
            m_freePhys.push_back((uint32_t)oldPhys[oi]);
    }

    lv.basePageX += dxPages;
    lv.basePageY += dyPages;
    lv.tableDirty = true;
    m_tableNeedsUpload = true;
}

// ─────────────────────────────────────────────────────────────
// 选页
// ─────────────────────────────────────────────────────────────

bool VirtualShadowMap::computeFrustumPageRect(const LevelState& lv,
                                              const glm::mat4& view, const glm::mat4& proj,
                                              float maxDistance,
                                              int& px0, int& px1, int& py0, int& py1) const {
    const float p11 = proj[1][1];
    const float p00 = proj[0][0];
    if (std::abs(p11) < 1e-6f || std::abs(p00) < 1e-6f) return false;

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

void VirtualShadowMap::selectPagesFrustumAll(const glm::mat4& view, const glm::mat4& proj) {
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

void VirtualShadowMap::sortRequestedPagesByDistance(const glm::vec3& camPos) {
    for (int i = 0; i < m_levelCount; ++i) {
        LevelState& lv = m_levels[i];
        if (lv.requested.size() < 2) continue;
        const float halfExtent = lv.extent * 0.5f;
        const glm::mat4 invView = glm::inverse(lv.lightView);
        auto dist2 = [&](uint32_t page) {
            const int px = (int)(page % m_pagesPerAxis);
            const int py = (int)(page / m_pagesPerAxis);
            const glm::vec3 ls(
                -halfExtent + ((float)px + 0.5f) * lv.pageWorld,
                -halfExtent + ((float)py + 0.5f) * lv.pageWorld,
                0.0f);
            const glm::vec3 wp = glm::vec3(invView * glm::vec4(ls, 1.0f));
            const glm::vec3 d = wp - camPos;
            return glm::dot(d, d);
        };
        std::sort(lv.requested.begin(), lv.requested.end(),
                  [&](uint32_t a, uint32_t b) { return dist2(a) < dist2(b); });
    }
}

// ─────────────────────────────────────────────────────────────
// GPU 页标记（PBO 延迟一帧）
// ─────────────────────────────────────────────────────────────

void VirtualShadowMap::dispatchPageMark(GLuint gDepth, GLuint gNormal,
                                        const glm::mat4& invViewProj,
                                        int screenWidth, int screenHeight,
                                        const glm::vec3& camPos,
                                        const glm::vec3& lightDir) {
    PROFILE_SCOPE("vsm.markGPU");
    const int cur = m_markWriteIdx;
    if (m_markPBO[cur] == 0) return;

    const GLuint zero = 0;
    glClearTexImage(m_requestTex, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, &zero);

    m_markShader.use();
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, gDepth);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, gNormal);
    m_markShader.setInt("gDepth", 0);
    m_markShader.setInt("gNormal", 1);
    m_markShader.setMat4("invViewProj", invViewProj);
    m_markShader.setInt("vsmLevelCount", m_levelCount);
    m_markShader.setInt("vsmPagesPerAxis", m_pagesPerAxis);
    m_markShader.setFloat("vsmBlendBand", m_blendBand);
    m_markShader.setVec3("camPos", camPos);
    m_markShader.setVec3("lightDir", lightDir);
    m_markShader.setInt("pixelStride", kMarkStride);
    const GLint locScreen = glGetUniformLocation(m_markShader.programID, "screenSize");
    if (locScreen >= 0) glUniform2i(locScreen, screenWidth, screenHeight);

    glm::mat4 mats[kMaxLevels];
    float farArr[kMaxLevels] = {};
    for (int i = 0; i < m_levelCount; ++i) {
        mats[i] = m_levels[i].levelVP;
        farArr[i] = m_levels[i].farDistance;
    }
    const GLint locVP = glGetUniformLocation(m_markShader.programID, "vsmLevelVP");
    if (locVP >= 0) glUniformMatrix4fv(locVP, m_levelCount, GL_FALSE, &mats[0][0][0]);
    const GLint locFar = glGetUniformLocation(m_markShader.programID, "vsmLevelFar");
    if (locFar >= 0) glUniform1fv(locFar, m_levelCount, farArr);

    glBindImageTexture(0, m_requestTex, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_R32UI);
    const int groupsX = (screenWidth  + 7) / 8;
    const int groupsY = (screenHeight + 7) / 8;
    glDispatchCompute(groupsX, groupsY, 1);
    glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT |
                    GL_TEXTURE_UPDATE_BARRIER_BIT |
                    GL_PIXEL_BUFFER_BARRIER_BIT);
    glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R32UI);

    if (m_markFence[cur]) { glDeleteSync(m_markFence[cur]); m_markFence[cur] = nullptr; }

    glBindBuffer(GL_PIXEL_PACK_BUFFER, m_markPBO[cur]);
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_requestTex);
    glGetTexImage(GL_TEXTURE_2D_ARRAY, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, nullptr);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);

    m_markFence[cur] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    m_markPending[cur] = true;
    for (int i = 0; i < m_levelCount; ++i) {
        m_markBasePageX[cur][i] = m_levels[i].basePageX;
        m_markBasePageY[cur][i] = m_levels[i].basePageY;
    }
    m_markDelayValid = true;
    m_markWriteIdx ^= 1;
}

bool VirtualShadowMap::consumePageMark() {
    PROFILE_SCOPE("vsm.consumeMark");
    if (!m_markDelayValid) return false;

    const int prev = m_markWriteIdx;
    if (!m_markPending[prev] || !m_markFence[prev]) return false;

    // 上一帧的 DMA 通常已完成；1 ms 上限只用于吸收驱动提交/调度抖动。 TODO 这几个内存屏障（类似概念）不是很理解怎么使用这些api，后续详细学习
    const GLenum r = glClientWaitSync(m_markFence[prev], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000);
    if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED) return false;

    glDeleteSync(m_markFence[prev]);
    m_markFence[prev] = nullptr;
    m_markPending[prev] = false;

    const size_t P2 = (size_t)m_pagesPerAxis * m_pagesPerAxis;
    const GLsizeiptr reqBytes = (GLsizeiptr)((size_t)m_levelCount * P2 * sizeof(uint32_t));
    glBindBuffer(GL_PIXEL_PACK_BUFFER, m_markPBO[prev]);

    // TODO GPU视锥剔除是否需要这个双缓冲，之前似乎没用使用，但是似乎也没出现这个gpu阻塞cpu主线程的情况，同上一条，后续详细学习相关概念，类似还有
    void* ptr = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, reqBytes, GL_MAP_READ_BIT); 
    if (!ptr) { glBindBuffer(GL_PIXEL_PACK_BUFFER, 0); return false; }
    std::memcpy(m_requestRaw.data(), ptr, (size_t)reqBytes);
    glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);

    const int P = m_pagesPerAxis;
    const int dilation = std::max(0, RuntimeConfig::get().vsmPageDilation);

    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        const uint32_t* raw = m_requestRaw.data() + (size_t)L * P2;
        uint8_t* mask = m_markMask.data() + (size_t)L * P2;
        std::fill(mask, mask + P2, (uint8_t)0);

        const int dx = m_markBasePageX[prev][L] - lv.basePageX;
        const int dy = m_markBasePageY[prev][L] - lv.basePageY;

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

void VirtualShadowMap::discardPendingMarks() {
    for (int i = 0; i < 2; ++i) {
        if (m_markFence[i]) { glDeleteSync(m_markFence[i]); m_markFence[i] = nullptr; }
        m_markPending[i] = false;
    }
    m_markDelayValid = false;
}

// ─────────────────────────────────────────────────────────────
// 页缓存
// ─────────────────────────────────────────────────────────────

void VirtualShadowMap::resetLevelCache(LevelState& lv) {
    const size_t n = (size_t)m_pagesPerAxis * m_pagesPerAxis;
    lv.vToPhys.assign(n, -1);
    lv.lastFrame.assign(n, 0u);
    lv.valid.assign(n, 0);
    lv.dynamic.assign(n, 0);
    lv.requested.clear();
    lv.dirty.clear();
    lv.ranges.clear();
    // 刻意不清 basePage：它记录「窗口原点相对本层矩阵原点滑过多少整页」，只由
    // shiftLevel 累加、由 rebuildLevelMatrices 清零（重建矩阵时窗口原点重新定义）。
    // resetLevelCache 只丢弃页映射/内容，矩阵未变 → 世界→页的映射也没变，basePage
    // 必须保持与矩阵一致。若在这里清零，consumePageMark 会把上一帧（旧 basePage）
    // 的 GPU 标记平移 (oldBase - 0) 页，请求页集整体错位，造成局部阴影短暂缺失。
    lv.tableDirty = true;
}

void VirtualShadowMap::resetPageCache() {
    for (int i = 0; i < m_levelCount; ++i) resetLevelCache(m_levels[i]);
    m_freePhys.clear();
    m_freePhys.reserve((size_t)m_poolPagesEff);
    for (int i = 0; i < m_poolPagesEff; ++i) m_freePhys.push_back((uint32_t)i);
    std::fill(m_pageTableCPU.begin(), m_pageTableCPU.end(), 0u);
    std::fill(m_requestRaw.begin(), m_requestRaw.end(), 0u);
    std::fill(m_markMask.begin(), m_markMask.end(), 0u);
    m_pageCmds.clear();
    m_pageBases.clear();
    m_pageSectionIdx.clear();
    m_tableNeedsUpload = true;
}

bool VirtualShadowMap::computeAABBPageRect(const LevelState& lv,
                                           const glm::vec3& lo, const glm::vec3& hi,
                                           int& px0, int& px1, int& py0, int& py1) const {
    glm::vec3 lsLo(1e30f), lsHi(-1e30f);
    for (int c = 0; c < 8; ++c) {
        glm::vec3 p((c & 1) ? hi.x : lo.x,
                    (c & 2) ? hi.y : lo.y,
                    (c & 4) ? hi.z : lo.z);
        glm::vec3 l = glm::vec3(lv.lightView * glm::vec4(p, 1.0f)); // 转到光源空间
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

void VirtualShadowMap::invalidatePagesForAABB(const glm::vec3& lo, const glm::vec3& hi) {
    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        int px0, px1, py0, py1;
        if (!computeAABBPageRect(lv, lo, hi, px0, px1, py0, py1)) continue;
        for (int py = py0; py <= py1; ++py)
            for (int px = px0; px <= px1; ++px) {
                const size_t v = (size_t)py * m_pagesPerAxis + px;
                if (lv.vToPhys[v] >= 0) {
                    lv.valid[v] = 0;
                    m_tableNeedsUpload = true;
                }
            }
    }
}

void VirtualShadowMap::markDynamicPagesForAABB(const glm::vec3& lo, const glm::vec3& hi) {
    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        if (lv.dynamic.empty()) continue;
        int px0, px1, py0, py1;
        // AABB切换到光源空间，做clamp后标记脏页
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

void VirtualShadowMap::invalidateAllMappedPages() {
    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        for (size_t v = 0; v < lv.vToPhys.size(); ++v)
            if (lv.vToPhys[v] >= 0) lv.valid[v] = 0;
    }
    m_tableNeedsUpload = true;
    discardPendingMarks();
}

void VirtualShadowMap::updatePageCache() {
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
            const bool hasCasters = !lv.buckets[page].empty() || lv.dynamic[page] != 0;
            int32_t phys = lv.vToPhys[page];

            if (phys >= 0) { // 原来有页，说明该页是脏页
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
            lv.dirty.push_back((uint32_t)pi); // 新页，需要更新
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
        lv.stats.poolUsed       = 0; // 聚合后填
        const uint32_t denom = reused + dirtyWithCasters;
        lv.stats.cacheHitRate = denom ? (100.0f * (float)reused / (float)denom) : 0.0f;
    }

    // 页表在 renderPages 之后上传（valid 位必须反映"本帧内容是否已重画"）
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

// 页表上传：valid 位 = 映射存在 **且** 内容已重画（lv.valid）。
// 这样 visibility 永远不会采样到"有物理页但内容过期"的页（光向步进/几何失效后）。
void VirtualShadowMap::uploadPageTable() {
    if (!m_tableNeedsUpload) return;

    const size_t P2 = (size_t)m_pagesPerAxis * m_pagesPerAxis;
    std::fill(m_pageTableCPU.begin(), m_pageTableCPU.end(), 0u);

    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        uint32_t* table = m_pageTableCPU.data() + (size_t)L * P2;
        for (size_t v = 0; v < P2; ++v) {
            const int32_t phys = lv.vToPhys[v];
            if (phys < 0 || !lv.valid[v]) continue;   // 未渲染/已失效 → 视为受光
            const uint32_t px = (uint32_t)phys % (uint32_t)m_poolRows;
            const uint32_t py = (uint32_t)phys / (uint32_t)m_poolRows;
            table[v] = px | (py << 10) | 0x80000000u;
        }
        glBindTexture(GL_TEXTURE_2D_ARRAY, m_pageTable);
        glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, L,
                        m_pagesPerAxis, m_pagesPerAxis, 1,
                        GL_RED_INTEGER, GL_UNSIGNED_INT, table);
        lv.tableDirty = false;
    }
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    m_tableNeedsUpload = false;
}

void VirtualShadowMap::binSectionToPages(LevelState& lv, uint32_t casterIndex,
                                         const glm::vec3& worldOrigin) {
    // 16³ section 的外接球：中心 + 半径。只需一次 mat4 变换，远快于 8 角点 AABB；
    // 多包含少量相邻页，但脏页绘制次数远小于每帧全量分桶的开销。
    constexpr float kHalfDiagonal = 8.0f * 1.7320508f;   // 8 * sqrt(3)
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

void VirtualShadowMap::buildPageBuckets(const bool* levelNeedsWork) {
    PROFILE_SCOPE("vsm.buildPageBuckets");
    for (int L = 0; L < m_levelCount; ++L) {
        if (!levelNeedsWork[L]) continue;   // 该层全部命中缓存：桶不会被使用
        LevelState& lv = m_levels[L];
        for (auto& bucket : lv.buckets) bucket.clear();
        for (uint32_t i = 0; i < (uint32_t)m_casters.size(); ++i)
            binSectionToPages(lv, i, m_casters[i].origin);
    }
}

// 每层预计算每个动态 caster 覆盖的页矩形，供 renderPages 逐页 O(1) 判断
// 「本页要不要画这个人」。否则太阳步进时（可能重画上千页）× 每页 8 角点变换
// 会在主线程上累积成可观的开销。索引与 m_dynamicCasterBounds 一一对应。
void VirtualShadowMap::buildDynamicCasterRects() {
    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        std::vector<glm::ivec4>& rects = m_dynCasterRects[L];
        rects.resize(m_dynamicCasterBounds.size());
        for (size_t i = 0; i < m_dynamicCasterBounds.size(); ++i) {
            const ShadowGeometryChange& b = m_dynamicCasterBounds[i];
            int px0 = 0, px1 = -1, py0 = 0, py1 = -1;
            if (computeAABBPageRect(lv, b.min, b.max, px0, px1, py0, py1))
                rects[i] = glm::ivec4(px0, py0, px1, py1);
            else
                rects[i] = glm::ivec4(0, 0, -1, -1);   // 不在本层
        }
    }
}

void VirtualShadowMap::buildDirtyPageCommands() {
    PROFILE_SCOPE("vsm.buildDirtyPageCommands");

    m_pageCmds.clear();
    m_pageBases.clear();
    m_pageSectionIdx.clear();

    uint32_t drawCalls = 0;
    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        for (uint32_t pi : lv.dirty) {
            const std::vector<uint32_t>& bucket = lv.buckets[lv.requested[pi]];
            if (bucket.empty()) continue;   // 脏页但无方块 caster：只需清空

            PageRange range;
#ifdef IMC_BAKED_SECTION_MESH
            range.offset = (uint32_t)m_pageSectionIdx.size();
            m_pageSectionIdx.insert(m_pageSectionIdx.end(), bucket.begin(), bucket.end());
            drawCalls += (uint32_t)bucket.size();
#else
            range.offset = (uint32_t)m_pageCmds.size();
            for (uint32_t idx : bucket) {
                const ShadowCasterSection& c = m_casters[idx];
                DrawElementsIndirectCommand cmd{};
                cmd.count = 6;
                cmd.instanceCount = c.count;
                cmd.firstIndex = 0;
                cmd.baseVertex = 0;
                cmd.baseInstance = c.baseInstance;
                m_pageCmds.push_back(cmd);
                m_pageBases.push_back(glm::vec4(c.origin, 0.0f));
            }
            drawCalls += 1;
#endif
            range.count = (uint32_t)bucket.size();
            lv.ranges[pi] = range;
        }
    }
    m_stats.drawCalls = drawCalls;
}

void VirtualShadowMap::uploadPerPageBuffers() {
#ifndef IMC_BAKED_SECTION_MESH
    if (!m_pageCmds.empty()) {
        const GLsizeiptr cmdBytes = (GLsizeiptr)(m_pageCmds.size() * sizeof(DrawElementsIndirectCommand));
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, m_cmdBuffer);
        glBufferData(GL_DRAW_INDIRECT_BUFFER, cmdBytes, nullptr, GL_DYNAMIC_DRAW);
        glBufferSubData(GL_DRAW_INDIRECT_BUFFER, 0, cmdBytes, m_pageCmds.data());
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    }
    if (!m_pageBases.empty()) {
        const GLsizeiptr baseBytes = (GLsizeiptr)(m_pageBases.size() * sizeof(glm::vec4));
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_baseSSBO);
        glBufferData(GL_SHADER_STORAGE_BUFFER, baseBytes, nullptr, GL_DYNAMIC_DRAW);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, baseBytes, m_pageBases.data());
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }
#endif
}

void VirtualShadowMap::renderPages(const ChunkRenderer& cr, BlockRenderer& blockRenderer) {
    bool anyDirty = false;
    for (int L = 0; L < m_levelCount && !anyDirty; ++L)
        anyDirty = !m_levels[L].dirty.empty();
    if (!anyDirty) return;

    const GLboolean depthTestIn = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean cullIn      = glIsEnabled(GL_CULL_FACE);
    const GLboolean scissorIn   = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean depthMaskIn = GL_TRUE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMaskIn);
    GLint depthFuncIn = GL_LESS, cullModeIn = GL_BACK, frontFaceIn = GL_CCW;
    glGetIntegerv(GL_DEPTH_FUNC, &depthFuncIn);
    glGetIntegerv(GL_CULL_FACE_MODE, &cullModeIn);
    glGetIntegerv(GL_FRONT_FACE, &frontFaceIn);
    GLint viewportIn[4] = { 0, 0, 1, 1 };
    GLint scissorBoxIn[4] = { 0, 0, 1, 1 };
    glGetIntegerv(GL_VIEWPORT, viewportIn);
    glGetIntegerv(GL_SCISSOR_BOX, scissorBoxIn);

    const int poolSize = m_poolRows * m_pageTexels;
    glBindFramebuffer(GL_FRAMEBUFFER, m_poolFBO);
    glViewport(0, 0, poolSize, poolSize);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_LESS);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    glFrontFace(GL_CCW);
    glEnable(GL_SCISSOR_TEST);

#ifndef IMC_BAKED_SECTION_MESH
    if (!m_pageCmds.empty()) {
        blockRenderer.bindArenaVBO(cr.getArenaVBO());
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, m_baseSSBO);
        if (ChunkRenderer::kUseGpuFrustumCulling)
            glMemoryBarrier(GL_COMMAND_BARRIER_BIT);
    }
#endif

    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        const float halfExtent = lv.extent * 0.5f;

        for (uint32_t pi : lv.dirty) {
            const uint32_t page = lv.requested[pi];
            const int32_t phys = lv.vToPhys[page];
            if (phys < 0) continue;

            const int physX = (int)phys % m_poolRows;
            const int physY = (int)phys / m_poolRows;
            const int vx = physX * m_pageTexels;
            const int vy = physY * m_pageTexels;
            glViewport(vx, vy, m_pageTexels, m_pageTexels);
            glScissor (vx, vy, m_pageTexels, m_pageTexels);
            glClear(GL_DEPTH_BUFFER_BIT);

            const int px = (int)page % m_pagesPerAxis;
            const int py = (int)page / m_pagesPerAxis;
            const float x0 = -halfExtent + px * lv.pageWorld;
            const float y0 = -halfExtent + py * lv.pageWorld;
            glm::mat4 pageProj = glm::ortho(x0, x0 + lv.pageWorld,
                                            y0, y0 + lv.pageWorld,
                                            0.0f, lv.depthRange);
            glm::mat4 pageVP = pageProj * lv.lightView;

            const PageRange& range = lv.ranges[pi];
            if (range.count > 0) {
#ifdef IMC_BAKED_SECTION_MESH
                m_scratchSections.clear();
                for (uint32_t k = 0; k < range.count; ++k) {
                    const uint32_t idx = m_pageSectionIdx[range.offset + k];
                    if (idx < m_casters.size() && m_casters[idx].section)
                        m_scratchSections.push_back(m_casters[idx].section);
                }
                if (!m_scratchSections.empty())
                    blockRenderer.renderBakedDepth(m_scratchSections, pageVP);
#else
                m_depthShader.use();
                m_depthShader.setInt("uSectionBaseOffset", (int)range.offset);
                blockRenderer.renderDepthRangeWithShader(
                    m_depthShader, m_cmdBuffer, (int)range.offset, (int)range.count, pageVP);
#endif
            }

            // 动态 caster：只在本页有投影时绘制，且只画与本页光空间足迹相交的模型。
            // lv.dynamic[page] 由 markDynamicPagesForAABB 置位（本帧有玩家 AABB 覆盖该页）；
            // 再按预计算的页矩形筛掉同层内相距很远、与本页无关的玩家。
            // 上一帧位置所在页只被 invalidatePagesForAABB 标脏（不置 dynamic），
            // 因此这里不会把当前模型画到旧位置页——那些页只需清回“无遮挡”。
            if (m_extraCasterDraw && lv.dynamic[page]) {
                const std::vector<glm::ivec4>& rects = m_dynCasterRects[L];
                m_dynamicDrawScratch.clear();
                for (uint32_t ci = 0; ci < (uint32_t)rects.size(); ++ci) {
                    const glm::ivec4& r = rects[ci];
                    if (r.z < r.x) continue;                 // 该 caster 不在本层
                    if (px < r.x || px > r.z || py < r.y || py > r.w) continue;
                    m_dynamicDrawScratch.push_back(ci);
                }
                if (!m_dynamicDrawScratch.empty()) {
                    m_extraCasterDraw(pageVP, m_dynamicDrawScratch.data(),
                                      (int)m_dynamicDrawScratch.size());
                }
            }

            lv.valid[page] = 1;
            m_tableNeedsUpload = true;   // 内容已更新，渲染后上传页表
        }
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(viewportIn[0], viewportIn[1], viewportIn[2], viewportIn[3]);
    if (scissorIn) {
        glEnable(GL_SCISSOR_TEST);
        glScissor(scissorBoxIn[0], scissorBoxIn[1], scissorBoxIn[2], scissorBoxIn[3]);
    } else {
        glDisable(GL_SCISSOR_TEST);
    }
    glDepthFunc(depthFuncIn);
    glCullFace(cullModeIn);
    glFrontFace(frontFaceIn);
    glDepthMask(depthMaskIn);
    if (cullIn) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    if (depthTestIn) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
}

// ─────────────────────────────────────────────────────────────
// 每帧
// ─────────────────────────────────────────────────────────────

void VirtualShadowMap::setExtraShadowCasters(ExtraCasterDrawFn fn,
                                             const std::vector<ShadowGeometryChange>& bounds) {
    m_extraCasterDraw = std::move(fn);
    m_dynamicCasterBounds = bounds;
}

void VirtualShadowMap::render(const ChunkRenderer& cr, BlockRenderer& blockRenderer,
                              const glm::vec3& camPos,
                              const glm::mat4& view, const glm::mat4& proj,
                              const glm::mat4& jitteredProj, GLuint gDepth, GLuint gNormal,
                              int screenWidth, int screenHeight,
                              const glm::vec3& lightDir, float sunIntensity) {
    PROFILE_SCOPE("vsm.render");
    if (!ensureResources()) return;

    const RuntimeConfig& rc = RuntimeConfig::get();
    const glm::vec3 L = glm::normalize(lightDir);

    updateLevelMatrices(camPos, L); //TODO

    if (sunIntensity <= 0.001f) {
        m_stats = Stats{};
        for (int i = 0; i < m_levelCount; ++i) m_levels[i].stats = Stats{};
        return;
    }

    // 几何增量失效
    bool changesEmpty = false;
    {
        std::vector<ShadowGeometryChange> changes;
        bool fullInvalidate = false;
        cr.consumeShadowGeometryChanges(changes, fullInvalidate);
        changesEmpty = changes.empty() && !fullInvalidate;

        if (!rc.vsmPageCache || fullInvalidate || changes.size() > 256) {//TODO 去掉这里及其他地方的vsmPageCache，绘制作为调试宏使用
            resetPageCache();
        } else {
            for (const ShadowGeometryChange& ch : changes)
                invalidatePagesForAABB(ch.min, ch.max);
        }
    }

    // 动态 caster（玩家）AABB 是否与上帧完全一致 TODO 这个似乎不需要也不准确，因为不能表述玩家动画变化
    bool dynSame = m_dynamicCasterBounds.size() == m_prevDynBounds.size();
    if (dynSame) {
        for (size_t i = 0; i < m_dynamicCasterBounds.size(); ++i) {
            const ShadowGeometryChange& a = m_dynamicCasterBounds[i];
            const ShadowGeometryChange& b = m_prevDynBounds[i];
            if (a.min != b.min || a.max != b.max) { dynSame = false; break; }
        }
    }

    // 静态帧早退：相机 / 太阳 / 几何 / 动态 caster 全未变，且无待上传页表 →
    // 页表纹理与物理池仍是有效内容，跳过整帧页管理。可见度 pass 由调用方照常执行。
    // 有动态 caster 时才需要周期性完整刷新（防挥手等局部动画阴影冻结）；
    // 无动态 caster 的静态场景可无限期早退，避免每 N 帧一次 16ms 刷新尖峰。
    const int maxStaticSkip = m_dynamicCasterBounds.empty() ? 1000000000 : 60;
    const bool inputStatic = m_staticFrameValid && rc.vsmPageCache 
        && changesEmpty && dynSame && !m_tableNeedsUpload
        && m_staticSkipFrames < maxStaticSkip
        && glm::distance(camPos, m_lastCamPos) < 1e-6f
        && glm::dot(L, m_lastLightDir) > 0.999999f;
    if (inputStatic) {
        // 丢弃在途 GPU 标记，避免恢复时消费到过期基页的标记。
        discardPendingMarks();
        ++m_staticSkipFrames;
        return;
    }

    // 动态 caster（玩家）：每层强制标脏其覆盖页。
    // 先失效“上一帧位置”覆盖的页（只清内容、不置 dynamic）：玩家瞬移/高速移动后，
    // 旧位置的阴影不能冻结在地面上。旧页没有当前模型，renderPages 不会在那里画人，
    // 只会把它清回“无遮挡”（见 lv.dynamic 的用法）。
    for (int Lv = 0; Lv < m_levelCount; ++Lv)
        std::fill(m_levels[Lv].dynamic.begin(), m_levels[Lv].dynamic.end(), (uint8_t)0);
    for (const ShadowGeometryChange& b : m_prevDynBounds)
        invalidatePagesForAABB(b.min, b.max);
    for (const ShadowGeometryChange& b : m_dynamicCasterBounds)
        markDynamicPagesForAABB(b.min, b.max);
    buildDynamicCasterRects();

    ++m_frameCounter;

    // M1 视锥页数统计（每层用自身 coverage 截断）TODO 后续删除，或作为调试宏保留
    m_stats.pagesFrustum = 0;
    for (int Lv = 0; Lv < m_levelCount; ++Lv) {
        int px0, px1, py0, py1;
        if (computeFrustumPageRect(m_levels[Lv], view, proj, m_levels[Lv].extent * 0.5f,
                                   px0, px1, py0, py1)) {
            m_stats.pagesFrustum += (uint32_t)((px1 - px0 + 1) * (py1 - py0 + 1));
        }
    }

    // 选页：GPU 标记（异步，延迟一帧）或 CPU 视锥回退
    const bool useGpuMark = rc.vsmGpuMark && m_markShader.programID != 0;
    bool consumed = false;
    if (useGpuMark) {
        const glm::mat4 invViewProj = glm::inverse(jitteredProj * view);
        dispatchPageMark(gDepth, gNormal, invViewProj,
                         screenWidth, screenHeight, camPos, L);
        consumed = consumePageMark();
    } else {
        discardPendingMarks();
    }
    if (!consumed) selectPagesFrustumAll(view, proj);
    sortRequestedPagesByDistance(camPos);

    // 只有存在未映射/无效请求页的层才需要 caster 分桶；静态命中帧完全跳过。
    bool levelNeedsWork[kMaxLevels] = {};
    bool anyNeedsWork = false;
    for (int L = 0; L < m_levelCount; ++L) {
        LevelState& lv = m_levels[L];
        for (uint32_t page : lv.requested) {
            if (lv.vToPhys[page] < 0 || !lv.valid[page]) {
                levelNeedsWork[L] = true;
                anyNeedsWork = true;
                break;
            }
        }
    }
    if (anyNeedsWork) {
        PROFILE_SCOPE("vsm.collectCasters");
        cr.collectShadowCasterSections(m_casters);
    } else {
        m_casters.clear();
    }
    buildPageBuckets(levelNeedsWork); // 需要更新的静态cast按页分桶
    updatePageCache();                // 更新页表、dirty、free
    buildDirtyPageCommands();         // 构建脏页绘制命令
    uploadPerPageBuffers();           // 上传m_pageCmds及m_pageBases

    {
        PROFILE_SCOPE("vsm.renderPages");
        renderPages(cr, blockRenderer);
    }

    // 必须在页渲染之后：valid 位要反映本帧内容是否已重画
    uploadPageTable();

    Profiler::addCounter("vsm.pagesFrustum",   (int64_t)m_stats.pagesFrustum);
    Profiler::addCounter("vsm.pagesRequested", (int64_t)m_stats.pagesRequested);
    Profiler::addCounter("vsm.pagesReused",    (int64_t)m_stats.pagesReused);
    Profiler::addCounter("vsm.pagesAllocated", (int64_t)m_stats.pagesAllocated);
    Profiler::addCounter("vsm.pagesEvicted",   (int64_t)m_stats.pagesEvicted);
    Profiler::addCounter("vsm.pagesRendered",  (int64_t)m_stats.pagesRendered);
    Profiler::addCounter("vsm.poolUsed",       (int64_t)m_stats.poolUsed);
    Profiler::addCounter("vsm.overflowPages",  (int64_t)m_stats.overflowPages);
    Profiler::addCounter("vsm.drawCalls",      (int64_t)m_stats.drawCalls);

    // 记录本帧输入，供下一帧判断能否静态早退。
    m_lastCamPos    = camPos;
    m_lastLightDir  = L;
    m_prevDynBounds = m_dynamicCasterBounds;
    m_staticFrameValid = true;
    m_staticSkipFrames = 0;
}

void VirtualShadowMap::visibilityPass(GLuint gDepth, GLuint gNormal, GLuint blueNoiseTex,
                                      int blueNoiseSize, unsigned frameIndex,
                                      const glm::vec3& lightDir, float sunIntensity,
                                      const glm::vec3& viewPos,
                                      const glm::mat4& view, const glm::mat4& proj,
                                      GLuint outFBO, int screenWidth, int screenHeight,
                                      GLuint quadVAO) {
    glBindFramebuffer(GL_FRAMEBUFFER, outFBO);
    glViewport(0, 0, screenWidth, screenHeight);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_DEPTH_TEST);

    m_visibilityShader.use();

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, gDepth);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, gNormal);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, m_poolTex);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_pageTable);
    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D, blueNoiseTex);
    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_requestTex);

    m_visibilityShader.setInt("gDepth", 0);
    m_visibilityShader.setInt("gNormal", 1);
    m_visibilityShader.setInt("vsmPool", 2);
    m_visibilityShader.setInt("vsmPageTable", 3);
    m_visibilityShader.setInt("blueNoiseTex", 4);
    m_visibilityShader.setInt("vsmPageRequest", 5);

    m_visibilityShader.setMat4("invProjection", glm::inverse(proj));
    m_visibilityShader.setMat4("invView", glm::inverse(view));
    m_visibilityShader.setVec3("sunShineDir", lightDir);
    m_visibilityShader.setFloat("sunShineIntensity", sunIntensity);
    m_visibilityShader.setVec3("uViewPos", viewPos);

    glm::mat4 mats[kMaxLevels];
    float pageWorld[kMaxLevels] = {};
    float depthRange[kMaxLevels] = {};
    float texelWorld[kMaxLevels] = {};
    float farArr[kMaxLevels] = {};
    for (int i = 0; i < m_levelCount; ++i) {
        mats[i]        = m_levels[i].levelVP;
        pageWorld[i]   = m_levels[i].pageWorld;
        depthRange[i]  = m_levels[i].depthRange;
        texelWorld[i]  = m_levels[i].texelWorld;
        farArr[i]      = m_levels[i].farDistance;
    }
    const GLint locVP = glGetUniformLocation(m_visibilityShader.programID, "vsmLevelVP");
    if (locVP >= 0) glUniformMatrix4fv(locVP, m_levelCount, GL_FALSE, &mats[0][0][0]);
    const GLint locPW = glGetUniformLocation(m_visibilityShader.programID, "vsmLevelPageWorld");
    if (locPW >= 0) glUniform1fv(locPW, m_levelCount, pageWorld);
    const GLint locDR = glGetUniformLocation(m_visibilityShader.programID, "vsmLevelDepthRange");
    if (locDR >= 0) glUniform1fv(locDR, m_levelCount, depthRange);
    const GLint locTW = glGetUniformLocation(m_visibilityShader.programID, "vsmLevelTexelWorld");
    if (locTW >= 0) glUniform1fv(locTW, m_levelCount, texelWorld);
    const GLint locFar = glGetUniformLocation(m_visibilityShader.programID, "vsmLevelFar");
    if (locFar >= 0) glUniform1fv(locFar, m_levelCount, farArr);

    m_visibilityShader.setInt("vsmLevelCount", m_levelCount);
    m_visibilityShader.setFloat("vsmBlendBand", m_blendBand);
    m_visibilityShader.setInt("vsmPagesPerAxis", m_pagesPerAxis);
    m_visibilityShader.setInt("vsmPageTexels", m_pageTexels);
    // 池纹理纹素 → 归一化坐标的倒数边长（硬件双线性 PCF 用）
    {
        const float poolSize = float(std::max(1, m_poolRows * m_pageTexels));
        m_visibilityShader.setVec2("vsmPoolInvSize", glm::vec2(1.0f / poolSize));
    }
    m_visibilityShader.setFloat("vsmDepthBias", RuntimeConfig::get().vsmDepthBias);

    // PCSS 半影参数：与 CSM 的 shadow_light_size 语义对齐（世界尺寸），
    // blocker / filter 抽样数复用 CSM 的配置，保证两套阴影的软硬一致。
    m_visibilityShader.setFloat("vsmLightSizeWorld",
                                std::max(0.0f, RuntimeConfig::get().vsmLightSizeWorld));
    m_visibilityShader.setInt("vsmBlockerSamples",
                              std::max(1, RuntimeConfig::get().shadowBlockerSamples));
    m_visibilityShader.setInt("vsmFilterSamples",
                              std::max(1, RuntimeConfig::get().shadowFilterSamples));

    m_visibilityShader.setInt("blueNoiseSize", blueNoiseSize);
    m_visibilityShader.setInt("frameIndex", (int)frameIndex);
    m_visibilityShader.setInt("vsmDebugView", RuntimeConfig::get().vsmDebugView);

    glBindVertexArray(quadVAO);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);

    glEnable(GL_DEPTH_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

#if IMC_TEST_HARNESS
// ─────────────────────────────────────────────────────────────
// 自动化测试：导出 CPU 侧 VSM 状态。用于定位页缓存抖动、页表空洞、
// 层矩阵错误、池溢出等问题（与逐帧 stats 配合做时序分析）。
// ─────────────────────────────────────────────────────────────
bool VirtualShadowMap::dumpStateJson(const std::string& path) const {
    std::error_code ec;
    // path 为 UTF-8 字符串（来自 JSON），C++20 用 char8_t 字符串构造路径以正确转宽字符。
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

#endif // IMC_SHADOW_VSM
