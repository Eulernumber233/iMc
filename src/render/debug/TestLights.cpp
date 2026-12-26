#include "TestLights.h"
#if IMC_TEST_HARNESS
#include "../../collision/PhysicsConstants.h"

namespace {
// 眼睛到脚底的高度差（m）：碰撞箱中心 0.9 + 相机偏移 0.22 = 1.12。
// 用于把默认发光球放在「离地 3 m」处（玩家眼高是相对脚底的）。
float eyeHeightAboveFeet() {
    return PhysicsConstants::PLAYER_HEIGHT_STANDING * 0.5f
         + PhysicsConstants::CAMERA_OFFSET_Y_STANDING;
}
} // namespace

bool TestLightScene::initializeDataOnly() {
    // 默认场景：一个发光球（位置在首次渲染时由 placeDefaultLight 摆到玩家前方）。
    if (m_lights.empty()) {
        TestLight l;
        l.kind         = TestLightKind::EmissiveObject;
        l.enabled      = true;
        l.position     = glm::vec3(0.0f, 64.0f, 0.0f);
        l.color        = glm::vec3(1.0f, 0.82f, 0.55f);   // 暖白
        l.radius       = 8.0f;
        l.intensity    = 1.0f;
        l.sphereRadius = 0.35f;
        m_lights.push_back(l);
    }
    m_defaultPlaced = false;
    return true;
}

void TestLightScene::placeDefaultLight(const glm::vec3& eyePos, const glm::vec3& forward) {
    if (m_defaultPlaced || m_lights.empty()) return;
    m_defaultPlaced = true;

    // 前方 6 m（水平方向，避免俯仰导致球埋进地里）
    glm::vec3 fwd(forward.x, 0.0f, forward.z);
    if (glm::dot(fwd, fwd) < 1e-6f) fwd = glm::vec3(0.0f, 0.0f, -1.0f);
    fwd = glm::normalize(fwd);

    // 离地 3 m：地面 = 眼睛 - 眼高
    float groundY = eyePos.y - eyeHeightAboveFeet();
    m_lights[0].position = eyePos + fwd * 6.0f;
    m_lights[0].position.y = groundY + 3.0f;
}

void TestLightScene::addLight(TestLightKind kind, const glm::vec3& pos) {
    TestLight l;
    l.kind         = kind;
    l.enabled      = true;
    l.position     = pos;
    l.color        = (kind == TestLightKind::PointLight)
                   ? glm::vec3(0.45f, 0.75f, 1.0f)   // 点光 gizmo 偏冷色，便于区分
                   : glm::vec3(1.0f, 0.82f, 0.55f);
    l.radius       = 8.0f;
    l.intensity    = 1.0f;
    l.sphereRadius = 0.35f;
    m_lights.push_back(l);
}

int TestLightScene::packPointLights(glm::vec3* outPos, glm::vec3* outColor,
                                    float* outRadius, float* outIntensity) const {
    int n = 0;
    for (const TestLight& l : m_lights) {
        if (!l.enabled) continue;
        if (n >= IMC_MAX_POINT_LIGHTS) break;   // 上限与 deferred_lighting.frag 共用
        outPos[n]       = l.position;
        outColor[n]     = l.color;
        outRadius[n]    = l.radius;
        outIntensity[n] = l.intensity;
        ++n;
    }
    return n;
}
#endif // IMC_TEST_HARNESS
