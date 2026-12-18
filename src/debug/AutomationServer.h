#pragma once
#include "TestHarnessConfig.h"
#if IMC_TEST_HARNESS

#include <cstdint>
#include <functional>
#include <string>

// ─────────────────────────────────────────────────────────────
// 自动化控制通道（P0）
// 用途：仅绑定 127.0.0.1 的非阻塞 TCP 服务器，承载 JSON-lines 命令/响应，
//       让外部 Python harness / agent 驱动相机、截图、读取运行数据。
// 主要结构：AutomationServer（listen/accept/recv/send，主线程每帧 poll 一次）。
// 调用方：TestHarness::endFrame（每帧 poll），命令处理由 TestHarness 注入。
// 说明：默认不启动（--automation 才启用）；不对外网暴露；一帧最多处理一条命令，
//       保证命令按到达顺序执行且不会在渲染中途改变状态。
// ─────────────────────────────────────────────────────────────
class AutomationServer {
public:
    using CommandHandler = std::function<std::string(const std::string& line)>;

    AutomationServer() = default;
    ~AutomationServer();

    bool start(uint16_t port, std::string* err = nullptr);
    void stop();

    // 每帧调用：接受新连接、读一条完整命令行、交给 handler、把返回值写回客户端。
    // handler 返回空字符串表示「该命令需要跨帧完成」，稍后由 TestHarness 调 sendRaw。
    void poll(const CommandHandler& handler);

    // 异步响应（wait / wait_until / camera.animate 完成时用）。
    void sendRaw(const std::string& text);

    bool isClientConnected() const;

private:
    static constexpr uintptr_t kInvalid = (uintptr_t)~uintptr_t(0);

    void flush();
    void closeClient();

    uintptr_t m_listen = kInvalid;
    uintptr_t m_client = kInvalid;
    bool      m_wsaStarted = false;
    std::string m_inBuf;
    std::string m_outBuf;
};
#endif
