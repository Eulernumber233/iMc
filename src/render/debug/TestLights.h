#pragma once
#include "../../debug/TestHarnessConfig.h"
#if IMC_TEST_HARNESS
// ─────────────────────────────────────────────────────────────
// VSM 移植 · M0 测试台（纯数据层）
// 用途：提供可运行时增删/拖动的「点光源」与「发光物体」测试实体数据。
// 渲染由 Vulkan 正向渲染器（VkForwardRenderer：程序化球体 + 光源着色器）和
// 延迟光照 UBO 点光数组消费；本类不再持有任何图形 API 资源。
// ─────────────────────────────────────────────────────────────
#include "../ShadowConfig.h"
#include "ShadowDebugContext.h"
#include <glm/glm.hpp>
#include <cstdint>
#include <vector>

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

class TestLightScene {
public:
    // 初始化数据层（默认实体列表），不创建任何 GPU 资源。
    bool initializeDataOnly();

    std::vector<TestLight>&       lights()       { return m_lights; }
    const std::vector<TestLight>& lights() const { return m_lights; }

    // 供延迟光照使用：打包最多 4 个启用的点光，返回实际数量。
    int packPointLights(glm::vec3* outPos, glm::vec3* outColor,
                        float* outRadius, float* outIntensity) const;

    // 首次进入世界时，把默认发光球放到玩家前方 6 m、离地 3 m 处。
    void placeDefaultLight(const glm::vec3& eyePos, const glm::vec3& forward);

    // 面板「Add」用：在 pos 处创建一个实体。
    void addLight(TestLightKind kind, const glm::vec3& pos);

private:
    std::vector<TestLight> m_lights;
    bool m_defaultPlaced = false;
};
#endif // IMC_TEST_HARNESS
