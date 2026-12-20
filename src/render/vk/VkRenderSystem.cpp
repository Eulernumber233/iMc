#include "VkRenderSystem.h"
#include "VkGlfw.h"
#include "util/VkUtils.h"
#include "util/VkDebugLabels.h"
#include "util/VkValidationCollector.h"
#include "util/VkProjection.h"
#include "objects/VkTextureMgr.h"
#include "../../RuntimeConfig.h"
#include "../../Camera.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

namespace render::vk {
namespace {

constexpr uint32_t kGBufferColorCount = 4;
// G-Buffer 颜色附件格式，与 OpenGL GlRenderSystem::createGBuffer 保持一致
const VkFormat kGBufferColorFormats[kGBufferColorCount] = {
    VK_FORMAT_R16G16B16A16_SFLOAT, // location 0: gPosition
    VK_FORMAT_R16G16B16A16_SFLOAT, // location 1: gNormal
    VK_FORMAT_R8G8B8A8_UNORM,      // location 2: gAlbedo
    VK_FORMAT_R8G8B8A8_UNORM,      // location 3: gProperties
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

        if (!m_lightingVert.init(device(), "shader/spv/deferred_lighting.vert.spv",
                                 VK_SHADER_STAGE_VERTEX_BIT, err)) break;
        if (!m_lightingFrag.init(device(), "shader/spv/deferred_lighting.frag.spv",
                                 VK_SHADER_STAGE_FRAGMENT_BIT, err)) break;
        m_lightingVert.printReflection();
        m_lightingFrag.printReflection();

        if (!createDescriptorResources(err)) break;
        if (!createGBufferTargets(err)) break;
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
    m_chunkRenderer.shutdown();
    destroyDescriptorResources();
    if (isContextInitialized()) {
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
        "GBuffer_Position", "GBuffer_Normal", "GBuffer_Albedo", "GBuffer_Properties"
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
    return true;
}

void VkRenderSystem::destroyGBufferTargets() {
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        GBufferTargets& gb = m_gBuffer[slot];
        for (uint32_t c = 0; c < kGBufferColorCount; ++c) gb.color[c].destroy();
        gb.depth.destroy();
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
        m_lightingLayout.destroy(device());
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_lightingUniforms[slot].destroy();
        }
        m_fallbackWhite.destroy();
    } else {
        m_gBufferSampler = VK_NULL_HANDLE;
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
            VkImageView views[6] = {
                gb.depth.view(), gb.color[1].view(), gb.color[2].view(),
                gb.color[3].view(), m_fallbackWhite.view(), m_fallbackWhite.view()
            };
            VkDescriptorImageInfo imageInfos[6]{};
            for (uint32_t i = 0; i < 6; ++i) {
                imageInfos[i].sampler = m_gBufferSampler;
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

// ============================================================================
// 延迟光照管线
// ============================================================================

bool VkRenderSystem::createPipelines(std::string* err) {
    destroyPipelines();
    VkDevice dev = device();

    GraphicsPipelineDesc desc;
    desc.layout = m_lightingLayout.pipelineLayout;
    desc.shaders = { &m_lightingVert, &m_lightingFrag };
    desc.colorFormats = { m_swapchain.format() };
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
    m_lightingPipelineFormat = m_swapchain.format();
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
    const VkExtent2D extent = m_swapchain.extent();
    const VkImage swapImage = m_swapchain.image(imageIndex);
    const GBufferTargets& gb = m_gBuffer[frameSlot];

    static const float kGBufferLabelColor[4] = { 0.2f, 0.6f, 0.9f, 1.0f };
    static const float kLightingLabelColor[4] = { 0.9f, 0.7f, 0.2f, 1.0f };

    // 1) 交换链图像：UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL
    cmdTransitionToColorAttachment(cmd, swapImage, VK_IMAGE_LAYOUT_UNDEFINED);

    // 2) G-Buffer 图像：UNDEFINED -> 附件布局（每帧丢弃旧内容）
    for (uint32_t c = 0; c < kGBufferColorCount; ++c) {
        cmdTransitionToColorAttachment(cmd, gb.color[c].image(), VK_IMAGE_LAYOUT_UNDEFINED);
    }
    cmdTransitionToDepthAttachment(cmd, gb.depth.image(), VK_IMAGE_LAYOUT_UNDEFINED);

    // 3) G-Buffer pass 前置工作：host->device 屏障、arena 上传拷贝、GPU 视锥剔除
    cmdBeginLabel(cmd, "ChunkPrePass", kGBufferLabelColor);
    m_chunkRenderer.recordPrePass(cmd, frameSlot);
    cmdEndLabel(cmd);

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

    // 6) 延迟光照 pass：全屏三角形读取 G-Buffer，输出到交换链图像
    cmdBeginLabel(cmd, "LightingPass", kLightingLabelColor);

    VkRenderingAttachmentInfo lightingAttachment{};
    lightingAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    lightingAttachment.imageView = m_swapchain.imageView(imageIndex);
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

    // 7) 把最终画面拷到 m_lastFrame（供测试台 capturePassToPPM("final") 读回），再转 PRESENT
    cmdColorAttachmentToTransferSrc(cmd, swapImage);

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

    cmdTransferSrcToPresent(cmd, swapImage);
}

// ============================================================================
// 帧循环（由 RenderSystem 门面在 World 主循环中驱动）
// ============================================================================

void VkRenderSystem::render(ChunkManager& chunkManager,
                            const glm::mat4& view,
                            const glm::mat4& /*projection*/,
                            std::shared_ptr<Camera> camera,
                            float deltaTime,
                            Player* /*player*/,
                            NetManager* /*netManager*/,
                            DroppedItemManager* /*droppedItems*/) {
    if (!m_initialized) return;
    m_pendingPresent = false;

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
    vkWaitForFences(device(), 1, &frame.inFlightFence, VK_TRUE, UINT64_MAX);

    // 组装每帧全局常量（Vulkan 投影：perspectiveRH_ZO + Y 翻转，见 VkProjection.h）
    const float aspect = static_cast<float>(m_swapchain.extent().width) /
                         static_cast<float>(m_swapchain.extent().height);
    const float fovDeg = camera ? camera->GetFOV() : 45.0f;
    const glm::mat4 vulkanProj =
        perspectiveVulkan(glm::radians(fovDeg), aspect, 0.1f, 1000.0f);

    ChunkFrameGlobals globals{};
    globals.view = view;
    globals.projection = vulkanProj;
    globals.viewProj = vulkanProj * view;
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
        vkWaitForFences(device(), 1, &m_frames[otherSlot].inFlightFence, VK_TRUE, UINT64_MAX);
    }

    // CPU 同步：上传脏 section、重建 draw list、写本帧 host 缓冲
    m_chunkRenderer.sync(chunkManager, m_frameSlot, globals);

    // 光照缓冲扩容后更新 set 3 描述符（此时两个帧槽均已空闲）
    if (m_chunkRenderer.lightBufferGeneration() != m_lastLightBufferGen) {
        m_lastLightBufferGen = m_chunkRenderer.lightBufferGeneration();
        updateLightingLightSets();
    }

    // 若本帧要写共享 arena VBO，需等待另一在途帧槽完成（避免 GPU 读到半更新数据）
    if (m_chunkRenderer.needsExclusiveGpuAccess()) {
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
        lu.invProjection = glm::inverse(vulkanProj);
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

        GpuBuffer& ubo = m_lightingUniforms[m_frameSlot];
        if (ubo.valid() && ubo.mapped()) {
            std::memcpy(ubo.mapped(), &lu, sizeof(lu));
            ubo.flush(0, VK_WHOLE_SIZE);
        }
    }

    uint32_t imageIndex = 0;
    VkResult acquireRes = vkAcquireNextImageKHR(device(), m_swapchain.handle(), UINT64_MAX,
                                                frame.imageAvailable, VK_NULL_HANDLE,
                                                &imageIndex);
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

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(frame.cmd, &beginInfo);
    recordFrame(frame.cmd, imageIndex, m_frameSlot);
    vkEndCommandBuffer(frame.cmd);

    VkCommandBufferSubmitInfo cmdInfo{};
    cmdInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
    cmdInfo.commandBuffer = frame.cmd;

    VkSemaphoreSubmitInfo waitInfo{};
    waitInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    waitInfo.semaphore = frame.imageAvailable;
    waitInfo.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    waitInfo.value = 1;

    VkSemaphoreSubmitInfo signalInfo{};
    signalInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    signalInfo.semaphore = m_swapchain.presentSemaphore(imageIndex);
    signalInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    signalInfo.value = 1;

    VkSubmitInfo2 submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    submit.waitSemaphoreInfoCount = 1;
    submit.pWaitSemaphoreInfos = &waitInfo;
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos = &cmdInfo;
    submit.signalSemaphoreInfoCount = 1;
    submit.pSignalSemaphoreInfos = &signalInfo;

    VkResult submitRes = vkQueueSubmit2(graphicsQueue(), 1, &submit, frame.inFlightFence);
    if (submitRes != VK_SUCCESS) {
        std::cerr << "[Vulkan] vkQueueSubmit2 失败: " << submitRes << std::endl;
        return;
    }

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
    setError(err, "Vulkan 后端尚未实现该 pass 的读回: " + pass +
                      "（当前仅支持 final；其余 pass 在 Step 4-10 补齐）");
    return false;
}
#endif

} // namespace render::vk
