#include "TestLights.h"
#if IMC_TEST_HARNESS
#include <glm/gtc/constants.hpp>
#include "../../collision/PhysicsConstants.h"
#include <cmath>
#include <cstddef>

namespace {
// 程序化 UV 球参数：32 经 × 16 纬（顶点数 (32+1)×(16+1)）
constexpr int kSphereSegments = 32;
constexpr int kSphereStacks   = 16;

struct SphereVertex {
    glm::vec3 position;
    glm::vec3 normal;
};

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

bool TestLightScene::initialize() {
    if (!m_shader) {
        m_shader = std::make_unique<Shader>(
            std::initializer_list<std::pair<GLenum, const char*>>{
                { GL_VERTEX_SHADER,   "shader/test_light.vert" },
                { GL_FRAGMENT_SHADER, "shader/test_light.frag" }
            });
    }
    buildSphere();
    initializeDataOnly();
    return m_sphereVAO != 0;
}

void TestLightScene::shutdown() {
    if (m_sphereEBO) { glDeleteBuffers(1, &m_sphereEBO); m_sphereEBO = 0; }
    if (m_sphereVBO) { glDeleteBuffers(1, &m_sphereVBO); m_sphereVBO = 0; }
    if (m_sphereVAO) { glDeleteVertexArrays(1, &m_sphereVAO); m_sphereVAO = 0; }
    m_sphereIndexCount = 0;
}

void TestLightScene::buildSphere() {
    std::vector<SphereVertex> vertices;
    std::vector<unsigned int> indices;
    vertices.reserve((kSphereSegments + 1) * (kSphereStacks + 1));

    const float PI = glm::pi<float>();
    for (int i = 0; i <= kSphereStacks; ++i) {
        // v: 0 = 北极(+Y)，1 = 南极(-Y)
        float v   = (float)i / (float)kSphereStacks;
        float phi = v * PI;
        for (int j = 0; j <= kSphereSegments; ++j) {
            float u     = (float)j / (float)kSphereSegments;
            float theta = u * 2.0f * PI;
            glm::vec3 n(std::sin(phi) * std::cos(theta),
                        std::cos(phi),
                        std::sin(phi) * std::sin(theta));
            vertices.push_back({ n, n });
        }
    }

    for (int i = 0; i < kSphereStacks; ++i) {
        for (int j = 0; j < kSphereSegments; ++j) {
            unsigned int a = (unsigned int)(i * (kSphereSegments + 1) + j);
            unsigned int b = a + (unsigned int)(kSphereSegments + 1);
            indices.push_back(a);
            indices.push_back(b);
            indices.push_back(a + 1);
            indices.push_back(a + 1);
            indices.push_back(b);
            indices.push_back(b + 1);
        }
    }

    glGenVertexArrays(1, &m_sphereVAO);
    glGenBuffers(1, &m_sphereVBO);
    glGenBuffers(1, &m_sphereEBO);

    glBindVertexArray(m_sphereVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_sphereVBO);
    glBufferData(GL_ARRAY_BUFFER, vertices.size() * sizeof(SphereVertex),
                 vertices.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_sphereEBO);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, indices.size() * sizeof(unsigned int),
                 indices.data(), GL_STATIC_DRAW);

    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(SphereVertex),
                          (void*)offsetof(SphereVertex, position));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(SphereVertex),
                          (void*)offsetof(SphereVertex, normal));

    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

    m_sphereIndexCount = (GLuint)indices.size();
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

void TestLightScene::drawEmissive(const glm::mat4& view, const glm::mat4& proj) {
    if (m_sphereIndexCount == 0 || m_lights.empty()) return;

    const GLboolean depthTestIn  = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean cullIn       = glIsEnabled(GL_CULL_FACE);
    const GLboolean blendIn      = glIsEnabled(GL_BLEND);
    GLboolean depthMaskIn = GL_TRUE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMaskIn);
    GLint blendSrcIn = GL_ONE, blendDstIn = GL_ZERO;
    glGetIntegerv(GL_BLEND_SRC_RGB, &blendSrcIn);
    glGetIntegerv(GL_BLEND_DST_RGB, &blendDstIn);

    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDisable(GL_CULL_FACE);       // 球体正反面都画（gizmo 半透明时更自然）
    glDisable(GL_BLEND);

    m_shader->use();
    m_shader->setMat4("view", view);
    m_shader->setMat4("projection", proj);
    // 相机世界位置由 view 的逆矩阵还原（不需要额外参数）
    glm::vec3 viewPos = glm::vec3(glm::inverse(view)[3]);
    m_shader->setVec3("uViewPos", viewPos);
    m_shader->setInt("uKind", 0);   // 0 = 自发光球

    glBindVertexArray(m_sphereVAO);

    // 1) 自发光物体：不透明、写深度
    for (const TestLight& l : m_lights) {
        if (!l.enabled || l.kind != TestLightKind::EmissiveObject) continue;
        glm::mat4 model(1.0f);
        model = glm::translate(model, l.position);
        model = glm::scale(model, glm::vec3(l.sphereRadius));
        m_shader->setMat4("model", model);
        m_shader->setVec3("uColor", l.color);
        m_shader->setFloat("uIntensity", l.intensity);
        glDrawElements(GL_TRIANGLES, (GLsizei)m_sphereIndexCount, GL_UNSIGNED_INT, 0);
    }

    // 2) 点光 gizmo：深度测试开、深度写入关、半透明
    glDepthMask(GL_FALSE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    m_shader->setInt("uKind", 1);   // 1 = 半透明 gizmo
    for (const TestLight& l : m_lights) {
        if (!l.enabled || l.kind != TestLightKind::PointLight) continue;
        glm::mat4 model(1.0f);
        model = glm::translate(model, l.position);
        model = glm::scale(model, glm::vec3(l.sphereRadius));
        m_shader->setMat4("model", model);
        m_shader->setVec3("uColor", l.color);
        m_shader->setFloat("uIntensity", l.intensity);
        glDrawElements(GL_TRIANGLES, (GLsizei)m_sphereIndexCount, GL_UNSIGNED_INT, 0);
    }

    glBindVertexArray(0);

    // ── 恢复进入时状态 ──
    glDepthMask(depthMaskIn);
    if (blendIn) {
        glEnable(GL_BLEND);
        glBlendFunc((GLenum)blendSrcIn, (GLenum)blendDstIn);
    } else {
        glDisable(GL_BLEND);
    }
    if (cullIn) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    if (depthTestIn) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
}
#endif // IMC_TEST_HARNESS
