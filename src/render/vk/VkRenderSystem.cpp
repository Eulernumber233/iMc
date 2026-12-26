#include "VkRenderSystem.h"
#include "VkGlfw.h"
#include "util/VkUtils.h"
#include "util/VkDebugLabels.h"
#include "util/VkValidationCollector.h"
#include "util/VkProjection.h"
#include "objects/VkTextureMgr.h"
#include "ui/VkImGuiBackend.h"
#include "../../RuntimeConfig.h"
#include "../../Camera.h"
#include "../../debug/Profiler.h"
#include "../../collision/PhysicsConstants.h"
#include "../../Player.h"
#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
#include "../debug/TestLights.h"
#endif

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <cmath>
#include <cstdlib>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

namespace render::vk {
namespace {

constexpr uint32_t kGBufferColorCount = 3;
// G-Buffer 颜色附件格式（已移除 gPosition：世界坐标统一由深度重建）
const VkFormat kGBufferColorFormats[kGBufferColorCount] = {
    VK_FORMAT_R16G16B16A16_SFLOAT, // location 0: gNormal
    VK_FORMAT_R8G8B8A8_UNORM,      // location 1: gAlbedo
    VK_FORMAT_R8G8B8A8_UNORM,      // location 2: gProperties
};
constexpr VkFormat kGBufferDepthFormat = VK_FORMAT_D32_SFLOAT;

// 延迟光照片元着色器在 set 0 上的 5 个 G-Buffer 采样绑定
constexpr uint32_t kLightingBindingCount = 5;

// 须与 shader/vk/deferred_lighting.frag 中的 LightingUniforms（std140）一致
constexpr int kMaxPointLights = 4;
struct LightingUniforms {
    glm::mat4 invProjection;
    glm::mat4 invView;
    glm::vec4 sunShineAmbient;
    glm::vec4 sunShineDiffuse;
    glm::vec4 sunShineDir;
    glm::vec4 sunShinePos;
    glm::vec4 viewPosAo;          // xyz = 相机位置, w = aoStrength
    glm::vec4 camSecMin;
    glm::vec4 camSecRange;
    glm::vec4 sunShineIntensity;
    glm::ivec4 pointLightCount;
    glm::vec4 pointLightPos[kMaxPointLights];
    glm::vec4 pointLightColor[kMaxPointLights];
    glm::vec4 pointLightParams[kMaxPointLights];
};
static_assert(sizeof(LightingUniforms) == 464,
              "LightingUniforms 布局须与 std140 着色器结构体一致");

void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

// Halton 低差异序列：base 进制的 radical inverse
float haltonRadicalInverse(unsigned i, unsigned base) {
    float f = 1.0f, r = 0.0f;
    while (i > 0) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
        i /= base;
    }
    return r;
}

// Halton(2,3) 亚像素抖动，返回 NDC 单位偏移（与 GL GlRenderSystem::haltonJitterNDC 一致）
glm::vec2 haltonJitterNDC(unsigned frameIndex, int w, int h) {
    const unsigned kSeqLen = 8;
    const unsigned idx = (frameIndex % kSeqLen) + 1;
    const float jx = haltonRadicalInverse(idx, 2) - 0.5f;
    const float jy = haltonRadicalInverse(idx, 3) - 0.5f;
    return glm::vec2(jx * 2.0f / static_cast<float>(w), jy * 2.0f / static_cast<float>(h));
}

// IEEE 754 binary16 → float（R16F 读回用）
float halfToFloat(uint16_t h) {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            // 次正规数：归一化尾数
            exp = 127 - 15 + 1;
            while ((mant & 0x400u) == 0) {
                mant <<= 1;
                --exp;
            }
            mant &= 0x3FFu;
            bits = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

// 把 4 字节/像素的读回缓冲（BGRA 或 RGBA）写成二进制 PPM (P6)
bool writePPMFromPixels(const void* pixels, VkExtent2D extent, VkFormat format,
                        bool gammaEncode, const std::string& path, std::string* err) {
    const bool isBgra = (format == VK_FORMAT_B8G8R8A8_UNORM ||
                         format == VK_FORMAT_B8G8R8A8_SRGB);
    const bool isRgba = (format == VK_FORMAT_R8G8B8A8_UNORM ||
                         format == VK_FORMAT_R8G8B8A8_SRGB);
    if (!isBgra && !isRgba) {
        setError(err, "截图不支持的交换链格式: " + std::to_string(static_cast<int>(format)));
        return false;
    }

    std::filesystem::path outPath(path);
    std::error_code ec;
    if (outPath.has_parent_path()) {
        std::filesystem::create_directories(outPath.parent_path(), ec);
    }
    std::ofstream ofs(path, std::ios::binary);
    if (!ofs) {
        setError(err, "无法写入截图文件: " + path);
        return false;
    }

    char header[64];
    const int headerLen = std::snprintf(header, sizeof(header), "P6\n%u %u\n255\n",
                                        extent.width, extent.height);
    ofs.write(header, headerLen);

    const uint8_t* src = static_cast<const uint8_t*>(pixels);
    std::vector<uint8_t> row(static_cast<size_t>(extent.width) * 3);
    for (uint32_t y = 0; y < extent.height; ++y) {
        const uint8_t* px = src + static_cast<size_t>(y) * extent.width * 4;
        for (uint32_t x = 0; x < extent.width; ++x) {
            const uint8_t* p = px + static_cast<size_t>(x) * 4;
            uint8_t r, g, b;
            if (isBgra) {
                b = p[0]; g = p[1]; r = p[2];
            } else {
                r = p[0]; g = p[1]; b = p[2];
            }
            if (gammaEncode) {
                // 与 GL 测试台读回 float 目标一致：线性 → 近似 sRGB，便于肉眼/对比
                auto enc = [](uint8_t v) -> uint8_t {
                    const float lin = static_cast<float>(v) / 255.0f;
                    const float srgb = std::pow(lin, 1.0f / 2.2f);
                    return static_cast<uint8_t>(srgb * 255.0f + 0.5f);
                };
                r = enc(r); g = enc(g); b = enc(b);
            }
            row[x * 3 + 0] = r;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = b;
        }
        ofs.write(reinterpret_cast<const char*>(row.data()),
                  static_cast<std::streamsize>(row.size()));
    }

    if (!ofs.good()) {
        setError(err, "写入截图文件失败: " + path);
        return false;
    }
    return true;
}

} // namespace

VkRenderSystem::VkRenderSystem() = default;

VkRenderSystem::~VkRenderSystem() {
    shutdown();
}

// ============================================================================
// 初始化 / 销毁
// ============================================================================

bool VkRenderSystem::initialize(GLFWwindow* window, std::string* err) {
    shutdown();
    m_window = window;
    if (!m_window) {
        setError(err, "VkRenderSystem::initialize: window 为空");
        return false;
    }

    do {
        m_swapchain.setVsync(RuntimeConfig::get().vulkanVsync);
        if (!m_swapchain.init(window, err)) break;
        if (!createFrameData(err)) break;
        if (!m_uploadManager.init(err)) break;

        // 可选 GPU 时间戳诊断（IMC_VK_GPUTIME 环境变量）
        {
            char* envVal = nullptr;
            size_t envLen = 0;
            _dupenv_s(&envVal, &envLen, "IMC_VK_GPUTIME");
            const bool wantGpuTime = (envVal != nullptr);
            std::free(envVal);
            if (wantGpuTime) {
                VkPhysicalDeviceProperties props{};
                vkGetPhysicalDeviceProperties(physicalDevice(), &props);
                uint32_t qfCount = 0;
                vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice(), &qfCount, nullptr);
                std::vector<VkQueueFamilyProperties> qfProps(qfCount);
                vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice(), &qfCount, qfProps.data());
                const uint32_t qf = graphicsQueueFamily();
                const bool queueSupportsTs = qf < qfCount &&
                    qfProps[qf].timestampValidBits > 0 && props.limits.timestampPeriod > 0.0f;
                if (queueSupportsTs) {
                    VkQueryPoolCreateInfo qp{};
                    qp.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
                    qp.queryType = VK_QUERY_TYPE_TIMESTAMP;
                    qp.queryCount = kFrameOverlap * kGpuStampCount;
                    if (vkCreateQueryPool(device(), &qp, nullptr, &m_gpuQueryPool) == VK_SUCCESS) {
                        m_gpuTimestampPeriod = props.limits.timestampPeriod;
                        m_gpuTiming = true;
                        for (int i = 0; i < kFrameOverlap; ++i) m_gpuStampValid[i] = false;
                        for (int i = 0; i < kGpuStampCount - 1; ++i) m_gpuStampAccum[i] = 0.0;
                        m_gpuStampFrames = 0;
                        std::cout << "[Vulkan] GPU 时间戳诊断已开启（IMC_VK_GPUTIME）" << std::endl;
                    }
                }
            }
        }

        if (!m_lightingVert.init(device(), "shader/spv/deferred_lighting.vert.spv",
                                 VK_SHADER_STAGE_VERTEX_BIT, err)) break;
        if (!m_lightingFrag.init(device(), "shader/spv/deferred_lighting.frag.spv",
                                 VK_SHADER_STAGE_FRAGMENT_BIT, err)) break;
        m_lightingVert.printReflection();
        m_lightingFrag.printReflection();

        if (!createDescriptorResources(err)) break;
        if (!createGBufferTargets(err)) break;

        // AO 管线（Step 5）：HBAO + 时域累积 + 模糊；输入描述符随后绑定 G-Buffer 视图
        if (!m_aoPass.initialize(&m_uploadManager, m_swapchain.extent(), err)) break;
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_aoPass.updateGBufferInputs(slot, m_gBuffer[slot].depth.view(),
                                         m_gBuffer[slot].color[0].view());
        }

        // 阴影管线（Step 6.1）：CSM 深度 + PCSS 可见度 + 时域累积（与 AO 共用蓝噪声）
        if (!m_shadowPass.initialize(&m_uploadManager, m_swapchain.extent(),
                                     m_aoPass.blueNoiseView(), m_aoPass.blueNoiseSampler(),
                                     err)) {
            break;
        }
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_shadowPass.updateGBufferInputs(slot, m_gBuffer[slot].depth.view(),
                                             m_gBuffer[slot].color[0].view());
        }

        // VSM 虚拟阴影（Step 6.2）：GPU 页标记 + 逐页深度 + PCSS 可见度
        if (!m_vsm.initialize(&m_uploadManager, m_swapchain.extent(),
                              m_aoPass.blueNoiseView(), m_aoPass.blueNoiseSampler(), err)) {
            break;
        }
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_vsm.updateGBufferInputs(slot, m_gBuffer[slot].depth.view(),
                                      m_gBuffer[slot].color[0].view());
        }
#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
        m_shadowDebugCtx.runtime = &RuntimeConfig::getMutable();
        m_testLights = std::make_unique<TestLightScene>();
        if (!m_testLights->initializeDataOnly()) {
            setError(err, "VkRenderSystem: TestLightScene 数据初始化失败");
            break;
        }
        m_shadowDebugCtx.testLights = m_testLights.get();
#endif

        // TAA / 合成（Step 7）：composite RGBA16F + 历史 ping-pong + 输出到交换链
        if (!m_taaPass.initialize(&m_uploadManager, m_swapchain.extent(),
                                  m_swapchain.format(), err)) {
            break;
        }
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_taaPass.updateGBufferInputs(slot, m_gBuffer[slot].depth.view());
        }

        // 正向渲染器（Step 8）：模型/物品/掉落物/描边/测试灯光/方块图标
        if (!m_forwardRenderer.initialize(&m_uploadManager, m_swapchain.extent(),
                                          m_swapchain.format(), m_shadowPass.csmDepthView(),
                                          m_shadowPass.shadowMapSampler(),
                                          m_aoPass.blueNoiseView(),
                                          m_aoPass.blueNoiseSampler(), err)) {
            break;
        }

        // UI 渲染器（Step 9）：准星 / hotbar / 背包 / 数字 / 物品图标
        if (!m_uiRenderer.initialize(&m_uploadManager, m_swapchain.format(), err)) break;
        // 把交换链格式/图像数告知 ImGui Vulkan 后端（DebugUI::init 随后使用）
        imguiBackendSetSwapchainInfo(m_swapchain.format(), m_swapchain.imageCount());

        if (!createPipelines(err)) break;

        // 真实区块渲染器（Step 3）：方块纹理数组来自持久上下文的 VkTextureMgr
        std::vector<VkFormat> gbFormats(kGBufferColorFormats,
                                        kGBufferColorFormats + kGBufferColorCount);
        if (!m_chunkRenderer.initialize(&VkTextureMgr::instance(), gbFormats,
                                        kGBufferDepthFormat,
                                        RuntimeConfig::get().renderRadius, err)) {
            break;
        }
        if (!updateLightingDescriptorSets(err)) break;
        m_lastLightBufferGen = m_chunkRenderer.lightBufferGeneration();

        m_screenWidth = static_cast<int>(m_swapchain.extent().width);
        m_screenHeight = static_cast<int>(m_swapchain.extent().height);
        initUI();

        const RuntimeConfig& cfg = RuntimeConfig::get();
        m_worldTimeHours = cfg.startTimeHours;
        m_timeScale = cfg.timeScale;
        moveDirLight(0.0f);

        m_initialized = true;
        std::cout << "[Vulkan] VkRenderSystem 初始化完成（真实区块 G-Buffer）： "
                  << m_swapchain.extent().width << "x" << m_swapchain.extent().height << std::endl;
        return true;
    } while (false);

    shutdown();
    return false;
}

void VkRenderSystem::shutdown() {
    if (isContextInitialized()) {
        vkDeviceWaitIdle(device());
    }
    destroyPipelines();
    m_uiRenderer.shutdown();
    m_forwardRenderer.shutdown();
#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
    m_testLights.reset();
#endif
    m_vsm.shutdown();
    m_vsmActiveThisFrame = false;
    m_chunkRenderer.shutdown();
    m_shadowPass.shutdown();
    m_aoPass.shutdown();
    m_taaPass.shutdown();
    destroyDescriptorResources();
    if (isContextInitialized()) {
        if (m_gpuQueryPool != VK_NULL_HANDLE) {
            vkDestroyQueryPool(device(), m_gpuQueryPool, nullptr);
            m_gpuQueryPool = VK_NULL_HANDLE;
        }
        m_gpuTiming = false;
        for (int i = 0; i < kFrameOverlap; ++i) m_gpuStampValid[i] = false;
        m_lightingVert.destroy();
        m_lightingFrag.destroy();
        m_lightingLayout.destroy(device());
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_lightingUniforms[slot].destroy();
        }
        m_fallbackWhite.destroy();
        destroyGBufferTargets();
        destroyFrameData();
        m_uploadManager.shutdown();
    }
    m_swapchain.shutdown();
    m_uiManager.shutdown();
    m_window = nullptr;
    m_initialized = false;
    m_frameSlot = 0;
    m_presentedFrames = 0;
    m_frameIndex = 0;
    m_lastRenderedSlot = 0;
    m_hasRenderedFrame = false;
    m_pendingPresent = false;
}

void VkRenderSystem::initUI() {
    m_uiManager.initialize(m_screenWidth, m_screenHeight);

    auto crosshair = std::make_shared<UIImage>("crosshair");
    crosshair->setSize(40, 40);
    crosshair->setPosition(m_screenWidth * 0.5f, m_screenHeight * 0.5f);
    crosshair->setColor(1.0f, 1.0f, 1.0f, 1.0f);
    crosshair->anchor = glm::vec2(0.5f);
    crosshair->zIndex = 100;
    crosshair->loadTextureByTextureName("crosshair");
    m_uiManager.addComponent(crosshair);
}

void VkRenderSystem::onFramebufferResize(int width, int height) {
    setScreenSize(width, height);
}

void VkRenderSystem::setScreenSize(int width, int height) {
    if (width <= 0 || height <= 0) return;
    m_screenWidth = width;
    m_screenHeight = height;
    m_uiManager.onScreenResize(width, height);
}

void VkRenderSystem::moveDirLight(float deltaTime) {
    if (m_sunMoving && !m_timeExternallyDriven) {
        m_worldTimeHours += m_timeScale * deltaTime;
        m_worldTimeHours = glm::mod(m_worldTimeHours, 24.0f);
        if (m_worldTimeHours < 0.0f) m_worldTimeHours += 24.0f;
    }
    const float TWO_PI = 6.2831853f;
    const float angle = (m_worldTimeHours / 24.0f) * TWO_PI - TWO_PI * 0.25f;

    const float R = 100.0f;
    m_lightPos.x = 30.0f;
    m_lightPos.y = R * sin(angle);
    m_lightPos.z = R * cos(angle);
    m_lightDirection = glm::normalize(glm::vec3(0.0f) - m_lightPos);

    const float sinElev = sin(angle);
    m_sunIntensity = glm::smoothstep(-0.05f, 0.1f, sinElev);
    m_sunWarmth = 1.0f - glm::smoothstep(0.05f, 0.35f, sinElev);
    const glm::vec3 coolWhite(1.00f, 0.97f, 0.92f);
    const glm::vec3 warmOrange(1.00f, 0.55f, 0.25f);
    m_sunDiffuseColor = glm::mix(coolWhite, warmOrange, m_sunWarmth);
}

bool VkRenderSystem::createFrameData(std::string* err) {
    VkDevice dev = device();
    for (uint32_t i = 0; i < kFrameOverlap; ++i) {
        FrameData& f = m_frames[i];

        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = graphicsQueueFamily();
        if (vkCreateCommandPool(dev, &poolInfo, nullptr, &f.pool) != VK_SUCCESS) {
            setError(err, "vkCreateCommandPool 失败");
            return false;
        }

        VkCommandBufferAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocInfo.commandPool = f.pool;
        allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocInfo.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(dev, &allocInfo, &f.cmd) != VK_SUCCESS) {
            setError(err, "vkAllocateCommandBuffers 失败");
            return false;
        }

        VkSemaphoreCreateInfo semInfo{};
        semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        if (vkCreateSemaphore(dev, &semInfo, nullptr, &f.imageAvailable) != VK_SUCCESS) {
            setError(err, "vkCreateSemaphore 失败");
            return false;
        }

        VkFenceCreateInfo fenceInfo{};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (vkCreateFence(dev, &fenceInfo, nullptr, &f.inFlightFence) != VK_SUCCESS) {
            setError(err, "vkCreateFence 失败");
            return false;
        }

        // AO 时域历史跨帧同步信号量（初始未信号）
        if (vkCreateSemaphore(dev, &semInfo, nullptr, &f.aoHistory) != VK_SUCCESS) {
            setError(err, "vkCreateSemaphore(aoHistory) 失败");
            return false;
        }
        f.aoHistorySignaled = false;
    }
    return true;
}

void VkRenderSystem::destroyFrameData() {
    VkDevice dev = device();
    for (uint32_t i = 0; i < kFrameOverlap; ++i) {
        FrameData& f = m_frames[i];
        if (f.inFlightFence != VK_NULL_HANDLE) {
            vkDestroyFence(dev, f.inFlightFence, nullptr);
            f.inFlightFence = VK_NULL_HANDLE;
        }
        if (f.imageAvailable != VK_NULL_HANDLE) {
            vkDestroySemaphore(dev, f.imageAvailable, nullptr);
            f.imageAvailable = VK_NULL_HANDLE;
        }
        if (f.aoHistory != VK_NULL_HANDLE) {
            vkDestroySemaphore(dev, f.aoHistory, nullptr);
            f.aoHistory = VK_NULL_HANDLE;
        }
        f.aoHistorySignaled = false;
        if (f.pool != VK_NULL_HANDLE) {
            vkDestroyCommandPool(dev, f.pool, nullptr);
            f.pool = VK_NULL_HANDLE;
            f.cmd = VK_NULL_HANDLE;
        }
    }
}

// ============================================================================
// G-Buffer 目标
// ============================================================================

bool VkRenderSystem::createGBufferTargets(std::string* err) {
    const VkExtent2D extent = m_swapchain.extent();
    static const char* kColorNames[kGBufferColorCount] = {
        "GBuffer_Normal", "GBuffer_Albedo", "GBuffer_Properties"
    };

    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        GBufferTargets& gb = m_gBuffer[slot];
        for (uint32_t c = 0; c < kGBufferColorCount; ++c) {
            if (!gb.color[c].create(
                    kGBufferColorFormats[c], extent,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0, VK_IMAGE_LAYOUT_UNDEFINED,
                    true, err)) {
                destroyGBufferTargets();
                return false;
            }
            setObjectName(device(), VK_OBJECT_TYPE_IMAGE, (uint64_t)gb.color[c].image(),
                          kColorNames[c]);
        }
        if (!gb.depth.create(
                kGBufferDepthFormat, extent,
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_DEPTH_BIT, 1, 1, 0, VK_IMAGE_LAYOUT_UNDEFINED,
                true, err)) {
            destroyGBufferTargets();
            return false;
        }
        setObjectName(device(), VK_OBJECT_TYPE_IMAGE, (uint64_t)gb.depth.image(),
                      "GBuffer_Depth");
    }

    // 仅作为拷贝目标/读回源，不参与采样或附件，因此不创建默认图像视图
    if (!m_lastFrame.create(m_swapchain.format(), extent,
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0,
                            VK_IMAGE_LAYOUT_UNDEFINED, false, err)) {
        destroyGBufferTargets();
        return false;
    }
    setObjectName(device(), VK_OBJECT_TYPE_IMAGE, (uint64_t)m_lastFrame.image(), "LastFrameCopy");
    m_lastFrameHasData = false;

    // 延迟光照结果快照（每帧槽，RGBA16F；供 capturePassToPPM("lighting") 读回）
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        if (!m_lightingSnapshot[slot].create(
                VkTaaPass::kCompositeFormat, extent,
                VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0, VK_IMAGE_LAYOUT_UNDEFINED, false, err)) {
            destroyGBufferTargets();
            return false;
        }
        setObjectName(device(), VK_OBJECT_TYPE_IMAGE,
                      (uint64_t)m_lightingSnapshot[slot].image(), "LightingSnapshot");
        m_lightingSnapshotValid[slot] = false;

        if (!m_depthSnapshot[slot].create(
                kGBufferDepthFormat, extent,
                VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_DEPTH_BIT, 1, 1, 0, VK_IMAGE_LAYOUT_UNDEFINED, false, err)) {
            destroyGBufferTargets();
            return false;
        }
        setObjectName(device(), VK_OBJECT_TYPE_IMAGE,
                      (uint64_t)m_depthSnapshot[slot].image(), "DepthSnapshot");
        m_depthSnapshotValid[slot] = false;
    }
    return true;
}

void VkRenderSystem::destroyGBufferTargets() {
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        GBufferTargets& gb = m_gBuffer[slot];
        for (uint32_t c = 0; c < kGBufferColorCount; ++c) gb.color[c].destroy();
        gb.depth.destroy();
        m_lightingSnapshot[slot].destroy();
        m_lightingSnapshotValid[slot] = false;
        m_depthSnapshot[slot].destroy();
        m_depthSnapshotValid[slot] = false;
    }
    m_lastFrame.destroy();
    m_lastFrameHasData = false;
}

// ============================================================================
// 描述符资源（延迟光照 pass 的 G-Buffer 采样 set）
// ============================================================================

bool VkRenderSystem::createDescriptorResources(std::string* err) {
    destroyDescriptorResources();
    VkDevice dev = device();

    SamplerDesc samplerDesc;
    samplerDesc.magFilter = VK_FILTER_NEAREST;
    samplerDesc.minFilter = VK_FILTER_NEAREST;
    samplerDesc.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerDesc.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerDesc.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerDesc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerDesc.maxLod = 0.0f;
    m_gBufferSampler = createSampler(samplerDesc, err);
    if (m_gBufferSampler == VK_NULL_HANDLE) return false;

    SamplerDesc linearDesc = samplerDesc;
    linearDesc.magFilter = VK_FILTER_LINEAR;
    linearDesc.minFilter = VK_FILTER_LINEAR;
    m_linearClampSampler = createSampler(linearDesc, err);
    if (m_linearClampSampler == VK_NULL_HANDLE) return false;

    if (!buildReflectedLayout(dev, { &m_lightingVert, &m_lightingFrag },
                              &m_lightingLayout, err)) {
        destroyDescriptorResources();
        return false;
    }

    // 约定：set 0 = 光照 UBO，set 1 = G-Buffer/AO/阴影采样，set 3 = 块光照 SSBO
    if (m_lightingLayout.setLayouts.size() < 4) {
        setError(err, "延迟光照着色器反射出的 set 数量不足（需要 set 0..3）");
        destroyDescriptorResources();
        return false;
    }

    // 1x1 白色占位纹理（AO / 阴影可见度在 Step 5/6 接入前恒为 1）
    {
        const uint8_t whitePixel[4] = { 255, 255, 255, 255 };
        if (!m_fallbackWhite.create(VK_FORMAT_R8G8B8A8_UNORM, VkExtent2D{ 1, 1 },
                                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                    VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0,
                                    VK_IMAGE_LAYOUT_UNDEFINED, true, err)) {
            destroyDescriptorResources();
            return false;
        }
        if (!m_uploadManager.uploadImage(m_fallbackWhite.image(),
                                         VkExtent3D{ 1, 1, 1 }, VK_IMAGE_ASPECT_COLOR_BIT,
                                         whitePixel, sizeof(whitePixel), 0, 0,
                                         VK_IMAGE_LAYOUT_UNDEFINED,
                                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, err)) {
            destroyDescriptorResources();
            return false;
        }
    }

    m_descriptorAllocator.init(dev, 8,
                               { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1.0f },
                                 { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 6.0f },
                                 { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2.0f } });

    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        if (!m_lightingUniforms[slot].create(sizeof(LightingUniforms),
                                             VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, err,
                                             VMA_MEMORY_USAGE_AUTO,
                                             VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                                 VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                             true)) {
            destroyDescriptorResources();
            return false;
        }
        m_lightingSet0[slot] = m_descriptorAllocator.allocate(m_lightingLayout.setLayouts[0]);
        m_lightingSet1[slot] = m_descriptorAllocator.allocate(m_lightingLayout.setLayouts[1]);
        m_lightingSet3[slot] = m_descriptorAllocator.allocate(m_lightingLayout.setLayouts[3]);
        if (m_lightingSet0[slot] == VK_NULL_HANDLE || m_lightingSet1[slot] == VK_NULL_HANDLE ||
            m_lightingSet3[slot] == VK_NULL_HANDLE) {
            setError(err, "vkAllocateDescriptorSets 失败");
            destroyDescriptorResources();
            return false;
        }
    }
    return true;
}

void VkRenderSystem::destroyDescriptorResources() {
    m_descriptorAllocator.destroy();
    for (uint32_t i = 0; i < kFrameOverlap; ++i) {
        m_lightingSet0[i] = VK_NULL_HANDLE;
        m_lightingSet1[i] = VK_NULL_HANDLE;
        m_lightingSet3[i] = VK_NULL_HANDLE;
    }
    if (isContextInitialized()) {
        if (m_gBufferSampler != VK_NULL_HANDLE) {
            vkDestroySampler(device(), m_gBufferSampler, nullptr);
            m_gBufferSampler = VK_NULL_HANDLE;
        }
        if (m_linearClampSampler != VK_NULL_HANDLE) {
            vkDestroySampler(device(), m_linearClampSampler, nullptr);
            m_linearClampSampler = VK_NULL_HANDLE;
        }
        m_lightingLayout.destroy(device());
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_lightingUniforms[slot].destroy();
        }
        m_fallbackWhite.destroy();
    } else {
        m_gBufferSampler = VK_NULL_HANDLE;
        m_linearClampSampler = VK_NULL_HANDLE;
        m_lightingLayout = ReflectedLayout{};
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_lightingUniforms[slot] = GpuBuffer{};
        }
        m_fallbackWhite = GpuImage{};
    }
}

void VkRenderSystem::updateLightingLightSets() {
    VkDevice dev = device();
    const VkBuffer lightBuf = m_chunkRenderer.lightSSBO();
    const VkBuffer mapBuf = m_chunkRenderer.sectionMapSSBO();
    if (lightBuf == VK_NULL_HANDLE || mapBuf == VK_NULL_HANDLE) return;

    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        if (m_lightingSet3[slot] == VK_NULL_HANDLE) continue;
        VkDescriptorBufferInfo infos[2]{};
        infos[0].buffer = lightBuf;
        infos[0].offset = 0;
        infos[0].range = m_chunkRenderer.lightSSBOSize();
        infos[1].buffer = mapBuf;
        infos[1].offset = 0;
        infos[1].range = m_chunkRenderer.sectionMapSSBOSize();

        VkWriteDescriptorSet writes[2]{};
        for (uint32_t i = 0; i < 2; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = m_lightingSet3[slot];
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].pBufferInfo = &infos[i];
        }
        vkUpdateDescriptorSets(dev, 2, writes, 0, nullptr);
    }
}

bool VkRenderSystem::updateLightingDescriptorSets(std::string* err) {
    VkDevice dev = device();
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        const GBufferTargets& gb = m_gBuffer[slot];
        for (uint32_t c = 0; c < kGBufferColorCount; ++c) {
            if (gb.color[c].view() == VK_NULL_HANDLE || gb.depth.view() == VK_NULL_HANDLE) {
                setError(err, "G-Buffer 图像视图尚未创建，无法更新光照描述符");
                return false;
            }
        }

        // set 0: LightingUniforms UBO
        {
            VkDescriptorBufferInfo info{};
            info.buffer = m_lightingUniforms[slot].buffer();
            info.offset = 0;
            info.range = sizeof(LightingUniforms);
            VkWriteDescriptorSet w{};
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = m_lightingSet0[slot];
            w.dstBinding = 0;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            w.pBufferInfo = &info;
            vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
        }

        // set 1: gDepth, gNormal, gAlbedo, gProperties, aoTex, shadowVisibility
        {
            const VkImageView aoView = m_aoPass.isInitialized()
                ? m_aoPass.blurView(slot) : m_fallbackWhite.view();
            const VkImageView shadowView =
                (m_shadowPass.isInitialized() && m_shadowPass.lightingInputView(slot) != VK_NULL_HANDLE)
                    ? m_shadowPass.lightingInputView(slot) : m_fallbackWhite.view();
            VkImageView views[6] = {
                gb.depth.view(), gb.color[0].view(), gb.color[1].view(),
                gb.color[2].view(), aoView, shadowView
            };
            VkDescriptorImageInfo imageInfos[6]{};
            for (uint32_t i = 0; i < 6; ++i) {
                // aoTex(4) 与 shadowVisibility(5) 用 LINEAR 采样（低分辨率目标上采样）
                imageInfos[i].sampler = ((i == 4 || i == 5) && m_linearClampSampler != VK_NULL_HANDLE)
                    ? m_linearClampSampler : m_gBufferSampler;
                imageInfos[i].imageView = views[i];
                imageInfos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            }
            VkWriteDescriptorSet writes[6]{};
            for (uint32_t i = 0; i < 6; ++i) {
                writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[i].dstSet = m_lightingSet1[slot];
                writes[i].dstBinding = i;
                writes[i].descriptorCount = 1;
                writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[i].pImageInfo = &imageInfos[i];
            }
            vkUpdateDescriptorSets(dev, 6, writes, 0, nullptr);
        }
    }

    // set 3: 块光照 SSBO
    updateLightingLightSets();
    return true;
}

void VkRenderSystem::updateLightingShadowBinding(uint32_t frameSlot) {
    if (!m_shadowPass.isInitialized() || m_lightingSet1[frameSlot] == VK_NULL_HANDLE) return;
    const VkImageView view = m_shadowPass.lightingInputView(frameSlot);
    if (view == VK_NULL_HANDLE) return;
    VkDescriptorImageInfo info{};
    info.sampler = (m_linearClampSampler != VK_NULL_HANDLE) ? m_linearClampSampler
                                                             : m_gBufferSampler;
    info.imageView = view;
    info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = m_lightingSet1[frameSlot];
    w.dstBinding = 5;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &info;
    vkUpdateDescriptorSets(device(), 1, &w, 0, nullptr);
}

// ============================================================================
// 延迟光照管线
// ============================================================================

bool VkRenderSystem::createPipelines(std::string* err) {
    destroyPipelines();
    VkDevice dev = device();

    GraphicsPipelineDesc desc;
    desc.layout = m_lightingLayout.pipelineLayout;
    desc.shaders = { &m_lightingVert, &m_lightingFrag };
    // 输出到 composite 颜色目标（RGBA16F，对齐 GL lightingFBO/compositeColor）
    desc.colorFormats = { VkTaaPass::kCompositeFormat };
    desc.depthFormat = VK_FORMAT_UNDEFINED;
    desc.cullMode = VK_CULL_MODE_NONE;
    desc.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    desc.depthTestEnable = false;
    desc.depthWriteEnable = false;
    desc.depthCompareOp = VK_COMPARE_OP_ALWAYS;

    m_lightingPipeline = createGraphicsPipeline(dev, desc, VK_NULL_HANDLE, err);
    if (m_lightingPipeline == VK_NULL_HANDLE) {
        destroyPipelines();
        return false;
    }
    setObjectName(dev, VK_OBJECT_TYPE_PIPELINE, (uint64_t)m_lightingPipeline,
                  "Pipeline_Lighting");
    m_lightingPipelineFormat = VkTaaPass::kCompositeFormat;
    return true;
}

void VkRenderSystem::destroyPipelines() {
    if (isContextInitialized()) {
        VkDevice dev = device();
        if (m_lightingPipeline != VK_NULL_HANDLE) {
            vkDestroyPipeline(dev, m_lightingPipeline, nullptr);
            m_lightingPipeline = VK_NULL_HANDLE;
        }
    } else {
        m_lightingPipeline = VK_NULL_HANDLE;
    }
    m_lightingPipelineFormat = VK_FORMAT_UNDEFINED;
}

// ============================================================================
// 交换链重建
// ============================================================================

bool VkRenderSystem::recreateSwapchain(std::string* err) {
    const VkFormat oldFormat = m_swapchain.format();
    if (!m_swapchain.recreate(err)) return false;

    destroyGBufferTargets();
    if (!createGBufferTargets(err)) return false;
    if (m_aoPass.isInitialized()) {
        if (!m_aoPass.resize(m_swapchain.extent(), err)) return false;
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_aoPass.updateGBufferInputs(slot, m_gBuffer[slot].depth.view(),
                                         m_gBuffer[slot].color[0].view());
        }
    }
    if (m_shadowPass.isInitialized()) {
        if (!m_shadowPass.resize(m_swapchain.extent(), err)) return false;
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_shadowPass.updateGBufferInputs(slot, m_gBuffer[slot].depth.view(),
                                             m_gBuffer[slot].color[0].view());
        }
    }
    if (m_vsm.isInitialized()) {
        if (!m_vsm.resize(m_swapchain.extent(), err)) return false;
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_vsm.updateGBufferInputs(slot, m_gBuffer[slot].depth.view(),
                                      m_gBuffer[slot].color[0].view());
        }
    }
    if (m_taaPass.isInitialized()) {
        if (!m_taaPass.resize(m_swapchain.extent(), m_swapchain.format(), err)) return false;
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_taaPass.updateGBufferInputs(slot, m_gBuffer[slot].depth.view());
        }
    }
    if (m_forwardRenderer.isInitialized()) {
        if (!m_forwardRenderer.resize(m_swapchain.extent(), m_swapchain.format(), err))
            return false;
    }
    if (m_uiRenderer.isInitialized()) {
        if (!m_uiRenderer.resize(m_swapchain.format(), err)) return false;
    }
    imguiBackendSetSwapchainInfo(m_swapchain.format(), m_swapchain.imageCount());
    if (!updateLightingDescriptorSets(err)) return false;

    m_screenWidth = static_cast<int>(m_swapchain.extent().width);
    m_screenHeight = static_cast<int>(m_swapchain.extent().height);
    m_uiManager.onScreenResize(m_screenWidth, m_screenHeight);

    if (m_swapchain.format() != oldFormat || m_lightingPipeline == VK_NULL_HANDLE) {
        if (!createPipelines(err)) return false;
    }
    std::cout << "[Vulkan] swapchain 重建为 " << m_swapchain.extent().width << "x"
              << m_swapchain.extent().height << std::endl;
    return true;
}

// ============================================================================
// 渲染记录
// ============================================================================

void VkRenderSystem::recordFrame(VkCommandBuffer cmd, uint32_t imageIndex, uint32_t frameSlot) {
    auto gpuStamp = [&](int index) {
        if (m_gpuTiming) {
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, m_gpuQueryPool,
                                 static_cast<uint32_t>(frameSlot * kGpuStampCount + index));
        }
    };
    if (m_gpuTiming) {
        vkCmdResetQueryPool(cmd, m_gpuQueryPool,
                            static_cast<uint32_t>(frameSlot * kGpuStampCount), kGpuStampCount);
    }
    gpuStamp(0);

    const VkExtent2D extent = m_swapchain.extent();
    const VkImage swapImage = m_swapchain.image(imageIndex);
    const GBufferTargets& gb = m_gBuffer[frameSlot];

    static const float kGBufferLabelColor[4] = { 0.2f, 0.6f, 0.9f, 1.0f };
    static const float kLightingLabelColor[4] = { 0.9f, 0.7f, 0.2f, 1.0f };

    // 1) 交换链图像布局转换延后到 TAA/拷贝 pass 前（光照先写到 composite 目标）
    // 2) G-Buffer 图像：UNDEFINED -> 附件布局（每帧丢弃旧内容）
    for (uint32_t c = 0; c < kGBufferColorCount; ++c) {
        cmdTransitionToColorAttachment(cmd, gb.color[c].image(), VK_IMAGE_LAYOUT_UNDEFINED);
    }
    cmdTransitionToDepthAttachment(cmd, gb.depth.image(), VK_IMAGE_LAYOUT_UNDEFINED);

    // 3) G-Buffer pass 前置工作：host->device 屏障、arena 上传拷贝、GPU 视锥剔除
    cmdBeginLabel(cmd, "ChunkPrePass", kGBufferLabelColor);
    m_chunkRenderer.recordPrePass(cmd, frameSlot);
    cmdEndLabel(cmd);
    gpuStamp(1);

    // 4) G-Buffer pass：动态渲染 4 颜色附件 + 深度
    cmdBeginLabel(cmd, "GBufferPass", kGBufferLabelColor);

    VkRenderingAttachmentInfo colorAttachments[kGBufferColorCount]{};
    for (uint32_t c = 0; c < kGBufferColorCount; ++c) {
        colorAttachments[c].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        colorAttachments[c].imageView = gb.color[c].view();
        colorAttachments[c].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colorAttachments[c].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        colorAttachments[c].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        colorAttachments[c].clearValue.color.float32[0] = 0.0f;
        colorAttachments[c].clearValue.color.float32[1] = 0.0f;
        colorAttachments[c].clearValue.color.float32[2] = 0.0f;
        colorAttachments[c].clearValue.color.float32[3] = 0.0f;
    }
    VkRenderingAttachmentInfo depthAttachment{};
    depthAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    depthAttachment.imageView = gb.depth.view();
    depthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depthAttachment.clearValue.depthStencil.depth = 1.0f;
    depthAttachment.clearValue.depthStencil.stencil = 0;

    VkRenderingInfo gBufferRenderInfo{};
    gBufferRenderInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    gBufferRenderInfo.renderArea.offset = { 0, 0 };
    gBufferRenderInfo.renderArea.extent = extent;
    gBufferRenderInfo.layerCount = 1;
    gBufferRenderInfo.colorAttachmentCount = kGBufferColorCount;
    gBufferRenderInfo.pColorAttachments = colorAttachments;
    gBufferRenderInfo.pDepthAttachment = &depthAttachment;

    vkCmdBeginRendering(cmd, &gBufferRenderInfo);

    VkViewport viewport{};
    viewport.x = 0.0f;
    viewport.y = 0.0f;
    viewport.width = static_cast<float>(extent.width);
    viewport.height = static_cast<float>(extent.height);
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &viewport);

    VkRect2D scissor{};
    scissor.offset = { 0, 0 };
    scissor.extent = extent;
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    m_chunkRenderer.recordGBufferDraw(cmd, frameSlot);

    vkCmdEndRendering(cmd);
    cmdEndLabel(cmd);

    // 5) G-Buffer 图像：附件布局 -> SHADER_READ_ONLY_OPTIMAL
    for (uint32_t c = 0; c < kGBufferColorCount; ++c) {
        cmdColorAttachmentToShaderRead(cmd, gb.color[c].image());
    }
    cmdDepthAttachmentToShaderRead(cmd, gb.depth.image());
    gpuStamp(2);

    // 5.5) HBAO → 时域累积 → 模糊（Step 5）：结果供延迟光照 set 1 binding 4 采样
    static const float kAoLabelColor[4] = { 0.45f, 0.85f, 0.6f, 1.0f };
    cmdBeginLabel(cmd, "AoPass", kAoLabelColor);
    m_aoPass.record(cmd, frameSlot);
    cmdEndLabel(cmd);
    gpuStamp(3);

    // 5.6) 阴影深度 / 可见度：CSM 或 VSM（shadow_mode 运行时切换）
    static const float kShadowLabelColor[4] = { 0.85f, 0.35f, 0.35f, 1.0f };
    if (m_vsmActiveThisFrame) {
        // VSM：GPU 页标记 → 脏页深度渲染 → 可见度（写入 shadowPass 本帧槽单帧可见度图）
        cmdBeginLabel(cmd, "VsmShadow", kShadowLabelColor);
        m_vsm.recordMarkPass(cmd, frameSlot);
        m_vsm.recordPageDepth(cmd, frameSlot, m_chunkRenderer);
        m_vsm.recordVisibility(cmd, frameSlot,
                               m_shadowPass.visibilityImageView(frameSlot),
                               m_shadowPass.visibilityView(frameSlot),
                               m_shadowPass.visibilityExtent());
        cmdEndLabel(cmd);
        gpuStamp(4);

        // 阴影时域累积（下游与 CSM 完全一致）
        cmdBeginLabel(cmd, "ShadowVisibility", kShadowLabelColor);
        m_shadowPass.recordAccumulate(cmd, frameSlot);
        cmdEndLabel(cmd);
        gpuStamp(5);
    } else {
        // CSM 阴影深度：逐级联渲染区块 caster 到 D32 深度数组（Step 6.1）
        if (m_shadowPass.csmDepthNeedsRender()) {
            cmdBeginLabel(cmd, "CsmShadowDepth", kShadowLabelColor);
            m_shadowPass.recordCsmDepthBegin(cmd);
            for (int i = 0; i < m_shadowPass.activeCascadeCount(); ++i) {
                m_shadowPass.recordCascadeDepthBegin(cmd, i);
                m_chunkRenderer.recordDepthDraw(cmd, frameSlot, m_shadowPass.cascadeMatrix(i));
                // 玩家/远程玩家模型作为阴影 caster（Step 8）
                m_forwardRenderer.recordShadowDepth(cmd, m_shadowPass.cascadeMatrix(i));
                m_shadowPass.recordCascadeDepthEnd(cmd);
            }
            m_shadowPass.recordCsmDepthEnd(cmd);
            cmdEndLabel(cmd);
        }
        gpuStamp(4);

        // 阴影可见度（PCSS）+ 时域累积：结果供延迟光照 set 1 binding 5 采样
        cmdBeginLabel(cmd, "ShadowVisibility", kShadowLabelColor);
        m_shadowPass.recordVisibilityAndAccumulate(cmd, frameSlot);
        cmdEndLabel(cmd);
        gpuStamp(5);
    }

    // 6) 延迟光照 pass：全屏三角形读取 G-Buffer，输出到 composite 目标（Step 7）
    cmdBeginLabel(cmd, "LightingPass", kLightingLabelColor);
    cmdTransitionToColorAttachment(cmd, m_taaPass.compositeImage(frameSlot),
                                   VK_IMAGE_LAYOUT_UNDEFINED);

    VkRenderingAttachmentInfo lightingAttachment{};
    lightingAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    lightingAttachment.imageView = m_taaPass.compositeView(frameSlot);
    lightingAttachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    lightingAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    lightingAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    // 与 GL 延迟光照 FBO 一致：背景（天空）discard 后显示清屏色（黑）
    lightingAttachment.clearValue.color.float32[0] = 0.0f;
    lightingAttachment.clearValue.color.float32[1] = 0.0f;
    lightingAttachment.clearValue.color.float32[2] = 0.0f;
    lightingAttachment.clearValue.color.float32[3] = 1.0f;

    VkRenderingInfo lightingRenderInfo{};
    lightingRenderInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    lightingRenderInfo.renderArea.offset = { 0, 0 };
    lightingRenderInfo.renderArea.extent = extent;
    lightingRenderInfo.layerCount = 1;
    lightingRenderInfo.colorAttachmentCount = 1;
    lightingRenderInfo.pColorAttachments = &lightingAttachment;

    vkCmdBeginRendering(cmd, &lightingRenderInfo);

    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_lightingPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            m_lightingLayout.pipelineLayout,
                            0, 1, &m_lightingSet0[frameSlot], 0, nullptr);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            m_lightingLayout.pipelineLayout,
                            1, 1, &m_lightingSet1[frameSlot], 0, nullptr);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            m_lightingLayout.pipelineLayout,
                            3, 1, &m_lightingSet3[frameSlot], 0, nullptr);

    vkCmdDraw(cmd, 3, 1, 0, 0);

    vkCmdEndRendering(cmd);
    cmdEndLabel(cmd);

#if IMC_TEST_HARNESS
    // 6.1) 延迟光照结果快照（Step 10）：在正向 pass 叠加之前拷贝 composite，
    //      供测试台 capturePassToPPM("lighting") 读回（与 GL lightingFBO 语义一致）
    {
        const VkImage composite = m_taaPass.compositeImage(frameSlot);
        GpuImage& snap = m_lightingSnapshot[frameSlot];
        const bool snapHasData = m_lightingSnapshotValid[frameSlot];
        const VkImageLayout oldSnapLayout = snapHasData
            ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        const VkPipelineStageFlags2 snapSrcStage = snapHasData
            ? VK_PIPELINE_STAGE_2_TRANSFER_BIT : VK_PIPELINE_STAGE_2_NONE;
        const VkAccessFlags2 snapSrcAccess = snapHasData
            ? VK_ACCESS_2_TRANSFER_READ_BIT : VK_ACCESS_2_NONE;

        cmdImageBarrier(cmd, composite, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        cmdImageBarrier(cmd, snap.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                        oldSnapLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        snapSrcStage, snapSrcAccess,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

        VkImageCopy region{};
        region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.srcSubresource.mipLevel = 0;
        region.srcSubresource.baseArrayLayer = 0;
        region.srcSubresource.layerCount = 1;
        region.dstSubresource = region.srcSubresource;
        region.extent = { extent.width, extent.height, 1 };
        vkCmdCopyImage(cmd, composite, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       snap.image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        // 快照留在 TRANSFER_SRC_OPTIMAL（测试读回假定此布局）；composite 恢复颜色附件
        cmdImageBarrier(cmd, snap.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        cmdImageBarrier(cmd, composite, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        m_lightingSnapshotValid[frameSlot] = true;
    }
#endif
    gpuStamp(6);

    // 6.2) 正向 pass（Step 8）：模型 / 物品 / 掉落物 / 测试灯光 / 描边，
    //      画到 composite 颜色目标并复用 G-Buffer 深度（clear 后重新作为深度附件）。
    cmdBeginLabel(cmd, "ForwardPass", kLightingLabelColor);
    cmdImageBarrier(cmd, gb.depth.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT);
    {
        VkRenderingAttachmentInfo fwdColor{};
        fwdColor.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        fwdColor.imageView = m_taaPass.compositeView(frameSlot);
        fwdColor.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        fwdColor.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        fwdColor.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingAttachmentInfo fwdDepth{};
        fwdDepth.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        fwdDepth.imageView = gb.depth.view();
        fwdDepth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        fwdDepth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        fwdDepth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingInfo fwdInfo{};
        fwdInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        fwdInfo.renderArea.offset = { 0, 0 };
        fwdInfo.renderArea.extent = extent;
        fwdInfo.layerCount = 1;
        fwdInfo.colorAttachmentCount = 1;
        fwdInfo.pColorAttachments = &fwdColor;
        fwdInfo.pDepthAttachment = &fwdDepth;

        vkCmdBeginRendering(cmd, &fwdInfo);
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        m_forwardRenderer.recordWorldPass(cmd, frameSlot);
        vkCmdEndRendering(cmd);
    }
    cmdImageBarrier(cmd, gb.depth.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                    VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_SHADER_READ_BIT);
    cmdEndLabel(cmd);

#if IMC_TEST_HARNESS
    // 6.3) 场景深度快照（Step 10）：正向 pass 结束后、第一人称 pass 清深度之前拷贝，
    //      供 capturePassToPPM("depth") 读回 G-Buffer 场景深度（不含手部）
    {
        GpuImage& snap = m_depthSnapshot[frameSlot];
        const bool snapHasData = m_depthSnapshotValid[frameSlot];
        const VkImageLayout oldSnapLayout = snapHasData
            ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        const VkPipelineStageFlags2 snapSrcStage = snapHasData
            ? VK_PIPELINE_STAGE_2_TRANSFER_BIT : VK_PIPELINE_STAGE_2_NONE;
        const VkAccessFlags2 snapSrcAccess = snapHasData
            ? VK_ACCESS_2_TRANSFER_READ_BIT : VK_ACCESS_2_NONE;

        cmdImageBarrier(cmd, gb.depth.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        cmdImageBarrier(cmd, snap.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                        oldSnapLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        snapSrcStage, snapSrcAccess,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

        VkImageCopy region{};
        region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        region.srcSubresource.mipLevel = 0;
        region.srcSubresource.baseArrayLayer = 0;
        region.srcSubresource.layerCount = 1;
        region.dstSubresource = region.srcSubresource;
        region.extent = { extent.width, extent.height, 1 };
        vkCmdCopyImage(cmd, gb.depth.image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       snap.image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        cmdImageBarrier(cmd, snap.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        m_depthSnapshotValid[frameSlot] = true;
        cmdImageBarrier(cmd, gb.depth.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT);
    }

#endif
    // 6.5) TAA resolve + 最终拷贝到交换链（Step 7）：
    //      composite →（TAA 历史 ping-pong）→ 交换链图像（COLOR_ATTACHMENT_OPTIMAL）
    cmdBeginLabel(cmd, "TaaResolveAndCopy", kLightingLabelColor);
    m_taaPass.recordCompositeToSwapchain(cmd, frameSlot, swapImage,
                                         m_swapchain.imageView(imageIndex), extent);
    cmdEndLabel(cmd);

    // 6.8) 第一人称手部 / 手持物（TAA/拷贝之后画到交换链，清深度确保永远在最前；
    //      与 GL 一样不参与 TAA，避免时域拖影）
    cmdBeginLabel(cmd, "FirstPersonPass", kLightingLabelColor);
    cmdImageBarrier(cmd, gb.depth.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT);
    {
        VkRenderingAttachmentInfo handColor{};
        handColor.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        handColor.imageView = m_swapchain.imageView(imageIndex);
        handColor.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        handColor.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        handColor.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingAttachmentInfo handDepth{};
        handDepth.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        handDepth.imageView = gb.depth.view();
        handDepth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        handDepth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        handDepth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        handDepth.clearValue.depthStencil.depth = 1.0f;

        VkRenderingInfo handInfo{};
        handInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        handInfo.renderArea.offset = { 0, 0 };
        handInfo.renderArea.extent = extent;
        handInfo.layerCount = 1;
        handInfo.colorAttachmentCount = 1;
        handInfo.pColorAttachments = &handColor;
        handInfo.pDepthAttachment = &handDepth;

        vkCmdBeginRendering(cmd, &handInfo);
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        m_forwardRenderer.recordFirstPersonPass(cmd, frameSlot);
        vkCmdEndRendering(cmd);
    }
    cmdEndLabel(cmd);

    // 6.9) UI（准星/hotbar/背包/数字/图标）+ ImGui 调试面板（Step 9）：
    //      画到交换链图像（load 保留已渲染画面），深度测试关闭，不参与 TAA
    static const float kUiLabelColor[4] = { 0.9f, 0.9f, 0.65f, 1.0f };
    cmdBeginLabel(cmd, "UiPass", kUiLabelColor);
    {
        VkRenderingAttachmentInfo uiColor{};
        uiColor.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        uiColor.imageView = m_swapchain.imageView(imageIndex);
        uiColor.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        uiColor.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        uiColor.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingInfo uiInfo{};
        uiInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        uiInfo.renderArea.offset = { 0, 0 };
        uiInfo.renderArea.extent = extent;
        uiInfo.layerCount = 1;
        uiInfo.colorAttachmentCount = 1;
        uiInfo.pColorAttachments = &uiColor;

        vkCmdBeginRendering(cmd, &uiInfo);
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        m_uiRenderer.record(cmd, m_uiManager, m_screenWidth, m_screenHeight, frameSlot);
        imguiBackendRecord(cmd, extent);
        vkCmdEndRendering(cmd);
    }
    cmdEndLabel(cmd);

    // 7) 把最终画面拷到 m_lastFrame（供测试台 capturePassToPPM("final") 读回），再转 PRESENT
    cmdColorAttachmentToTransferSrc(cmd, swapImage);

#if IMC_TEST_HARNESS
    if (m_lastFrame.valid()) {
        const VkImageLayout oldLayout = m_lastFrameHasData
            ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        const VkPipelineStageFlags2 srcStage = m_lastFrameHasData
            ? VK_PIPELINE_STAGE_2_TRANSFER_BIT : VK_PIPELINE_STAGE_2_NONE;
        const VkAccessFlags2 srcAccess = m_lastFrameHasData
            ? VK_ACCESS_2_TRANSFER_READ_BIT : VK_ACCESS_2_NONE;
        cmdImageBarrier(cmd, m_lastFrame.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                        oldLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        srcStage, srcAccess,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

        VkImageCopy region{};
        region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.srcSubresource.mipLevel = 0;
        region.srcSubresource.baseArrayLayer = 0;
        region.srcSubresource.layerCount = 1;
        region.dstSubresource = region.srcSubresource;
        region.extent = { extent.width, extent.height, 1 };
        vkCmdCopyImage(cmd, swapImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       m_lastFrame.image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        cmdImageBarrier(cmd, m_lastFrame.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        m_lastFrameHasData = true;
    }

#endif
    cmdTransferSrcToPresent(cmd, swapImage);
    gpuStamp(7);
}

// ============================================================================
// 帧循环（由 RenderSystem 门面在 World 主循环中驱动）
// ============================================================================

void VkRenderSystem::render(ChunkManager& chunkManager,
                            const glm::mat4& view,
                            const glm::mat4& /*projection*/,
                            std::shared_ptr<Camera> camera,
                            float deltaTime,
                            Player* player,
                            NetManager* netManager,
                            DroppedItemManager* droppedItems) {
    if (!m_initialized) return;
    PROFILE_SCOPE("VkRenderSystem::render");
    m_pendingPresent = false;

    // UI 数据层更新（按钮悬停态等；与 GL renderUI 内的 update 对应）
    m_uiManager.update(deltaTime);

    moveDirLight(deltaTime);

    int fbWidth = 0, fbHeight = 0;
    glfwGetFramebufferSize(m_window, &fbWidth, &fbHeight);
    if (fbWidth <= 0 || fbHeight <= 0) {
        return;
    }

    if (static_cast<uint32_t>(fbWidth) != m_swapchain.extent().width ||
        static_cast<uint32_t>(fbHeight) != m_swapchain.extent().height) {
        vkDeviceWaitIdle(device());
        std::string err;
        if (!recreateSwapchain(&err)) {
            std::cerr << "[Vulkan] 重建交换链失败（等待下一帧重试）: " << err << std::endl;
            return;
        }
    }

    FrameData& frame = m_frames[m_frameSlot];
    {
        PROFILE_SCOPE("vk.waitSlotFence");
        vkWaitForFences(device(), 1, &frame.inFlightFence, VK_TRUE, UINT64_MAX);
    }

    // GPU 时间戳诊断：读取该帧槽上一帧的结果并每 60 帧打印一次各 pass 平均耗时（微秒）
    if (m_gpuTiming && m_gpuStampValid[m_frameSlot]) {
        uint64_t data[kGpuStampCount]{};
        const VkResult qres = vkGetQueryPoolResults(
            device(), m_gpuQueryPool,
            static_cast<uint32_t>(m_frameSlot * kGpuStampCount), kGpuStampCount,
            sizeof(data), data, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
        if (qres == VK_SUCCESS) {
            for (int i = 0; i + 1 < kGpuStampCount; ++i) {
                const double dtUs =
                    static_cast<double>(data[i + 1] - data[i]) * m_gpuTimestampPeriod / 1000.0;
                m_gpuStampAccum[i] += dtUs;
            }
            ++m_gpuStampFrames;
            if (m_gpuStampFrames >= 60) {
                static const char* kNames[kGpuStampCount - 1] = {
                    "pre", "gbuffer", "ao", "csmDepth", "shadowVis", "lighting", "tail"
                };
                std::cout << "[VkGpuTime] avg us over " << m_gpuStampFrames << " frames:";
                double total = 0.0;
                for (int i = 0; i + 1 < kGpuStampCount; ++i) {
                    const double avg = m_gpuStampAccum[i] / m_gpuStampFrames;
                    total += avg;
                    std::cout << " " << kNames[i] << "=" << static_cast<int>(avg + 0.5);
                    m_gpuStampAccum[i] = 0.0;
                }
                std::cout << " total=" << static_cast<int>(total + 0.5) << std::endl;
                m_gpuStampFrames = 0;
            }
        }
        m_gpuStampValid[m_frameSlot] = false;
    }

    // 组装每帧全局常量（Vulkan 投影：perspectiveRH_ZO + Y 翻转，见 VkProjection.h）
    const float aspect = static_cast<float>(m_swapchain.extent().width) /
                         static_cast<float>(m_swapchain.extent().height);
    const float fovDeg = camera ? camera->GetFOV() : 45.0f;
    const glm::mat4 vulkanProj = perspectiveVulkan(glm::radians(fovDeg), aspect, 0.1f, 1000.0f);

    // ---- TAA：投影矩阵亚像素抖动（Step 7，与 GL haltonJitterNDC 一致）----
    // geoProj 用于所有写入 G-Buffer 深度的几何与依赖该深度的重建（AO / 阴影可见度 /
    // 光照位置重建 / VSM）；unjitteredViewProj 用于时域重投影（AO/阴影/TAA motion vector）。
    const bool temporal = !RuntimeConfig::get().disableTemporalEffects;
    const glm::mat4 unjitteredViewProj = vulkanProj * view;
    glm::mat4 geoProj = vulkanProj;
    if (temporal) {
        const glm::vec2 jitterNDC = haltonJitterNDC(
            m_frameIndex, static_cast<int>(m_swapchain.extent().width),
            static_cast<int>(m_swapchain.extent().height));
        geoProj[2][0] += jitterNDC.x;
        geoProj[2][1] += jitterNDC.y;
    }

    ChunkFrameGlobals globals{};
    globals.view = view;
    globals.projection = geoProj;
    globals.viewProj = geoProj * view;
    globals.invViewProj = glm::inverse(globals.viewProj);
    if (camera) {
        globals.cameraPos = glm::vec4(camera->Position, 1.0f);
    } else {
        globals.cameraPos = glm::vec4(glm::vec3(glm::inverse(view)[3]), 1.0f);
    }
    globals.sunDir = glm::vec4(glm::normalize(-m_lightDirection), 0.0f);
    globals.sunColor = glm::vec4(m_sunDiffuseColor, m_sunIntensity * m_lightIntensity);
    globals.ambientColor = glm::vec4(m_ambientColor, 0.0f);
    globals.params = glm::vec4(0.0f);

    // 光照 SSBO 需要更新时会写共享的 host-visible 缓冲：先等待另一帧槽完成
    const uint32_t otherSlot = (m_frameSlot + 1) % kFrameOverlap;
    if (m_chunkRenderer.lightBuffersNeedUpdate(chunkManager)) {
        PROFILE_SCOPE("vk.waitOtherSlotLight");
        vkWaitForFences(device(), 1, &m_frames[otherSlot].inFlightFence, VK_TRUE, UINT64_MAX);
    }

    // CPU 同步：上传脏 section、重建 draw list、写本帧 host 缓冲
    {
        PROFILE_SCOPE("vk.chunkSync");
        m_chunkRenderer.sync(chunkManager, m_frameSlot, globals);
    }

    // 光照缓冲扩容后更新 set 3 描述符（此时两个帧槽均已空闲）
    if (m_chunkRenderer.lightBufferGeneration() != m_lastLightBufferGen) {
        m_lastLightBufferGen = m_chunkRenderer.lightBufferGeneration();
        updateLightingLightSets();
    }

    // 若本帧要写共享 arena VBO，需等待另一在途帧槽完成（避免 GPU 读到半更新数据）
    if (m_chunkRenderer.needsExclusiveGpuAccess()) {
        PROFILE_SCOPE("vk.waitOtherSlotArena");
        vkWaitForFences(device(), 1, &m_frames[otherSlot].inFlightFence, VK_TRUE, UINT64_MAX);
    }

    // 写入本帧光照 UBO（数值语义与 GL GlRenderSystem::lightingPass 对齐）
    {
        const RuntimeConfig& rc = RuntimeConfig::get();
        const float ambientWeight =
            rc.lightBudget * glm::mix(rc.ambientNight, rc.ambientDay, m_sunIntensity);
        const float sunWeight = rc.lightBudget * rc.sunStrength * m_sunIntensity;
        const glm::vec3 dayAmbientColor(1.00f, 1.00f, 1.00f);
        const glm::vec3 nightAmbientColor(0.64f, 0.73f, 1.00f);
        const glm::vec3 ambientColor =
            glm::mix(nightAmbientColor, dayAmbientColor, m_sunIntensity) * ambientWeight;
        const glm::vec3 diffuseColor = m_sunDiffuseColor * sunWeight;
        const float aoStrength = glm::mix(rc.aoNightStrength, 1.0f, m_sunIntensity);

        LightingUniforms lu{};
        lu.invProjection = glm::inverse(geoProj);
        lu.invView = glm::inverse(view);
        lu.sunShineAmbient = glm::vec4(ambientColor, 0.0f);
        lu.sunShineDiffuse = glm::vec4(diffuseColor, 0.0f);
        lu.sunShineDir = glm::vec4(m_lightDirection, 0.0f);
        lu.sunShinePos = glm::vec4(m_lightPos, 0.0f);
        const glm::vec3 viewPos = camera ? camera->Position
                                         : glm::vec3(glm::inverse(view)[3]);
        lu.viewPosAo = glm::vec4(viewPos, aoStrength);
        lu.camSecMin = glm::vec4(glm::vec3(m_chunkRenderer.getLightSecMin()), 0.0f);
        lu.camSecRange = glm::vec4(glm::vec3(m_chunkRenderer.getLightSecRange()), 0.0f);
        lu.sunShineIntensity = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
        lu.pointLightCount = glm::ivec4(0);
#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
        if (m_testLights) {
            glm::vec3 pos[kMaxPointLights], col[kMaxPointLights];
            float radius[kMaxPointLights], intensity[kMaxPointLights];
            const int n = m_testLights->packPointLights(pos, col, radius, intensity);
            lu.pointLightCount = glm::ivec4(n, 0, 0, 0);
            for (int i = 0; i < n; ++i) {
                lu.pointLightPos[i] = glm::vec4(pos[i], 0.0f);
                lu.pointLightColor[i] = glm::vec4(col[i], 0.0f);
                lu.pointLightParams[i] = glm::vec4(radius[i], intensity[i], 0.0f, 0.0f);
            }
        }
#endif

        GpuBuffer& ubo = m_lightingUniforms[m_frameSlot];
        if (ubo.valid() && ubo.mapped()) {
            std::memcpy(ubo.mapped(), &lu, sizeof(lu));
            ubo.flush(0, VK_WHOLE_SIZE);
        }
    }

    uint32_t imageIndex = 0;
    VkResult acquireRes;
    {
        PROFILE_SCOPE("vk.acquire");
        acquireRes = vkAcquireNextImageKHR(device(), m_swapchain.handle(), UINT64_MAX,
                                           frame.imageAvailable, VK_NULL_HANDLE,
                                           &imageIndex);
    }
    if (acquireRes == VK_ERROR_OUT_OF_DATE_KHR) {
        vkDeviceWaitIdle(device());
        std::string err;
        if (!recreateSwapchain(&err)) {
            std::cerr << "[Vulkan] 重建交换链失败: " << err << std::endl;
        }
        return;
    }
    if (acquireRes != VK_SUCCESS && acquireRes != VK_SUBOPTIMAL_KHR) {
        std::cerr << "[Vulkan] vkAcquireNextImageKHR 失败: " << acquireRes << std::endl;
        return;
    }

    vkResetFences(device(), 1, &frame.inFlightFence);
    vkResetCommandBuffer(frame.cmd, 0);

    // AO 每帧 CPU 状态：写本帧槽参数 UBO、更新累积历史/模糊输入描述符
    // （G-Buffer 深度/法线由 geoProj 写入；重投影未抖动 viewProj 见 unjitteredViewProj）
    {
        PROFILE_SCOPE("vk.passBegin");
        m_aoPass.beginFrame(m_frameSlot, view, geoProj, unjitteredViewProj, m_frameIndex);

        // 阴影每帧 CPU 状态：级联矩阵（未抖动 camProj）、可见度重建（geoProj）、描述符
        m_shadowPass.beginFrame(m_frameSlot, view, vulkanProj, geoProj, unjitteredViewProj,
                                m_frameIndex, m_lightDirection, m_sunIntensity);
        // 延迟光照 set 1 binding 5 随时间域 ping-pong 切换视图
        updateLightingShadowBinding(m_frameSlot);

        // ---- 正向渲染准备（Step 8）：模型/物品/掉落物姿态与懒加载、第一人称挥手 ----
        const RuntimeConfig& rc = RuntimeConfig::get();
        const glm::vec3 camPos = camera ? camera->Position
                                        : glm::vec3(glm::inverse(view)[3]);

#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
        if (m_testLights && camera) {
            m_testLights->placeDefaultLight(camera->Position, camera->Front);
            glm::vec3 fwd(camera->Front.x, 0.0f, camera->Front.z);
            if (glm::dot(fwd, fwd) < 1e-6f) fwd = glm::vec3(0.0f, 0.0f, -1.0f);
            fwd = glm::normalize(fwd);
            m_shadowDebugCtx.spawnPos = camera->Position + fwd * 6.0f;
            m_shadowDebugCtx.spawnPos.y =
                camera->Position.y - PhysicsConstants::CAMERA_OFFSET_Y_STANDING + 3.0f;
        }
#endif

        // 第一人称相机空间投影（70° FOV，与 GL 一致）与走路镜头抖动同步
        const float aspect = static_cast<float>(m_swapchain.extent().width) /
                             static_cast<float>(m_swapchain.extent().height);
        const glm::mat4 handProj =
            perspectiveVulkan(glm::radians(70.0f), aspect, 0.01f, 10.0f);
        glm::mat4 handView(1.0f);
        if (player) {
            const float amp = player->getViewBobAmp();
            if (amp > 1e-4f) {
                const float phase = player->getViewBobPhase();
                const float bx = std::sin(phase) * 0.030f * amp;
                const float by = -std::abs(std::sin(phase * 2.0f)) * 0.026f * amp;
                const float rz = std::sin(phase) * glm::radians(2.5f) * amp;
                const float rx = std::abs(std::sin(phase * 2.0f)) * glm::radians(2.0f) * amp;
                handView = glm::translate(handView, glm::vec3(bx, by, 0.0f));
                handView = glm::rotate(handView, rz, glm::vec3(0, 0, 1));
                handView = glm::rotate(handView, rx, glm::vec3(1, 0, 0));
            }
        }

        VkForwardRenderer::FrameContext fctx{};
        fctx.frameSlot = m_frameSlot;
        fctx.view = view;
        fctx.geoProj = geoProj;
        fctx.handView = handView;
        fctx.handProj = handProj;
        fctx.camPos = camPos;
        fctx.lightDir = m_lightDirection;
        fctx.sunIntensity = m_sunIntensity;
        fctx.sunDiffuseColor = m_sunDiffuseColor;
        fctx.deltaTime = deltaTime;
        fctx.frameIndex = m_frameIndex;
        fctx.temporal = temporal;
        fctx.worldTime = m_worldTimeHours;
        fctx.hasSelectedBlock = m_hasSelectedBlock;
        fctx.selectedBlockPos = m_selectedBlockPos;
        fctx.cascadeCount = m_shadowPass.activeCascadeCount();
        for (int i = 0; i < 4; ++i) {
            fctx.cascadeLightMatrix[i] = m_shadowPass.cascadeMatrices()[i];
            fctx.cascadeSplitView[i] = m_shadowPass.cascadeSplitViews()[i];
            fctx.cascadeWorldExtent[i] = m_shadowPass.cascadeWorldExtents()[i];
        }
        fctx.csmShadowSize = static_cast<float>(m_shadowPass.csmSize());
        fctx.shadowLightSize = rc.shadowLightSize;
        fctx.blockerSamples = rc.shadowBlockerSamples;
        fctx.filterSamples = rc.shadowFilterSamples;
        fctx.blueNoiseSize = VkAoPass::kBlueNoiseSize;
        fctx.player = player;
        fctx.netManager = netManager;
        fctx.droppedItems = droppedItems;
#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
        fctx.testLights = m_testLights.get();
#endif
        m_forwardRenderer.prepareFrame(fctx);

        // ---- CSM 静态帧跳过：相机视图/投影、太阳、区块几何、动态 caster 姿态都未变时，
        //      级联光空间矩阵与 caster 位置完全确定不变，阴影深度图可复用（省 4 级联重绘）。
        {
            const bool vsmMode = rc.shadowMode == 1 && m_vsm.isInitialized();
            std::vector<uint8_t> sig;
            if (!vsmMode) {
                auto append = [&sig](const void* data, size_t bytes) {
                    const uint8_t* p = static_cast<const uint8_t*>(data);
                    sig.insert(sig.end(), p, p + bytes);
                };
                append(&view, sizeof(view));
                append(&vulkanProj, sizeof(vulkanProj));
                append(&m_lightDirection, sizeof(m_lightDirection));
                append(&m_sunIntensity, sizeof(m_sunIntensity));
                const int cc = rc.csmCascadeCount;
                const float smd = rc.shadowMaxDistance;
                const float lam = rc.csmSplitLambda;
                append(&cc, sizeof(cc));
                append(&smd, sizeof(smd));
                append(&lam, sizeof(lam));
                const uint64_t geoGen = m_chunkRenderer.geometryGeneration();
                const uint64_t casterSig = m_forwardRenderer.getShadowCasterSignature();
                append(&geoGen, sizeof(geoGen));
                append(&casterSig, sizeof(casterSig));
                const bool unchanged = m_lastCsmSigValid && (sig == m_lastCsmSig);
                m_shadowPass.setStaticCsmDepthSkip(unchanged);
                if (!unchanged) {
                    m_lastCsmSig = std::move(sig);
                    m_lastCsmSigValid = true;
                }
            } else {
                m_lastCsmSigValid = false;
            }
        }

        // VSM（shadow_mode == 1）：每帧 CPU 页管理 + 写本帧槽缓冲/描述符
        const bool vsmActive = rc.shadowMode == 1 && m_vsm.isInitialized();
        m_vsmActiveThisFrame = vsmActive;
        if (vsmActive) {
#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
            // 面板「Rebuild VSM」→ 本帧重建页池/页表（与 GL 一致）
            if (m_shadowDebugCtx.vsmRebuildRequested) {
                m_vsm.markDirty();
                m_shadowDebugCtx.vsmRebuildRequested = false;
            }
#endif
            // 玩家/远程玩家模型作为动态 caster（每帧 AABB 标脏其覆盖页）
            std::vector<glm::vec3> mins, maxs;
            m_forwardRenderer.getShadowCasterBounds(mins, maxs);
            std::vector<VkShadowGeometryChange> bounds;
            bounds.reserve(mins.size());
            for (size_t i = 0; i < mins.size(); ++i) {
                VkShadowGeometryChange c;
                c.min = mins[i];
                c.max = maxs[i];
                bounds.push_back(c);
            }
            m_vsm.setExtraShadowCasters(
                [this](VkCommandBuffer cb, const glm::mat4& pageVP) {
                    m_forwardRenderer.recordShadowDepth(cb, pageVP);
                },
                bounds);
            m_vsm.prepareFrame(m_frameSlot, m_chunkRenderer, camPos, view, geoProj,
                               unjitteredViewProj, m_frameIndex, m_lightDirection,
                               m_sunIntensity);
        }

        // TAA / 合成（Step 7）：写本帧槽参数 UBO、更新历史/深度/拷贝输入描述符
        m_taaPass.beginFrame(m_frameSlot, unjitteredViewProj, m_frameIndex, temporal);
#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
        updateShadowDebugContext(vsmActive);
#endif
    }

    {
        PROFILE_SCOPE("vk.record");
        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(frame.cmd, &beginInfo);
        recordFrame(frame.cmd, imageIndex, m_frameSlot);
        vkEndCommandBuffer(frame.cmd);
    }

    VkCommandBufferSubmitInfo cmdInfo{};
    cmdInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
    cmdInfo.commandBuffer = frame.cmd;

    // 等待：交换链图像可用 + 上一帧 AO 历史提交完成（跨提交 ping-pong 读/写与布局同步）。
    // 若本帧槽语义上已有陈旧未消费信号（极端失败路径），也在此一并消费后再重新发出。
    VkSemaphoreSubmitInfo waitInfos[3]{};
    uint32_t waitCount = 0;
    waitInfos[waitCount].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    waitInfos[waitCount].semaphore = frame.imageAvailable;
    waitInfos[waitCount].stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    waitInfos[waitCount].value = 1;
    ++waitCount;

    FrameData& otherFrame = m_frames[otherSlot];
    const bool consumeOtherHistory = otherFrame.aoHistorySignaled;
    if (consumeOtherHistory) {
        waitInfos[waitCount].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        waitInfos[waitCount].semaphore = otherFrame.aoHistory;
        waitInfos[waitCount].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        waitInfos[waitCount].value = 1;
        ++waitCount;
    }
    const bool consumeOwnStale = frame.aoHistorySignaled;
    if (consumeOwnStale) {
        waitInfos[waitCount].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        waitInfos[waitCount].semaphore = frame.aoHistory;
        waitInfos[waitCount].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        waitInfos[waitCount].value = 1;
        ++waitCount;
    }

    // 发出：present 信号量 + 本帧槽 AO 历史信号量
    VkSemaphoreSubmitInfo signalInfos[2]{};
    signalInfos[0].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    signalInfos[0].semaphore = m_swapchain.presentSemaphore(imageIndex);
    signalInfos[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    signalInfos[0].value = 1;
    signalInfos[1].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    signalInfos[1].semaphore = frame.aoHistory;
    signalInfos[1].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    signalInfos[1].value = 1;

    VkSubmitInfo2 submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    submit.waitSemaphoreInfoCount = waitCount;
    submit.pWaitSemaphoreInfos = waitInfos;
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos = &cmdInfo;
    submit.signalSemaphoreInfoCount = 2;
    submit.pSignalSemaphoreInfos = signalInfos;

    VkResult submitRes;
    {
        PROFILE_SCOPE("vk.submit");
        submitRes = vkQueueSubmit2(graphicsQueue(), 1, &submit, frame.inFlightFence);
    }
    if (submitRes != VK_SUCCESS) {
        std::cerr << "[Vulkan] vkQueueSubmit2 失败: " << submitRes << std::endl;
        return;
    }

    if (consumeOtherHistory) otherFrame.aoHistorySignaled = false;
    frame.aoHistorySignaled = true;

    // 帧末推进 AO / 阴影 / TAA 历史状态（与 GL render() 末尾语义一致）
    m_aoPass.endFrame(unjitteredViewProj);
    m_shadowPass.endFrame(unjitteredViewProj);
    m_taaPass.endFrame(unjitteredViewProj);
    ++m_frameIndex;
    m_lastRenderedSlot = m_frameSlot;
    m_hasRenderedFrame = true;
    if (m_gpuTiming) m_gpuStampValid[m_frameSlot] = true;

    m_pendingPresent = true;
    m_pendingImageIndex = imageIndex;
}

void VkRenderSystem::present() {
    if (!m_initialized || !m_pendingPresent) return;
    m_pendingPresent = false;

    const uint32_t imageIndex = m_pendingImageIndex;
    VkSemaphore presentWaitSemaphore = m_swapchain.presentSemaphore(imageIndex);
    VkSwapchainKHR swapchainHandle = m_swapchain.handle();
    VkPresentInfoKHR presentInfo{};
    presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = &presentWaitSemaphore;
    presentInfo.swapchainCount = 1;
    presentInfo.pSwapchains = &swapchainHandle;
    presentInfo.pImageIndices = &imageIndex;

    VkResult presentRes = vkQueuePresentKHR(graphicsQueue(), &presentInfo);
    if (presentRes == VK_ERROR_OUT_OF_DATE_KHR || presentRes == VK_SUBOPTIMAL_KHR) {
        vkDeviceWaitIdle(device());
        std::string err;
        if (!recreateSwapchain(&err)) {
            std::cerr << "[Vulkan] 重建交换链失败: " << err << std::endl;
        }
    } else if (presentRes != VK_SUCCESS) {
        std::cerr << "[Vulkan] vkQueuePresentKHR 失败: " << presentRes << std::endl;
    }

    ++m_presentedFrames;
    m_frameSlot = (m_frameSlot + 1) % kFrameOverlap;
}

std::vector<std::string> VkRenderSystem::drainValidationErrors() {
    return ValidationCollector::instance().drainErrors();
}

#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
void VkRenderSystem::updateShadowDebugContext(bool vsmActive) {
    if (vsmActive) {
        const VkVirtualShadowMap::Stats& vs = m_vsm.stats();
        m_shadowDebugCtx.pagesRequested = vs.pagesRequested;
        m_shadowDebugCtx.pagesFrustum   = vs.pagesFrustum;
        m_shadowDebugCtx.pagesReused    = vs.pagesReused;
        m_shadowDebugCtx.pagesAllocated = vs.pagesAllocated;
        m_shadowDebugCtx.pagesEvicted   = vs.pagesEvicted;
        m_shadowDebugCtx.pagesRendered  = vs.pagesRendered;
        m_shadowDebugCtx.poolUsed       = vs.poolUsed;
        m_shadowDebugCtx.overflowPages  = vs.overflowPages;
        m_shadowDebugCtx.drawCalls      = vs.drawCalls;
        m_shadowDebugCtx.cacheHitRate   = vs.cacheHitRate;

        const int levels = m_vsm.levelCount() < IMC_VSM_MAX_LEVELS
                         ? m_vsm.levelCount() : IMC_VSM_MAX_LEVELS;
        m_shadowDebugCtx.vsmLevelCount = levels;
        m_shadowDebugCtx.vsmPagesPerAxis = m_vsm.pagesPerAxis();
        for (int i = 0; i < IMC_VSM_MAX_LEVELS; ++i) {
            if (i < levels) {
                const VkVirtualShadowMap::Stats& ls = m_vsm.levelStats(i);
                m_shadowDebugCtx.levelRequested[i] = ls.pagesRequested;
                m_shadowDebugCtx.levelReused[i]    = ls.pagesReused;
                m_shadowDebugCtx.levelRendered[i]  = ls.pagesRendered;
            } else {
                m_shadowDebugCtx.levelRequested[i] = 0;
                m_shadowDebugCtx.levelReused[i]    = 0;
                m_shadowDebugCtx.levelRendered[i]  = 0;
            }
        }
    } else {
        m_shadowDebugCtx.pagesRequested = 0;
        m_shadowDebugCtx.pagesFrustum   = 0;
        m_shadowDebugCtx.pagesReused    = 0;
        m_shadowDebugCtx.pagesAllocated = 0;
        m_shadowDebugCtx.pagesEvicted   = 0;
        m_shadowDebugCtx.pagesRendered  = 0;
        m_shadowDebugCtx.poolUsed       = 0;
        m_shadowDebugCtx.overflowPages  = 0;
        m_shadowDebugCtx.drawCalls      = 0;
        m_shadowDebugCtx.cacheHitRate   = 0.0f;
        m_shadowDebugCtx.vsmLevelCount  = 0;
        m_shadowDebugCtx.vsmPagesPerAxis = 0;
        for (int i = 0; i < IMC_VSM_MAX_LEVELS; ++i) {
            m_shadowDebugCtx.levelRequested[i] = 0;
            m_shadowDebugCtx.levelReused[i]    = 0;
            m_shadowDebugCtx.levelRendered[i]  = 0;
        }
    }
}
#endif

#if IMC_TEST_HARNESS
bool VkRenderSystem::dumpVsmState(const std::string& path) {
#if IMC_SHADOW_VSM
    if (!m_vsm.isInitialized()) return false;
    return m_vsm.dumpStateJson(path);
#else
    (void)path;
    return false;
#endif
}

void VkRenderSystem::requestVsmRebuild() {
#if IMC_SHADOW_VSM
    m_vsm.markDirty();
#endif
}
#endif

// ============================================================================
// 测试台截图读回
// ============================================================================

bool VkRenderSystem::readbackImageToPPM(VkImage image, VkFormat format, VkExtent2D extent,
                                        bool gammaEncode, const std::string& path,
                                        std::string* err) {
    if (!m_uploadManager.isInitialized()) {
        setError(err, "上传管理器未初始化");
        return false;
    }
    const VkDeviceSize bytes =
        static_cast<VkDeviceSize>(extent.width) * extent.height * 4;
    GpuBuffer buffer;
    if (!buffer.create(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, err,
                       VMA_MEMORY_USAGE_AUTO,
                       VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT, true)) {
        return false;
    }

    const bool copied = m_uploadManager.immediateSubmit([&](VkCommandBuffer cmd) {
        cmdImageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                        VK_ACCESS_2_MEMORY_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                        VK_ACCESS_2_TRANSFER_READ_BIT);

        VkBufferImageCopy region{};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageOffset = { 0, 0, 0 };
        region.imageExtent = { extent.width, extent.height, 1 };
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               buffer.buffer(), 1, &region);

        cmdBufferBarrier(cmd, buffer.buffer(), 0, VK_WHOLE_SIZE,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    }, err);

    if (!copied) {
        buffer.destroy();
        return false;
    }
    buffer.invalidate(0, VK_WHOLE_SIZE);
    const bool written = writePPMFromPixels(buffer.mapped(), extent, format, gammaEncode, path, err);
    buffer.destroy();
    return written;
}

// R16F 单通道图像读回：half → float，按 GL readTextureToPPM 的 float 通道语义做
// pow(v, 1/2.2) gamma 编码后写 PPM。读回后把图像布局恢复为 SHADER_READ_ONLY。
bool VkRenderSystem::readbackR16FToPPM(VkImage image, VkExtent2D extent,
                                       const std::string& path, std::string* err) {
    if (!m_uploadManager.isInitialized()) {
        setError(err, "上传管理器未初始化");
        return false;
    }
    const VkDeviceSize bytes =
        static_cast<VkDeviceSize>(extent.width) * extent.height * sizeof(uint16_t);
    GpuBuffer buffer;
    if (!buffer.create(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, err,
                       VMA_MEMORY_USAGE_AUTO,
                       VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT, true)) {
        return false;
    }

    const bool copied = m_uploadManager.immediateSubmit([&](VkCommandBuffer cmd) {
        cmdImageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                        VK_ACCESS_2_TRANSFER_READ_BIT);

        VkBufferImageCopy region{};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageOffset = { 0, 0, 0 };
        region.imageExtent = { extent.width, extent.height, 1 };
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               buffer.buffer(), 1, &region);

        cmdBufferBarrier(cmd, buffer.buffer(), 0, VK_WHOLE_SIZE,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);

        // 恢复采样布局（后续仍作为延迟光照的 AO 输入）
        cmdImageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT);
    }, err);

    if (!copied) {
        buffer.destroy();
        return false;
    }
    buffer.invalidate(0, VK_WHOLE_SIZE);
    const uint16_t* src = static_cast<const uint16_t*>(buffer.mapped());

    std::filesystem::path outPath(path);
    std::error_code ec;
    if (outPath.has_parent_path()) {
        std::filesystem::create_directories(outPath.parent_path(), ec);
    }
    std::ofstream ofs(path, std::ios::binary);
    if (!ofs) {
        setError(err, "无法写入截图文件: " + path);
        buffer.destroy();
        return false;
    }
    char header[64];
    const int headerLen = std::snprintf(header, sizeof(header), "P6\n%u %u\n255\n",
                                        extent.width, extent.height);
    ofs.write(header, headerLen);

    // Vulkan 缓冲第 0 行即画面顶部，直接顺序写出（无需 GL 那样的上下翻转）
    std::vector<uint8_t> row(static_cast<size_t>(extent.width) * 3);
    auto to8 = [](float v) -> uint8_t {
        v = glm::clamp(v, 0.0f, 1.0f);
        v = std::pow(v, 1.0f / 2.2f);
        return static_cast<uint8_t>(v * 255.0f + 0.5f);
    };
    for (uint32_t y = 0; y < extent.height; ++y) {
        const uint16_t* px = src + static_cast<size_t>(y) * extent.width;
        for (uint32_t x = 0; x < extent.width; ++x) {
            const uint8_t v = to8(halfToFloat(px[x]));
            row[x * 3 + 0] = v;
            row[x * 3 + 1] = v;
            row[x * 3 + 2] = v;
        }
        ofs.write(reinterpret_cast<const char*>(row.data()),
                  static_cast<std::streamsize>(row.size()));
    }
    buffer.destroy();
    if (!ofs.good()) {
        setError(err, "写入截图文件失败: " + path);
        return false;
    }
    return true;
}

// R8 单通道图像读回：直接按 0..255 写灰阶 PPM（与 GL readTextureToPPM 的非 float 分支一致，
// 不做 gamma）。读回后把图像布局恢复为 SHADER_READ_ONLY。
bool VkRenderSystem::readbackR8ToPPM(VkImage image, VkExtent2D extent, const std::string& path,
                                     std::string* err) {
    if (!m_uploadManager.isInitialized()) {
        setError(err, "上传管理器未初始化");
        return false;
    }
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(extent.width) * extent.height;
    GpuBuffer buffer;
    if (!buffer.create(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, err,
                       VMA_MEMORY_USAGE_AUTO,
                       VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT, true)) {
        return false;
    }

    const bool copied = m_uploadManager.immediateSubmit([&](VkCommandBuffer cmd) {
        cmdImageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                        VK_ACCESS_2_TRANSFER_READ_BIT);

        VkBufferImageCopy region{};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageOffset = { 0, 0, 0 };
        region.imageExtent = { extent.width, extent.height, 1 };
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               buffer.buffer(), 1, &region);

        cmdBufferBarrier(cmd, buffer.buffer(), 0, VK_WHOLE_SIZE,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);

        cmdImageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT);
    }, err);

    if (!copied) {
        buffer.destroy();
        return false;
    }
    buffer.invalidate(0, VK_WHOLE_SIZE);
    const uint8_t* src = static_cast<const uint8_t*>(buffer.mapped());

    std::filesystem::path outPath(path);
    std::error_code ec;
    if (outPath.has_parent_path()) {
        std::filesystem::create_directories(outPath.parent_path(), ec);
    }
    std::ofstream ofs(path, std::ios::binary);
    if (!ofs) {
        setError(err, "无法写入截图文件: " + path);
        buffer.destroy();
        return false;
    }
    char header[64];
    const int headerLen = std::snprintf(header, sizeof(header), "P6\n%u %u\n255\n",
                                        extent.width, extent.height);
    ofs.write(header, headerLen);

    std::vector<uint8_t> row(static_cast<size_t>(extent.width) * 3);
    for (uint32_t y = 0; y < extent.height; ++y) {
        const uint8_t* px = src + static_cast<size_t>(y) * extent.width;
        for (uint32_t x = 0; x < extent.width; ++x) {
            row[x * 3 + 0] = px[x];
            row[x * 3 + 1] = px[x];
            row[x * 3 + 2] = px[x];
        }
        ofs.write(reinterpret_cast<const char*>(row.data()),
                  static_cast<std::streamsize>(row.size()));
    }
    buffer.destroy();
    if (!ofs.good()) {
        setError(err, "写入截图文件失败: " + path);
        return false;
    }
    return true;
}

// RGBA16F 多通道读回（G-Buffer position/normal、光照快照等）：half→float，
// clamp 后按 GL readTextureToPPM 的 float 分支做 pow(v, 1/2.2) gamma 编码，
// 输出 RGB 通道到 PPM。oldLayout 为读取前的实际布局，读后恢复 restoreLayout。
bool VkRenderSystem::readbackRGBA16FToPPM(VkImage image, VkExtent2D extent,
                                          VkImageLayout oldLayout, VkImageLayout restoreLayout,
                                          const std::string& path, std::string* err) {
    if (!m_uploadManager.isInitialized()) {
        setError(err, "上传管理器未初始化");
        return false;
    }
    const VkDeviceSize bytes =
        static_cast<VkDeviceSize>(extent.width) * extent.height * 8;
    GpuBuffer buffer;
    if (!buffer.create(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, err,
                       VMA_MEMORY_USAGE_AUTO,
                       VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT, true)) {
        return false;
    }

    const bool copied = m_uploadManager.immediateSubmit([&](VkCommandBuffer cmd) {
        VkPipelineStageFlags2 srcStage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkAccessFlags2 srcAccess = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        if (oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            srcStage = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            srcAccess = VK_ACCESS_2_SHADER_READ_BIT;
        } else if (oldLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
            srcStage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            srcAccess = VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
        }
        cmdImageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT,
                        oldLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        srcStage, srcAccess,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);

        VkBufferImageCopy region{};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageOffset = { 0, 0, 0 };
        region.imageExtent = { extent.width, extent.height, 1 };
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               buffer.buffer(), 1, &region);

        cmdBufferBarrier(cmd, buffer.buffer(), 0, VK_WHOLE_SIZE,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);

        VkPipelineStageFlags2 dstStage =
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        VkAccessFlags2 dstAccess = VK_ACCESS_2_SHADER_READ_BIT;
        if (restoreLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
            dstStage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            dstAccess = VK_ACCESS_2_TRANSFER_READ_BIT;
        }
        cmdImageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, restoreLayout,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                        dstStage, dstAccess);
    }, err);

    if (!copied) {
        buffer.destroy();
        return false;
    }
    buffer.invalidate(0, VK_WHOLE_SIZE);
    const uint16_t* src = static_cast<const uint16_t*>(buffer.mapped());

    std::filesystem::path outPath(path);
    std::error_code ec;
    if (outPath.has_parent_path()) {
        std::filesystem::create_directories(outPath.parent_path(), ec);
    }
    std::ofstream ofs(path, std::ios::binary);
    if (!ofs) {
        setError(err, "无法写入截图文件: " + path);
        buffer.destroy();
        return false;
    }
    char header[64];
    const int headerLen = std::snprintf(header, sizeof(header), "P6\n%u %u\n255\n",
                                        extent.width, extent.height);
    ofs.write(header, headerLen);

    std::vector<uint8_t> row(static_cast<size_t>(extent.width) * 3);
    auto to8 = [](float v) -> uint8_t {
        v = glm::clamp(v, 0.0f, 1.0f);
        v = std::pow(v, 1.0f / 2.2f);
        return static_cast<uint8_t>(v * 255.0f + 0.5f);
    };
    for (uint32_t y = 0; y < extent.height; ++y) {
        const uint16_t* px = src + static_cast<size_t>(y) * extent.width * 4;
        for (uint32_t x = 0; x < extent.width; ++x) {
            row[x * 3 + 0] = to8(halfToFloat(px[x * 4 + 0]));
            row[x * 3 + 1] = to8(halfToFloat(px[x * 4 + 1]));
            row[x * 3 + 2] = to8(halfToFloat(px[x * 4 + 2]));
        }
        ofs.write(reinterpret_cast<const char*>(row.data()),
                  static_cast<std::streamsize>(row.size()));
    }
    buffer.destroy();
    if (!ofs.good()) {
        setError(err, "写入截图文件失败: " + path);
        return false;
    }
    return true;
}

// RGBA8 多通道读回（G-Buffer albedo/properties）：与 GL 非浮点分支一致，
// 直接输出原始 0..255 字节（不做 gamma）。
bool VkRenderSystem::readbackRGBA8ToPPM(VkImage image, VkExtent2D extent,
                                        VkImageLayout oldLayout, VkImageLayout restoreLayout,
                                        const std::string& path, std::string* err) {
    if (!m_uploadManager.isInitialized()) {
        setError(err, "上传管理器未初始化");
        return false;
    }
    const VkDeviceSize bytes =
        static_cast<VkDeviceSize>(extent.width) * extent.height * 4;
    GpuBuffer buffer;
    if (!buffer.create(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, err,
                       VMA_MEMORY_USAGE_AUTO,
                       VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT, true)) {
        return false;
    }

    const bool copied = m_uploadManager.immediateSubmit([&](VkCommandBuffer cmd) {
        cmdImageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT,
                        oldLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);

        VkBufferImageCopy region{};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageOffset = { 0, 0, 0 };
        region.imageExtent = { extent.width, extent.height, 1 };
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               buffer.buffer(), 1, &region);

        cmdBufferBarrier(cmd, buffer.buffer(), 0, VK_WHOLE_SIZE,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);

        cmdImageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, restoreLayout,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT);
    }, err);

    if (!copied) {
        buffer.destroy();
        return false;
    }
    buffer.invalidate(0, VK_WHOLE_SIZE);
    const uint8_t* src = static_cast<const uint8_t*>(buffer.mapped());

    std::filesystem::path outPath(path);
    std::error_code ec;
    if (outPath.has_parent_path()) {
        std::filesystem::create_directories(outPath.parent_path(), ec);
    }
    std::ofstream ofs(path, std::ios::binary);
    if (!ofs) {
        setError(err, "无法写入截图文件: " + path);
        buffer.destroy();
        return false;
    }
    char header[64];
    const int headerLen = std::snprintf(header, sizeof(header), "P6\n%u %u\n255\n",
                                        extent.width, extent.height);
    ofs.write(header, headerLen);

    std::vector<uint8_t> row(static_cast<size_t>(extent.width) * 3);
    for (uint32_t y = 0; y < extent.height; ++y) {
        const uint8_t* px = src + static_cast<size_t>(y) * extent.width * 4;
        for (uint32_t x = 0; x < extent.width; ++x) {
            row[x * 3 + 0] = px[x * 4 + 0];
            row[x * 3 + 1] = px[x * 4 + 1];
            row[x * 3 + 2] = px[x * 4 + 2];
        }
        ofs.write(reinterpret_cast<const char*>(row.data()),
                  static_cast<std::streamsize>(row.size()));
    }
    buffer.destroy();
    if (!ofs.good()) {
        setError(err, "写入截图文件失败: " + path);
        return false;
    }
    return true;
}

// D32 深度读回（场景深度快照）：按 GL readTextureToPPM 的 depth 分支转换（近亮远暗，
// v = 255 * pow(1 - d, 0.25)）。快照固定处于 TRANSFER_SRC_OPTIMAL 布局。
bool VkRenderSystem::readbackDepthToPPM(VkImage image, VkExtent2D extent,
                                        const std::string& path, std::string* err) {
    if (!m_uploadManager.isInitialized()) {
        setError(err, "上传管理器未初始化");
        return false;
    }
    const VkDeviceSize bytes =
        static_cast<VkDeviceSize>(extent.width) * extent.height * 4;
    GpuBuffer buffer;
    if (!buffer.create(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, err,
                       VMA_MEMORY_USAGE_AUTO,
                       VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT, true)) {
        return false;
    }

    const bool copied = m_uploadManager.immediateSubmit([&](VkCommandBuffer cmd) {
        cmdImageBarrier(cmd, image, VK_IMAGE_ASPECT_DEPTH_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                        VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);

        VkBufferImageCopy region{};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageOffset = { 0, 0, 0 };
        region.imageExtent = { extent.width, extent.height, 1 };
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               buffer.buffer(), 1, &region);

        cmdBufferBarrier(cmd, buffer.buffer(), 0, VK_WHOLE_SIZE,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);

        cmdImageBarrier(cmd, image, VK_IMAGE_ASPECT_DEPTH_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    }, err);

    if (!copied) {
        buffer.destroy();
        return false;
    }
    buffer.invalidate(0, VK_WHOLE_SIZE);
    const float* src = static_cast<const float*>(buffer.mapped());

    std::filesystem::path outPath(path);
    std::error_code ec;
    if (outPath.has_parent_path()) {
        std::filesystem::create_directories(outPath.parent_path(), ec);
    }
    std::ofstream ofs(path, std::ios::binary);
    if (!ofs) {
        setError(err, "无法写入截图文件: " + path);
        buffer.destroy();
        return false;
    }
    char header[64];
    const int headerLen = std::snprintf(header, sizeof(header), "P6\n%u %u\n255\n",
                                        extent.width, extent.height);
    ofs.write(header, headerLen);

    std::vector<uint8_t> row(static_cast<size_t>(extent.width) * 3);
    for (uint32_t y = 0; y < extent.height; ++y) {
        const float* px = src + static_cast<size_t>(y) * extent.width;
        for (uint32_t x = 0; x < extent.width; ++x) {
            const float d = glm::clamp(px[x], 0.0f, 1.0f);
            const uint8_t v = static_cast<uint8_t>(255.0f * std::pow(1.0f - d, 0.25f));
            row[x * 3 + 0] = v;
            row[x * 3 + 1] = v;
            row[x * 3 + 2] = v;
        }
        ofs.write(reinterpret_cast<const char*>(row.data()),
                  static_cast<std::streamsize>(row.size()));
    }
    buffer.destroy();
    if (!ofs.good()) {
        setError(err, "写入截图文件失败: " + path);
        return false;
    }
    return true;
}

#if IMC_TEST_HARNESS
bool VkRenderSystem::capturePassToPPM(const std::string& pass, const std::string& path,
                                      std::string* err) {
    if (pass == "final") {
        if (!m_lastFrame.valid() || !m_lastFrameHasData) {
            setError(err, "Vulkan 尚无已渲染帧可读回");
            return false;
        }
        return readbackImageToPPM(m_lastFrame.image(), m_swapchain.format(),
                                  m_swapchain.extent(), true, path, err);
    }
    if (pass == "ao") {
        if (!m_hasRenderedFrame || !m_aoPass.isInitialized()) {
            setError(err, "Vulkan 尚无已渲染帧可读回 AO");
            return false;
        }
        GpuImage& blur = m_aoPass.blurImage(m_lastRenderedSlot);
        if (!blur.valid()) {
            setError(err, "Vulkan AO 模糊输出目标不可用");
            return false;
        }
        return readbackR16FToPPM(blur.image(), m_swapchain.extent(), path, err);
    }
    if (pass == "shadowvis") {
        if (!m_hasRenderedFrame || !m_shadowPass.isInitialized()) {
            setError(err, "Vulkan 尚无已渲染帧可读回 shadowvis");
            return false;
        }
        GpuImage& vis = m_shadowPass.visibilityImage(m_lastRenderedSlot);
        if (!vis.valid()) {
            setError(err, "Vulkan 阴影可见度目标不可用");
            return false;
        }
        return readbackR8ToPPM(vis.image(), m_shadowPass.visibilityExtent(), path, err);
    }
    if (pass == "lighting") {
        if (!m_hasRenderedFrame || !m_lightingSnapshot[m_lastRenderedSlot].valid() ||
            !m_lightingSnapshotValid[m_lastRenderedSlot]) {
            setError(err, "Vulkan 尚无光照快照可读回 lighting");
            return false;
        }
        GpuImage& snap = m_lightingSnapshot[m_lastRenderedSlot];
        return readbackRGBA16FToPPM(snap.image(), m_swapchain.extent(),
                                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, path, err);
    }
    if (pass == "position") {
        setError(err, "Position 附件已移除，位置统一由深度重建（请读回 depth）");
        return false;
    }
    if (pass == "normal") {
        if (!m_hasRenderedFrame) {
            setError(err, "Vulkan 尚无已渲染帧可读回 G-Buffer");
            return false;
        }
        const uint32_t idx = 0u;
        GpuImage& img = m_gBuffer[m_lastRenderedSlot].color[idx];
        if (!img.valid()) {
            setError(err, "Vulkan G-Buffer 目标不可用");
            return false;
        }
        return readbackRGBA16FToPPM(img.image(), m_swapchain.extent(),
                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, path, err);
    }
    if (pass == "albedo" || pass == "properties") {
        if (!m_hasRenderedFrame) {
            setError(err, "Vulkan 尚无已渲染帧可读回 G-Buffer");
            return false;
        }
        const uint32_t idx = (pass == "albedo") ? 1u : 2u;
        GpuImage& img = m_gBuffer[m_lastRenderedSlot].color[idx];
        if (!img.valid()) {
            setError(err, "Vulkan G-Buffer 目标不可用");
            return false;
        }
        return readbackRGBA8ToPPM(img.image(), m_swapchain.extent(),
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, path, err);
    }
    if (pass == "depth") {
        if (!m_hasRenderedFrame || !m_depthSnapshot[m_lastRenderedSlot].valid() ||
            !m_depthSnapshotValid[m_lastRenderedSlot]) {
            setError(err, "Vulkan 尚无场景深度快照可读回 depth");
            return false;
        }
        GpuImage& depth = m_depthSnapshot[m_lastRenderedSlot];
        return readbackDepthToPPM(depth.image(), m_swapchain.extent(), path, err);
    }
    setError(err, "Vulkan 后端不支持的 pass 读回: " + pass);
    return false;
}
#endif

} // namespace render::vk
