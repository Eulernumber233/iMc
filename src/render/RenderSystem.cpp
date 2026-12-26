#include "RenderSystem.h"
#include "RenderBackend.h"
#include "gl/GlRenderSystem.h"
#include "gl/GLContext.h"
#include "vk/VkRenderSystem.h"
#include "../UI/UIManager.h"
#include "../RuntimeConfig.h"
#if IMC_SHADOW_VSM
#include "VirtualShadowMap.h"
#if IMC_TEST_HARNESS
#include "debug/TestLights.h"
#endif
#endif
#include <iostream>

struct RenderSystem::Impl {
    RenderBackend backend = RenderBackend::OpenGL;
    GLFWwindow* window = nullptr;
    int screenWidth = 0;
    int screenHeight = 0;

    std::unique_ptr<GlRenderSystem> gl;
    std::unique_ptr<render::vk::VkRenderSystem> vk;

#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
    // Vulkan 骨架阶段的占位调试上下文（Step 6 接入真实 VSM 后用实际统计填充）。
    ShadowDebugContext fallbackShadowCtx;
#endif
};

RenderSystem::RenderSystem(int screenWidth, int screenHeight, GLFWwindow* window)
    : m_impl(std::make_unique<Impl>()) {
    m_impl->backend = getActiveRenderBackend();
    m_impl->window = window;
    m_impl->screenWidth = screenWidth;
    m_impl->screenHeight = screenHeight;

    if (m_impl->backend == RenderBackend::Vulkan) {
        m_impl->vk = std::make_unique<render::vk::VkRenderSystem>();
#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
        m_impl->fallbackShadowCtx.runtime = &RuntimeConfig::getMutable();
        m_impl->fallbackShadowCtx.testLights = nullptr;
#endif
    } else {
        m_impl->gl = std::make_unique<GlRenderSystem>(screenWidth, screenHeight);
    }
}

RenderSystem::~RenderSystem() = default;

bool RenderSystem::initialize() {
    if (m_impl->vk) {
        std::string err;
        if (!m_impl->vk->initialize(m_impl->window, &err)) {
            std::cerr << "[RenderSystem] Vulkan 后端初始化失败: " << err << std::endl;
            return false;
        }
        return true;
    }
    return m_impl->gl->initialize();
}

void RenderSystem::render(ChunkManager& chunkManager,
                          const glm::mat4& view,
                          const glm::mat4& projection,
                          std::shared_ptr<Camera> camera,
                          float deltaTime,
                          Player* player,
                          NetManager* netManager,
                          DroppedItemManager* droppedItems) {
    if (m_impl->vk) {
        m_impl->vk->render(chunkManager, view, projection, camera, deltaTime,
                           player, netManager, droppedItems);
    } else {
        m_impl->gl->render(chunkManager, view, projection, camera, deltaTime,
                           player, netManager, droppedItems);
    }
}

void RenderSystem::present() {
    if (m_impl->vk) {
        m_impl->vk->present();
    } else if (m_impl->window) {
        render::gl::presentWindow(m_impl->window);
    }
}

void RenderSystem::setSelectedBlock(const glm::ivec3& blockPos) {
    if (m_impl->vk) m_impl->vk->setSelectedBlock(blockPos);
    else m_impl->gl->setSelectedBlock(blockPos);
}

void RenderSystem::clearSelectedBlock() {
    if (m_impl->vk) m_impl->vk->clearSelectedBlock();
    else m_impl->gl->clearSelectedBlock();
}

void RenderSystem::setLightDirection(const glm::vec3& direction) {
    if (m_impl->vk) m_impl->vk->setLightDirection(direction);
    else m_impl->gl->setLightDirection(direction);
}

void RenderSystem::setLightColor(const glm::vec3& color) {
    if (m_impl->vk) m_impl->vk->setLightColor(color);
    else m_impl->gl->setLightColor(color);
}

void RenderSystem::setLightIntensity(float intensity) {
    if (m_impl->vk) m_impl->vk->setLightIntensity(intensity);
    else m_impl->gl->setLightIntensity(intensity);
}

void RenderSystem::setAmbientColor(const glm::vec3& color) {
    if (m_impl->vk) m_impl->vk->setAmbientColor(color);
    else m_impl->gl->setAmbientColor(color);
}

int RenderSystem::getDrawCalls() const {
    return m_impl->vk ? m_impl->vk->getDrawCalls() : m_impl->gl->getDrawCalls();
}

int RenderSystem::getTotalInstances() const {
    return m_impl->vk ? m_impl->vk->getTotalInstances() : m_impl->gl->getTotalInstances();
}

int RenderSystem::getFrameIndex() const {
    return m_impl->vk ? m_impl->vk->getFrameIndex() : m_impl->gl->getFrameIndex();
}

int RenderSystem::getScreenWidth() const {
    return m_impl->vk ? m_impl->vk->getScreenWidth() : m_impl->gl->getScreenWidth();
}

int RenderSystem::getScreenHeight() const {
    return m_impl->vk ? m_impl->vk->getScreenHeight() : m_impl->gl->getScreenHeight();
}

float RenderSystem::getSunIntensity() const {
    return m_impl->vk ? m_impl->vk->getSunIntensity() : m_impl->gl->getSunIntensity();
}

void RenderSystem::initUI() {
    if (m_impl->vk) m_impl->vk->initUI();
    else m_impl->gl->initUI();
}

UIManager& RenderSystem::getUIManager() {
    return m_impl->vk ? m_impl->vk->getUIManager() : m_impl->gl->getUIManager();
}

void RenderSystem::onFramebufferResize(int width, int height) {
    if (m_impl->vk) m_impl->vk->onFramebufferResize(width, height);
    else m_impl->gl->onFramebufferResize(width, height);
}

void RenderSystem::setScreenSize(int width, int height) {
    if (m_impl->vk) m_impl->vk->setScreenSize(width, height);
    else m_impl->gl->setScreenSize(width, height);
}

void RenderSystem::toggleWeather() {
    if (m_impl->vk) m_impl->vk->toggleWeather();
    else m_impl->gl->toggleWeather();
}

void RenderSystem::emitBlockDebris(const glm::vec3& blockPosition, BlockType blockType, int count) {
    if (m_impl->vk) m_impl->vk->emitBlockDebris(blockPosition, blockType, count);
    else m_impl->gl->emitBlockDebris(blockPosition, blockType, count);
}

int RenderSystem::getParticleCount() const {
    return m_impl->vk ? m_impl->vk->getParticleCount() : m_impl->gl->getParticleCount();
}

void RenderSystem::adjustTimeScale(float delta) {
    if (m_impl->vk) m_impl->vk->adjustTimeScale(delta);
    else m_impl->gl->adjustTimeScale(delta);
}

void RenderSystem::toggleSunMoving() {
    if (m_impl->vk) m_impl->vk->toggleSunMoving();
    else m_impl->gl->toggleSunMoving();
}

void RenderSystem::setWorldTime(float hour) {
    if (m_impl->vk) m_impl->vk->setWorldTime(hour);
    else m_impl->gl->setWorldTime(hour);
}

void RenderSystem::setSunMoving(bool moving) {
    if (m_impl->vk) m_impl->vk->setSunMoving(moving);
    else m_impl->gl->setSunMoving(moving);
}

void RenderSystem::setTimeScale(float s) {
    if (m_impl->vk) m_impl->vk->setTimeScale(s);
    else m_impl->gl->setTimeScale(s);
}

float RenderSystem::getTimeScale() const {
    return m_impl->vk ? m_impl->vk->getTimeScale() : m_impl->gl->getTimeScale();
}

float RenderSystem::getWorldTime() const {
    return m_impl->vk ? m_impl->vk->getWorldTime() : m_impl->gl->getWorldTime();
}

bool RenderSystem::isSunMoving() const {
    return m_impl->vk ? m_impl->vk->isSunMoving() : m_impl->gl->isSunMoving();
}

void RenderSystem::setTimeExternallyDriven(bool v) {
    if (m_impl->vk) m_impl->vk->setTimeExternallyDriven(v);
    else m_impl->gl->setTimeExternallyDriven(v);
}

bool RenderSystem::isTimeExternallyDriven() const {
    return m_impl->vk ? m_impl->vk->isTimeExternallyDriven()
                      : m_impl->gl->isTimeExternallyDriven();
}

std::vector<std::string> RenderSystem::drainRenderValidationErrors() {
    if (m_impl->vk) return m_impl->vk->drainValidationErrors();
    return {};
}

#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
ShadowDebugContext* RenderSystem::getShadowDebugContext() {
    if (m_impl->vk) return m_impl->vk->getShadowDebugContext();
    return m_impl->gl->getShadowDebugContext();
}

TestLightScene* RenderSystem::getTestLights() {
    if (m_impl->vk) return m_impl->vk->getTestLights();
    return m_impl->gl->getTestLights();
}
#endif

#if IMC_TEST_HARNESS
bool RenderSystem::capturePassToPPM(const std::string& pass, const std::string& path,
                                    std::string* err) {
    if (m_impl->vk) return m_impl->vk->capturePassToPPM(pass, path, err);
    return m_impl->gl->capturePassToPPM(pass, path, err);
}

bool RenderSystem::dumpVsmState(const std::string& path) {
    if (m_impl->vk) return m_impl->vk->dumpVsmState(path);
    return m_impl->gl->dumpVsmState(path);
}

void RenderSystem::requestVsmRebuild() {
    if (m_impl->vk) m_impl->vk->requestVsmRebuild();
    else m_impl->gl->requestVsmRebuild();
}
#endif
