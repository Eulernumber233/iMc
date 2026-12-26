#pragma once
#ifndef _CORE_H_
#define _CORE_H_

// 基础公共头：只放平台/渲染无关的东西（glm、STL、全局常量）。
// 不要在这里 include Vulkan / GLFW / Assimp / stb，避免所有 TU 被动依赖 GPU API。
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace RenderConstants {
    constexpr int MAX_INSTANCES = 20; // 弃用
    constexpr float BLOCK_SIZE = 1.0f;// 弃用
}

namespace WorldConstants {
    constexpr unsigned int WORLD_SEED = 114514;
    // 渲染半径：默认值。运行时由 config（启动参数 / config 文件）覆盖
    constexpr unsigned int RENDER_RADIUS = 8;
}

#endif
