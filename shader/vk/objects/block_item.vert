#version 460

// 方块物品立方体顶点着色器（Vulkan 版，对应 GL 的 shader/block_item.vert）。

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
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aTexCoords;
layout(location = 3) in float aLayer;

layout(location = 0) out vec3 vNormal;
layout(location = 1) out vec3 vTexCoords; // xy = 面内 uv, z = 纹理层

void main() {
    vNormal = normalize(mat3(transpose(inverse(pc.model))) * aNormal);
    vTexCoords = vec3(aTexCoords, aLayer);
    gl_Position = u.projection * u.view * pc.model * vec4(aPos, 1.0);
}
