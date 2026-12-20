#include "VkDescriptorAllocator.h"
#include <algorithm>
#include <cmath>

namespace render::vk {

void DescriptorAllocator::init(VkDevice device, uint32_t maxSets,
                               const std::vector<PoolSizeRatio>& ratios,
                               VkDescriptorPoolCreateFlags flags) {
    destroy();
    m_device = device;
    m_maxSets = maxSets;
    m_ratios = ratios;
    m_flags = flags;
    // 先创建一个初始池，避免首次 allocate 时才创建
    m_ready.push_back(createPool());
}

void DescriptorAllocator::destroy() {
    if (m_device != VK_NULL_HANDLE) {
        for (VkDescriptorPool pool : m_pools) {
            if (pool != VK_NULL_HANDLE) {
                vkDestroyDescriptorPool(m_device, pool, nullptr);
            }
        }
    }
    m_pools.clear();
    m_ready.clear();
    m_current = VK_NULL_HANDLE;
    m_device = VK_NULL_HANDLE;
    m_maxSets = 0;
    m_ratios.clear();
    m_flags = 0;
}

VkDescriptorPool DescriptorAllocator::createPool() {
    if (m_device == VK_NULL_HANDLE) return VK_NULL_HANDLE;

    std::vector<VkDescriptorPoolSize> sizes;
    sizes.reserve(m_ratios.size());
    for (const PoolSizeRatio& r : m_ratios) {
        VkDescriptorPoolSize size{};
        size.type = r.type;
        size.descriptorCount = static_cast<uint32_t>(
            std::max(1.0f, std::ceil(r.ratio * static_cast<float>(m_maxSets))));
        sizes.push_back(size);
    }

    VkDescriptorPoolCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    info.flags = m_flags;
    info.maxSets = m_maxSets;
    info.poolSizeCount = static_cast<uint32_t>(sizes.size());
    info.pPoolSizes = sizes.empty() ? nullptr : sizes.data();

    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (vkCreateDescriptorPool(m_device, &info, nullptr, &pool) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    m_pools.push_back(pool);
    return pool;
}

VkDescriptorSet DescriptorAllocator::allocate(VkDescriptorSetLayout layout, const void* pNext) {
    if (m_device == VK_NULL_HANDLE || layout == VK_NULL_HANDLE) return VK_NULL_HANDLE;

    auto tryAllocate = [&](VkDescriptorPool pool) -> VkDescriptorSet {
        VkDescriptorSetAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocInfo.pNext = pNext;
        allocInfo.descriptorPool = pool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        const VkResult res = vkAllocateDescriptorSets(m_device, &allocInfo, &set);
        if (res == VK_SUCCESS) return set;
        return VK_NULL_HANDLE;
    };

    if (m_current == VK_NULL_HANDLE) {
        if (m_ready.empty()) {
            VkDescriptorPool pool = createPool();
            if (pool == VK_NULL_HANDLE) return VK_NULL_HANDLE;
            m_ready.push_back(pool);
        }
        m_current = m_ready.back();
        m_ready.pop_back();
    }

    VkDescriptorSet set = tryAllocate(m_current);
    if (set != VK_NULL_HANDLE) return set;

    // 当前池耗尽/碎片化：换一个新池重试一次
    if (m_ready.empty()) {
        VkDescriptorPool pool = createPool();
        if (pool == VK_NULL_HANDLE) return VK_NULL_HANDLE;
        m_ready.push_back(pool);
    }
    m_current = m_ready.back();
    m_ready.pop_back();
    return tryAllocate(m_current);
}

void DescriptorAllocator::resetAll() {
    if (m_device == VK_NULL_HANDLE) return;
    for (VkDescriptorPool pool : m_pools) {
        if (pool != VK_NULL_HANDLE) {
            vkResetDescriptorPool(m_device, pool, 0);
        }
    }
    m_ready = m_pools;
    m_current = VK_NULL_HANDLE;
}

} // namespace render::vk
