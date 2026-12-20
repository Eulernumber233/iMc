#include "VkApp.h"
#include "VkContext.h"
#include "VkGlfw.h"
#include "objects/VkTextureMgr.h"
#include "../../Data.h"
#include "../../chunk/BlockType.h"

#include <iostream>

namespace render::vk {

bool initPersistentContext() {
    if (!glfwInit()) {
        std::cerr << "[Vulkan] glfwInit 失败" << std::endl;
        return false;
    }
    std::string err;
    if (!initContext(&err)) {
        std::cerr << "[Vulkan] 初始化失败: " << err << std::endl;
        glfwTerminate();
        return false;
    }
    return true;
}

bool initPersistentResources() {
    std::string err;
    if (!VkTextureMgr::instance().initialize(&err)) {
        std::cerr << "[Vulkan] VkTextureMgr 初始化失败: " << err << std::endl;
        return false;
    }
    // 注册方块纹理层查表：chunk 侧 BlockFaceType/BlockModelRegistry 通过它查层索引
    BlockFaceType::setTextureLayerLookup([](const char* name) -> int {
        return VkTextureMgr::instance().getTextureLayerIndex(name ? name : "");
    });
    VkTextureMgr::instance().loadItemIcons();
    return true;
}

void shutdownPersistentContext() {
    VkTextureMgr::instance().shutdown();
    shutdownContext();
    glfwTerminate();
}

GLFWwindow* createGameWindow() {
    glfwDefaultWindowHints();
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_VISIBLE, GLFW_TRUE);
    GLFWwindow* window = glfwCreateWindow(static_cast<int>(SCR_WIDTH),
                                          static_cast<int>(SCR_HEIGHT),
                                          "Open Window", nullptr, nullptr);
    if (!window) {
        std::cerr << "[Vulkan] GLFW 窗口创建失败" << std::endl;
    }
    return window;
}

void destroyGameWindow(GLFWwindow* window) {
    if (window) glfwDestroyWindow(window);
}

} // namespace render::vk
