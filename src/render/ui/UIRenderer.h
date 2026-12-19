#pragma once
#include "../gl/GLCommon.h"
#include "../gl/Shader.h"
#include <unordered_map>
#include <cstdint>

class UIManager;
class UIComponent;
class UIRect;
class UIImage;
class UIText;
class UINumber;
class UIButton;

// ── UI 渲染器（GL 实现）─────────────────────────────────────────────
// 数据层（src/UI/）只保存 UI 组件树与状态；本类负责遍历组件树并发出 GL 绘制。
// 纹理来源：TextureMgr（按名）或组件持有的 TextureHandle（如方块物品图标）；
// UINumber / UIText 的 CPU 像素数据在这里缓存上传为 GL 纹理。
class UIRenderer {
public:
    UIRenderer();
    ~UIRenderer();

    bool initialize();
    void shutdown();

    void render(UIManager& ui, int screenWidth, int screenHeight);

private:
    struct CachedTexture {
        GLuint tex = 0;
        uint32_t version = 0;
        int lastFrame = 0;
    };

    Shader m_uiShader{ {
        { GL_VERTEX_SHADER,   "shader/ui.vert" },
        { GL_FRAGMENT_SHADER, "shader/ui.frag" }
    } };
    GLuint m_vao = 0, m_vbo = 0, m_ebo = 0;
    bool m_initialized = false;
    int m_frame = 0;

    std::unordered_map<const UINumber*, CachedTexture> m_numberTextures;
    std::unordered_map<const UIText*, CachedTexture> m_textTextures;

    void drawComponent(const UIComponent* c, const glm::mat4& projection);
    void drawRect(const UIRect* rect, const glm::mat4& projection);
    void drawImage(const UIImage* image, const glm::mat4& projection);
    void drawText(const UIText* text, const glm::mat4& projection);
    void drawNumber(const UINumber* number, const glm::mat4& projection);

    GLuint ensureNumberTexture(const UINumber* number);
    GLuint ensureTextTexture(const UIText* text);
    void cleanupStaleTextures();
    void drawQuad();
};
