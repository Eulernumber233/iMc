#include "VkApp.h"
#include "VkContext.h"
#include "VkGlfw.h"
#include "objects/VkTextureMgr.h"
#include "../../Data.h"
#include "../../chunk/BlockType.h"
#include "../../RuntimeConfig.h"

#include <algorithm>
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
    const RuntimeConfig& rc = RuntimeConfig::get();

    // 目标渲染分辨率：use_system_resolution=true 用主显示器当前分辨率（无边框窗口），
    // false 时用配置的 window_width × window_height。
    int targetW = rc.windowWidth;
    int targetH = rc.windowHeight;
    bool borderless = false;
    bool hasMonitorPos = false;
    int monX = 0, monY = 0;
    int monW = 0, monH = 0;
    if (rc.useSystemResolution) {
        GLFWmonitor* mon = glfwGetPrimaryMonitor();
        const GLFWvidmode* mode = mon ? glfwGetVideoMode(mon) : nullptr;
        if (mode) {
            targetW = mode->width;
            targetH = mode->height;
            monW = mode->width; monH = mode->height;
            borderless = true;
            glfwGetMonitorPos(mon, &monX, &monY);
            hasMonitorPos = true;
        } else {
            std::cerr << "[Vulkan] 无法获取主显示器分辨率，回退到配置分辨率 "
                      << targetW << "x" << targetH << std::endl;
        }
    }
    if (targetW < 1) targetW = 1;
    if (targetH < 1) targetH = 1;

    glfwDefaultWindowHints();
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_VISIBLE, GLFW_TRUE);
    if (borderless) {
        glfwWindowHint(GLFW_DECORATED, GLFW_FALSE);
        glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);
    }
    GLFWwindow* window = glfwCreateWindow(targetW, targetH, "Open Window", nullptr, nullptr);
    if (!window) {
        std::cerr << "[Vulkan] GLFW 窗口创建失败 (" << targetW << "x" << targetH << ")"
                  << std::endl;
        return nullptr;
    }
    if (hasMonitorPos) glfwSetWindowPos(window, monX, monY);

    // 读取实际客户区/帧缓冲尺寸：窗口大小、交换链/渲染分辨率、全屏 pass 图像统一取帧缓冲尺寸。
    // 若平台 DPI 缩放导致 framebuffer != 目标分辨率，按比例调整窗口客户区使 framebuffer 对上目标。
    int fbW = 0, fbH = 0, winW = 0, winH = 0;
    glfwGetFramebufferSize(window, &fbW, &fbH);
    glfwGetWindowSize(window, &winW, &winH);
    if ((fbW != targetW || fbH != targetH) && winW > 0 && winH > 0 && fbW > 0 && fbH > 0) {
        const double sx = static_cast<double>(fbW) / static_cast<double>(winW);
        const double sy = static_cast<double>(fbH) / static_cast<double>(winH);
        const int adjW = std::max(1, static_cast<int>(targetW / sx + 0.5));
        const int adjH = std::max(1, static_cast<int>(targetH / sy + 0.5));
        glfwSetWindowSize(window, adjW, adjH);
        if (hasMonitorPos) glfwSetWindowPos(window, monX, monY);
        glfwGetFramebufferSize(window, &fbW, &fbH);
        glfwGetWindowSize(window, &winW, &winH);
    }
    float csx = 1.0f, csy = 1.0f;
    glfwGetWindowContentScale(window, &csx, &csy);
    // 全局屏幕尺寸改为实际帧缓冲（渲染）分辨率，供 UI/鼠标/相机宽高比使用
    SCR_WIDTH = static_cast<unsigned int>(std::max(1, fbW));
    SCR_HEIGHT = static_cast<unsigned int>(std::max(1, fbH));
    std::cout << "[VkApp] resolution config: use_system_resolution="
              << (rc.useSystemResolution ? "true" : "false")
              << " monitor=" << monW << "x" << monH
              << " contentScale=" << csx << "x" << csy
              << " -> window=" << winW << "x" << winH
              << " framebuffer=" << fbW << "x" << fbH
              << " borderless=" << (borderless ? "true" : "false") << std::endl;
    return window;
}

void destroyGameWindow(GLFWwindow* window) {
    if (window) glfwDestroyWindow(window);
}

} // namespace render::vk
