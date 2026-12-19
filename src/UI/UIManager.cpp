#include "UIManager.h"
#include "UIHotbar.h"
#include <algorithm>
#include <iostream>

UIComponent::UIComponent(const std::string& id) : id(id) {}

UIComponent::~UIComponent() {}

bool UIComponent::containsPoint(const glm::vec2& point) const {
    glm::vec2 minPos = position - size * anchor;
    glm::vec2 maxPos = minPos + size;
    return point.x >= minPos.x && point.x <= maxPos.x &&
        point.y >= minPos.y && point.y <= maxPos.y;
}

void UIComponent::setPosition(float x, float y) {
    position = glm::vec2(x, y);
}

void UIComponent::setSize(float width, float height) {
    size = glm::vec2(width, height);
}

void UIComponent::setColor(float r, float g, float b, float a) {
    color = glm::vec4(r, g, b, a);
}

void UIComponent::setRotation(float degrees) {
    rotation = degrees;
    transform = glm::rotate(glm::mat4(1.0f), glm::radians(rotation), glm::vec3(0.0f, 0.0f, 1.0f));
}

glm::mat4 UIComponent::calculateTransform() const {
    glm::mat4 result = glm::mat4(1.0f);
    glm::vec2 finalPos = position - size * anchor;
    result = glm::translate(result, glm::vec3(finalPos, 0.0f));
    if (rotation != 0.0f) {
        result = glm::rotate(result, glm::radians(rotation), glm::vec3(0.0f, 0.0f, 1.0f));
    }
    result = glm::scale(result, glm::vec3(size, 1.0f));
    return result;
}

// ============================================================================
// UIRect
// ============================================================================

UIRect::UIRect(const std::string& id) : UIComponent(id) {}
UIRect::~UIRect() {}

// ============================================================================
// UIImage
// ============================================================================

UIImage::UIImage(const std::string& id) : UIComponent(id) {}
UIImage::~UIImage() {}

bool UIImage::containsPoint(const glm::vec2& point) const {
    return UIComponent::containsPoint(point);
}

bool UIImage::loadTextureByFilePath(const std::string& filepath) {
    (void)filepath;
    return false;
}

bool UIImage::loadTextureByHandle(TextureHandle handle) {
    textureOverride = handle;
    textureName.clear();
    return handle.valid();
}

bool UIImage::loadTextureByTextureName(const std::string& texturename) {
    textureName = texturename;
    textureOverride = TextureHandle{};
    return !textureName.empty();
}

// ============================================================================
// UIText
// ============================================================================

UIText::UIText(const std::string& id) : UIComponent(id) {}
UIText::~UIText() {}

void UIText::setText(const std::string& text) {
    this->text = text;
    ++m_textVersion;
    size = glm::vec2(64.0f, 64.0f);
}

bool UIText::loadFont(const std::string& name, const std::string& texturePath,
    const std::string& configPath) {
    (void)name; (void)texturePath; (void)configPath;
    return true;
}

// ============================================================================
// UIButton
// ============================================================================

UIButton::UIButton(const std::string& id) : UIComponent(id) {
    m_background = new UIRect(id + "_bg");
    m_label = new UIText(id + "_label");

    m_background->color = normalColor;
    m_background->borderRadius = borderRadius;
    interactive = true;
}

UIButton::~UIButton() {
    delete m_background;
    delete m_label;
}

void UIButton::setLabel(const std::string& label) {
    this->label = label;
    m_label->setText(label);

    glm::vec2 labelSize = m_label->size;
    m_label->position = glm::vec2(
        (size.x - labelSize.x) * 0.5f,
        (size.y - labelSize.y) * 0.5f
    );
}

void UIButton::update(float deltaTime) {
    (void)deltaTime;
    if (isHovered && !m_isPressed) {
        m_background->color = hoverColor;
    } else if (m_isPressed) {
        m_background->color = pressedColor;
    } else {
        m_background->color = normalColor;
    }
}

void UIButton::onClick() {
    m_isPressed = true;
    if (onClickCallback) {
        onClickCallback();
    }
}

void UIButton::onHoverEnter() {
    isHovered = true;
}

void UIButton::onHoverLeave() {
    isHovered = false;
    m_isPressed = false;
}

// ============================================================================
// UIContainer
// ============================================================================

UIContainer::UIContainer(const std::string& id) : UIComponent(id) {}

UIContainer::~UIContainer() {}

void UIContainer::addComponent(std::shared_ptr<UIComponent> component) {
    m_children.push_back(component);
}

void UIContainer::removeComponent(const std::string& id) {
    m_children.erase(
        std::remove_if(m_children.begin(), m_children.end(),
            [&id](const std::shared_ptr<UIComponent>& comp) {
                return comp->id == id;
            }),
        m_children.end()
    );
}

std::shared_ptr<UIComponent> UIContainer::getComponent(const std::string& id) {
    for (const auto& comp : m_children) {
        if (comp->id == id) {
            return comp;
        }
    }
    return nullptr;
}

void UIContainer::update(float deltaTime) {
    if (!visible) return;
    for (const auto& comp : m_children) {
        comp->update(deltaTime);
    }
}

// ============================================================================
// UIManager
// ============================================================================

UIManager::~UIManager() {
    shutdown();
}

void UIManager::initialize(int screenWidth, int screenHeight) {
    m_screenWidth = screenWidth;
    m_screenHeight = screenHeight;
    std::cout << "UIManager initialized successfully!" << std::endl;
}

void UIManager::shutdown() {
    m_components.clear();
    m_sortedComponents.clear();
}

void UIManager::addComponent(std::shared_ptr<UIComponent> component) {
    m_components[component->id] = component;
    sortComponentsByZIndex();
}

void UIManager::removeComponent(const std::string& id) {
    m_components.erase(id);
    sortComponentsByZIndex();
}

std::shared_ptr<UIComponent> UIManager::getComponent(const std::string& id) {
    auto it = m_components.find(id);
    if (it != m_components.end()) {
        return it->second;
    }
    return nullptr;
}

void UIManager::update(float deltaTime) {
    for (const auto& pair : m_components) {
        if (pair.second->visible) {
            pair.second->update(deltaTime);
        }
    }
}

void UIManager::handleMouseClick(float x, float y) {
    glm::vec2 uiPoint = screenToUIPoint(x, y);

    std::shared_ptr<UIComponent> clickedComponent = nullptr;
    for (auto it = m_sortedComponents.rbegin(); it != m_sortedComponents.rend(); ++it) {
        auto component = *it;
        if (component->visible && component->interactive &&
            component->containsPoint(uiPoint)) {
            clickedComponent = component;
            break;
        }
    }

    if (clickedComponent) {
        clickedComponent->onClick();
        m_pressedComponent = clickedComponent;
    }
}

void UIManager::handleMouseMove(float x, float y) {
    glm::vec2 uiPoint = screenToUIPoint(x, y);

    std::shared_ptr<UIComponent> hoveredComponent = nullptr;
    for (auto it = m_sortedComponents.rbegin(); it != m_sortedComponents.rend(); ++it) {
        auto component = *it;
        if (component->visible && component->interactive &&
            component->containsPoint(uiPoint)) {
            hoveredComponent = component;
            break;
        }
    }

    if (hoveredComponent != m_hoveredComponent) {
        if (m_hoveredComponent) {
            m_hoveredComponent->onHoverLeave();
        }
        if (hoveredComponent) {
            hoveredComponent->onHoverEnter();
        }
        m_hoveredComponent = hoveredComponent;
    }
}

void UIManager::handleMouseScroll(float xoffset, float yoffset) {
    (void)xoffset;
    for (const auto& pair : m_components) {
        auto component = pair.second;
        if (auto hotbar = std::dynamic_pointer_cast<UIHotbar>(component)) {
            hotbar->scroll(yoffset);
        }
    }
}

void UIManager::onScreenResize(int width, int height) {
    m_screenWidth = width;
    m_screenHeight = height;
}

glm::mat4 UIManager::getProjectionMatrix() const {
    return glm::ortho(0.0f, (float)m_screenWidth,
        0.0f, (float)m_screenHeight,
        -1.0f, 1.0f);
}

glm::vec2 UIManager::screenToUIPoint(float screenX, float screenY) const {
    float uiX = screenX;
    float uiY = m_screenHeight - screenY;
    return glm::vec2(uiX, uiY);
}

void UIManager::sortComponentsByZIndex() {
    m_sortedComponents.clear();
    for (const auto& pair : m_components) {
        m_sortedComponents.push_back(pair.second);
    }

    std::sort(m_sortedComponents.begin(), m_sortedComponents.end(),
        [](const std::shared_ptr<UIComponent>& a,
            const std::shared_ptr<UIComponent>& b) {
                return a->zIndex < b->zIndex;
        });
}

bool UIManager::checkComponentInteraction(const glm::vec2& point,
    std::shared_ptr<UIComponent>& result) {
    for (auto it = m_sortedComponents.rbegin(); it != m_sortedComponents.rend(); ++it) {
        auto component = *it;
        if (component->visible && component->interactive &&
            component->containsPoint(point)) {
            result = component;
            return true;
        }
    }
    return false;
}
