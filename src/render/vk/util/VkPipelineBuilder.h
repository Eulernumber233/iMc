#pragma once
#include <volk.h>
#include "../VkShader.h"
#include <cstdint>
#include <string>
#include <vector>

// 基于 SPIRV-Reflect 反射结果的管线构建辅助：
//   - 从一组 ShaderModule 自动生成 VkDescriptorSetLayout（按 set/binding 合并）
//   - 自动合并 push constant 范围并创建 VkPipelineLayout
//   - 封装 dynamic rendering 图形管线与 compute 管线创建
namespace render::vk {

// 由反射生成 set 布局。shaders 中所有 shader 的 descriptor binding 会被合并；
// 若某 (set,binding) 在两个 shader 中类型不一致则报错。
// 输出 setLayouts 下标即 set 编号（缺失的 set 会创建空布局以保持连续）。
bool buildReflectedSetLayouts(VkDevice device, const std::vector<const ShaderModule*>& shaders,
                              std::vector<VkDescriptorSetLayout>* outLayouts,
                              std::string* err = nullptr);

// 由反射生成 push constant 范围并创建 VkPipelineLayout。
// 同一 (offset,size) 的 block 跨阶段合并 stageFlags；重叠但不同的范围会报错。
bool buildPipelineLayout(VkDevice device, const std::vector<VkDescriptorSetLayout>& setLayouts,
                         const std::vector<const ShaderModule*>& shaders,
                         VkPipelineLayout* outLayout, std::string* err = nullptr);

// 便捷组合：同时生成 set 布局与管线布局。
struct ReflectedLayout {
    std::vector<VkDescriptorSetLayout> setLayouts;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;

    void destroy(VkDevice device);
};

bool buildReflectedLayout(VkDevice device, const std::vector<const ShaderModule*>& shaders,
                          ReflectedLayout* out, std::string* err = nullptr);

// ---------------------------------------------------------------------------
// 图形管线描述（默认为 dynamic rendering 无渲染通道）
// ---------------------------------------------------------------------------
struct GraphicsPipelineDesc {
    VkPipelineLayout layout = VK_NULL_HANDLE;
    std::vector<const ShaderModule*> shaders;

    // dynamic rendering 附件格式
    std::vector<VkFormat> colorFormats;
    VkFormat depthFormat = VK_FORMAT_UNDEFINED;

    // 顶点输入（默认空 = 无顶点缓冲，如全屏三角形）
    std::vector<VkVertexInputBindingDescription> vertexBindings;
    std::vector<VkVertexInputAttributeDescription> vertexAttributes;

    VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkCullModeFlags cullMode = VK_CULL_MODE_NONE;
    VkFrontFace frontFace = VK_FRONT_FACE_CLOCKWISE;
    VkPolygonMode polygonMode = VK_POLYGON_MODE_FILL;

    bool depthTestEnable = true;
    bool depthWriteEnable = true;
    VkCompareOp depthCompareOp = VK_COMPARE_OP_LESS;
    bool depthBiasEnable = false;
    float depthBiasConstantFactor = 0.0f;
    float depthBiasSlopeFactor = 0.0f;

    // 若 colorBlendAttachments 为空，则按 colorFormats 数量生成默认附件状态
    // （blendEnable 时采用标准 alpha 混合）。
    bool blendEnable = false;
    VkBlendFactor srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    VkBlendFactor dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    VkBlendOp colorBlendOp = VK_BLEND_OP_ADD;
    VkBlendFactor srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    VkBlendFactor dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    VkBlendOp alphaBlendOp = VK_BLEND_OP_ADD;
    std::vector<VkPipelineColorBlendAttachmentState> colorBlendAttachments;

    VkSampleCountFlagBits rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    std::vector<VkDynamicState> dynamicStates = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR
    };
};

VkPipeline createGraphicsPipeline(VkDevice device, const GraphicsPipelineDesc& desc,
                                  VkPipelineCache pipelineCache = VK_NULL_HANDLE,
                                  std::string* err = nullptr);

VkPipeline createComputePipeline(VkDevice device, VkPipelineLayout layout,
                                 const ShaderModule& shader,
                                 VkPipelineCache pipelineCache = VK_NULL_HANDLE,
                                 std::string* err = nullptr);

} // namespace render::vk
