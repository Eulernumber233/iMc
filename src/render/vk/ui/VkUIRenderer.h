#pragma once
#include "../util/VkResource.h"
#include "../util/VkUploadManager.h"
#include "../util/VkPipelineBuilder.h"
#include "../util/VkDescriptorAllocator.h"
#include "../VkShader.h"
#include "../../../Handles.h"

#include <glm/glm.hpp>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

class UIManager;
class UIComponent;
class UIRect;
class UIImage;
class UIText;
class UINumber;
class UIButton;

namespace render::vk {

class VkTextureMgr;

// ── Vulkan 版 UI 渲染器（对应 GL render/ui/UIRenderer）──────────────
// 数据层（src/UI/）保持不变：本类遍历 UIManager 组件树，把每个组件烘焙成
// 2D 批处理四边形（顶点坐标在 CPU 侧完成层级变换并转换为 Vulkan NDC），
// 按纹理描述符 set 分批用 vkCmdDraw 绘制。
//   - 纹理：UIImage 走 VkTextureMgr 句柄/纹理名；UINumber/UIText 的 CPU 像素
//     在这里懒创建/缓存为动态纹理（版本号变化时重建，旧图像延迟 2 帧回收）。
//   - 绘制时机：recordFrame 末尾（第一人称 pass 之后）直接画到交换链图像，
//     与 GL 一样不参与 TAA，深度测试关闭，标准 alpha 混合。
class VkUIRenderer {
public:
    static constexpr uint32_t kFrameOverlap = 2;

    VkUIRenderer();
    ~VkUIRenderer();
    VkUIRenderer(const VkUIRenderer&) = delete;
    VkUIRenderer& operator=(const VkUIRenderer&) = delete;

    bool initialize(VkUploadManager* uploadManager, VkFormat swapchainFormat,
                    std::string* err = nullptr);
    void shutdown();
    bool isInitialized() const { return m_initialized; }

    // 交换链格式变化时重建管线（调用前须先 vkDeviceWaitIdle）。
    bool resize(VkFormat swapchainFormat, std::string* err = nullptr);

    // 在 recordFrame 中调用（处于交换链颜色附件的 dynamic rendering 内）：
    // 构建本帧顶点批次并发出绘制命令。frameSlot 选择本帧槽的顶点缓冲。
    void record(VkCommandBuffer cmd, UIManager& ui, int screenWidth, int screenHeight,
                uint32_t frameSlot);

private:
    struct UIVertex {
        glm::vec2 pos;    // Vulkan NDC
        glm::vec2 uv;
        glm::vec4 color;
        glm::vec4 rect;   // xy=像素尺寸, z=圆角半径, w=标志
        glm::vec2 local;  // 元素局部像素坐标（左下原点）
    };
    static_assert(sizeof(UIVertex) == 56, "UIVertex 须与 ui.vert 顶点属性布局一致");

    struct Batch {
        VkDescriptorSet set = VK_NULL_HANDLE;
        uint32_t firstVertex = 0;
        uint32_t vertexCount = 0;
    };

    struct DynamicTexture {
        GpuImage image;
        VkDescriptorSet set = VK_NULL_HANDLE;
        uint32_t version = 0;
        int lastFrame = 0;
    };

    struct RetiredImage {
        int retireFrame = 0;
        GpuImage image;
    };

    bool createPipeline(std::string* err);
    void destroyPipeline();
    bool ensureVertexCapacity(uint32_t frameSlot, uint32_t vertexCount);

    VkDescriptorSet allocateTextureSet(VkImageView view, VkSampler sampler);
    VkDescriptorSet getExternalTextureSet(TextureHandle handle);
    bool createDynamicTexture(DynamicTexture& entry, uint32_t width, uint32_t height,
                              const void* rgbaPixels, bool linearFilter);
    VkDescriptorSet ensureNumberTexture(const UINumber* number);
    VkDescriptorSet ensureTextTexture(const UIText* text);
    void cleanupStaleTextures();

    void drawComponent(const UIComponent* c, const glm::mat4& parentWorld);
    void drawRect(const UIRect* rect, const glm::mat4& parentWorld);
    void drawImage(const UIImage* image, const glm::mat4& parentWorld);
    void drawText(const UIText* text, const glm::mat4& parentWorld);
    void drawNumber(const UINumber* number, const glm::mat4& parentWorld);
    void emitQuad(const glm::mat4& worldModel, const glm::vec2& size, VkDescriptorSet set,
                  const glm::vec4& color, uint32_t flags, float radius);
    glm::mat4 componentModel(const UIComponent* c) const;

    bool m_initialized = false;
    VkUploadManager* m_uploadManager = nullptr;
    VkFormat m_swapchainFormat = VK_FORMAT_UNDEFINED;
    VkTextureMgr* m_textures = nullptr;

    ShaderModule m_vert;
    ShaderModule m_frag;
    ReflectedLayout m_layout;
    VkPipeline m_pipeline = VK_NULL_HANDLE;

    DescriptorAllocator m_texAllocator;
    VkSampler m_nearestSampler = VK_NULL_HANDLE;
    VkSampler m_linearSampler = VK_NULL_HANDLE;
    GpuImage m_whiteImage;
    VkDescriptorSet m_whiteSet = VK_NULL_HANDLE;

    GpuBuffer m_vertexBuffers[kFrameOverlap];

    std::unordered_map<uint32_t, VkDescriptorSet> m_externalSets;
    std::unordered_map<const UINumber*, DynamicTexture> m_numberTextures;
    std::unordered_map<const UIText*, DynamicTexture> m_textTextures;
    std::vector<RetiredImage> m_retiredImages;

    // 每帧临时构建数据
    std::vector<UIVertex> m_vertices;
    std::vector<Batch> m_batches;
    int m_frame = 0;
    int m_screenWidth = 0;
    int m_screenHeight = 0;
};

} // namespace render::vk
