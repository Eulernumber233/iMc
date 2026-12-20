// VMA（Vulkan Memory Allocator）是单头文件库，需要恰好一个翻译单元定义
// VMA_IMPLEMENTATION 生成实现。与 volk 配合：volk 定义 VK_NO_PROTOTYPES，
// VMA 使用动态函数导入（见 VkContext.cpp 传入的函数指针）。
#include <volk.h>
#ifndef VMA_STATIC_VULKAN_FUNCTIONS
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#endif
#ifndef VMA_DYNAMIC_VULKAN_FUNCTIONS
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#endif
#define VMA_IMPLEMENTATION
#include <vk_mem_alloc.h>
