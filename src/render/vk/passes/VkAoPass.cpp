#include "VkAoPass.h"
#include "../VkContext.h"
#include "../util/VkUtils.h"
#include "../util/VkDebugLabels.h"
#include "../util/VkMotionEnergy.h"
#include "../../../RuntimeConfig.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <random>
#include <vector>

namespace render::vk {
namespace {

void setError(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

} // namespace

VkAoPass::~VkAoPass() {
    shutdown();
}

// ============================================================================
// 初始化 / 销毁
// ============================================================================

bool VkAoPass::initialize(VkUploadManager* uploadManager, VkExtent2D extent, std::string* err) {
    if (m_initialized) return true;
    if (!isContextInitialized()) {
        setError(err, "VkAoPass::initialize: Vulkan 上下文未初始化");
        return false;
    }
    if (!uploadManager || !uploadManager->isInitialized()) {
        setError(err, "VkAoPass::initialize: 上传管理器未初始化");
        return false;
    }
    m_uploadManager = uploadManager;

    // 时域状态复位（与 GL 首帧语义一致）
    m_accumCurrIdx = 0;
    m_accumValid = false;
    m_temporal = !RuntimeConfig::get().disableTemporalEffects;
    m_temporalPrev = m_temporal;
    m_prevViewProj = glm::mat4(1.0f);
    m_motionEnergy = 0.0f;

    do {
        if (!createShadersAndLayouts(err)) break;
        if (!createSamplers(err)) break;
        if (!createBlueNoise(err)) break;

        m_allocator.init(device(), 32,
                         { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0.25f },
                           { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0.75f } });

        bool ok = true;
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            SlotData& s = m_slots[slot];
            if (!s.hbaoUbo.create(sizeof(HbaoUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, err,
                                  VMA_MEMORY_USAGE_AUTO,
                                  VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                      VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                  true) ||
                !s.accumUbo.create(sizeof(AoAccumUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                   err, VMA_MEMORY_USAGE_AUTO,
                                   VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                       VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                   true)) {
                setError(err, "VkAoPass: 创建 AO 参数 UBO 失败");
                ok = false;
                break;
            }
            s.hbaoSet0 = m_allocator.allocate(m_hbaoLayout.setLayouts[0]);
            s.hbaoSet1 = m_allocator.allocate(m_hbaoLayout.setLayouts[1]);
            s.accumSet0 = m_allocator.allocate(m_accumLayout.setLayouts[0]);
            s.accumSet1 = m_allocator.allocate(m_accumLayout.setLayouts[1]);
            s.blurSet1 = m_allocator.allocate(m_blurLayout.setLayouts[1]);
            if (s.hbaoSet0 == VK_NULL_HANDLE || s.hbaoSet1 == VK_NULL_HANDLE ||
                s.accumSet0 == VK_NULL_HANDLE || s.accumSet1 == VK_NULL_HANDLE ||
                s.blurSet1 == VK_NULL_HANDLE) {
                setError(err, "VkAoPass: 描述符 set 分配失败");
                ok = false;
                break;
            }

            // set 0 恒定指向本帧槽参数 UBO，写一次即可
            {
                VkDescriptorBufferInfo infos[2]{};
                infos[0].buffer = s.hbaoUbo.buffer();
                infos[0].offset = 0;
                infos[0].range = sizeof(HbaoUniforms);
                infos[1].buffer = s.accumUbo.buffer();
                infos[1].offset = 0;
                infos[1].range = sizeof(AoAccumUniforms);
                VkWriteDescriptorSet writes[2]{};
                writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[0].dstSet = s.hbaoSet0;
                writes[0].dstBinding = 0;
                writes[0].descriptorCount = 1;
                writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                writes[0].pBufferInfo = &infos[0];
                writes[1] = writes[0];
                writes[1].dstSet = s.accumSet0;
                writes[1].pBufferInfo = &infos[1];
                vkUpdateDescriptorSets(device(), 2, writes, 0, nullptr);
            }
        }
        if (!ok) break;

        if (!createTargets(extent, err)) break;
        if (!createPipelines(err)) break;

        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            setObjectName(device(), VK_OBJECT_TYPE_IMAGE,
                          (uint64_t)m_slots[slot].hbao.image(), "AO_Hbao");
            setObjectName(device(), VK_OBJECT_TYPE_IMAGE,
                          (uint64_t)m_slots[slot].blur.image(), "AO_Blur");
        }
        for (int i = 0; i < 2; ++i) {
            setObjectName(device(), VK_OBJECT_TYPE_IMAGE, (uint64_t)m_accum[i].image(),
                          "AO_AccumHistory");
        }
        setObjectName(device(), VK_OBJECT_TYPE_PIPELINE, (uint64_t)m_hbaoPipeline,
                      "Pipeline_HBAO");
        setObjectName(device(), VK_OBJECT_TYPE_PIPELINE, (uint64_t)m_accumPipeline,
                      "Pipeline_AoAccumulate");
        setObjectName(device(), VK_OBJECT_TYPE_PIPELINE, (uint64_t)m_blurPipeline,
                      "Pipeline_AoBlur");

        m_initialized = true;
        std::cout << "[Vulkan] VkAoPass 初始化完成（半分辨率 HBAO + 时域累积 + 模糊，"
                  << (extent.width / 2) << "x" << (extent.height / 2)
                  << " @ " << extent.width << "x" << extent.height << "）" << std::endl;
        return true;
    } while (false);

    shutdown();
    return false;
}

void VkAoPass::shutdown() {
    destroyPipelines();
    if (isContextInitialized()) {
        destroyTargets();
        m_blueNoise.destroy();
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            SlotData& s = m_slots[slot];
            s.hbao.destroy();
            s.blur.destroy();
            s.hbaoUbo.destroy();
            s.accumUbo.destroy();
        }
        m_allocator.destroy();
        if (m_nearestSampler != VK_NULL_HANDLE) {
            vkDestroySampler(device(), m_nearestSampler, nullptr);
        }
        if (m_linearSampler != VK_NULL_HANDLE) {
            vkDestroySampler(device(), m_linearSampler, nullptr);
        }
        if (m_blueNoiseSampler != VK_NULL_HANDLE) {
            vkDestroySampler(device(), m_blueNoiseSampler, nullptr);
        }
        m_hbaoLayout.destroy(device());
        m_accumLayout.destroy(device());
        m_blurLayout.destroy(device());
        m_hbaoVert.destroy();
        m_hbaoFrag.destroy();
        m_accumFrag.destroy();
        m_blurVert.destroy();
        m_blurFrag.destroy();
    } else {
        m_blueNoise = GpuImage{};
        for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
            SlotData& s = m_slots[slot];
            s.hbao = GpuImage{};
            s.blur = GpuImage{};
            s.hbaoUbo = GpuBuffer{};
            s.accumUbo = GpuBuffer{};
        }
    }
    m_nearestSampler = VK_NULL_HANDLE;
    m_linearSampler = VK_NULL_HANDLE;
    m_blueNoiseSampler = VK_NULL_HANDLE;
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        SlotData& s = m_slots[slot];
        s.hbaoSet0 = VK_NULL_HANDLE;
        s.hbaoSet1 = VK_NULL_HANDLE;
        s.accumSet0 = VK_NULL_HANDLE;
        s.accumSet1 = VK_NULL_HANDLE;
        s.blurSet1 = VK_NULL_HANDLE;
        s.depthView = VK_NULL_HANDLE;
        s.normalView = VK_NULL_HANDLE;
        s.currIdx = 0;
        s.temporal = true;
    }
    for (int i = 0; i < 2; ++i) m_accum[i] = GpuImage{};
    m_hbaoPipeline = VK_NULL_HANDLE;
    m_accumPipeline = VK_NULL_HANDLE;
    m_blurPipeline = VK_NULL_HANDLE;
    m_allocator = DescriptorAllocator{};
    m_uploadManager = nullptr;
    m_extent = { 0, 0 };
    m_accumCurrIdx = 0;
    m_accumValid = false;
    m_temporal = true;
    m_temporalPrev = true;
    m_prevViewProj = glm::mat4(1.0f);
    m_motionEnergy = 0.0f;
    m_initialized = false;
}

bool VkAoPass::resize(VkExtent2D extent, std::string* err) {
    if (!m_initialized) {
        setError(err, "VkAoPass::resize: 尚未初始化");
        return false;
    }
    destroyTargets();
    if (!createTargets(extent, err)) {
        return false;
    }
    // 尺寸变化后历史内容失效；下一帧 frameIndex=0 走纯当前帧路径
    m_accumValid = false;
    m_accumCurrIdx = 0;
    m_prevViewProj = glm::mat4(1.0f);
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        m_slots[slot].currIdx = 0;
    }
    return true;
}

bool VkAoPass::createShadersAndLayouts(std::string* err) {
    if (!m_hbaoVert.init(device(), "shader/spv/passes/hbao.vert.spv",
                         VK_SHADER_STAGE_VERTEX_BIT, err)) return false;
    if (!m_hbaoFrag.init(device(), "shader/spv/passes/hbao.frag.spv",
                         VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;
    if (!m_accumFrag.init(device(), "shader/spv/passes/ao_accumulate.frag.spv",
                          VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;
    if (!m_blurVert.init(device(), "shader/spv/passes/hbao_blur.vert.spv",
                         VK_SHADER_STAGE_VERTEX_BIT, err)) return false;
    if (!m_blurFrag.init(device(), "shader/spv/passes/hbao_blur.frag.spv",
                         VK_SHADER_STAGE_FRAGMENT_BIT, err)) return false;

    if (!buildReflectedLayout(device(), { &m_hbaoVert, &m_hbaoFrag }, &m_hbaoLayout, err))
        return false;
    if (!buildReflectedLayout(device(), { &m_hbaoVert, &m_accumFrag }, &m_accumLayout, err))
        return false;
    if (!buildReflectedLayout(device(), { &m_blurVert, &m_blurFrag }, &m_blurLayout, err))
        return false;

    if (m_hbaoLayout.setLayouts.size() < 2 || m_accumLayout.setLayouts.size() < 2 ||
        m_blurLayout.setLayouts.size() < 2) {
        setError(err, "VkAoPass: 着色器反射出的 set 数量不足（需要 set 0 与 set 1）");
        return false;
    }
    return true;
}

bool VkAoPass::createSamplers(std::string* err) {
    // 与 GL 纹理对象参数对齐：
    //   gDepth/gNormal/HBAO/非时域模糊输入：NEAREST + CLAMP_TO_EDGE
    //   累积历史/时域模糊输入：LINEAR + CLAMP_TO_EDGE
    //   蓝噪声：NEAREST + REPEAT
    SamplerDesc nearest;
    nearest.magFilter = VK_FILTER_NEAREST;
    nearest.minFilter = VK_FILTER_NEAREST;
    nearest.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    nearest.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    nearest.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    nearest.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    nearest.maxLod = 0.0f;
    m_nearestSampler = createSampler(nearest, err);
    if (m_nearestSampler == VK_NULL_HANDLE) return false;

    SamplerDesc linear = nearest;
    linear.magFilter = VK_FILTER_LINEAR;
    linear.minFilter = VK_FILTER_LINEAR;
    m_linearSampler = createSampler(linear, err);
    if (m_linearSampler == VK_NULL_HANDLE) return false;

    SamplerDesc noise = nearest;
    noise.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    noise.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    m_blueNoiseSampler = createSampler(noise, err);
    return m_blueNoiseSampler != VK_NULL_HANDLE;
}

// 程序生成 tileable 蓝噪声纹理（void-and-cluster 算法，Ulichney 1993）。
// 与 GL GlRenderSystem::createBlueNoiseTexture 完全一致（同种子同算法同尺寸）。
bool VkAoPass::createBlueNoise(std::string* err) {
    const int N = kBlueNoiseSize;       // 64
    const int total = N * N;
    const float sigma = 1.9f;
    const float twoSigma2 = 2.0f * sigma * sigma;

    // 预计算环形（toroidal）距离的高斯权重 LUT，半径取 ~3σ
    const int R = 6;
    std::vector<float> gauss((2 * R + 1) * (2 * R + 1));
    for (int dy = -R; dy <= R; ++dy) {
        for (int dx = -R; dx <= R; ++dx) {
            gauss[(dy + R) * (2 * R + 1) + (dx + R)] =
                std::exp(-float(dx * dx + dy * dy) / twoSigma2);
        }
    }

    std::vector<float> energy(total, 0.0f);
    std::vector<unsigned char> binary(total, 0);
    std::vector<int> rank(total, 0);

    auto idx = [N](int x, int y) {
        x = (x % N + N) % N;
        y = (y % N + N) % N;
        return y * N + x;
    };
    auto splat = [&](int px, int py, float sign) {
        for (int dy = -R; dy <= R; ++dy) {
            for (int dx = -R; dx <= R; ++dx) {
                energy[idx(px + dx, py + dy)] +=
                    sign * gauss[(dy + R) * (2 * R + 1) + (dx + R)];
            }
        }
    };

    std::default_random_engine rng(12345u);
    std::uniform_int_distribution<int> pick(0, total - 1);

    // 初始：随机撒约 1/10 的点
    const int initialPoints = total / 10;
    int placed = 0;
    while (placed < initialPoints) {
        int p = pick(rng);
        if (!binary[p]) {
            binary[p] = 1;
            splat(p % N, p / N, +1.0f);
            ++placed;
        }
    }

    // 阶段 1：反复把"最紧簇"的点移到"最大空洞"，直到稳定
    for (int iter = 0; iter < total * 4; ++iter) {
        int tight = -1;
        float emax = -1e30f;
        for (int i = 0; i < total; ++i) {
            if (binary[i] && energy[i] > emax) { emax = energy[i]; tight = i; }
        }
        binary[tight] = 0;
        splat(tight % N, tight / N, -1.0f);
        int vd = -1;
        float emin = 1e30f;
        for (int i = 0; i < total; ++i) {
            if (!binary[i] && energy[i] < emin) { emin = energy[i]; vd = i; }
        }
        binary[vd] = 1;
        splat(vd % N, vd / N, +1.0f);
        if (vd == tight) break;
    }

    // 阶段 2：给前 initialPoints 个点逆向赋 rank
    std::vector<unsigned char> initialBinary = binary;
    std::vector<float> energyCopy = energy;
    int rankCounter = initialPoints - 1;
    for (int k = 0; k < initialPoints; ++k) {
        int tight = -1;
        float emax = -1e30f;
        for (int i = 0; i < total; ++i) {
            if (binary[i] && energy[i] > emax) { emax = energy[i]; tight = i; }
        }
        rank[tight] = rankCounter--;
        binary[tight] = 0;
        splat(tight % N, tight / N, -1.0f);
    }

    // 阶段 3：从初始二值图开始，逐个填最大空洞，递增赋 rank
    binary = initialBinary;
    energy = energyCopy;
    for (int k = initialPoints; k < total; ++k) {
        int vd = -1;
        float emin = 1e30f;
        for (int i = 0; i < total; ++i) {
            if (!binary[i] && energy[i] < emin) { emin = energy[i]; vd = i; }
        }
        rank[vd] = k;
        binary[vd] = 1;
        splat(vd % N, vd / N, +1.0f);
    }

    // rank → [0,1] 单通道 8-bit
    std::vector<unsigned char> pixels(total);
    for (int i = 0; i < total; ++i) {
        pixels[i] = static_cast<unsigned char>((rank[i] * 255) / (total - 1));
    }

    if (!m_blueNoise.create(VK_FORMAT_R8_UNORM, VkExtent2D{ (uint32_t)N, (uint32_t)N },
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0,
                            VK_IMAGE_LAYOUT_UNDEFINED, true, err)) {
        return false;
    }
    if (!m_uploadManager->uploadImage(m_blueNoise.image(),
                                      VkExtent3D{ (uint32_t)N, (uint32_t)N, 1 },
                                      VK_IMAGE_ASPECT_COLOR_BIT, pixels.data(),
                                      pixels.size(), 0, 0,
                                      VK_IMAGE_LAYOUT_UNDEFINED,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, err)) {
        return false;
    }
    return true;
}

bool VkAoPass::createTargets(VkExtent2D extent, std::string* err) {
    m_fullExtent = extent;
    const VkExtent2D aoExtent{ (std::max)(1u, extent.width / 2u),
                               (std::max)(1u, extent.height / 2u) };
    m_extent = aoExtent;
    // HBAO / 累积目标 RG16F（R=AO，G=天空标志，避免累积阶段再做 9 次深度采样）；
    // 模糊输出 R16F（延迟光照只读 R 通道）。全部半分辨率。
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        SlotData& s = m_slots[slot];
        if (!s.hbao.create(VK_FORMAT_R16G16_SFLOAT, aoExtent,
                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT |
                               VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0,
                           VK_IMAGE_LAYOUT_UNDEFINED, true, err) ||
            !s.blur.create(VK_FORMAT_R16_SFLOAT, aoExtent,
                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT |
                               VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0,
                           VK_IMAGE_LAYOUT_UNDEFINED, true, err)) {
            destroyTargets();
            return false;
        }
    }
    for (int i = 0; i < 2; ++i) {
        if (!m_accum[i].create(VK_FORMAT_R16G16_SFLOAT, aoExtent,
                               VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                   VK_IMAGE_USAGE_SAMPLED_BIT,
                               VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0,
                               VK_IMAGE_LAYOUT_UNDEFINED, true, err)) {
            destroyTargets();
            return false;
        }
    }

    // 累积历史初始化为 SHADER_READ_ONLY：首帧历史无效时着色器不采样，
    // 但描述符声明的布局仍须与实际布局一致（Validation 要求）。
    if (!m_uploadManager->immediateSubmit([&](VkCommandBuffer cmd) {
            for (int i = 0; i < 2; ++i) {
                cmdImageBarrier(cmd, m_accum[i].image(), VK_IMAGE_ASPECT_COLOR_BIT,
                                VK_IMAGE_LAYOUT_UNDEFINED,
                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                VK_ACCESS_2_SHADER_READ_BIT);
            }
        }, err)) {
        destroyTargets();
        return false;
    }
    return true;
}

void VkAoPass::destroyTargets() {
    for (uint32_t slot = 0; slot < kFrameOverlap; ++slot) {
        SlotData& s = m_slots[slot];
        s.hbao.destroy();
        s.blur.destroy();
        s.depthView = VK_NULL_HANDLE;
        s.normalView = VK_NULL_HANDLE;
    }
    for (int i = 0; i < 2; ++i) {
        m_accum[i].destroy();
    }
}

bool VkAoPass::createPipelines(std::string* err) {
    destroyPipelines();

    auto makeDesc = [](VkPipelineLayout layout, std::vector<const ShaderModule*> shaders,
                       VkFormat format) {
        GraphicsPipelineDesc desc;
        desc.layout = layout;
        desc.shaders = std::move(shaders);
        desc.colorFormats = { format };
        desc.depthFormat = VK_FORMAT_UNDEFINED;
        desc.cullMode = VK_CULL_MODE_NONE;
        desc.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        desc.depthTestEnable = false;
        desc.depthWriteEnable = false;
        desc.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        return desc;
    };

    m_hbaoPipeline = createGraphicsPipeline(
        device(), makeDesc(m_hbaoLayout.pipelineLayout, { &m_hbaoVert, &m_hbaoFrag },
                           VK_FORMAT_R16G16_SFLOAT),
        VK_NULL_HANDLE, err);
    if (m_hbaoPipeline == VK_NULL_HANDLE) { destroyPipelines(); return false; }

    m_accumPipeline = createGraphicsPipeline(
        device(), makeDesc(m_accumLayout.pipelineLayout, { &m_hbaoVert, &m_accumFrag },
                           VK_FORMAT_R16G16_SFLOAT),
        VK_NULL_HANDLE, err);
    if (m_accumPipeline == VK_NULL_HANDLE) { destroyPipelines(); return false; }

    m_blurPipeline = createGraphicsPipeline(
        device(), makeDesc(m_blurLayout.pipelineLayout, { &m_blurVert, &m_blurFrag },
                           VK_FORMAT_R16_SFLOAT),
        VK_NULL_HANDLE, err);
    if (m_blurPipeline == VK_NULL_HANDLE) { destroyPipelines(); return false; }
    return true;
}

void VkAoPass::destroyPipelines() {
    if (isContextInitialized()) {
        if (m_hbaoPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device(), m_hbaoPipeline, nullptr);
        if (m_accumPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device(), m_accumPipeline, nullptr);
        if (m_blurPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device(), m_blurPipeline, nullptr);
    }
    m_hbaoPipeline = VK_NULL_HANDLE;
    m_accumPipeline = VK_NULL_HANDLE;
    m_blurPipeline = VK_NULL_HANDLE;
}

// ============================================================================
// 描述符写入
// ============================================================================

void VkAoPass::writeHbaoInputs(uint32_t slot) {
    SlotData& s = m_slots[slot];
    if (s.hbaoSet1 == VK_NULL_HANDLE || s.depthView == VK_NULL_HANDLE ||
        s.normalView == VK_NULL_HANDLE || !m_blueNoise.valid()) {
        return;
    }
    VkDescriptorImageInfo infos[3]{};
    infos[0].sampler = m_nearestSampler;
    infos[0].imageView = s.depthView;
    infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[1].sampler = m_nearestSampler;
    infos[1].imageView = s.normalView;
    infos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[2].sampler = m_blueNoiseSampler;
    infos[2].imageView = m_blueNoise.view();
    infos[2].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet writes[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = s.hbaoSet1;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device(), 3, writes, 0, nullptr);
}

void VkAoPass::writeAccumInputs(uint32_t slot) {
    SlotData& s = m_slots[slot];
    if (s.accumSet1 == VK_NULL_HANDLE || s.depthView == VK_NULL_HANDLE ||
        !s.hbao.valid() || !m_accum[1 - s.currIdx].valid()) {
        return;
    }
    VkDescriptorImageInfo infos[3]{};
    infos[0].sampler = m_nearestSampler;
    infos[0].imageView = s.hbao.view();
    infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[1].sampler = m_linearSampler;
    infos[1].imageView = m_accum[1 - s.currIdx].view();
    infos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    infos[2].sampler = m_nearestSampler;
    infos[2].imageView = s.depthView;
    infos[2].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet writes[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = s.accumSet1;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device(), 3, writes, 0, nullptr);
}

void VkAoPass::writeBlurInput(uint32_t slot) {
    SlotData& s = m_slots[slot];
    if (s.blurSet1 == VK_NULL_HANDLE || !s.hbao.valid() || !m_accum[s.currIdx].valid()) {
        return;
    }
    const bool useAccum = s.temporal;
    VkDescriptorImageInfo info{};
    // 与 GL 对齐：时域开启时模糊累积结果（LINEAR 采样），关闭时直接模糊单帧 HBAO（NEAREST）
    info.sampler = useAccum ? m_linearSampler : m_nearestSampler;
    info.imageView = useAccum ? m_accum[s.currIdx].view() : s.hbao.view();
    info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = s.blurSet1;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vkUpdateDescriptorSets(device(), 1, &write, 0, nullptr);
}

void VkAoPass::writeUbo(GpuBuffer& buffer, const void* data, size_t bytes) {
    if (!buffer.valid() || !buffer.mapped()) return;
    std::memcpy(buffer.mapped(), data, bytes);
    buffer.flush(0, VK_WHOLE_SIZE);
}

// ============================================================================
// 每帧接口
// ============================================================================

void VkAoPass::updateGBufferInputs(uint32_t frameSlot, VkImageView depthView,
                                   VkImageView normalView) {
    SlotData& s = m_slots[frameSlot];
    s.depthView = depthView;
    s.normalView = normalView;
    if (!m_initialized) return;
    s.currIdx = m_accumCurrIdx;
    s.temporal = m_temporal;
    writeHbaoInputs(frameSlot);
    writeAccumInputs(frameSlot);
    writeBlurInput(frameSlot);
}

void VkAoPass::beginFrame(uint32_t frameSlot, const glm::mat4& view,
                          const glm::mat4& geoProjection,
                          const glm::mat4& unjitteredViewProj, uint32_t frameIndex) {
    if (!m_initialized) return;

    const RuntimeConfig& rc = RuntimeConfig::get();
    const bool temporal = !rc.disableTemporalEffects;
    if (temporal != m_temporalPrev) {
        // 时域开关切换（含测试开关）：历史失效，避免用不可比的旧历史
        m_accumValid = false;
        m_temporalPrev = temporal;
    }
    m_temporal = temporal;

    SlotData& s = m_slots[frameSlot];
    s.currIdx = m_accumCurrIdx;
    s.temporal = temporal;

    HbaoUniforms hu{};
    hu.view = view;
    hu.projection = geoProjection;
    hu.invProjection = glm::inverse(geoProjection);
    hu.screenSize = glm::vec4((float)m_fullExtent.width, (float)m_fullExtent.height, 0.0f, 0.0f);
    hu.aoParams = glm::vec4(rc.aoRadius, rc.aoIntensity, rc.aoBias, 0.0f);
    // 关闭时域时冻结蓝噪声帧号（恒 0），保证确定性截帧/无时域闪噪
    hu.intParams = glm::ivec4(rc.aoDirections, rc.aoSteps, kBlueNoiseSize,
                              temporal ? static_cast<int>(frameIndex) : 0);
    writeUbo(s.hbaoUbo, &hu, sizeof(hu));

    float instantMotion = 0.0f;
    if (temporal && m_accumValid) {
        instantMotion = estimateGlobalMotionPixels(
            m_prevViewProj, unjitteredViewProj,
            static_cast<float>(m_fullExtent.width), static_cast<float>(m_fullExtent.height));
    }
    if (!temporal) {
        m_motionEnergy = 0.0f;
    } else {
        m_motionEnergy = std::max(instantMotion, m_motionEnergy * 0.50f);
        if (m_motionEnergy < 0.02f) m_motionEnergy = 0.0f;
    }
    AoAccumUniforms au{};
    au.invViewProj = glm::inverse(unjitteredViewProj);
    au.prevViewProj = m_prevViewProj;
    au.screenSize = glm::vec4((float)m_fullExtent.width, (float)m_fullExtent.height,
                              (temporal && m_accumValid) ? (float)frameIndex : 0.0f,
                              m_motionEnergy);
    writeUbo(s.accumUbo, &au, sizeof(au));

    // 累积历史 / 模糊输入引用随 ping-pong 与开关变化，每帧重写本帧槽描述符
    writeAccumInputs(frameSlot);
    writeBlurInput(frameSlot);
}

void VkAoPass::beginFullscreenPass(VkCommandBuffer cmd, VkImage image, VkImageView view) {
    cmdImageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    VkRenderingAttachmentInfo att{};
    att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    att.imageView = view;
    att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.clearValue.color.float32[0] = 1.0f;
    att.clearValue.color.float32[1] = 0.0f;
    att.clearValue.color.float32[2] = 0.0f;
    att.clearValue.color.float32[3] = 1.0f;

    VkRenderingInfo info{};
    info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    info.renderArea.offset = { 0, 0 };
    info.renderArea.extent = m_extent;
    info.layerCount = 1;
    info.colorAttachmentCount = 1;
    info.pColorAttachments = &att;

    vkCmdBeginRendering(cmd, &info);

    VkViewport vp{};
    vp.x = 0.0f;
    vp.y = 0.0f;
    vp.width = static_cast<float>(m_extent.width);
    vp.height = static_cast<float>(m_extent.height);
    vp.minDepth = 0.0f;
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &vp);

    VkRect2D sc{};
    sc.offset = { 0, 0 };
    sc.extent = m_extent;
    vkCmdSetScissor(cmd, 0, 1, &sc);
}

void VkAoPass::endFullscreenPass(VkCommandBuffer cmd, VkImage image) {
    vkCmdEndRendering(cmd);
    cmdColorAttachmentToShaderRead(cmd, image);
}

void VkAoPass::record(VkCommandBuffer cmd, uint32_t frameSlot) {
    if (!m_initialized) return;
    SlotData& s = m_slots[frameSlot];

    // 1) 单帧 HBAO：G-Buffer 深度/法线 + 蓝噪声 → s.hbao（R16F）
    beginFullscreenPass(cmd, s.hbao.image(), s.hbao.view());
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_hbaoPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            m_hbaoLayout.pipelineLayout, 0, 1, &s.hbaoSet0, 0, nullptr);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            m_hbaoLayout.pipelineLayout, 1, 1, &s.hbaoSet1, 0, nullptr);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    endFullscreenPass(cmd, s.hbao.image());

    // 2) 时域累积：当前单帧 HBAO + 上一帧历史（motion vector 重投影）→ m_accum[curr]
    if (s.temporal) {
        GpuImage& accum = m_accum[s.currIdx];
        beginFullscreenPass(cmd, accum.image(), accum.view());
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_accumPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                m_accumLayout.pipelineLayout, 0, 1, &s.accumSet0, 0, nullptr);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                m_accumLayout.pipelineLayout, 1, 1, &s.accumSet1, 0, nullptr);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        endFullscreenPass(cmd, accum.image());
    }

    // 3) 4x4 box blur：时域开启 → 累积结果；关闭 → 单帧 HBAO → s.blur
    beginFullscreenPass(cmd, s.blur.image(), s.blur.view());
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_blurPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            m_blurLayout.pipelineLayout, 1, 1, &s.blurSet1, 0, nullptr);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    endFullscreenPass(cmd, s.blur.image());
}

void VkAoPass::endFrame(const glm::mat4& unjitteredViewProj) {
    m_prevViewProj = unjitteredViewProj;
    if (m_temporal) {
        m_accumValid = true;
        m_accumCurrIdx ^= 1;
    }
}

} // namespace render::vk
