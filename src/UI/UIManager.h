#pragma once
#include "../core.h"
#include "../Handles.h"
#include <vector>
#include <unordered_map>
#include <memory>
#include <string>
#include <functional>

class UIRenderer; // 渲染层（src/render/ui/UIRenderer）负责实际的 GL 绘制
namespace render::vk { class VkUIRenderer; } // Vulkan 渲染层（src/render/vk/ui/VkUIRenderer）

// ── UI 数据/布局/交互层 ──────────────────────────────────────────────
// 这里只保存组件树、位置/尺寸/颜色/纹理引用与输入命中逻辑，不接触任何 GPU API。
// 真正的绘制由 src/render/ui/UIRenderer.cpp 遍历组件树完成。
class UIComponent {
public:
    explicit UIComponent(const std::string& id);
    virtual ~UIComponent();

    std::string id;
    glm::vec2 position = glm::vec2(0.0f);
    glm::vec2 size = glm::vec2(100.0f, 50.0f);
    glm::vec4 color = glm::vec4(1.0f);
    float alpha = 1.0f;
    bool visible = true;
    bool interactive = false;
    int zIndex = 0;

    glm::mat4 transform = glm::mat4(1.0f);
    float rotation = 0.0f;

    glm::vec2 anchor = glm::vec2(0.0f);

    virtual void update(float deltaTime) {}

    virtual bool containsPoint(const glm::vec2& point) const;
    virtual void onClick() {}
    virtual void onHoverEnter() {}
    virtual void onHoverLeave() {}

    void setPosition(float x, float y);
    void setSize(float width, float height);
    void setColor(float r, float g, float b, float a = 1.0f);
    void setRotation(float degrees);

protected:
    glm::mat4 calculateTransform() const;
    bool isHovered = false;

    friend class UIRenderer;
    friend class render::vk::VkUIRenderer;
};

class UIRect : public UIComponent {
public:
    explicit UIRect(const std::string& id);
    ~UIRect() override;

    float borderRadius = 0.0f;
    bool filled = true;
    float borderWidth = 1.0f;
    glm::vec4 borderColor = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
};

class UIImage : public UIComponent {
public:
    explicit UIImage(const std::string& id);
    ~UIImage() override;

    // 纹理来源：textureOverride 有效时优先（如方块物品等距图标），否则按 textureName
    // 由渲染层的 TextureMgr 解析。二者都是 API 中立的引用，不含 GLuint。
    std::string textureName;
    TextureHandle textureOverride;

    glm::vec4 textureRect = glm::vec4(0.0f, 0.0f, 1.0f, 1.0f);
    bool preserveAspectRatio = false;

    bool hasTexture() const { return textureOverride.valid() || !textureName.empty(); }
    bool containsPoint(const glm::vec2& point) const override;

    bool loadTextureByFilePath(const std::string& filepath);
    bool loadTextureByHandle(TextureHandle handle);
    bool loadTextureByTextureName(const std::string& texture_name);
};

class UIText : public UIComponent {
public:
    explicit UIText(const std::string& id);
    ~UIText() override;

    std::string text;
    std::string fontName = "default";
    float fontSize = 16.0f;
    glm::vec4 textColor = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);

    void setText(const std::string& text);

    static bool loadFont(const std::string& name, const std::string& texturePath,
        const std::string& configPath);

private:
    uint32_t m_textVersion = 0; // 文本变化版本号（渲染层据此重建缓存纹理）
    friend class UIRenderer;
    friend class render::vk::VkUIRenderer;
};

class UIButton : public UIComponent {
public:
    explicit UIButton(const std::string& id);
    ~UIButton() override;

    std::string label;
    glm::vec4 normalColor = glm::vec4(0.2f, 0.2f, 0.8f, 1.0f);
    glm::vec4 hoverColor = glm::vec4(0.3f, 0.3f, 0.9f, 1.0f);
    glm::vec4 pressedColor = glm::vec4(0.1f, 0.1f, 0.7f, 1.0f);
    float borderRadius = 5.0f;

    std::function<void()> onClickCallback;

    void setLabel(const std::string& label);
    void update(float deltaTime) override;
    void onClick() override;
    void onHoverEnter() override;
    void onHoverLeave() override;

private:
    UIRect* m_background;
    UIText* m_label;
    bool m_isPressed = false;

    friend class UIRenderer;
    friend class render::vk::VkUIRenderer;
};

class UIContainer : public UIComponent {
public:
    explicit UIContainer(const std::string& id);
    ~UIContainer() override;

    void addComponent(std::shared_ptr<UIComponent> component);
    void removeComponent(const std::string& id);
    std::shared_ptr<UIComponent> getComponent(const std::string& id);

    void update(float deltaTime) override;

    template<typename T>
    std::vector<std::shared_ptr<T>> getComponentsOfType() {
        std::vector<std::shared_ptr<T>> result;
        for (const auto& comp : m_children) {
            if (auto typed = std::dynamic_pointer_cast<T>(comp)) {
                result.push_back(typed);
            }
        }
        return result;
    }

private:
    std::vector<std::shared_ptr<UIComponent>> m_children;

    friend class UIRenderer;
    friend class render::vk::VkUIRenderer;
};

class UIManager {
public:
    UIManager() = default;
    ~UIManager();

    void initialize(int screenWidth, int screenHeight);
    void shutdown();

    void addComponent(std::shared_ptr<UIComponent> component);
    void removeComponent(const std::string& id);
    std::shared_ptr<UIComponent> getComponent(const std::string& id);

    void update(float deltaTime);
    // 排序后的可见组件列表（渲染层 UIRenderer 遍历绘制）
    const std::vector<std::shared_ptr<UIComponent>>& getSortedComponents() const {
        return m_sortedComponents;
    }

    void handleMouseClick(float x, float y);
    void handleMouseMove(float x, float y);
    void handleMouseScroll(float xoffset, float yoffset);

    void onScreenResize(int width, int height);

    glm::mat4 getProjectionMatrix() const;

    glm::vec2 screenToUIPoint(float screenX, float screenY) const;

private:
    int m_screenWidth = 0;
    int m_screenHeight = 0;

    std::unordered_map<std::string, std::shared_ptr<UIComponent>> m_components;
    std::vector<std::shared_ptr<UIComponent>> m_sortedComponents;

    std::shared_ptr<UIComponent> m_hoveredComponent = nullptr;
    std::shared_ptr<UIComponent> m_pressedComponent = nullptr;

    void sortComponentsByZIndex();
    bool checkComponentInteraction(const glm::vec2& point,
        std::shared_ptr<UIComponent>& result);
};
