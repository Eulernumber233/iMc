#version 460

// TAA resolve（Vulkan 版，对应 GL 的 shader/taa_resolve.frag）：
// 当前帧合成色 + 历史累积 → 时域抗锯齿 / 降噪。
// 原理见 docs/taa-phase0-1.md。体素世界几乎全是静态几何，只有相机在动，
// 故 motion vector 直接从深度 + 上一帧 viewProj 反算，无需逐物体速度纹理。
//
// Vulkan 差异：
//   - 深度 [0,1]：worldFromDepth 的 clip.z 直接取 depth；
//   - 参数收进 set 0 的 TaaUniforms UBO；输入图在 set 1：
//     0 = currColor（本帧合成色 RGBA16F）、1 = history（上一帧历史 RGBA16F）、2 = depthTex。

layout(location = 0) in vec2 vUV;
// 双输出：location 0 → 交换链（直接上屏，省掉独立 swapchain_copy 全屏 pass）；
//        location 1 → RGBA16F TAA 历史缓冲（ping-pong）
layout(location = 0) out vec4 FragColor;
layout(location = 1) out vec4 FragHistory;

layout(std140, set = 0, binding = 0) uniform TaaUniforms {
    mat4 invViewProj;     // 当前帧未抖动 (proj*view) 的逆 → 屏幕+深度反算世界坐标
    mat4 prevViewProj;    // 上一帧未抖动 proj*view → 世界坐标投到上一帧屏幕
    vec4 screenSize;      // xy = 屏幕尺寸, z = frameIndex（0 = 首帧/历史无效）, w = 全局相机运动能量(px)
} u;

layout(set = 1, binding = 0) uniform sampler2D currColor;   // 当前帧合成色（forward 之后）
layout(set = 1, binding = 1) uniform sampler2D history;     // 上一帧累积结果
layout(set = 1, binding = 2) uniform sampler2D depthTex;    // 当前帧深度（G-Buffer 深度，D32F）

// 从屏幕 UV + 深度反算世界坐标（Vulkan 深度 [0,1]）
vec3 worldFromDepth(vec2 uv, float depth) {
    vec4 clip = vec4(uv * 2.0 - 1.0, depth, 1.0);
    vec4 world = u.invViewProj * clip;
    return world.xyz / world.w;
}

// Catmull-Rom 历史重采样（5-tap 优化版，Filmic / SIGGRAPH 经典做法）。
vec3 sampleHistoryCatmullRom(sampler2D tex, vec2 uv, vec2 texSize) {
    vec2 samplePos = uv * texSize;
    vec2 texPos1 = floor(samplePos - 0.5) + 0.5;

    vec2 f = samplePos - texPos1;

    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);

    vec2 w12 = w1 + w2;
    vec2 offset12 = w2 / w12;

    vec2 texPos0  = texPos1 - 1.0;
    vec2 texPos3  = texPos1 + 2.0;
    vec2 texPos12 = texPos1 + offset12;

    texPos0  /= texSize;
    texPos3  /= texSize;
    texPos12 /= texSize;

    vec3 result = vec3(0.0);
    result += textureLod(tex, vec2(texPos0.x,  texPos0.y),  0.0).rgb * w0.x  * w0.y;
    result += textureLod(tex, vec2(texPos12.x, texPos0.y),  0.0).rgb * w12.x * w0.y;
    result += textureLod(tex, vec2(texPos3.x,  texPos0.y),  0.0).rgb * w3.x  * w0.y;

    result += textureLod(tex, vec2(texPos0.x,  texPos12.y), 0.0).rgb * w0.x  * w12.y;
    result += textureLod(tex, vec2(texPos12.x, texPos12.y), 0.0).rgb * w12.x * w12.y;
    result += textureLod(tex, vec2(texPos3.x,  texPos12.y), 0.0).rgb * w3.x  * w12.y;

    result += textureLod(tex, vec2(texPos0.x,  texPos3.y),  0.0).rgb * w0.x  * w3.y;
    result += textureLod(tex, vec2(texPos12.x, texPos3.y),  0.0).rgb * w12.x * w3.y;
    result += textureLod(tex, vec2(texPos3.x,  texPos3.y),  0.0).rgb * w3.x  * w3.y;

    return result;
}

// RGB ↔ YCoCg：在 YCoCg 空间做邻域 clamp，鬼影抑制更准、对亮度噪声更稳
vec3 RGBToYCoCg(vec3 c) {
    return vec3(
        0.25 * c.r + 0.5 * c.g + 0.25 * c.b,
        0.5  * c.r            - 0.5  * c.b,
       -0.25 * c.r + 0.5 * c.g - 0.25 * c.b);
}
vec3 YCoCgToRGB(vec3 c) {
    float t = c.x - c.z;
    return vec3(t + c.y, c.x + c.z, t - c.y);
}

void main() {
    const vec2 screenSize = u.screenSize.xy;
    const int frameIndex = int(u.screenSize.z);
    vec3 curr = texture(currColor, vUV).rgb;

    // 历史无效 / 首帧：直接输出当前帧
    if (frameIndex == 0) {
        FragColor = vec4(curr, 1.0);
        FragHistory = FragColor;
        return;
    }

    float d = texture(depthTex, vUV).r;

    // 1. motion vector：当前像素 → 世界坐标 → 上一帧屏幕 UV。
    //    天空（深度=1）不早退：worldFromDepth 给出远平面点（距离≈far），旋转相机的
    //    重投影仍然正确；且轮廓像素要参与历史累积，否则锯齿/轮廓会逐帧闪烁
    //    （旧实现天空直接输出当前帧，几何-天空边界随抖动来回翻转）。
    vec3 worldPos = worldFromDepth(vUV, min(d, 1.0));
    vec4 prevClip = u.prevViewProj * vec4(worldPos, 1.0);
    if (prevClip.w <= 1e-6) {
        FragColor = vec4(curr, 1.0);
        FragHistory = FragColor;
        return;
    }
    vec2 prevUV = (prevClip.xy / prevClip.w) * 0.5 + 0.5;

    // 上一帧不可见（越界）：无历史可用
    if (any(lessThan(prevUV, vec2(0.0))) || any(greaterThan(prevUV, vec2(1.0)))) {
        FragColor = vec4(curr, 1.0);
        FragHistory = FragColor;
        return;
    }

    // 屏幕空间运动量（像素/帧）：逐像素重投影位移 + 全局相机运动能量（后者在相机
    // 刚停下时按帧衰减，用来快速冲掉残留拖影，避免低权重下残影停留半秒以上）
    // 减去 0.25px 噪声底：静态时深度反算+重投影的浮点误差约 0.05~0.2px，
    // 若不设阈值会抬高静止 alpha，导致 8 帧抖动周期在轮廓上出现可见闪烁。
    float pixelMotion = max(length((prevUV - vUV) * screenSize.xy) - 0.25, 0.0);
    float globalMotion = u.screenSize.w;

    // 用 Catmull-Rom 重采样历史（抵消累积模糊，保锐度），clamp 非负防负色反馈
    vec3 hist = max(sampleHistoryCatmullRom(history, prevUV, screenSize), vec3(0.0));

    // 2. neighborhood clamp（YCoCg 空间）：3x3 邻域 AABB 框住历史色，抑制拖影/动态
    //    物体残影（相机静止时同样生效）。框外扩一点余量（0.02 + 5% 范围）：
    //    高对比轮廓（几何 vs 天空，当前抖动相位下 3x3 邻域可能全黑）历史里合法的
    //    亚像素覆盖率不会被全部钳成 0，8 帧 Halton 抖动序列的轮廓闪烁幅度显著降低。
    {
        vec2 texel = 1.0 / screenSize;
        vec3 cYCoCg = RGBToYCoCg(curr);
        vec3 nmin = cYCoCg, nmax = cYCoCg;
        for (int x = -1; x <= 1; ++x) {
            for (int y = -1; y <= 1; ++y) {
                if (x == 0 && y == 0) continue;
                vec3 n = RGBToYCoCg(texture(currColor, vUV + vec2(x, y) * texel).rgb);
                nmin = min(nmin, n);
                nmax = max(nmax, n);
            }
        }
        vec3 margin = vec3(0.02) + (nmax - nmin) * 0.05;
        vec3 hYCoCg = clamp(RGBToYCoCg(hist), nmin - margin, nmax + margin);
        hist = YCoCgToRGB(hYCoCg);
    }

    // 3. 可变混合权重（当前帧权重 alpha）：静止时低权重多帧累积（抗锯齿+降噪）；
    //    一旦有屏幕空间运动迅速提高当前帧权重。旧权重（0.05~0.4）在相机持续平移时
    //    历史累积 >90%，每帧重采样/重投影误差不断累积，画面会 progressively 变糊
    //    （实测 3~30px/帧 时高频锐度掉 60%+）。
    float alpha = clamp(0.03 + (pixelMotion + globalMotion) * 0.35, 0.03, 0.9);
    vec3 result = mix(hist, curr, alpha);

    FragColor = vec4(result, 1.0);
    FragHistory = FragColor;
}
