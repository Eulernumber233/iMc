#pragma once
#include <volk.h>
#include <functional>
#include <string>
#include <vector>

// 同步一次性命令提交辅助（immediate submit）：
// 用于纹理/缓冲静态上传、截图与图标离屏读回等非每帧路径。
// 内部持有专用命令池 + 命令缓冲 + Fence，提交后等待完成再返回。
namespace render::vk {

class VkUploadManager {
public:
    VkUploadManager() = default;
    ~VkUploadManager();
    VkUploadManager(const VkUploadManager&) = delete;
    VkUploadManager& operator=(const VkUploadManager&) = delete;

    bool init(std::string* err = nullptr);
    void shutdown();
    bool isInitialized() const { return m_initialized; }

    // 录制并同步提交一次命令缓冲；record(cmd) 返回后等待 GPU 完成。
    bool immediateSubmit(const std::function<void(VkCommandBuffer)>& record,
                         std::string* err = nullptr);

    // 通过 staging buffer 上传数据到目标缓冲（dst 需带 TRANSFER_DST_BIT）。
    // 内含 TRANSFER_WRITE -> 后续 ALL_COMMANDS/MEMORY_READ|WRITE 的屏障。
    bool uploadBuffer(VkBuffer dst, VkDeviceSize dstOffset, const void* data,
                      VkDeviceSize size, std::string* err = nullptr);

    // 通过 staging buffer 上传紧密打包像素到图像的指定 mip/layer。
    // 内部把布局从 oldLayout 转到 TRANSFER_DST_OPTIMAL，拷贝后再转到 finalLayout。
    // 多次调用（多 mip/layer）时，第 2 次起 oldLayout 传 TRANSFER_DST_OPTIMAL /
    // finalLayout 只在最后一次传目标布局（或每次都传 TRANSFER_DST_OPTIMAL）。
    bool uploadImage(VkImage image, VkExtent3D extent, VkImageAspectFlags aspect,
                     const void* data, VkDeviceSize bytes, uint32_t mipLevel,
                     uint32_t arrayLayer, VkImageLayout oldLayout, VkImageLayout finalLayout,
                     std::string* err = nullptr);

    VkCommandBuffer commandBuffer() const { return m_cmd; }

private:
    VkDevice m_device = VK_NULL_HANDLE;
    VkQueue m_queue = VK_NULL_HANDLE;
    uint32_t m_queueFamily = 0;
    VkCommandPool m_pool = VK_NULL_HANDLE;
    VkCommandBuffer m_cmd = VK_NULL_HANDLE;
    VkFence m_fence = VK_NULL_HANDLE;
    bool m_initialized = false;
};

} // namespace render::vk
