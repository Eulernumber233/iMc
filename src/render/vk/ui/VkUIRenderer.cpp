#include "VkUIRenderer.h"
#include "../VkContext.h"
#include "../util/VkDebugLabels.h"
#include "../objects/VkTextureMgr.h"
#include "../../../UI/UIManager.h"
#include "../../../UI/UINumber.h"

#include <glm/gtc/matrix_transform.hpp>

#include <cmath>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <vector>

namespace render::vk {
namespace {

void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

// 圆角矩形 / 文本模式标志位（须与 shader/vk/ui/ui.frag 一致）
constexpr uint32_t kFlagText = 1u;
constexpr uint32_t kFlagRounded = 2u;

} // namespace

VkUIRenderer::VkUIRenderer() = default;

VkUIRenderer::~VkUIRenderer() {
    shutdown();
}

// ============================================================================
// 初始化 / 销毁
// ============================================================================

bool VkUIRenderer::createPipeline(std::string* err) {
    destroyPipeline();
    VkDevice dev = device();

    GraphicsPipelineDesc desc;
    desc.layout = m_layout.pipelineLayout;
    desc.shaders = { &m_vert, &m_frag };
    desc.colorFormats = { m_swapchainFormat };
    desc.depthFormat = VK_FORMAT_UNDEFINED;
    desc.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    desc.cullMode = VK_CULL_MODE_NONE;
    desc.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    desc.depthTestEnable = false;
    desc.depthWriteEnable = false;

    // GL 用 glBlendFunc(SRC_ALPHA, ONE_MINUS_SRC_ALPHA)，alpha 通道同系数
    desc.blendEnable = true;
    desc.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    desc.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    desc.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    desc.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;

    VkVertexInputBindingDescription binding{};
    binding.binding = 0;
    binding.stride = sizeof(UIVertex);
    binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    desc.vertexBindings = { binding };

    auto attr = [](uint32_t loc, VkFormat fmt, uint32_t offset) {
        VkVertexInputAttributeDescription a{};
        a.location = loc;
        a.binding = 0;
        a.format = fmt;
        a.offset = offset;
        return a;
    };
    desc.vertexAttributes = {
        attr(0, VK_FORMAT_R32G32_SFLOAT, static_cast<uint32_t>(offsetof(UIVertex, pos))),
        attr(1, VK_FORMAT_R32G32_SFLOAT, static_cast<uint32_t>(offsetof(UIVertex, uv))),
        attr(2, VK_FORMAT_R32G32B32A32_SFLOAT, static_cast<uint32_t>(offsetof(UIVertex, color))),
        attr(3, VK_FORMAT_R32G32B32A32_SFLOAT, static_cast<uint32_t>(offsetof(UIVertex, rect))),
        attr(4, VK_FORMAT_R32G32_SFLOAT, static_cast<uint32_t>(offsetof(UIVertex, local))),
    };

    m_pipeline = createGraphicsPipeline(dev, desc, VK_NULL_HANDLE, err);
    if (m_pipeline == VK_NULL_HANDLE) {
        destroyPipeline();
        return false;
    }
    setObjectName(dev, VK_OBJECT_TYPE_PIPELINE, (uint64_t)m_pipeline, "Pipeline_UI");
    return true;
}

void VkUIRenderer::destroyPipeline() {
    if (isContextInitialized() && m_pipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(device(), m_pipeline, nullptr);
    }
    m_pipeline = VK_NULL_HANDLE;
}

bool VkUIRenderer::initialize(VkUploadManager* uploadManager, VkFormat swapchainFormat,
                              std::string* err) {
    if (m_initialized) return true;
    if (!isContextInitialized()) {
        setError(err, "VkUIRenderer::initialize: Vulkan 上下文未初始化");
        return false;
    }
    if (!uploadManager || !uploadManager->isInitialized()) {
        setError(err, "VkUIRenderer::initialize: 上传管理器未初始化");
        return false;
    }
    m_uploadManager = uploadManager;
    m_swapchainFormat = swapchainFormat;
    m_textures = &VkTextureMgr::instance();

    do {
        if (!m_vert.init(device(), "shader/spv/ui/ui.vert.spv", VK_SHADER_STAGE_VERTEX_BIT, err))
            break;
        if (!m_frag.init(device(), "shader/spv/ui/ui.frag.spv", VK_SHADER_STAGE_FRAGMENT_BIT, err))
            break;
        if (!buildReflectedLayout(device(), { &m_vert, &m_frag }, &m_layout, err)) break;
        if (m_layout.setLayouts.empty()) {
            setError(err, "VkUIRenderer: ui 着色器没有反射出描述符 set");
            break;
        }

        m_texAllocator.init(device(), 64,
                            { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1.0f } });

        SamplerDesc nearestDesc;
        nearestDesc.magFilter = VK_FILTER_NEAREST;
        nearestDesc.minFilter = VK_FILTER_NEAREST;
        nearestDesc.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        nearestDesc.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        nearestDesc.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        nearestDesc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        nearestDesc.maxLod = 0.0f;
        m_nearestSampler = createSampler(nearestDesc, err);
        if (m_nearestSampler == VK_NULL_HANDLE) break;

        SamplerDesc linearDesc = nearestDesc;
        linearDesc.magFilter = VK_FILTER_LINEAR;
        linearDesc.minFilter = VK_FILTER_LINEAR;
        m_linearSampler = createSampler(linearDesc, err);
        if (m_linearSampler == VK_NULL_HANDLE) break;

        // 1x1 白色纹理：纯色矩形共用（等价于 GL 的 uHasTexture = 0 分支）
        {
            const uint8_t white[4] = { 255, 255, 255, 255 };
            if (!m_whiteImage.create(VK_FORMAT_R8G8B8A8_UNORM, VkExtent2D{ 1, 1 },
                                     VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                     VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0,
                                     VK_IMAGE_LAYOUT_UNDEFINED, true, err)) {
                break;
            }
            if (!m_uploadManager->uploadImage(m_whiteImage.image(),
                                              VkExtent3D{ 1, 1, 1 }, VK_IMAGE_ASPECT_COLOR_BIT,
                                              white, sizeof(white), 0, 0,
                                              VK_IMAGE_LAYOUT_UNDEFINED,
                                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, err)) {
                break;
            }
            m_whiteSet = allocateTextureSet(m_whiteImage.view(), m_nearestSampler);
            if (m_whiteSet == VK_NULL_HANDLE) {
                setError(err, "VkUIRenderer: 白色占位纹理描述符分配失败");
                break;
            }
        }

        if (!createPipeline(err)) break;

        m_vertices.reserve(4096);
        m_batches.reserve(256);
        m_initialized = true;
        return true;
    } while (false);

    shutdown();
    return false;
}

void VkUIRenderer::shutdown() {
    if (isContextInitialized()) {
        vkDeviceWaitIdle(device());
        destroyPipeline();
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_vertexBuffers[slot].destroy();
        }
        for (auto& kv : m_numberTextures) kv.second.image.destroy();
        m_numberTextures.clear();
        for (auto& kv : m_textTextures) kv.second.image.destroy();
        m_textTextures.clear();
        for (auto& r : m_retiredImages) r.image.destroy();
        m_retiredImages.clear();
        m_externalSets.clear();
        m_texAllocator.destroy();
        if (m_nearestSampler != VK_NULL_HANDLE) {
            vkDestroySampler(device(), m_nearestSampler, nullptr);
            m_nearestSampler = VK_NULL_HANDLE;
        }
        if (m_linearSampler != VK_NULL_HANDLE) {
            vkDestroySampler(device(), m_linearSampler, nullptr);
            m_linearSampler = VK_NULL_HANDLE;
        }
        m_whiteImage.destroy();
        m_whiteSet = VK_NULL_HANDLE;
        m_layout.destroy(device());
    } else {
        m_nearestSampler = VK_NULL_HANDLE;
        m_linearSampler = VK_NULL_HANDLE;
        m_whiteSet = VK_NULL_HANDLE;
        m_layout = ReflectedLayout{};
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            m_vertexBuffers[slot] = GpuBuffer{};
        }
    }
    m_vert.destroy();
    m_frag.destroy();
    m_pipeline = VK_NULL_HANDLE;
    m_vertices.clear();
    m_batches.clear();
    m_frame = 0;
    m_initialized = false;
    m_uploadManager = nullptr;
    m_textures = nullptr;
}

bool VkUIRenderer::resize(VkFormat swapchainFormat, std::string* err) {
    if (!m_initialized) return true;
    if (swapchainFormat == m_swapchainFormat) return true;
    m_swapchainFormat = swapchainFormat;
    return createPipeline(err);
}

// ============================================================================
// 纹理描述符
// ============================================================================

VkDescriptorSet VkUIRenderer::allocateTextureSet(VkImageView view, VkSampler sampler) {
    if (m_layout.setLayouts.empty() || view == VK_NULL_HANDLE || sampler == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }
    VkDescriptorSet set = m_texAllocator.allocate(m_layout.setLayouts[0]);
    if (set == VK_NULL_HANDLE) return VK_NULL_HANDLE;

    VkDescriptorImageInfo info{};
    info.sampler = sampler;
    info.imageView = view;
    info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = set;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &info;
    vkUpdateDescriptorSets(device(), 1, &w, 0, nullptr);
    return set;
}

VkDescriptorSet VkUIRenderer::getExternalTextureSet(TextureHandle handle) {
    if (!handle.valid() || !m_textures) return VK_NULL_HANDLE;
    auto it = m_externalSets.find(handle.id);
    if (it != m_externalSets.end()) return it->second;

    VkTextureMgr::Texture2DInfo info{};
    if (!m_textures->getTexture2DInfo(handle, &info) || info.view == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }
    VkDescriptorSet set = allocateTextureSet(info.view, info.sampler);
    if (set == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    m_externalSets.emplace(handle.id, set);
    return set;
}

bool VkUIRenderer::createDynamicTexture(DynamicTexture& entry, uint32_t width, uint32_t height,
                                        const void* rgbaPixels, bool linearFilter) {
    if (width == 0 || height == 0 || !rgbaPixels) return false;
    std::string err;
    GpuImage image;
    if (!image.create(VK_FORMAT_R8G8B8A8_UNORM, VkExtent2D{ width, height },
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0, VK_IMAGE_LAYOUT_UNDEFINED, true,
                      &err)) {
        std::cerr << "[VkUIRenderer] 创建动态纹理失败: " << err << std::endl;
        return false;
    }
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * 4;
    if (!m_uploadManager->uploadImage(image.image(), VkExtent3D{ width, height, 1 },
                                      VK_IMAGE_ASPECT_COLOR_BIT, rgbaPixels, bytes, 0, 0,
                                      VK_IMAGE_LAYOUT_UNDEFINED,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, &err)) {
        std::cerr << "[VkUIRenderer] 上传动态纹理失败: " << err << std::endl;
        image.destroy();
        return false;
    }
    VkSampler sampler = linearFilter ? m_linearSampler : m_nearestSampler;
    VkDescriptorSet set = allocateTextureSet(image.view(), sampler);
    if (set == VK_NULL_HANDLE) {
        image.destroy();
        return false;
    }

    // 旧图像可能仍被在途帧引用：延迟回收（见 record 开头的清理）
    if (entry.image.valid()) {
        m_retiredImages.push_back(RetiredImage{ m_frame, std::move(entry.image) });
    }
    entry.image = std::move(image);
    entry.set = set;
    return true;
}

VkDescriptorSet VkUIRenderer::ensureNumberTexture(const UINumber* number) {
    if (!number || number->m_pixels.empty() || number->m_texW <= 0 || number->m_texH <= 0) {
        return VK_NULL_HANDLE;
    }
    DynamicTexture& entry = m_numberTextures[number];
    if (!entry.image.valid() || entry.version != number->m_textureVersion) {
        if (!createDynamicTexture(entry, static_cast<uint32_t>(number->m_texW),
                                  static_cast<uint32_t>(number->m_texH),
                                  number->m_pixels.data(), false)) {
            return VK_NULL_HANDLE;
        }
        entry.version = number->m_textureVersion;
    }
    entry.lastFrame = m_frame;
    return entry.set;
}

VkDescriptorSet VkUIRenderer::ensureTextTexture(const UIText* text) {
    if (!text) return VK_NULL_HANDLE;
    DynamicTexture& entry = m_textTextures[text];
    if (!entry.image.valid() || entry.version != text->m_textVersion) {
        // 与 GL UIRenderer::ensureTextTexture 相同的占位字形图（64x64，每字符一根竖条）
        const int texSize = 64;
        std::vector<uint8_t> pixels(static_cast<size_t>(texSize) * texSize * 4, 255);
        for (int i = 0; i < static_cast<int>(text->text.length()) && i < 8; ++i) {
            const int x = i * 8;
            for (int y = 20; y < 44; ++y) {
                const size_t idx = (static_cast<size_t>(y) * texSize + x + 2) * 4;
                pixels[idx + 0] = 0;
                pixels[idx + 1] = 0;
                pixels[idx + 2] = 0;
                pixels[idx + 3] = 255;
            }
        }
        if (!createDynamicTexture(entry, static_cast<uint32_t>(texSize),
                                  static_cast<uint32_t>(texSize), pixels.data(), true)) {
            return VK_NULL_HANDLE;
        }
        entry.version = text->m_textVersion;
    }
    entry.lastFrame = m_frame;
    return entry.set;
}

void VkUIRenderer::cleanupStaleTextures() {
    for (auto it = m_numberTextures.begin(); it != m_numberTextures.end();) {
        if (it->second.lastFrame != m_frame) {
            if (it->second.image.valid()) {
                m_retiredImages.push_back(RetiredImage{ m_frame, std::move(it->second.image) });
            }
            it = m_numberTextures.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_textTextures.begin(); it != m_textTextures.end();) {
        if (it->second.lastFrame != m_frame) {
            if (it->second.image.valid()) {
                m_retiredImages.push_back(RetiredImage{ m_frame, std::move(it->second.image) });
            }
            it = m_textTextures.erase(it);
        } else {
            ++it;
        }
    }
}

// ============================================================================
// 组件遍历与四边形生成
// ============================================================================

glm::mat4 VkUIRenderer::componentModel(const UIComponent* c) const {
    // 等价于 UIComponent::calculateTransform（T * R * S，锚点在左下坐标系）
    const glm::vec2 finalPos = c->position - c->size * c->anchor;
    glm::mat4 m = glm::translate(glm::mat4(1.0f), glm::vec3(finalPos, 0.0f));
    if (c->rotation != 0.0f) {
        m = glm::rotate(m, glm::radians(c->rotation), glm::vec3(0.0f, 0.0f, 1.0f));
    }
    m = glm::scale(m, glm::vec3(c->size, 1.0f));
    return m;
}

void VkUIRenderer::drawComponent(const UIComponent* c, const glm::mat4& parentWorld) {
    if (!c || !c->visible) return;

    // UIContainer（含 UISlot/UIHotbar/UIInventory）先把自己的平移乘进父变换，再递归子组件
    if (const auto* container = dynamic_cast<const UIContainer*>(c)) {
        const glm::vec2 finalPos = container->position - container->size * container->anchor;
        const glm::mat4 containerWorld =
            parentWorld * glm::translate(glm::mat4(1.0f), glm::vec3(finalPos, 0.0f));
        for (const auto& child : container->m_children) {
            if (child && child->visible) drawComponent(child.get(), containerWorld);
        }
        return;
    }

    if (const auto* button = dynamic_cast<const UIButton*>(c)) {
        button->m_background->position = button->position;
        button->m_background->size = button->size;
        button->m_background->visible = button->visible;
        drawRect(button->m_background, parentWorld);
        if (!button->label.empty()) {
            button->m_label->position = button->position + glm::vec2(
                (button->size.x - button->m_label->size.x) * 0.5f,
                (button->size.y - button->m_label->size.y) * 0.5f);
            button->m_label->visible = button->visible;
            drawText(button->m_label, parentWorld);
        }
        return;
    }
    if (const auto* rect = dynamic_cast<const UIRect*>(c)) {
        drawRect(rect, parentWorld);
        return;
    }
    if (const auto* image = dynamic_cast<const UIImage*>(c)) {
        drawImage(image, parentWorld);
        return;
    }
    if (const auto* number = dynamic_cast<const UINumber*>(c)) {
        drawNumber(number, parentWorld);
        return;
    }
    if (const auto* text = dynamic_cast<const UIText*>(c)) {
        drawText(text, parentWorld);
        return;
    }
}

void VkUIRenderer::emitQuad(const glm::mat4& worldModel, const glm::vec2& size,
                            VkDescriptorSet set, const glm::vec4& color, uint32_t flags,
                            float radius) {
    if (set == VK_NULL_HANDLE || m_screenWidth <= 0 || m_screenHeight <= 0) return;

    if (m_batches.empty() || m_batches.back().set != set) {
        Batch batch;
        batch.set = set;
        batch.firstVertex = static_cast<uint32_t>(m_vertices.size());
        batch.vertexCount = 0;
        m_batches.push_back(batch);
    }
    Batch& batch = m_batches.back();

    const float sx = 2.0f / static_cast<float>(m_screenWidth);
    const float sy = 2.0f / static_cast<float>(m_screenHeight);
    const glm::vec4 rect(size.x, size.y, radius, static_cast<float>(flags));

    // 与 GL UIRenderer 的静态 quad 一致：局部 (0,1) 为左上，对应 uv(0,0)
    static const glm::vec2 kPos[4] = { { 0.0f, 1.0f }, { 0.0f, 0.0f },
                                       { 1.0f, 0.0f }, { 1.0f, 1.0f } };
    static const glm::vec2 kUv[4] = { { 0.0f, 0.0f }, { 0.0f, 1.0f },
                                      { 1.0f, 1.0f }, { 1.0f, 0.0f } };
    static const int kOrder[6] = { 0, 1, 2, 0, 2, 3 };

    for (int k = 0; k < 6; ++k) {
        const int i = kOrder[k];
        const glm::vec4 wp = worldModel * glm::vec4(kPos[i].x, kPos[i].y, 0.0f, 1.0f);
        UIVertex v;
        // UI 坐标（左下原点、y 向上）→ Vulkan NDC（y 向下）：y=屏幕底部映射到 NDC +1
        v.pos = glm::vec2(wp.x * sx - 1.0f, 1.0f - wp.y * sy);
        v.uv = kUv[i];
        v.color = color;
        v.rect = rect;
        v.local = glm::vec2(kPos[i].x * size.x, kPos[i].y * size.y);
        m_vertices.push_back(v);
    }
    batch.vertexCount += 6;
}

void VkUIRenderer::drawRect(const UIRect* rect, const glm::mat4& parentWorld) {
    if (!rect || !rect->visible) return;
    const glm::mat4 worldModel = parentWorld * componentModel(rect);
    const uint32_t flags = (rect->borderRadius > 0.0f) ? kFlagRounded : 0u;
    const glm::vec4 color(rect->color.x, rect->color.y, rect->color.z,
                          rect->color.w * rect->alpha);
    emitQuad(worldModel, rect->size, m_whiteSet, color, flags, rect->borderRadius);
}

void VkUIRenderer::drawImage(const UIImage* image, const glm::mat4& parentWorld) {
    if (!image || !image->visible || !image->hasTexture()) return;

    TextureHandle handle = image->textureOverride.valid()
        ? image->textureOverride
        : (m_textures ? m_textures->getTexture2D(image->textureName) : TextureHandle{});
    if (!handle.valid()) return;
    VkDescriptorSet set = getExternalTextureSet(handle);
    if (set == VK_NULL_HANDLE) return;

    const glm::mat4 worldModel = parentWorld * componentModel(image);
    // GL 图像绘制忽略 color.rgb，只有 alpha 生效
    emitQuad(worldModel, image->size, set, glm::vec4(1.0f, 1.0f, 1.0f, image->alpha), 0u, 0.0f);
}

void VkUIRenderer::drawText(const UIText* text, const glm::mat4& parentWorld) {
    if (!text || !text->visible || text->text.empty()) return;
    VkDescriptorSet set = ensureTextTexture(text);
    if (set == VK_NULL_HANDLE) return;

    const glm::mat4 worldModel = parentWorld * componentModel(text);
    const glm::vec4 color(text->textColor.x, text->textColor.y, text->textColor.z,
                          text->textColor.w * text->alpha);
    emitQuad(worldModel, text->size, set, color, kFlagText, 0.0f);
}

void VkUIRenderer::drawNumber(const UINumber* number, const glm::mat4& parentWorld) {
    if (!number || !number->visible) return;
    VkDescriptorSet set = ensureNumberTexture(number);
    if (set == VK_NULL_HANDLE) return;

    const glm::mat4 worldModel = parentWorld * componentModel(number);
    emitQuad(worldModel, number->size, set, glm::vec4(1.0f, 1.0f, 1.0f, number->alpha), 0u, 0.0f);
}

// ============================================================================
// 每帧录制
// ============================================================================

bool VkUIRenderer::ensureVertexCapacity(uint32_t frameSlot, uint32_t vertexCount) {
    const VkDeviceSize need = static_cast<VkDeviceSize>(vertexCount) * sizeof(UIVertex);
    GpuBuffer& vb = m_vertexBuffers[frameSlot % kFrameOverlap];
    if (vb.valid() && vb.size() >= need) return true;

    VkDeviceSize cap = 4096 * sizeof(UIVertex);
    if (vb.valid() && vb.size() * 2 > cap) cap = vb.size() * 2;
    while (cap < need) cap *= 2;

    if (vb.valid()) vb.destroy();
    std::string err;
    if (!vb.create(cap, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &err, VMA_MEMORY_USAGE_AUTO,
                   VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                       VMA_ALLOCATION_CREATE_MAPPED_BIT,
                   true)) {
        std::cerr << "[VkUIRenderer] 创建 UI 顶点缓冲失败: " << err << std::endl;
        return false;
    }
    return true;
}

void VkUIRenderer::record(VkCommandBuffer cmd, UIManager& ui, int screenWidth, int screenHeight,
                          uint32_t frameSlot) {
    if (!m_initialized || !m_pipeline) return;

    ++m_frame;
    // 回收至少 kFrameOverlap 帧前替换掉的动态纹理（对应帧槽的 fence 已在后续帧等待过）
    for (auto it = m_retiredImages.begin(); it != m_retiredImages.end();) {
        if (m_frame >= it->retireFrame + static_cast<int>(kFrameOverlap)) {
            it->image.destroy();
            it = m_retiredImages.erase(it);
        } else {
            ++it;
        }
    }

    m_screenWidth = screenWidth;
    m_screenHeight = screenHeight;
    m_vertices.clear();
    m_batches.clear();

    const auto& components = ui.getSortedComponents();
    const glm::mat4 identity(1.0f);
    for (const auto& component : components) {
        if (component && component->visible) {
            drawComponent(component.get(), identity);
        }
    }
    cleanupStaleTextures();

    if (m_vertices.empty() || m_batches.empty()) return;
    if (!ensureVertexCapacity(frameSlot, static_cast<uint32_t>(m_vertices.size()))) return;

    GpuBuffer& vb = m_vertexBuffers[frameSlot % kFrameOverlap];
    std::memcpy(vb.mapped(), m_vertices.data(), m_vertices.size() * sizeof(UIVertex));
    vb.flush(0, VK_WHOLE_SIZE);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline);

    VkViewport vp{};
    vp.x = 0.0f;
    vp.y = 0.0f;
    vp.width = static_cast<float>(screenWidth);
    vp.height = static_cast<float>(screenHeight);
    vp.minDepth = 0.0f;
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &vp);

    VkRect2D scissor{};
    scissor.offset = { 0, 0 };
    scissor.extent = { static_cast<uint32_t>(screenWidth), static_cast<uint32_t>(screenHeight) };
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    VkBuffer buffer = vb.buffer();
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &buffer, &offset);

    VkDescriptorSet boundSet = VK_NULL_HANDLE;
    for (const Batch& batch : m_batches) {
        if (batch.set != boundSet) {
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_layout.pipelineLayout,
                                    0, 1, &batch.set, 0, nullptr);
            boundSet = batch.set;
        }
        vkCmdDraw(cmd, batch.vertexCount, 1, batch.firstVertex, 0);
    }
}

} // namespace render::vk
