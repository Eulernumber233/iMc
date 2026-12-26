#include "VkImGuiBackend.h"
#include "../VkContext.h"
#include "../VkGlfw.h"

#include "imgui/imgui.h"
#include "imgui/imgui_impl_glfw.h"
#include "imgui/imgui_impl_vulkan.h"

#include <algorithm>
#include <iostream>

namespace render::vk {
namespace {

struct ImGuiVkState {
    bool inited = false;
    bool frameRendered = false;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t imageCount = 0;
};

ImGuiVkState g_state;

void checkVkResult(VkResult err) {
    if (err != VK_SUCCESS) {
        std::cerr << "[VkImGui] Vulkan backend error: VkResult=" << static_cast<int>(err)
                  << std::endl;
    }
}

// 以当前记录的交换链格式初始化 ImGui Vulkan 后端（ImGui 上下文需已存在）。
bool initVulkanBackend(std::string* err) {
    if (g_state.format == VK_FORMAT_UNDEFINED) {
        if (err) *err = "VkImGui: 交换链格式尚未设置";
        return false;
    }
    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = VK_API_VERSION_1_3;
    info.Instance = instance();
    info.PhysicalDevice = physicalDevice();
    info.Device = device();
    info.QueueFamily = graphicsQueueFamily();
    info.Queue = graphicsQueue();
    info.DescriptorPool = VK_NULL_HANDLE;
    info.DescriptorPoolSize = 64;   // 后端内部创建带 FREE 标志的描述符池
    info.MinImageCount = 2;
    info.ImageCount = std::max<uint32_t>(2, g_state.imageCount);
    info.PipelineCache = VK_NULL_HANDLE;
    info.UseDynamicRendering = true;
    info.MinAllocationSize = 1024 * 1024;
    info.CheckVkResultFn = checkVkResult;

    // 动态渲染：主管线按交换链颜色格式创建（后端会深拷贝格式数组）
    VkFormat colorFormat = g_state.format;
    info.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    info.PipelineInfoMain.PipelineRenderingCreateInfo.sType =
        VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    info.PipelineInfoMain.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    info.PipelineInfoMain.PipelineRenderingCreateInfo.pColorAttachmentFormats = &colorFormat;

    if (!ImGui_ImplVulkan_Init(&info)) {
        if (err) *err = "ImGui_ImplVulkan_Init 失败";
        return false;
    }
    return true;
}

} // namespace

bool imguiBackendIsInitialized() {
    return g_state.inited;
}

bool imguiBackendInit(GLFWwindow* window, std::string* err) {
    if (g_state.inited) return true;
    if (!isContextInitialized()) {
        if (err) *err = "VkImGui: Vulkan 上下文未初始化";
        return false;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;   // 不生成 imgui.ini
    ImGui::StyleColorsDark();

    // install_callbacks = true：ImGui 安装自己的 GLFW 回调并链式转发给 World 已注册的回调
    ImGui_ImplGlfw_InitForVulkan(window, true);
    if (!initVulkanBackend(err)) {
        ImGui_ImplGlfw_Shutdown();
        ImGui::DestroyContext();
        return false;
    }
    g_state.inited = true;
    g_state.frameRendered = false;
    return true;
}

void imguiBackendShutdown() {
    if (!g_state.inited) return;
    if (isContextInitialized()) {
        vkDeviceWaitIdle(device());
    }
    ImGui_ImplVulkan_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    g_state.inited = false;
    g_state.frameRendered = false;
}

void imguiBackendSetSwapchainInfo(VkFormat format, uint32_t imageCount) {
    const bool formatChanged = (g_state.format != format);
    g_state.format = format;
    g_state.imageCount = std::max<uint32_t>(2, imageCount);
    if (!g_state.inited || !formatChanged) return;

    // 交换链格式变化：重建 ImGui 主渲染管线（旧管线在 recreateSwapchain 前已
    // vkDeviceWaitIdle，可安全销毁）。纹理与字体图集不受影响。
    ImGui_ImplVulkan_PipelineInfo pipelineInfo{};
    VkFormat colorFormat = g_state.format;
    pipelineInfo.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    pipelineInfo.PipelineRenderingCreateInfo.sType =
        VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    pipelineInfo.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    pipelineInfo.PipelineRenderingCreateInfo.pColorAttachmentFormats = &colorFormat;
    ImGui_ImplVulkan_CreateMainPipeline(&pipelineInfo);
}

void imguiBackendNewFrame() {
    if (!g_state.inited) return;
    ImGui_ImplVulkan_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGui::NewFrame();
}

void imguiBackendRender() {
    if (!g_state.inited) return;
    ImGui::Render();
    g_state.frameRendered = true;
}

void imguiBackendRecord(VkCommandBuffer cmd, VkExtent2D extent) {
    (void)extent;
    if (!g_state.inited || !g_state.frameRendered) return;
    ImDrawData* drawData = ImGui::GetDrawData();
    if (drawData) {
        ImGui_ImplVulkan_RenderDrawData(drawData, cmd);
    }
    g_state.frameRendered = false;
}

} // namespace render::vk
