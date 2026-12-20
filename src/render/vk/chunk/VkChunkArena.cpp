#include "VkChunkArena.h"
#include "../util/VkUtils.h"
#include "../VkContext.h"

#include <algorithm>
#include <iostream>

namespace render::vk {
namespace {
void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}
} // namespace

VkChunkArena::~VkChunkArena() {
    shutdown();
}

uint32_t VkChunkArena::oversizeTarget(uint32_t needed) {
    uint32_t target = needed + needed / 2;
    if (target > MAX_SLOT_INSTANCES) target = MAX_SLOT_INSTANCES;
    return target;
}

bool VkChunkArena::initialize(uint32_t initialInstances, VkUploadManager* uploadManager,
                              std::string* err) {
    if (m_buffer.valid()) return true;
    if (initialInstances == 0) initialInstances = 1u << 16;
    m_uploadManager = uploadManager;

    if (!m_buffer.create(static_cast<VkDeviceSize>(initialInstances) * kInstanceBytes,
                         VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                             VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         err)) {
        return false;
    }
    m_capacity = initialInstances;
    m_cursor = 0;
    m_inUse = 0;
    m_freeIntervals.clear();
    return true;
}

void VkChunkArena::shutdown() {
    m_buffer.destroy();
    m_capacity = 0;
    m_cursor = 0;
    m_inUse = 0;
    m_freeIntervals.clear();
    m_uploadManager = nullptr;
}

VkChunkArena::Slot VkChunkArena::allocate(uint32_t requestedInstances) {
    Slot slot{};
    if (requestedInstances == 0) return slot;
    if (requestedInstances > MAX_SLOT_INSTANCES) {
        std::cerr << "VkChunkArena::allocate: request " << requestedInstances
                  << " exceeds MAX_SLOT_INSTANCES " << MAX_SLOT_INSTANCES << std::endl;
        return slot;
    }

    const uint32_t target = oversizeTarget(requestedInstances);

    auto tryAllocFromFree = [&](uint32_t minSize) -> bool {
        auto bestIt = m_freeIntervals.end();
        for (auto it = m_freeIntervals.begin(); it != m_freeIntervals.end(); ++it) {
            if (it->second >= minSize) {
                if (bestIt == m_freeIntervals.end() || it->second < bestIt->second) {
                    bestIt = it;
                    if (it->second == minSize) break;
                }
            }
        }
        if (bestIt == m_freeIntervals.end()) return false;

        const uint32_t off = bestIt->first;
        const uint32_t size = bestIt->second;
        m_freeIntervals.erase(bestIt);

        const uint32_t allocSize = (size >= target) ? target : size;
        if (size > allocSize) {
            m_freeIntervals[off + allocSize] = size - allocSize;
        }
        slot.offset = off;
        slot.capacity = allocSize;
        slot.count = 0;
        m_inUse += allocSize;
        return true;
    };

    if (tryAllocFromFree(target)) return slot;
    if (target > requestedInstances && tryAllocFromFree(requestedInstances)) return slot;

    if (m_cursor + target > m_capacity) {
        uint32_t newCap = std::max(m_capacity * 2, m_capacity + target);
        if (!grow(newCap)) {
            std::cerr << "VkChunkArena: grow failed (cap=" << m_capacity
                      << ", need=" << target << ")\n";
            return Slot{};
        }
    }
    slot.offset = m_cursor;
    slot.capacity = target;
    slot.count = 0;
    m_cursor += target;
    m_inUse += target;
    return slot;
}

void VkChunkArena::free(const Slot& slot) {
    if (!slot.valid()) return;

    uint32_t off = slot.offset;
    uint32_t size = slot.capacity;

    // 与后继空闲区间合并
    auto next = m_freeIntervals.lower_bound(off);
    if (next != m_freeIntervals.end() && next->first == off + size) {
        size += next->second;
        m_freeIntervals.erase(next);
    }
    // 与前驱空闲区间合并
    auto prev = m_freeIntervals.lower_bound(off);
    if (prev != m_freeIntervals.begin()) {
        --prev;
        if (prev->first + prev->second == off) {
            off = prev->first;
            size += prev->second;
            m_freeIntervals.erase(prev);
        }
    }
    m_freeIntervals[off] = size;

    if (m_inUse >= slot.capacity) m_inUse -= slot.capacity;
    else m_inUse = 0;
}

bool VkChunkArena::grow(uint32_t newCapacity) {
    if (newCapacity <= m_capacity) return true;
    if (!isContextInitialized() || !m_uploadManager) return false;

    // 扩容是稀有路径：等待设备空闲，确保旧缓冲不再被在途帧读取，再拷贝旧内容
    vkDeviceWaitIdle(device());

    GpuBuffer newBuffer;
    std::string err;
    if (!newBuffer.create(static_cast<VkDeviceSize>(newCapacity) * kInstanceBytes,
                          VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          &err)) {
        std::cerr << "[VkChunkArena] grow 创建新缓冲失败: " << err << std::endl;
        return false;
    }

    if (m_buffer.valid() && m_capacity > 0) {
        const VkDeviceSize copyBytes =
            static_cast<VkDeviceSize>(m_capacity) * kInstanceBytes;
        const VkBuffer oldBuf = m_buffer.buffer();
        const VkBuffer newBuf = newBuffer.buffer();
        const bool ok = m_uploadManager->immediateSubmit([&](VkCommandBuffer cmd) {
            VkBufferCopy region{};
            region.srcOffset = 0;
            region.dstOffset = 0;
            region.size = copyBytes;
            vkCmdCopyBuffer(cmd, oldBuf, newBuf, 1, &region);
            cmdBufferBarrier(cmd, newBuf, 0, VK_WHOLE_SIZE,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                             VK_ACCESS_2_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                             VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT |
                                 VK_ACCESS_2_MEMORY_READ_BIT);
        }, &err);
        if (!ok) {
            std::cerr << "[VkChunkArena] grow 拷贝旧缓冲失败: " << err << std::endl;
            newBuffer.destroy();
            return false;
        }
    }

    m_buffer = std::move(newBuffer);
    m_capacity = newCapacity;
    return true;
}

uint32_t VkChunkArena::largestFreeBlock() const {
    uint32_t best = (m_cursor < m_capacity) ? (m_capacity - m_cursor) : 0;
    for (const auto& kv : m_freeIntervals) {
        if (kv.second > best) best = kv.second;
    }
    return best;
}

} // namespace render::vk
