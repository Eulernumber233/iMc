#pragma once
#include "VkContext.h"
#include "VkSwapchain.h"
#include "VkShader.h"
#include "util/VkResource.h"
#include "util/VkUploadManager.h"
#include "util/VkPipelineBuilder.h"
#include "util/VkDescriptorAllocator.h"
#include "chunk/VkChunkRenderer.h"
#include "passes/VkAoPass.h"
#include "passes/VkShadowPass.h"
#include "passes/VkVirtualShadowMap.h"
#include "passes/VkTaaPass.h"
#include "objects/VkForwardRenderer.h"
#include "ui/VkUIRenderer.h"
#include "../../debug/TestHarnessConfig.h"
#include "../debug/ShadowDebugContext.h"
#include "../../UI/UIManager.h"
#include "../../chunk/BlockType.h"

#include <glm/glm.hpp>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct GLFWwindow;
class Camera;
class ChunkManager;
class Player;
class NetManager;
class DroppedItemManager;

// Vulkan 版 RenderSystem（由 RenderSystem 门面驱动，运行在同一个 World 主循环中）。
// 当前进度（Step 3）：
//   1) G-Buffer 几何 pass：动态渲染（4 张颜色附件 + D32 深度），通过 VkChunkRenderer
//      以实例化 + GPU 视锥剔除 + vkCmdDrawIndexedIndirect 渲染真实区块地形；
//   2) 延迟光照 pass：全屏三角形采样 G-Buffer，输出到交换链；
//   3) 每帧把最终画面拷贝到 m_lastFrame，供测试台 capturePassToPPM("final") 读回；
//   4) 窗口 resize 重建交换链与 G-Buffer；时间/太阳状态与门面接口完整实现。
// 每个在途帧（kFrameOverlap）各自持有一套 G-Buffer、UBO 与 SSBO。
namespace render::vk {

class VkRenderSystem {
public:
    static constexpr uint32_t kFrameOverlap = VkChunkRenderer::kFrameOverlap;
    static constexpr float kTimeScaleMax = 6.0f;

    VkRenderSystem();
    ~VkRenderSystem();
    VkRenderSystem(const VkRenderSystem&) = delete;
    VkRenderSystem& operator=(const VkRenderSystem&) = delete;

    bool initialize(GLFWwindow* window, std::string* err = nullptr);
    void shutdown();
    bool isInitialized() const { return m_initialized; }

    // ---- 门面驱动的帧接口 ----
    void render(ChunkManager& chunkManager,
                const glm::mat4& view,
                const glm::mat4& projection,
                std::shared_ptr<Camera> camera,
                float deltaTime,
                Player* player = nullptr,
                NetManager* netManager = nullptr,
                DroppedItemManager* droppedItems = nullptr);
    void present();

    // ---- 状态/接口（与 GL 后端语义一致）----
    void setSelectedBlock(const glm::ivec3& blockPos) {
        m_selectedBlockPos = blockPos;
        m_hasSelectedBlock = true;
    }
    void clearSelectedBlock() { m_hasSelectedBlock = false; }

    void setLightDirection(const glm::vec3& direction) { m_lightDirection = direction; }
    void setLightColor(const glm::vec3& color) { m_lightColor = color; }
    void setLightIntensity(float intensity) { m_lightIntensity = intensity; }
    void setAmbientColor(const glm::vec3& color) { m_ambientColor = color; }

    int getDrawCalls() const { return m_chunkRenderer.getDrawCommandCount(); }
    int getTotalInstances() const { return m_chunkRenderer.getVisibleInstanceCount(); }
    int getFrameIndex() const { return (int)m_presentedFrames; }
    int getScreenWidth() const { return m_screenWidth; }
    int getScreenHeight() const { return m_screenHeight; }
    float getSunIntensity() const { return m_sunIntensity; }

    void initUI();
    UIManager& getUIManager() { return m_uiManager; }
    void onFramebufferResize(int width, int height);
    void setScreenSize(int width, int height);

    void toggleWeather() { m_forwardRenderer.toggleWeather(); }
    void emitBlockDebris(const glm::vec3& pos, BlockType t, int count = 50) {
        m_forwardRenderer.emitBlockDebris(pos, t, count);
    }
    int getParticleCount() const { return m_forwardRenderer.getParticleCount(); }

    // ---- 世界时间控制（与 GL 后端一致）----
    void adjustTimeScale(float delta) {
        m_timeScale = glm::clamp(m_timeScale + delta, -kTimeScaleMax, kTimeScaleMax);
    }
    void toggleSunMoving() { m_sunMoving = !m_sunMoving; }
    void setWorldTime(float hour) { m_worldTimeHours = glm::mod(hour, 24.0f); }
    void setSunMoving(bool moving) { m_sunMoving = moving; }
    void setTimeScale(float s) { m_timeScale = glm::clamp(s, -kTimeScaleMax, kTimeScaleMax); }
    float getTimeScale() const { return m_timeScale; }
    float getWorldTime() const { return m_worldTimeHours; }
    bool isSunMoving() const { return m_sunMoving; }
    void setTimeExternallyDriven(bool v) { m_timeExternallyDriven = v; }
    bool isTimeExternallyDriven() const { return m_timeExternallyDriven; }

    // 取出并清空 Validation Error 消息（自动化 stats 用）。
    std::vector<std::string> drainValidationErrors();

#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
    ShadowDebugContext* getShadowDebugContext() { return &m_shadowDebugCtx; }
    TestLightScene* getTestLights() { return m_testLights.get(); }
#endif

#if IMC_TEST_HARNESS
    bool capturePassToPPM(const std::string& pass, const std::string& path,
                          std::string* err = nullptr);
    bool dumpVsmState(const std::string& path);
    void requestVsmRebuild();
#endif

private:
    struct FrameData {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkSemaphore imageAvailable = VK_NULL_HANDLE;
        VkFence inFlightFence = VK_NULL_HANDLE;
        // AO 时域历史跨帧信号量：本帧提交完成时 signal，下一帧提交在 ALL_COMMANDS 等待，
        // 保证 ping-pong 历史读写（RAW/WAR）与布局转换跨提交同步。
        VkSemaphore aoHistory = VK_NULL_HANDLE;
        bool aoHistorySignaled = false;
    };

    // 一套 G-Buffer：4 张颜色附件 + 深度（每个在途帧一套）
    struct GBufferTargets {
        GpuImage color[4];
        GpuImage depth;
    };

    bool createFrameData(std::string* err);
    void destroyFrameData();
    bool createGBufferTargets(std::string* err);
    void destroyGBufferTargets();
    bool createDescriptorResources(std::string* err);
    void destroyDescriptorResources();
    bool updateLightingDescriptorSets(std::string* err);
    void updateLightingLightSets();
    // 每帧更新本帧槽延迟光照 set 1 binding 5（阴影可见度视图随时间域 ping-pong 变化）
    void updateLightingShadowBinding(uint32_t frameSlot);
    bool createPipelines(std::string* err);
    void destroyPipelines();
    bool recreateSwapchain(std::string* err);

    // 世界时间推进 + 太阳方向/强度/色温计算（与 GL 后端公式一致）
    void moveDirLight(float deltaTime);
    // CSM 静态帧签名：相机/太阳/几何/caster 均未变时跳过 CSM 深度重绘
    std::vector<uint8_t> m_lastCsmSig;
    bool m_lastCsmSigValid = false;

    void recordFrame(VkCommandBuffer cmd, uint32_t imageIndex, uint32_t frameSlot);
    bool readbackImageToPPM(VkImage image, VkFormat format, VkExtent2D extent,
                            bool gammaEncode, const std::string& path, std::string* err);
    bool readbackR16FToPPM(VkImage image, VkExtent2D extent, const std::string& path,
                           std::string* err);
    bool readbackR8ToPPM(VkImage image, VkExtent2D extent, const std::string& path,
                         std::string* err);
    // 通用多通道读回：RGBA16F（浮点→clamp→gamma 1/2.2）、RGBA8（原始字节）、D32 深度
    // （与 GL readTextureToPPM 的 float/深度分支语义一致）。old/restore 指定布局。
    bool readbackRGBA16FToPPM(VkImage image, VkExtent2D extent, VkImageLayout oldLayout,
                              VkImageLayout restoreLayout, const std::string& path,
                              std::string* err);
    bool readbackRGBA8ToPPM(VkImage image, VkExtent2D extent, VkImageLayout oldLayout,
                            VkImageLayout restoreLayout, const std::string& path,
                            std::string* err);
    bool readbackDepthToPPM(VkImage image, VkExtent2D extent, const std::string& path,
                            std::string* err);

    GLFWwindow* m_window = nullptr;
    bool m_initialized = false;
    int m_screenWidth = 0;
    int m_screenHeight = 0;

    VkSwapchain m_swapchain;
    FrameData m_frames[kFrameOverlap]{};
    GBufferTargets m_gBuffer[kFrameOverlap]{};

    // 最终画面副本（交换链图像每帧拷贝到这里，供测试台读回）
    GpuImage m_lastFrame;
    bool m_lastFrameHasData = false;

    // 延迟光照结果快照（每帧槽）：光照 pass 结束、正向 pass 叠加之前拷贝，
    // 供测试台 capturePassToPPM("lighting") 读回（GL 语义：不含正向/模型/粒子/描边）
    GpuImage m_lightingSnapshot[kFrameOverlap];
    bool m_lightingSnapshotValid[kFrameOverlap]{};

    // 场景深度快照（每帧槽，D32）：在正向 pass 之后、第一人称 pass 清深度之前拷贝，
    // 供 capturePassToPPM("depth") 读回场景 G-Buffer 深度（不含手部）
    GpuImage m_depthSnapshot[kFrameOverlap];
    bool m_depthSnapshotValid[kFrameOverlap]{};

    // 延迟光照着色器模块（SPIRV-Reflect 反射）
    ShaderModule m_lightingVert;
    ShaderModule m_lightingFrag;
    ReflectedLayout m_lightingLayout;

    // 延迟光照 pass 的 G-Buffer 采样资源
    VkSampler m_gBufferSampler = VK_NULL_HANDLE;
    VkSampler m_linearClampSampler = VK_NULL_HANDLE; // 阴影可见度采样（与 GL LINEAR 一致）
    DescriptorAllocator m_descriptorAllocator;
    VkDescriptorSet m_lightingSet0[kFrameOverlap]{}; // set 0: LightingUniforms UBO
    VkDescriptorSet m_lightingSet1[kFrameOverlap]{}; // set 1: G-Buffer + AO/阴影采样
    VkDescriptorSet m_lightingSet3[kFrameOverlap]{}; // set 3: 块光照 SSBO
    GpuBuffer m_lightingUniforms[kFrameOverlap];     // per-frame LightingUniforms
    GpuImage m_fallbackWhite;                        // 1x1 白色纹理（AO/阴影占位，Step 5/6 替换）
    uint32_t m_lastLightBufferGen = 0;

    // 上传辅助（一次性命令提交：纹理上传由 VkTextureMgr 负责）
    VkUploadManager m_uploadManager;

    // 延迟光照管线
    VkPipeline m_lightingPipeline = VK_NULL_HANDLE;
    VkFormat m_lightingPipelineFormat = VK_FORMAT_UNDEFINED;

    // 区块渲染器（arena / SSBO / 视锥剔除 compute / G-Buffer 实例化绘制）
    VkChunkRenderer m_chunkRenderer;

    // ---- GPU 时间戳诊断（环境变量 IMC_VK_GPUTIME 开启；用于定位各 pass GPU 耗时）----
    static constexpr int kGpuStampCount = 8;
    VkQueryPool m_gpuQueryPool = VK_NULL_HANDLE;
    float m_gpuTimestampPeriod = 0.0f;
    bool m_gpuTiming = false;
    bool m_gpuStampValid[kFrameOverlap]{};
    double m_gpuStampAccum[kGpuStampCount - 1]{};
    uint32_t m_gpuStampFrames = 0;

    // AO 管线（HBAO + 时域累积 + 模糊，Step 5）
    VkAoPass m_aoPass;

    // 阴影管线（CSM + PCSS + 时域累积，Step 6.1）
    VkShadowPass m_shadowPass;

    // VSM 虚拟阴影（Step 6.2）：shadow_mode == 1 时替代 CSM 生产单帧可见度，
    // 下游仍走 VkShadowPass 的时域累积 + 光照 set1 binding5。
    VkVirtualShadowMap m_vsm;
    bool m_vsmActiveThisFrame = false;

    // TAA / 合成 pass（Step 7）：composite RGBA16F 目标 + 历史 ping-pong + 输出到交换链
    VkTaaPass m_taaPass;

    // 正向渲染（Step 8）：模型 / 物品 / 掉落物 / 描边 / 测试灯光 / 图标生成
    VkForwardRenderer m_forwardRenderer;
#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
    std::unique_ptr<TestLightScene> m_testLights;
#endif
#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
    ShadowDebugContext m_shadowDebugCtx;
    void updateShadowDebugContext(bool vsmActive);
#endif

    // 帧循环状态
    uint32_t m_frameSlot = 0;
    uint32_t m_presentedFrames = 0;
    uint32_t m_frameIndex = 0;          // 已提交帧序号（HBAO 蓝噪声去相关 / 历史有效性）
    uint32_t m_lastRenderedSlot = 0;    // 最近一次成功提交所用的帧槽（测试读回 AO 用）
    bool m_hasRenderedFrame = false;
    bool m_pendingPresent = false;
    uint32_t m_pendingImageIndex = 0;

    // 时间 / 太阳状态
    float m_worldTimeHours = 9.0f;
    float m_timeScale = 0.02f;
    bool m_sunMoving = true;
    bool m_timeExternallyDriven = false;
    float m_sunIntensity = 1.0f;
    float m_sunWarmth = 0.0f;
    glm::vec3 m_sunDiffuseColor{ 1.0f };
    glm::vec3 m_lightDirection{ 0.5f, 1.0f, 0.3f };
    glm::vec3 m_lightColor{ 1.0f };
    float m_lightIntensity = 1.0f;
    glm::vec3 m_ambientColor{ 0.1f };
    glm::vec3 m_lightPos{ 30.0f, 100.0f, 0.0f };

    // 选中方块（后续正向描边 pass 使用）
    glm::ivec3 m_selectedBlockPos{ 0 };
    bool m_hasSelectedBlock = false;

    // UI 数据层 + Vulkan UI 渲染器（Step 9：准星 / hotbar / 背包 / 数字 / 图标）
    UIManager m_uiManager;
    VkUIRenderer m_uiRenderer;
};

} // namespace render::vk
