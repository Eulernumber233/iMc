#version 460

// 测试实体球体片元着色器（Vulkan 版，对应 GL 的 shader/test_light.frag）。
// push p0 = (color.rgb, intensity); p1.x = kind (0 = emissive, 1 = point gizmo)

layout(location = 0) in vec3 vWorldPos;
layout(location = 1) in vec3 vNormalWorld;
layout(location = 0) out vec4 FragColor;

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

void main() {
    vec3 N = normalize(vNormalWorld);
    vec3 V = normalize(u.cameraPos.xyz - vWorldPos);
    float facing = max(dot(N, V), 0.0);
    vec3 color = pc.p0.rgb;
    float intensity = pc.p0.w;
    int kind = int(pc.p1.x);

    if (kind == 0) {
        float rim = pow(1.0 - facing, 2.0);
        vec3 c = color * intensity * (0.85 + 0.35 * rim);
        FragColor = vec4(c, 1.0);
    } else {
        float a = 0.12 + 0.45 * pow(1.0 - facing, 3.0);
        FragColor = vec4(color * max(intensity, 0.25), a);
    }
}
