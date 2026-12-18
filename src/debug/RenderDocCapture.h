#pragma once
#include "TestHarnessConfig.h"
#if IMC_TEST_HARNESS

#include <cstdint>
#include <string>

// ─────────────────────────────────────────────────────────────
// RenderDoc 抓帧触发（P2）
// 用途：游戏被 renderdoccmd 注入启动后，通过 RenderDoc in-app API 在指定帧
//       精确触发抓帧；未注入时 initialize() 失败，测试台继续正常工作。
// 主要结构：动态加载 renderdoc.dll + RENDERDOC_GetAPI；暴露 triggerCapture/status。
// 调用方：TestHarness 的 renderdoc.capture / renderdoc.status 命令。
// 说明：头文件 renderdoc_app.h 来自 RenderDoc 官方（MIT），仅编译期使用。
// ─────────────────────────────────────────────────────────────
class RenderDocCapture {
public:
    ~RenderDocCapture();

    bool initialize(std::string* err = nullptr);
    void shutdown();

    bool available() const { return m_api != nullptr; }
    bool triggerCapture(uint32_t frames, std::string* err = nullptr);
    std::string statusJson() const;

private:
    void* m_module = nullptr;   // HMODULE
    void* m_api    = nullptr;   // RENDERDOC_API_1_6_0*
};
#endif
