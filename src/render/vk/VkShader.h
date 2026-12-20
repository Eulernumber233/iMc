#pragma once
#include <volk.h>
#include <cstdint>
#include <string>
#include <vector>

// SPIR-V 着色器模块封装：加载离线编译的 .spv，创建 VkShaderModule，并用
// SPIRV-Reflect 在运行时反射 entry point / 描述符绑定 / push constant 范围，
// 供管线与 VkPipelineLayout 自动构建（后续 pass 可直接按反射结果生成布局）。
namespace render::vk {

class ShaderModule {
public:
    struct DescriptorBinding {
        uint32_t set = 0;
        uint32_t binding = 0;
        VkDescriptorType type = VK_DESCRIPTOR_TYPE_MAX_ENUM;
        uint32_t count = 0;
        std::string name;
    };

    ShaderModule() = default;
    ~ShaderModule();
    ShaderModule(const ShaderModule&) = delete;
    ShaderModule& operator=(const ShaderModule&) = delete;

    // 读取 spvPath 创建模块并完成 SPIRV-Reflect 反射。失败返回 false。
    bool init(VkDevice device, const std::string& spvPath,
              VkShaderStageFlagBits stage, std::string* err = nullptr);
    void destroy();

    bool valid() const { return m_module != VK_NULL_HANDLE; }
    VkShaderModule handle() const { return m_module; }
    VkShaderStageFlagBits stage() const { return m_stage; }
    const std::string& entryPoint() const { return m_entryPoint; }
    const std::string& path() const { return m_path; }
    const std::vector<DescriptorBinding>& descriptorBindings() const { return m_bindings; }
    const std::vector<VkPushConstantRange>& pushConstantRanges() const { return m_pushConstants; }

    // 打印反射摘要（调试日志）
    void printReflection() const;

private:
    VkDevice m_device = VK_NULL_HANDLE;
    VkShaderModule m_module = VK_NULL_HANDLE;
    VkShaderStageFlagBits m_stage = VK_SHADER_STAGE_VERTEX_BIT;
    std::string m_path;
    std::string m_entryPoint = "main";
    std::vector<DescriptorBinding> m_bindings;
    std::vector<VkPushConstantRange> m_pushConstants;
};

} // namespace render::vk
