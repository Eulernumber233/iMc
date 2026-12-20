#pragma once
#include <string>

struct GLFWwindow;

// Vulkan 后端对上层（CliManager）的 API 中立入口。
// 负责持久上下文 / GLFW 窗口生命周期；VkRenderSystem 由 RenderSystem 门面在 World 主循环中驱动。
namespace render::vk {

// 初始化 GLFW 与持久 Vulkan 上下文（Instance/Device/VMA）。
bool initPersistentContext();
void shutdownPersistentContext();

// 持久上下文建立后加载持久资源：VkTextureMgr（纹理数组/UI/图标）、注册方块纹理层查表。
// 需在 ItemRegistry::load() 之后调用。
bool initPersistentResources();

// 创建不附带任何图形 API 上下文的 GLFW 窗口（GLFW_NO_API），供 Vulkan Surface 使用。
GLFWwindow* createGameWindow();
void destroyGameWindow(GLFWwindow* window);


} // namespace render::vk
