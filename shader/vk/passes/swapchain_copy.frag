#version 460

// 最终合成色拷贝到交换链的全屏片元着色器（对应 GL 末尾 glBlitFramebuffer）。
// 输入：set 0 binding 0 联合采样器（TAA 开启时为 TAA 历史 RGBA16F，关闭时为 compositeColor）。
// 配合 hbao.vert（全屏三角形）使用。

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 FragColor;

layout(set = 0, binding = 0) uniform sampler2D srcTex;

void main() {
    FragColor = vec4(texture(srcTex, vUV).rgb, 1.0);
}
