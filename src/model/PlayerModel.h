#pragma once
#include "../core.h"
#include "PlayerAnimator.h"
#include "PlayerHandConfig.h"
#include <vector>
#include <string>

// ── 玩家模型（CPU 侧：几何数据 + 骨骼变换 + 挥手状态）──────────────
// GPU 资源（缓冲区、皮肤纹理）与具体绘制由 src/render/vk/objects/VkForwardRenderer
// 持有和完成。本类不依赖任何 GPU API 类型。
class PlayerModel {
public:
    enum Part {
        HEAD = 0,
        BODY,
        LEFT_ARM,
        RIGHT_ARM,
        LEFT_LEG,
        RIGHT_LEG,
        PART_COUNT
    };

    struct Vertex {
        glm::vec3 position;
        glm::vec3 normal;
        glm::vec2 texCoord;
        glm::vec3 tangent;
        glm::vec3 bitangent;
    };

    struct PartData {
        std::vector<Vertex> vertices;
        std::vector<unsigned int> indices;
        glm::vec3 origin = glm::vec3(0.0f); // 部件在模型空间的偏移（相对于模型原点=脚底中心）
        glm::vec3 pivot  = glm::vec3(0.0f); // 旋转轴心点（相对于部件 origin）
        unsigned int indexCount() const { return static_cast<unsigned int>(indices.size()); }
    };

    PlayerModel();
    ~PlayerModel();

    // 仅生成 CPU 几何体（不加载纹理/不创建 GPU 缓冲）。皮肤由渲染层加载。
    bool initialize();

    const PartData& part(int i) const { return m_parts[i]; }

    // 右手「握持点」的世界矩阵：复刻渲染时 RIGHT_ARM 的骨骼变换
    glm::mat4 rightHandMatrix(const glm::vec3& worldPos, const PlayerPose& pose) const;

    // 本帧挥手量（弧度 / 方块）。手持物品时复用它，让物品与手臂共享同一挥手动画。
    struct HandSwing { float pitch = 0.0f; float roll = 0.0f; float lift = 0.0f; };
    // 推进挥手状态机并返回本帧挥手量。每帧只应调用一次。
    HandSwing advanceHandSwing(bool leftMousePressed, float deltaTime);

    // 一次性触发第一人称挥手（右键放置 / 交互复用左键那套挥手动画）。
    void triggerHandSwing() {
        if (!m_handSwinging) { m_handSwinging = true; m_handSwingProgress = 0.0f; }
    }

    // 第一人称手部参数（可直接读写调整）
    FirstPersonHandConfig handConfig;

private:
    PartData m_parts[PART_COUNT];

    bool  m_handSwinging = false;
    float m_handSwingProgress = 0.0f;

    void createBoxPart(Part part, glm::vec3 size,
                       glm::vec2 uvOrigin, glm::vec3 origin, glm::vec3 pivot);
    void addFace(std::vector<Vertex>& vertices, std::vector<unsigned int>& indices,
                 const glm::vec3& p0, const glm::vec3& p1,
                 const glm::vec3& p2, const glm::vec3& p3,
                 const glm::vec3& normal,
                 float u0, float v0, float u1, float v1);
};
