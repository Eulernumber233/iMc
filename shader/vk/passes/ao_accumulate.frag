#version 460

// AO 时域累积（Vulkan 版，对应 GL 的 shader/ao_accumulate.frag）。
// 与 GL 版一致，差异：Vulkan 深度 [0,1]，worldFromDepth 的 clip.z 直接取深度；
// 显式描述符：set 0 = AoAccumUniforms，set 1 = aoCurr / aoHist / depthTex。

layout(location = 0) in vec2 vUV;
layout(location = 0) out float FragColor;

layout(std140, set = 0, binding = 0) uniform AoAccumUniforms {
    mat4 invViewProj;
    mat4 prevViewProj;
    vec4 screenSize;    // xy = 屏幕尺寸, z = frameIndex（0 = 无历史）
} u;

layout(set = 1, binding = 0) uniform sampler2D aoCurr;    // 当前帧单帧 HBAO
layout(set = 1, binding = 1) uniform sampler2D aoHist;    // 上一帧累积 AO
layout(set = 1, binding = 2) uniform sampler2D depthTex;  // 当前帧深度

vec3 worldFromDepth(vec2 uv, float depth) {
    vec4 clip = vec4(uv * 2.0 - 1.0, depth, 1.0);
    vec4 world = u.invViewProj * clip;
    return world.xyz / world.w;
}

void main() {
    float curr = texture(aoCurr, vUV).r;

    int frameIndex = int(u.screenSize.z);
    if (frameIndex == 0) { FragColor = curr; return; }

    float d = texture(depthTex, vUV).r;
    if (d >= 1.0) { FragColor = curr; return; }   // 天空

    vec3 worldPos = worldFromDepth(vUV, d);
    vec4 prevClip = u.prevViewProj * vec4(worldPos, 1.0);
    vec2 prevUV = (prevClip.xy / prevClip.w) * 0.5 + 0.5;

    if (any(lessThan(prevUV, vec2(0.0))) || any(greaterThan(prevUV, vec2(1.0)))) {
        FragColor = curr; return;   // 上一帧不可见，无历史
    }

    float hist = texture(aoHist, prevUV).r;

    // 邻域 clamp：用当前帧 3x3 邻域 min/max 框住历史，处理 disocclusion / 重投影错误
    vec2 texel = 1.0 / u.screenSize.xy;
    float nmin = curr, nmax = curr;
    for (int x = -1; x <= 1; ++x) {
        for (int y = -1; y <= 1; ++y) {
            if (x == 0 && y == 0) continue;
            float n = texture(aoCurr, vUV + vec2(x, y) * texel).r;
            nmin = min(nmin, n);
            nmax = max(nmax, n);
        }
    }
    hist = clamp(hist, nmin, nmax);

    // 混合：静止/慢速时用很低的当前帧权重多攒历史；快速移动时略提当前帧权重减少拖影
    float motionPixels = length((prevUV - vUV) * u.screenSize.xy);
    float alpha = mix(0.05, 0.3, clamp(motionPixels / 20.0, 0.0, 1.0));

    FragColor = mix(hist, curr, alpha);
}
