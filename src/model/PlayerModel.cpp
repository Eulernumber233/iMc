#include "PlayerModel.h"
#include <iostream>
#include <cmath>
#include <glm/gtc/constants.hpp>

// Minecraft 皮肤纹理尺寸
static constexpr float TEX_W = 64.0f;
static constexpr float TEX_H = 64.0f;

// 1 像素 = 1/16 方块大小
static constexpr float PIXEL_SCALE = 1.0f / 16.0f;

PlayerModel::PlayerModel() {}

PlayerModel::~PlayerModel() {}

bool PlayerModel::initialize() {
    // =====================================================
    // Minecraft Steve (wide) 模型几何定义
    // 所有尺寸单位：像素（1px = 1/16 方块）
    // 模型原点：脚底中心
    // =====================================================

    // 头 (Head): 8x8x8, UV 起点 (0, 0)
    createBoxPart(HEAD,
        glm::vec3(8, 8, 8),
        glm::vec2(0, 0),
        glm::vec3(0, 32, 0),
        glm::vec3(0, -4, 0));

    // 身体 (Body): 8x12x4, UV 起点 (16, 16)
    createBoxPart(BODY,
        glm::vec3(8, 12, 4),
        glm::vec2(16, 16),
        glm::vec3(0, 24, 0),
        glm::vec3(0, 0, 0));

    // 右臂 (Right Arm): 4x12x4, UV 起点 (40, 16)
    createBoxPart(RIGHT_ARM,
        glm::vec3(4, 12, 4),
        glm::vec2(40, 16),
        glm::vec3(-6, 24, 0),
        glm::vec3(0, -2, 0));

    // 左臂 (Left Arm): 4x12x4, UV 起点 (32, 48)
    createBoxPart(LEFT_ARM,
        glm::vec3(4, 12, 4),
        glm::vec2(32, 48),
        glm::vec3(6, 24, 0),
        glm::vec3(0, -2, 0));

    // 右腿 (Right Leg): 4x12x4, UV 起点 (0, 16)
    createBoxPart(RIGHT_LEG,
        glm::vec3(4, 12, 4),
        glm::vec2(0, 16),
        glm::vec3(-2, 12, 0),
        glm::vec3(0, 0, 0));

    // 左腿 (Left Leg): 4x12x4, UV 起点 (16, 48)
    createBoxPart(LEFT_LEG,
        glm::vec3(4, 12, 4),
        glm::vec2(16, 48),
        glm::vec3(2, 12, 0),
        glm::vec3(0, 0, 0));

    std::cout << "PlayerModel initialized successfully!" << std::endl;
    return true;
}

void PlayerModel::createBoxPart(Part part, glm::vec3 size,
                                 glm::vec2 uvOrigin, glm::vec3 origin, glm::vec3 pivot) {
    float W = size.x;  // 宽度（X轴）
    float H = size.y;  // 高度（Y轴）
    float D = size.z;  // 深度（Z轴）

    float hw = W * 0.5f * PIXEL_SCALE;
    float hh = H * PIXEL_SCALE;
    float hd = D * 0.5f * PIXEL_SCALE;

    float x0 = -hw, x1 = hw;
    float y0 = -hh, y1 = 0.0f;
    float z0 = -hd, z1 = hd;

    float u0 = uvOrigin.x;
    float v0 = uvOrigin.y;

    std::vector<Vertex> vertices;
    std::vector<unsigned int> indices;

    // Right face (+X)
    addFace(vertices, indices,
        glm::vec3(x1, y0, z1), glm::vec3(x1, y0, z0),
        glm::vec3(x1, y1, z0), glm::vec3(x1, y1, z1),
        glm::vec3(1, 0, 0),
        (u0 + D) / TEX_W, (v0 + D) / TEX_H,
        u0 / TEX_W, (v0 + D + H) / TEX_H);

    // Left face (-X)
    addFace(vertices, indices,
        glm::vec3(x0, y0, z0), glm::vec3(x0, y0, z1),
        glm::vec3(x0, y1, z1), glm::vec3(x0, y1, z0),
        glm::vec3(-1, 0, 0),
        (u0 + D + W + D) / TEX_W, (v0 + D) / TEX_H,
        (u0 + D + W) / TEX_W, (v0 + D + H) / TEX_H);

    // Front face (+Z)
    addFace(vertices, indices,
        glm::vec3(x0, y0, z1), glm::vec3(x1, y0, z1),
        glm::vec3(x1, y1, z1), glm::vec3(x0, y1, z1),
        glm::vec3(0, 0, 1),
        (u0 + D) / TEX_W, (v0 + D) / TEX_H,
        (u0 + D + W) / TEX_W, (v0 + D + H) / TEX_H);

    // Back face (-Z)
    addFace(vertices, indices,
        glm::vec3(x1, y0, z0), glm::vec3(x0, y0, z0),
        glm::vec3(x0, y1, z0), glm::vec3(x1, y1, z0),
        glm::vec3(0, 0, -1),
        (u0 + D + W + D) / TEX_W, (v0 + D) / TEX_H,
        (u0 + 2 * D + 2 * W) / TEX_W, (v0 + D + H) / TEX_H);

    // Top face (+Y)
    addFace(vertices, indices,
        glm::vec3(x0, y1, z1), glm::vec3(x1, y1, z1),
        glm::vec3(x1, y1, z0), glm::vec3(x0, y1, z0),
        glm::vec3(0, 1, 0),
        (u0 + D) / TEX_W, v0 / TEX_H,
        (u0 + D + W) / TEX_W, (v0 + D) / TEX_H);

    // Bottom face (-Y)
    addFace(vertices, indices,
        glm::vec3(x0, y0, z0), glm::vec3(x1, y0, z0),
        glm::vec3(x1, y0, z1), glm::vec3(x0, y0, z1),
        glm::vec3(0, -1, 0),
        (u0 + D + W) / TEX_W, (v0 + D) / TEX_H,
        (u0 + D + 2 * W) / TEX_W, v0 / TEX_H);

    m_parts[part].origin = origin * PIXEL_SCALE;
    m_parts[part].pivot = pivot * PIXEL_SCALE;
    m_parts[part].vertices = std::move(vertices);
    m_parts[part].indices = std::move(indices);
}

void PlayerModel::addFace(std::vector<Vertex>& vertices, std::vector<unsigned int>& indices,
                           const glm::vec3& p0, const glm::vec3& p1,
                           const glm::vec3& p2, const glm::vec3& p3,
                           const glm::vec3& normal,
                           float u0, float v0, float u1, float v1) {
    unsigned int base = static_cast<unsigned int>(vertices.size());

    glm::vec3 edge1 = p1 - p0;
    glm::vec3 edge2 = p2 - p0;
    glm::vec2 deltaUV1 = glm::vec2(u1 - u0, 0.0f);
    glm::vec2 deltaUV2 = glm::vec2(u1 - u0, v1 - v0);

    float det = deltaUV1.x * deltaUV2.y - deltaUV2.x * deltaUV1.y;
    glm::vec3 tangent(1, 0, 0), bitangent(0, 1, 0);
    if (fabs(det) > 1e-6f) {
        float invDet = 1.0f / det;
        tangent = glm::normalize(invDet * (deltaUV2.y * edge1 - deltaUV1.y * edge2));
        bitangent = glm::normalize(invDet * (-deltaUV2.x * edge1 + deltaUV1.x * edge2));
    }

    vertices.push_back({p0, normal, glm::vec2(u0, v1), tangent, bitangent});
    vertices.push_back({p1, normal, glm::vec2(u1, v1), tangent, bitangent});
    vertices.push_back({p2, normal, glm::vec2(u1, v0), tangent, bitangent});
    vertices.push_back({p3, normal, glm::vec2(u0, v0), tangent, bitangent});

    indices.push_back(base + 0);
    indices.push_back(base + 1);
    indices.push_back(base + 2);
    indices.push_back(base + 0);
    indices.push_back(base + 2);
    indices.push_back(base + 3);
}

PlayerModel::HandSwing PlayerModel::advanceHandSwing(bool leftMousePressed, float deltaTime) {
    const FirstPersonHandConfig& c = handConfig;
    if (leftMousePressed && !m_handSwinging) {
        m_handSwinging = true;
        m_handSwingProgress = 0.0f;
    }
    HandSwing sw;
    if (m_handSwinging) {
        m_handSwingProgress += deltaTime / c.swingDuration;
        if (m_handSwingProgress >= 1.0f) {
            if (leftMousePressed) {
                m_handSwingProgress -= 1.0f;
            } else {
                m_handSwinging = false;
                m_handSwingProgress = 0.0f;
            }
        }
        if (m_handSwinging) {
            float p = m_handSwingProgress;
            float bump  = std::sin(p * glm::pi<float>());
            float front = std::sin(std::sqrt(p) * glm::pi<float>());
            sw.pitch = -bump  * glm::radians(c.swingPitchAmp);
            sw.roll  =  front * glm::radians(c.swingRollAmp);
            sw.lift  =  bump  * c.swingLift;
        }
    }
    return sw;
}

glm::mat4 PlayerModel::rightHandMatrix(const glm::vec3& worldPos, const PlayerPose& pose) const {
    glm::mat4 root = glm::mat4(1.0f);
    root = glm::translate(root, worldPos + pose.rootOffset);
    root = glm::rotate(root, pose.bodyYaw, glm::vec3(0, 1, 0));

    const glm::vec3 hipPivot = glm::vec3(0.0f, 12.0f / 16.0f, 0.0f);
    glm::mat4 bodyTilt = glm::mat4(1.0f);
    if (pose.bodyPitch != 0.0f) {
        bodyTilt = glm::translate(bodyTilt, hipPivot);
        bodyTilt = glm::rotate(bodyTilt, pose.bodyPitch, glm::vec3(1, 0, 0));
        bodyTilt = glm::translate(bodyTilt, -hipPivot);
    }

    glm::mat4 model = root * bodyTilt;
    model = glm::translate(model, m_parts[RIGHT_ARM].origin);
    glm::vec3 pv = m_parts[RIGHT_ARM].pivot;
    if (pose.rightArmPitch != 0.0f || pose.rightArmRoll != 0.0f) {
        model = glm::translate(model, pv);
        if (pose.rightArmPitch != 0.0f) model = glm::rotate(model, pose.rightArmPitch, glm::vec3(1, 0, 0));
        if (pose.rightArmRoll  != 0.0f) model = glm::rotate(model, pose.rightArmRoll,  glm::vec3(0, 0, 1));
        model = glm::translate(model, -pv);
    }

    model = glm::translate(model, glm::vec3(0.0f, -11.0f / 16.0f, 2.0f / 16.0f));
    return model;
}
