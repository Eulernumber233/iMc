#version 460

// 选中方块描边片元着色器（Vulkan 版，对应 GL 的 shader/outline.frag）。
// push p0 = outlineColor; p1.x = time

layout(location = 0) in float vPulseFactor;
layout(location = 0) out vec4 FragColor;

layout(push_constant) uniform Push {
    mat4 model;
    vec4 p0;
    vec4 p1;
} pc;

void main() {
    vec3 color = pc.p0.rgb;
    float pulse = sin(pc.p1.x * 2.0) * 0.1 + 0.9;
    color = color * pulse;
    float edgeDarken = 0.8 + vPulseFactor * 0.2;
    color = color * edgeDarken;
    FragColor = vec4(color, 1.0);
}
