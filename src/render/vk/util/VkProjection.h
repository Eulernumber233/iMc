#pragma once
#include <glm/glm.hpp>
#include <glm/ext/matrix_clip_space.hpp>

// 全项目统一的 Vulkan 投影约定：
//   - 右手系，深度范围 [0,1]（GLM_ZO / Vulkan 裁剪空间）
//   - 投影矩阵 Y 分量翻转（proj[1][1] *= -1），配合正高度 viewport 使世界 +Y 在画面朝上，
//     GL 风格 glm::lookAt 视图矩阵可直接复用；该翻转会反转屏幕空间绕序，
//     启用背面剔除的管线统一使用 VK_FRONT_FACE_CLOCKWISE + VK_CULL_MODE_BACK。
namespace render::vk {

inline glm::mat4 perspectiveVulkan(float fovyRadians, float aspect, float nearZ, float farZ) {
    glm::mat4 p = glm::perspectiveRH_ZO(fovyRadians, aspect, nearZ, farZ);
    p[1][1] *= -1.0f;
    return p;
}

} // namespace render::vk
