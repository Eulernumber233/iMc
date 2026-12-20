#pragma once
#include <volk.h>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// Vulkan Validation 消息收集器：自定义 debug messenger 回调把 Warning/Error
// 收集到线程安全缓冲，供日志输出与自动化测试台（替代 GL 的 pollGlErrors）。
namespace render::vk {

class ValidationCollector {
public:
    static ValidationCollector& instance();

    // 传给 vkCreateDebugUtilsMessengerEXT 的标准回调。
    static VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(
        VkDebugUtilsMessageSeverityFlagBitsEXT severity,
        VkDebugUtilsMessageTypeFlagsEXT type,
        const VkDebugUtilsMessengerCallbackDataEXT* data,
        void* userData);

    void onMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                   VkDebugUtilsMessageTypeFlagsEXT type,
                   const VkDebugUtilsMessengerCallbackDataEXT* data);

    // 取出并清空自上次 drain 以来的 Error / Warning 消息（自动化 stats 用）。
    std::vector<std::string> drainErrors();
    std::vector<std::string> drainWarnings();

    // 自进程启动以来累计计数（不随 drain 清空）。
    uint64_t totalErrors() const;
    uint64_t totalWarnings() const;

    // 当存在未 drain 的错误且尚未打印时，打印到 stderr 并清空待打印信息。
    void printSummary() const;

    // 是否把收到的 Error/Warning 即时打印到 stderr（默认 true）。
    void setPrintToStderr(bool v);
    bool verbose() const;

    // 清空所有累计信息（测试/重置用）。
    void reset();

private:
    ValidationCollector() = default;

    mutable std::mutex m_mutex;
    std::vector<std::string> m_pendingErrors;
    std::vector<std::string> m_pendingWarnings;
    uint64_t m_totalErrors = 0;
    uint64_t m_totalWarnings = 0;
    bool m_printToStderr = true;
    bool m_verbose = false;
};

} // namespace render::vk
