#include "AutomationServer.h"
#if IMC_TEST_HARNESS

// ─────────────────────────────────────────────────────────────
// 自动化控制通道实现（P0）：winsock 非阻塞 TCP + JSON lines。
// 只绑 127.0.0.1；一帧处理一条命令，避免在渲染中途改变状态。
// 接口/调用方见 AutomationServer.h。
// ─────────────────────────────────────────────────────────────

// winsock2.h 必须早于 windows.h（本项目其它 TU 可能间接包含 windows.h）
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")

#include <cstring>
#include <iostream>

AutomationServer::~AutomationServer() {
    stop();
}

bool AutomationServer::start(uint16_t port, std::string* err) {
    if (m_listen != kInvalid) return true;

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        if (err) *err = "WSAStartup failed";
        return false;
    }
    m_wsaStarted = true;

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        if (err) *err = "socket() failed: " + std::to_string(WSAGetLastError());
        stop();
        return false;
    }

    BOOL yes = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(s, (const sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        if (err) *err = "bind(127.0.0.1:" + std::to_string(port) + ") failed: " +
                        std::to_string(WSAGetLastError());
        closesocket(s);
        stop();
        return false;
    }
    if (listen(s, 4) == SOCKET_ERROR) {
        if (err) *err = "listen() failed: " + std::to_string(WSAGetLastError());
        closesocket(s);
        stop();
        return false;
    }

    u_long nonBlocking = 1;
    ioctlsocket(s, FIONBIO, &nonBlocking);
    m_listen = (uintptr_t)s;
    return true;
}

void AutomationServer::closeClient() {
    if (m_client != kInvalid) {
        closesocket((SOCKET)m_client);
        m_client = kInvalid;
    }
    m_inBuf.clear();
    m_outBuf.clear();
}

void AutomationServer::stop() {
    closeClient();
    if (m_listen != kInvalid) {
        closesocket((SOCKET)m_listen);
        m_listen = kInvalid;
    }
    if (m_wsaStarted) {
        WSACleanup();
        m_wsaStarted = false;
    }
}

bool AutomationServer::isClientConnected() const {
    return m_client != kInvalid;
}

void AutomationServer::flush() {
    if (m_client == kInvalid || m_outBuf.empty()) return;

    SOCKET c = (SOCKET)m_client;
    size_t sent = 0;
    while (sent < m_outBuf.size()) {
        int n = send(c, m_outBuf.data() + sent, (int)(m_outBuf.size() - sent), 0);
        if (n > 0) {
            sent += (size_t)n;
        } else {
            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK) break;      // 下次再发
            closeClient();                       // 对端断开 / 错误
            return;
        }
    }
    if (sent > 0) m_outBuf.erase(0, sent);
}

void AutomationServer::sendRaw(const std::string& text) {
    if (m_client == kInvalid) return;
    m_outBuf += text;
    if (m_outBuf.empty() || m_outBuf.back() != '\n') m_outBuf += '\n';
    flush();
}

void AutomationServer::poll(const CommandHandler& handler) {
    if (m_listen == kInvalid) return;

    // 1. 没有客户端时尝试接受一个（仅 loopback）。
    if (m_client == kInvalid) {
        SOCKET c = accept((SOCKET)m_listen, nullptr, nullptr);
        if (c != INVALID_SOCKET) {
            u_long nonBlocking = 1;
            ioctlsocket(c, FIONBIO, &nonBlocking);
            m_client = (uintptr_t)c;
            m_inBuf.clear();
            m_outBuf.clear();
        } else {
            int e = WSAGetLastError();
            if (e != WSAEWOULDBLOCK) {
                // 接受失败不致命，下一帧再试
            }
            return;
        }
    }

    // 2. 读取所有可用字节（不处理，只入缓冲）。
    SOCKET c = (SOCKET)m_client;
    char buf[4096];
    for (;;) {
        int n = recv(c, buf, (int)sizeof(buf), 0);
        if (n > 0) {
            m_inBuf.append(buf, (size_t)n);
            if (m_inBuf.size() > (4u << 20)) {   // 4 MB 保护
                m_inBuf.clear();
                sendRaw("{\"id\":0,\"ok\":false,\"error\":\"command buffer overflow\"}");
            }
        } else if (n == 0) {
            closeClient();
            return;
        } else {
            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK) break;
            closeClient();
            return;
        }
    }

    // 3. 一帧只处理一条完整命令（保证顺序，且命令生效点固定在帧末）。
    size_t pos = m_inBuf.find('\n');
    if (pos != std::string::npos && handler) {
        std::string line = m_inBuf.substr(0, pos);
        m_inBuf.erase(0, pos + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) {
            std::string resp = handler(line);
            if (!resp.empty()) sendRaw(resp);
        }
    }

    // 4. 把之前积压的响应发出去。
    flush();
}

#endif // IMC_TEST_HARNESS
