#pragma once
// ─────────────────────────────────────────────────────────────
// ShadowDebugContext：DebugUI「Shadow / VSM」面板与自动化测试台共用的轻量上下文。
// 只持指针 + 展示用统计，不拥有任何 GPU 资源、不依赖 GL/Vulkan 类型，因此
// GL 与 Vulkan 两个渲染后端都可以直接持有它并每帧写入 VSM 统计。
// ─────────────────────────────────────────────────────────────
#include "../../debug/TestHarnessConfig.h"
#include "../ShadowConfig.h"
#include <glm/glm.hpp>
#include <cstdint>

class RuntimeConfig;
class TestLightScene;

#if IMC_TEST_HARNESS
struct ShadowDebugContext {
    RuntimeConfig*  runtime    = nullptr;   // 运行时可调参数（shadow_mode / VSM 参数）
    TestLightScene* testLights = nullptr;   // 测试实体（增删改）
    glm::vec3 spawnPos { 0.0f, 64.0f, 0.0f }; // 面板「Add」实体出生点（每帧由相机前方更新）
    uint32_t pagesRequested = 0;
    uint32_t pagesFrustum   = 0;   // M1 CPU 视锥页数（M2 对比基准）
    uint32_t pagesReused    = 0;   // M3：缓存命中的页
    uint32_t pagesAllocated = 0;   // M3：本帧新分配页
    uint32_t pagesEvicted   = 0;   // M3：本帧回收页
    uint32_t pagesRendered  = 0;
    uint32_t poolUsed       = 0;
    uint32_t overflowPages  = 0;
    uint32_t drawCalls      = 0;   // 本帧 VSM 页渲染发出的 MDI/绘制次数
    float    cacheHitRate   = 0.0f;
    int      vsmLevelCount  = 0;   // M4：clipmap 层数
    int      vsmPagesPerAxis = 0;
    uint32_t levelRequested[IMC_VSM_MAX_LEVELS] = {};
    uint32_t levelReused[IMC_VSM_MAX_LEVELS] = {};
    uint32_t levelRendered[IMC_VSM_MAX_LEVELS] = {};
    bool vsmRebuildRequested = false;       // 「Rebuild VSM」按钮置脏（M1 起消费）
};
#endif
