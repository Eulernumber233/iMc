#pragma once
#include <cstdint>

// 渲染资源句柄：API 中立的不透明类型，供游戏/世界/UI 等上层持有与传递。
// 具体的 GLuint / Vulkan 对象只在 src/render/ 内部解释，上层不接触 GPU API 类型。
template <typename Tag>
struct RenderHandle {
    uint32_t id = 0;
    bool valid() const { return id != 0; }
    explicit operator bool() const { return id != 0; }
    bool operator==(const RenderHandle& o) const { return id == o.id; }
    bool operator!=(const RenderHandle& o) const { return id != o.id; }
};

struct TextureHandleTag {};
struct BufferHandleTag {};
struct MeshHandleTag {};
struct ShaderHandleTag {};
struct PipelineHandleTag {};

using TextureHandle  = RenderHandle<TextureHandleTag>;
using BufferHandle   = RenderHandle<BufferHandleTag>;
using MeshHandle     = RenderHandle<MeshHandleTag>;
using ShaderHandle   = RenderHandle<ShaderHandleTag>;
using PipelineHandle = RenderHandle<PipelineHandleTag>;
