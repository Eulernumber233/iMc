#pragma once

#include "World.h"

struct GLFWwindow;
#include "debug/TestHarnessConfig.h"
#include <string>
#include <cstdint>

struct CmdlineArgs {
    NetMode netMode = NetMode::None;
    uint16_t port = 0;
    std::string joinAddr;
    std::string worldName;
    int winPosX = -1;
    int winPosY = -1;
    std::string renderBackend;   // --render-backend opengl|vulkan（空 = 使用 runtime_config）
    std::string vkScreenshot;    // --vk-screenshot <path>：Vulkan 骨架截图后退出（调试）

#if IMC_TEST_HARNESS
    // 自动化测试启动参数（不影响未传这些参数时的行为）。
    bool     testMode = false;          // --test-mode
    bool     automation = false;        // --automation [port]
    uint16_t automationPort = 60012;
    bool     quickStart = false;        // 跳过交互菜单直接进世界
    bool     exitAfterWorld = false;    // 世界结束后退出进程
    bool     seedSet = false;
    uint64_t seed = 0;
    std::string savesRoot;              // --saves-root
    bool     noTemporal = false;        // --no-temporal
    bool     fixedDtEnabled = false;    // --fixed-dt
    float    fixedDt = 1.0f / 60.0f;
    float    exitAfterSeconds = -1.0f;  // --exit-after
    bool     lockInput = false;         // --lock-input：自动化时忽略物理输入
#endif
};

struct SessionConfig {
    std::string worldName;
    uint64_t seed = 0;
    bool isNewWorld = false;
    NetMode netMode = NetMode::None;
    uint16_t netPort = 0;
    std::string joinAddress;
};

class CliManager {
public:
    void parseCmdline(int argc, char* argv[]);

    int run();

private:
    CmdlineArgs m_cmdline;

    int readLineOrDefault(const std::string& prompt, int defaultVal);
    void parseAddr(const std::string& line, std::string& ip, uint16_t& port);

    bool showMainMenu(SessionConfig& cfg);
    bool doLanJoin(SessionConfig& cfg);
    bool doWorldSelect(SessionConfig& cfg);
    bool doNetworkMode(SessionConfig& cfg);

    bool initPersistentContext();
    void destroyPersistentContext();

    GLFWwindow* createWindow();
    void destroyWindow(GLFWwindow* window);

    int m_winPosX = -1, m_winPosY = -1;
    bool m_glfwInitialized = false;
    GLFWwindow* m_persistentCtx = nullptr;
};
