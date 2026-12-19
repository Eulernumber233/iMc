#include "PlayerModelRenderer.h"
#include <iostream>
#include "stb/stb_image.h"
#include <glm/gtc/constants.hpp>

PlayerModelRenderer::PlayerModelRenderer() {}

PlayerModelRenderer::~PlayerModelRenderer() {
    for (int i = 0; i < PlayerModel::PART_COUNT; i++) {
        if (m_parts[i].VAO) glDeleteVertexArrays(1, &m_parts[i].VAO);
        if (m_parts[i].VBO) glDeleteBuffers(1, &m_parts[i].VBO);
        if (m_parts[i].EBO) glDeleteBuffers(1, &m_parts[i].EBO);
    }
    if (m_skinTexture) glDeleteTextures(1, &m_skinTexture);
}

bool PlayerModelRenderer::initialize(const PlayerModel& model, const std::string& skinPath) {
    m_skinTexture = loadTexture(skinPath);
    if (m_skinTexture == 0) {
        std::cerr << "PlayerModel: Failed to load skin texture: " << skinPath << std::endl;
        return false;
    }

    for (int p = 0; p < PlayerModel::PART_COUNT; ++p) {
        const PlayerModel::PartData& data = model.part(p);
        GpuPart& gpu = m_parts[p];
        gpu.origin = data.origin;
        gpu.pivot = data.pivot;
        gpu.indexCount = data.indexCount();

        glGenVertexArrays(1, &gpu.VAO);
        glGenBuffers(1, &gpu.VBO);
        glGenBuffers(1, &gpu.EBO);

        glBindVertexArray(gpu.VAO);
        glBindBuffer(GL_ARRAY_BUFFER, gpu.VBO);
        glBufferData(GL_ARRAY_BUFFER, data.vertices.size() * sizeof(PlayerModel::Vertex),
                     data.vertices.data(), GL_STATIC_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gpu.EBO);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, data.indices.size() * sizeof(unsigned int),
                     data.indices.data(), GL_STATIC_DRAW);

        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(PlayerModel::Vertex),
                              (void*)offsetof(PlayerModel::Vertex, position));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(PlayerModel::Vertex),
                              (void*)offsetof(PlayerModel::Vertex, normal));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(PlayerModel::Vertex),
                              (void*)offsetof(PlayerModel::Vertex, texCoord));
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, sizeof(PlayerModel::Vertex),
                              (void*)offsetof(PlayerModel::Vertex, tangent));
        glEnableVertexAttribArray(4);
        glVertexAttribPointer(4, 3, GL_FLOAT, GL_FALSE, sizeof(PlayerModel::Vertex),
                              (void*)offsetof(PlayerModel::Vertex, bitangent));
        glBindVertexArray(0);
    }
    return true;
}

void PlayerModelRenderer::draw(Shader& shader, const glm::vec3& worldPos, float yaw) {
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_skinTexture);
    shader.setInt("texture_diffuse1", 0);

    for (int i = 0; i < PlayerModel::PART_COUNT; i++) {
        if (m_parts[i].VAO == 0) continue;
        glm::mat4 model = glm::mat4(1.0f);
        model = glm::translate(model, worldPos);
        model = glm::rotate(model, yaw, glm::vec3(0, 1, 0));
        model = glm::translate(model, m_parts[i].origin);
        shader.setMat4("model", model);
        glBindVertexArray(m_parts[i].VAO);
        glDrawElements(GL_TRIANGLES, m_parts[i].indexCount, GL_UNSIGNED_INT, 0);
    }
    glBindVertexArray(0);
}

void PlayerModelRenderer::drawPosed(Shader& shader, const glm::vec3& worldPos, const PlayerPose& pose) {
    drawPosedImpl(shader, worldPos, pose, m_skinTexture);
}

void PlayerModelRenderer::drawPosed(Shader& shader, const glm::vec3& worldPos,
                                    const PlayerPose& pose, GLuint overrideTexture) {
    drawPosedImpl(shader, worldPos, pose, overrideTexture);
}

void PlayerModelRenderer::drawPosedImpl(Shader& shader, const glm::vec3& worldPos,
                                        const PlayerPose& pose, GLuint texture) {
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    shader.setInt("texture_diffuse1", 0);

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

    for (int i = 0; i < PlayerModel::PART_COUNT; i++) {
        if (m_parts[i].VAO == 0) continue;

        glm::mat4 model = root * bodyTilt;
        model = glm::translate(model, m_parts[i].origin);

        glm::vec3 pv = m_parts[i].pivot;
        auto applyJointRotation = [&](float pitch, float roll, float yaw) {
            if (pitch == 0.0f && roll == 0.0f && yaw == 0.0f) return;
            model = glm::translate(model, pv);
            if (yaw != 0.0f)   model = glm::rotate(model, yaw,   glm::vec3(0, 1, 0));
            if (pitch != 0.0f) model = glm::rotate(model, pitch, glm::vec3(1, 0, 0));
            if (roll != 0.0f)  model = glm::rotate(model, roll,  glm::vec3(0, 0, 1));
            model = glm::translate(model, -pv);
        };

        switch (i) {
        case PlayerModel::HEAD:
            applyJointRotation(pose.headPitch, 0.0f, pose.headYaw);
            break;
        case PlayerModel::RIGHT_ARM:
            applyJointRotation(pose.rightArmPitch, pose.rightArmRoll, 0.0f);
            break;
        case PlayerModel::LEFT_ARM:
            applyJointRotation(pose.leftArmPitch, pose.leftArmRoll, 0.0f);
            break;
        case PlayerModel::RIGHT_LEG:
            applyJointRotation(pose.rightLegPitch, 0.0f, 0.0f);
            break;
        case PlayerModel::LEFT_LEG:
            applyJointRotation(pose.leftLegPitch, 0.0f, 0.0f);
            break;
        case PlayerModel::BODY:
        default:
            break;
        }

        shader.setMat4("model", model);
        glBindVertexArray(m_parts[i].VAO);
        glDrawElements(GL_TRIANGLES, m_parts[i].indexCount, GL_UNSIGNED_INT, 0);
    }
    glBindVertexArray(0);
}

void PlayerModelRenderer::drawFirstPersonHand(Shader& shader, const FirstPersonHandConfig& c,
                                              const PlayerModel::HandSwing& sw) {
    const GpuPart& arm = m_parts[PlayerModel::RIGHT_ARM];
    if (arm.VAO == 0) return;

    glm::mat4 m(1.0f);
    m = glm::translate(m, c.offset + glm::vec3(0.0f, sw.lift, 0.0f));
    m = glm::rotate(m, glm::radians(c.roll) + sw.roll,   glm::vec3(0, 0, 1));
    m = glm::rotate(m, glm::radians(c.yaw),              glm::vec3(0, 1, 0));
    m = glm::rotate(m, glm::radians(c.pitch) + sw.pitch, glm::vec3(1, 0, 0));
    m = glm::scale(m, glm::vec3(c.scale));

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_skinTexture);
    shader.setInt("texture_diffuse1", 0);
    shader.setMat4("model", m);
    glBindVertexArray(arm.VAO);
    glDrawElements(GL_TRIANGLES, arm.indexCount, GL_UNSIGNED_INT, 0);
    glBindVertexArray(0);
}

GLuint PlayerModelRenderer::loadTexture(const std::string& path) {
    int width, height, channels;
    unsigned char* data = stbi_load(path.c_str(), &width, &height, &channels, 4);
    if (!data) {
        std::cerr << "PlayerModel: Failed to load texture: " << path << std::endl;
        return 0;
    }

    GLuint textureID;
    glGenTextures(1, &textureID);
    glBindTexture(GL_TEXTURE_2D, textureID);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    stbi_image_free(data);

    std::cout << "PlayerModel: Loaded skin " << path
              << " (" << width << "x" << height << ")" << std::endl;
    return textureID;
}
