#include "VkShader.h"
#include <spirv_reflect.h>
#include <cstring>
#include <fstream>
#include <iostream>

namespace render::vk {
namespace {

void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

const char* stageName(VkShaderStageFlagBits stage) {
    switch (stage) {
    case VK_SHADER_STAGE_VERTEX_BIT: return "vert";
    case VK_SHADER_STAGE_FRAGMENT_BIT: return "frag";
    case VK_SHADER_STAGE_COMPUTE_BIT: return "comp";
    case VK_SHADER_STAGE_GEOMETRY_BIT: return "geom";
    default: return "other";
    }
}

} // namespace

ShaderModule::~ShaderModule() {
    destroy();
}

void ShaderModule::destroy() {
    if (m_module != VK_NULL_HANDLE && m_device != VK_NULL_HANDLE) {
        vkDestroyShaderModule(m_device, m_module, nullptr);
    }
    m_module = VK_NULL_HANDLE;
    m_device = VK_NULL_HANDLE;
    m_path.clear();
    m_entryPoint = "main";
    m_bindings.clear();
    m_pushConstants.clear();
}

bool ShaderModule::init(VkDevice device, const std::string& spvPath,
                          VkShaderStageFlagBits stage, std::string* err) {
    destroy();

    std::ifstream file(spvPath, std::ios::binary | std::ios::ate);
    if (!file) {
        setError(err, "无法打开 SPIR-V 文件: " + spvPath);
        return false;
    }
    const std::streamsize size = file.tellg();
    if (size <= 0 || (size % 4) != 0) {
        setError(err, "SPIR-V 文件大小非法: " + spvPath);
        return false;
    }
    file.seekg(0, std::ios::beg);
    std::vector<uint32_t> code(static_cast<size_t>(size) / 4);
    if (!file.read(reinterpret_cast<char*>(code.data()), size)) {
        setError(err, "读取 SPIR-V 文件失败: " + spvPath);
        return false;
    }
    // SPIR-V 魔数（小端 0x07230203）
    if (code.empty() || code[0] != 0x07230203u) {
        setError(err, "不是合法的 SPIR-V 文件: " + spvPath);
        return false;
    }

    // ---- SPIRV-Reflect 反射 ----
    SpvReflectShaderModule reflect{};
    SpvReflectResult rr = spvReflectCreateShaderModule(static_cast<size_t>(size), code.data(), &reflect);
    if (rr != SPV_REFLECT_RESULT_SUCCESS) {
        setError(err, "SPIRV-Reflect 解析失败: " + spvPath +
                          " (code=" + std::to_string(static_cast<int>(rr)) + ")");
        return false;
    }

    std::string entryPoint = "main";

    // entry point：优先 main，否则取第一个（entry_points 直接暴露在反射模块结构里）
    if (reflect.entry_point_count > 0) {
        const SpvReflectEntryPoint* chosen = &reflect.entry_points[0];
        for (uint32_t i = 0; i < reflect.entry_point_count; ++i) {
            if (reflect.entry_points[i].name && std::strcmp(reflect.entry_points[i].name, "main") == 0) {
                chosen = &reflect.entry_points[i];
                break;
            }
        }
        if (chosen && chosen->name) entryPoint = chosen->name;
    }

    std::vector<DescriptorBinding> bindings;
    uint32_t bindingCount = 0;
    spvReflectEnumerateDescriptorBindings(&reflect, &bindingCount, nullptr);
    if (bindingCount > 0) {
        std::vector<SpvReflectDescriptorBinding*> raw(bindingCount);
        spvReflectEnumerateDescriptorBindings(&reflect, &bindingCount, raw.data());
        bindings.reserve(bindingCount);
        for (auto* b : raw) {
            DescriptorBinding info;
            info.set = b->set;
            info.binding = b->binding;
            info.type = static_cast<VkDescriptorType>(b->descriptor_type);
            info.count = b->count;
            info.name = b->name ? b->name : "";
            bindings.push_back(std::move(info));
        }
    }

    std::vector<VkPushConstantRange> pushConstants;
    uint32_t pcCount = 0;
    spvReflectEnumeratePushConstantBlocks(&reflect, &pcCount, nullptr);
    if (pcCount > 0) {
        std::vector<SpvReflectBlockVariable*> blocks(pcCount);
        spvReflectEnumeratePushConstantBlocks(&reflect, &pcCount, blocks.data());
        pushConstants.reserve(pcCount);
        for (auto* blk : blocks) {
            VkPushConstantRange range{};
            range.stageFlags = stage;
            range.offset = blk->offset;
            range.size = blk->size;
            pushConstants.push_back(range);
        }
    }

    spvReflectDestroyShaderModule(&reflect);

    // ---- 创建 VkShaderModule ----
    VkShaderModuleCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = static_cast<size_t>(size);
    ci.pCode = code.data();
    VkShaderModule module = VK_NULL_HANDLE;
    VkResult res = vkCreateShaderModule(device, &ci, nullptr, &module);
    if (res != VK_SUCCESS) {
        setError(err, "vkCreateShaderModule 失败: " + spvPath +
                          " (VkResult=" + std::to_string(static_cast<int>(res)) + ")");
        return false;
    }

    m_device = device;
    m_module = module;
    m_stage = stage;
    m_path = spvPath;
    m_entryPoint = std::move(entryPoint);
    m_bindings = std::move(bindings);
    m_pushConstants = std::move(pushConstants);
    return true;
}

void ShaderModule::printReflection() const {
    if (!valid()) return;
    std::cout << "[Vulkan] shader " << m_path
              << " | stage=" << stageName(m_stage)
              << " entry=" << m_entryPoint
              << " bindings=" << m_bindings.size()
              << " push_constants=" << m_pushConstants.size();
    for (const auto& b : m_bindings) {
        std::cout << " [set=" << b.set << " binding=" << b.binding
                  << " type=" << static_cast<int>(b.type) << " count=" << b.count
                  << " name=" << b.name << "]";
    }
    for (const auto& pc : m_pushConstants) {
        std::cout << " [pc stage=" << pc.stageFlags << " offset=" << pc.offset
                  << " size=" << pc.size << "]";
    }
    std::cout << std::endl;
}

} // namespace render::vk
