#pragma once
#include <volk.h>

// 调试标注辅助：对象命名（RenderDoc / Validation 可读）+ 命令缓冲区域标签。
// 若实例未启用 VK_EXT_debug_utils，所有函数安全地变为空操作。
namespace render::vk {

bool debugUtilsAvailable();

void setObjectName(VkDevice device, VkObjectType objectType, uint64_t handle, const char* name);

void cmdBeginLabel(VkCommandBuffer cmd, const char* name,
                   const float* color = nullptr); // color: 4 个 float（RGBA），可为空
void cmdEndLabel(VkCommandBuffer cmd);
void cmdInsertLabel(VkCommandBuffer cmd, const char* name, const float* color = nullptr);

} // namespace render::vk
