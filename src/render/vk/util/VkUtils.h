#pragma once
#include <volk.h>

// Vulkan 通用同步与屏障辅助（统一使用 synchronization2）。
// 所有 pass 的图像布局转换都通过这里集中封装，避免散落硬编码的
// srcStage/srcAccess/dstStage/dstAccess 组合。
namespace render::vk {

// 图像屏障 + 布局转换（sync2 vkCmdPipelineBarrier2）。
// baseMip/mipCount、baseLayer/layerCount 指定受影响的子资源范围。
void cmdImageBarrier(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect,
                     VkImageLayout oldLayout, VkImageLayout newLayout,
                     VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                     VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess,
                     uint32_t baseMip = 0, uint32_t mipCount = 1,
                     uint32_t baseLayer = 0, uint32_t layerCount = 1);

// 缓冲屏障（sync2）。
void cmdBufferBarrier(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset,
                      VkDeviceSize size, VkPipelineStageFlags2 srcStage,
                      VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage,
                      VkAccessFlags2 dstAccess);

// 纯执行/内存依赖屏障（无具体资源）。
void cmdMemoryBarrier(VkCommandBuffer cmd, VkPipelineStageFlags2 srcStage,
                      VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage,
                      VkAccessFlags2 dstAccess);

// ---- 常见布局转换快捷函数（保持与通用屏障一致的 src/dst 阶段语义）----

// 任意布局 -> COLOR_ATTACHMENT_OPTIMAL（准备作为颜色附件写入）
void cmdTransitionToColorAttachment(VkCommandBuffer cmd, VkImage image,
                                    VkImageLayout oldLayout,
                                    VkPipelineStageFlags2 srcStage = VK_PIPELINE_STAGE_2_NONE,
                                    VkAccessFlags2 srcAccess = VK_ACCESS_2_NONE,
                                    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT,
                                    uint32_t baseLayer = 0, uint32_t layerCount = 1);

// COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL（颜色附件写完供采样）
void cmdColorAttachmentToShaderRead(VkCommandBuffer cmd, VkImage image,
                                    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT,
                                    uint32_t baseLayer = 0, uint32_t layerCount = 1);

// SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL（采样完再作为附件写入）
void cmdShaderReadToColorAttachment(VkCommandBuffer cmd, VkImage image,
                                    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT,
                                    uint32_t baseLayer = 0, uint32_t layerCount = 1);

// 任意布局 -> DEPTH_ATTACHMENT_OPTIMAL（深度附件写入）
void cmdTransitionToDepthAttachment(VkCommandBuffer cmd, VkImage image,
                                    VkImageLayout oldLayout,
                                    VkPipelineStageFlags2 srcStage = VK_PIPELINE_STAGE_2_NONE,
                                    VkAccessFlags2 srcAccess = VK_ACCESS_2_NONE,
                                    uint32_t baseLayer = 0, uint32_t layerCount = 1);

// DEPTH_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL（深度附件写完供采样）
void cmdDepthAttachmentToShaderRead(VkCommandBuffer cmd, VkImage image,
                                    uint32_t baseLayer = 0, uint32_t layerCount = 1);

// SHADER_READ_ONLY_OPTIMAL -> DEPTH_ATTACHMENT_OPTIMAL（采样完再作为深度附件写入）
void cmdShaderReadToDepthAttachment(VkCommandBuffer cmd, VkImage image,
                                    uint32_t baseLayer = 0, uint32_t layerCount = 1);

// 颜色附件写入完成 -> TRANSFER_SRC_OPTIMAL（读回 / blit 源）
void cmdColorAttachmentToTransferSrc(VkCommandBuffer cmd, VkImage image,
                                     uint32_t baseLayer = 0, uint32_t layerCount = 1);

// 任意布局 -> TRANSFER_SRC_OPTIMAL（通用：读回源；无前提写入依赖）
void cmdTransitionToTransferSrc(VkCommandBuffer cmd, VkImage image, VkImageLayout oldLayout,
                                VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                                VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT,
                                uint32_t baseLayer = 0, uint32_t layerCount = 1);

// 任意布局 -> TRANSFER_DST_OPTIMAL（拷贝目标）
void cmdTransitionToTransferDst(VkCommandBuffer cmd, VkImage image, VkImageLayout oldLayout,
                                VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                                VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT,
                                uint32_t baseLayer = 0, uint32_t layerCount = 1);

// TRANSFER_SRC_OPTIMAL -> PRESENT_SRC_KHR（交换链图像上屏）
void cmdTransferSrcToPresent(VkCommandBuffer cmd, VkImage image);

// COLOR_ATTACHMENT_OPTIMAL -> PRESENT_SRC_KHR（交换链图像上屏）
void cmdColorAttachmentToPresent(VkCommandBuffer cmd, VkImage image);

} // namespace render::vk
