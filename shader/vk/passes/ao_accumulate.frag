#version 460

// AO 时域累积（Vulkan 版，对应 GL 的 shader/ao_accumulate.frag）。
// 与 GL 版一致，差异：Vulkan 深度 [0,1]，worldFromDepth 的 clip.z 直接取深度；
// 显式描述符：set 0 = AoAccumUniforms，set 1 = aoCurr / aoHist / depthTex。

layout(location = 0) in vec2 vUV;
// R = 累积 AO，G = 天空标志（透传，供 blur 阶段跳过天空）
layout(location = 0) out vec2 FragColor;

layout(std140, set = 0, binding = 0) uniform AoAccumUniforms {
    mat4 invViewProj;
    mat4 prevViewProj;
    vec4 screenSize;    // xy = 屏幕尺寸, z = frameIndex（0 = 无历史）, w = 全局相机运动能量(px)
} u;

layout(set = 1, binding = 0) uniform sampler2D aoCurr;    // 当前帧单帧 HBAO（RG16F: r=AO, g=sky）
layout(set = 1, binding = 1) uniform sampler2D aoHist;    // 上一帧累积 AO（RG16F）
layout(set = 1, binding = 2) uniform sampler2D depthTex;  // 当前帧深度（全分辨率）

vec3 worldFromDepth(vec2 uv, float depth) {
    vec4 clip = vec4(uv * 2.0 - 1.0, depth, 1.0);
    vec4 world = u.invViewProj * clip;
    return world.xyz / world.w;
}

void main() {
    vec2 curr2 = texture(aoCurr, vUV).rg;
    float curr = curr2.r;

    int frameIndex = int(u.screenSize.z);
    if (frameIndex == 0) { FragColor = vec2(curr, curr2.g); return; }

    // 天空像素恒定 AO=1，不参与历史混合
    if (curr2.g > 0.5) { FragColor = vec2(1.0, 1.0); return; }

    // 对齐到实际采样到的全分辨率深度纹素中心（AO 目标为半分辨率）
    const vec2 depthSize = vec2(textureSize(depthTex, 0));
    const vec2 uvFull = (floor(vUV * depthSize) + 0.5) / depthSize;
    float d = texture(depthTex, uvFull).r;
    if (d >= 1.0) { FragColor = vec2(1.0, 1.0); return; }

    vec3 worldPos = worldFromDepth(uvFull, d);
    vec4 prevClip = u.prevViewProj * vec4(worldPos, 1.0);
    if (prevClip.w <= 1e-6) { FragColor = vec2(curr, 0.0); return; }
    vec2 prevUV = (prevClip.xy / prevClip.w) * 0.5 + 0.5;

    if (any(lessThan(prevUV, vec2(0.0))) || any(greaterThan(prevUV, vec2(1.0)))) {
        FragColor = vec2(curr, 0.0); return;
    }

    float hist = texture(aoHist, prevUV).r;

    // 邻域 clamp：AO 目标为半分辨率（1 个 AO 纹素 = 2 个全分辨率像素）；
    // 天空邻居用 G 标志判断，不再做 9 次深度采样。
    vec2 texel = 2.0 / u.screenSize.xy;
    float nmin = curr, nmax = curr;
    for (int x = -1; x <= 1; ++x) {
        for (int y = -1; y <= 1; ++y) {
            if (x == 0 && y == 0) continue;
            vec2 nuv = vUV + vec2(x, y) * texel;
            vec2 n = texture(aoCurr, nuv).rg;
            if (n.g > 0.5) continue;
            nmin = min(nmin, n.r);
            nmax = max(nmax, n.r);
        }
    }
    hist = clamp(hist, nmin, nmax);

    // 可变权重：运动量按全分辨率像素计算
    float pixelMotion = max(length((prevUV - uvFull) * u.screenSize.xy) - 0.25, 0.0);
    float motion = pixelMotion + u.screenSize.w;
    float alpha = clamp(0.05 + motion * 0.28, 0.05, 0.80);

    FragColor = vec2(mix(hist, curr, alpha), 0.0);
}
