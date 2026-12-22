#version 460

// 正向模型阴影深度顶点着色器（Vulkan 版，对应 GL 的 shader/model_depth.vert）。
// push constant 的 model 字段由 CPU 预乘为 lightVP * modelMatrix。
// 光空间矩阵使用 RH + ZO 正交（无相机 Y 翻转），深度管线使用 CW + BACK。

layout(push_constant) uniform Push {
    mat4 model;
    vec4 p0;
    vec4 p1;
} pc;

layout(location = 0) in vec3 aPos;

void main() {
    gl_Position = pc.model * vec4(aPos, 1.0);
}
