#include "VkSwapchain.h"
#include "VkContext.h"
#include "VkGlfw.h"
#include <VkBootstrap.h>
#include <iostream>

namespace render::vk {
namespace {

void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

} // namespace

bool VkSwapchain::init(GLFWwindow* window, std::string* err) {
    if (m_swapchain != VK_NULL_HANDLE) shutdown();
    m_window = window;
    if (!m_window) {
        setError(err, "VkSwapchain::init: window 为空");
        return false;
    }
    if (!isContextInitialized()) {
        setError(err, "VkSwapchain::init: Vulkan 上下文未初始化");
        return false;
    }

    VkResult res = glfwCreateWindowSurface(instance(), m_window, nullptr, &m_surface);
    if (res != VK_SUCCESS) {
        setError(err, "glfwCreateWindowSurface 失败，VkResult=" + std::to_string(static_cast<int>(res)));
        m_surface = VK_NULL_HANDLE;
        return false;
    }
    if (!createSwapchain(err)) {
        shutdown();
        return false;
    }
    return true;
}

bool VkSwapchain::createSwapchain(std::string* err) {
    int fbWidth = 0, fbHeight = 0;
    glfwGetFramebufferSize(m_window, &fbWidth, &fbHeight);
    if (fbWidth <= 0 || fbHeight <= 0) {
        setError(err, "窗口帧缓冲尺寸为 0（最小化？）");
        return false;
    }

    vkb::SwapchainBuilder builder(physicalDevice(), device(), m_surface,
                                  graphicsQueueFamily(), graphicsQueueFamily());
    // 关闭垂直同步时优先 IMMEDIATE（真正不锁刷新率、允许撕裂），
    // 其次 MAILBOX（不阻塞但仍跟随刷新节拍），最后规范保证的 FIFO。
    const VkPresentModeKHR desiredPresent =
        m_vsync ? VK_PRESENT_MODE_FIFO_KHR : VK_PRESENT_MODE_IMMEDIATE_KHR;
    builder.set_desired_format({ VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR })
           .add_fallback_format({ VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR })
           .add_fallback_format({ VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR })
           .add_fallback_format({ VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR })
           .set_desired_present_mode(desiredPresent);
    if (!m_vsync) {
        builder.add_fallback_present_mode(VK_PRESENT_MODE_MAILBOX_KHR)
               .add_fallback_present_mode(VK_PRESENT_MODE_FIFO_KHR);
    }
    builder.set_desired_extent(static_cast<uint32_t>(fbWidth), static_cast<uint32_t>(fbHeight))
           .set_image_usage_flags(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);

    auto scRet = builder.build();
    if (!scRet) {
        setError(err, std::string("Swapchain 创建失败: ") + scRet.error().message());
        return false;
    }
    vkb::Swapchain sc = scRet.value();

    auto imagesRet = sc.get_images();
    auto viewsRet = sc.get_image_views();
    if (!imagesRet) {
        setError(err, "获取交换链图像失败");
        vkDestroySwapchainKHR(device(), sc.swapchain, nullptr);
        return false;
    }
    if (!viewsRet) {
        setError(err, "创建交换链图像视图失败");
        vkDestroySwapchainKHR(device(), sc.swapchain, nullptr);
        return false;
    }

    if (sc.image_format == VK_FORMAT_UNDEFINED || viewsRet.value().empty()) {
        setError(err, "Swapchain 未返回有效的图像格式/视图");
        vkDestroySwapchainKHR(device(), sc.swapchain, nullptr);
        for (VkImageView v : viewsRet.value()) {
            if (v != VK_NULL_HANDLE) vkDestroyImageView(device(), v, nullptr);
        }
        return false;
    }
    m_swapchain = sc.swapchain;
    m_format = sc.image_format;
    m_extent = sc.extent;
    {
        const char* modeName = "UNKNOWN";
        switch (sc.present_mode) {
        case VK_PRESENT_MODE_IMMEDIATE_KHR: modeName = "IMMEDIATE"; break;
        case VK_PRESENT_MODE_MAILBOX_KHR: modeName = "MAILBOX"; break;
        case VK_PRESENT_MODE_FIFO_KHR: modeName = "FIFO"; break;
        default: break;
        }
        std::cout << "[Vulkan] swapchain present_mode=" << modeName
                  << " (vsync=" << (m_vsync ? "on" : "off") << ", images="
                  << sc.get_images().value().size() << ")" << std::endl;
    }
    m_images = imagesRet.value();
    m_imageViews = viewsRet.value();

    VkSemaphoreCreateInfo semInfo{};
    semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    m_presentSemaphores.assign(m_imageViews.size(), VK_NULL_HANDLE);
    for (size_t i = 0; i < m_imageViews.size(); ++i) {
        if (vkCreateSemaphore(device(), &semInfo, nullptr, &m_presentSemaphores[i]) != VK_SUCCESS) {
            setError(err, "创建 present 信号量失败");
            destroySwapchain();
            return false;
        }
    }
    return true;
}

bool VkSwapchain::recreate(std::string* err) {
    destroySwapchain();
    if (!createSwapchain(err)) {
        return false;
    }
    return true;
}

void VkSwapchain::destroySwapchain() {
    VkDevice dev = device();
    for (VkSemaphore sem : m_presentSemaphores) {
        if (sem != VK_NULL_HANDLE) vkDestroySemaphore(dev, sem, nullptr);
    }
    m_presentSemaphores.clear();
    for (VkImageView view : m_imageViews) {
        if (view != VK_NULL_HANDLE) vkDestroyImageView(dev, view, nullptr);
    }
    m_imageViews.clear();
    m_images.clear();
    if (m_swapchain != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(dev, m_swapchain, nullptr);
        m_swapchain = VK_NULL_HANDLE;
    }
    m_format = VK_FORMAT_UNDEFINED;
    m_extent = { 0, 0 };
}

void VkSwapchain::shutdown() {
    destroySwapchain();
    if (m_surface != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(instance(), m_surface, nullptr);
        m_surface = VK_NULL_HANDLE;
    }
    m_window = nullptr;
}

} // namespace render::vk
