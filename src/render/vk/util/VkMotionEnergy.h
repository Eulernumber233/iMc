#pragma once
#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>

// 全局相机屏幕运动估算（TAA / AO / 阴影时域累积共用）。
//
// 逐像素运动向量只能反映几何重投影位移；当相机刚停下（瞬间位移归零）时，
// 若混合权重立即回落到“静止低权重”，运动期残留的历史拖影会停留几十帧。
// 这里用当前/上一帧未抖动 VP 在若干屏幕采样点（角/中心 × 近/中/远深度）上
// 比较投影位移，取最大像素位移作为“运动能量”，调用方按帧衰减后传给着色器，
// 让停机后的若干帧保持较高当前帧权重，快速冲掉残影。
namespace render::vk {

inline float estimateGlobalMotionPixels(const glm::mat4& prevViewProj,
                                        const glm::mat4& curViewProj,
                                        float width, float height) {
    glm::mat4 invCur;
    if (std::abs(glm::determinant(curViewProj)) < 1e-20f) return 0.0f;
    invCur = glm::inverse(curViewProj);

    static const float kDepths[] = { 0.90f, 0.99f, 0.999f };
    static const float kCoords[] = { -1.0f, 0.0f, 1.0f };
    float instant = 0.0f;
    for (float d : kDepths) {
        for (float cy : kCoords) {
            for (float cx : kCoords) {
                const glm::vec4 curClip(cx, cy, d, 1.0f);
                glm::vec4 world = invCur * curClip;
                if (std::abs(world.w) < 1e-8f) continue;
                world /= world.w;
                const glm::vec4 prevClip = prevViewProj * world;
                if (prevClip.w <= 1e-4f) continue;
                const glm::vec2 prevUV = glm::vec2(prevClip.x, prevClip.y) / prevClip.w * 0.5f +
                                         0.5f;
                const glm::vec2 curUV(cx * 0.5f + 0.5f, cy * 0.5f + 0.5f);
                const float m = glm::length((prevUV - curUV) * glm::vec2(width, height));
                if (!std::isfinite(m)) continue;
                // 单个采样点误差/视角奇点不应无限放大
                instant = std::max(instant, std::min(m, 24.0f));
            }
        }
    }
    return instant;
}

} // namespace render::vk
