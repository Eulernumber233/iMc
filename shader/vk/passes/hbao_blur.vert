#version 460

// AO 模糊 / 全屏三角形顶点着色器（Vulkan 版，对应 GL 的 shader/hbao_blur.vert）。

layout(location = 0) out vec2 vUV;

void main() {
    vec2 uv = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    vUV = uv;
    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
