#include "VkUploadManager.h"
#include "VkUtils.h"
#include "VkResource.h"
#include "../VkContext.h"
#include <cstring>

namespace render::vk {
namespace {

void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

} // namespace

VkUploadManager::~VkUploadManager() {
    shutdown();
}

bool VkUploadManager::init(std::string* err) {
    shutdown();
    if (!isContextInitialized()) {
        setError(err, "VkUploadManager::init: Vulkan 上下文未初始化");
        return false;
    }
    m_device = device();
    m_queue = graphicsQueue();
    m_queueFamily = graphicsQueueFamily();

    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT |
                     VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    poolInfo.queueFamilyIndex = m_queueFamily;
    if (vkCreateCommandPool(m_device, &poolInfo, nullptr, &m_pool) != VK_SUCCESS) {
        setError(err, "VkUploadManager: vkCreateCommandPool 失败");
        shutdown();
        return false;
    }

    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = m_pool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(m_device, &allocInfo, &m_cmd) != VK_SUCCESS) {
        setError(err, "VkUploadManager: vkAllocateCommandBuffers 失败");
        shutdown();
        return false;
    }

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(m_device, &fenceInfo, nullptr, &m_fence) != VK_SUCCESS) {
        setError(err, "VkUploadManager: vkCreateFence 失败");
        shutdown();
        return false;
    }

    m_initialized = true;
    return true;
}

void VkUploadManager::shutdown() {
    if (m_device != VK_NULL_HANDLE) {
        if (m_fence != VK_NULL_HANDLE) {
            vkDestroyFence(m_device, m_fence, nullptr);
            m_fence = VK_NULL_HANDLE;
        }
        if (m_pool != VK_NULL_HANDLE) {
            vkDestroyCommandPool(m_device, m_pool, nullptr);
            m_pool = VK_NULL_HANDLE;
            m_cmd = VK_NULL_HANDLE;
        }
    }
    m_device = VK_NULL_HANDLE;
    m_queue = VK_NULL_HANDLE;
    m_queueFamily = 0;
    m_initialized = false;
}

bool VkUploadManager::immediateSubmit(const std::function<void(VkCommandBuffer)>& record,
                                      std::string* err) {
    if (!m_initialized) {
        setError(err, "VkUploadManager: 尚未 init");
        return false;
    }

    vkResetFences(m_device, 1, &m_fence);
    vkResetCommandBuffer(m_cmd, 0);

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(m_cmd, &beginInfo) != VK_SUCCESS) {
        setError(err, "VkUploadManager: vkBeginCommandBuffer 失败");
        return false;
    }
    if (record) record(m_cmd);
    if (vkEndCommandBuffer(m_cmd) != VK_SUCCESS) {
        setError(err, "VkUploadManager: vkEndCommandBuffer 失败");
        return false;
    }

    VkCommandBufferSubmitInfo cmdInfo{};
    cmdInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
    cmdInfo.commandBuffer = m_cmd;

    VkSubmitInfo2 submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos = &cmdInfo;

    VkResult res = vkQueueSubmit2(m_queue, 1, &submit, m_fence);
    if (res != VK_SUCCESS) {
        setError(err, "VkUploadManager: vkQueueSubmit2 失败 (VkResult=" +
                          std::to_string(static_cast<int>(res)) + ")");
        return false;
    }
    res = vkWaitForFences(m_device, 1, &m_fence, VK_TRUE, UINT64_MAX);
    if (res != VK_SUCCESS) {
        setError(err, "VkUploadManager: vkWaitForFences 失败 (VkResult=" +
                          std::to_string(static_cast<int>(res)) + ")");
        return false;
    }
    return true;
}

bool VkUploadManager::uploadBuffer(VkBuffer dst, VkDeviceSize dstOffset, const void* data,
                                   VkDeviceSize size, std::string* err) {
    if (!m_initialized || dst == VK_NULL_HANDLE || !data || size == 0) {
        setError(err, "VkUploadManager::uploadBuffer: 参数无效或未初始化");
        return false;
    }

    VkBuffer stagingBuffer = VK_NULL_HANDLE;
    VmaAllocation stagingAllocation = VK_NULL_HANDLE;
    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = size;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
    allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                      VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo allocationInfo{};
    if (vmaCreateBuffer(allocator(), &bufferInfo, &allocInfo, &stagingBuffer,
                        &stagingAllocation, &allocationInfo) != VK_SUCCESS) {
        setError(err, "VkUploadManager: 创建 staging buffer 失败");
        return false;
    }
    std::memcpy(allocationInfo.pMappedData, data, static_cast<size_t>(size));
    vmaFlushAllocation(allocator(), stagingAllocation, 0, size);

    const bool ok = immediateSubmit([&](VkCommandBuffer cmd) {
        VkBufferCopy region{};
        region.srcOffset = 0;
        region.dstOffset = dstOffset;
        region.size = size;
        vkCmdCopyBuffer(cmd, stagingBuffer, dst, 1, &region);
        cmdBufferBarrier(cmd, dst, dstOffset, size,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                         VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    }, err);

    vmaDestroyBuffer(allocator(), stagingBuffer, stagingAllocation);
    return ok;
}

bool VkUploadManager::uploadImage(VkImage image, VkExtent3D extent, VkImageAspectFlags aspect,
                                  const void* data, VkDeviceSize bytes, uint32_t mipLevel,
                                  uint32_t arrayLayer, VkImageLayout oldLayout,
                                  VkImageLayout finalLayout, std::string* err) {
    if (!m_initialized || image == VK_NULL_HANDLE || !data || bytes == 0) {
        setError(err, "VkUploadManager::uploadImage: 参数无效或未初始化");
        return false;
    }

    VkBuffer stagingBuffer = VK_NULL_HANDLE;
    VmaAllocation stagingAllocation = VK_NULL_HANDLE;
    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = bytes;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
    allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                      VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo allocationInfo{};
    if (vmaCreateBuffer(allocator(), &bufferInfo, &allocInfo, &stagingBuffer,
                        &stagingAllocation, &allocationInfo) != VK_SUCCESS) {
        setError(err, "VkUploadManager: 创建图像 staging buffer 失败");
        return false;
    }
    std::memcpy(allocationInfo.pMappedData, data, static_cast<size_t>(bytes));
    vmaFlushAllocation(allocator(), stagingAllocation, 0, bytes);

    const bool ok = immediateSubmit([&](VkCommandBuffer cmd) {
        const VkPipelineStageFlags2 srcStage =
            (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED) ? VK_PIPELINE_STAGE_2_NONE
                                                     : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        const VkAccessFlags2 srcAccess =
            (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED) ? VK_ACCESS_2_NONE
                                                     : VK_ACCESS_2_MEMORY_WRITE_BIT;
        cmdImageBarrier(cmd, image, aspect, oldLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        srcStage, srcAccess,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        mipLevel, 1, arrayLayer, 1);

        VkBufferImageCopy region{};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask = aspect;
        region.imageSubresource.mipLevel = mipLevel;
        region.imageSubresource.baseArrayLayer = arrayLayer;
        region.imageSubresource.layerCount = 1;
        region.imageOffset = { 0, 0, 0 };
        region.imageExtent = extent;
        vkCmdCopyBufferToImage(cmd, stagingBuffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               1, &region);

        cmdImageBarrier(cmd, image, aspect,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, finalLayout,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                        VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                        mipLevel, 1, arrayLayer, 1);
    }, err);

    vmaDestroyBuffer(allocator(), stagingBuffer, stagingAllocation);
    return ok;
}

} // namespace render::vk
