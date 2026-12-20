#pragma once
#include <volk.h>
#include <cstdint>
#include <string>
#include <vector>

struct GLFWwindow;

// 每个游戏窗口一个：管理 GLFW VkSurfaceKHR + VkSwapchainKHR 及其 VkImageView、
// 每张交换链图像对应的 present 等待信号量。共享 VkContext 的 Instance/Device/Queue。
namespace render::vk {

class VkSwapchain {
public:
    // 垂直同步开关（需在 init 之前设置；默认 false=IMMEDIATE/MAILBOX/FIFO 兜底，true=FIFO）
    void setVsync(bool enabled) { m_vsync = enabled; }
    bool vsync() const { return m_vsync; }

    bool init(GLFWwindow* window, std::string* err = nullptr);
    // 窗口尺寸变化后重建（调用前由调用方保证 vkDeviceWaitIdle）。
    bool recreate(std::string* err = nullptr);
    void shutdown();

    bool valid() const { return m_swapchain != VK_NULL_HANDLE; }
    VkSwapchainKHR handle() const { return m_swapchain; }
    VkSurfaceKHR surface() const { return m_surface; }
    VkFormat format() const { return m_format; }
    VkExtent2D extent() const { return m_extent; }
    uint32_t imageCount() const { return static_cast<uint32_t>(m_imageViews.size()); }
    VkImageView imageView(uint32_t index) const { return m_imageViews[index]; }
    VkImage image(uint32_t index) const { return m_images[index]; }
    // 每张交换链图像独立的一条 present 信号量，避免上一帧 present 尚未取走时信号量被复用。
    VkSemaphore presentSemaphore(uint32_t index) const { return m_presentSemaphores[index]; }

private:
    bool createSwapchain(std::string* err);
    void destroySwapchain();

    GLFWwindow* m_window = nullptr;
    bool m_vsync = true;
    VkSurfaceKHR m_surface = VK_NULL_HANDLE;
    VkSwapchainKHR m_swapchain = VK_NULL_HANDLE;
    VkFormat m_format = VK_FORMAT_UNDEFINED;
    VkExtent2D m_extent{ 0, 0 };
    std::vector<VkImage> m_images;
    std::vector<VkImageView> m_imageViews;
    std::vector<VkSemaphore> m_presentSemaphores;
};

} // namespace render::vk
