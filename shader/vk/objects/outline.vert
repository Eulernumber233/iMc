#version 460

// 选中方块描边顶点着色器（Vulkan 版，对应 GL 的 shader/outline.vert）。
// push p1 = (time, pulseSpeed, pulseIntensity, enablePulse)

layout(std140, set = 0, binding = 0) uniform ForwardUniforms {
    mat4 view;
    mat4 projection;
    mat4 viewProj;
    vec4 cameraPos;
    vec4 sunDir;
    vec4 sunAmbient;
    vec4 sunDiffuse;
    vec4 sunParams;
    mat4 cascadeLightMatrix[4];
    vec4 cascadeSplitView;
    vec4 cascadeWorldExtent;
    vec4 shadowParams;
    vec4 pcssParams;
} u;

layout(push_constant) uniform Push {
    mat4 model;
    vec4 p0;
    vec4 p1;
} pc;

layout(location = 0) in vec3 aPos;
layout(location = 0) out float vPulseFactor;

void main() {
    float pulse = 1.0;
    if (pc.p1.w > 0.5) {
        pulse = 1.0 + sin(pc.p1.x * pc.p1.y) * pc.p1.z;
    }
    vec3 scaledPos = aPos * pulse;
    vPulseFactor = pulse;
    gl_Position = u.projection * u.view * pc.model * vec4(scaledPos, 1.0);
}
