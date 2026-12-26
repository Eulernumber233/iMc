#include "VkContext.h"
#include "VkGlfw.h"
#include "util/VkValidationCollector.h"
#include "../../RuntimeConfig.h"
#include <VkBootstrap.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

namespace render::vk {
namespace {

struct ContextState {
    bool initialized = false;
    vkb::Instance vkbInstance{};
    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT debugMessenger = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue graphicsQueue = VK_NULL_HANDLE;
    uint32_t graphicsQueueFamily = 0;
    VmaAllocator allocator = VK_NULL_HANDLE;
    VkPipelineCache pipelineCache = VK_NULL_HANDLE;
    VkContextInfo info{};
};

ContextState g_ctx;

const char* kPipelineCachePath = "cache/vk_pipeline_cache.bin";

VkPipelineCache createPipelineCache() {
    VkPipelineCacheCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;

    std::vector<uint8_t> initialData;
    if (!RuntimeConfig::get().forceRecompileShaders) {
        std::ifstream f(kPipelineCachePath, std::ios::binary | std::ios::ate);
        if (f) {
            const std::streamoff size = f.tellg();
            if (size > 0 && size <= 64 * 1024 * 1024) {
                initialData.resize(static_cast<size_t>(size));
                f.seekg(0);
                if (!f.read(reinterpret_cast<char*>(initialData.data()), size)) {
                    initialData.clear();
                }
            }
        }
        if (!initialData.empty()) {
            ci.initialDataSize = initialData.size();
            ci.pInitialData = initialData.data();
        }
    }

    VkPipelineCache cache = VK_NULL_HANDLE;
    VkResult res = vkCreatePipelineCache(g_ctx.device, &ci, nullptr, &cache);
    if (res != VK_SUCCESS && !initialData.empty()) {
        // 缓存文件与当前驱动/着色器不兼容时退回空缓存
        ci.initialDataSize = 0;
        ci.pInitialData = nullptr;
        res = vkCreatePipelineCache(g_ctx.device, &ci, nullptr, &cache);
    }
    if (res != VK_SUCCESS) return VK_NULL_HANDLE;
    return cache;
}

void savePipelineCache() {
    if (g_ctx.pipelineCache == VK_NULL_HANDLE || g_ctx.device == VK_NULL_HANDLE) return;
    size_t size = 0;
    if (vkGetPipelineCacheData(g_ctx.device, g_ctx.pipelineCache, &size, nullptr) != VK_SUCCESS ||
        size == 0) {
        return;
    }
    std::vector<uint8_t> data(size);
    if (vkGetPipelineCacheData(g_ctx.device, g_ctx.pipelineCache, &size, data.data()) != VK_SUCCESS ||
        size == 0) {
        return;
    }
    std::error_code ec;
    const std::filesystem::path path(kPipelineCachePath);
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::ofstream out(kPipelineCachePath, std::ios::binary | std::ios::trunc);
    if (!out) return;
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(size));
}

void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

bool createInstance(bool enableValidation, vkb::Instance& out, std::string* err) {
    vkb::InstanceBuilder builder;
    builder.set_app_name("iMc")
           .set_engine_name("iMc")
           .require_api_version(1, 3, 0);
    if (enableValidation) {
        // 不使用 VkBootstrap 的默认 messenger：由 ValidationCollector 的自定义回调
        // 收集 Error/Warning 到线程安全缓冲（日志 + 自动化 stats 用）。
        builder.request_validation_layers(true);
        builder.enable_extension(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    }

    auto ret = builder.build();
    if (!ret) {
        std::string msg = std::string("VkInstance 创建失败: ") + ret.error().message();
        if (ret.vk_result() != VK_SUCCESS) {
            msg += " (VkResult=" + std::to_string(static_cast<int>(ret.vk_result())) + ")";
        }
        setError(err, msg);
        return false;
    }
    out = std::move(ret.value());
    return true;
}

// 创建自定义 debug messenger（收集 Validation 消息）。调用前需已 volkLoadInstance。
bool createDebugMessenger(std::string* err) {
    if (!vkCreateDebugUtilsMessengerEXT) {
        setError(err, "vkCreateDebugUtilsMessengerEXT 不可用（未启用 VK_EXT_debug_utils）");
        return false;
    }
    VkDebugUtilsMessengerCreateInfoEXT ci{};
    ci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    ci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                         VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    ci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                     VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                     VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    ci.pfnUserCallback = ValidationCollector::debugCallback;
    ci.pUserData = &ValidationCollector::instance();
    VkResult res = vkCreateDebugUtilsMessengerEXT(g_ctx.instance, &ci, nullptr,
                                                  &g_ctx.debugMessenger);
    if (res != VK_SUCCESS) {
        g_ctx.debugMessenger = VK_NULL_HANDLE;
        setError(err, "vkCreateDebugUtilsMessengerEXT 失败 (VkResult=" +
                          std::to_string(static_cast<int>(res)) + ")");
        return false;
    }
    return true;
}

// 销毁 g_ctx 中已经创建的部分（也用于初始化中途失败的回滚）。幂等。
void destroyState() {
    if (g_ctx.debugMessenger != VK_NULL_HANDLE && g_ctx.instance != VK_NULL_HANDLE) {
        if (vkDestroyDebugUtilsMessengerEXT) {
            vkDestroyDebugUtilsMessengerEXT(g_ctx.instance, g_ctx.debugMessenger, nullptr);
        }
        g_ctx.debugMessenger = VK_NULL_HANDLE;
    }
    if (g_ctx.device != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(g_ctx.device);
        if (g_ctx.pipelineCache != VK_NULL_HANDLE) {
            vkDestroyPipelineCache(g_ctx.device, g_ctx.pipelineCache, nullptr);
            g_ctx.pipelineCache = VK_NULL_HANDLE;
        }
        if (g_ctx.allocator != VK_NULL_HANDLE) {
            vmaDestroyAllocator(g_ctx.allocator);
            g_ctx.allocator = VK_NULL_HANDLE;
        }
        vkDestroyDevice(g_ctx.device, nullptr);
        g_ctx.device = VK_NULL_HANDLE;
    } else if (g_ctx.allocator != VK_NULL_HANDLE) {
        vmaDestroyAllocator(g_ctx.allocator);
        g_ctx.allocator = VK_NULL_HANDLE;
    }

    if (g_ctx.instance != VK_NULL_HANDLE) {
        // vkb::destroy_instance 会先销毁 debug_messenger 再销毁 VkInstance
        vkb::destroy_instance(g_ctx.vkbInstance);
        g_ctx.instance = VK_NULL_HANDLE;
    }
    g_ctx = ContextState{};
}

} // namespace

bool initContext(std::string* err) {
    if (g_ctx.initialized) return true;

    if (volkInitialize() != VK_SUCCESS) {
        setError(err, "volkInitialize 失败：找不到 Vulkan 1.x loader (vulkan-1.dll)");
        return false;
    }
    if (volkGetInstanceVersion() < VK_API_VERSION_1_3) {
        setError(err, "系统 Vulkan loader 版本低于 1.3");
        return false;
    }

    bool enableValidation = RuntimeConfig::get().vulkanValidation;
    if (enableValidation) {
        // 也允许通过环境变量强制关闭（如 CI 无 Validation Layer 的机器）
    }

    vkb::Instance vkbInst;
    bool validationActive = enableValidation;
    if (!createInstance(enableValidation, vkbInst, err)) {
        if (!enableValidation) {
            destroyState();
            return false;
        }
        // 校验层不可用时降级重试，避免调试版无法启动
        std::cerr << "[Vulkan] 启用 Validation Layer 失败（" << (err ? *err : "") << "），降级关闭重试"
                  << std::endl;
        validationActive = false;
        if (!createInstance(false, vkbInst, err)) {
            destroyState();
            return false;
        }
    }
    g_ctx.vkbInstance = vkbInst;
    g_ctx.instance = vkbInst.instance;
    volkLoadInstance(g_ctx.instance);
    if (validationActive) {
        std::string messengerErr;
        if (!createDebugMessenger(&messengerErr)) {
            std::cerr << "[Vulkan] 创建 Validation messenger 失败（" << messengerErr
                      << "），Validation 关闭" << std::endl;
            validationActive = false;
        }
    }
    g_ctx.info.validationEnabled = validationActive;

    // 临时隐藏窗口 + Surface：只用于筛选支持 present 的物理设备/队列族，设备创建后销毁。
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    GLFWwindow* probeWindow = glfwCreateWindow(1, 1, "iMc vk probe", nullptr, nullptr);
    if (!probeWindow) {
        setError(err, "创建 Vulkan 探测窗口失败（GLFW）");
        destroyState();
        return false;
    }
    VkSurfaceKHR probeSurface = VK_NULL_HANDLE;
    if (glfwCreateWindowSurface(g_ctx.instance, probeWindow, nullptr, &probeSurface) != VK_SUCCESS) {
        glfwDestroyWindow(probeWindow);
        setError(err, "glfwCreateWindowSurface 失败");
        destroyState();
        return false;
    }

    auto cleanupProbe = [&](bool destroySurface) {
        if (destroySurface && probeSurface != VK_NULL_HANDLE) {
            vkDestroySurfaceKHR(g_ctx.instance, probeSurface, nullptr);
        }
        if (probeWindow) glfwDestroyWindow(probeWindow);
    };

    // 基础特性：各向异性过滤（方块纹理数组采样器使用，Step 2）、
    // 多重间接绘制与 firstInstance 偏移（区块 MDI，Step 3）
    VkPhysicalDeviceFeatures features{};
    features.samplerAnisotropy = VK_TRUE;
    features.multiDrawIndirect = VK_TRUE;
    features.drawIndirectFirstInstance = VK_TRUE;

    // Vulkan 1.1 特性：shaderDrawParameters 提供 gl_DrawID 等价（Step 3 区块间接绘制必需）
    VkPhysicalDeviceVulkan11Features features11{};
    features11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    features11.shaderDrawParameters = VK_TRUE;

    VkPhysicalDeviceVulkan13Features features13{};
    features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    features13.dynamicRendering = VK_TRUE;
    features13.synchronization2 = VK_TRUE;
    // 片元着色器 discard 会被 glslc 降级为 OpDemoteToHelperInvocation
    features13.shaderDemoteToHelperInvocation = VK_TRUE;

    vkb::PhysicalDeviceSelector selector{g_ctx.vkbInstance};
    auto physRet = selector.set_minimum_version(1, 3)
                           .set_required_features(features)
                           .set_required_features_11(features11)
                           .set_required_features_13(features13)
                           .set_surface(probeSurface)
                           .select();
    if (!physRet) {
        setError(err, std::string("选择 Vulkan 1.3 物理设备失败: ") + physRet.error().message());
        cleanupProbe(true);
        destroyState();
        return false;
    }
    vkb::PhysicalDevice phys = std::move(physRet.value());

    auto devRet = vkb::DeviceBuilder{phys}.build();
    if (!devRet) {
        setError(err, std::string("VkDevice 创建失败: ") + devRet.error().message());
        cleanupProbe(true);
        destroyState();
        return false;
    }
    vkb::Device vkbDevice = std::move(devRet.value());
    g_ctx.device = vkbDevice.device;
    g_ctx.physicalDevice = phys.physical_device;
    // 先加载 device 级函数指针，后续 vkGetDeviceQueue / vkDestroyDevice 等才能调用
    volkLoadDevice(g_ctx.device);

    // 骨架阶段要求存在一个同时支持 graphics + present 的队列族（桌面显卡基本都满足）。
    uint32_t chosenFamily = UINT32_MAX;
    const std::vector<VkQueueFamilyProperties> queueFamilies = phys.get_queue_families();
    for (uint32_t i = 0; i < static_cast<uint32_t>(queueFamilies.size()); ++i) {
        if (!(queueFamilies[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        VkBool32 presentSupport = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(g_ctx.physicalDevice, i, probeSurface, &presentSupport);
        if (presentSupport) {
            chosenFamily = i;
            break;
        }
    }
    cleanupProbe(true);
    if (chosenFamily == UINT32_MAX) {
        setError(err, "找不到同时支持 graphics 与 present 的队列族（骨架暂不支持独立 present 队列）");
        destroyState();
        return false;
    }
    g_ctx.graphicsQueueFamily = chosenFamily;
    // VkBootstrap DeviceBuilder 默认为所有队列族各创建 1 条队列（priority 1.0）
    vkGetDeviceQueue(g_ctx.device, chosenFamily, 0, &g_ctx.graphicsQueue);
    if (g_ctx.graphicsQueue == VK_NULL_HANDLE) {
        setError(err, "vkGetDeviceQueue 返回空队列");
        destroyState();
        return false;
    }

    // VMA：使用 volk 提供的两个解析入口，其余 Vulkan 函数由 VMA 动态获取
    VmaVulkanFunctions vmaFuncs{};
    vmaFuncs.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
    vmaFuncs.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
    VmaAllocatorCreateInfo allocatorInfo{};
    allocatorInfo.physicalDevice = g_ctx.physicalDevice;
    allocatorInfo.device = g_ctx.device;
    allocatorInfo.instance = g_ctx.instance;
    allocatorInfo.vulkanApiVersion = VK_API_VERSION_1_3;
    allocatorInfo.pVulkanFunctions = &vmaFuncs;
    if (vmaCreateAllocator(&allocatorInfo, &g_ctx.allocator) != VK_SUCCESS) {
        setError(err, "vmaCreateAllocator 失败");
        destroyState();
        return false;
    }

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(g_ctx.physicalDevice, &props);
    g_ctx.pipelineCache = createPipelineCache();

    g_ctx.info.deviceName = props.deviceName;
    g_ctx.info.apiVersion = props.apiVersion;
    g_ctx.info.validationEnabled = validationActive;

    std::cout << "[Vulkan] device: " << g_ctx.info.deviceName
              << " | api " << VK_API_VERSION_MAJOR(props.apiVersion) << "."
              << VK_API_VERSION_MINOR(props.apiVersion) << "."
              << VK_API_VERSION_PATCH(props.apiVersion)
              << " | validation=" << (g_ctx.info.validationEnabled ? "on" : "off")
              << " | queueFamily=" << g_ctx.graphicsQueueFamily << std::endl;

    g_ctx.initialized = true;
    return true;
}

void shutdownContext() {
    if (!g_ctx.initialized) return;
    g_ctx.initialized = false;
    savePipelineCache();
    destroyState();
    ValidationCollector::instance().printSummary();
}

bool isContextInitialized() { return g_ctx.initialized; }
VkInstance instance() { return g_ctx.instance; }
VkPhysicalDevice physicalDevice() { return g_ctx.physicalDevice; }
VkDevice device() { return g_ctx.device; }
VkQueue graphicsQueue() { return g_ctx.graphicsQueue; }
uint32_t graphicsQueueFamily() { return g_ctx.graphicsQueueFamily; }
VmaAllocator allocator() { return g_ctx.allocator; }
const VkContextInfo& contextInfo() { return g_ctx.info; }
VkPipelineCache pipelineCacheHandle() { return g_ctx.pipelineCache; }

} // namespace render::vk
