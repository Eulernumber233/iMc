#version 460

// AO 轻量空间模糊（Vulkan 版，对应 GL 的 shader/hbao_blur.frag）。
// 4x4 box blur：匹配 4x4 噪声的 tiling 周期，清理时域累积后的残留颗粒。

layout(location = 0) in vec2 vUV;
layout(location = 0) out float FragColor;

layout(set = 1, binding = 0) uniform sampler2D aoInput;  // RG16F（r=AO, g=sky）

void main() {
    // 天空像素直接输出 1：不做 16 次采样
    vec2 c = texture(aoInput, vUV).rg;
    if (c.g > 0.5) { FragColor = 1.0; return; }

    vec2 texelSize = 1.0 / vec2(textureSize(aoInput, 0));
    float result = 0.0;

    // 采样 [-2, -1, 0, 1] × [-2, -1, 0, 1] = 16 个点（4×4 均匀权重）
    for (int x = -2; x < 2; ++x) {
        for (int y = -2; y < 2; ++y) {
            vec2 offset = vec2(float(x), float(y)) * texelSize;
            result += texture(aoInput, vUV + offset).r;
        }
    }
    FragColor = result / 16.0;
}
