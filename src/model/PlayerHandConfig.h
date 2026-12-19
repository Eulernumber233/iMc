#pragma once
#include "../core.h"

// 第一人称手部摆放/挥手参数（相机空间：+X 右、+Y 上、-Z 屏幕里/前方；单位=方块）
struct FirstPersonHandConfig {
    // 手相对镜头的偏移：X 越大越靠右，Y 越负越靠下，Z 越负越靠前（离镜头越远）
    glm::vec3 offset = glm::vec3(0.24f, -0.54f, -0.1f);
    // 手臂三轴旋转（度）
    float pitch = 118.0f;   // 绕 X：把下垂的手臂掰向屏幕里（最主要，决定前伸角度）
    float yaw   = 18.0f;    // 绕 Y：手臂朝准星方向内偏
    float roll  = -35.0f;   // 绕 Z：手臂外翻
    float scale = 0.70f;    // 整体缩放（右臂原始约 0.25×0.75×0.25 方块，1.0=原大）
    // ---- 挥手动画 ----
    float swingDuration = 0.28f;  // 一次挥手时长（秒），越小越快
    float swingPitchAmp = 55.0f;  // 挥手前后摆幅（度）
    float swingRollAmp  = 20.0f;  // 挥手外翻摆幅（度）
    float swingLift     = 0.10f;  // 挥手时手部上抬幅度（方块）
};
