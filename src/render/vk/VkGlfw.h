#pragma once

// 统一 Vulkan 侧包含 GLFW 的顺序：
// 先包含 volk.h（定义 VK_NO_PROTOTYPES 并引入 Vulkan 类型），再让 GLFW 暴露
// glfwCreateWindowSurface 等 Vulkan 接口，避免与链接进来的 Vulkan 原型冲突。
// 工程属性里全局定义了 GLFW_INCLUDE_NONE，它只影响 OpenGL 头文件的包含，
// 不影响这里的 GLFW_INCLUDE_VULKAN 分支。
#include <volk.h>
#ifndef GLFW_INCLUDE_VULKAN
#define GLFW_INCLUDE_VULKAN
#endif
#include <GLFW/glfw3.h>
