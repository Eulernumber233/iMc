#pragma once
#include <volk.h>
#include <cstdint>
#include <string>

struct GLFWwindow;

// ── Dear ImGui Vulkan 后端封装（对应 GL 的 render/gl/GLContext debugUiBackend*）──
// 初始化 ImGui 上下文 + imgui_impl_glfw + imgui_impl_vulkan（dynamic rendering），
// 在持久 VkContext 的 Device/Queue 上工作。
// 绘制时机与 GL 不同：Vulkan 的帧命令在 RenderSystem 内部一次录制并提交，因此
// World 需要先调用 DebugUI::draw（NewFrame → 构建面板 → Render），把本帧 ImDrawData
// 挂在后端里；随后 VkRenderSystem::recordFrame 在 UI 之后调用 imguiBackendRecord，
// 在交换链图像的 dynamic rendering 内执行 ImGui_ImplVulkan_RenderDrawData。
namespace render::vk {

bool imguiBackendInit(GLFWwindow* window, std::string* err = nullptr);
void imguiBackendShutdown();
bool imguiBackendIsInitialized();

// 更新 VkRenderSystem 当前的交换链格式/图像数（initialize 与 recreateSwapchain 时调用）。
// 格式变化时重建 ImGui 主渲染管线；尚未初始化时只记录，待 imguiBackendInit 使用。
void imguiBackendSetSwapchainInfo(VkFormat format, uint32_t imageCount);

void imguiBackendNewFrame();
// ImGui::Render()：生成本帧绘制数据并标记待绘制（真正的 GPU 录制延迟到 recordFrame）。
void imguiBackendRender();
// 在已开始的 dynamic rendering 内记录 ImGui 绘制；无待绘制帧时直接返回。
void imguiBackendRecord(VkCommandBuffer cmd, VkExtent2D extent);

} // namespace render::vk
