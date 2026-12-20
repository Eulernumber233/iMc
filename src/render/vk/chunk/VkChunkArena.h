#pragma once
#include "../util/VkResource.h"
#include "../util/VkUploadManager.h"
#include "../../../chunk/SectionGpuSlot.h"
#include "../../../chunk/ChunkDimensions.h"

#include <cstdint>
#include <map>
#include <string>

// Vulkan 版区块 GPU 实例 arena（对应 GL 的 render/chunk/ChunkArena）：
//   - 所有 section 的 InstanceData（8 字节/条）共用一块大 VkBuffer（device-local，
//     VERTEX_BUFFER | TRANSFER_DST | TRANSFER_SRC）；
//   - 区间空闲表（offset → size）管理空闲块：allocate best-fit + 拆分，free 自动合并；
//   - 首次分配按 1.5x oversize（上限 MAX_SLOT_INSTANCES）；
//   - 容量不足时扩容：阻塞等待设备空闲 + 一次性命令拷贝旧内容到新缓冲（稀有路径）。
//
// 注意：本类只负责分配与缓冲生命周期，不直接执行上传；实际数据拷贝由
// VkChunkRenderer 通过 per-frame staging buffer + 帧首 vkCmdCopyBuffer 完成。
namespace render::vk {

class VkChunkArena {
public:
    using Slot = SectionGpuSlot;

    static constexpr uint32_t MAX_SLOT_INSTANCES = 12288;
    static constexpr VkDeviceSize kInstanceBytes = 8; // sizeof(InstanceData)

    VkChunkArena() = default;
    ~VkChunkArena();
    VkChunkArena(const VkChunkArena&) = delete;
    VkChunkArena& operator=(const VkChunkArena&) = delete;

    bool initialize(uint32_t initialInstances, VkUploadManager* uploadManager,
                    std::string* err = nullptr);
    void shutdown();

    // 申请一段空间（内部 oversize 1.5x）。失败返回无效 Slot。
    Slot allocate(uint32_t requestedInstances);
    void free(const Slot& slot);

    VkBuffer buffer() const { return m_buffer.buffer(); }
    bool valid() const { return m_buffer.valid(); }
    uint32_t capacity() const { return m_capacity; }
    uint32_t inUse() const { return m_inUse; }
    int freeBlockCount() const { return static_cast<int>(m_freeIntervals.size()); }
    uint32_t largestFreeBlock() const;

private:
    static uint32_t oversizeTarget(uint32_t needed);
    bool grow(uint32_t newCapacity);

    GpuBuffer m_buffer;
    VkUploadManager* m_uploadManager = nullptr;
    uint32_t m_capacity = 0;   // 总容量（实例数）
    uint32_t m_cursor = 0;     // 未切区起点
    uint32_t m_inUse = 0;      // 已分配总容量
    std::map<uint32_t, uint32_t> m_freeIntervals; // offset → size
};

} // namespace render::vk
