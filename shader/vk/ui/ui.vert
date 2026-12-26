#version 460
// Vulkan UI 批处理顶点着色器：CPU 已把组件层级变换烘焙为 Vulkan NDC 坐标。
layout(location = 0) in vec2 inPos;      // 已变换的 Vulkan NDC 坐标
layout(location = 1) in vec2 inUV;       // 纹理坐标（(0,0) 对应图像左上）
layout(location = 2) in vec4 inColor;    // rgb = 颜色 / 文本色, a = 最终透明度
layout(location = 3) in vec4 inRect;     // xy = 元素像素尺寸, z = 圆角半径, w = 标志(1=文本,2=圆角)
layout(location = 4) in vec2 inLocal;    // 元素局部像素坐标（左下角为原点）

layout(location = 0) out vec2 vUV;
layout(location = 1) out vec4 vColor;
layout(location = 2) out vec4 vRect;
layout(location = 3) out vec2 vLocal;

void main() {
    gl_Position = vec4(inPos, 0.0, 1.0);
    vUV = inUV;
    vColor = inColor;
    vRect = inRect;
    vLocal = inLocal;
}
