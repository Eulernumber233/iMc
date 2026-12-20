#pragma once
#include <volk.h>
#include <cstdint>
#include <vector>

// 可增长描述符分配器（类似 guide 的 DescriptorAllocatorGrowable）：
// 当前池耗尽时创建/取用新池，支持整体 resetAll() 按帧槽复用。
namespace render::vk {

class DescriptorAllocator {
public:
    struct PoolSizeRatio {
        VkDescriptorType type = VK_DESCRIPTOR_TYPE_MAX_ENUM;
        float ratio = 1.0f;
    };

    // maxSets：每个池按基准池大小分配的 set 上限；ratios 给出各类型描述符相对
    // maxSets 的比例（实际每个池至少分配 max(1, ceil(ratio*maxSets)) 个）。
    void init(VkDevice device, uint32_t maxSets, const std::vector<PoolSizeRatio>& ratios,
              VkDescriptorPoolCreateFlags flags = 0);
    void destroy();

    // 从当前池分配一个 set；当前池满/碎片化时自动换新池重试。
    // 失败返回 VK_NULL_HANDLE。
    VkDescriptorSet allocate(VkDescriptorSetLayout layout, const void* pNext = nullptr);

    // 重置所有池并回收为可用（每帧槽复用）。
    void resetAll();

    bool valid() const { return m_device != VK_NULL_HANDLE && !m_pools.empty(); }
    VkDevice device() const { return m_device; }

private:
    VkDescriptorPool createPool();

    VkDevice m_device = VK_NULL_HANDLE;
    uint32_t m_maxSets = 0;
    VkDescriptorPoolCreateFlags m_flags = 0;
    std::vector<PoolSizeRatio> m_ratios;
    std::vector<VkDescriptorPool> m_pools;  // 创建过的全部池
    std::vector<VkDescriptorPool> m_ready;  // 可立即取用的池
    VkDescriptorPool m_current = VK_NULL_HANDLE;
};

} // namespace render::vk
