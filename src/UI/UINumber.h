#pragma once
#include "UIManager.h"
#include <cstdint>
#include <vector>

// ── 数字显示组件 ────────────────────────────────────────────────
// 用内置 3x5 像素字体把一个整数烘焙成一张小 RGBA 像素数据（白字 + 黑色投影）。
// CPU 侧只保留像素缓冲 + 版本号；实际 GL 纹理由 src/render/ui/UIRenderer 缓存上传。
class UINumber : public UIComponent {
public:
    explicit UINumber(const std::string& id);
    ~UINumber() override = default;

    // 设置要显示的数值；<=1 时隐藏（原版数量为 1 不显示角标）
    void setValue(int v);
    int  getValue() const { return m_value; }

    // 每字体像素在屏幕上的缩放（决定角标大小）
    void setPixelScale(float s);

private:
    int    m_value = 0;
    float  m_pixelScale = 2.0f;
    glm::vec2 m_texPixels = glm::vec2(0.0f); // 纹理像素尺寸（含投影 +1）

    std::vector<uint8_t> m_pixels; // RGBA8 像素数据
    int m_texW = 0, m_texH = 0;
    uint32_t m_textureVersion = 0; // 每次重建自增，渲染层据此刷新 GL 纹理

    void rebuild();

    friend class UIRenderer;
    friend class render::vk::VkUIRenderer;
};
