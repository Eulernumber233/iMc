#version 460

// 阴影时域累积（Vulkan 版，对应 GL 的 shader/shadow_accumulate.frag）。
// 与 GL 版一致，差异：Vulkan 深度 [0,1]（worldFromDepth 的 clip.z 直接取深度）；
// 显式描述符：set 0 = ShadowAccumUniforms，set 1 = shadowVisCurr / shadowVisHist / depthTex。

layout(location = 0) in vec2 vUV;
layout(location = 0) out float FragColor;

layout(std140, set = 0, binding = 0) uniform ShadowAccumUniforms {
    mat4 invViewProj;
    mat4 prevViewProj;
    vec4 screenSize;    // xy = 屏幕尺寸, z = frameIndex（0 = 无历史）, w = 全局相机运动能量(px)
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

    // 可见度/累积目标为半分辨率；深度/屏幕运动量仍为全分辨率。
    // 把半像素中心对齐到实际采样的全分辨率深度纹素中心。
    const vec2 depthSize = vec2(textureSize(depthTex, 0));
    const vec2 uvFull = (floor(vUV * depthSize) + 0.5) / depthSize;
    float d = texture(depthTex, uvFull).r;
    // 天空可见度恒定 1，不参与历史混合
    if (d >= 1.0) { FragColor = curr; return; }

    vec3 worldPos = worldFromDepth(uvFull, d);
    vec4 prevClip = u.prevViewProj * vec4(worldPos, 1.0);
    if (prevClip.w <= 1e-6) { FragColor = curr; return; }
    vec2 prevUV = (prevClip.xy / prevClip.w) * 0.5 + 0.5;

    if (any(lessThan(prevUV, vec2(0.0))) || any(greaterThan(prevUV, vec2(1.0)))) {
        FragColor = curr; return;
    }

    float hist = texture(shadowVisHist, prevUV).r;

    // 邻域 clamp（跳过天空邻居，避免 nmax=1 保留未受光的旧历史 → 轮廓亮边）
    // 1 个可见度纹素 = 2 个全分辨率像素
    vec2 texel = 2.0 / u.screenSize.xy;
    float nmin = curr, nmax = curr;
    for (int x = -1; x <= 1; ++x) {
        for (int y = -1; y <= 1; ++y) {
            if (x == 0 && y == 0) continue;
            vec2 nuv = vUV + vec2(x, y) * texel;
            vec2 nduv = (floor(nuv * depthSize) + 0.5) / depthSize;
            if (texture(depthTex, nduv).r >= 1.0) continue;
            float n = texture(shadowVisCurr, nuv).r;
            nmin = min(nmin, n);
            nmax = max(nmax, n);
        }
    }
    hist = clamp(hist, nmin, nmax);

    float pixelMotion = max(length((prevUV - uvFull) * u.screenSize.xy) - 0.25, 0.0);
    float motion = pixelMotion + u.screenSize.w;
    float alpha = clamp(0.08 + motion * 0.28, 0.08, 0.85);

    FragColor = mix(hist, curr, alpha);
}
