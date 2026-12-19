#pragma once
#include "../../debug/TestHarnessConfig.h"
#if IMC_TEST_HARNESS
// ─────────────────────────────────────────────────────────────
// VSM 移植 · M0 测试台（见 G:/Data/DocsInternship/VSM/VSM-iMc-Port-Design.md §6-P0）
// 用途：提供可运行时增删/拖动的「点光源」与「发光物体」测试实体。M0 用于验证无阴影
//       点光照；M5 起复用同一批实体验证点光 VSM 阴影。球体代码生成，不依赖资产文件。
// 主要结构：TestLightKind（实体类型）、TestLight（实体数据）、TestLightScene（球体
//       VAO + 绘制 + 点光打包）、ShadowDebugContext（DebugUI 面板的轻量上下文）。
// 调用方：RenderSystem（前向 pass 绘制 / lightingPass 打包点光）、DebugUI（面板编辑）。
// ─────────────────────────────────────────────────────────────
#include "../ShadowConfig.h"
#include "../gl/GLCommon.h"
#include <glm/glm.hpp>
#include <cstdint>
#include <vector>

#include "../gl/Shader.h"

class RuntimeConfig;
class TestLightScene;

// 实体类型：两者都可以作为点光源进入延迟光照，区别只在视觉表现。
enum class TestLightKind : uint8_t {
    PointLight = 0,      // 真点光源：画半透明 gizmo 球（不写深度）
    EmissiveObject = 1,  // 发光测试物：画自发光球体（写深度）
};

struct TestLight {
    TestLightKind kind = TestLightKind::PointLight;
    bool  enabled      = true;
    glm::vec3 position { 0.0f };
    glm::vec3 color    { 1.0f };
    float radius       = 8.0f;    // 点光影响半径（米）
    float intensity    = 1.0f;
    float sphereRadius = 0.35f;   // 视觉球半径（发光物 / 点光 gizmo）
};

// DebugUI「Shadow / VSM」面板的轻量上下文：只持指针 + 展示用统计，不拥有任何资源。
// M0 统计恒为 0，M1 起由 VSM 模块每帧写入（页请求 / 页渲染 / 池占用 / 池溢出）。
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

class TestLightScene {
public:
    bool initialize();                       // 生成程序化 UV 球 VAO/VBO/EBO
    void shutdown();
    // 前向 pass 调用：先画自发光球（写深度），再画点光 gizmo（深度测试开、写入关）
    void drawEmissive(const glm::mat4& view, const glm::mat4& proj);

    std::vector<TestLight>&       lights()       { return m_lights; }
    const std::vector<TestLight>& lights() const { return m_lights; }

    // 供 deferred 光照使用：打包最多 4 个启用的点光，返回实际数量。
    int packPointLights(glm::vec3* outPos, glm::vec3* outColor,
                        float* outRadius, float* outIntensity) const;

    // 首次进入世界时，把默认发光球放到玩家前方 6 m、离地 3 m 处。
    void placeDefaultLight(const glm::vec3& eyePos, const glm::vec3& forward);

    // 面板「Add」用：在 pos 处创建一个实体。
    void addLight(TestLightKind kind, const glm::vec3& pos);

private:
    void buildSphere();

    std::vector<TestLight> m_lights;
    GLuint m_sphereVAO = 0, m_sphereVBO = 0, m_sphereEBO = 0;
    GLuint m_sphereIndexCount = 0;
    bool   m_defaultPlaced = false;

    Shader m_shader{ {
        { GL_VERTEX_SHADER,   "shader/test_light.vert" },
        { GL_FRAGMENT_SHADER, "shader/test_light.frag" }
    } };
};
#endif // IMC_TEST_HARNESS
