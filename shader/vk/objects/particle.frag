#version 460

// 粒子片元着色器（Vulkan 版）：颜色与透明度由 CPU 按生命周期预计算。

layout(location = 0) in vec4 vColor;
layout(location = 0) out vec4 FragColor;

void main() {
    FragColor = vColor;
}
