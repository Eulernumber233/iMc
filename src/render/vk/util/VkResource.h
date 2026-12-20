#pragma once
#include "../VkContext.h" // volk + VMA 动态函数配置
#include <cstdint>
#include <string>

// 轻量 GPU 资源封装：VMA 分配 + 视图创建/销毁，减少各 pass 的样板代码。
// 约定：资源在 create() 时绑定当前 VkContext 的 Device/Allocator，destroy() 必须
// 在上下文关闭前调用（对象析构会兜底调用 destroy())。
namespace render::vk {

// ---------------------------------------------------------------------------
// GpuImage：VMA 图像 + 默认 VkImageView（避免与全局 VkImage 句柄类型重名）
// ---------------------------------------------------------------------------
class GpuImage {
public:
    GpuImage() = default;
    ~GpuImage();
    GpuImage(const GpuImage&) = delete;
    GpuImage& operator=(const GpuImage&) = delete;
    GpuImage(GpuImage&& o) noexcept;
    GpuImage& operator=(GpuImage&& o) noexcept;

    // 创建 2D 图像（可多层/多 mip）。默认同时创建一个覆盖全部层的默认视图。
    bool create(VkFormat format, VkExtent2D extent, VkImageUsageFlags usage,
                VkImageAspectFlags aspect, uint32_t mipLevels = 1, uint32_t arrayLayers = 1,
                VkImageCreateFlags imageFlags = 0,
                VkImageLayout initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                bool createDefaultView = true, std::string* err = nullptr);

    // 单独创建视图（调用方负责 vkDestroyImageView；适合逐层/逐 mip 视图）。
    VkImageView createView(VkImageViewType viewType, VkImageAspectFlags aspect,
                           uint32_t baseMip, uint32_t mipCount,
                           uint32_t baseLayer, uint32_t layerCount,
                           std::string* err = nullptr) const;

    // 为指定层创建 2D 视图（如 VSM 页池 / CSM 级联层）。
    VkImageView createLayerView(uint32_t layer, std::string* err = nullptr) const;

    void destroy();
    bool valid() const { return m_image != VK_NULL_HANDLE; }

    VkImage image() const { return m_image; }
    VkImageView view() const { return m_view; }
    VkFormat format() const { return m_format; }
    VkExtent2D extent() const { return VkExtent2D{ m_extent.width, m_extent.height }; }
    VkExtent3D extent3D() const { return m_extent; }
    uint32_t mipLevels() const { return m_mipLevels; }
    uint32_t arrayLayers() const { return m_arrayLayers; }
    VkImageAspectFlags aspect() const { return m_aspect; }
    VkImageLayout layout() const { return m_layout; }
    void setLayout(VkImageLayout layout) { m_layout = layout; }

private:
    VkDevice m_device = VK_NULL_HANDLE;
    VmaAllocator m_allocator = VK_NULL_HANDLE;
    VkImage m_image = VK_NULL_HANDLE;
    VmaAllocation m_allocation = VK_NULL_HANDLE;
    VkImageView m_view = VK_NULL_HANDLE;
    VkFormat m_format = VK_FORMAT_UNDEFINED;
    VkExtent3D m_extent{ 0, 0, 1 };
    uint32_t m_mipLevels = 1;
    uint32_t m_arrayLayers = 1;
    VkImageAspectFlags m_aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageLayout m_layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

// ---------------------------------------------------------------------------
// GpuBuffer：VMA 缓冲（可选持久映射；避免与全局 VkBuffer 句柄类型重名）
// ---------------------------------------------------------------------------
class GpuBuffer {
public:
    GpuBuffer() = default;
    ~GpuBuffer();
    GpuBuffer(const GpuBuffer&) = delete;
    GpuBuffer& operator=(const GpuBuffer&) = delete;
    GpuBuffer(GpuBuffer&& o) noexcept;
    GpuBuffer& operator=(GpuBuffer&& o) noexcept;

    // allocFlags 默认 0（设备本地）。需要主机写入时传
    // VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT (+ mapped 标志)，
    // 或通过 mapped=true 懒映射。
    bool create(VkDeviceSize size, VkBufferUsageFlags usage, std::string* err = nullptr,
                VmaMemoryUsage memoryUsage = VMA_MEMORY_USAGE_AUTO,
                VmaAllocationCreateFlags allocFlags = 0,
                bool persistMapped = false);

    void destroy();
    bool valid() const { return m_buffer != VK_NULL_HANDLE; }

    // 映射/解除映射（需要缓冲在创建时带 HOST_ACCESS 标志）。持久映射时 mapped()
    // 直接返回创建时的映射指针。
    void* map();
    void unmap();
    void flush(VkDeviceSize offset = 0, VkDeviceSize size = VK_WHOLE_SIZE);
    void invalidate(VkDeviceSize offset = 0, VkDeviceSize size = VK_WHOLE_SIZE) const;
    void* mapped() const { return m_mapped; }

    VkBuffer buffer() const { return m_buffer; }
    VkDeviceSize size() const { return m_size; }
    VmaAllocation allocation() const { return m_allocation; }

    // 直接在主机映射下写数据（要求缓冲已映射或可映射）。
    bool write(const void* data, VkDeviceSize bytes, VkDeviceSize offset = 0);

private:
    VkDevice m_device = VK_NULL_HANDLE;
    VmaAllocator m_allocator = VK_NULL_HANDLE;
    VkBuffer m_buffer = VK_NULL_HANDLE;
    VmaAllocation m_allocation = VK_NULL_HANDLE;
    VkDeviceSize m_size = 0;
    void* m_mapped = nullptr;
    bool m_mappedExplicit = false;
};

// ---------------------------------------------------------------------------
// 采样器创建辅助
// ---------------------------------------------------------------------------
struct SamplerDesc {
    VkFilter magFilter = VK_FILTER_LINEAR;
    VkFilter minFilter = VK_FILTER_LINEAR;
    VkSamplerMipmapMode mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    VkSamplerAddressMode addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    VkSamplerAddressMode addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    VkSamplerAddressMode addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    bool anisotropyEnable = false;
    float maxAnisotropy = 1.0f;
    float minLod = 0.0f;
    float maxLod = VK_LOD_CLAMP_NONE;
    float mipLodBias = 0.0f;
    bool compareEnable = false;
    VkCompareOp compareOp = VK_COMPARE_OP_NEVER;
    VkBorderColor borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
};

VkSampler createSampler(const SamplerDesc& desc, std::string* err = nullptr);

// 查询物理设备支持的最大各向异性等级（用于 RuntimeConfig::anisotropy=0 的自动值）。
float maxSupportedAnisotropy();

} // namespace render::vk
