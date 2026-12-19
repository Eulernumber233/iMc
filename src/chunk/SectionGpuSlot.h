#pragma once
#include <cstdint>

// Section 对应的 GPU arena slot 描述（API 中立的纯 POD）。
// 真正的 arena 分配器位于 src/render/chunk/ChunkArena；Section 仅缓存这份描述
// 供渲染层快速读取，不持有任何 GL/Vulkan 句柄。
struct SectionGpuSlot {
    uint32_t offset = 0;
    uint32_t capacity = 0;     // 实例数
    uint32_t count = 0;        // 实际有效实例数
    bool valid() const { return capacity > 0; }
};
