#version 460 core
// ─────────────────────────────────────────────────────────────
// VSM 移植 · M0 测试实体片元着色器（TestLights.cpp 使用）
// uKind=0：自发光球（不透明，颜色 × 强度，加一点边缘增亮）
// uKind=1：点光 gizmo（半透明球，边缘更亮，深度写入由 CPU 关闭）
// ─────────────────────────────────────────────────────────────
in vec3 vWorldPos;
in vec3 vNormalWorld;

uniform vec3  uColor;
uniform float uIntensity;
uniform vec3  uViewPos;
uniform int   uKind;   // 0 = emissive, 1 = gizmo

out vec4 FragColor;

void main() {
    vec3 N = normalize(vNormalWorld);
    vec3 V = normalize(uViewPos - vWorldPos);
    float facing = max(dot(N, V), 0.0);

    if (uKind == 0) {
        // 自发光：主体 × 强度，加轻微边缘亮环让球体更“发光”
        float rim = pow(1.0 - facing, 2.0);
        vec3 c = uColor * uIntensity * (0.85 + 0.35 * rim);
        FragColor = vec4(c, 1.0);
    } else {
        // 半透明 gizmo：边缘更不透明，中心几乎透明，避免挡住场景
        float a = 0.12 + 0.45 * pow(1.0 - facing, 3.0);
        FragColor = vec4(uColor * max(uIntensity, 0.25), a);
    }
}
