#pragma once
#include "../../../Handles.h"
#include "../VkContext.h"
#include "../util/VkResource.h"
#include "../util/VkUploadManager.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

// Vulkan 版纹理管理器（对应 render/gl/TextureMgr）：
//   - 解析 assets/textures/textures_config.json（jsoncpp 0.5.0）并用 stb_image 加载像素；
//   - 方块纹理数组（sampler2DArray，mipmap + 各向异性）；
//   - 2D 纹理（UI / 物品图标等），对外以 API 中立的 TextureHandle 表示；
//   - Cube 纹理（skybox）；
//   - 采样器缓存（按过滤/寻址/各向异性组合复用）。
// 资源在持久 VkContext 中创建一次，跨 World 会话共享；仅在进程退出（持久上下文销毁）时释放。
namespace render::vk {

class VkTextureMgr {
public:
    static VkTextureMgr& instance();

    VkTextureMgr(const VkTextureMgr&) = delete;
    VkTextureMgr& operator=(const VkTextureMgr&) = delete;

    bool initialize(std::string* err = nullptr);
    void shutdown();
    bool isInitialized() const { return m_initialized; }

    // ---- 方块纹理数组 ----
    struct BlockArrayInfo {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkSampler sampler = VK_NULL_HANDLE;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t mipLevels = 0;
        uint32_t layerCount = 0;
    };
    const BlockArrayInfo& blockArray() const { return m_blockArray; }
    int getTextureLayerIndex(const std::string& name) const;

    // ---- 2D 纹理 ----
    struct Texture2DInfo {
        VkImageView view = VK_NULL_HANDLE;
        VkSampler sampler = VK_NULL_HANDLE;
        uint32_t width = 0;
        uint32_t height = 0;
        bool isSRGB = false;
    };
    // 按名查句柄（未加载返回无效句柄）
    TextureHandle getTexture2D(const std::string& name) const;
    // 按句柄查询 GPU 视图/采样器
    bool getTexture2DInfo(TextureHandle handle, Texture2DInfo* out) const;

    // 手动加载 2D 纹理（name 已存在则直接返回旧句柄）。path 为相对工作目录的路径
    // （或以 "assets/textures/" 为基准的相对路径，与 GL TextureMgr 保持一致）。
    TextureHandle loadTexture2DManual(const std::string& name, const std::string& path,
                                      bool isSRGB = false);

    // 按 ItemRegistry 的 debug_mode/load_in_debug 过滤加载物品图标，回填 iconTexture。
    void loadItemIcons();

    // 用已读出的 RGBA8 像素注册一张 2D 纹理（离屏渲染结果等），返回句柄。
    // name 已存在则直接返回旧句柄。
    TextureHandle registerTexture2DFromRGBA(const std::string& name, uint32_t width,
                                            uint32_t height, const void* rgbaPixels,
                                            bool isSRGB = false);

    // ---- Cube 纹理 ----
    VkImageView getCubeView(const std::string& name) const;
    VkSampler getCubeSampler(const std::string& name) const;

    VkUploadManager& uploadManager() { return m_uploadManager; }

private:
    VkTextureMgr() = default;
    ~VkTextureMgr();

    struct Texture2DEntry {
        GpuImage image;
        VkSampler sampler = VK_NULL_HANDLE;
        uint32_t width = 0;
        uint32_t height = 0;
        bool isSRGB = false;
        std::string name;
    };

    struct CubeEntry {
        GpuImage image;
        VkImageView cubeView = VK_NULL_HANDLE;
        VkSampler sampler = VK_NULL_HANDLE;
        uint32_t width = 0;
        uint32_t height = 0;
        std::string name;
    };

    bool parseAndLoad(std::string* err);
    VkSampler getOrCreateSampler(VkFilter mag, VkFilter min, VkSamplerMipmapMode mipMode,
                                 VkSamplerAddressMode wrapU, VkSamplerAddressMode wrapV,
                                 bool anisotropyEnable, float maxAnisotropy,
                                 bool compareEnable = false,
                                 VkCompareOp compareOp = VK_COMPARE_OP_NEVER);
    // 通用 2D 图像创建 + 上传 +（可选）mip 生成，最终布局 SHADER_READ_ONLY_OPTIMAL。
    bool create2DTexture(uint32_t width, uint32_t height, const void* pixels, size_t bytes,
                         bool generateMips, GpuImage* outImage, std::string* err);
    TextureHandle register2DTexture(const std::string& name, uint32_t width, uint32_t height,
                                    bool isSRGB, GpuImage&& image, VkSampler sampler);

    VkUploadManager m_uploadManager;
    bool m_initialized = false;

    GpuImage m_blockArrayImage; // 方块纹理数组图像（+默认 2D_ARRAY 视图）
    BlockArrayInfo m_blockArray;
    std::unordered_map<std::string, int> m_layerIndex;

    uint32_t m_nextHandle = 1;
    std::unordered_map<std::string, TextureHandle> m_nameToHandle;
    std::unordered_map<uint32_t, std::unique_ptr<Texture2DEntry>> m_textures2D;

    // 采样器缓存：key = (mag,min,mipMode,wrapU,wrapV,aniso,compare,compareOp)
    std::map<std::tuple<int, int, int, int, int, int, int, int>, VkSampler> m_samplerCache;

    std::unordered_map<std::string, std::unique_ptr<CubeEntry>> m_cubes;
};

} // namespace render::vk
