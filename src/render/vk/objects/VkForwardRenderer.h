#pragma once
// ─────────────────────────────────────────────────────────────
// Vulkan 正向渲染器（Step 8，对应 GL 的 mode/model_depth/block_item/item/outline/
// test_light 管线 + PlayerModelRenderer / BlockItemModel / ItemModel / 掉落物 / 图标生成）。
// 统一使用一套 ForwardUniforms UBO（每帧槽世界/手部两份）、统一 push constant
// { model, p0, p1 }、统一描述符布局（set0 UBO / set1 材质两张采样图 / set2 阴影+蓝噪声）。
//   - 世界正向 pass：绘制到 composite 颜色目标 + 复用 G-Buffer 深度附件；
//   - 第一人称 pass：TAA/拷贝之后绘制到交换链图像（清深度后），与 GL 一致；
//   - 阴影深度：玩家/远程玩家模型作为 CSM 与 VSM 的动态 caster；
//   - 方块物品图标：离屏等距渲染 → 读回像素 → 注册到 VkTextureMgr 回填 guiIconTexture。
// ─────────────────────────────────────────────────────────────
#include "../util/VkResource.h"
#include "../util/VkUploadManager.h"
#include "../util/VkPipelineBuilder.h"
#include "../util/VkDescriptorAllocator.h"
#include "../VkShader.h"
#include "VkTextureMgr.h"
#include "../../ShadowConfig.h"
#include "../../../debug/TestHarnessConfig.h"
#include "../../../model/PlayerAnimator.h"
#include "../../../model/PlayerModel.h"
#include "../../../model/PlayerHandConfig.h"
#include "../../../chunk/BlockType.h"

#include <glm/glm.hpp>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

class Player;
class NetManager;
class DroppedItemManager;
class TestLightScene;
struct ItemDefinition;
class RuntimeConfig;

namespace render::vk {

class VkForwardRenderer {
public:
    static constexpr uint32_t kFrameOverlap = 2;

    struct FrameContext {
        uint32_t frameSlot = 0;
        glm::mat4 view{ 1.0f };
        glm::mat4 geoProj{ 1.0f };       // 写 G-Buffer 的投影（TAA 开启时含抖动）
        glm::mat4 handView{ 1.0f };
        glm::mat4 handProj{ 1.0f };
        glm::vec3 camPos{ 0.0f };
        glm::vec3 lightDir{ 0.0f, -1.0f, 0.0f }; // 光线传播方向
        float sunIntensity = 1.0f;
        glm::vec3 sunDiffuseColor{ 1.0f };
        float deltaTime = 0.0f;
        uint32_t frameIndex = 0;
        bool temporal = true;
        float worldTime = 0.0f;
        bool hasSelectedBlock = false;
        glm::ivec3 selectedBlockPos{ 0 };
        // 阴影参数（VkShadowPass 当前帧状态）
        int cascadeCount = 4;
        glm::mat4 cascadeLightMatrix[4]{};
        float cascadeSplitView[4]{};
        float cascadeWorldExtent[4]{};
        float csmShadowSize = 2048.0f;
        float shadowLightSize = 0.008f;
        int blockerSamples = 8;
        int filterSamples = 8;
        uint32_t blueNoiseSize = 64;
        // 场景对象
        Player* player = nullptr;
        NetManager* netManager = nullptr;
        DroppedItemManager* droppedItems = nullptr;
#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
        TestLightScene* testLights = nullptr;
#endif
    };

    // 动态阴影 caster 数据（世界 AABB 用 min/max）
    struct CasterData {
        glm::vec3 footPos{ 0.0f };
        PlayerPose pose;
    };

    VkForwardRenderer();
    ~VkForwardRenderer();

    VkForwardRenderer(const VkForwardRenderer&) = delete;
    VkForwardRenderer& operator=(const VkForwardRenderer&) = delete;

    bool initialize(VkUploadManager* uploadManager, VkExtent2D extent,
                    VkFormat swapchainFormat, VkImageView shadowMapView,
                    VkSampler shadowMapSampler, VkImageView blueNoiseView,
                    VkSampler blueNoiseSampler, std::string* err = nullptr);
    void shutdown();
    bool isInitialized() const { return m_initialized; }

    // 交换链尺寸/格式变化（调用前须 vkDeviceWaitIdle）。
    bool resize(VkExtent2D extent, VkFormat swapchainFormat, std::string* err = nullptr);

    // 每帧准备（在帧槽 fence 等待后、录制命令之前调用）：
    // 懒构建缺失的网格/纹理/材质（一次性提交上传）、收集动态 caster 姿态、
    // 推进第一人称挥手动画、写本帧槽 UBO 与描述符。返回 true 表示准备完成。
    bool prepareFrame(const FrameContext& ctx);

    // 世界正向绘制（在 composite+depth dynamic rendering 内、viewport/scissor 设置后调用）。
    void recordWorldPass(VkCommandBuffer cmd, uint32_t frameSlot);

    // 第一人称手部/手持物（TAA/拷贝后、交换链图像 dynamic rendering 内调用，
    // 深度附件已清为 1.0；与 GL 一样画在相机空间，不参与 TAA/场景阴影）。
    void recordFirstPersonPass(VkCommandBuffer cmd, uint32_t frameSlot);

    // 玩家/远程玩家模型阴影深度（在 CSM 级联或 VSM 页深度的 dynamic rendering 内调用）。
    void recordShadowDepth(VkCommandBuffer cmd, const glm::mat4& lightVP);

    // 本帧动态 caster 的世界 AABB（供 VSM 动态页标记）
    // 本帧动态 caster（玩家/远程玩家模型）姿态的哈希签名（用于 CSM 静态帧复用）
    uint64_t getShadowCasterSignature() const;
    void getShadowCasterBounds(std::vector<glm::vec3>& mins,
                               std::vector<glm::vec3>& maxs) const;

    bool hasShadowCasters() const { return !m_prepared.casters.empty(); }

    // 离屏生成方块物品等距图标 → VkTextureMgr 注册并回填 guiIconTexture。
    bool generateBlockIcons(std::string* err = nullptr);

    // ---- 粒子接口（对应门面 toggleWeather / emitBlockDebris / getParticleCount）----
    void toggleWeather();
    void emitBlockDebris(const glm::vec3& blockPosition, BlockType blockType, int count);
    int getParticleCount() const;

private:
    // 须与 shader/vk/objects/*.frag 的 ForwardUniforms（std140）一致
    struct ForwardUniforms {
        glm::mat4 view;
        glm::mat4 projection;
        glm::mat4 viewProj;
        glm::vec4 cameraPos;
        glm::vec4 sunDir;
        glm::vec4 sunAmbient;
        glm::vec4 sunDiffuse;
        glm::vec4 sunParams;           // x = sunShineIntensity, y = useShadow
        glm::mat4 cascadeLightMatrix[4];
        glm::vec4 cascadeSplitView;
        glm::vec4 cascadeWorldExtent;
        glm::vec4 shadowParams;        // x=blueNoiseSize, y=frameIndex, z=shadowMapSize, w=refWorldExtent
        glm::vec4 pcssParams;          // x=lightSizeUV, y=blockerSamples, z=filterSamples, w=cascadeCount
    };
    static_assert(sizeof(ForwardUniforms) == 592,
                  "ForwardUniforms 布局须与 std140 着色器结构体一致");

    struct PushConstants {
        glm::mat4 model;
        glm::vec4 p0;
        glm::vec4 p1;
    };
    static_assert(sizeof(PushConstants) == 96, "PushConstants 须为 96 字节");

    struct GpuMesh {
        GpuBuffer vertexBuffer;
        GpuBuffer indexBuffer;
        uint32_t vertexCount = 0;
        uint32_t indexCount = 0;
    };

    struct LoadedTexture2D {
        GpuImage image;
        VkSampler sampler = VK_NULL_HANDLE;
        VkDescriptorSet material = VK_NULL_HANDLE;
    };

    struct RemoteDrawItem {
        glm::vec3 footPos{ 0.0f };
        PlayerPose pose;
        VkDescriptorSet skinMaterial = VK_NULL_HANDLE;
        const ItemDefinition* heldDef = nullptr;
    };

    struct PreparedFrame {
        uint32_t frameSlot = 0;
        bool valid = false;
        bool localShowModel = false;
        glm::vec3 localFoot{ 0.0f };
        PlayerPose localPose;
        VkDescriptorSet localSkinMaterial = VK_NULL_HANDLE;
        const ItemDefinition* localHeldDef = nullptr;
        std::vector<RemoteDrawItem> remotes;
        std::vector<CasterData> casters;
        bool firstPersonActive = false;
        bool holdingItem = false;
        const ItemDefinition* heldDef = nullptr;
        FirstPersonHandConfig handCfg;
        PlayerModel::HandSwing swing;
        bool hasSelectedBlock = false;
        glm::ivec3 selectedBlockPos{ 0 };
        float worldTime = 0.0f;
        bool freezePulse = false;
        DroppedItemManager* droppedItems = nullptr;
        VkDescriptorSet blockArrayMaterial = VK_NULL_HANDLE;
        uint32_t particleVertexCount = 0;
#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
        TestLightScene* testLights = nullptr;
#endif
    };

    struct CpuParticle {
        glm::vec3 pos{ 0.0f };
        glm::vec3 vel{ 0.0f };
        glm::vec3 gravity{ 0.0f };
        glm::vec4 colorStart{ 1.0f };
        glm::vec4 colorEnd{ 1.0f };
        float sizeStart = 0.1f;
        float sizeEnd = 0.05f;
        float age = 0.0f;
        float life = 1.0f;
        bool active = false;
    };
    struct ParticleVertex {
        glm::vec3 pos;
        glm::vec4 color;
    };
    void updateParticles(const FrameContext& ctx);

    // ---- 初始化辅助 ----
    bool createShadersAndLayouts(std::string* err);
    bool createSamplers(std::string* err);
    bool createPipelines(std::string* err);
    void destroyPipelines();
    void createFallbackTextures(std::string* err);
    void writeShadowSet();
    void writeFrameSet(uint32_t slot, VkDescriptorSet set, GpuBuffer& ubo, const ForwardUniforms& u);

    // ---- 材质 / 网格懒加载 ----
    VkDescriptorSet createMaterialSet(VkImageView diffuseView, VkSampler diffuseSampler,
                                      VkImageView normalView, VkSampler normalSampler);
    VkDescriptorSet materialForIcon(const ItemDefinition& def);
    VkDescriptorSet materialForSkinPath(const std::string& path);
    LoadedTexture2D* loadFileTexture(const std::string& cacheKey, const std::string& path,
                                     VkFilter filter, VkSamplerAddressMode wrap);
    bool ensurePlayerPartsGpu();
    bool ensureBlockCubeGpu(BlockType type);
    bool ensureItemExtrudeGpu(const ItemDefinition& def);
    bool ensureObjModelGpu(const std::string& path);
    bool ensureItemModelGpu(const ItemDefinition& def);
    bool ensureShadowCasterForItem(const ItemDefinition* def);
    void buildSphereGpu();
    void buildOutlineGpu();

    // ---- 绘制辅助 ----
    void writeWorldUniforms(uint32_t slot, const FrameContext& ctx);
    void writeHandUniforms(uint32_t slot, const FrameContext& ctx);
    void drawPlayerPosed(VkCommandBuffer cmd, VkPipeline pipeline, VkDescriptorSet skinMaterial,
                         const glm::vec3& footPos, const PlayerPose& pose,
                         uint32_t frameSlot, bool handContext);
    void drawHeldItem(VkCommandBuffer cmd, const ItemDefinition* def, const glm::mat4& model,
                      uint32_t frameSlot, bool handContext);
    void drawDroppedItems(VkCommandBuffer cmd, uint32_t frameSlot);
    void drawItemModel(VkCommandBuffer cmd, const ItemDefinition* def, const glm::mat4& model,
                       uint32_t frameSlot, bool handContext);
    void bindForwardSets(VkCommandBuffer cmd, uint32_t frameSlot, bool handContext,
                         VkDescriptorSet material);
    void pushModel(VkCommandBuffer cmd, const glm::mat4& model,
                   const glm::vec4& p0 = glm::vec4(0.0f), const glm::vec4& p1 = glm::vec4(0.0f));
    static bool blockItemHasValidTextures(BlockType type);
    glm::mat4 partModelMatrix(const PlayerPose& pose, const glm::vec3& worldPos, int part) const;

    bool m_initialized = false;
    VkUploadManager* m_uploadManager = nullptr;
    VkExtent2D m_extent{ 0, 0 };
    VkFormat m_swapchainFormat = VK_FORMAT_UNDEFINED;
    VkTextureMgr* m_textures = nullptr;
    VkImageView m_shadowMapView = VK_NULL_HANDLE;
    VkSampler m_shadowMapSampler = VK_NULL_HANDLE;
    VkImageView m_blueNoiseView = VK_NULL_HANDLE;
    VkSampler m_blueNoiseSampler = VK_NULL_HANDLE;

    // 着色器 / 布局 / 管线
    ShaderModule m_modeVert, m_modeFrag;
    ShaderModule m_depthVert, m_depthFrag;
    ShaderModule m_blockItemVert, m_blockItemFrag;
    ShaderModule m_itemVert, m_itemFrag;
    ShaderModule m_outlineVert, m_outlineFrag;
    ShaderModule m_testLightVert, m_testLightFrag;
    ShaderModule m_particleVert, m_particleFrag;
    ReflectedLayout m_fwdLayout;
    ReflectedLayout m_depthLayout;
    VkPipeline m_modeWorld = VK_NULL_HANDLE;
    VkPipeline m_modeHand = VK_NULL_HANDLE;
    VkPipeline m_blockItemWorld = VK_NULL_HANDLE;
    VkPipeline m_blockItemHand = VK_NULL_HANDLE;
    VkPipeline m_blockItemIcon = VK_NULL_HANDLE;
    VkPipeline m_itemWorld = VK_NULL_HANDLE;
    VkPipeline m_itemHand = VK_NULL_HANDLE;
    VkPipeline m_outlinePipeline = VK_NULL_HANDLE;
    VkPipeline m_testLightEmissive = VK_NULL_HANDLE;
    VkPipeline m_testLightGizmo = VK_NULL_HANDLE;
    VkPipeline m_modelDepthPipeline = VK_NULL_HANDLE;
    VkPipeline m_particlePipeline = VK_NULL_HANDLE;

    // 采样器
    VkSampler m_nearestClampSampler = VK_NULL_HANDLE;
    VkSampler m_nearestRepeatSampler = VK_NULL_HANDLE;
    VkSampler m_linearClampSampler = VK_NULL_HANDLE;

    // 描述符
    DescriptorAllocator m_frameAllocator;
    DescriptorAllocator m_persistentAllocator;
    GpuBuffer m_worldUbo[kFrameOverlap];
    GpuBuffer m_handUbo[kFrameOverlap];
    VkDescriptorSet m_worldSet0[kFrameOverlap]{};
    VkDescriptorSet m_handSet0[kFrameOverlap]{};
    VkDescriptorSet m_shadowSet = VK_NULL_HANDLE;
    VkDescriptorSet m_blockArrayMaterial = VK_NULL_HANDLE;
    VkDescriptorSet m_fallbackMaterial = VK_NULL_HANDLE;

    // 兜底纹理（法线贴图缺失时采样返回黑色 → length≈0 回退几何法线）
    GpuImage m_blackImage;
    VkSampler m_blackSampler = VK_NULL_HANDLE;

    // 玩家模板几何（与本地玩家相同）与 GPU 部件
    PlayerModel m_modelTemplate;
    bool m_modelTemplateReady = false;
    GpuMesh m_playerParts[PlayerModel::PART_COUNT];
    bool m_playerPartsReady = false;

    std::unordered_map<int, std::unique_ptr<GpuMesh>> m_blockCubes;
    std::unordered_map<std::string, std::unique_ptr<GpuMesh>> m_itemMeshes;
    std::unordered_map<std::string, std::unique_ptr<GpuMesh>> m_objModels;
    std::unordered_map<std::string, VkDescriptorSet> m_objMaterials;
    std::unordered_map<std::string, std::unique_ptr<LoadedTexture2D>> m_skinTextures;
    std::unordered_map<std::string, std::unique_ptr<LoadedTexture2D>> m_objTextures;
    std::unordered_map<uint32_t, VkDescriptorSet> m_iconMaterials;

    GpuMesh m_sphereMesh;
    GpuMesh m_outlineMesh;
    bool m_staticMeshesReady = false;

    // 粒子（CPU 模拟 + 每帧槽动态顶点缓冲）
    std::vector<CpuParticle> m_particles;
    bool m_weatherActive = false;
    float m_weatherAccum = 0.0f;
    std::mt19937 m_rng{ 12345 };
    GpuBuffer m_particleVb[kFrameOverlap];
    uint32_t m_particleVbCount[kFrameOverlap]{};

    PreparedFrame m_prepared;
};

} // namespace render::vk
