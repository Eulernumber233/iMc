#version 460

// 正向模型顶点着色器（Vulkan 版，对应 GL 的 shader/mode.vert）。
// 玩家模型 / 远程玩家 / 第一人称手臂 / 自定义 OBJ 物品共用。
// 描述符约定：set 0 = ForwardUniforms UBO；push constant = { model, p0, p1 }。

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
layout(location = 3) in vec3 aTangent;
layout(location = 4) in vec3 aBitangent;

layout(location = 0) out vec3 vWorldPos;
layout(location = 1) out vec3 vNormal;
layout(location = 2) out vec2 vTexCoord;
layout(location = 3) out vec3 vTangent;
layout(location = 4) out vec3 vBitangent;

void main() {
    vec4 worldPos = pc.model * vec4(aPos, 1.0);
    vWorldPos = worldPos.xyz;
    vNormal = normalize(mat3(transpose(inverse(pc.model))) * aNormal);
    vTexCoord = aTexCoords;

    vec3 T = normalize(mat3(pc.model) * aTangent);
    vec3 B = normalize(mat3(pc.model) * aBitangent);
    vec3 N = normalize(vNormal);
    T = normalize(T - dot(T, N) * N);
    B = normalize(cross(N, T));
    vTangent = T;
    vBitangent = B;

    gl_Position = u.projection * u.view * worldPos;
}
