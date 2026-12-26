#include "VkResource.h"
#include "VkDebugLabels.h"
#include <cstring>

namespace render::vk {
namespace {

void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

} // namespace

// ============================================================================
// GpuImage
// ============================================================================

GpuImage::~GpuImage() {
    destroy();
}

GpuImage::GpuImage(GpuImage&& o) noexcept {
    *this = std::move(o);
}

GpuImage& GpuImage::operator=(GpuImage&& o) noexcept {
    if (this == &o) return *this;
    destroy();
    m_device = o.m_device;
    m_allocator = o.m_allocator;
    m_image = o.m_image;
    m_allocation = o.m_allocation;
    m_view = o.m_view;
    m_format = o.m_format;
    m_extent = o.m_extent;
    m_mipLevels = o.m_mipLevels;
    m_arrayLayers = o.m_arrayLayers;
    m_aspect = o.m_aspect;
    m_layout = o.m_layout;
    o.m_device = VK_NULL_HANDLE;
    o.m_allocator = VK_NULL_HANDLE;
    o.m_image = VK_NULL_HANDLE;
    o.m_allocation = VK_NULL_HANDLE;
    o.m_view = VK_NULL_HANDLE;
    o.m_format = VK_FORMAT_UNDEFINED;
    o.m_extent = { 0, 0, 1 };
    o.m_mipLevels = 1;
    o.m_arrayLayers = 1;
    o.m_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return *this;
}

bool GpuImage::create(VkFormat format, VkExtent2D extent, VkImageUsageFlags usage,
                     VkImageAspectFlags aspect, uint32_t mipLevels, uint32_t arrayLayers,
                     VkImageCreateFlags imageFlags, VkImageLayout initialLayout,
                     bool createDefaultView, std::string* err) {
    destroy();
    if (!isContextInitialized()) {
        setError(err, "VkImage::create: Vulkan 上下文未初始化");
        return false;
    }
    m_device = device();
    m_allocator = allocator();

    VkImageCreateInfo imageInfo{};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.flags = imageFlags;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = format;
    imageInfo.extent = { extent.width, extent.height, 1 };
    imageInfo.mipLevels = mipLevels;
    imageInfo.arrayLayers = arrayLayers;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = usage;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = initialLayout;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
    allocInfo.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

    VmaAllocation allocation = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkResult res = vmaCreateImage(m_allocator, &imageInfo, &allocInfo, &image, &allocation, nullptr);
    if (res != VK_SUCCESS) {
        setError(err, "VMA 创建图像失败 (VkResult=" + std::to_string(static_cast<int>(res)) + ")");
        return false;
    }

    m_image = image;
    m_allocation = allocation;
    m_format = format;
    m_extent = { extent.width, extent.height, 1 };
    m_mipLevels = mipLevels;
    m_arrayLayers = arrayLayers;
    m_aspect = aspect;
    m_layout = initialLayout;

    if (createDefaultView) {
        const VkImageViewType viewType = (arrayLayers > 1)
            ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        m_view = createView(viewType, aspect, 0, mipLevels, 0, arrayLayers, err);
        if (m_view == VK_NULL_HANDLE) {
            destroy();
            return false;
        }
    }
    return true;
}

VkImageView GpuImage::createView(VkImageViewType viewType, VkImageAspectFlags aspect,
                                uint32_t baseMip, uint32_t mipCount,
                                uint32_t baseLayer, uint32_t layerCount,
                                std::string* err) const {
    if (m_image == VK_NULL_HANDLE) {
        setError(err, "VkImage::createView: 图像尚未创建");
        return VK_NULL_HANDLE;
    }
    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = m_image;
    viewInfo.viewType = viewType;
    viewInfo.format = m_format;
    viewInfo.subresourceRange.aspectMask = aspect;
    viewInfo.subresourceRange.baseMipLevel = baseMip;
    viewInfo.subresourceRange.levelCount = mipCount;
    viewInfo.subresourceRange.baseArrayLayer = baseLayer;
    viewInfo.subresourceRange.layerCount = layerCount;

    VkImageView view = VK_NULL_HANDLE;
    VkResult res = vkCreateImageView(m_device, &viewInfo, nullptr, &view);
    if (res != VK_SUCCESS) {
        setError(err, "vkCreateImageView 失败 (VkResult=" + std::to_string(static_cast<int>(res)) + ")");
        return VK_NULL_HANDLE;
    }
    return view;
}

VkImageView GpuImage::createLayerView(uint32_t layer, std::string* err) const {
    return createView(VK_IMAGE_VIEW_TYPE_2D, m_aspect, 0, 1, layer, 1, err);
}

void GpuImage::destroy() {
    if (m_device != VK_NULL_HANDLE) {
        if (m_view != VK_NULL_HANDLE) {
            vkDestroyImageView(m_device, m_view, nullptr);
            m_view = VK_NULL_HANDLE;
        }
        if (m_image != VK_NULL_HANDLE) {
            vmaDestroyImage(m_allocator, m_image, m_allocation);
            m_image = VK_NULL_HANDLE;
            m_allocation = VK_NULL_HANDLE;
        }
    }
    m_device = VK_NULL_HANDLE;
    m_allocator = VK_NULL_HANDLE;
    m_format = VK_FORMAT_UNDEFINED;
    m_extent = { 0, 0, 1 };
    m_mipLevels = 1;
    m_arrayLayers = 1;
    m_layout = VK_IMAGE_LAYOUT_UNDEFINED;
}

// ============================================================================
// GpuBuffer
// ============================================================================

GpuBuffer::~GpuBuffer() {
    destroy();
}

GpuBuffer::GpuBuffer(GpuBuffer&& o) noexcept {
    *this = std::move(o);
}

GpuBuffer& GpuBuffer::operator=(GpuBuffer&& o) noexcept {
    if (this == &o) return *this;
    destroy();
    m_device = o.m_device;
    m_allocator = o.m_allocator;
    m_buffer = o.m_buffer;
    m_allocation = o.m_allocation;
    m_size = o.m_size;
    m_mapped = o.m_mapped;
    m_mappedExplicit = o.m_mappedExplicit;
    o.m_device = VK_NULL_HANDLE;
    o.m_allocator = VK_NULL_HANDLE;
    o.m_buffer = VK_NULL_HANDLE;
    o.m_allocation = VK_NULL_HANDLE;
    o.m_size = 0;
    o.m_mapped = nullptr;
    o.m_mappedExplicit = false;
    return *this;
}

bool GpuBuffer::create(VkDeviceSize size, VkBufferUsageFlags usage, std::string* err,
                      VmaMemoryUsage memoryUsage, VmaAllocationCreateFlags allocFlags,
                      bool persistMapped) {
    destroy();
    if (!isContextInitialized()) {
        setError(err, "VkBuffer::create: Vulkan 上下文未初始化");
        return false;
    }
    m_device = device();
    m_allocator = allocator();

    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = size;
    bufferInfo.usage = usage;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = memoryUsage;
    allocInfo.flags = allocFlags;
    if (persistMapped) allocInfo.flags |= VMA_ALLOCATION_CREATE_MAPPED_BIT;

    VmaAllocationInfo allocationInfo{};
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VkResult res = vmaCreateBuffer(m_allocator, &bufferInfo, &allocInfo,
                                   &buffer, &allocation, &allocationInfo);
    if (res != VK_SUCCESS) {
        setError(err, "VMA 创建缓冲失败 (VkResult=" + std::to_string(static_cast<int>(res)) + ")");
        return false;
    }

    m_buffer = buffer;
    m_allocation = allocation;
    m_size = size;
    if (persistMapped && allocationInfo.pMappedData) {
        m_mapped = allocationInfo.pMappedData;
        m_mappedExplicit = false;
    }
    return true;
}

void* GpuBuffer::map() {
    if (m_mapped) return m_mapped;
    if (m_buffer == VK_NULL_HANDLE) return nullptr;
    void* data = nullptr;
    if (vmaMapMemory(m_allocator, m_allocation, &data) != VK_SUCCESS) return nullptr;
    m_mapped = data;
    m_mappedExplicit = true;
    return m_mapped;
}

void GpuBuffer::unmap() {
    if (!m_mappedExplicit || m_buffer == VK_NULL_HANDLE) return;
    vmaUnmapMemory(m_allocator, m_allocation);
    m_mapped = nullptr;
    m_mappedExplicit = false;
}

void GpuBuffer::flush(VkDeviceSize offset, VkDeviceSize size) {
    if (m_buffer == VK_NULL_HANDLE) return;
    vmaFlushAllocation(m_allocator, m_allocation, offset, size);
}

void GpuBuffer::invalidate(VkDeviceSize offset, VkDeviceSize size) const {
    if (m_buffer == VK_NULL_HANDLE) return;
    vmaInvalidateAllocation(m_allocator, m_allocation, offset, size);
}

bool GpuBuffer::write(const void* data, VkDeviceSize bytes, VkDeviceSize offset) {
    if (m_buffer == VK_NULL_HANDLE || !data) return false;
    if (offset + bytes > m_size) return false;
    void* dst = map();
    if (!dst) return false;
    std::memcpy(static_cast<uint8_t*>(dst) + offset, data, static_cast<size_t>(bytes));
    flush(offset, bytes);
    return true;
}

void GpuBuffer::destroy() {
    if (m_device != VK_NULL_HANDLE && m_buffer != VK_NULL_HANDLE) {
        if (m_mappedExplicit) {
            vmaUnmapMemory(m_allocator, m_allocation);
        }
        vmaDestroyBuffer(m_allocator, m_buffer, m_allocation);
    }
    m_device = VK_NULL_HANDLE;
    m_allocator = VK_NULL_HANDLE;
    m_buffer = VK_NULL_HANDLE;
    m_allocation = VK_NULL_HANDLE;
    m_size = 0;
    m_mapped = nullptr;
    m_mappedExplicit = false;
}

// ============================================================================
// 采样器
// ============================================================================

VkSampler createSampler(const SamplerDesc& desc, std::string* err) {
    if (!isContextInitialized()) {
        setError(err, "createSampler: Vulkan 上下文未初始化");
        return VK_NULL_HANDLE;
    }
    VkSamplerCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    info.magFilter = desc.magFilter;
    info.minFilter = desc.minFilter;
    info.mipmapMode = desc.mipmapMode;
    info.addressModeU = desc.addressModeU;
    info.addressModeV = desc.addressModeV;
    info.addressModeW = desc.addressModeW;
    info.mipLodBias = desc.mipLodBias;
    info.anisotropyEnable = desc.anisotropyEnable ? VK_TRUE : VK_FALSE;
    info.maxAnisotropy = desc.anisotropyEnable ? desc.maxAnisotropy : 1.0f;
    info.compareEnable = desc.compareEnable ? VK_TRUE : VK_FALSE;
    info.compareOp = desc.compareOp;
    info.minLod = desc.minLod;
    info.maxLod = desc.maxLod;
    info.borderColor = desc.borderColor;
    info.unnormalizedCoordinates = VK_FALSE;

    VkSampler sampler = VK_NULL_HANDLE;
    VkResult res = vkCreateSampler(device(), &info, nullptr, &sampler);
    if (res != VK_SUCCESS) {
        setError(err, "vkCreateSampler 失败 (VkResult=" + std::to_string(static_cast<int>(res)) + ")");
        return VK_NULL_HANDLE;
    }
    return sampler;
}

float maxSupportedAnisotropy() {
    if (!isContextInitialized()) return 1.0f;
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physicalDevice(), &props);
    return props.limits.maxSamplerAnisotropy;
}

} // namespace render::vk
