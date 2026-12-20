#pragma once
#include "ShadowConfig.h"
#include "../debug/TestHarnessConfig.h"
#include "../core.h"
#include "../Data.h"
#include "../chunk/BlockType.h"
#include <glm/glm.hpp>
#include <memory>
#include <string>
#include <vector>

struct GLFWwindow;
class Camera;
class ChunkManager;
class Player;
class NetManager;
class DroppedItemManager;
class UIManager;
struct ShadowDebugContext;
class TestLightScene;

// 渲染系统门面（后端中立）：
// 上层（World / Player / TestHarness）只通过本类与渲染层交互；内部按
// getActiveRenderBackend() 分派到 GlRenderSystem（OpenGL）或
// render::vk::VkRenderSystem（Vulkan）。具体 GPU 资源与 API 调用全部留在
// src/render/gl/ 与 src/render/vk/ 内部。
class RenderSystem {
public:
    // window：Vulkan 后端需要它创建 Surface/Swapchain；GL 后端不使用（仅 present 时使用）。
    RenderSystem(int screenWidth, int screenHeight, GLFWwindow* window = nullptr);
    ~RenderSystem();
    RenderSystem(const RenderSystem&) = delete;
    RenderSystem& operator=(const RenderSystem&) = delete;

    bool initialize();
    void render(ChunkManager& chunkManager,
        const glm::mat4& view,
        const glm::mat4& projection,
        std::shared_ptr<Camera> camera,
        float deltaTime,
        Player* player = nullptr,
        NetManager* netManager = nullptr,
        DroppedItemManager* droppedItems = nullptr);

    // 本帧上屏：GL 后端 glfwSwapBuffers；Vulkan 后端 vkQueuePresentKHR。
    void present();

    void setSelectedBlock(const glm::ivec3& blockPos);
    void clearSelectedBlock();

    void setLightDirection(const glm::vec3& direction);
    void setLightColor(const glm::vec3& color);
    void setLightIntensity(float intensity);
    void setAmbientColor(const glm::vec3& color);

    int getDrawCalls() const;
    int getTotalInstances() const;
    int getFrameIndex() const;
    int getScreenWidth() const;
    int getScreenHeight() const;
    float getSunIntensity() const;

    // UI
    void initUI();
    UIManager& getUIManager();
    void onFramebufferResize(int width, int height);
    void setScreenSize(int width, int height);

    // 粒子系统入口
    void toggleWeather();
    void emitBlockDebris(const glm::vec3& blockPosition, BlockType blockType, int count = 50);
    int getParticleCount() const;

    // ---- 世界时间控制（o/p/l + 8/9/0 按键）----
    void adjustTimeScale(float delta);
    void toggleSunMoving();
    void setWorldTime(float hour);
    void setSunMoving(bool moving);
    void setTimeScale(float s);
    float getTimeScale() const;
    float getWorldTime() const;
    bool isSunMoving() const;
    void setTimeExternallyDriven(bool v);
    bool isTimeExternallyDriven() const;

    // 取出并清空渲染层收集到的不致命异常（Vulkan：Validation Error；GL：空）。
    std::vector<std::string> drainRenderValidationErrors();

#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
    ShadowDebugContext* getShadowDebugContext();
    TestLightScene* getTestLights();
#endif

#if IMC_TEST_HARNESS
    // ---- 自动化测试接口 ----
    // 把指定 pass 输出读回并写成 PPM。pass：
    // final / lighting / position / normal / albedo / properties / depth / shadowvis / ao。
    bool capturePassToPPM(const std::string& pass, const std::string& path,
                          std::string* err = nullptr);
    bool dumpVsmState(const std::string& path);
    void requestVsmRebuild();
#endif

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
