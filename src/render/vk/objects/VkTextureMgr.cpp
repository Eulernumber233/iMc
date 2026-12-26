#include "VkTextureMgr.h"
#include "../util/VkUtils.h"
#include "../util/VkDebugLabels.h"
#include "../../../RuntimeConfig.h"
#include "../../../chunk/BlockType.h"
#include "../../../item/ItemDefinition.h"
#include "../../../item/ItemRegistry.h"
#include "stb/stb_image.h"
#include <json/json.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>

namespace render::vk {
namespace {

enum class WrapMode { Repeat, ClampToEdge, MirroredRepeat };
enum class FilterMode {
    Nearest,
    Linear,
    NearestMipmapNearest,
    LinearMipmapNearest,
    NearestMipmapLinear,
    LinearMipmapLinear,
};

struct Tex2DCfg {
    std::string name;
    std::string path;
    std::string category = "block";
    bool isSRGB = false;
    int index = -1;
    WrapMode wrapS = WrapMode::Repeat;
    WrapMode wrapT = WrapMode::Repeat;
    FilterMode minFilter = FilterMode::NearestMipmapNearest;
    FilterMode magFilter = FilterMode::Nearest;
};

struct CubeCfg {
    std::string name;
    std::vector<std::string> faces;
    WrapMode wrapS = WrapMode::ClampToEdge;
    WrapMode wrapT = WrapMode::ClampToEdge;
    WrapMode wrapR = WrapMode::ClampToEdge;
    FilterMode minFilter = FilterMode::Linear;
    FilterMode magFilter = FilterMode::Linear;
};

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

WrapMode parseWrap(const std::string& s) {
    const std::string l = toLower(s);
    if (l == "clamp_to_edge") return WrapMode::ClampToEdge;
    if (l == "mirror_repeat") return WrapMode::MirroredRepeat;
    return WrapMode::Repeat;
}

FilterMode parseFilter(const std::string& s, FilterMode def) {
    if (s.empty()) return def;
    const std::string l = toLower(s);
    if (l == "linear") return FilterMode::Linear;
    if (l == "nearest") return FilterMode::Nearest;
    if (l == "linear_mipmap_linear") return FilterMode::LinearMipmapLinear;
    if (l == "linear_mipmap_nearest") return FilterMode::LinearMipmapNearest;
    if (l == "nearest_mipmap_linear") return FilterMode::NearestMipmapLinear;
    if (l == "nearest_mipmap_nearest") return FilterMode::NearestMipmapNearest;
    return def;
}

bool filterUsesMips(FilterMode f) {
    return f == FilterMode::NearestMipmapNearest || f == FilterMode::LinearMipmapNearest ||
           f == FilterMode::NearestMipmapLinear || f == FilterMode::LinearMipmapLinear;
}

VkFilter toVkMagFilter(FilterMode f) {
    return (f == FilterMode::Nearest) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
}

VkFilter toVkMinFilter(FilterMode f) {
    switch (f) {
    case FilterMode::Nearest:
    case FilterMode::NearestMipmapNearest:
    case FilterMode::NearestMipmapLinear:
        return VK_FILTER_NEAREST;
    default:
        return VK_FILTER_LINEAR;
    }
}

VkSamplerMipmapMode toVkMipmapMode(FilterMode f) {
    switch (f) {
    case FilterMode::LinearMipmapLinear:
    case FilterMode::NearestMipmapLinear:
        return VK_SAMPLER_MIPMAP_MODE_LINEAR;
    default:
        return VK_SAMPLER_MIPMAP_MODE_NEAREST;
    }
}

VkSamplerAddressMode toVkAddressMode(WrapMode w) {
    switch (w) {
    case WrapMode::ClampToEdge: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case WrapMode::MirroredRepeat: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

uint32_t computeMipLevels(uint32_t w, uint32_t h) {
    uint32_t dim = std::max(w, h);
    uint32_t levels = 1;
    while (dim > 1) {
        dim >>= 1;
        ++levels;
    }
    return levels;
}

// 配置里的相对路径以 assets/textures/ 为基准；物品图标等已是 "assets/..." 前缀则直接使用。
std::string resolveTexturePath(const std::string& rel) {
    if (rel.rfind("assets/", 0) == 0) return rel;
    return "assets/textures/" + rel;
}

void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

} // namespace

VkTextureMgr::~VkTextureMgr() {
    shutdown();
}

VkTextureMgr& VkTextureMgr::instance() {
    static VkTextureMgr inst;
    return inst;
}

bool VkTextureMgr::initialize(std::string* err) {
    shutdown();
    if (!isContextInitialized()) {
        setError(err, "VkTextureMgr::initialize: Vulkan 上下文未初始化");
        return false;
    }
    if (!m_uploadManager.init(err)) return false;

    stbi_set_flip_vertically_on_load(false);
    if (!parseAndLoad(err)) {
        shutdown();
        return false;
    }

    m_initialized = true;
    return true;
}

void VkTextureMgr::shutdown() {
    if (!isContextInitialized()) {
        m_textures2D.clear();
        m_nameToHandle.clear();
        m_layerIndex.clear();
        m_cubes.clear();
        m_blockArray = BlockArrayInfo{};
        m_uploadManager.shutdown();
        m_initialized = false;
        return;
    }
    VkDevice dev = device();
    // 立方体视图先于其底层图像销毁
    for (auto& kv : m_cubes) {
        if (kv.second && kv.second->cubeView != VK_NULL_HANDLE) {
            vkDestroyImageView(dev, kv.second->cubeView, nullptr);
            kv.second->cubeView = VK_NULL_HANDLE;
        }
    }
    m_cubes.clear();
    m_textures2D.clear();
    m_nameToHandle.clear();
    m_layerIndex.clear();
    for (auto& entry : m_samplerCache) {
        if (entry.second != VK_NULL_HANDLE) vkDestroySampler(dev, entry.second, nullptr);
    }
    m_samplerCache.clear();
    m_blockArrayImage.destroy();
    m_blockArray = BlockArrayInfo{};
    m_uploadManager.shutdown();
    m_initialized = false;
}

VkSampler VkTextureMgr::getOrCreateSampler(VkFilter mag, VkFilter min,
                                           VkSamplerMipmapMode mipMode,
                                           VkSamplerAddressMode wrapU,
                                           VkSamplerAddressMode wrapV,
                                           bool anisotropyEnable, float maxAnisotropy,
                                           bool compareEnable, VkCompareOp compareOp) {
    const int anisoKey = anisotropyEnable
        ? static_cast<int>(std::lround(std::max(1.0f, maxAnisotropy))) : 0;
    auto key = std::make_tuple(static_cast<int>(mag), static_cast<int>(min),
                               static_cast<int>(mipMode), static_cast<int>(wrapU),
                               static_cast<int>(wrapV), anisoKey,
                               compareEnable ? 1 : 0, static_cast<int>(compareOp));
    auto it = m_samplerCache.find(key);
    if (it != m_samplerCache.end()) return it->second;

    SamplerDesc desc;
    desc.magFilter = mag;
    desc.minFilter = min;
    desc.mipmapMode = mipMode;
    desc.addressModeU = wrapU;
    desc.addressModeV = wrapV;
    desc.addressModeW = wrapU;
    desc.anisotropyEnable = anisotropyEnable && anisoKey > 1;
    desc.maxAnisotropy = static_cast<float>(std::max(1, anisoKey));
    desc.minLod = 0.0f;
    desc.maxLod = VK_LOD_CLAMP_NONE;
    desc.compareEnable = compareEnable;
    desc.compareOp = compareOp;

    std::string err;
    VkSampler sampler = createSampler(desc, &err);
    if (sampler == VK_NULL_HANDLE) {
        std::cerr << "[VkTextureMgr] createSampler 失败: " << err << std::endl;
        return VK_NULL_HANDLE;
    }
    m_samplerCache.emplace(key, sampler);
    return sampler;
}

bool VkTextureMgr::create2DTexture(uint32_t width, uint32_t height, const void* pixels,
                                   size_t bytes, bool generateMips, GpuImage* outImage,
                                   std::string* err) {
    const uint32_t mipLevels = generateMips ? computeMipLevels(width, height) : 1;
    if (!outImage->create(VK_FORMAT_R8G8B8A8_UNORM, VkExtent2D{ width, height },
                          VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                              VK_IMAGE_USAGE_SAMPLED_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT, mipLevels, 1, 0,
                          VK_IMAGE_LAYOUT_UNDEFINED, true, err)) {
        return false;
    }

    const VkExtent3D extent{ width, height, 1 };
    if (mipLevels == 1) {
        return m_uploadManager.uploadImage(outImage->image(), extent, VK_IMAGE_ASPECT_COLOR_BIT,
                                           pixels, bytes, 0, 0,
                                           VK_IMAGE_LAYOUT_UNDEFINED,
                                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, err);
    }

    // 上传 mip0 到 TRANSFER_DST，随后在一个一次性提交里 blit 生成后续 mip 并转采样布局
    if (!m_uploadManager.uploadImage(outImage->image(), extent, VK_IMAGE_ASPECT_COLOR_BIT,
                                     pixels, bytes, 0, 0,
                                     VK_IMAGE_LAYOUT_UNDEFINED,
                                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, err)) {
        return false;
    }
    return m_uploadManager.immediateSubmit([&](VkCommandBuffer cmd) {
        cmdImageBarrier(cmd, outImage->image(), VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                        0, 1, 0, 1);
        uint32_t srcW = width, srcH = height;
        for (uint32_t lvl = 1; lvl < mipLevels; ++lvl) {
            const uint32_t dstW = std::max(1u, srcW >> 1);
            const uint32_t dstH = std::max(1u, srcH >> 1);
            cmdImageBarrier(cmd, outImage->image(), VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                            lvl, 1, 0, 1);
            VkImageBlit blit{};
            blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, lvl - 1, 0, 1 };
            blit.srcOffsets[0] = { 0, 0, 0 };
            blit.srcOffsets[1] = { (int32_t)srcW, (int32_t)srcH, 1 };
            blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, lvl, 0, 1 };
            blit.dstOffsets[0] = { 0, 0, 0 };
            blit.dstOffsets[1] = { (int32_t)dstW, (int32_t)dstH, 1 };
            vkCmdBlitImage(cmd, outImage->image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           outImage->image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &blit, VK_FILTER_LINEAR);
            cmdImageBarrier(cmd, outImage->image(), VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                            lvl, 1, 0, 1);
            srcW = dstW;
            srcH = dstH;
        }
        cmdImageBarrier(cmd, outImage->image(), VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT,
                        0, mipLevels, 0, 1);
    }, err);
}

TextureHandle VkTextureMgr::register2DTexture(const std::string& name, uint32_t width,
                                              uint32_t height, bool isSRGB, GpuImage&& image,
                                              VkSampler sampler) {
    auto entry = std::make_unique<Texture2DEntry>();
    entry->image = std::move(image);
    entry->sampler = sampler;
    entry->width = width;
    entry->height = height;
    entry->isSRGB = isSRGB;
    entry->name = name;
    const uint32_t id = m_nextHandle++;
    m_textures2D.emplace(id, std::move(entry));
    m_nameToHandle[name] = TextureHandle{ id };
    return TextureHandle{ id };
}

TextureHandle VkTextureMgr::loadTexture2DManual(const std::string& name, const std::string& path,
                                                bool isSRGB) {
    auto existing = m_nameToHandle.find(name);
    if (existing != m_nameToHandle.end()) return existing->second;
    if (!m_initialized) return TextureHandle{};

    const std::string fullPath = resolveTexturePath(path);
    int w = 0, h = 0, ch = 0;
    unsigned char* data = stbi_load(fullPath.c_str(), &w, &h, &ch, 4);
    if (!data || w <= 0 || h <= 0) {
        if (RuntimeConfig::get().verboseTextureLoading) {
            std::cerr << "[VkTextureMgr] 纹理加载失败: " << fullPath << std::endl;
        }
        if (data) stbi_image_free(data);
        return TextureHandle{};
    }

    const size_t bytes = static_cast<size_t>(w) * h * 4;
    GpuImage image;
    std::string err;
    // 手动加载默认按 UI 纹理处理：最近邻、clamp、无 mipmap
    if (!create2DTexture(static_cast<uint32_t>(w), static_cast<uint32_t>(h), data, bytes,
                         false, &image, &err)) {
        std::cerr << "[VkTextureMgr] 创建纹理失败 (" << name << "): " << err << std::endl;
        stbi_image_free(data);
        return TextureHandle{};
    }
    stbi_image_free(data);

    VkSampler sampler = getOrCreateSampler(VK_FILTER_NEAREST, VK_FILTER_NEAREST,
                                           VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                           VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                           VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                           false, 1.0f);
    if (RuntimeConfig::get().verboseTextureLoading) {
        std::cout << "[VkTextureMgr] 2D纹理加载: " << name << " (" << fullPath << ")" << std::endl;
    }
    return register2DTexture(name, static_cast<uint32_t>(w), static_cast<uint32_t>(h),
                             isSRGB, std::move(image), sampler);
}

TextureHandle VkTextureMgr::getTexture2D(const std::string& name) const {
    auto it = m_nameToHandle.find(name);
    if (it != m_nameToHandle.end()) return it->second;
    return TextureHandle{};
}

TextureHandle VkTextureMgr::registerTexture2DFromRGBA(const std::string& name, uint32_t width,
                                                      uint32_t height, const void* rgbaPixels,
                                                      bool isSRGB) {
    auto existing = m_nameToHandle.find(name);
    if (existing != m_nameToHandle.end()) return existing->second;
    if (!m_initialized || !rgbaPixels || width == 0 || height == 0) return TextureHandle{};

    const size_t bytes = static_cast<size_t>(width) * height * 4;
    GpuImage image;
    std::string err;
    if (!create2DTexture(width, height, rgbaPixels, bytes, false, &image, &err)) {
        std::cerr << "[VkTextureMgr] 注册 RGBA 纹理失败 (" << name << "): " << err << std::endl;
        return TextureHandle{};
    }
    // 与 GL 方块等距图标一致：MIN 线性、MAG 最近邻、clamp_to_edge、无 mipmap
    VkSampler sampler = getOrCreateSampler(VK_FILTER_NEAREST, VK_FILTER_LINEAR,
                                           VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                           VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                           VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                           false, 1.0f);
    if (sampler == VK_NULL_HANDLE) return TextureHandle{};
    return register2DTexture(name, width, height, isSRGB, std::move(image), sampler);
}

bool VkTextureMgr::getTexture2DInfo(TextureHandle handle, Texture2DInfo* out) const {
    if (!out || !handle.valid()) return false;
    auto it = m_textures2D.find(handle.id);
    if (it == m_textures2D.end()) return false;
    const Texture2DEntry& e = *it->second;
    out->view = e.image.view();
    out->sampler = e.sampler;
    out->width = e.width;
    out->height = e.height;
    out->isSRGB = e.isSRGB;
    return true;
}

int VkTextureMgr::getTextureLayerIndex(const std::string& name) const {
    auto it = m_layerIndex.find(name);
    return (it != m_layerIndex.end()) ? it->second : -1;
}

void VkTextureMgr::loadItemIcons() {
    const bool debug = RuntimeConfig::get().debugMode;
    size_t loaded = 0;
    ItemRegistry::instance().forEachMutable([&](ItemDefinition& def) {
        if ((!debug || def.loadInDebug) && !def.iconPath.empty()) {
            const TextureHandle h = loadTexture2DManual(def.iconName, def.iconPath, false);
            if (h.valid()) {
                def.iconTexture = h;
                ++loaded;
            }
        }
    });
    ItemRegistry::instance().setLoadedIconCount(loaded);
    std::cout << "[VkTextureMgr] loaded " << loaded << " item icon textures ("
              << (debug ? "debug" : "full") << " mode)" << std::endl;
}

VkImageView VkTextureMgr::getCubeView(const std::string& name) const {
    auto it = m_cubes.find(name);
    return (it != m_cubes.end()) ? it->second->cubeView : VK_NULL_HANDLE;
}

VkSampler VkTextureMgr::getCubeSampler(const std::string& name) const {
    auto it = m_cubes.find(name);
    return (it != m_cubes.end()) ? it->second->sampler : VK_NULL_HANDLE;
}

bool VkTextureMgr::parseAndLoad(std::string* err) {
    const std::string configPath = "assets/textures/textures_config.json";
    std::ifstream configFile(configPath);
    if (!configFile.is_open()) {
        setError(err, "无法打开纹理配置: " + configPath);
        return false;
    }
    std::stringstream ss;
    ss << configFile.rdbuf();
    configFile.close();

    Json::Reader reader;
    Json::Value config;
    if (!reader.parse(ss.str(), config)) {
        setError(err, "纹理配置 JSON 解析失败: " + reader.getFormatedErrorMessages());
        return false;
    }

    std::vector<Tex2DCfg> blockConfigs;
    std::vector<Tex2DCfg> uiConfigs;
    std::vector<CubeCfg> cubeConfigs;

    if (config.isMember("2d_textures") && config["2d_textures"].isArray()) {
        const Json::Value& arr = config["2d_textures"];
        for (Json::Value::ArrayIndex i = 0; i < arr.size(); ++i) {
            const Json::Value& item = arr[i];
            Tex2DCfg c;
            c.name = item.get("name", "").asString();
            c.path = item.get("path", "").asString();
            if (c.name.empty() || c.path.empty()) continue;
            c.category = item.isMember("category") ? item["category"].asString() : "block";
            c.isSRGB = item.isMember("is_srgb") ? item["is_srgb"].asBool() : false;
            c.index = item.isMember("index") ? item["index"].asInt() : -1;

            const std::string wrapS = item.isMember("wrap_s") ? item["wrap_s"].asString() : "repeat";
            const std::string wrapT = item.isMember("wrap_t") ? item["wrap_t"].asString() : "repeat";
            const std::string minFilter = item.isMember("min_filter") ? item["min_filter"].asString() : "";
            const std::string magFilter = item.isMember("mag_filter") ? item["mag_filter"].asString() : "";
            c.wrapS = parseWrap(wrapS);
            c.wrapT = parseWrap(wrapT);
            if (c.category == "ui") {
                c.minFilter = FilterMode::Nearest;
                c.magFilter = FilterMode::Nearest;
            } else {
                c.minFilter = parseFilter(minFilter, FilterMode::NearestMipmapNearest);
                c.magFilter = parseFilter(magFilter, FilterMode::Nearest);
            }
            if (c.category == "block") blockConfigs.push_back(c);
            else uiConfigs.push_back(c);
        }
    }

    if (config.isMember("cube_textures") && config["cube_textures"].isArray()) {
        const Json::Value& arr = config["cube_textures"];
        for (Json::Value::ArrayIndex i = 0; i < arr.size(); ++i) {
            const Json::Value& item = arr[i];
            CubeCfg c;
            c.name = item.get("name", "").asString();
            if (item.isMember("faces") && item["faces"].isArray()) {
                const Json::Value& faces = item["faces"];
                for (Json::Value::ArrayIndex j = 0; j < faces.size(); ++j) {
                    c.faces.push_back(faces[j].asString());
                }
            }
            if (c.name.empty() || c.faces.size() != 6) continue;
            c.wrapS = parseWrap(item.isMember("wrap_s") ? item["wrap_s"].asString() : "clamp_to_edge");
            c.wrapT = parseWrap(item.isMember("wrap_t") ? item["wrap_t"].asString() : "clamp_to_edge");
            c.wrapR = parseWrap(item.isMember("wrap_r") ? item["wrap_r"].asString() : "clamp_to_edge");
            c.minFilter = parseFilter(item.isMember("min_filter") ? item["min_filter"].asString() : "linear",
                                      FilterMode::Linear);
            c.magFilter = parseFilter(item.isMember("mag_filter") ? item["mag_filter"].asString() : "linear",
                                      FilterMode::Linear);
            cubeConfigs.push_back(c);
        }
    }

    // ---- UI 2D 纹理 ----
    for (const Tex2DCfg& c : uiConfigs) {
        const std::string fullPath = resolveTexturePath(c.path);
        int w = 0, h = 0, ch = 0;
        unsigned char* data = stbi_load(fullPath.c_str(), &w, &h, &ch, 4);
        if (!data || w <= 0 || h <= 0) {
            if (RuntimeConfig::get().verboseTextureLoading) {
                std::cerr << "[VkTextureMgr] UI 纹理加载失败: " << fullPath << std::endl;
            }
            if (data) stbi_image_free(data);
            continue;
        }
        const size_t bytes = static_cast<size_t>(w) * h * 4;
        GpuImage image;
        std::string imgErr;
        if (!create2DTexture(static_cast<uint32_t>(w), static_cast<uint32_t>(h), data, bytes,
                             false, &image, &imgErr)) {
            std::cerr << "[VkTextureMgr] 创建 UI 纹理失败 (" << c.name << "): " << imgErr << std::endl;
            stbi_image_free(data);
            continue;
        }
        stbi_image_free(data);
        // UI 纹理：最近邻、无 mipmap
        VkSampler sampler = getOrCreateSampler(VK_FILTER_NEAREST, VK_FILTER_NEAREST,
                                               VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                               toVkAddressMode(c.wrapS),
                                               toVkAddressMode(c.wrapT),
                                               false, 1.0f);
        register2DTexture(c.name, static_cast<uint32_t>(w), static_cast<uint32_t>(h),
                          c.isSRGB, std::move(image), sampler);
    }

    // ---- 方块纹理数组（逐层上传 + mip 链 + 各向异性）----
    if (!blockConfigs.empty()) {
        const int layerCount = static_cast<int>(blockConfigs.size());
        int texW = 0, texH = 0;
        {
            const std::string firstPath = resolveTexturePath(blockConfigs[0].path);
            unsigned char* firstData = stbi_load(firstPath.c_str(), &texW, &texH, nullptr, 4);
            if (firstData) stbi_image_free(firstData);
        }
        if (texW <= 0 || texH <= 0) {
            std::cerr << "[VkTextureMgr] 首个方块纹理加载失败，跳过方块纹理数组" << std::endl;
        } else {
            // 层索引分配：优先配置的 index，冲突/缺省时自动找空闲
            std::vector<int> assigned(layerCount, -1);
            std::vector<bool> used(layerCount, false);
            for (int i = 0; i < layerCount; ++i) {
                const int idx = blockConfigs[i].index;
                if (idx >= 0 && idx < layerCount && !used[idx]) {
                    assigned[i] = idx;
                    used[idx] = true;
                }
            }
            int nextFree = 0;
            for (int i = 0; i < layerCount; ++i) {
                if (assigned[i] == -1) {
                    while (nextFree < layerCount && used[nextFree]) ++nextFree;
                    if (nextFree >= layerCount) break;
                    assigned[i] = nextFree;
                    used[nextFree] = true;
                }
            }

            const uint32_t mipLevels = computeMipLevels(static_cast<uint32_t>(texW),
                                                        static_cast<uint32_t>(texH));
            GpuImage arrayImage;
            std::string imgErr;
            const VkExtent2D extent{ static_cast<uint32_t>(texW), static_cast<uint32_t>(texH) };
            if (!arrayImage.create(VK_FORMAT_R8G8B8A8_UNORM, extent,
                                   VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                       VK_IMAGE_USAGE_SAMPLED_BIT,
                                   VK_IMAGE_ASPECT_COLOR_BIT, mipLevels,
                                   static_cast<uint32_t>(layerCount), 0,
                                   VK_IMAGE_LAYOUT_UNDEFINED, true, &imgErr)) {
                setError(err, "创建方块纹理数组失败: " + imgErr);
                return false;
            }
            setObjectName(device(), VK_OBJECT_TYPE_IMAGE, (uint64_t)arrayImage.image(),
                          "BlockTextureArray");

            const size_t pixelsBytes = static_cast<size_t>(texW) * texH * 4;
            std::vector<unsigned char> zeroPixels(pixelsBytes, 0);

            for (int i = 0; i < layerCount; ++i) {
                const Tex2DCfg& c = blockConfigs[i];
                const int layer = assigned[i];
                if (layer < 0) continue;

                const std::string fullPath = resolveTexturePath(c.path);
                int w = 0, h = 0, ch = 0;
                unsigned char* data = stbi_load(fullPath.c_str(), &w, &h, &ch, 4);
                const bool okSize = data && w == texW && h == texH;
                if (!okSize) {
                    if (RuntimeConfig::get().verboseTextureLoading) {
                        std::cerr << "[VkTextureMgr] 方块纹理加载失败/尺寸不符: " << fullPath
                                  << std::endl;
                    }
                    if (data) stbi_image_free(data);
                    data = nullptr;
                }

                // 保证每个层子资源都被初始化过（失败的层写入全 0），避免布局跟踪不一致
                const void* src = data ? static_cast<const void*>(data)
                                       : static_cast<const void*>(zeroPixels.data());
                if (!m_uploadManager.uploadImage(arrayImage.image(),
                                                 VkExtent3D{ extent.width, extent.height, 1 },
                                                 VK_IMAGE_ASPECT_COLOR_BIT, src, pixelsBytes,
                                                 0, static_cast<uint32_t>(layer),
                                                 VK_IMAGE_LAYOUT_UNDEFINED,
                                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                 &imgErr)) {
                    if (data) stbi_image_free(data);
                    setError(err, "上传方块纹理层失败: " + imgErr);
                    return false;
                }

                if (data) {
                    // 同时创建同名独立 2D 纹理（与 GL TextureMgr 行为一致，供按名取用）
                    const bool needsMips = filterUsesMips(c.minFilter);
                    GpuImage tex2D;
                    if (create2DTexture(static_cast<uint32_t>(w), static_cast<uint32_t>(h),
                                        data, pixelsBytes, needsMips, &tex2D, &imgErr)) {
                        VkSampler sampler = getOrCreateSampler(
                            toVkMagFilter(c.magFilter), toVkMinFilter(c.minFilter),
                            toVkMipmapMode(c.minFilter),
                            toVkAddressMode(c.wrapS), toVkAddressMode(c.wrapT),
                            false, 1.0f);
                        register2DTexture(c.name, static_cast<uint32_t>(w),
                                          static_cast<uint32_t>(h), c.isSRGB,
                                          std::move(tex2D), sampler);
                    }
                    m_layerIndex[c.name] = layer;
                    if (RuntimeConfig::get().verboseTextureLoading) {
                        std::cout << "[VkTextureMgr] 方块纹理: " << c.name << " layer=" << layer
                                  << std::endl;
                    }
                    stbi_image_free(data);
                }
            }

            // 生成 mip 链：mip0 当前在 TRANSFER_DST_OPTIMAL；逐级 blit 后统一转 SHADER_READ_ONLY
            if (!m_uploadManager.immediateSubmit([&](VkCommandBuffer cmd) {
                cmdImageBarrier(cmd, arrayImage.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                VK_ACCESS_2_TRANSFER_READ_BIT,
                                0, 1, 0, static_cast<uint32_t>(layerCount));
                uint32_t srcW = static_cast<uint32_t>(texW);
                uint32_t srcH = static_cast<uint32_t>(texH);
                for (uint32_t lvl = 1; lvl < mipLevels; ++lvl) {
                    const uint32_t dstW = std::max(1u, srcW >> 1);
                    const uint32_t dstH = std::max(1u, srcH >> 1);
                    cmdImageBarrier(cmd, arrayImage.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                                    VK_IMAGE_LAYOUT_UNDEFINED,
                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                                    VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                    VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                    lvl, 1, 0, static_cast<uint32_t>(layerCount));
                    VkImageBlit blit{};
                    blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, lvl - 1, 0,
                                            static_cast<uint32_t>(layerCount) };
                    blit.srcOffsets[0] = { 0, 0, 0 };
                    blit.srcOffsets[1] = { (int32_t)srcW, (int32_t)srcH, 1 };
                    blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, lvl, 0,
                                            static_cast<uint32_t>(layerCount) };
                    blit.dstOffsets[0] = { 0, 0, 0 };
                    blit.dstOffsets[1] = { (int32_t)dstW, (int32_t)dstH, 1 };
                    vkCmdBlitImage(cmd, arrayImage.image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   arrayImage.image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   1, &blit, VK_FILTER_LINEAR);
                    cmdImageBarrier(cmd, arrayImage.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                    VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                    VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                    VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                    VK_ACCESS_2_TRANSFER_READ_BIT,
                                    lvl, 1, 0, static_cast<uint32_t>(layerCount));
                    srcW = dstW;
                    srcH = dstH;
                }
                cmdImageBarrier(cmd, arrayImage.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                VK_ACCESS_2_TRANSFER_READ_BIT,
                                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                VK_ACCESS_2_SHADER_READ_BIT,
                                0, mipLevels, 0, static_cast<uint32_t>(layerCount));
            }, &imgErr)) {
                setError(err, "生成方块纹理数组 mipmap 失败: " + imgErr);
                return false;
            }

            const float hwMaxAniso = std::max(1.0f, maxSupportedAnisotropy());
            const float cfgAniso = RuntimeConfig::get().anisotropy;
            const float aniso = (cfgAniso > 0.0f) ? std::min(cfgAniso, hwMaxAniso) : hwMaxAniso;
            VkSampler arraySampler = getOrCreateSampler(
                VK_FILTER_NEAREST, VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_LINEAR,
                VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_REPEAT,
                aniso > 1.0f, aniso);

            // 所有权移交到成员（持久资源，跨 World 会话共享）
            m_blockArrayImage = std::move(arrayImage);
            m_blockArray.image = m_blockArrayImage.image();
            m_blockArray.view = m_blockArrayImage.view();
            m_blockArray.sampler = arraySampler;
            m_blockArray.width = static_cast<uint32_t>(texW);
            m_blockArray.height = static_cast<uint32_t>(texH);
            m_blockArray.mipLevels = mipLevels;
            m_blockArray.layerCount = static_cast<uint32_t>(layerCount);
        }
    }

    // ---- Cube 纹理 ----
    for (const CubeCfg& c : cubeConfigs) {
        int w = 0, h = 0;
        std::vector<std::vector<unsigned char>> facePixels(6);
        bool ok = true;
        for (int f = 0; f < 6; ++f) {
            const std::string fullPath = resolveTexturePath(c.faces[f]);
            int fw = 0, fh = 0, fch = 0;
            unsigned char* data = stbi_load(fullPath.c_str(), &fw, &fh, &fch, 4);
            if (!data || fw <= 0 || fh <= 0) {
                if (data) stbi_image_free(data);
                ok = false;
                break;
            }
            if (f == 0) {
                w = fw;
                h = fh;
            } else if (fw != w || fh != h) {
                stbi_image_free(data);
                ok = false;
                break;
            }
            facePixels[f].assign(data, data + static_cast<size_t>(fw) * fh * 4);
            stbi_image_free(data);
        }
        if (!ok) {
            std::cerr << "[VkTextureMgr] 立方体贴图加载失败: " << c.name << std::endl;
            continue;
        }

        GpuImage cubeImage;
        std::string imgErr;
        if (!cubeImage.create(VK_FORMAT_R8G8B8A8_UNORM,
                              VkExtent2D{ static_cast<uint32_t>(w), static_cast<uint32_t>(h) },
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                              VK_IMAGE_ASPECT_COLOR_BIT, 1, 6, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
                              VK_IMAGE_LAYOUT_UNDEFINED, false, &imgErr)) {
            std::cerr << "[VkTextureMgr] 创建立方体贴图失败 (" << c.name << "): " << imgErr
                      << std::endl;
            continue;
        }
        VkImageView cubeView = cubeImage.createView(VK_IMAGE_VIEW_TYPE_CUBE,
                                                    VK_IMAGE_ASPECT_COLOR_BIT,
                                                    0, 1, 0, 6, &imgErr);
        if (cubeView == VK_NULL_HANDLE) {
            std::cerr << "[VkTextureMgr] 创建立方体视图失败 (" << c.name << "): " << imgErr
                      << std::endl;
            continue;
        }
        bool uploadOk = true;
        for (int f = 0; f < 6; ++f) {
            if (!m_uploadManager.uploadImage(cubeImage.image(),
                                             VkExtent3D{ static_cast<uint32_t>(w),
                                                         static_cast<uint32_t>(h), 1 },
                                             VK_IMAGE_ASPECT_COLOR_BIT, facePixels[f].data(),
                                             facePixels[f].size(), 0, static_cast<uint32_t>(f),
                                             VK_IMAGE_LAYOUT_UNDEFINED,
                                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                             &imgErr)) {
                std::cerr << "[VkTextureMgr] 上传立方体面失败 (" << c.name << "): " << imgErr
                          << std::endl;
                uploadOk = false;
                break;
            }
        }
        if (!uploadOk) {
            if (cubeView != VK_NULL_HANDLE) vkDestroyImageView(device(), cubeView, nullptr);
            continue;
        }
        VkSampler sampler = getOrCreateSampler(toVkMagFilter(c.magFilter),
                                               toVkMinFilter(c.minFilter),
                                               VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                               toVkAddressMode(c.wrapS),
                                               toVkAddressMode(c.wrapT),
                                               false, 1.0f);
        auto entry = std::make_unique<CubeEntry>();
        entry->image = std::move(cubeImage);
        entry->cubeView = cubeView;
        entry->sampler = sampler;
        entry->width = static_cast<uint32_t>(w);
        entry->height = static_cast<uint32_t>(h);
        entry->name = c.name;
        m_cubes[c.name] = std::move(entry);
    }

    if (RuntimeConfig::get().verboseTextureLoading) {
        std::cout << "[VkTextureMgr] parseConfig 完成: 2D=" << m_textures2D.size()
                  << " Cube=" << m_cubes.size()
                  << " BlockLayers=" << m_blockArray.layerCount << std::endl;
    }
    return true;
}

} // namespace render::vk
