#pragma once
#include "../gl/GLCommon.h"
#include "../gl/Shader.h"
#include "../../model/PlayerModel.h"
#include <string>

// ── 玩家模型 GPU 渲染器 ────────────────────────────────────────────
// 拥有各部件 VAO/VBO/EBO 与皮肤纹理；几何/骨骼数据来自 CPU 侧 PlayerModel。
// 所有 GL 调用都集中在这里，Player/PlayerAnimator 不接触 GPU API。
class PlayerModelRenderer {
public:
    PlayerModelRenderer();
    ~PlayerModelRenderer();

    bool initialize(const PlayerModel& model, const std::string& skinPath);

    void draw(Shader& shader, const glm::vec3& worldPos, float yaw = 0.0f);
    void drawPosed(Shader& shader, const glm::vec3& worldPos, const PlayerPose& pose);
    void drawPosed(Shader& shader, const glm::vec3& worldPos, const PlayerPose& pose, GLuint overrideTexture);

    // 第一人称手部（挥手量由调用方每帧计算一次并传入）
    void drawFirstPersonHand(Shader& shader, const FirstPersonHandConfig& cfg,
                             const PlayerModel::HandSwing& sw);

    GLuint getTextureID() const { return m_skinTexture; }

private:
    struct GpuPart {
        GLuint VAO = 0;
        GLuint VBO = 0;
        GLuint EBO = 0;
        unsigned int indexCount = 0;
        glm::vec3 origin = glm::vec3(0.0f);
        glm::vec3 pivot = glm::vec3(0.0f);
    };

    GpuPart m_parts[PlayerModel::PART_COUNT];
    GLuint m_skinTexture = 0;

    GLuint loadTexture(const std::string& path);
    void drawPosedImpl(Shader& shader, const glm::vec3& worldPos,
                       const PlayerPose& pose, GLuint texture);
};
