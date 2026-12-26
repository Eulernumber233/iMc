#pragma once
#include "TestHarnessConfig.h"
#if IMC_TEST_HARNESS

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <glm/glm.hpp>

#include "RenderDocCapture.h"

namespace Json { class Value; }

class World;
class Player;
class Camera;
class RenderSystem;
class ChunkManager;
class AutomationServer;
struct GLFWwindow;

// ─────────────────────────────────────────────────────────────
// 运行时测试台（P0/P1）
// 用途：在主线程执行外部 harness 发来的命令：相机/玩家控制、等待、截图、
//       读取 FPS/Profiler/区块/VSM 统计、导出 VSM 内部状态、增删测试实体。
// 主要结构：命令处理（JSON-lines）、跨帧等待/动画状态机、PPM 截图落盘。
// 调用方：World::run 每帧 beginFrame/endFrame；AutomationServer 转发命令行。
// 约束：所有 GL 操作都在主线程、renderSystem.render 之后执行；不触碰 worker 管线。
// ─────────────────────────────────────────────────────────────
class TestHarness {
public:
    TestHarness(World* world, GLFWwindow* window);
    ~TestHarness();

    bool initialize(uint16_t port, std::string* err = nullptr);
    void shutdown();

    // 帧首：更新 FPS、推进动画/等待、看门狗。
    void beginFrame(float deltaTime);
    // renderSystem.render 之后、UI/swap 之前：执行本帧的一条命令（截图可见当前帧）。
    void endFrame();

    bool isActive() const { return m_server != nullptr; }
    uint16_t port() const { return m_port; }

private:
    enum class AnimMode { None, Linear };

    struct AnimState {
        AnimMode mode = AnimMode::None;
        bool     timed = false;      // duration_sec 模式：按真实时间推进（模拟真实移动速度）
        double   startTime = 0.0;
        double   durationSec = 0.0;
        int      frame = 0;
        int      total = 0;
        glm::vec3 startEye{ 0.0f };
        glm::vec3 endEye{ 0.0f };
        float    startYaw = 0.0f, endYaw = 0.0f;
        float    startPitch = 0.0f, endPitch = 0.0f;
        bool     hasLookTarget = false;
        glm::vec3 lookTarget{ 0.0f };
    };

    // 连续帧截图状态（capture.burst）：在主线程每帧渲染后读回最终画面
    struct BurstState {
        bool        active = false;
        int         remaining = 0;
        int         total = 0;
        int         every = 1;
        int         counter = 0;
        int         captured = 0;
        std::string prefix;
        std::string pass = "final";
        std::vector<std::string> files;
        std::string error;
    };

    struct WaitUntil {
        bool active = false;
        int  loadedChunks = -1;
        int  activeChunks = -1;
        int  blockReady = -1;
        int  meshInFlight = -1;
        int  lightInFlight = -1;
        int  pendingLightChanges = -1;
        int  minFrame = -1;
        std::chrono::steady_clock::time_point start;
        double timeoutMs = 30000.0;
    };

    // 命令处理
    std::string handleCommand(const std::string& line);
    void        applyEyeAndLook(const glm::vec3& eye, const glm::vec3& target,
                                bool hasYaw, float yaw, bool hasPitch, float pitch);
    std::string buildStatsJson();
    bool        applyConfig(const std::string& key, const Json::Value& value,
                            bool& restartRequired);

    // 状态机
    void updateAnimation();
    void updateWaits();
    void sendPendingResponse();
    bool waitUntilSatisfied(int& loaded, int& active, int& blockReady,
                            int& meshInFlight, int& lightInFlight,
                            int& pendingLightChanges);

    World*         m_world = nullptr;
    GLFWwindow*    m_window = nullptr;
    std::unique_ptr<AutomationServer> m_server;
    uint16_t       m_port = 0;
    RenderDocCapture m_renderdoc;   // 仅被 renderdoccmd 注入启动时可用

    // FPS / 帧计数（独立于 World 的窗口标题显示）
    double   m_lastTime = 0.0;
    double   m_fpsAccum = 0.0;
    int      m_fpsFrames = 0;
    float    m_fps = 0.0f;
    float    m_realDelta = 0.0f;
    int64_t  m_frameCount = 0;
    double   m_startTime = 0.0;

    // 跨帧命令：响应在条件满足后再发给客户端
    bool        m_hasPendingResponse = false;
    std::string m_pendingResponse;
    int         m_pendingId = 0;
    std::string m_pendingKind;

    int m_waitRemaining = 0;
    WaitUntil m_waitUntil;
    AnimState m_anim;

    // 帧时间追踪（trace.start / trace.stop）
    bool               m_traceActive = false;
    std::vector<float> m_traceMs;
    BurstState         m_burst;
};

#endif // IMC_TEST_HARNESS
