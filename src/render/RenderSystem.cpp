#include "RenderSystem.h"
#include "vk/VkRenderSystem.h"
#include "../UI/UIManager.h"
#include "../RuntimeConfig.h"
#include <iostream>

struct RenderSystem::Impl {
    GLFWwindow* window = nullptr;
    std::unique_ptr<render::vk::VkRenderSystem> vk;
};

RenderSystem::RenderSystem(int screenWidth, int screenHeight, GLFWwindow* window)
    : m_impl(std::make_unique<Impl>()) {
    (void)screenWidth;
    (void)screenHeight;
    m_impl->window = window;
    m_impl->vk = std::make_unique<render::vk::VkRenderSystem>();
}

RenderSystem::~RenderSystem() = default;

bool RenderSystem::initialize() {
    std::string err;
    if (!m_impl->vk->initialize(m_impl->window, &err)) {
        std::cerr << "[RenderSystem] Vulkan 后端初始化失败: " << err << std::endl;
        return false;
    }
    return true;
}

void RenderSystem::render(ChunkManager& chunkManager,
                          const glm::mat4& view,
                          const glm::mat4& projection,
                          std::shared_ptr<Camera> camera,
                          float deltaTime,
                          Player* player,
                          NetManager* netManager,
                          DroppedItemManager* droppedItems) {
    m_impl->vk->render(chunkManager, view, projection, camera, deltaTime,
                       player, netManager, droppedItems);
}

void RenderSystem::present() {
    m_impl->vk->present();
}

void RenderSystem::setSelectedBlock(const glm::ivec3& blockPos) {
    m_impl->vk->setSelectedBlock(blockPos);
}

void RenderSystem::clearSelectedBlock() {
    m_impl->vk->clearSelectedBlock();
}

void RenderSystem::setLightDirection(const glm::vec3& direction) {
    m_impl->vk->setLightDirection(direction);
}

void RenderSystem::setLightColor(const glm::vec3& color) {
    m_impl->vk->setLightColor(color);
}

void RenderSystem::setLightIntensity(float intensity) {
    m_impl->vk->setLightIntensity(intensity);
}

void RenderSystem::setAmbientColor(const glm::vec3& color) {
    m_impl->vk->setAmbientColor(color);
}

int RenderSystem::getDrawCalls() const {
    return m_impl->vk->getDrawCalls();
}

int RenderSystem::getTotalInstances() const {
    return m_impl->vk->getTotalInstances();
}

int RenderSystem::getFrameIndex() const {
    return m_impl->vk->getFrameIndex();
}

int RenderSystem::getScreenWidth() const {
    return m_impl->vk->getScreenWidth();
}

int RenderSystem::getScreenHeight() const {
    return m_impl->vk->getScreenHeight();
}

float RenderSystem::getSunIntensity() const {
    return m_impl->vk->getSunIntensity();
}

void RenderSystem::initUI() {
    m_impl->vk->initUI();
}

UIManager& RenderSystem::getUIManager() {
    return m_impl->vk->getUIManager();
}

void RenderSystem::onFramebufferResize(int width, int height) {
    m_impl->vk->onFramebufferResize(width, height);
}

void RenderSystem::setScreenSize(int width, int height) {
    m_impl->vk->setScreenSize(width, height);
}

void RenderSystem::toggleWeather() {
    m_impl->vk->toggleWeather();
}

void RenderSystem::emitBlockDebris(const glm::vec3& blockPosition, BlockType blockType, int count) {
    m_impl->vk->emitBlockDebris(blockPosition, blockType, count);
}

int RenderSystem::getParticleCount() const {
    return m_impl->vk->getParticleCount();
}

void RenderSystem::adjustTimeScale(float delta) {
    m_impl->vk->adjustTimeScale(delta);
}

void RenderSystem::toggleSunMoving() {
    m_impl->vk->toggleSunMoving();
}

void RenderSystem::setWorldTime(float hour) {
    m_impl->vk->setWorldTime(hour);
}

void RenderSystem::setSunMoving(bool moving) {
    m_impl->vk->setSunMoving(moving);
}

void RenderSystem::setTimeScale(float s) {
    m_impl->vk->setTimeScale(s);
}

float RenderSystem::getTimeScale() const {
    return m_impl->vk->getTimeScale();
}

float RenderSystem::getWorldTime() const {
    return m_impl->vk->getWorldTime();
}

bool RenderSystem::isSunMoving() const {
    return m_impl->vk->isSunMoving();
}

void RenderSystem::setTimeExternallyDriven(bool v) {
    m_impl->vk->setTimeExternallyDriven(v);
}

bool RenderSystem::isTimeExternallyDriven() const {
    return m_impl->vk->isTimeExternallyDriven();
}

std::vector<std::string> RenderSystem::drainRenderValidationErrors() {
    return m_impl->vk->drainValidationErrors();
}

#if IMC_SHADOW_VSM && IMC_TEST_HARNESS
ShadowDebugContext* RenderSystem::getShadowDebugContext() {
    return m_impl->vk->getShadowDebugContext();
}

TestLightScene* RenderSystem::getTestLights() {
    return m_impl->vk->getTestLights();
}
#endif

#if IMC_TEST_HARNESS
bool RenderSystem::capturePassToPPM(const std::string& pass, const std::string& path,
                                    std::string* err) {
    return m_impl->vk->capturePassToPPM(pass, path, err);
}

bool RenderSystem::dumpVsmState(const std::string& path) {
    return m_impl->vk->dumpVsmState(path);
}

void RenderSystem::requestVsmRebuild() {
    m_impl->vk->requestVsmRebuild();
}
#endif
