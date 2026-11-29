#version 460 core
// ─────────────────────────────────────────────────────────────
// VSM 移植 · M0 测试实体球体顶点着色器（TestLights.cpp 使用）
// 无光照；只把世界坐标/法线传给片元做自发光与 gizmo 边缘衰减。
// ─────────────────────────────────────────────────────────────
layout (location = 0) in vec3 aPos;
layout (location = 1) in vec3 aNormal;

uniform mat4 model;
uniform mat4 view;
uniform mat4 projection;

out vec3 vWorldPos;
out vec3 vNormalWorld;

void main() {
    vec4 worldPos = model * vec4(aPos, 1.0);
    vWorldPos = worldPos.xyz;
    vNormalWorld = mat3(transpose(inverse(model))) * aNormal;
    gl_Position = projection * view * worldPos;
}
