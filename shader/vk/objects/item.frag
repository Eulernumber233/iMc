#version 460

// 挤出 2D 物品片元着色器（Vulkan 版，对应 GL 的 shader/item.frag）。

layout(location = 0) in vec3 vNormal;
layout(location = 1) in vec2 vTexCoords;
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

layout(set = 1, binding = 0) uniform sampler2D texture_diffuse1;

void main() {
    vec4 tex = texture(texture_diffuse1, vTexCoords);
    if (tex.a < 0.5) discard;

    vec3 N = normalize(vNormal);
    float diff = max(dot(N, normalize(-u.sunDir.xyz)), 0.0);
    float lit = 0.55 + 0.45 * diff;
    FragColor = vec4(tex.rgb * lit, 1.0);
}
