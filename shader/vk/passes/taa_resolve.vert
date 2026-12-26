#version 460

// TAA resolve 全屏三角形顶点着色器（Vulkan 版，对应 GL 的 shader/taa_resolve.vert）。
// 不绑定顶点缓冲；gl_VertexIndex 0/1/2 -> UV (0,0)/(2,0)/(0,2)。
// 与 hbao.vert 约定一致：Vulkan 正高度 viewport 下 NDC y=-1 对应帧缓冲顶部，vUV.y=0 为顶部。

layout(location = 0) out vec2 vUV;

void main() {
    vec2 uv = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    vUV = uv;
    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
