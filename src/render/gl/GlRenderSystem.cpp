#include "GlRenderSystem.h"
#include "BakedGpuMesh.h"
#include <iostream>
#include <fstream>
#include <sstream>
#include "TextureMgr.h"
#include "GLContext.h"
#include "../../UI/UIHotbar.h"
#include "../../Player.h"
#include "../../model/PlayerModel.h"
#include "../model/PlayerModelRenderer.h"
#include "../../model/SkinManager.h"
#include "stb/stb_image.h"
#include "../../debug/Profiler.h"
#include "../../net/NetManager.h"
#include "../../collision/PhysicsConstants.h"
#include "../../RuntimeConfig.h"
#include "../item/ItemModel.h"
#include "../../item/ItemDefinition.h"
#include "../item/BlockItemModel.h"
#include "../../item/ItemRegistry.h"
#include "../../chunk/BlockModel.h"
#include "../../chunk/Section.h"
#include "../../item/HeldDisplayRegistry.h"
#include "../../item/DroppedItemManager.h"
#include <random>
#include <cmath>
#include <vector>
#include <algorithm>
#include <filesystem>
BlockRenderer::BlockRenderer()
    : VAO(0), VBO(0), EBO(0) {

}

BlockRenderer::~BlockRenderer() {
    if (m_quadTableSSBO) {
        glDeleteBuffers(1, &m_quadTableSSBO);
        m_quadTableSSBO = 0;
    }
#ifdef IMC_BAKED_SECTION_MESH
    if (m_bakedVAO) {
        glDeleteVertexArrays(1, &m_bakedVAO);
        m_bakedVAO = 0;
    }
#endif
}

bool BlockRenderer::initialize() {
    // 创建顶点数据
    createFaceVertices();

    glGenVertexArrays(1, &VAO);
    glGenBuffers(1, &VBO);
    glGenBuffers(1, &EBO);

    glBindVertexArray(VAO);
    // 绑定顶点数据
    glBindBuffer(GL_ARRAY_BUFFER, VBO);
    glBufferData(GL_ARRAY_BUFFER, m_vertices.size() * sizeof(FaceVertex),
        m_vertices.data(), GL_STATIC_DRAW);

    // 绑定索引数据
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, EBO);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, m_indices.size() * sizeof(unsigned int),
        m_indices.data(), GL_STATIC_DRAW);

    // 配置顶点属性
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(FaceVertex),
        (void*)offsetof(FaceVertex, position));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(FaceVertex),
        (void*)offsetof(FaceVertex, normal));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE,
        sizeof(FaceVertex), (void*)offsetof(FaceVertex, texCoord));
    glEnableVertexAttribArray(2);

    // 实例属性的具体源 VBO 由 ChunkManager 通过 bindArenaVBO 注入
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    // 模型 quad 表（火把等）：静态数据，上传一次
    uploadQuadTable();

#ifdef IMC_BAKED_SECTION_MESH
    // 烘焙路径的顶点格式（属性布局只建一次，顶点缓冲逐 section 换）
    createBakedVAO();
#endif

    return true;
}

#ifdef IMC_BAKED_SECTION_MESH
void BlockRenderer::createBakedVAO() {
    glGenVertexArrays(1, &m_bakedVAO);
    glBindVertexArray(m_bakedVAO);

    // 与 BakedVertex 的内存布局一一对应。
    // 注意用 glVertexAttribFormat + glVertexAttribBinding（可分离格式），
    // 这样绘制时只需 glBindVertexBuffer(0, section->vbo, 0, stride) 换源，
    // 不必为每个 section 重建 VAO / 重设顶点属性指针。
    glVertexAttribFormat(0, 3, GL_FLOAT, GL_FALSE, offsetof(BakedVertex, position));
    glVertexAttribBinding(0, 0);
    glEnableVertexAttribArray(0);

    glVertexAttribFormat(1, 3, GL_FLOAT, GL_FALSE, offsetof(BakedVertex, normal));
    glVertexAttribBinding(1, 0);
    glEnableVertexAttribArray(1);

    glVertexAttribFormat(2, 2, GL_FLOAT, GL_FALSE, offsetof(BakedVertex, uv));
    glVertexAttribBinding(2, 0);
    glEnableVertexAttribArray(2);

    glVertexAttribIFormat(3, 1, GL_UNSIGNED_INT, offsetof(BakedVertex, meta));
    glVertexAttribBinding(3, 0);
    glEnableVertexAttribArray(3);

    glBindVertexArray(0);
}
#endif // IMC_BAKED_SECTION_MESH

void BlockRenderer::uploadQuadTable() {
    const auto& quads = BlockModelRegistry::instance().gpuQuads();
    glGenBuffers(1, &m_quadTableSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_quadTableSSBO);
    glBufferData(GL_SHADER_STORAGE_BUFFER,
                 (GLsizeiptr)(quads.size() * sizeof(GpuQuad)),
                 quads.empty() ? nullptr : quads.data(),
                 GL_STATIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void BlockRenderer::bindQuadTable() {
    if (m_quadTableSSBO) {
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, m_quadTableSSBO);
    }
}

void BlockRenderer::uploadEndLayerLookup() {
    // BlockFaceType::end_layer_by_type 是 int[256]，shader 端 uniform 用 int 数组接收。
    // glUniform1iv 一次性上传所有 256 个值。
    m_shader.use();
    const int* lookup = BlockFaceType::getEndLayerLookup();
    GLint loc = glGetUniformLocation(m_shader.programID, "uEndLayerLookup");
    if (loc >= 0) {
        glUniform1iv(loc, BlockFaceType::kEndLayerLookupSize, lookup);
    }
}

void BlockRenderer::bindInstanceAttribs() {
    // 调用前需保证 VAO 已绑定且 GL_ARRAY_BUFFER 已绑定到 arena VBO
    // 8 字节 InstanceData 布局：packed32 + blockType16 + textureLayer16
    // location 5: packed (uint, 含 x/y/z/face/orient)
    glEnableVertexAttribArray(5);
    glVertexAttribIPointer(5, 1, GL_UNSIGNED_INT, sizeof(InstanceData), (void*)offsetof(InstanceData, packed));
    glVertexAttribDivisor(5, 1);

    // location 7: blockType (ushort)
    glEnableVertexAttribArray(7);
    glVertexAttribIPointer(7, 1, GL_UNSIGNED_SHORT, sizeof(InstanceData), (void*)offsetof(InstanceData, blockType));
    glVertexAttribDivisor(7, 1);

    // location 8: textureLayer (ushort)
    glEnableVertexAttribArray(8);
    glVertexAttribIPointer(8, 1, GL_UNSIGNED_SHORT, sizeof(InstanceData), (void*)offsetof(InstanceData, textureLayer));
    glVertexAttribDivisor(8, 1);
}

void BlockRenderer::bindArenaVBO(GLuint arenaVBO) {
    if (arenaVBO == 0) return;
    if (arenaVBO == m_currentArenaVBO) return;
    m_currentArenaVBO = arenaVBO;

    glBindVertexArray(VAO);
    glBindBuffer(GL_ARRAY_BUFFER, arenaVBO);
    bindInstanceAttribs();
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindVertexArray(0);
}

void BlockRenderer::render(GLuint indirectBuffer, int cmdCount,
    const glm::mat4& view, const glm::mat4& projection)
{
    if (cmdCount <= 0 || indirectBuffer == 0) return;

    m_shader.use();
    m_shader.setMat4("uView", view);
    m_shader.setMat4("uProjection", projection);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_textureArray);
    m_shader.setInt("uTextureArray", 0);

    glBindVertexArray(VAO);
    bindQuadTable();
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, indirectBuffer);
    glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT,
        (const void*)0, cmdCount, 0);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    glBindVertexArray(0);
}

void BlockRenderer::renderDepth(GLuint indirectBuffer, int cmdCount,
    const glm::mat4& lightSpaceMatrix, float nearPlane, float farPlane)
{
    if (cmdCount <= 0 || indirectBuffer == 0) return;

    m_depthShader.use();
    m_depthShader.setMat4("lightSpaceMatrix", lightSpaceMatrix);
    m_depthShader.setFloat("dir_near", nearPlane);
    m_depthShader.setFloat("dir_far", farPlane);

    glBindVertexArray(VAO);
    bindQuadTable();
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, indirectBuffer);
    glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT,
        (const void*)0, cmdCount, 0);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    glBindVertexArray(0);
}

#if IMC_SHADOW_VSM
void BlockRenderer::renderDepthRangeWithShader(Shader& depthShader, GLuint indirectBuffer,
    int firstCmd, int cmdCount, const glm::mat4& lightSpaceMatrix)
{
    if (cmdCount <= 0 || indirectBuffer == 0) return;

    depthShader.use();
    depthShader.setMat4("lightSpaceMatrix", lightSpaceMatrix);

    glBindVertexArray(VAO);
    bindQuadTable();
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, indirectBuffer);
    const GLsizei stride = (GLsizei)sizeof(DrawElementsIndirectCommand);
    glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT,
        (const void*)((size_t)firstCmd * stride), cmdCount, 0);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    glBindVertexArray(0);
}
#endif

#ifdef IMC_BAKED_SECTION_MESH
// 烘焙路径：每个可见 section 一条 glDrawElements。
// 顶点流在 CPU 侧已经展开好（BakedVertex），shader 只做「section 原点 + 局部坐标」。
int BlockRenderer::renderBakedSections(const std::vector<Section*>& sections,
    const glm::mat4& view, const glm::mat4& projection)
{
    if (sections.empty()) return 0;

    m_bakedShader.use();
    m_bakedShader.setMat4("uView", view);
    m_bakedShader.setMat4("uProjection", projection);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_textureArray);
    m_bakedShader.setInt("uTextureArray", 0);

    glBindVertexArray(m_bakedVAO);

    // 逐 section 改的 uniform 位置只查一次（Shader::setVec3 每次都会 glGetUniformLocation）
    const GLint baseLoc = glGetUniformLocation(m_bakedShader.programID, "uSectionBase");

    int drawCalls = 0;
    for (Section* sec : sections) {
        if (!sec) continue;
        const BakedGpuMesh& gpu = sec->bakedGpu();
        if (!gpu.valid()) continue;

        // 换顶点/索引缓冲源（VAO 的顶点格式保持不变）
        glBindVertexBuffer(0, gpu.vbo, 0, (GLsizei)sizeof(BakedVertex));
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gpu.ebo);

        // 整个 section 共用一个原点 uniform，而不是把世界坐标写进每个顶点。
        glUniform3f(baseLoc,
            float(sec->getChunkX() * Section::WIDTH),
            float(sec->getSectionY() * Section::HEIGHT),
            float(sec->getChunkZ() * Section::DEPTH));

        glDrawElements(GL_TRIANGLES, (GLsizei)gpu.indexCount, GL_UNSIGNED_INT, nullptr);
        ++drawCalls;
    }

    glBindVertexArray(0);
    return drawCalls;
}

int BlockRenderer::renderBakedDepth(const std::vector<Section*>& sections,
    const glm::mat4& lightSpaceMatrix)
{
    if (sections.empty()) return 0;

    m_bakedDepthShader.use();
    m_bakedDepthShader.setMat4("lightSpaceMatrix", lightSpaceMatrix);

    glBindVertexArray(m_bakedVAO);

    // 逐 section 改的 uniform 位置只查一次（Shader::setVec3 每次都会 glGetUniformLocation）
    const GLint baseLoc = glGetUniformLocation(m_bakedDepthShader.programID, "uSectionBase");

    int drawCalls = 0;
    for (Section* sec : sections) {
        if (!sec) continue;
        const BakedGpuMesh& gpu = sec->bakedGpu();
        if (!gpu.valid()) continue;

        glBindVertexBuffer(0, gpu.vbo, 0, (GLsizei)sizeof(BakedVertex));
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gpu.ebo);
        glUniform3f(baseLoc,
            float(sec->getChunkX() * Section::WIDTH),
            float(sec->getSectionY() * Section::HEIGHT),
            float(sec->getChunkZ() * Section::DEPTH));

        glDrawElements(GL_TRIANGLES, (GLsizei)gpu.indexCount, GL_UNSIGNED_INT, nullptr);
        ++drawCalls;
    }

    glBindVertexArray(0);
    return drawCalls;
}
#endif // IMC_BAKED_SECTION_MESH

void BlockRenderer::createFaceVertices() {
    // 创建一个单位正方形的面（+Z方向，即正面）
    // 顶点位置：正方形的4个角
    // 法线：+Z方向
    // 纹理坐标：从(0,0)到(1,1)

    m_vertices.clear();
    m_indices.clear();

    // 定义4个顶点（一个正方形）
    FaceVertex vertices[4] = {
        // 左下角
        {glm::vec3(-0.5f, -0.5f, 0.0f),  // 位置
        glm::vec3(0.0f, 0.0f, 1.0f),    // 法线（+Z方向）
        glm::vec2(0.0f, 1.0f)},         // 纹理坐标

        // 右下角
        {glm::vec3(0.5f, -0.5f, 0.0f),
        glm::vec3(0.0f, 0.0f, 1.0f),
        glm::vec2(1.0f, 1.0f)},

        // 右上角
        {glm::vec3(0.5f, 0.5f,0.0f),
        glm::vec3(0.0f, 0.0f, 1.0f),
        glm::vec2(1.0f, 0.0f)},

        // 左上角
        {glm::vec3(-0.5f, 0.5f, 0.0f),
        glm::vec3(0.0f, 0.0f, 1.0f),
        glm::vec2(0.0f, 0.0f)}
    };

    // 复制到成员变量
    m_vertices.assign(vertices, vertices + 4);

    // 定义索引（2个三角形，构成一个正方形）
    unsigned int indices[6] = {
        0, 1, 2,  // 第一个三角形
        0, 2, 3   // 第二个三角形
    };

    m_indices.assign(indices, indices + 6);
}



// RenderSystem实现
GlRenderSystem::GlRenderSystem(int screenWidth, int screenHeight)
    : m_screenWidth(screenWidth)
    , m_screenHeight(screenHeight)
    , m_gBuffer(0)
    , m_screenQuadVAO(0)
    , m_screenQuadVBO(0)
    , m_lightDirection(glm::normalize(glm::vec3(0.5f, 1.0f, 0.3f)))
    , m_lightColor(glm::vec3(1.0f, 0.95f, 0.9f))
    , m_lightIntensity(1.0f)
    , m_ambientColor(glm::vec3(0.1f, 0.1f, 0.1f))
    , m_drawCalls(0)
    , m_totalInstances(0) {
}

GlRenderSystem::~GlRenderSystem() {
    m_uiRenderer.shutdown();
    m_chunkRenderer.shutdown();
#if IMC_SHADOW_VSM
#if IMC_TEST_HARNESS
    if (m_testLights) m_testLights->shutdown();
    m_testLights.reset();
#endif
    if (m_vsm) m_vsm->shutdown();
    m_vsm.reset();
#endif
    destroyGBuffer();
    destroyTAATargets();
    destroyShadowVisTargets();
    destroyAoAccumTargets();
    destroyShadowMapTargets();
    if (m_blueNoiseTex) glDeleteTextures(1, &m_blueNoiseTex);

    if (m_screenQuadVAO) glDeleteVertexArrays(1, &m_screenQuadVAO);
    if (m_screenQuadVBO) glDeleteBuffers(1, &m_screenQuadVBO);

    for (auto& [name, tex] : m_skinTextures) {
        if (tex) glDeleteTextures(1, &tex);
    }
    m_skinTextures.clear();

    for (GLuint tex : m_blockIconTextures) {
        if (tex) glDeleteTextures(1, &tex);
    }
    m_blockIconTextures.clear();
}

bool GlRenderSystem::initialize() {
    // 挤出物品模型缓存清空：VAO 不跨 GL 上下文共享，新窗口需在新上下文按需重建
    ItemModelCache::instance().clear();

    // 初始化方块渲染器
    if (!m_blockRenderer.initialize()) {
        std::cerr << "Failed to initialize BlockRenderer!" << std::endl;
        return false;
    }
    // 从 TextureMgr 获取纹理数组并设置给 BlockRenderer
    auto texMgr = TextureMgr::GetInstance();
    m_blockTextureArray = texMgr->GetTextureArray();
    m_blockRenderer.setTextureArray(m_blockTextureArray);
    // 上传"端面纹理层"查表给 g_buffer shader（带轴方块如原木横躺时朝向主轴的两面用它）。
    // 仅需上传一次：BlockFaceType 已在 World::run 启动早期调用 init_type_map 填好。
    m_blockRenderer.uploadEndLayerLookup();


    // 初始化边框渲染器
    if (!m_outlineRenderer.initialize()) {
        std::cerr << "Failed to initialize BlockOutlineRenderer!" << std::endl;
        return false;
    }

    // 初始化UI系统
    initUI();

    // 初始化粒子管理器
    if (!m_particleManager.initialize()) {
        std::cerr << "Failed to initialize ParticleManager!" << std::endl;
        return false;
    }

    // 远程玩家模型（共享几何体，不同皮肤可后续扩展）
    m_remotePlayerModel.initialize();
    m_remotePlayerRenderer.initialize(m_remotePlayerModel, "assets/model/player/wide/steve.png");

    // 初始化皮肤管理器并预加载所有皮肤纹理
    SkinManager::instance().init("assets/model/player/wide");
    loadAllSkinTextures();

    // 配置边框
    BlockOutlineRenderer::OutlineConfig outlineConfig;
    outlineConfig.color = glm::vec3(0.0f, 0.0f, 0.0f);  // 黑色边框
    outlineConfig.lineWidth = 4.0f;
    outlineConfig.pulseSpeed = 3.0f;
    outlineConfig.pulseIntensity = 0.15f;
    outlineConfig.enablePulse = true;
    // 启用硬件深度测试（GL_LEQUAL），让被前景方块挡住的边自动剔除。
    // outlineScale 必须保持 1.0 与方块表面共面，否则放大后线段浮在表面前方，
    // LEQUAL 会让 12 条边全部通过测试（背面也画出来）。
    outlineConfig.depthTest = true;
    outlineConfig.outlineScale = 1.0f;
    m_outlineRenderer.setConfig(outlineConfig);


    // 创建G-Buffer
    if (!createGBuffer()) {
        std::cerr << "Failed to create G-Buffer!" << std::endl;
        return false;
    }

    // 创建全屏四边形
    createScreenQuad();

    m_deferredLightingShader.use();
    m_deferredLightingShader.setInt("gDepth", 0);     // 深度纹理（重建世界空间位置）
    m_deferredLightingShader.setInt("gNormal", 1);
    m_deferredLightingShader.setInt("gAlbedo", 2);
    m_deferredLightingShader.setInt("gProperties", 3);
    m_deferredLightingShader.setInt("aoTex", 4);
    m_deferredLightingShader.setInt("shadowVisibility", 5);

    // Sample kernel
    std::uniform_real_distribution<GLfloat> randomFloats(0.0, 1.0);
    std::default_random_engine generator;
    ssaoKernel.clear();
    for (GLuint i = 0; i < 64; ++i) {
        glm::vec3 sample;
        // 在半球内生成随机方向（z >= 0）
        do {
            sample = glm::vec3(randomFloats(generator) * 2.0f - 1.0f,
                randomFloats(generator) * 2.0f - 1.0f,
                randomFloats(generator));  // z在[0,1]
        } while (glm::length(sample) > 1.0f);  // 保证在单位半球内
        sample = glm::normalize(sample);
        sample *= randomFloats(generator);     // 随机距离 [0,1]

        // 按索引缩放，使采样点更集中在中心
        float scale = (float)i / 64.0f;
        scale = 0.1f + scale * scale * 0.9f;   // 从0.1线性增加到1.0
        sample *= scale;

        ssaoKernel.push_back(sample);
    }

    // Noise texture 4x4：与下面的 4x4 box blur 周期严格匹配，
    // 确保 blur 能在一个 tile 内把所有方向的随机旋转都平均到，完全消除条纹/三角图案
    std::vector<glm::vec3> ssaoNoise;
    for (GLuint i = 0; i < 16; i++)  // 4x4 = 16 samples
    {
        glm::vec3 noise(randomFloats(generator) * 2.0 - 1.0, randomFloats(generator) * 2.0 - 1.0, 0.0f);
        ssaoNoise.push_back(noise);
    }
    glGenTextures(1, &m_noiseTexture);
    glBindTexture(GL_TEXTURE_2D, m_noiseTexture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB16F, 4, 4, 0, GL_RGB, GL_FLOAT, &ssaoNoise[0]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    m_hbaoShader.use();
    m_hbaoShader.setInt("gDepth", 0);          // 深度纹理（重建视图空间位置）
    m_hbaoShader.setInt("gNormal", 1);
    m_hbaoShader.setInt("texNoise", 2);
    m_hbaoShader.setVec2("screenSize", glm::vec2(m_screenWidth, m_screenHeight));

    m_hbaoBlurShader.use();
    m_hbaoBlurShader.setInt("aoInput", 0);
    std::cout << "GlRenderSystem initialized successfully!" << std::endl;



    // 配置 CSM 级联阴影深度贴图（阶段 3：深度纹理数组 + 逐级联渲染）
    if (!createShadowMapTargets()) {
        std::cerr << "Failed to create CSM shadow targets!" << std::endl;
        return false;
    }



    // 创建光照FBO
    if (!createLightingFBO()) {
        std::cerr << "Failed to create lighting FBO!" << std::endl;
        return false;
    }

    // 创建合成FBO
    if (!createCompositeFBO()) {
        std::cerr << "Failed to create composite FBO!" << std::endl;
        return false;
    }

    // 创建 TAA 历史缓冲
    if (!createTAATargets()) {
        std::cerr << "Failed to create TAA targets!" << std::endl;
        return false;
    }

    // 程序生成蓝噪声纹理（阴影 PCSS 抖动源）
    createBlueNoiseTexture();

    // 创建阴影可见度 + 时域累积缓冲
    if (!createShadowVisTargets()) {
        std::cerr << "Failed to create shadow visibility targets!" << std::endl;
        return false;
    }

    // 创建 AO 时域累积缓冲
    if (!createAoAccumTargets()) {
        std::cerr << "Failed to create AO accum targets!" << std::endl;
        return false;
    }
    // 时间比例 / 初始世界时间从 RuntimeConfig 取（运行时可被 o/p、昼夜按键覆盖）
    m_timeScale = RuntimeConfig::get().timeScale;
    m_worldTimeHours = glm::mod(RuntimeConfig::get().startTimeHours, 24.0f);
    if (m_worldTimeHours < 0.0f) m_worldTimeHours += 24.0f;

    // TAA shader 纹理单元绑定（固定）
    m_taaShader.use();
    m_taaShader.setInt("currColor", 0);
    m_taaShader.setInt("history", 1);
    m_taaShader.setInt("depthTex", 2);
    m_taaShader.setVec2("screenSize", glm::vec2(m_screenWidth, m_screenHeight));

    // 方块物品立方体：缓存清空（VAO 不跨上下文）+ 生成等距 UI 图标
    BlockItemModelCache::instance().clear();
    generateBlockIcons();

#if IMC_SHADOW_VSM
#if IMC_TEST_HARNESS
    // ---- VSM 移植 M0：测试台初始化 ----
    // 程序化球体 VAO + 自发光/ gizmo 着色器；默认发光球在首帧按相机朝向摆放。
    m_testLights = std::make_unique<TestLightScene>();
    if (!m_testLights->initialize()) {
        std::cerr << "Failed to initialize TestLightScene!" << std::endl;
        return false;
    }
    // DebugUI 面板上下文：RuntimeConfig（就地改参数）+ 测试实体场景
    m_shadowDebugCtx.runtime = &RuntimeConfig::getMutable();
    m_shadowDebugCtx.testLights = m_testLights.get();
#endif

    // M1：单层方向光 VSM（资源在首次 render 时按 RuntimeConfig 创建/重建）
    m_vsm = std::make_unique<VirtualShadowMap>();
    if (!m_vsm->initialize()) {
        std::cerr << "Failed to initialize VirtualShadowMap!" << std::endl;
        return false;
    }
#endif

    return true;
}

// 为每个方块物品离屏渲染一张等距立方体图标（UI 用），回填 guiIconTexture。
void GlRenderSystem::generateBlockIcons() {
    if (m_blockTextureArray == 0) return;

    const int ICON = 96; // 图标纹理边长（像素）

    // 离屏 FBO：颜色纹理（每个物品各一张）+ 共享深度 renderbuffer
    GLuint fbo = 0, depthRbo = 0;
    glGenFramebuffers(1, &fbo);
    glGenRenderbuffers(1, &depthRbo);
    glBindRenderbuffer(GL_RENDERBUFFER, depthRbo);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, ICON, ICON);

    // 等距投影 + 视图：正交，稍微旋转让顶面 + 两个侧面可见（MC GUI 风格）
    // 注意：FBO 原点在左下，而 UI 采样图标时按「纹理 row0 = 顶部」，两者 Y 相反。
    // 故这里把 ortho 的上下边对调（top/bottom 交换）令渲染结果竖直翻转，抵消差异，
    // 使背包里的方块图标正立。
    glm::mat4 proj = glm::ortho(-0.72f, 0.72f, 0.72f, -0.72f, -4.0f, 4.0f);
    glm::mat4 view(1.0f);
    glm::mat4 rot = glm::rotate(glm::mat4(1.0f), glm::radians(30.0f), glm::vec3(1, 0, 0))
                  * glm::rotate(glm::mat4(1.0f), glm::radians(-45.0f), glm::vec3(0, 1, 0));
    glm::vec3 iconLightDir = glm::normalize(glm::vec3(-0.4f, -0.9f, -0.3f));

    // 保存并设置 GL 状态
    GLint prevFbo = 0, prevViewport[4];
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    glGetIntegerv(GL_VIEWPORT, prevViewport);

    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, ICON, ICON);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depthRbo);

    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE); // 立方体两面写入，避免绕序问题

    m_blockItemShader.use();
    m_blockItemShader.setMat4("projection", proj);
    m_blockItemShader.setMat4("view", view);
    m_blockItemShader.setMat4("model", rot);
    m_blockItemShader.setVec3("lightDir", iconLightDir);
    m_blockItemShader.setInt("blockTextures", 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_blockTextureArray);

    ItemRegistry::instance().forEachMutable([&](ItemDefinition& def) {
        if (!def.isBlockItem() || !BlockItemModel::hasValidTextures(def.blockType)) return;
        const BlockItemModel* cube = BlockItemModelCache::instance().get(def.blockType);
        if (!cube) return;

        GLuint tex = 0;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ICON, ICON, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);

        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D_ARRAY, m_blockTextureArray);
        cube->draw();

        def.guiIconTexture = TextureHandle{ tex };
        m_blockIconTextures.push_back(tex);
    });

    // 还原
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prevFbo);
    glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
    glEnable(GL_CULL_FACE);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);

    glDeleteRenderbuffers(1, &depthRbo);
    glDeleteFramebuffers(1, &fbo);
}


// 添加新的initUI方法
void GlRenderSystem::initUI() {
    m_uiManager.initialize(m_screenWidth, m_screenHeight);
    m_uiRenderer.initialize();

    // 加载UI纹理（如果尚未加载）
    auto texMgr = TextureMgr::GetInstance();
    // 物品栏纹理
    if (texMgr->GetTexture2D("hotbar_selection") == 0) {
        texMgr->LoadTexture2DManual("hotbar_selection", "UI/hotbar_selection.png", false);
    }
    if (texMgr->GetTexture2D("hotbar_offhand_left") == 0) {
        texMgr->LoadTexture2DManual("hotbar_offhand_left", "UI/hotbar_offhand_left.png", false);
    }
    if (texMgr->GetTexture2D("hotbar_offhand_right") == 0) {
        texMgr->LoadTexture2DManual("hotbar_offhand_right", "UI/hotbar_offhand_right.png", false);
    }
    if (texMgr->GetTexture2D("inventory") == 0) {
        texMgr->LoadTexture2DManual("inventory", "UI/inventory.png", false);
    }
    // 物品图标纹理（示例）- 配置文件已加载，无需手动加载

    // 创建示例UI组件
    createSampleUI();
}

// 创建示例UI组件（可根据需要修改）
void GlRenderSystem::createSampleUI() {
    // 十字准星（不透明）
    auto crosshair = std::make_shared<UIImage>("crosshair");
    crosshair->setSize(40, 40);
    crosshair->setPosition(m_screenWidth * 0.5f, m_screenHeight * 0.5f);
    crosshair->setColor(1.0f, 1.0f, 1.0f, 1.0f);
    crosshair->anchor = glm::vec2(0.5f); // 居中
    crosshair->zIndex = 100; // 最高层级
    // 如果要使用原版原图需: “硬像素对齐 + 最近邻过滤 + 正确 Alpha 混合”，
    crosshair->loadTextureByTextureName("crosshair");


    //// 水平线
    //auto crosshair2 = std::make_shared<UIRect>("crosshair2");
    //crosshair2->setSize(20, 4);
    //crosshair2->setPosition(m_screenWidth * 0.5f, m_screenHeight * 0.5f);
    //crosshair2->setColor(1.0f, 1.0f, 1.0f, 1.0f);
    //crosshair2->anchor = glm::vec2(0.5f);
    //crosshair2->zIndex = 100;

    //// 物品栏（半透明）
    //auto inventory = std::make_shared<UIRect>("inventory");
    //inventory->setSize(400, 80);
    //inventory->setPosition(m_screenWidth * 0.5f, 50);
    //inventory->setColor(0.1f, 0.1f, 0.1f, 0.7f); // 半透明黑色
    //inventory->borderRadius = 10.0f;
    //inventory->anchor = glm::vec2(0.5f, 0.0f); // 底部居中
    //inventory->zIndex = 50;

    // 添加UI组件
    m_uiManager.addComponent(crosshair);

    // 注：hotbar 由 Player::initialize 创建并按 m_inventory 同步（同 id "hotbar"），
    // 这里不再创建示例 hotbar，避免重复与数据不一致。
}
// 添加UI渲染方法
void GlRenderSystem::renderUI() {
    //static float uiTime = 0.0f;
    //uiTime += 0.016f; // 假设60FPS

    // 更新UI
    m_uiManager.update(0.016f);

    // 渲染UI（由渲染侧 UIRenderer 遍历组件树发出 GL 绘制）
    m_uiRenderer.render(m_uiManager, m_screenWidth, m_screenHeight);
}

void GlRenderSystem::onFramebufferResize(int width, int height) {
    render::gl::setViewport(0, 0, width, height);
}


// 添加屏幕尺寸设置方法
void GlRenderSystem::setScreenSize(int width, int height) {
    m_screenWidth = width;
    m_screenHeight = height;

    // 通知UI管理器屏幕尺寸变化
    m_uiManager.onScreenResize(width, height);
}


void GlRenderSystem::move_DirLight(float deltaTime)
{
    // 世界时间推进：m_sunMoving 时按"现实秒 → 游戏小时"的比例累加。比例可负（时间倒流）。
    // 用 0-24 浮点表示世界时间，wrap 到 [0,24)。
    // 客户端(externallyDriven)时间由网络设入，本地不推进（否则会与服务端叠加漂移）。
    if (m_sunMoving && !m_timeExternallyDriven) {
        m_worldTimeHours += m_timeScale * deltaTime;
        m_worldTimeHours = glm::mod(m_worldTimeHours, 24.0f);
        if (m_worldTimeHours < 0.0f) m_worldTimeHours += 24.0f;  // glm::mod 对负数已规范，这里双保险
    }
    // 世界时间 → 太阳角度：12 点太阳最高(angle=π/2)、6/18 点在地平线、0 点最低。
    // angle = (h/24)*2π - π/2，与 lightPos.y = R*sin(angle) 对齐。
    const float TWO_PI = 6.2831853f;
    float angle = (m_worldTimeHours / 24.0f) * TWO_PI - TWO_PI * 0.25f;

    const float R = 100.0f;
    // 在 YZ 平面旋转，X 固定 —— 形成东升西落的日照弧线
    lightPos.x = 30.0f;                 // 固定非零 X 分量，避免 lookAt 退化
    lightPos.y = R * sin(angle);
    lightPos.z = R * cos(angle);
    lightDir = glm::normalize(glm::vec3(0.0f) - lightPos);

    // 高度角的正弦（>0 为白天，<0 为夜晚）
    float sinElev = sin(angle);
    // 地平线附近 ±0.1 弧度（约 ±5.7°）平滑过渡
    m_sunIntensity = glm::smoothstep(-0.05f, 0.1f, sinElev);

    // 色温：太阳越靠近地平线越暖
    // sinElev ∈ [0.0, 0.35] → 暖色从 1 过渡到 0；更高时保持冷白
    m_sunWarmth = 1.0f - glm::smoothstep(0.05f, 0.35f, sinElev);
    // 冷白（中午）到暖橙（日出/日落）
    glm::vec3 coolWhite(1.00f, 0.97f, 0.92f);
    glm::vec3 warmOrange(1.00f, 0.55f, 0.25f);
    m_sunDiffuseColor = glm::mix(coolWhite, warmOrange, m_sunWarmth);
}


bool GlRenderSystem::createGBuffer() {
    glGenFramebuffers(1, &m_gBuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, m_gBuffer);

    // 位置缓冲区
    glGenTextures(1, &m_gPosition);
    glBindTexture(GL_TEXTURE_2D, m_gPosition);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, m_screenWidth, m_screenHeight,
        0, GL_RGBA, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_gPosition, 0);

    // 法线缓冲区
    glGenTextures(1, &m_gNormal);
    glBindTexture(GL_TEXTURE_2D, m_gNormal);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, m_screenWidth, m_screenHeight,
        0, GL_RGBA, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, m_gNormal, 0);

    // 反照率缓冲区
    glGenTextures(1, &m_gAlbedo);
    glBindTexture(GL_TEXTURE_2D, m_gAlbedo);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, m_screenWidth, m_screenHeight,
        0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_2D, m_gAlbedo, 0);

    // 属性缓冲区
    glGenTextures(1, &m_gProperties);
    glBindTexture(GL_TEXTURE_2D, m_gProperties);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, m_screenWidth, m_screenHeight,
        0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT3, GL_TEXTURE_2D, m_gProperties, 0);

    // 告诉OpenGL我们要绘制到哪些颜色附件
    GLuint attachments[4] = {
        GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1,
        GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3
    };
    glDrawBuffers(4, attachments);

    // 创建深度纹理
    glGenTextures(1, &m_depthTexture);
    glBindTexture(GL_TEXTURE_2D, m_depthTexture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, m_screenWidth, m_screenHeight,
        0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, m_depthTexture, 0);

    // 检查FBO是否完整
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        std::cerr << "Framebuffer not complete!" << std::endl;
        return false;
    }

    // Also create framebuffer to hold HBAO processing stage
    glGenFramebuffers(1, &m_hbaoFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_hbaoFBO);
    // - HBAO color buffer
    glGenTextures(1, &m_hbaoColorBuffer);
    glBindTexture(GL_TEXTURE_2D, m_hbaoColorBuffer);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R16F, m_screenWidth, m_screenHeight, 0, GL_RED, GL_FLOAT, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_hbaoColorBuffer, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        std::cout << "HBAO Framebuffer not complete!" << std::endl;

    // - and blur stage
    glGenFramebuffers(1, &m_hbaoBlurFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_hbaoBlurFBO);
    glGenTextures(1, &m_hbaoColorBufferBlur);
    glBindTexture(GL_TEXTURE_2D, m_hbaoColorBufferBlur);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R16F, m_screenWidth, m_screenHeight, 0, GL_RED, GL_FLOAT, nullptr);    
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_hbaoColorBufferBlur, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        std::cout << "HBAO Blur Framebuffer not complete!" << std::endl;


    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}

void GlRenderSystem::destroyGBuffer() {
    if (m_gBuffer) glDeleteFramebuffers(1, &m_gBuffer);
    if (m_depthTexture) glDeleteTextures(1, &m_depthTexture);

    if (m_gPosition) glDeleteTextures(1, &m_gPosition);
    if (m_gNormal) glDeleteTextures(1, &m_gNormal);
    if (m_gAlbedo) glDeleteTextures(1, &m_gAlbedo);
    if (m_gProperties) glDeleteTextures(1, &m_gProperties);

    m_gBuffer = 0;
}

bool GlRenderSystem::createLightingFBO() {
    glGenFramebuffers(1, &m_lightingFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_lightingFBO);

    glGenTextures(1, &m_lightingColorTexture);
    glBindTexture(GL_TEXTURE_2D, m_lightingColorTexture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, m_screenWidth, m_screenHeight,
        0, GL_RGBA, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_lightingColorTexture, 0);

    GLuint attachments[1] = { GL_COLOR_ATTACHMENT0 };
    glDrawBuffers(1, attachments);

    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        std::cerr << "Lighting FBO not complete!" << std::endl;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}

bool GlRenderSystem::createCompositeFBO() {
    glGenFramebuffers(1, &m_compositeFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_compositeFBO);

    // 颜色纹理（与光照纹理格式一致）
    glGenTextures(1, &m_compositeColor);
    glBindTexture(GL_TEXTURE_2D, m_compositeColor);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, m_screenWidth, m_screenHeight,
        0, GL_RGBA, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_compositeColor, 0);

    // 共享 G-Buffer 的深度纹理，避免 blit 深度的兼容性问题
    // m_depthTexture 在 createGBuffer() 中已创建，这里直接附加到 compositeFBO
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, m_depthTexture, 0);

    GLuint attachments[1] = { GL_COLOR_ATTACHMENT0 };
    glDrawBuffers(1, attachments);

    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        std::cerr << "Composite FBO not complete!" << std::endl;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}

void GlRenderSystem::destroyCompositeFBO() {
    if (m_compositeFBO) glDeleteFramebuffers(1, &m_compositeFBO);
    if (m_compositeColor) glDeleteTextures(1, &m_compositeColor);
    // 注意：不删除深度纹理，它是 G-Buffer 的 m_depthTexture，由 destroyGBuffer() 管理
    m_compositeFBO = 0;
    m_compositeColor = 0;
    m_compositeDepth = 0;
}

// TAA 历史 ping-pong：两张 RGBA16F 全屏纹理 + 各自 FBO。
bool GlRenderSystem::createTAATargets() {
    for (int i = 0; i < 2; ++i) {
        glGenFramebuffers(1, &m_taaFBO[i]);
        glBindFramebuffer(GL_FRAMEBUFFER, m_taaFBO[i]);

        glGenTextures(1, &m_taaHistory[i]);
        glBindTexture(GL_TEXTURE_2D, m_taaHistory[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, m_screenWidth, m_screenHeight,
            0, GL_RGBA, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_taaHistory[i], 0);

        GLuint attachments[1] = { GL_COLOR_ATTACHMENT0 };
        glDrawBuffers(1, attachments);

        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            std::cerr << "TAA FBO " << i << " not complete!" << std::endl;
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            return false;
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    m_taaHistoryValid = false;
    return true;
}

void GlRenderSystem::destroyTAATargets() {
    for (int i = 0; i < 2; ++i) {
        if (m_taaFBO[i]) glDeleteFramebuffers(1, &m_taaFBO[i]);
        if (m_taaHistory[i]) glDeleteTextures(1, &m_taaHistory[i]);
        m_taaFBO[i] = 0;
        m_taaHistory[i] = 0;
    }
    m_taaHistoryValid = false;
}

// 阴影可见度（单帧）+ 时域累积 ping-pong 缓冲。全部 R8 单通道（可见度 [0,1]）。
bool GlRenderSystem::createShadowVisTargets() {
    // 当前帧单帧可见度
    glGenFramebuffers(1, &m_shadowVisFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_shadowVisFBO);
    glGenTextures(1, &m_shadowVisCurr);
    glBindTexture(GL_TEXTURE_2D, m_shadowVisCurr);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, m_screenWidth, m_screenHeight, 0, GL_RED, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_shadowVisCurr, 0);
    { GLuint a[1] = { GL_COLOR_ATTACHMENT0 }; glDrawBuffers(1, a); }
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        std::cerr << "Shadow visibility FBO not complete!" << std::endl;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return false;
    }

    // VSM 半分辨率可见度目标：PCSS 每像素 8 blocker + 8 bilinear filter 次池采样，
    // 是全屏 pass 里最重的一段。半分辨率（宽高各 1/2）把像素填充降到 1/4，
    // 之后用硬件双线性 blit 放大回全分辨率 m_shadowVisCurr，下游完全无感。
    // 软阴影可见度本身是低频信号，半分辨率 + 双线性放大的画质损失可忽略。
    {
        // 加括号防止 windows.h 的 max 宏展开：std::max 会被当成 std::(...)。
        const int halfW = (std::max)(1, m_screenWidth / 2);
        const int halfH = (std::max)(1, m_screenHeight / 2);
        glGenFramebuffers(1, &m_vsmVisHalfFBO);
        glBindFramebuffer(GL_FRAMEBUFFER, m_vsmVisHalfFBO);
        glGenTextures(1, &m_vsmVisHalfTex);
        glBindTexture(GL_TEXTURE_2D, m_vsmVisHalfTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, halfW, halfH, 0, GL_RED, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_vsmVisHalfTex, 0);
        GLuint a[1] = { GL_COLOR_ATTACHMENT0 }; glDrawBuffers(1, a);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            std::cerr << "VSM half-res visibility FBO not complete!" << std::endl;
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            return false;
        }
    }

    // 累积 ping-pong
    for (int i = 0; i < 2; ++i) {
        glGenFramebuffers(1, &m_shadowAccumFBO[i]);
        glBindFramebuffer(GL_FRAMEBUFFER, m_shadowAccumFBO[i]);
        glGenTextures(1, &m_shadowAccum[i]);
        glBindTexture(GL_TEXTURE_2D, m_shadowAccum[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, m_screenWidth, m_screenHeight, 0, GL_RED, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_shadowAccum[i], 0);
        GLuint a[1] = { GL_COLOR_ATTACHMENT0 }; glDrawBuffers(1, a);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            std::cerr << "Shadow accum FBO " << i << " not complete!" << std::endl;
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            return false;
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    m_shadowAccumValid = false;
    return true;
}

void GlRenderSystem::destroyShadowVisTargets() {
    if (m_shadowVisFBO) glDeleteFramebuffers(1, &m_shadowVisFBO);
    if (m_shadowVisCurr) glDeleteTextures(1, &m_shadowVisCurr);
    m_shadowVisFBO = 0; m_shadowVisCurr = 0;
    for (int i = 0; i < 2; ++i) {
        if (m_shadowAccumFBO[i]) glDeleteFramebuffers(1, &m_shadowAccumFBO[i]);
        if (m_shadowAccum[i]) glDeleteTextures(1, &m_shadowAccum[i]);
        m_shadowAccumFBO[i] = 0; m_shadowAccum[i] = 0;
    }
    m_shadowAccumValid = false;
}

// AO 时域累积 ping-pong 缓冲（R16F，与 HBAO buffer 同格式）。
bool GlRenderSystem::createAoAccumTargets() {
    for (int i = 0; i < 2; ++i) {
        glGenFramebuffers(1, &m_aoAccumFBO[i]);
        glBindFramebuffer(GL_FRAMEBUFFER, m_aoAccumFBO[i]);
        glGenTextures(1, &m_aoAccum[i]);
        glBindTexture(GL_TEXTURE_2D, m_aoAccum[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R16F, m_screenWidth, m_screenHeight, 0, GL_RED, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_aoAccum[i], 0);
        GLuint a[1] = { GL_COLOR_ATTACHMENT0 }; glDrawBuffers(1, a);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            std::cerr << "AO accum FBO " << i << " not complete!" << std::endl;
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            return false;
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    m_aoAccumValid = false;
    return true;
}

void GlRenderSystem::destroyAoAccumTargets() {
    for (int i = 0; i < 2; ++i) {
        if (m_aoAccumFBO[i]) glDeleteFramebuffers(1, &m_aoAccumFBO[i]);
        if (m_aoAccum[i]) glDeleteTextures(1, &m_aoAccum[i]);
        m_aoAccumFBO[i] = 0; m_aoAccum[i] = 0;
    }
    m_aoAccumValid = false;
}

// CSM 阴影深度纹理数组（每级联一个 layer）+ 单 FBO（渲染时逐级联重附 layer）。
// 纹理参数与阶段 2 单张 shadow map 完全一致（GL_LINEAR + CLAMP_TO_BORDER + border=1.0 +
// COMPARE_MODE=GL_NONE），原因见下方逐条注释，与单张时相同。
bool GlRenderSystem::createShadowMapTargets() {
    const RuntimeConfig& rc = RuntimeConfig::get();
    // 实际级联数受编译期上限约束（shader 数组 uniform / 缓存数组定长）
    m_csmSize = (rc.csmShadowSize > 0) ? rc.csmShadowSize : CSM_SHADOW_SIZE;

    glGenTextures(1, &m_csmDepth);
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_csmDepth);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_DEPTH_COMPONENT32F,
        m_csmSize, m_csmSize, CASCADE_COUNT,
        0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
    // 必须 GL_LINEAR：PCSS 半影连续过渡依赖深度图亚纹素插值（详见阶段 2 单张时的同款注释）。
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
    // 显式关闭比较模式：texture(shadowMap, ...).r 返回插值后的原始深度而非比较结果
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_COMPARE_MODE, GL_NONE);
    // 边界深度=1.0（最远）：级联框外 receiver 采到"无遮挡"，不产生假阴影
    float borderColor[] = { 1.0f, 1.0f, 1.0f, 1.0f };
    glTexParameterfv(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_BORDER_COLOR, borderColor);

    // 单 FBO，无颜色附件；渲染时逐级联 glFramebufferTextureLayer 切 layer
    glGenFramebuffers(1, &m_csmFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_csmFBO);
    glDrawBuffer(GL_NONE);
    glReadBuffer(GL_NONE);
    // 先附 layer 0 做一次完整性检查
    glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, m_csmDepth, 0, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        std::cout << "ERROR::FRAMEBUFFER::m_csmFBO is not complete!" << std::endl;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    return true;
}

void GlRenderSystem::destroyShadowMapTargets() {
    if (m_csmFBO) glDeleteFramebuffers(1, &m_csmFBO);
    if (m_csmDepth) glDeleteTextures(1, &m_csmDepth);
    m_csmFBO = 0;
    m_csmDepth = 0;
}

// 程序生成 tileable 蓝噪声纹理（void-and-cluster 算法，Ulichney 1993）。
// 输出每像素一个 [0,1] 的 rank/256，能量谱呈高频（蓝噪声）。供阴影 PCSS 抖动用：
// 配合"帧序号驱动的黄金角旋转"，让每帧采样方向去相关，TAA 跨帧累积成干净结果。
void GlRenderSystem::createBlueNoiseTexture() {
    const int N = m_blueNoiseSize;       // 64
    const int total = N * N;
    const float sigma = 1.9f;            // 高斯能量核标准差
    const float twoSigma2 = 2.0f * sigma * sigma;

    // 预计算环形（toroidal）距离的高斯权重 LUT，半径取 ~3σ
    const int R = 6;
    std::vector<float> gauss((2 * R + 1) * (2 * R + 1));
    for (int dy = -R; dy <= R; ++dy)
        for (int dx = -R; dx <= R; ++dx)
            gauss[(dy + R) * (2 * R + 1) + (dx + R)] =
                std::exp(-float(dx * dx + dy * dy) / twoSigma2);

    std::vector<float> energy(total, 0.0f);     // 当前能量场
    std::vector<unsigned char> binary(total, 0); // 当前二值图（1=有点）
    std::vector<int> rank(total, 0);

    auto idx = [N](int x, int y) {
        x = (x % N + N) % N;  y = (y % N + N) % N;
        return y * N + x;
    };
    // 在 (px,py) 处增/删一个点，环形地更新能量场
    auto splat = [&](int px, int py, float sign) {
        for (int dy = -R; dy <= R; ++dy)
            for (int dx = -R; dx <= R; ++dx)
                energy[idx(px + dx, py + dy)] += sign * gauss[(dy + R) * (2 * R + 1) + (dx + R)];
    };

    std::default_random_engine rng(12345u);
    std::uniform_int_distribution<int> pick(0, total - 1);

    // 初始：随机撒约 1/10 的点作为初始二值图
    const int initialPoints = total / 10;
    int placed = 0;
    while (placed < initialPoints) {
        int p = pick(rng);
        if (!binary[p]) { binary[p] = 1; splat(p % N, p / N, +1.0f); ++placed; }
    }

    // 阶段 1：反复把"最紧簇"的点移到"最大空洞"，直到稳定（去相关初始分布）
    for (int iter = 0; iter < total * 4; ++iter) {
        // 最紧簇：二值=1 中能量最大者
        int tight = -1; float emax = -1e30f;
        for (int i = 0; i < total; ++i)
            if (binary[i] && energy[i] > emax) { emax = energy[i]; tight = i; }
        binary[tight] = 0; splat(tight % N, tight / N, -1.0f);
        // 最大空洞：二值=0 中能量最小者
        int vd = -1; float emin = 1e30f;
        for (int i = 0; i < total; ++i)
            if (!binary[i] && energy[i] < emin) { emin = energy[i]; vd = i; }
        binary[vd] = 1; splat(vd % N, vd / N, +1.0f);
        if (vd == tight) break; // 稳定
    }

    // 阶段 2：保存初始二值图副本，给前 initialPoints 个点逆向赋 rank
    std::vector<unsigned char> initialBinary = binary;
    std::vector<float> energyCopy = energy;
    int rankCounter = initialPoints - 1;
    for (int k = 0; k < initialPoints; ++k) {
        int tight = -1; float emax = -1e30f;
        for (int i = 0; i < total; ++i)
            if (binary[i] && energy[i] > emax) { emax = energy[i]; tight = i; }
        rank[tight] = rankCounter--;
        binary[tight] = 0; splat(tight % N, tight / N, -1.0f);
    }

    // 阶段 3：从初始二值图开始，逐个填最大空洞，递增赋 rank
    binary = initialBinary;
    energy = energyCopy;
    for (int k = initialPoints; k < total; ++k) {
        int vd = -1; float emin = 1e30f;
        for (int i = 0; i < total; ++i)
            if (!binary[i] && energy[i] < emin) { emin = energy[i]; vd = i; }
        rank[vd] = k;
        binary[vd] = 1; splat(vd % N, vd / N, +1.0f);
    }

    // rank → [0,1]，写成单通道 8-bit 纹理
    std::vector<unsigned char> pixels(total);
    for (int i = 0; i < total; ++i)
        pixels[i] = (unsigned char)((rank[i] * 255) / (total - 1));

    glGenTextures(1, &m_blueNoiseTex);
    glBindTexture(GL_TEXTURE_2D, m_blueNoiseTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, N, N, 0, GL_RED, GL_UNSIGNED_BYTE, pixels.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glBindTexture(GL_TEXTURE_2D, 0);
}

// Halton 低差异序列：base 进制的 radical inverse
static float haltonRadicalInverse(unsigned i, unsigned base) {
    float f = 1.0f, r = 0.0f;
    while (i > 0) {
        f /= (float)base;
        r += f * (float)(i % base);
        i /= base;
    }
    return r;
}

// Halton(2,3) 亚像素抖动，返回 NDC 单位的偏移。序列长度 8，按帧序号循环。
glm::vec2 GlRenderSystem::haltonJitterNDC(unsigned frameIndex, int w, int h) {
    const unsigned kSeqLen = 8;
    unsigned idx = (frameIndex % kSeqLen) + 1;   // Halton 从 1 开始（0 给 0）
    float jx = haltonRadicalInverse(idx, 2) - 0.5f;   // 像素单位 [-0.5, 0.5]
    float jy = haltonRadicalInverse(idx, 3) - 0.5f;
    // 像素 → NDC：一个像素跨度 = 2/分辨率
    return glm::vec2(jx * 2.0f / (float)w, jy * 2.0f / (float)h);
}

void GlRenderSystem::createScreenQuad() {
    float quadVertices[] = {
        -1.0f,  1.0f,  0.0f, 1.0f,
        -1.0f, -1.0f,  0.0f, 0.0f,
         1.0f, -1.0f,  1.0f, 0.0f,

        -1.0f,  1.0f,  0.0f, 1.0f,
         1.0f, -1.0f,  1.0f, 0.0f,
         1.0f,  1.0f,  1.0f, 1.0f
    };

    glGenVertexArrays(1, &m_screenQuadVAO);
    glGenBuffers(1, &m_screenQuadVBO);

    glBindVertexArray(m_screenQuadVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_screenQuadVBO);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quadVertices), quadVertices, GL_STATIC_DRAW);

    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);

    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)(2 * sizeof(float)));

    glBindVertexArray(0);
}

void GlRenderSystem::render(ChunkManager& chunkManager,
    const glm::mat4& view,
    const glm::mat4& projection,
    std::shared_ptr<Camera> camera,
    float deltaTime,
    Player* player,
    NetManager* netManager,
    DroppedItemManager* droppedItems
) {

    PROFILE_SCOPE("GlRenderSystem::render");
    m_currentTime += deltaTime;

    // 区块 GPU 同步（上传脏 section/光照 + 构建/剔除 draw list）——必须在所有绘制 pass 之前
    { PROFILE_SCOPE("chunkRenderer.sync"); m_chunkRenderer.sync(chunkManager); }

    // 逐帧统计计数
    m_drawCalls = 0;
    m_totalInstances = 0;

    // 时域效果总开关
    const RuntimeConfig& frameCfg = RuntimeConfig::get();
    const bool temporal = !frameCfg.disableTemporalEffects;
    if (temporal != m_temporalEnabledPrev) {
        m_taaHistoryValid    = false;
        m_aoAccumValid       = false;
        m_shadowAccumValid   = false;
        m_temporalEnabledPrev = temporal;
    }
    const bool useTaa = m_taaEnabled && temporal;

    // 更新光源位置（含日出/日落平滑过渡强度 m_sunIntensity）
    move_DirLight(deltaTime);

    // 粒子系统按 active chunk 范围限制采样
    {
        PROFILE_SCOPE("particles.update");
        std::vector<glm::ivec2> activeChunkPositions = chunkManager.getActiveChunkPositions();
        m_particleManager.update(deltaTime, camera, activeChunkPositions);
    }

    // ---- TAA：投影矩阵亚像素抖动 ----
    // jitteredProj 用于所有写入当前帧颜色/深度的几何（G-Buffer + forward），
    // 让每帧采样落在像素内不同位置，多帧累积等效超采样。
    // projection（未抖动）保留给 HBAO（AO 不应吃几何 jitter）与 motion vector 反算。
    glm::mat4 jitteredProj = projection;
    if (useTaa) {
        glm::vec2 jitterNDC = haltonJitterNDC(m_frameIndex, m_screenWidth, m_screenHeight);
        jitteredProj[2][0] += jitterNDC.x;   // 列主序 m[col][row]，平移作用于裁剪空间 xy
        jitteredProj[2][1] += jitterNDC.y;
    }
    const glm::mat4& geoProj = useTaa ? jitteredProj : projection;

    // 几何通道：渲染方块到 G-Buffer（抖动投影）
    { PROFILE_SCOPE("geometryPass"); geometryPass(view, geoProj); }

    // HBAO 通道：位置重建/投影必须用与深度一致的 geoProj（深度由 geoProj 写入）。
    // jitter 是全屏统一的亚像素平移，不会给 AO 引入偏置。
    // 流程：单帧 HBAO（noisy）→ 时域累积（motion vector 重投影，与 TAA 同一套）→ 轻量 blur。
    { PROFILE_SCOPE("hbaoPass"); hbaoPass(view, geoProj); }
    if (temporal) {
        PROFILE_SCOPE("aoAccumulatePass");
        glm::mat4 invViewProj = glm::inverse(projection * view);  // 未抖动，与 TAA 一致
        aoAccumulatePass(invViewProj, m_prevViewProj);
    }
    { PROFILE_SCOPE("hbaoBlurPass"); hbaoBlurPass(temporal); }

    // 阴影映射（CSM 或 VSM，运行时由 shadow_mode 切换）
#if IMC_SHADOW_VSM
    if (RuntimeConfig::get().shadowMode == 1 && m_vsm) {
#if IMC_TEST_HARNESS
        // 面板「Rebuild VSM」→ 下一帧重建页池/页表纹理
        if (m_shadowDebugCtx.vsmRebuildRequested) {
            m_vsm->markDirty();
            m_shadowDebugCtx.vsmRebuildRequested = false;
        }
#endif
        PROFILE_SCOPE("vsmRender");

        // 玩家模型作为动态 caster：收集条目 + 世界 AABB（同序），交给 VSM。
        // 页渲染时只对「本页有投影」的条目回调绘制，而不是每张脏页都画所有人。
        std::vector<ShadowCasterDrawItem> casterItems;
        std::vector<ShadowGeometryChange> dynamicBounds;
        collectPlayerShadowCasters(player, netManager, casterItems, dynamicBounds);
        m_vsm->setExtraShadowCasters(
            [this, items = std::move(casterItems)](const glm::mat4& vp,
                                                   const uint32_t* idx, int count) {
                drawPlayerShadowCasters(vp, items.data(), (int)items.size(), idx, count);
            },
            dynamicBounds);

        m_vsm->render(m_chunkRenderer, m_blockRenderer, camera->Position,
                      view, projection, geoProj, m_depthTexture, m_gNormal,
                      m_screenWidth, m_screenHeight,
                      glm::normalize(lightDir), m_sunIntensity);

#if IMC_TEST_HARNESS
        const VirtualShadowMap::Stats& vs = m_vsm->stats();
        m_shadowDebugCtx.pagesRequested = vs.pagesRequested;
        m_shadowDebugCtx.pagesFrustum   = vs.pagesFrustum;
        m_shadowDebugCtx.pagesReused    = vs.pagesReused;
        m_shadowDebugCtx.pagesAllocated = vs.pagesAllocated;
        m_shadowDebugCtx.pagesEvicted   = vs.pagesEvicted;
        m_shadowDebugCtx.pagesRendered  = vs.pagesRendered;
        m_shadowDebugCtx.poolUsed       = vs.poolUsed;
        m_shadowDebugCtx.overflowPages  = vs.overflowPages;
        m_shadowDebugCtx.drawCalls      = vs.drawCalls;
        m_shadowDebugCtx.cacheHitRate   = vs.cacheHitRate;

        const int levels = m_vsm->levelCount() < IMC_VSM_MAX_LEVELS
                         ? m_vsm->levelCount() : IMC_VSM_MAX_LEVELS;
        m_shadowDebugCtx.vsmLevelCount = levels;
        m_shadowDebugCtx.vsmPagesPerAxis = m_vsm->pagesPerAxis();
        for (int i = 0; i < IMC_VSM_MAX_LEVELS; ++i) {
            if (i < levels) {
                const VirtualShadowMap::Stats& ls = m_vsm->levelStats(i);
                m_shadowDebugCtx.levelRequested[i] = ls.pagesRequested;
                m_shadowDebugCtx.levelReused[i]    = ls.pagesReused;
                m_shadowDebugCtx.levelRendered[i]  = ls.pagesRendered;
            } else {
                m_shadowDebugCtx.levelRequested[i] = 0;
                m_shadowDebugCtx.levelReused[i]    = 0;
                m_shadowDebugCtx.levelRendered[i]  = 0;
            }
        }
#endif
    } else
#endif
    {
        PROFILE_SCOPE("sunShineShadowMap");
        sunShineShadowMap(camera, view, projection, player, netManager);
#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
        // 回到 CSM 时清空 VSM 统计，避免面板显示上一帧的旧值
        m_shadowDebugCtx.pagesRequested = 0;
        m_shadowDebugCtx.pagesFrustum   = 0;
        m_shadowDebugCtx.pagesReused    = 0;
        m_shadowDebugCtx.pagesAllocated = 0;
        m_shadowDebugCtx.pagesEvicted   = 0;
        m_shadowDebugCtx.pagesRendered  = 0;
        m_shadowDebugCtx.poolUsed       = 0;
        m_shadowDebugCtx.overflowPages  = 0;
        m_shadowDebugCtx.drawCalls      = 0;
        m_shadowDebugCtx.cacheHitRate   = 0.0f;
        m_shadowDebugCtx.vsmLevelCount  = 0;
        m_shadowDebugCtx.vsmPagesPerAxis = 0;
        for (int i = 0; i < IMC_VSM_MAX_LEVELS; ++i) {
            m_shadowDebugCtx.levelRequested[i] = 0;
            m_shadowDebugCtx.levelReused[i]    = 0;
            m_shadowDebugCtx.levelRendered[i]  = 0;
        }
#endif
    }

    // 3.5 阴影可见度（单帧 PCSS，按视距选级联）+ 时域累积。
    //     - 可见度 pass 用 geoProj 重建世界位置（与写入 m_depthTexture 的投影一致）。
    //     - 累积 pass 的 motion vector 用未抖动 viewProj（与 TAA 同一套），prevViewProj
    //       是上一帧未抖动 viewProj。光源旋转导致的逐 shadow-texel 翻转在此被跨帧平滑。
    {
        PROFILE_SCOPE("shadowVisibilityPass");
        shadowVisibilityPass(view, geoProj);
    }
    if (temporal) {
        PROFILE_SCOPE("shadowAccumulatePass");
        // 与 TAA 同一套：未抖动 viewProj 的逆做 motion vector（jitter < 1px，误差可忽略）
        glm::mat4 invViewProj = glm::inverse(projection * view);
        shadowAccumulatePass(invViewProj, m_prevViewProj);
    }

    // 4. 光照通道：计算结果到 lightingFBO（读取累积后的阴影可见度）
    //    深度由 geoProj（抖动）写入，故位置重建必须用同一 geoProj 的逆，否则世界坐标有偏移
    { PROFILE_SCOPE("lightingPass"); lightingPass(camera, view, geoProj, temporal); }

    // 5. 将光照颜色复制到合成 FBO
    //    深度无需 blit：compositeFBO 直接共享 G-Buffer 的深度纹理
    glBindFramebuffer(GL_READ_FRAMEBUFFER, m_lightingFBO);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_compositeFBO);
    glBlitFramebuffer(0, 0, m_screenWidth, m_screenHeight,
        0, 0, m_screenWidth, m_screenHeight,
        GL_COLOR_BUFFER_BIT, GL_LINEAR);

    // 6. 绑定合成 FBO，开始正向渲染
    //    此时深度缓冲已包含 G-Buffer 中的场景深度（共享纹理）
    glBindFramebuffer(GL_FRAMEBUFFER, m_compositeFBO);
    glViewport(0, 0, m_screenWidth, m_screenHeight);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);


    // 6.1 渲染模型（不透明，写入深度）
    // 用 geoProj（与 G-Buffer 一致的抖动投影），否则模型与场景投影不匹配
    renderModel(camera, view, geoProj, player);  // 内部已开启深度测试和深度写入
    //renderModel_test(camera, view, projection);

    // 远程玩家模型
    if (netManager) {
        PROFILE_SCOPE("render.remotePlayers");
        renderRemotePlayers(netManager, view, geoProj, camera, deltaTime);
    }

    // 掉落物（挤出模型）
    if (droppedItems) {
        PROFILE_SCOPE("render.droppedItems");
        renderDroppedItems(view, geoProj, droppedItems);
    }

#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
    // 6.1.5 测试实体球体（VSM 移植 M0）：composite FBO 上已有场景深度，
    //       自发光球写深度、点光 gizmo 半透明且不写深度（函数内部严格恢复状态）。
    if (m_testLights) {
        // 默认发光球：首帧摆到玩家前方 6 m、离地 3 m（眼高相对脚底 1.12 m）
        if (!m_testLightDefaultPlaced) {
            m_testLights->placeDefaultLight(camera->Position, camera->Front);
            m_testLightDefaultPlaced = true;
        }
        // 面板「Add」实体的出生点：相机前方 6 m、离地 3 m
        glm::vec3 fwd(camera->Front.x, 0.0f, camera->Front.z);
        if (glm::dot(fwd, fwd) < 1e-6f) fwd = glm::vec3(0.0f, 0.0f, -1.0f);
        fwd = glm::normalize(fwd);
        m_shadowDebugCtx.spawnPos = camera->Position + fwd * 6.0f;
        m_shadowDebugCtx.spawnPos.y = camera->Position.y - 1.12f + 3.0f;

        PROFILE_SCOPE("render.testLights");
        drawTestLights(view, geoProj);
    }
#endif

    // 6.2 渲染粒子（半透明，深度测试开启，深度写入关闭）
    // 确保粒子系统内部已设置 glDepthMask(GL_FALSE)
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    m_particleManager.render(view, geoProj);
    glDisable(GL_BLEND);

    //// 6.3 渲染边框（3D 几何，吃 jitter 才与场景对齐）
    if (m_hasSelectedBlock) {
        renderOutlines(view, geoProj);
    }

    // 7. TAA resolve：对当前帧合成色（含场景+模型+粒子+选中框，不含 UI）做时域累积。
    //    结果写入 m_taaHistory[m_taaCurrIdx]，既是显示源也是下一帧的历史。
    glm::mat4 currViewProj = projection * view;          // 未抖动，用于 motion vector
    if (useTaa) {
        glm::mat4 invViewProj = glm::inverse(currViewProj);
        { PROFILE_SCOPE("taaResolvePass"); taaResolvePass(invViewProj, m_prevViewProj); }

        // 8. 把 TAA 结果复制到默认帧缓冲
        m_lastFinalFBO = m_taaFBO[m_taaCurrIdx];
        m_lastFinalColorTex = m_taaHistory[m_taaCurrIdx];
        glBindFramebuffer(GL_READ_FRAMEBUFFER, m_taaFBO[m_taaCurrIdx]);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glBlitFramebuffer(0, 0, m_screenWidth, m_screenHeight,
            0, 0, m_screenWidth, m_screenHeight,
            GL_COLOR_BUFFER_BIT, GL_LINEAR);
    } else {
        // TAA 关闭（或时域效果被测试开关禁用）：直接把合成色上屏
        m_lastFinalFBO = m_compositeFBO;
        m_lastFinalColorTex = m_compositeColor;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, m_compositeFBO);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glBlitFramebuffer(0, 0, m_screenWidth, m_screenHeight,
            0, 0, m_screenWidth, m_screenHeight,
            GL_COLOR_BUFFER_BIT, GL_LINEAR);
    }

    // 8.5 第一人称手部：TAA/合成之后画到默认帧缓冲（避免时域拖影），UI 之前画（被准星/物品栏覆盖）
    renderFirstPersonHand(player, deltaTime);

    // 9. UI 在 TAA 之后、直接画到默认帧缓冲——绝不让准星/物品栏被时域累积模糊或拖影
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, m_screenWidth, m_screenHeight);
    glDisable(GL_DEPTH_TEST);
    renderUI();
    glEnable(GL_DEPTH_TEST);

    // 10. 帧末更新 TAA 时域状态
    m_prevViewProj   = currViewProj;     // 下一帧 motion vector 用本帧未抖动 viewProj

    // 时域累积状态只在启用时推进；关闭时保留旧索引/有效性，重新开启会先置 invalid。
    if (temporal) {
        m_taaHistoryValid = true;            // 本帧已写入历史，下一帧可用
        m_taaCurrIdx     ^= 1;               // ping-pong 翻转

        // 阴影时域累积状态：本帧累积已写入 m_shadowAccum[curr]（lightingPass 已读取），
        // 翻转后下一帧把它当历史。先标 valid 再翻转。
        m_shadowAccumValid   = true;
        m_shadowAccumCurrIdx ^= 1;

        // AO 时域累积状态：同理（本帧累积已被 hbaoBlurPass 读取）
        m_aoAccumValid   = true;
        m_aoAccumCurrIdx ^= 1;
    }

    m_frameIndex++;

    // 解绑
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void GlRenderSystem::renderOutlines(const glm::mat4& view, const glm::mat4& projection) {
    // 测试确定性：disable_temporal_effects 时关闭选中框的脉冲缩放。
    // 脉冲按 uTime 每帧改变轮廓大小；截图间隔较大时，黑色线段像素会在
    // 亮/暗两侧翻转，在时域方差里形成尖峰（实测 stripe_ground_csm max_std≈97）。
    // 该模式本就承诺「同一相机位姿多帧截图完全一致」，故此处冻结动画。
    const bool freezePulse = RuntimeConfig::get().disableTemporalEffects;
    if (m_outlineRenderer.getConfig().enablePulse == freezePulse) {
        BlockOutlineRenderer::OutlineConfig cfg = m_outlineRenderer.getConfig();
        cfg.enablePulse = !freezePulse;
        m_outlineRenderer.setConfig(cfg);
    }
    // 遮挡交由 compositeFBO 的深度附件做硬件深度测试，无需再传入深度纹理。
    m_outlineRenderer.updateTime(m_currentTime);
    m_outlineRenderer.render(m_selectedBlockPos, view, projection, m_currentTime);
}

void GlRenderSystem::RenderQuad()
{
    glBindVertexArray(m_screenQuadVAO);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GlRenderSystem::geometryPass(const glm::mat4& view,
    const glm::mat4& projection) {
    // 绑定G-Buffer
    glBindFramebuffer(GL_FRAMEBUFFER, m_gBuffer);
    glViewport(0, 0, m_screenWidth, m_screenHeight);

    // 生产者自保：本 pass 是整帧的深度生产者。深度 clear 受 glDepthMask 门控，
    // 深度 write 受 GL_DEPTH_TEST 门控 —— 必须在 clear 前显式开好，绝不假设上游留对了。
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);

    // 清除缓冲区
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    // 启用面剔除
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);

    // ── 两条几何路径二选一（开关：VS 项目属性 → C/C++ → 预处理器定义 IMC_BAKED_SECTION_MESH）──
    //   实例化：MDI + 每面一条 InstanceData + gl_DrawID 还原 section 原点
    //   烘焙：  每 section 一条 glDrawElements，draw call 数 = 可见 section 数
#ifdef IMC_BAKED_SECTION_MESH
    {
        m_drawCalls += m_blockRenderer.renderBakedSections(
            m_chunkRenderer.getVisibleSections(), view, projection);
        m_totalInstances += (int)m_chunkRenderer.getVisibleSections().size();
    }
#else
    {
        // 绑定 VBO
        m_blockRenderer.bindArenaVBO(m_chunkRenderer.getArenaVBO());

        // section base SSBO 绑到 binding=0，shader 用 gl_DrawID 索引还原方块世界坐标
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, m_chunkRenderer.getSectionBaseSSBO());

        const auto& cmds = m_chunkRenderer.getDrawCommands();
        if (!cmds.empty()) {
            if constexpr (ChunkRenderer::kUseGpuFrustumCulling)
                glMemoryBarrier(GL_COMMAND_BARRIER_BIT);
            m_blockRenderer.render(m_chunkRenderer.getIndirectBuffer(), (int)cmds.size(), view, projection);
            m_drawCalls++;     // 一次 MDI 算一次 draw call
            m_totalInstances += m_chunkRenderer.getVisibleInstanceCount();
        }
    }
#endif
    // 解绑FBO
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

// HBAO pass：单帧地平线角 AO → m_hbaoColorBuffer。蓝噪声抖动方向 + 帧序号时域去相关，
// 单帧少方向/少步数（噪声大），由 aoAccumulatePass 跨帧累积降噪。
void GlRenderSystem::hbaoPass(const glm::mat4& view, const glm::mat4& projection)
{
    glBindFramebuffer(GL_FRAMEBUFFER, m_hbaoFBO);
    glClear(GL_COLOR_BUFFER_BIT);
    m_hbaoShader.use();
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_depthTexture);   // 深度纹理，重建视图空间位置
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_gNormal);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, m_noiseTexture);   // 兼容保留
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, m_blueNoiseTex);   // HBAO 方向抖动源

    m_hbaoShader.setInt("gDepth", 0);
    m_hbaoShader.setInt("gNormal", 1);
    m_hbaoShader.setInt("texNoise", 2);
    m_hbaoShader.setInt("blueNoiseTex", 3);
    m_hbaoShader.setMat4("projection", projection);
    m_hbaoShader.setMat4("view", view);
    m_hbaoShader.setMat4("invProjection", glm::inverse(projection));
    m_hbaoShader.setVec2("screenSize", glm::vec2(m_screenWidth, m_screenHeight));

    const RuntimeConfig& rc = RuntimeConfig::get();
    m_hbaoShader.setInt("blueNoiseSize", m_blueNoiseSize);
    m_hbaoShader.setInt("frameIndex", (int)m_frameIndex);
    m_hbaoShader.setInt("uDirections", rc.aoDirections);
    m_hbaoShader.setInt("uSteps", rc.aoSteps);
    m_hbaoShader.setFloat("uRadius", rc.aoRadius);
    m_hbaoShader.setFloat("uIntensity", rc.aoIntensity);
    m_hbaoShader.setFloat("uBias", rc.aoBias);

    RenderQuad();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

// AO 时域累积：重投影上一帧累积 + 邻域 clamp + 混合 → m_aoAccum[curr]。
void GlRenderSystem::aoAccumulatePass(const glm::mat4& invViewProj, const glm::mat4& prevViewProj)
{
    int curr = m_aoAccumCurrIdx;
    int prev = 1 - curr;

    glBindFramebuffer(GL_FRAMEBUFFER, m_aoAccumFBO[curr]);
    glViewport(0, 0, m_screenWidth, m_screenHeight);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_DEPTH_TEST);

    m_aoAccumShader.use();
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_hbaoColorBuffer);   // 当前帧单帧 HBAO
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_aoAccum[prev]);     // 历史
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, m_depthTexture);

    m_aoAccumShader.setInt("aoCurr", 0);
    m_aoAccumShader.setInt("aoHist", 1);
    m_aoAccumShader.setInt("depthTex", 2);
    m_aoAccumShader.setMat4("invViewProj", invViewProj);
    m_aoAccumShader.setMat4("prevViewProj", prevViewProj);
    m_aoAccumShader.setVec2("screenSize", glm::vec2(m_screenWidth, m_screenHeight));
    m_aoAccumShader.setInt("frameIndex", m_aoAccumValid ? (int)m_frameIndex : 0);

    RenderQuad();
    // 关键：恢复深度测试。否则状态泄漏到随后的 sunShineShadowMap —— 深度测试关闭时
    // OpenGL 不写深度缓冲（glDepthMask 不足以单独开启写入），阴影贴图渲染将得到一张
    // 仍为清空值(1.0)的空深度图，PCSS 永远找不到 blocker，退化成"只有亮暗、没有阴影"。
    glEnable(GL_DEPTH_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

// 累积后的 AO 再过一遍轻量空间 blur → m_hbaoColorBufferBlur（清理时域累积的残留颗粒）。
void GlRenderSystem::hbaoBlurPass(bool useAccum)
{
    glBindFramebuffer(GL_FRAMEBUFFER, m_hbaoBlurFBO);
    glClear(GL_COLOR_BUFFER_BIT);
    m_hbaoBlurShader.use();
    glActiveTexture(GL_TEXTURE0);
    // 正常：累积后的 AO；时域效果关闭：直接模糊单帧 HBAO，保证每帧结果独立。
    glBindTexture(GL_TEXTURE_2D, useAccum ? m_aoAccum[m_aoAccumCurrIdx] : m_hbaoColorBuffer);
    RenderQuad();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

// TAA resolve：把当前帧合成色（m_compositeColor）与历史累积混合，结果写入
// m_taaHistory[m_taaCurrIdx]（既作本帧显示源，也作下一帧的历史）。
void GlRenderSystem::taaResolvePass(const glm::mat4& invViewProj, const glm::mat4& prevViewProj)
{
    GLuint dst = m_taaHistory[m_taaCurrIdx];
    GLuint src = m_taaHistory[1 - m_taaCurrIdx];   // 上一帧历史

    glBindFramebuffer(GL_FRAMEBUFFER, m_taaFBO[m_taaCurrIdx]);
    glViewport(0, 0, m_screenWidth, m_screenHeight);
    glDisable(GL_DEPTH_TEST);
    glClear(GL_COLOR_BUFFER_BIT);

    m_taaShader.use();
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_compositeColor);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, src);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, m_depthTexture);

    m_taaShader.setMat4("invViewProj", invViewProj);
    m_taaShader.setMat4("prevViewProj", prevViewProj);
    m_taaShader.setVec2("screenSize", glm::vec2(m_screenWidth, m_screenHeight));
    // 历史无效（首帧 / resize 后）时强制纯当前帧
    m_taaShader.setInt("frameIndex", m_taaHistoryValid ? (int)m_frameIndex : 0);

    RenderQuad();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    (void)dst;
}

// practical split scheme（Zhang 2006）：对数切分与均匀切分按 lambda 混合。
// 输出每级联的远边界（视图空间正距离）。near 取相机近平面，far 取阴影总覆盖距离。
void GlRenderSystem::computeCascadeSplits(float nearP, float farP, float lambda, int count, float* outSplitView)
{
    for (int i = 0; i < count; ++i) {
        float p = float(i + 1) / float(count);
        float logSplit = nearP * std::pow(farP / nearP, p);     // 对数：近处密
        float uniSplit = nearP + (farP - nearP) * p;            // 均匀
        outSplitView[i] = lambda * logSplit + (1.0f - lambda) * uniSplit;
    }
}

// 为级联（视距区间 [splitNear, splitFar]）算贴合子视锥包围球的正交光空间矩阵。
// 用包围球（对相机旋转不变）+ 各自 snap-to-texel，保证转视角/平移时光锥尺寸与纹素足迹稳定。
glm::mat4 GlRenderSystem::computeCascadeMatrix(float splitNear, float splitFar,
    const glm::mat4& camView, const glm::mat4& camProj,
    const glm::vec3& lightDirNorm, int cascadeSize, float& outWorldExtent)
{
    // 1. 取相机子视锥 8 角点（世界空间）：用 invViewProj 反投影 NDC 立方体角点，
    //    再按视距区间在近/远之间插值。
    glm::mat4 invCamVP = glm::inverse(camProj * camView);
    glm::vec3 frustumCorners[8];
    int ci = 0;
    for (int x = 0; x < 2; ++x)
        for (int y = 0; y < 2; ++y)
            for (int z = 0; z < 2; ++z) {
                glm::vec4 pt = invCamVP * glm::vec4(
                    2.0f * x - 1.0f, 2.0f * y - 1.0f, 2.0f * z - 1.0f, 1.0f);
                frustumCorners[ci++] = glm::vec3(pt) / pt.w;
            }
    // frustumCorners 现在是整个相机视锥（真实 near..far）的 8 角点。把它沿 near→far 方向
    // 重新插值到本级联的 [splitNear, splitFar] 区间。循环里 z 最内层，故 index 偶数=near 面、
    // 奇数=far 面，相邻配对（i*2 与 i*2+1 是同一条棱的两端）。
    glm::vec3 splitCorners[8];
    {
        glm::vec3 n0 = frustumCorners[0], f0 = frustumCorners[1];
        float realNear = -(camView * glm::vec4(n0, 1.0f)).z;   // 视图空间正距离
        float realFar  = -(camView * glm::vec4(f0, 1.0f)).z;
        float tNear = (splitNear - realNear) / (realFar - realNear);
        float tFar  = (splitFar  - realNear) / (realFar - realNear);
        for (int i = 0; i < 4; ++i) {
            glm::vec3 nearC = frustumCorners[i * 2];
            glm::vec3 farC  = frustumCorners[i * 2 + 1];
            glm::vec3 dir = farC - nearC;              // 整条棱：真实 near→far
            splitCorners[i]     = nearC + dir * tNear; // 本级联近面
            splitCorners[i + 4] = nearC + dir * tFar;  // 本级联远面
        }
    }

    // 2. 包围球：中心=8 角质心，半径=到质心最大距离
    glm::vec3 center(0.0f);
    for (int i = 0; i < 8; ++i) center += splitCorners[i];
    center /= 8.0f;
    float radius = 0.0f;
    for (int i = 0; i < 8; ++i) {
        float d = glm::length(splitCorners[i] - center);
        if (d > radius) radius = d;  
    }
    radius = std::ceil(radius);   // 取整，进一步减少半径随相机的微抖

    const float pad = 50.0f;      // 沿光向往外扩，包住区间外更靠光源侧的 caster
    glm::vec3 lightEye = center - lightDirNorm * (radius + pad);
    glm::mat4 lightView = glm::lookAt(lightEye, center, glm::vec3(0.0f, 1.0f, 0.0f));

    // 3. snap-to-texel（本级联自己的 texel 尺度），XYZ 都 snap
    {
        const float worldUnitsPerTexel = (2.0f * radius) / float(cascadeSize);
        glm::vec4 centerLS = lightView * glm::vec4(center, 1.0f);
        glm::vec3 snappedLS = glm::vec3(
            std::floor(centerLS.x / worldUnitsPerTexel) * worldUnitsPerTexel,
            std::floor(centerLS.y / worldUnitsPerTexel) * worldUnitsPerTexel,
            std::floor(centerLS.z / worldUnitsPerTexel) * worldUnitsPerTexel
        );
        glm::mat4 invLightView = glm::inverse(lightView);
        glm::vec4 snappedWS = invLightView * glm::vec4(snappedLS, 1.0f);
        glm::vec3 newCenter = glm::vec3(snappedWS);
        lightEye = newCenter - lightDirNorm * (radius + pad);
        lightView = glm::lookAt(lightEye, newCenter, glm::vec3(0.0f, 1.0f, 0.0f));
    }

    // 4. 正交框 [-radius, radius]，near=0、far=2*radius+pad（包住 caster 到 receiver 全程）
    glm::mat4 lightProjection = glm::ortho(-radius, radius, -radius, radius,
        0.0f, 2.0f * radius + pad);
    outWorldExtent = 2.0f * radius;   // 世界跨度（正交框全宽），供 consumer 归一化半影
    return lightProjection * lightView;
}

void GlRenderSystem::sunShineShadowMap(const std::shared_ptr<Camera>camera,
    const glm::mat4& camView, const glm::mat4& camProj,
    Player* player, NetManager* netManager)
{
    const RuntimeConfig& rc = RuntimeConfig::get();
    const int cascadeCount = glm::clamp(rc.csmCascadeCount, 1, CASCADE_COUNT);

    // 夜晚（阳光强度为 0）：冻结上一帧的级联矩阵，不再重建。
    // 避免光方向接近水平时 lookAt 退化；夜晚着色器不用阴影，首次进夜晚若无缓存则跳过。
    if (m_sunIntensity <= 0.001f && m_hasCachedLightMatrix) {
        for (int i = 0; i < CASCADE_COUNT; ++i) {
            m_cascadeLightMatrix[i]  = m_cachedCascadeLightMatrix[i];
            m_cascadeSplitView[i]    = m_cachedCascadeSplitView[i];
            m_cascadeWorldExtent[i]  = m_cachedCascadeWorldExtent[i];
        }
        return;
    }

    // 1. 算切分距离（视图空间远边界）
    const float nearP = 0.1f;                              // 相机近平面（与 World.cpp 一致）
    const float farP  = rc.shadowMaxDistance;              // 阴影总覆盖距离
    float splits[CASCADE_COUNT];
    computeCascadeSplits(nearP, farP, rc.csmSplitLambda, cascadeCount, splits);

    glm::vec3 lightDirNorm = glm::normalize(lightDir);

    // 2. 逐级联算光锥矩阵 + 渲染深度到对应 layer
    glBindFramebuffer(GL_FRAMEBUFFER, m_csmFBO);
    // 生产者自保：深度图渲染必须 GL_DEPTH_TEST + glDepthMask 都开才会写深度。
    // 显式开启，防止上游全屏 pass 泄漏的关闭状态让阴影贴图渲成空图
    // （AO 重构曾引入的 regression 根因 —— 详见 CLAUDE.md「GL 状态约定」）。
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glCullFace(GL_BACK);
#ifndef IMC_BAKED_SECTION_MESH
    m_blockRenderer.bindArenaVBO(m_chunkRenderer.getArenaVBO());
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, m_chunkRenderer.getSectionBaseSSBO());
    const auto& cmds = m_chunkRenderer.getDrawCommands();

    // 确保 compute shader 对 indirect buffer 的写入对 MDI 可见
    if (ChunkRenderer::kUseGpuFrustumCulling)
        if (!cmds.empty())
            glMemoryBarrier(GL_COMMAND_BARRIER_BIT);
#endif

    glViewport(0, 0, m_csmSize, m_csmSize);
    float prevSplit = nearP;
    for (int i = 0; i < cascadeCount; ++i) {
        m_cascadeSplitView[i]   = splits[i];
        m_cascadeLightMatrix[i] = computeCascadeMatrix(prevSplit, splits[i],
            camView, camProj, lightDirNorm, m_csmSize, m_cascadeWorldExtent[i]);
        prevSplit = splits[i];

        // 把 FBO 的深度附件指向本级联 layer，清深度，渲染
        glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, m_csmDepth, 0, i);
        glClear(GL_DEPTH_BUFFER_BIT);
#ifdef IMC_BAKED_SECTION_MESH
        // 烘焙路径：每级联也是逐 section 一条 glDrawElements
        m_drawCalls += m_blockRenderer.renderBakedDepth(
            m_chunkRenderer.getVisibleSections(), m_cascadeLightMatrix[i]);
#else
        if (!cmds.empty()) {
            // renderDepth 的 near/far 参数 PCSS 不使用（projCoords.z 已是 [0,1] 线性），传 0/1 占位
            m_blockRenderer.renderDepth(m_chunkRenderer.getIndirectBuffer(), (int)cmds.size(),
                m_cascadeLightMatrix[i], 0.0f, 1.0f);
            m_drawCalls++;
        }
#endif

        // ── 渲染人物模型到本级联阴影贴图 ────────────────────────────────
        // drawPosed 内部有纹理绑定
        m_modelDepthShader.use();
        m_modelDepthShader.setMat4("lightSpaceMatrix", m_cascadeLightMatrix[i]);

        // 本机玩家模型（第三人称时渲染；第一人称相机在头部内，自己看不到自己的影子）
        if (player && player->shouldRenderOwnModel()) {
            PlayerModelRenderer* pmr = player->getModelRenderer();
            if (pmr) {
                pmr->drawPosed(m_modelDepthShader,
                    player->getModelFootPosition(), player->getPose());
            }
        }

        // 远程玩家模型
        if (netManager && netManager->isConnected()) {
            const auto& players = netManager->getPlayers();
            uint16_t localId = netManager->getLocalPlayerId();
            for (const auto& [id, rp] : players) {
                if (id == localId) continue;
                glm::vec3 pos = rp->getRenderPosition();
                if (pos.x == 0.0f && pos.y == 0.0f && pos.z == 0.0f) continue;
                glm::vec3 footPos = pos;
                footPos.y -= PhysicsConstants::PLAYER_HEIGHT_STANDING * 0.5f;
                m_remotePlayerRenderer.drawPosed(m_modelDepthShader,
                    footPos, rp->animator.getPose());
            }
        }

        // 解绑 drawPosed 内部绑定的纹理，还原 GL 状态
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    // 未使用的级联槽（cascadeCount < CASCADE_COUNT）：矩阵留旧值，splitView 设很大，
    // consumer 的选级联循环不会选到它们（viewDepth < splits[last] 必先命中有效级联）。
    for (int i = cascadeCount; i < CASCADE_COUNT; ++i) {
        m_cascadeSplitView[i]   = 1e9f;
        m_cascadeWorldExtent[i] = m_cascadeWorldExtent[cascadeCount - 1]; // 防除零，取最后有效级联
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, m_screenWidth, m_screenHeight);

    // 缓存级联数组，供夜晚冻结使用
    for (int i = 0; i < CASCADE_COUNT; ++i) {
        m_cachedCascadeLightMatrix[i]  = m_cascadeLightMatrix[i];
        m_cachedCascadeSplitView[i]    = m_cascadeSplitView[i];
        m_cachedCascadeWorldExtent[i]  = m_cascadeWorldExtent[i];
    }
    m_hasCachedLightMatrix = true;
}

// 单帧 PCSS 可见度 → m_shadowVisCurr（R8，1=受光，0=阴影）。蓝噪声 + 帧序号抖动，
// 单帧噪声大，由 shadowAccumulatePass 跨帧累积降噪。
void GlRenderSystem::shadowVisibilityPass(const glm::mat4& view, const glm::mat4& projection)
{
    // 测试确定性：disable_temporal_effects 时冻结噪声帧序号（始终用 0）。
    // 可见度着色器按 frameIndex 旋转蓝噪声采样盘；不冻结的话，即使相机静止，
    // 每帧也会得到不同的 PCSS 抽样结果，时域方差被逐帧旋转噪声主导。
    // 这与 GlRenderSystem::render 的约定一致：该模式下同一相机位姿多帧截图应完全一致。
    const unsigned visFrame =
        RuntimeConfig::get().disableTemporalEffects ? 0u : m_frameIndex;
#if IMC_SHADOW_VSM
    // VSM：同一张 m_shadowVisCurr（R8），下游 shadow_accumulate / deferred_lighting 不变。
    if (RuntimeConfig::get().shadowMode == 1 && m_vsm) {
        PROFILE_SCOPE("vsmVisibility");
        const glm::vec3 viewPos = glm::vec3(glm::inverse(view)[3]);
        m_vsm->visibilityPass(m_depthTexture, m_gNormal, m_blueNoiseTex,
                              m_blueNoiseSize, visFrame,
                              glm::normalize(lightDir), m_sunIntensity, viewPos,
                              view, projection,
                              m_shadowVisFBO, m_screenWidth, m_screenHeight,
                              m_screenQuadVAO);
        return;
    }
#endif

    glBindFramebuffer(GL_FRAMEBUFFER, m_shadowVisFBO);
    glViewport(0, 0, m_screenWidth, m_screenHeight);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_DEPTH_TEST);

    m_shadowVisShader.use();
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_depthTexture);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_gNormal);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_csmDepth);   // CSM 深度纹理数组
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, m_blueNoiseTex);

    m_shadowVisShader.setInt("gDepth", 0);
    m_shadowVisShader.setInt("gNormal", 1);
    m_shadowVisShader.setInt("shadowMap", 2);
    m_shadowVisShader.setInt("blueNoiseTex", 3);

    m_shadowVisShader.setMat4("invProjection", glm::inverse(projection));
    m_shadowVisShader.setMat4("invView", glm::inverse(view));
    m_shadowVisShader.setVec3("sunShineDir", lightDir);
    m_shadowVisShader.setFloat("sunShineIntensity", m_sunIntensity);

    // CSM：逐级联矩阵 + 切分远边界 + 用于算片元视距的 view 矩阵
    const RuntimeConfig& rc = RuntimeConfig::get();
    const int cascadeCount = glm::clamp(rc.csmCascadeCount, 1, CASCADE_COUNT);
    m_shadowVisShader.setInt("cascadeCount", cascadeCount);
    m_shadowVisShader.setMat4("view", view);
    // 数组 uniform 逐元素上传（Shader 类无数组 setter，用 glUniform* 直传）
    GLint locMat = glGetUniformLocation(m_shadowVisShader.programID, "cascadeLightMatrix");
    if (locMat >= 0)
        glUniformMatrix4fv(locMat, CASCADE_COUNT, GL_FALSE, &m_cascadeLightMatrix[0][0][0]);
    GLint locSplit = glGetUniformLocation(m_shadowVisShader.programID, "cascadeSplitView");
    if (locSplit >= 0)
        glUniform1fv(locSplit, CASCADE_COUNT, m_cascadeSplitView);
    GLint locExtent = glGetUniformLocation(m_shadowVisShader.programID, "cascadeWorldExtent");
    if (locExtent >= 0)
        glUniform1fv(locExtent, CASCADE_COUNT, m_cascadeWorldExtent);
    // 参考世界尺度：用最远级联跨度，让 shadow_light_size 的语义 = 阶段 2 单张覆盖全程时的半影
    m_shadowVisShader.setFloat("uRefWorldExtent", m_cascadeWorldExtent[cascadeCount - 1]);

    m_shadowVisShader.setInt("blueNoiseSize", m_blueNoiseSize);
    m_shadowVisShader.setInt("frameIndex", (int)visFrame);
    m_shadowVisShader.setInt("uBlockerSamples", rc.shadowBlockerSamples);
    m_shadowVisShader.setInt("uFilterSamples", rc.shadowFilterSamples);
    m_shadowVisShader.setFloat("uLightSizeUV", rc.shadowLightSize);

    RenderQuad();
    glEnable(GL_DEPTH_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

// 阴影时域累积：重投影上一帧累积 + 邻域 clamp + 混合 → m_shadowAccum[curr]。
void GlRenderSystem::shadowAccumulatePass(const glm::mat4& invViewProj, const glm::mat4& prevViewProj)
{
    int curr = m_shadowAccumCurrIdx;
    int prev = 1 - curr;

    glBindFramebuffer(GL_FRAMEBUFFER, m_shadowAccumFBO[curr]);
    glViewport(0, 0, m_screenWidth, m_screenHeight);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_DEPTH_TEST);

    m_shadowAccumShader.use();
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_shadowVisCurr);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_shadowAccum[prev]);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, m_depthTexture);

    m_shadowAccumShader.setInt("shadowVisCurr", 0);
    m_shadowAccumShader.setInt("shadowVisHist", 1);
    m_shadowAccumShader.setInt("depthTex", 2);
    m_shadowAccumShader.setMat4("invViewProj", invViewProj);
    m_shadowAccumShader.setMat4("prevViewProj", prevViewProj);
    m_shadowAccumShader.setVec2("screenSize", glm::vec2(m_screenWidth, m_screenHeight));
    m_shadowAccumShader.setInt("frameIndex", m_shadowAccumValid ? (int)m_frameIndex : 0);

    RenderQuad();
    glEnable(GL_DEPTH_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}



void GlRenderSystem::lightingPass(const std::shared_ptr<Camera>camera
    , const glm::mat4& view, const glm::mat4& projection,
    bool useShadowAccum) {
    glBindFramebuffer(GL_FRAMEBUFFER, m_lightingFBO);
    glViewport(0, 0, m_screenWidth, m_screenHeight);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    glDisable(GL_DEPTH_TEST); // 全屏四边形不需要深度

    m_deferredLightingShader.use();

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_depthTexture);   // 深度纹理，重建世界空间位置
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_gNormal);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, m_gAlbedo);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, m_gProperties);
    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D, m_hbaoColorBufferBlur);
    glActiveTexture(GL_TEXTURE5);
    // 正常：时域累积后的阴影可见度；测试关闭时域时：直接读单帧可见度。
    glBindTexture(GL_TEXTURE_2D, useShadowAccum ? m_shadowAccum[m_shadowAccumCurrIdx] : m_shadowVisCurr);

    // ── 绑定光照缓存 SSBO ──────────────────────────────────────────
    m_chunkRenderer.bindLightSSBOs();

    // 设置 section 查找范围（供着色器将世界坐标映射到 section 偏移表）
    glm::ivec3 secMin  = m_chunkRenderer.getCachedLightSecMin();
    glm::ivec3 secRange = m_chunkRenderer.getCachedLightSecRange();
    m_deferredLightingShader.setVec3("camSecMin", glm::vec3(secMin));
    m_deferredLightingShader.setVec3("camSecRange", glm::vec3(secRange));

    // 从深度重建位置所需的逆矩阵
    m_deferredLightingShader.setMat4("invProjection", glm::inverse(projection));
    m_deferredLightingShader.setMat4("invView", glm::inverse(view));

    m_deferredLightingShader.setVec3("uViewPos", camera->Position);
    m_deferredLightingShader.setVec3("sunShinePos", lightPos);
    m_deferredLightingShader.setVec3("sunShineDir", lightDir);

    // ---- 光照能量分配（环境光 + 阳光两份，按昼夜分配，参考原版 MC）----
    // 把直接光照拆成「始终保留的环境底光」+「随日照强度平滑增减的阳光」两份。
    // 环境光份额夜晚/清晨大、正午小 → 未受阳光直射处也够亮；阳光份额夜晚=0、地平线平滑过渡。
    const RuntimeConfig& rc = RuntimeConfig::get();

    // 环境光权重：白天/夜晚两个底光级别按日照强度插值（都是「占比」，再乘总预算）
    float ambientWeight = rc.lightBudget * glm::mix(rc.ambientNight, rc.ambientDay, m_sunIntensity);
    // 阳光权重：正午满功率 sunStrength，乘 sunIntensity 平滑昼夜 + 地平线过渡（夜晚=0）
    float sunWeight     = rc.lightBudget * rc.sunStrength * m_sunIntensity;

    // 环境光颜色：白天近中性、夜晚偏冷蓝（色调随昼夜插值，亮度由 ambientWeight 控）
    glm::vec3 dayAmbientColor   = glm::vec3(1.00f, 1.00f, 1.00f);
    glm::vec3 nightAmbientColor = glm::vec3(0.64f, 0.73f, 1.00f); // 冷蓝调
    glm::vec3 ambientColor = glm::mix(nightAmbientColor, dayAmbientColor, m_sunIntensity);
    m_deferredLightingShader.setVec3("sunShineAmbient", ambientColor * ambientWeight);

    // 阳光颜色：按色温（m_sunDiffuseColor 已在 move_DirLight 计算），亮度由 sunWeight 控
    m_deferredLightingShader.setVec3("sunShineDiffuse", m_sunDiffuseColor * sunWeight);
    // 注：sunIntensity 已折进 sunWeight，shader 内不再二次乘，避免重复衰减
    m_deferredLightingShader.setFloat("sunShineIntensity", 1.0f);

    // AO 随昼夜淡出：白天全效(=1)，夜晚淡到 aoNightStrength。解决"夜晚没光却有强阴影"。
    float aoStrength = glm::mix(rc.aoNightStrength, 1.0f, m_sunIntensity);
    m_deferredLightingShader.setFloat("aoStrength", aoStrength);

#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
    // ---- VSM 移植 M0：测试点光（最多 4 个，无阴影项）----
    // 衰减 (1 - d²/r²)² 在 deferred_lighting.frag 里计算；M5 再乘点光 VSM 阴影。
    {
        int pointLightCount = 0;
        if (m_testLights) {
            glm::vec3 pos[IMC_MAX_POINT_LIGHTS], col[IMC_MAX_POINT_LIGHTS];
            float radius[IMC_MAX_POINT_LIGHTS], intensity[IMC_MAX_POINT_LIGHTS];
            pointLightCount = m_testLights->packPointLights(pos, col, radius, intensity);
            for (int i = 0; i < pointLightCount; ++i) {
                const std::string idx = "[" + std::to_string(i) + "]";
                m_deferredLightingShader.setVec3("uPointLightPos" + idx, pos[i]);
                m_deferredLightingShader.setVec3("uPointLightColor" + idx, col[i]);
                m_deferredLightingShader.setFloat("uPointLightRadius" + idx, radius[i]);
                m_deferredLightingShader.setFloat("uPointLightIntensity" + idx, intensity[i]);
            }
        }
        m_deferredLightingShader.setInt("uPointLightCount", pointLightCount);
    }
#endif

    RenderQuad();

    glEnable(GL_DEPTH_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

#if IMC_SHADOW_VSM
// 收集本帧要进入阴影贴图的玩家模型。绘制条目与世界 AABB 同序、一一对应：
// VSM 的页渲染回调按下标告诉这里「本页只需要画哪几个」，避免每张脏页都画所有人。
void GlRenderSystem::collectPlayerShadowCasters(
    Player* player, NetManager* netManager,
    std::vector<ShadowCasterDrawItem>& outItems,
    std::vector<ShadowGeometryChange>& outBounds) {
    outItems.clear();
    outBounds.clear();

    // 顺序约定：先本机，再远程（getPlayers() 的迭代顺序）。绘制侧按同一索引取。
    if (player && player->shouldRenderOwnModel()) {
        PlayerModelRenderer* pmr = player->getModelRenderer();
        if (pmr) {
            const glm::vec3 foot = player->getModelFootPosition();
            ShadowGeometryChange b;
            b.min = foot - glm::vec3(0.4f, 0.0f, 0.4f);
            b.max = foot + glm::vec3(0.4f, PhysicsConstants::PLAYER_HEIGHT_STANDING + 0.1f, 0.4f);
            outBounds.push_back(b);
            outItems.push_back({ pmr, &player->getPose(), foot });
        }
    }

    if (netManager && netManager->isConnected()) {
        const auto& players = netManager->getPlayers();
        const uint16_t localId = netManager->getLocalPlayerId();
        for (const auto& [id, rp] : players) {
            if (id == localId) continue;
            const glm::vec3 pos = rp->getRenderPosition();
            if (pos.x == 0.0f && pos.y == 0.0f && pos.z == 0.0f) continue;

            ShadowGeometryChange b;
            b.min = pos - glm::vec3(0.4f, PhysicsConstants::PLAYER_HEIGHT_STANDING * 0.5f, 0.4f);
            b.max = pos + glm::vec3(0.4f, PhysicsConstants::PLAYER_HEIGHT_STANDING * 0.5f, 0.4f);
            outBounds.push_back(b);

            glm::vec3 footPos = pos;
            footPos.y -= PhysicsConstants::PLAYER_HEIGHT_STANDING * 0.5f;
            outItems.push_back({ &m_remotePlayerRenderer, &rp->animator.getPose(), footPos });
        }
    }
}

// VSM 页渲染的额外 caster：只画 casterIndices 指定的条目。
// 索引由 VirtualShadowMap 按「玩家 AABB 与本页光空间足迹相交」预先筛出，
// 因此这里不再判断玩家是否在本页附近，也不再重复遍历网络玩家表。
void GlRenderSystem::drawPlayerShadowCasters(const glm::mat4& lightVP,
                                           const ShadowCasterDrawItem* items, int itemCount,
                                           const uint32_t* casterIndices, int casterIndexCount) {
    if (!items || !casterIndices || casterIndexCount <= 0) return;

    m_modelDepthShader.use();
    m_modelDepthShader.setMat4("lightSpaceMatrix", lightVP);

    for (int k = 0; k < casterIndexCount; ++k) {
        const uint32_t ci = casterIndices[k];
        if (ci >= (uint32_t)itemCount) continue;
        const ShadowCasterDrawItem& it = items[ci];
        if (!it.model || !it.pose) continue;
        it.model->drawPosed(m_modelDepthShader, it.footPos, *it.pose);
    }

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);
}

#if IMC_TEST_HARNESS
// 测试实体球体（VSM 移植 M0）。调用点：render() 的前向 pass（composite FBO，
// 场景深度已由 G-Buffer 共享）。TestLightScene::drawEmissive 内部按 GL 状态约定
// 自行保存/恢复深度测试、深度写入、剔除与混合状态。
void GlRenderSystem::drawTestLights(const glm::mat4& view, const glm::mat4& projection) {
    if (!m_testLights) return;
    m_testLights->drawEmissive(view, projection);
}
#endif
#endif

void GlRenderSystem::renderDroppedItems(const glm::mat4& view, const glm::mat4& projection,
    DroppedItemManager* items)
{
    if (!items || items->count() == 0) return;

    // 生产者自保：显式开深度测试/写；挤出模型两面可见 → 关背面剔除；无 blend（alpha discard）
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDisable(GL_CULL_FACE);

    // 清理延迟渲染残留的纹理绑定
    for (int i = 0; i < 6; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    glActiveTexture(GL_TEXTURE0);

    // 堆叠可见层数：数量越多，视觉上叠得越厚（MC 风格阈值），上限 5 层。
    auto stackLayers = [](int count) {
        int n = 1;
        if (count > 1)  ++n;
        if (count > 15) ++n;
        if (count > 31) ++n;
        if (count > 47) ++n;
        return n;
    };
    // 每个副本的确定性小偏移（避免用 rand，保证稳定不闪烁）
    auto layerOffset = [](int k) {
        float a = std::sin((float)k * 12.9898f) * 43758.5453f;
        float b = std::sin((float)k * 78.233f)  * 12345.6789f;
        a -= std::floor(a); b -= std::floor(b);
        return glm::vec2(a - 0.5f, b - 0.5f); // ∈ [-0.5, 0.5]
    };

    // 先画方块立方体（block_item 着色器 + 纹理数组），再画挤出模型（item 着色器）——
    // 各自只切一次 shader / 纹理绑定。
    bool blockShaderReady = false, extrudeShaderReady = false;

    for (const auto& it : items->items()) {
        const ItemDefinition* def = it.stack.def;
        if (!def) continue;

        float bob = 0.08f * std::sin(it.bob * 2.0f);
        int layers = stackLayers(it.stack.count);

        if (def->isBlockItem() && m_blockTextureArray != 0 &&
            BlockItemModel::hasValidTextures(def->blockType)) {
            const BlockItemModel* cube = BlockItemModelCache::instance().get(def->blockType);
            if (!cube) continue;
            if (!blockShaderReady) {
                m_blockItemShader.use();
                m_blockItemShader.setMat4("view", view);
                m_blockItemShader.setMat4("projection", projection);
                m_blockItemShader.setVec3("lightDir", lightDir);
                m_blockItemShader.setInt("blockTextures", 0);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D_ARRAY, m_blockTextureArray);
                blockShaderReady = true;
            }
            for (int k = 0; k < layers; ++k) {
                glm::vec2 off = layerOffset(k);
                glm::vec3 local(off.x * 0.16f, k * 0.09f, off.y * 0.16f);
                glm::mat4 m(1.0f);
                m = glm::translate(m, it.pos + glm::vec3(0.0f, 0.22f + bob, 0.0f));
                m = glm::rotate(m, it.spin, glm::vec3(0.0f, 1.0f, 0.0f));
                m = glm::translate(m, local);
                m = glm::scale(m, glm::vec3(0.4f));
                m_blockItemShader.setMat4("model", m);
                cube->draw();
            }
        } else {
            if (!def->iconTexture.valid() || def->iconPath.empty()) continue;
            const ItemModel* model = ItemModelCache::instance().get(def->id, def->iconPath);
            if (!model) continue;
            if (!extrudeShaderReady) {
                m_itemShader.use();
                m_itemShader.setMat4("view", view);
                m_itemShader.setMat4("projection", projection);
                m_itemShader.setVec3("lightDir", lightDir);
                m_itemShader.setInt("texture_diffuse1", 0);
                extrudeShaderReady = true;
            }
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, def->iconTexture.id);
            for (int k = 0; k < layers; ++k) {
                glm::vec2 off = layerOffset(k);
                // 挤出卡片沿本地 z（厚度轴）铺开，形成多张叠加的层次感
                float zc = (layers > 1) ? ((float)k - (layers - 1) * 0.5f) : 0.0f;
                glm::vec3 local(off.x * 0.06f, off.y * 0.04f, zc * 0.12f);
                glm::mat4 m(1.0f);
                m = glm::translate(m, it.pos + glm::vec3(0.0f, 0.22f + bob, 0.0f));
                m = glm::rotate(m, it.spin, glm::vec3(0.0f, 1.0f, 0.0f));
                m = glm::translate(m, local);
                m = glm::scale(m, glm::vec3(0.5f));
                m_itemShader.setMat4("model", m);
                model->draw();
            }
        }
    }

    // 恢复背面剔除（进入本函数前为开启状态）
    glEnable(GL_CULL_FACE);
    glBindVertexArray(0);
}

// 把当前阳光环境光/直射光 + CSM 阴影贴图 + PCSS 参数，一次设置到任意 Shader。
// 用于 renderModel / renderRemotePlayers 等正向模型渲染，与 lightingPass 保持相同计算。
void GlRenderSystem::setSunlightUniforms(Shader& shader, const glm::mat4& view) {
    const RuntimeConfig& rc = RuntimeConfig::get();

    // ── 阳光能量（与 lightingPass 相同计算）──
    float ambientWeight = rc.lightBudget * glm::mix(rc.ambientNight, rc.ambientDay, m_sunIntensity);
    float sunWeight     = rc.lightBudget * rc.sunStrength * m_sunIntensity;

    glm::vec3 dayAmbient(1.00f, 1.00f, 1.00f);
    glm::vec3 nightAmbient(0.64f, 0.73f, 1.00f);
    glm::vec3 ambientColor = glm::mix(nightAmbient, dayAmbient, m_sunIntensity);

    shader.setVec3("sunShineAmbient", ambientColor * ambientWeight);
    shader.setVec3("sunShineDiffuse", m_sunDiffuseColor * sunWeight);
    shader.setVec3("sunShineDir", lightDir);
    shader.setFloat("sunShineIntensity", m_sunIntensity);

    // ── CSM 阴影 ──
    const int cascadeCount = glm::clamp(rc.csmCascadeCount, 1, CASCADE_COUNT);

    glActiveTexture(GL_TEXTURE6);
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_csmDepth);
    shader.setInt("shadowMap", 6);

    shader.setInt("cascadeCount", cascadeCount);
    shader.setMat4("view", view);
    shader.setFloat("uShadowMapSize", float(m_csmSize));
    shader.setFloat("uRefWorldExtent", m_cascadeWorldExtent[cascadeCount - 1]);

    // 数组 uniform：逐元素上传
    GLint locMat = glGetUniformLocation(shader.programID, "cascadeLightMatrix");
    if (locMat >= 0)
        glUniformMatrix4fv(locMat, CASCADE_COUNT, GL_FALSE, &m_cascadeLightMatrix[0][0][0]);
    GLint locSplit = glGetUniformLocation(shader.programID, "cascadeSplitView");
    if (locSplit >= 0)
        glUniform1fv(locSplit, CASCADE_COUNT, m_cascadeSplitView);
    GLint locExtent = glGetUniformLocation(shader.programID, "cascadeWorldExtent");
    if (locExtent >= 0)
        glUniform1fv(locExtent, CASCADE_COUNT, m_cascadeWorldExtent);

    // ── 蓝噪声 + PCSS 参数 ──
    glActiveTexture(GL_TEXTURE7);
    glBindTexture(GL_TEXTURE_2D, m_blueNoiseTex);
    shader.setInt("blueNoiseTex", 7);
    shader.setInt("blueNoiseSize", m_blueNoiseSize);
    shader.setInt("frameIndex", (int)m_frameIndex);

    shader.setInt("uBlockerSamples", rc.shadowBlockerSamples);
    shader.setInt("uFilterSamples", rc.shadowFilterSamples);
    shader.setFloat("uLightSizeUV", rc.shadowLightSize);
}

void GlRenderSystem::renderModel(const std::shared_ptr<Camera> camera,
    const glm::mat4& view, const glm::mat4& projection, Player* player)
{
    if (!player) return;
    PlayerModel* model = player->getModel();
    PlayerModelRenderer* modelRenderer = player->getModelRenderer();
    if (!model || !modelRenderer) return;
    // 第一人称时不渲染自己的模型（避免从头部内部看到贴图）
    if (!player->shouldRenderOwnModel()) return;

    // 渲染模型（正向渲染到合成FBO，保留已有的颜色和深度）
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);          // 确保写入深度
    glEnable(GL_CULL_FACE);

    // 清除延迟渲染残留的纹理绑定，避免模型着色器采样到G-Buffer纹理
    for (int i = 0; i < 6; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    glActiveTexture(GL_TEXTURE0);

    m_modeShader.use();
    m_modeShader.setMat4("projection", projection);
    m_modeShader.setMat4("view", view);
    setSunlightUniforms(m_modeShader, view);

    // 使用动画姿态绘制
    modelRenderer->drawPosed(m_modeShader, player->getModelFootPosition(), player->getPose());

    // 第三人称：把手持物挂到右手骨骼（跟随走路摆臂 / 破坏方块挥手）
    ItemStack* held = player->getSelectedStack();
    if (held && !held->empty() && held->def) {
        const HeldItemDisplay& disp = HeldDisplayRegistry::instance().resolve(*held->def);
        glm::mat4 armMat = model->rightHandMatrix(player->getModelFootPosition(), player->getPose());
        glm::mat4 itemMat = armMat * disp.thirdPerson.matrix();
        drawHeldItem(held->def, itemMat, view, projection, camera->Position, lightDir);
    }
}

void GlRenderSystem::renderFirstPersonHand(Player* player, float deltaTime)
{
    if (!player) return;
    // 第三人称下不画第一人称手（此时画的是完整玩家模型）
    if (player->isThirdPerson()) return;
    PlayerModel* model = player->getModel();
    PlayerModelRenderer* modelRenderer = player->getModelRenderer();
    if (!model || !modelRenderer) return;

    // 手臂本体参数从独立 JSON（held_display.json 的 "arm"）灌入，改完不用重编即可微调。
    model->handConfig = HeldDisplayRegistry::instance().armConfig();

    // 手部专用透视 + 单位 view（相机空间：+X 右、+Y 上、-Z 前）。
    // FOV 与世界视野解耦，改世界 FOV 不影响手的观感；近裁 0.01 保证不被裁掉。
    const float kHandFovDeg = 70.0f;
    float aspect = (m_screenHeight > 0) ? (float)m_screenWidth / (float)m_screenHeight : 1.0f;
    glm::mat4 handProj = glm::perspective(glm::radians(kHandFovDeg), aspect, 0.01f, 10.0f);

    // 走路镜头抖动同步到手/物品：相机 bob 让世界晃，但手画在相机空间(view=单位阵)会
    // 显得纹丝不动、很怪。这里在相机空间给手叠加一份配套的 bob（平移 + 轻微旋转），
    // 与镜头 bob 同相位、同强度，看起来手随步伐自然摆动。空手与持物共用（都乘 handView）。
    glm::mat4 handView = glm::mat4(1.0f);
    {
        float amp = player->getViewBobAmp();
        if (amp > 1e-4f) {
            float p = player->getViewBobPhase();
            float bx = std::sin(p) * 0.030f * amp;                 // 左右
            float by = -std::abs(std::sin(p * 2.0f)) * 0.026f * amp; // 每步下沉
            float rz = std::sin(p) * glm::radians(2.5f) * amp;      // 随左右轻微滚转
            float rx = std::abs(std::sin(p * 2.0f)) * glm::radians(2.0f) * amp; // 随下沉轻微俯仰
            handView = glm::translate(handView, glm::vec3(bx, by, 0.0f));
            handView = glm::rotate(handView, rz, glm::vec3(0, 0, 1));
            handView = glm::rotate(handView, rx, glm::vec3(1, 0, 0));
        }
    }

    // 画到默认帧缓冲（TAA 之后）。清一次深度让手永远在最前，同时自身面正确遮挡。
    // 生产者自保：显式开深度测试/写、设回 BACK 面剔除，不假设上游 GL 状态。
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, m_screenWidth, m_screenHeight);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glClear(GL_DEPTH_BUFFER_BIT);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);

    // 手持物品：把当前选中格物品的模型放在手部位置，并复用手臂挥手动画。
    // 手持物品时隐藏手臂本身（否则手臂与物品重叠）；空手时才画手臂。
    ItemStack* held = player->getSelectedStack();
    bool holdingItem = (held && !held->empty() && held->def);

    // 挥手量：每帧只推进一次（空手/持物共用同一挥手状态）。
    PlayerModel::HandSwing sw = model->advanceHandSwing(player->isLeftMousePressed(), deltaTime);
    if (!holdingItem) {
        m_modeShader.use();
        m_modeShader.setMat4("projection", handProj);
        m_modeShader.setMat4("view", handView);
        // 第一人称手在相机空间，不参与 CSM 阴影（FragPos 非世界坐标）。
        // 仅设阳光参数让手部亮度随昼夜变化。
        const RuntimeConfig& rc = RuntimeConfig::get();
        float ambientWeight = rc.lightBudget * glm::mix(rc.ambientNight, rc.ambientDay, m_sunIntensity);
        float sunWeight     = rc.lightBudget * rc.sunStrength * m_sunIntensity;
        glm::vec3 ambientColor = glm::mix(
            glm::vec3(0.64f, 0.73f, 1.00f),
            glm::vec3(1.00f, 1.00f, 1.00f), m_sunIntensity);
        m_modeShader.setVec3("sunShineAmbient", ambientColor * ambientWeight);
        m_modeShader.setVec3("sunShineDiffuse", m_sunDiffuseColor * sunWeight);
        m_modeShader.setVec3("sunShineDir", lightDir);
        m_modeShader.setFloat("sunShineIntensity", 0.0f); // 手在相机空间跳过 PCSS
        // 摆放/model 矩阵由渲染器按 handConfig + 本帧挥手量完成
        modelRenderer->drawFirstPersonHand(m_modeShader, model->handConfig, sw);
    }

    if (!holdingItem) return;

    // 手持物品可能使用 m_modeShader（自定义 OBJ 模型），需先设好阳光参数。
    // 手在相机空间 → sunShineIntensity=0 跳过 PCSS；sunShineDir 用相机空间方向。
    {
        const RuntimeConfig& rc = RuntimeConfig::get();
        float ambW = rc.lightBudget * glm::mix(rc.ambientNight, rc.ambientDay, m_sunIntensity);
        float sunW = rc.lightBudget * rc.sunStrength * m_sunIntensity;
        glm::vec3 ambC = glm::mix(glm::vec3(0.64,0.73,1), glm::vec3(1,1,1), m_sunIntensity);
        m_modeShader.use();
        m_modeShader.setVec3("sunShineAmbient", ambC * ambW);
        m_modeShader.setVec3("sunShineDiffuse", m_sunDiffuseColor * sunW);
        m_modeShader.setVec3("sunShineDir", glm::vec3(0.3f, -0.6f, -0.7f));
        m_modeShader.setFloat("sunShineIntensity", 0.0f);
    }

    // 挥手矩阵（相机空间，绕镜头原点做弧线摆动 + 上抬），叠加到物品基础摆放上，
    // 使物品与手臂共享同一挥手动画（破坏方块时长按左键即持续挥）。
    glm::mat4 swingMat(1.0f);
    swingMat = glm::translate(swingMat, glm::vec3(0.0f, sw.lift, 0.0f));
    swingMat = glm::rotate(swingMat, sw.pitch, glm::vec3(1, 0, 0));
    swingMat = glm::rotate(swingMat, sw.roll,  glm::vec3(0, 0, 1));

    // 摆放 = 该物品的第一人称档案（held_display.json），叠加挥手矩阵。统一走 drawHeldItem。
    const ItemDefinition* def = held->def;
    const HeldItemDisplay& disp = HeldDisplayRegistry::instance().resolve(*def);
    glm::mat4 handMat = swingMat * disp.firstPerson.matrix();
    // 相机空间上下文：view=单位阵、viewPos=0
    drawHeldItem(def, handMat, handView, handProj, glm::vec3(0.0f), glm::vec3(0.3f, -0.6f, -0.7f));
}

void GlRenderSystem::drawHeldItem(const ItemDefinition* def, const glm::mat4& model,
    const glm::mat4& view, const glm::mat4& projection,
    const glm::vec3& viewPos, const glm::vec3& itemLightDir)
{
    if (!def) return;

    if (def->modelType == ItemModelType::CUSTOM_MODEL && !def->modelPath.empty()) {
        // 自定义 OBJ 模型（如望远镜）：复用模型着色器 mode.vert/frag
        Model* im = getItemModel(def->modelPath);
        if (!im) return;
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        m_modeShader.use();
        m_modeShader.setMat4("projection", projection);
        m_modeShader.setMat4("view", view);
        m_modeShader.setVec3("viewPos", viewPos);
        m_modeShader.setMat4("model", model);
        im->Draw(m_modeShader);
        glBindVertexArray(0);
    } else if (def->isBlockItem() && m_blockTextureArray != 0 &&
               BlockItemModel::hasValidTextures(def->blockType)) {
        // 方块物品：立方体（block_item 着色器 + 纹理数组）
        const BlockItemModel* cube = BlockItemModelCache::instance().get(def->blockType);
        if (!cube) return;
        glDisable(GL_CULL_FACE);
        m_blockItemShader.use();
        m_blockItemShader.setMat4("projection", projection);
        m_blockItemShader.setMat4("view", view);
        m_blockItemShader.setVec3("lightDir", itemLightDir);
        m_blockItemShader.setInt("blockTextures", 0);
        m_blockItemShader.setMat4("model", model);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D_ARRAY, m_blockTextureArray);
        cube->draw();
        glEnable(GL_CULL_FACE);
        glBindVertexArray(0);
    } else if (def->iconTexture.valid() && !def->iconPath.empty()) {
        const ItemModel* im = ItemModelCache::instance().get(def->id, def->iconPath);
        if (!im) return;
        glDisable(GL_CULL_FACE); // 挤出模型两面可见
        m_itemShader.use();
        m_itemShader.setMat4("projection", projection);
        m_itemShader.setMat4("view", view);
        m_itemShader.setVec3("lightDir", itemLightDir);
        m_itemShader.setInt("texture_diffuse1", 0);
        m_itemShader.setMat4("model", model);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, def->iconTexture.id);
        im->draw();
        glEnable(GL_CULL_FACE); // 恢复
        glBindVertexArray(0);
    }
}

// 按 OBJ 路径懒加载 + 缓存物品模型（VAO 属当前 GL 上下文，随 GlRenderSystem 生命周期）
Model* GlRenderSystem::getItemModel(const std::string& path) {
    auto it = m_itemModels.find(path);
    if (it != m_itemModels.end()) return it->second.get();
    std::unique_ptr<Model> m;
    try {
        m = std::make_unique<Model>(path.c_str());
    } catch (...) {
        m = nullptr;
    }
    Model* raw = m.get();
    m_itemModels.emplace(path, std::move(m));
    return raw;
}

void GlRenderSystem::renderRemotePlayers(NetManager* netManager,
    const glm::mat4& view, const glm::mat4& projection,
    const std::shared_ptr<Camera>& camera, float deltaTime)
{
    if (!netManager || !netManager->isConnected()) return;

    const auto& players = netManager->getPlayers();
    uint16_t localId = netManager->getLocalPlayerId();

    for (const auto& [id, player] : players) {
        if (id == localId) continue;  // 跳过本地玩家

        // 远程位置：优先用插值缓冲在 now-INTERP_DELAY 处采样（Hermite 平滑 + 丢包外推）。
        // 首个位置快照到来前退回旧缓存（join 消息设置的出生点）。
        glm::vec3 pos, vel;
        float yawDeg, pitchDeg;
        NetPlayer::InterpSample s;
        double interpDelay = RuntimeConfig::get().netInterpDelay;  // 秒，热重载即时生效
        if (player->hasInterpData() &&
            player->sampleInterpolated(netNowSeconds() - interpDelay, s)) {
            pos = s.pos; yawDeg = s.yaw; pitchDeg = s.pitch; vel = s.vel;
        } else {
            pos = player->getRenderPosition();
            yawDeg = player->getRenderYaw();
            pitchDeg = player->getRenderPitch();
            vel = player->getRenderVelocity();
        }
        // 跳过尚未收到位置同步的玩家
        if (pos.x == 0.0f && pos.y == 0.0f && pos.z == 0.0f) continue;

        // 用复制过来的运动状态驱动该玩家自己的动画器，复现走/跑/蹲/待机 + 挥手。
        // 动画器内部把 cameraYaw(度) 转成 bodyYaw（π/2 - radians），与本地第三人称一致。
        PlayerAnimator::Input in;
        in.horizontalVelocity = glm::vec3(vel.x, 0.0f, vel.z);
        in.onGround = player->isOnGround();
        in.crouching = player->isCrouching();
        in.running = player->isRunning();
        in.cameraYaw = yawDeg;
        in.cameraPitch = pitchDeg;
        player->animator.update(deltaTime, in);
        const PlayerPose& idlePose = player->animator.getPose();

        // 脚底位置：碰撞箱中心减半高
        glm::vec3 footPos = pos;
        footPos.y -= PhysicsConstants::PLAYER_HEIGHT_STANDING * 0.5f;

        // 绑定皮肤纹理 + 绘制模型
        glEnable(GL_DEPTH_TEST);
        glDepthMask(GL_TRUE);
        glEnable(GL_CULL_FACE);

        for (int i = 0; i < 6; i++) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, 0);
        }
        glActiveTexture(GL_TEXTURE0);

        m_modeShader.use();
        m_modeShader.setMat4("projection", projection);
        m_modeShader.setMat4("view", view);
        setSunlightUniforms(m_modeShader, view);

        // 查找并绑定该玩家的皮肤纹理
        GLuint skinTex = 0;
        auto it = m_skinTextures.find(player->skinName);
        if (it != m_skinTextures.end()) skinTex = it->second;
        if (skinTex && skinTex != m_remotePlayerRenderer.getTextureID()) {
            m_remotePlayerRenderer.drawPosed(m_modeShader, footPos, idlePose, skinTex);
        } else {
            m_remotePlayerRenderer.drawPosed(m_modeShader, footPos, idlePose);
        }

        // 远程玩家手持物：按复制过来的 heldItemId 解析定义，挂到右手骨骼（同第三人称）
        const std::string& heldId = player->getHeldItemId();
        if (!heldId.empty()) {
            const ItemDefinition* def = ItemRegistry::instance().get(heldId);
            if (def) {
                const HeldItemDisplay& disp = HeldDisplayRegistry::instance().resolve(*def);
                glm::mat4 armMat = m_remotePlayerModel.rightHandMatrix(footPos, idlePose);
                glm::mat4 m = armMat * disp.thirdPerson.matrix();
                drawHeldItem(def, m, view, projection, camera->Position, lightDir);
            }
        }
    }
}

GLuint GlRenderSystem::loadSkinTexture(const std::string& skinName) {
    auto it = m_skinTextures.find(skinName);
    if (it != m_skinTextures.end()) return it->second;

    std::string path = SkinManager::instance().getSkinPath(skinName);
    if (path.empty()) return 0;

    int width, height, channels;
    unsigned char* data = stbi_load(path.c_str(), &width, &height, &channels, 4);
    if (!data) return 0;

    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    stbi_image_free(data);
    m_skinTextures[skinName] = tex;
    return tex;
}

void GlRenderSystem::loadAllSkinTextures() {
    for (const auto& name : SkinManager::instance().getSkinNames()) {
        loadSkinTexture(name);
    }
}

void GlRenderSystem::renderModel_test(const std::shared_ptr<Camera> camera,
    const glm::mat4& view, const glm::mat4& projection)
{
    // 渲染模型（正向渲染到合成FBO，保留已有的颜色和深度）
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);          // 确保写入深度
    glEnable(GL_CULL_FACE);

    // 清除延迟渲染残留的纹理绑定，避免模型着色器采样到G-Buffer纹理
    for (int i = 0; i < 6; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    glActiveTexture(GL_TEXTURE0);

    m_modeShader.use();
    m_modeShader.setMat4("projection", projection);
    m_modeShader.setMat4("view", view);
    m_modeShader.setVec3("viewPos", camera->Position);
    m_modeShader.setVec3("light.direction", lightDir);

    glm::mat4 model = glm::mat4(1.0f);
    model = glm::translate(model, glm::vec3(2.0f, 43.5f, -3.0f));
    model = glm::scale(model, glm::vec3(1.1f, 1.1f, 1.1f));
    //model = glm::rotate(model, glm::radians((float)glfwGetTime() * 50.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    m_modeShader.setMat4("model", model);

    spyglass.Draw(m_modeShader);

}
#if IMC_TEST_HARNESS
// ─────────────────────────────────────────────────────────────
// 自动化测试：把 FBO 附件读回为 PPM（P6），供外部 harness 转 PNG/分析。
// ─────────────────────────────────────────────────────────────
namespace {
bool readTextureToPPM(GLuint tex, GLuint fbo, GLenum attachment, bool isDepth,
                      int width, int height, const std::string& path, std::string* err) {
    if (tex == 0 || fbo == 0) {
        if (err) *err = "texture/framebuffer not available";
        return false;
    }

    namespace fs = std::filesystem;
    std::error_code ec;
    // path 来自 JSON（UTF-8）。C++20 用 char8_t 字符串构造路径，按 UTF-8 解释，
    // 否则 MSVC 会按系统 ANSI 代码页解释 UTF-8 字节，导致含中文的目录被写成乱码路径。
    fs::path out = fs::path(std::u8string(path.begin(), path.end()));
    if (out.has_parent_path()) fs::create_directories(out.parent_path(), ec);

    glBindTexture(GL_TEXTURE_2D, tex);
    GLint internal = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &internal);
    glBindTexture(GL_TEXTURE_2D, 0);

    const bool isFloat = (internal == GL_RGBA16F || internal == GL_RGBA32F ||
                          internal == GL_R16F || internal == GL_R32F ||
                          internal == GL_RG16F || internal == GL_RG32F ||
                          internal == GL_RGB16F || internal == GL_RGB32F);
    const bool isSingle = (internal == GL_R8 || internal == GL_R16 || internal == GL_R16F ||
                           internal == GL_R32F || internal == GL_RED);

    GLint prevReadFbo = 0, prevReadBuf = 0, prevPack = 4;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevReadFbo);
    glGetIntegerv(GL_READ_BUFFER, &prevReadBuf);
    glGetIntegerv(GL_PACK_ALIGNMENT, &prevPack);

    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    if (!isDepth) glReadBuffer(attachment);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glFinish();   // 测试路径：接受一次同步等待，换取确定性的截图内容

    std::vector<unsigned char> rgb((size_t)width * (size_t)height * 3, 0);
    bool ok = true;

    if (isDepth) {
        std::vector<float> depth((size_t)width * (size_t)height, 1.0f);
        glReadPixels(0, 0, width, height, GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
        for (size_t i = 0; i < depth.size(); ++i) {
            float d = glm::clamp(depth[i], 0.0f, 1.0f);
            // 近亮远暗；开 4 次方根把远处压扁的深度拉开，便于肉眼/模型观察地形轮廓。
            unsigned char v = (unsigned char)(255.0f * std::pow(1.0f - d, 0.25f));
            rgb[i * 3 + 0] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = v;
        }
    } else if (isFloat) {
        const GLenum fmt = isSingle ? GL_RED : GL_RGBA;
        const int n = isSingle ? 1 : 4;
        std::vector<float> pix((size_t)width * (size_t)height * (size_t)n, 0.0f);
        glReadPixels(0, 0, width, height, fmt, GL_FLOAT, pix.data());
        auto to8 = [](float v) {
            v = glm::clamp(v, 0.0f, 1.0f);
            v = std::pow(v, 1.0f / 2.2f);   // 线性 → 近似 sRGB，便于肉眼/模型观察
            return (unsigned char)(v * 255.0f + 0.5f);
        };
        for (size_t i = 0; i < (size_t)width * (size_t)height; ++i) {
            float r = pix[i * n + 0];
            float g = isSingle ? r : pix[i * n + 1];
            float b = isSingle ? r : pix[i * n + 2];
            rgb[i * 3 + 0] = to8(r);
            rgb[i * 3 + 1] = to8(g);
            rgb[i * 3 + 2] = to8(b);
        }
    } else {
        const GLenum fmt = isSingle ? GL_RED : GL_RGBA;
        const int n = isSingle ? 1 : 4;
        std::vector<unsigned char> pix((size_t)width * (size_t)height * (size_t)n, 0);
        glReadPixels(0, 0, width, height, fmt, GL_UNSIGNED_BYTE, pix.data());
        for (size_t i = 0; i < (size_t)width * (size_t)height; ++i) {
            unsigned char r = pix[i * n + 0];
            unsigned char g = isSingle ? r : pix[i * n + 1];
            unsigned char b = isSingle ? r : pix[i * n + 2];
            rgb[i * 3 + 0] = r;
            rgb[i * 3 + 1] = g;
            rgb[i * 3 + 2] = b;
        }
    }

    GLenum glErr = glGetError();
    if (glErr != GL_NO_ERROR) {
        ok = false;
        if (err) *err = "glReadPixels error " + std::to_string((int)glErr);
    }

    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)prevReadFbo);
    glReadBuffer((GLenum)prevReadBuf);
    glPixelStorei(GL_PACK_ALIGNMENT, prevPack);

    if (!ok) return false;

    std::ofstream f(out, std::ios::binary);
    if (!f) {
        if (err) *err = "cannot open " + path;
        return false;
    }
    f << "P6\n" << width << " " << height << "\n255\n";
    // OpenGL 原点在左下；PPM 行序从上到下，逐行翻转。
    for (int y = height - 1; y >= 0; --y) {
        f.write((const char*)&rgb[(size_t)y * (size_t)width * 3],
                (std::streamsize)width * 3);
    }
    return true;
}
} // namespace

bool GlRenderSystem::capturePassToPPM(const std::string& pass, const std::string& path,
                                    std::string* err) {
    GLuint fbo = 0, tex = 0;
    GLenum attachment = GL_COLOR_ATTACHMENT0;
    bool isDepth = false;

    if (pass == "final") {
        fbo = m_lastFinalFBO; tex = m_lastFinalColorTex;
    } else if (pass == "lighting") {
        fbo = m_lightingFBO; tex = m_lightingColorTexture;
    } else if (pass == "position") {
        fbo = m_gBuffer; tex = m_gPosition; attachment = GL_COLOR_ATTACHMENT0;
    } else if (pass == "normal") {
        fbo = m_gBuffer; tex = m_gNormal; attachment = GL_COLOR_ATTACHMENT1;
    } else if (pass == "albedo") {
        fbo = m_gBuffer; tex = m_gAlbedo; attachment = GL_COLOR_ATTACHMENT2;
    } else if (pass == "properties") {
        fbo = m_gBuffer; tex = m_gProperties; attachment = GL_COLOR_ATTACHMENT3;
    } else if (pass == "depth") {
        fbo = m_gBuffer; tex = m_depthTexture; attachment = GL_DEPTH_ATTACHMENT; isDepth = true;
    } else if (pass == "shadowvis") {
        fbo = m_shadowVisFBO; tex = m_shadowVisCurr;
    } else if (pass == "ao") {
        fbo = m_hbaoBlurFBO; tex = m_hbaoColorBufferBlur;
    } else {
        if (err) *err = "unknown pass: " + pass;
        return false;
    }

    return readTextureToPPM(tex, fbo, attachment, isDepth,
                            m_screenWidth, m_screenHeight, path, err);
}

bool GlRenderSystem::dumpVsmState(const std::string& path) {
#if IMC_SHADOW_VSM
    if (!m_vsm) return false;
    return m_vsm->dumpStateJson(path);
#else
    (void)path;
    return false;
#endif
}

void GlRenderSystem::requestVsmRebuild() {
#if IMC_SHADOW_VSM
    m_shadowDebugCtx.vsmRebuildRequested = true;
#endif
}
#endif // IMC_TEST_HARNESS
