#pragma once
#include <string>

// 渲染后端切换开关。
// 默认保持 OpenGL（完整渲染管线）；Vulkan 后端目前是最小骨架（清屏 + 全屏三角形）。
// 优先级：命令行 --render-backend 覆盖 > runtime_config.json 的 render_backend > 默认 opengl。
// 注意：后端在进程启动时解析一次并缓存，运行期（含配置文件热重载）不会切换。
enum class RenderBackend {
    OpenGL,
    Vulkan,
};

// 解析后端名：opengl/gl、vulkan/vk（大小写不敏感）。成功返回 true。
bool parseRenderBackendName(const std::string& name, RenderBackend* out);
const char* renderBackendName(RenderBackend backend);

// 命令行覆盖（解析命令行参数时调用，需早于首次 getActiveRenderBackend）。
void setRenderBackendOverride(RenderBackend backend);
void clearRenderBackendOverride();

// 返回本进程生效的渲染后端（首次调用时解析并缓存）。
RenderBackend getActiveRenderBackend();
