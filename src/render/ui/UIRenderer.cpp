#include "UIRenderer.h"
#include "../../UI/UIManager.h"
#include "../../UI/UIHotbar.h"
#include "../../UI/UIInventory.h"
#include "../../UI/UISlot.h"
#include "../../UI/UINumber.h"
#include "../gl/TextureMgr.h"
#include <vector>

UIRenderer::UIRenderer() {}

UIRenderer::~UIRenderer() {
    shutdown();
}

bool UIRenderer::initialize() {
    if (m_initialized) return true;

    float vertices[] = {
        0.0f, 1.0f,   0.0f, 0.0f,
        0.0f, 0.0f,   0.0f, 1.0f,
        1.0f, 0.0f,   1.0f, 1.0f,
        1.0f, 1.0f,   1.0f, 0.0f
    };
    unsigned int indices[] = { 0, 1, 2, 0, 2, 3 };

    glGenVertexArrays(1, &m_vao);
    glGenBuffers(1, &m_vbo);
    glGenBuffers(1, &m_ebo);

    glBindVertexArray(m_vao);
    glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);

    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
        (void*)(2 * sizeof(float)));
    glEnableVertexAttribArray(1);
    glBindVertexArray(0);

    m_uiShader.setInt("uTexture", 0);
    m_initialized = true;
    return true;
}

void UIRenderer::shutdown() {
    for (auto& kv : m_numberTextures) {
        if (kv.second.tex) glDeleteTextures(1, &kv.second.tex);
    }
    m_numberTextures.clear();
    for (auto& kv : m_textTextures) {
        if (kv.second.tex) glDeleteTextures(1, &kv.second.tex);
    }
    m_textTextures.clear();

    if (m_vao) { glDeleteVertexArrays(1, &m_vao); m_vao = 0; }
    if (m_vbo) { glDeleteBuffers(1, &m_vbo); m_vbo = 0; }
    if (m_ebo) { glDeleteBuffers(1, &m_ebo); m_ebo = 0; }
    m_initialized = false;
}

void UIRenderer::drawQuad() {
    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, 0);
}

void UIRenderer::render(UIManager& ui, int screenWidth, int screenHeight) {
    if (!m_initialized) return;
    const auto& components = ui.getSortedComponents();
    if (components.empty()) return;

    ++m_frame;
    glm::mat4 projection = glm::ortho(0.0f, (float)screenWidth,
        0.0f, (float)screenHeight, -1.0f, 1.0f);

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_DEPTH_TEST);

    m_uiShader.use();
    m_uiShader.setInt("uTexture", 0);
    glActiveTexture(GL_TEXTURE0);
    glBindVertexArray(m_vao);

    for (const auto& component : components) {
        if (component && component->visible) {
            drawComponent(component.get(), projection);
        }
    }

    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glEnable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);

    cleanupStaleTextures();
}

void UIRenderer::cleanupStaleTextures() {
    for (auto it = m_numberTextures.begin(); it != m_numberTextures.end(); ) {
        if (it->second.lastFrame != m_frame) {
            if (it->second.tex) glDeleteTextures(1, &it->second.tex);
            it = m_numberTextures.erase(it);
        } else ++it;
    }
    for (auto it = m_textTextures.begin(); it != m_textTextures.end(); ) {
        if (it->second.lastFrame != m_frame) {
            if (it->second.tex) glDeleteTextures(1, &it->second.tex);
            it = m_textTextures.erase(it);
        } else ++it;
    }
}

void UIRenderer::drawComponent(const UIComponent* c, const glm::mat4& projection) {
    if (!c || !c->visible) return;

    // UIContainer（含 UISlot）先把容器平移乘进 projection，再递归绘制子组件
    if (const auto* container = dynamic_cast<const UIContainer*>(c)) {
        for (const auto& child : container->m_children) {
            if (!child || !child->visible) continue;
            glm::vec2 finalPos = container->position - container->size * container->anchor;
            glm::mat4 containerTransform = glm::translate(glm::mat4(1.0f),
                glm::vec3(finalPos, 0.0f));
            glm::mat4 combinedProjection = projection * containerTransform;
            drawComponent(child.get(), combinedProjection);
        }
        return;
    }

    if (const auto* button = dynamic_cast<const UIButton*>(c)) {
        button->m_background->position = button->position;
        button->m_background->size = button->size;
        button->m_background->visible = button->visible;
        drawRect(button->m_background, projection);

        if (!button->label.empty()) {
            button->m_label->position = button->position + glm::vec2(
                (button->size.x - button->m_label->size.x) * 0.5f,
                (button->size.y - button->m_label->size.y) * 0.5f);
            button->m_label->visible = button->visible;
            drawText(button->m_label, projection);
        }
        return;
    }

    if (const auto* rect = dynamic_cast<const UIRect*>(c)) {
        drawRect(rect, projection);
        return;
    }
    if (const auto* image = dynamic_cast<const UIImage*>(c)) {
        drawImage(image, projection);
        return;
    }
    if (const auto* number = dynamic_cast<const UINumber*>(c)) {
        drawNumber(number, projection);
        return;
    }
    if (const auto* text = dynamic_cast<const UIText*>(c)) {
        drawText(text, projection);
        return;
    }
}

void UIRenderer::drawRect(const UIRect* rect, const glm::mat4& projection) {
    if (!rect->visible) return;
    glm::mat4 model = rect->calculateTransform();

    m_uiShader.setMat4("uProjection", projection);
    m_uiShader.setMat4("uTransform", model);
    m_uiShader.setVec4("uColor", rect->color);
    m_uiShader.setFloat("uAlpha", rect->alpha);
    m_uiShader.setInt("uHasTexture", 0);
    m_uiShader.setInt("uIsText", 0);
    m_uiShader.setInt("uIsRounded", rect->borderRadius > 0.0f ? 1 : 0);

    if (rect->borderRadius > 0.0f) {
        m_uiShader.setVec2("uSize", rect->size);
        m_uiShader.setFloat("uRadius", rect->borderRadius);
    }
    drawQuad();
}

void UIRenderer::drawImage(const UIImage* image, const glm::mat4& projection) {
    if (!image->visible || !image->hasTexture()) return;

    GLuint texture = 0;
    if (image->textureOverride.valid()) {
        texture = image->textureOverride.id;
    } else {
        texture = TextureMgr::GetInstance()->GetTexture2D(image->textureName);
    }
    if (texture == 0) return;

    glm::mat4 model = image->calculateTransform();

    m_uiShader.setMat4("uProjection", projection);
    m_uiShader.setMat4("uTransform", model);
    m_uiShader.setVec4("uColor", image->color);
    m_uiShader.setFloat("uAlpha", image->alpha);
    m_uiShader.setInt("uHasTexture", 1);
    m_uiShader.setInt("uIsText", 0);
    m_uiShader.setInt("uIsRounded", 0);

    glBindTexture(GL_TEXTURE_2D, texture);
    drawQuad();
}

GLuint UIRenderer::ensureNumberTexture(const UINumber* number) {
    if (!number || number->m_pixels.empty() || number->m_texW <= 0 || number->m_texH <= 0)
        return 0;

    CachedTexture& entry = m_numberTextures[number];
    if (entry.tex == 0 || entry.version != number->m_textureVersion) {
        if (entry.tex) glDeleteTextures(1, &entry.tex);
        glGenTextures(1, &entry.tex);
        glBindTexture(GL_TEXTURE_2D, entry.tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, number->m_texW, number->m_texH, 0,
            GL_RGBA, GL_UNSIGNED_BYTE, number->m_pixels.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        entry.version = number->m_textureVersion;
    }
    entry.lastFrame = m_frame;
    return entry.tex;
}

GLuint UIRenderer::ensureTextTexture(const UIText* text) {
    if (!text) return 0;

    CachedTexture& entry = m_textTextures[text];
    if (entry.tex == 0 || entry.version != text->m_textVersion) {
        if (entry.tex) glDeleteTextures(1, &entry.tex);
        glGenTextures(1, &entry.tex);
        glBindTexture(GL_TEXTURE_2D, entry.tex);

        const int texSize = 64;
        std::vector<unsigned char> pixels(texSize * texSize * 4, 255);
        for (int i = 0; i < (int)text->text.length() && i < 8; i++) {
            int x = i * 8;
            for (int y = 20; y < 44; y++) {
                int idx = (y * texSize + x + 2) * 4;
                pixels[idx] = 0;
                pixels[idx + 1] = 0;
                pixels[idx + 2] = 0;
                pixels[idx + 3] = 255;
            }
        }
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, texSize, texSize, 0,
            GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        glGenerateMipmap(GL_TEXTURE_2D);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        entry.version = text->m_textVersion;
    }
    entry.lastFrame = m_frame;
    return entry.tex;
}

void UIRenderer::drawText(const UIText* text, const glm::mat4& projection) {
    if (!text->visible || text->text.empty()) return;
    GLuint texture = ensureTextTexture(text);
    if (texture == 0) return;

    glm::mat4 model = text->calculateTransform();

    m_uiShader.setMat4("uProjection", projection);
    m_uiShader.setMat4("uTransform", model);
    m_uiShader.setVec4("uColor", text->color);
    m_uiShader.setFloat("uAlpha", text->alpha);
    m_uiShader.setInt("uHasTexture", 1);
    m_uiShader.setInt("uIsText", 1);
    m_uiShader.setInt("uIsRounded", 0);
    m_uiShader.setVec4("uTextColor", text->textColor);

    glBindTexture(GL_TEXTURE_2D, texture);
    drawQuad();
}

void UIRenderer::drawNumber(const UINumber* number, const glm::mat4& projection) {
    if (!number->visible) return;
    GLuint texture = ensureNumberTexture(number);
    if (texture == 0) return;

    glm::mat4 model = number->calculateTransform();

    m_uiShader.setMat4("uProjection", projection);
    m_uiShader.setMat4("uTransform", model);
    m_uiShader.setVec4("uColor", glm::vec4(1.0f));
    m_uiShader.setFloat("uAlpha", number->alpha);
    m_uiShader.setInt("uHasTexture", 1);
    m_uiShader.setInt("uIsText", 0);
    m_uiShader.setInt("uIsRounded", 0);

    glBindTexture(GL_TEXTURE_2D, texture);
    drawQuad();
}
