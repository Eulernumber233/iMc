#include "VkPipelineBuilder.h"
#include "../VkContext.h"
#include <algorithm>
#include <map>
#include <utility>

namespace render::vk {
namespace {

void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

struct MergedBinding {
    uint32_t binding = 0;
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_MAX_ENUM;
    uint32_t count = 0;
    VkShaderStageFlags stageFlags = 0;
};

} // namespace

bool buildReflectedSetLayouts(VkDevice device, const std::vector<const ShaderModule*>& shaders,
                              std::vector<VkDescriptorSetLayout>* outLayouts,
                              std::string* err) {
    if (!outLayouts) return false;
    outLayouts->clear();

    // (set, binding) -> 合并后的绑定信息
    std::map<std::pair<uint32_t, uint32_t>, MergedBinding> merged;
    uint32_t maxSet = 0;
    bool hasAny = false;

    for (const ShaderModule* shader : shaders) {
        if (!shader || !shader->valid()) continue;
        for (const ShaderModule::DescriptorBinding& b : shader->descriptorBindings()) {
            const auto key = std::make_pair(b.set, b.binding);
            auto it = merged.find(key);
            if (it == merged.end()) {
                MergedBinding mb{};
                mb.binding = b.binding;
                mb.type = b.type;
                mb.count = b.count ? b.count : 1;
                mb.stageFlags = shader->stage();
                merged.emplace(key, mb);
            } else {
                if (it->second.type != b.type) {
                    setError(err, "着色器反射冲突: set=" + std::to_string(b.set) +
                                      " binding=" + std::to_string(b.binding) +
                                      " 描述符类型不一致");
                    return false;
                }
                if ((b.count ? b.count : 1) != it->second.count) {
                    setError(err, "着色器反射冲突: set=" + std::to_string(b.set) +
                                      " binding=" + std::to_string(b.binding) +
                                      " 数组长度不一致");
                    return false;
                }
                it->second.stageFlags |= shader->stage();
            }
            maxSet = std::max(maxSet, b.set);
            hasAny = true;
        }
    }

    const uint32_t setCount = hasAny ? (maxSet + 1) : 0;
    outLayouts->resize(setCount, VK_NULL_HANDLE);

    for (uint32_t set = 0; set < setCount; ++set) {
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        for (const auto& entry : merged) {
            if (entry.first.first != set) continue;
            VkDescriptorSetLayoutBinding lb{};
            lb.binding = entry.second.binding;
            lb.descriptorType = entry.second.type;
            lb.descriptorCount = entry.second.count;
            lb.stageFlags = entry.second.stageFlags;
            bindings.push_back(lb);
        }

        VkDescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        layoutInfo.bindingCount = static_cast<uint32_t>(bindings.size());
        layoutInfo.pBindings = bindings.empty() ? nullptr : bindings.data();
        VkResult res = vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr,
                                                   &(*outLayouts)[set]);
        if (res != VK_SUCCESS) {
            setError(err, "vkCreateDescriptorSetLayout 失败（set=" + std::to_string(set) + "）");
            for (VkDescriptorSetLayout& l : *outLayouts) {
                if (l != VK_NULL_HANDLE) {
                    vkDestroyDescriptorSetLayout(device, l, nullptr);
                    l = VK_NULL_HANDLE;
                }
            }
            outLayouts->clear();
            return false;
        }
    }
    return true;
}

bool buildPipelineLayout(VkDevice device, const std::vector<VkDescriptorSetLayout>& setLayouts,
                         const std::vector<const ShaderModule*>& shaders,
                         VkPipelineLayout* outLayout, std::string* err) {
    if (!outLayout) return false;
    *outLayout = VK_NULL_HANDLE;

    // 按 (offset,size) 合并 push constant；重叠但不同视为错误
    std::vector<VkPushConstantRange> ranges;
    for (const ShaderModule* shader : shaders) {
        if (!shader || !shader->valid()) continue;
        for (const VkPushConstantRange& r : shader->pushConstantRanges()) {
            bool merged = false;
            for (VkPushConstantRange& existing : ranges) {
                const bool sameRange = existing.offset == r.offset && existing.size == r.size;
                const bool disjoint = (existing.offset + existing.size <= r.offset) ||
                                      (r.offset + r.size <= existing.offset);
                if (sameRange) {
                    existing.stageFlags |= r.stageFlags;
                    merged = true;
                    break;
                }
                if (!disjoint) {
                    setError(err, "push constant 范围重叠但布局不一致");
                    return false;
                }
            }
            if (!merged) ranges.push_back(r);
        }
    }

    VkPipelineLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.setLayoutCount = static_cast<uint32_t>(setLayouts.size());
    layoutInfo.pSetLayouts = setLayouts.empty() ? nullptr : setLayouts.data();
    layoutInfo.pushConstantRangeCount = static_cast<uint32_t>(ranges.size());
    layoutInfo.pPushConstantRanges = ranges.empty() ? nullptr : ranges.data();

    VkResult res = vkCreatePipelineLayout(device, &layoutInfo, nullptr, outLayout);
    if (res != VK_SUCCESS) {
        setError(err, "vkCreatePipelineLayout 失败 (VkResult=" +
                          std::to_string(static_cast<int>(res)) + ")");
        *outLayout = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

void ReflectedLayout::destroy(VkDevice device) {
    if (device == VK_NULL_HANDLE) {
        setLayouts.clear();
        pipelineLayout = VK_NULL_HANDLE;
        return;
    }
    if (pipelineLayout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
        pipelineLayout = VK_NULL_HANDLE;
    }
    for (VkDescriptorSetLayout& l : setLayouts) {
        if (l != VK_NULL_HANDLE) {
            vkDestroyDescriptorSetLayout(device, l, nullptr);
            l = VK_NULL_HANDLE;
        }
    }
    setLayouts.clear();
}

bool buildReflectedLayout(VkDevice device, const std::vector<const ShaderModule*>& shaders,
                          ReflectedLayout* out, std::string* err) {
    if (!out) return false;
    out->destroy(device);
    if (!buildReflectedSetLayouts(device, shaders, &out->setLayouts, err)) {
        return false;
    }
    if (!buildPipelineLayout(device, out->setLayouts, shaders, &out->pipelineLayout, err)) {
        out->destroy(device);
        return false;
    }
    return true;
}

VkPipeline createGraphicsPipeline(VkDevice device, const GraphicsPipelineDesc& desc,
                                  VkPipelineCache pipelineCache, std::string* err) {
    if (pipelineCache == VK_NULL_HANDLE) pipelineCache = pipelineCacheHandle();
    if (desc.shaders.empty()) {
        setError(err, "createGraphicsPipeline: 没有 shader 阶段");
        return VK_NULL_HANDLE;
    }

    std::vector<VkPipelineShaderStageCreateInfo> stages;
    stages.reserve(desc.shaders.size());
    for (const ShaderModule* shader : desc.shaders) {
        if (!shader || !shader->valid()) {
            setError(err, "createGraphicsPipeline: shader 模块无效");
            return VK_NULL_HANDLE;
        }
        VkPipelineShaderStageCreateInfo stage{};
        stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stage.stage = shader->stage();
        stage.module = shader->handle();
        stage.pName = shader->entryPoint().c_str();
        stages.push_back(stage);
    }

    VkPipelineVertexInputStateCreateInfo vertexInput{};
    vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertexInput.vertexBindingDescriptionCount = static_cast<uint32_t>(desc.vertexBindings.size());
    vertexInput.pVertexBindingDescriptions =
        desc.vertexBindings.empty() ? nullptr : desc.vertexBindings.data();
    vertexInput.vertexAttributeDescriptionCount =
        static_cast<uint32_t>(desc.vertexAttributes.size());
    vertexInput.pVertexAttributeDescriptions =
        desc.vertexAttributes.empty() ? nullptr : desc.vertexAttributes.data();

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
    inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAssembly.topology = desc.topology;
    inputAssembly.primitiveRestartEnable = VK_FALSE;

    VkPipelineViewportStateCreateInfo viewportState{};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rasterizer{};
    rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterizer.depthClampEnable = VK_FALSE;
    rasterizer.rasterizerDiscardEnable = VK_FALSE;
    rasterizer.polygonMode = desc.polygonMode;
    rasterizer.cullMode = desc.cullMode;
    rasterizer.frontFace = desc.frontFace;
    rasterizer.depthBiasEnable = desc.depthBiasEnable ? VK_TRUE : VK_FALSE;
    rasterizer.depthBiasConstantFactor = desc.depthBiasConstantFactor;
    rasterizer.depthBiasSlopeFactor = desc.depthBiasSlopeFactor;
    rasterizer.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisampling{};
    multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisampling.rasterizationSamples = desc.rasterizationSamples;
    multisampling.sampleShadingEnable = VK_FALSE;

    std::vector<VkPipelineColorBlendAttachmentState> blendAttachments = desc.colorBlendAttachments;
    if (blendAttachments.empty()) {
        VkPipelineColorBlendAttachmentState defaultAttachment{};
        defaultAttachment.blendEnable = desc.blendEnable ? VK_TRUE : VK_FALSE;
        defaultAttachment.srcColorBlendFactor = desc.srcColorBlendFactor;
        defaultAttachment.dstColorBlendFactor = desc.dstColorBlendFactor;
        defaultAttachment.colorBlendOp = desc.colorBlendOp;
        defaultAttachment.srcAlphaBlendFactor = desc.srcAlphaBlendFactor;
        defaultAttachment.dstAlphaBlendFactor = desc.dstAlphaBlendFactor;
        defaultAttachment.alphaBlendOp = desc.alphaBlendOp;
        defaultAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT |
                                           VK_COLOR_COMPONENT_G_BIT |
                                           VK_COLOR_COMPONENT_B_BIT |
                                           VK_COLOR_COMPONENT_A_BIT;
        blendAttachments.assign(desc.colorFormats.size(), defaultAttachment);
    }

    VkPipelineColorBlendStateCreateInfo colorBlend{};
    colorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    colorBlend.logicOpEnable = VK_FALSE;
    colorBlend.attachmentCount = static_cast<uint32_t>(blendAttachments.size());
    colorBlend.pAttachments = blendAttachments.empty() ? nullptr : blendAttachments.data();

    VkPipelineDepthStencilStateCreateInfo depthStencil{};
    depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depthStencil.depthTestEnable = desc.depthTestEnable ? VK_TRUE : VK_FALSE;
    depthStencil.depthWriteEnable = desc.depthWriteEnable ? VK_TRUE : VK_FALSE;
    depthStencil.depthCompareOp = desc.depthCompareOp;
    depthStencil.depthBoundsTestEnable = VK_FALSE;
    depthStencil.stencilTestEnable = VK_FALSE;

    VkPipelineDynamicStateCreateInfo dynamicState{};
    dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamicState.dynamicStateCount = static_cast<uint32_t>(desc.dynamicStates.size());
    dynamicState.pDynamicStates = desc.dynamicStates.empty() ? nullptr : desc.dynamicStates.data();

    VkPipelineRenderingCreateInfo renderingInfo{};
    renderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    renderingInfo.colorAttachmentCount = static_cast<uint32_t>(desc.colorFormats.size());
    renderingInfo.pColorAttachmentFormats =
        desc.colorFormats.empty() ? nullptr : desc.colorFormats.data();
    renderingInfo.depthAttachmentFormat = desc.depthFormat;
    renderingInfo.stencilAttachmentFormat = VK_FORMAT_UNDEFINED;

    VkGraphicsPipelineCreateInfo pipelineInfo{};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipelineInfo.pNext = &renderingInfo;
    pipelineInfo.stageCount = static_cast<uint32_t>(stages.size());
    pipelineInfo.pStages = stages.data();
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterizer;
    pipelineInfo.pMultisampleState = &multisampling;
    pipelineInfo.pDepthStencilState = &depthStencil;
    pipelineInfo.pColorBlendState = &colorBlend;
    pipelineInfo.pDynamicState = &dynamicState;
    pipelineInfo.layout = desc.layout;
    pipelineInfo.renderPass = VK_NULL_HANDLE;
    pipelineInfo.subpass = 0;
    pipelineInfo.basePipelineHandle = VK_NULL_HANDLE;
    pipelineInfo.basePipelineIndex = -1;

    VkPipeline pipeline = VK_NULL_HANDLE;
    VkResult res = vkCreateGraphicsPipelines(device, pipelineCache, 1, &pipelineInfo,
                                             nullptr, &pipeline);
    if (res != VK_SUCCESS) {
        setError(err, "vkCreateGraphicsPipelines 失败 (VkResult=" +
                          std::to_string(static_cast<int>(res)) + ")");
        return VK_NULL_HANDLE;
    }
    return pipeline;
}

VkPipeline createComputePipeline(VkDevice device, VkPipelineLayout layout,
                                 const ShaderModule& shader, VkPipelineCache pipelineCache,
                                 std::string* err) {
    if (pipelineCache == VK_NULL_HANDLE) pipelineCache = pipelineCacheHandle();
    if (!shader.valid()) {
        setError(err, "createComputePipeline: shader 模块无效");
        return VK_NULL_HANDLE;
    }
    VkComputePipelineCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.module = shader.handle();
    info.stage.pName = shader.entryPoint().c_str();
    info.layout = layout;
    info.basePipelineHandle = VK_NULL_HANDLE;
    info.basePipelineIndex = -1;

    VkPipeline pipeline = VK_NULL_HANDLE;
    VkResult res = vkCreateComputePipelines(device, pipelineCache, 1, &info, nullptr, &pipeline);
    if (res != VK_SUCCESS) {
        setError(err, "vkCreateComputePipelines 失败 (VkResult=" +
                          std::to_string(static_cast<int>(res)) + ")");
        return VK_NULL_HANDLE;
    }
    return pipeline;
}

} // namespace render::vk
