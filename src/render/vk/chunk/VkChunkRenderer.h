#pragma once
#include "../util/VkResource.h"
#include "../util/VkUploadManager.h"
#include "../util/VkPipelineBuilder.h"
#include "../util/VkDescriptorAllocator.h"
#include "../VkShader.h"
#include "VkChunkArena.h"
#include "../../../chunk/SectionGpuSlot.h"
#include "../../../chunk/BlockType.h"

#include <glm/glm.hpp>
#include <array>
#include <cstdint>
#include <climits>
#include <string>
#include <unordered_map>
#include <vector>

class Camera;
class ChunkManager;
class Section;

namespace render::vk {

class VkTextureMgr;

// 与 shader set 0 binding 0 FrameUniforms（std140）严格一致的每帧全局数据。
struct ChunkFrameGlobals {
    glm::mat4 view{ 1.0f };
    glm::mat4 projection{ 1.0f };
    glm::mat4 viewProj{ 1.0f };
    glm::mat4 invViewProj{ 1.0f };
    glm::vec4 cameraPos{ 0.0f, 0.0f, 0.0f, 1.0f };
    glm::vec4 sunDir{ 0.0f, 1.0f, 0.0f, 0.0f };   // 表面指向光源
    glm::vec4 sunColor{ 1.0f, 1.0f, 1.0f, 1.0f }; // rgb + a=强度
    glm::vec4 ambientColor{ 0.1f, 0.1f, 0.1f, 0.0f };
    glm::vec4 params{ 0.0f };
};

// 与 VkDrawIndexedIndirectCommand 二进制布局一致（20 字节）。
struct ChunkDrawCommand {
    uint32_t indexCount;
    uint32_t instanceCount;
    uint32_t firstIndex;
    int32_t vertexOffset;
    uint32_t firstInstance;
};
static_assert(sizeof(ChunkDrawCommand) == 20, "ChunkDrawCommand 布局须与 VkDrawIndexedIndirectCommand 一致");

// Vulkan 版区块 GPU 渲染数据管理（对应 GL 的 render/chunk/ChunkRenderer）：
//   - GPU 实例 arena 分配与上传（per-frame staging + 帧首 vkCmdCopyBuffer）；
//   - GPU 视锥剔除 compute（frustum_cull.comp）与原位复制 G-Buffer 实例化绘制；
//   - indirect command 与 sectionBases SSBO 按帧槽双缓冲（host-visible 持久映射）；
//   - GPU slot 驱逐与 released key 回收（对齐 ChunkManager / Section 状态）。
// 每个在途帧槽（2 帧重叠）拥有一套独立的上传 staging / SSBO / 描述符 set。
class VkChunkRenderer {
public:
    static constexpr uint32_t kFrameOverlap = 2;

    VkChunkRenderer();
    ~VkChunkRenderer();
    VkChunkRenderer(const VkChunkRenderer&) = delete;
    VkChunkRenderer& operator=(const VkChunkRenderer&) = delete;

    bool initialize(VkTextureMgr* textures, const std::vector<VkFormat>& colorFormats,
                    VkFormat depthFormat, int renderRadius, std::string* err = nullptr);
    void shutdown();
    bool isInitialized() const { return m_initialized; }

    // CPU 侧每帧同步（需在对应帧槽 fence 已等待后调用）：
    // 回收/驱逐 slot → 上传脏 section 到本帧 staging → 重建 draw list →
    // 写入本帧 host-visible 缓冲（UBO/SSBO/indirect）→ 更新本帧描述符 set。
    void sync(ChunkManager& cm, uint32_t frameSlot, const ChunkFrameGlobals& globals);

    // 本帧是否向共享 arena VBO 写入：调用方须先等待另一帧槽 fence 再录制提交。
    bool needsExclusiveGpuAccess() const { return m_frameHasArenaUploads; }

    // 录制 G-Buffer 之前必须的 GPU 工作：host->device 屏障、arena 拷贝、compute 剔除。
    void recordPrePass(VkCommandBuffer cmd, uint32_t frameSlot);

    // 录制区块 G-Buffer 绘制（在 dynamic rendering 内、viewport/scissor 已设置后调用）。
    void recordGBufferDraw(VkCommandBuffer cmd, uint32_t frameSlot);

    // 录制 CSM 阴影深度绘制（在 dynamic rendering 深度 pass 内、viewport/scissor 已设置后调用）。
    // 复用本帧槽的 indirect 命令与已上传 arena 实例数据；lightSpaceMatrix 走 push constant。
    void recordDepthDraw(VkCommandBuffer cmd, uint32_t frameSlot, const glm::mat4& lightSpaceMatrix);

    int getVisibleInstanceCount() const { return m_visibleInstanceCount; } // CPU 预剔除总数
    int getDrawCommandCount() const { return static_cast<int>(m_fullCommands.size()); }
    VkBuffer arenaBuffer() const { return m_arena.buffer(); }

    // ---- 体素块光照 SSBO（Step 4）----
    // 本帧是否需要更新光照 SSBO（调用方在 sync 前判断，需先等待另一帧槽 fence）。
    bool lightBuffersNeedUpdate(ChunkManager& cm) const;
    VkBuffer lightSSBO() const { return m_lightSSBO.buffer(); }
    VkBuffer sectionMapSSBO() const { return m_sectionMapSSBO.buffer(); }
    VkDeviceSize lightSSBOSize() const { return m_lightSSBO.size(); }
    VkDeviceSize sectionMapSSBOSize() const { return m_sectionMapSSBO.size(); }
    glm::ivec3 getLightSecMin() const { return m_lightSecMin; }
    glm::ivec3 getLightSecRange() const { return m_lightSecMax - m_lightSecMin + glm::ivec3(1); }
    uint32_t lightBufferGeneration() const { return m_lightBufferGeneration; }

private:
    struct CullParams {
        glm::vec4 frustumPlanes[6];
        glm::vec4 cameraPosDist; // xyz = 相机位置, w = 最大距离
        glm::ivec4 cullSettings; // x = maxDownSections, y = cameraSectionY, z = numCommands
    };
    static_assert(sizeof(CullParams) == 128, "CullParams 布局须与 std140 着色器一致");

    struct FrameSlotData {
        GpuBuffer frameUniforms; // UBO: FrameUniforms
        GpuBuffer sectionBases;  // SSBO: vec4[]
        GpuBuffer indirect;      // SSBO + INDIRECT_BUFFER: ChunkDrawCommand[]
        GpuBuffer cullParams;    // UBO: CullParams
        GpuBuffer staging;       // TRANSFER_SRC: 本帧上传 staging
        VkDescriptorSet frameSet = VK_NULL_HANDLE;   // set 0
        VkDescriptorSet sectionSet = VK_NULL_HANDLE; // set 3
        VkDescriptorSet cullSet = VK_NULL_HANDLE;    // compute set 0
        VkDescriptorSet depthSet = VK_NULL_HANDLE;   // CSM 深度 pass set 3
        std::vector<InstanceData> stagedInstances;
        std::vector<VkBufferCopy> copies;
    };

    bool createStaticBuffers(std::string* err);
    bool createDescriptors(std::string* err);
    void destroyDescriptors();
    bool createPipelines(const std::vector<VkFormat>& colorFormats, VkFormat depthFormat,
                         std::string* err);
    void destroyPipelines();

    static bool ensureHostBuffer(GpuBuffer& buffer, VkDeviceSize needed,
                                 VkBufferUsageFlags usage, std::string* err);

    void processReleasedSectionKeys(ChunkManager& cm);
    void evictFarChunkSlots(ChunkManager& cm);
    void uploadSection(int chunkX, int chunkZ, int sectionY, Section& section,
                       int& uploadBudget, FrameSlotData& fs);
    void stageInstances(FrameSlotData& fs, const InstanceData* data, uint32_t count,
                        uint32_t dstInstanceOffset);
    void rebuildFullDrawList(ChunkManager& cm, const Camera* camera);
    void writeSlotBuffers(FrameSlotData& fs, const ChunkFrameGlobals& globals);
    void writeCullParams(FrameSlotData& fs, const Camera* camera, int numCommands);
    void updateLightSSBOs(ChunkManager& cm);
    bool ensureLightBuffer(GpuBuffer& buffer, VkDeviceSize needed, VkBufferUsageFlags usage,
                           VkDeviceSize initialMinBytes);
    void updateSlotDescriptors(uint32_t frameSlot);

    bool m_initialized = false;
    int m_renderRadius = 8;
    VkTextureMgr* m_textures = nullptr;
    VkUploadManager m_uploadManager;
    VkChunkArena m_arena;
    std::unordered_map<uint64_t, SectionGpuSlot> m_sectionSlots;

    // CPU 侧完整 draw list（未剔除），每帧写入各帧槽的 sectionBases / indirect 缓冲
    std::vector<ChunkDrawCommand> m_fullCommands;
    std::vector<glm::vec4> m_sectionBases;
    int m_visibleInstanceCount = 0;

    bool m_drawListDirty = true;
    uint32_t m_lastActiveSetVersion = 0;
    uint32_t m_lastBuiltVisGeneration = 0;
    bool m_frameHasArenaUploads = false;

    // 着色器与管线
    ShaderModule m_gbufferVert;
    ShaderModule m_gbufferFrag;
    ShaderModule m_cullShader;
    ShaderModule m_depthVert;
    ShaderModule m_depthFrag;
    ReflectedLayout m_gbufferLayout;
    ReflectedLayout m_cullLayout;
    ReflectedLayout m_depthLayout;
    VkPipeline m_gbufferPipeline = VK_NULL_HANDLE;
    VkPipeline m_cullPipeline = VK_NULL_HANDLE;
    VkPipeline m_depthPipeline = VK_NULL_HANDLE;

    // 静态几何/数据
    GpuBuffer m_quadVertexBuffer;
    GpuBuffer m_quadIndexBuffer;
    GpuBuffer m_quadTable;
    GpuBuffer m_endLayerLookup;

    // 体素块光照 SSBO（host-visible 持久映射；按需扩容并 CPU 侧拷贝旧内容）
    GpuBuffer m_lightSSBO;
    GpuBuffer m_sectionMapSSBO;
    glm::ivec3 m_lightSecMin{ INT32_MAX, INT32_MAX, INT32_MAX };
    glm::ivec3 m_lightSecMax{ INT32_MIN, INT32_MIN, INT32_MIN };
    std::unordered_map<uint64_t, int> m_lightSlotMap;
    int m_lightNextSlot = 0;
    std::vector<int> m_lightFreeSlots;
    uint32_t m_lightBufferGeneration = 1;

    // 描述符
    DescriptorAllocator m_allocator;
    VkDescriptorSet m_textureSet = VK_NULL_HANDLE;

    std::array<FrameSlotData, kFrameOverlap> m_slots;
};

} // namespace render::vk
