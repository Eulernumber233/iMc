#pragma once
#include <volk.h>

// VMA 与 volk 配合：volk 定义了 VK_NO_PROTOTYPES，VMA 改为动态导入函数指针
// （创建分配器时通过 VmaVulkanFunctions 传入 volk 的 vkGetInstanceProcAddr /
// vkGetDeviceProcAddr，其余函数由 VMA 内部动态解析）。
#ifndef VMA_STATIC_VULKAN_FUNCTIONS
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#endif
#ifndef VMA_DYNAMIC_VULKAN_FUNCTIONS
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#endif
#include <vk_mem_alloc.h>

#include <cstdint>
#include <string>

// 持久化 Vulkan 上下文：VkInstance / 物理设备 / VkDevice / 图形+呈现队列 / VMA 分配器。
// 进程生命周期内只创建一次，所有游戏窗口的 Surface / Swapchain 共享同一个 Device。
// 仅在 src/render/vk/ 内部使用；上层（CliManager 等）只调用 VkApp.h 的 API 中立入口。
namespace render::vk {

struct VkContextInfo {
    std::string deviceName;
    uint32_t apiVersion = 0;
    bool validationEnabled = false;
};

// 创建持久上下文（要求 GLFW 已由调用方初始化）。失败时 err 返回原因。
bool initContext(std::string* err = nullptr);
void shutdownContext();
bool isContextInitialized();

VkInstance instance();
VkPhysicalDevice physicalDevice();
VkDevice device();
VkQueue graphicsQueue();
// 图形队列族索引；同时要求支持 present（骨架阶段暂不支持独立 present 队列族）。
uint32_t graphicsQueueFamily();
VmaAllocator allocator();
const VkContextInfo& contextInfo();
// 进程级管线缓存（磁盘持久化到 cache/vk_pipeline_cache.bin；未启用/创建失败时为 VK_NULL_HANDLE）。
VkPipelineCache pipelineCacheHandle();

} // namespace render::vk
