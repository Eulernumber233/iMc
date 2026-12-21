#version 460

// 阴影时域累积（Vulkan 版，对应 GL 的 shader/shadow_accumulate.frag）。
// 与 GL 版一致，差异：Vulkan 深度 [0,1]（worldFromDepth 的 clip.z 直接取深度）；
// 显式描述符：set 0 = ShadowAccumUniforms，set 1 = shadowVisCurr / shadowVisHist / depthTex。

layout(location = 0) in vec2 vUV;
layout(location = 0) out float FragColor;

layout(std140, set = 0, binding = 0) uniform ShadowAccumUniforms {
    mat4 invViewProj;
    mat4 prevViewProj;
    vec4 screenSize;    // xy = 屏幕尺寸, z = frameIndex（0 = 无历史）
} u;

layout(set = 1, binding = 0) uniform sampler2D shadowVisCurr;
layout(set = 1, binding = 1) uniform sampler2D shadowVisHist;
layout(set = 1, binding = 2) uniform sampler2D depthTex;

vec3 worldFromDepth(vec2 uv, float depth) {
    vec4 clip = vec4(uv * 2.0 - 1.0, depth, 1.0);
    vec4 world = u.invViewProj * clip;
    return world.xyz / world.w;
}

void main() {
    float curr = texture(shadowVisCurr, vUV).r;

    int frameIndex = int(u.screenSize.z);
    if (frameIndex == 0) { FragColor = curr; return; }

    float d = texture(depthTex, vUV).r;
    if (d >= 1.0) { FragColor = curr; return; }   // 天空，无历史

    vec3 worldPos = worldFromDepth(vUV, d);
    vec4 prevClip = u.prevViewProj * vec4(worldPos, 1.0);
    vec2 prevUV = (prevClip.xy / prevClip.w) * 0.5 + 0.5;

    if (any(lessThan(prevUV, vec2(0.0))) || any(greaterThan(prevUV, vec2(1.0)))) {
        FragColor = curr; return;
    }

    float hist = texture(shadowVisHist, prevUV).r;

    // 邻域 clamp：用当前帧 3x3 邻域 min/max 框住历史
    vec2 texel = 1.0 / u.screenSize.xy;
    float nmin = curr, nmax = curr;
    for (int x = -1; x <= 1; ++x) {
        for (int y = -1; y <= 1; ++y) {
            if (x == 0 && y == 0) continue;
            float n = texture(shadowVisCurr, vUV + vec2(x, y) * texel).r;
            nmin = min(nmin, n);
            nmax = max(nmax, n);
        }
    }
    hist = clamp(hist, nmin, nmax);

    float motionPixels = length((prevUV - vUV) * u.screenSize.xy);
    float alpha = mix(0.1, 0.5, clamp(motionPixels / 20.0, 0.0, 1.0));

    FragColor = mix(hist, curr, alpha);
}
