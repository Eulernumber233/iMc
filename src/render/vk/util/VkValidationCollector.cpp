#include "VkValidationCollector.h"
#include <iostream>

namespace render::vk {
namespace {

std::string formatMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                          VkDebugUtilsMessageTypeFlagsEXT type,
                          const VkDebugUtilsMessengerCallbackDataEXT* data) {
    const char* sev = "INFO";
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) sev = "ERROR";
    else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) sev = "WARN";

    const char* typ = "GENERAL";
    if (type & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT) typ = "VALIDATION";
    else if (type & VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT) typ = "PERF";

    std::string msg = std::string("[Vulkan][") + sev + "/" + typ + "] ";
    if (data) {
        if (data->pMessageIdName) {
            msg += data->pMessageIdName;
            msg += ": ";
        }
        if (data->pMessage) msg += data->pMessage;
    }
    return msg;
}

constexpr size_t kMaxPendingMessages = 256;

} // namespace

ValidationCollector& ValidationCollector::instance() {
    static ValidationCollector collector;
    return collector;
}

VKAPI_ATTR VkBool32 VKAPI_CALL ValidationCollector::debugCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT type,
    const VkDebugUtilsMessengerCallbackDataEXT* data,
    void* userData) {
    auto* self = static_cast<ValidationCollector*>(userData);
    if (!self) self = &instance();
    self->onMessage(severity, type, data);
    // 返回 VK_FALSE：不中止触发该消息的 Vulkan 调用
    return VK_FALSE;
}

void ValidationCollector::onMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                    VkDebugUtilsMessageTypeFlagsEXT type,
                                    const VkDebugUtilsMessengerCallbackDataEXT* data) {
    const bool isError = (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0;
    const bool isWarning = (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) != 0;
    if (!isError && !isWarning) {
        if (m_verbose) {
            std::lock_guard<std::mutex> lock(m_mutex);
            std::cerr << formatMessage(severity, type, data) << std::endl;
        }
        return;
    }

    const std::string text = formatMessage(severity, type, data);
    std::lock_guard<std::mutex> lock(m_mutex);
    if (isError) {
        ++m_totalErrors;
        if (m_pendingErrors.size() < kMaxPendingMessages) m_pendingErrors.push_back(text);
    } else {
        ++m_totalWarnings;
        if (m_pendingWarnings.size() < kMaxPendingMessages) m_pendingWarnings.push_back(text);
    }
    if (m_printToStderr) {
        std::cerr << text << std::endl;
    }
}

std::vector<std::string> ValidationCollector::drainErrors() {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<std::string> out;
    out.swap(m_pendingErrors);
    return out;
}

std::vector<std::string> ValidationCollector::drainWarnings() {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<std::string> out;
    out.swap(m_pendingWarnings);
    return out;
}

uint64_t ValidationCollector::totalErrors() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_totalErrors;
}

uint64_t ValidationCollector::totalWarnings() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_totalWarnings;
}

void ValidationCollector::printSummary() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_totalErrors == 0 && m_totalWarnings == 0) return;
    std::cerr << "[Vulkan][Validation] 累计: errors=" << m_totalErrors
              << " warnings=" << m_totalWarnings << std::endl;
}

void ValidationCollector::setPrintToStderr(bool v) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_printToStderr = v;
}

bool ValidationCollector::verbose() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_verbose;
}

void ValidationCollector::reset() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_pendingErrors.clear();
    m_pendingWarnings.clear();
    m_totalErrors = 0;
    m_totalWarnings = 0;
}

} // namespace render::vk
