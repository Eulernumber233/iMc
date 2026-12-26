#version 460

// HBAO（地平线角环境光遮蔽）片元着色器（Vulkan 版，对应 GL 的 shader/hbao.frag）。
// 与 GL 版逐项对齐，差异：
//   - Vulkan 深度为 [0,1]（GL 为 [-1,1]），viewPosFromDepth 的 clip.z 直接取深度；
//   - 显式描述符：set 0 = HbaoUniforms，set 1 = gDepth / gNormal / blueNoiseTex；
//   - 屏幕 UV 与 gl_FragCoord 均以左上角为 (0,0)。

layout(location = 0) in vec2 vUV;
// R = AO，G = 天空标志（1=天空，供累积/模糊阶段跳过深度采样与大面积空转）
layout(location = 0) out vec2 FragColor;

layout(std140, set = 0, binding = 0) uniform HbaoUniforms {
    mat4 view;
    mat4 projection;
    mat4 invProjection;
    vec4 screenSize;    // xy = 屏幕尺寸（像素）
    vec4 aoParams;      // x = radius（米）, y = intensity, z = bias（弧度）
    ivec4 intParams;    // x = directions, y = steps, z = blueNoiseSize, w = frameIndex
} u;

layout(set = 1, binding = 0) uniform sampler2D gDepth;
layout(set = 1, binding = 1) uniform sampler2D gNormal;
layout(set = 1, binding = 2) uniform sampler2D blueNoiseTex;

const float TAU = 6.2831853;

// 从深度纹理 + 屏幕 UV 重建视图空间位置（z 为负）
vec3 viewPosFromDepth(vec2 uv, float depth) {
    vec4 clip = vec4(uv * 2.0 - 1.0, depth, 1.0);
    vec4 viewPos = u.invProjection * clip;
    return viewPos.xyz / viewPos.w;
}

float blueNoise(vec2 fragCoord) {
    vec2 uv = (fragCoord + 0.5) / float(u.intParams.z);
    return texture(blueNoiseTex, uv).r;
}

void main() {
    // AO 目标为半分辨率：把半像素中心对齐到实际采样的全分辨率 G-Buffer 纹素中心，
    // 避免半像素偏移导致深度/法线错位（VSM 半分辨率曾踩过同类问题）。
    const vec2 fullSize = vec2(textureSize(gDepth, 0));
    const vec2 uvFull = (floor(vUV * fullSize) + 0.5) / fullSize;
    float depth = texture(gDepth, uvFull).r;
    if (depth >= 1.0) { FragColor = vec2(1.0, 1.0); return; }   // 天空：无遮挡

    vec3 P = viewPosFromDepth(uvFull, depth);                      // 视图空间位置
    vec3 N = normalize(mat3(u.view) * texture(gNormal, uvFull).rgb); // 视图空间法线

    float uRadius = u.aoParams.x;
    float uIntensity = u.aoParams.y;
    float uBias = u.aoParams.z;
    float frameIndex = float(u.intParams.w);

    // 采样半径随距离透视缩放：把世界半径换算成屏幕 UV 半径
    float radiusUV = uRadius * abs(u.projection[0][0]) / max(-P.z, 1e-3) * 0.5;
    // 屏幕空间半径过小（远处/亚像素 AO 看不出效果）直接跳过 48 次采样
    if (radiusUV < 1.0 / u.screenSize.x || radiusUV * fullSize.x < 2.0) {
        FragColor = vec2(1.0, 0.0); return;
    }

    // 蓝噪声：方向起始角抖动（空间去相关）+ 帧序号黄金角旋转（时域去相关）
    float noise = blueNoise(gl_FragCoord.xy);
    float baseAngle = noise * TAU + frameIndex * 2.39996323;
    // 步进起点抖动（打破环形条纹）
    float stepJitter = fract(noise + frameIndex * 0.61803399);

    int DIRS = max(u.intParams.x, 1);
    // 步数随屏幕半径自适应：半径很小（~2~4px）时 6 步足够，减少远处无效采样
    int STEPS = max(u.intParams.y, 1);
    if (radiusUV * fullSize.x < 4.0) STEPS = min(STEPS, 3);
    else if (radiusUV * fullSize.x < 8.0) STEPS = min(STEPS, 4);
    float angleStep = TAU / float(DIRS);

    float occlusion = 0.0;

    for (int d = 0; d < DIRS; ++d) {
        float angle = baseAngle + float(d) * angleStep;
        vec2 dir = vec2(cos(angle), sin(angle));

        // 该方向的最大仰角 sin 值，初值为切线角（含 bias）
        float sinTangent = sin(-uBias);
        float maxSinHorizon = sinTangent;

        for (int s = 1; s <= STEPS; ++s) {
            float t = (float(s) - 1.0 + stepJitter) / float(STEPS);
            vec2 sampleUV = uvFull + dir * t * radiusUV;
            if (any(lessThan(sampleUV, vec2(0.0))) || any(greaterThan(sampleUV, vec2(1.0))))
                break;
            vec2 sUV = (floor(sampleUV * fullSize) + 0.5) / fullSize;  // 对齐到实际采样纹素中心
            float sd = texture(gDepth, sUV).r;
            if (sd >= 1.0) continue;                 // 天空，不构成遮挡

            vec3 S = viewPosFromDepth(sUV, sd);
            vec3 H = S - P;
            float dist = length(H);
            if (dist < 1e-4) continue;

            float sinHorizon = dot(H, N) / dist;

            // 距离衰减：超出世界半径的样本不算遮挡
            float falloff = clamp(1.0 - (dist * dist) / (uRadius * uRadius), 0.0, 1.0);

            if (sinHorizon > maxSinHorizon) {
                maxSinHorizon = mix(maxSinHorizon, sinHorizon, falloff);
            }
        }

        occlusion += clamp(maxSinHorizon - sinTangent, 0.0, 1.0);
    }

    occlusion /= float(DIRS);
    float ao = pow(clamp(1.0 - occlusion, 0.0, 1.0), uIntensity);
    FragColor = vec2(ao, 0.0);
}
