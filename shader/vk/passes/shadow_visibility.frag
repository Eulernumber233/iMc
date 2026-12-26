#version 460

// 阴影可见度 pass（Vulkan 版，对应 GL 的 shader/shadow_visibility.frag）。
// 单帧 PCSS + 蓝噪声抖动，输出每像素阳光可见度 [0,1]（R8）：1 = 受光，0 = 阴影。
// 与 GL 版一致，差异：
//   - Vulkan 深度 [0,1]（worldPosFromDepth 的 clip.z 直接取深度）；
//   - 全部标量/数组 uniform 收进 set 0 的 ShadowUniforms UBO；
//   - 输入图在 set 1：gDepth / gNormal / shadowMap(sampler2DArray) / blueNoiseTex。
// 注意：cascadeLightMatrix 使用 RH + ZO 正交投影（裁剪 z ∈ [0,1]），
// xy 经 *0.5+0.5 映射到纹理坐标，z 直接与深度附件存储值 [0,1] 比较。

layout(location = 0) in vec2 vUV;
layout(location = 0) out float FragColor;

layout(std140, set = 0, binding = 0) uniform ShadowUniforms {
    mat4 invProjection;
    mat4 invView;
    mat4 view;
    mat4 cascadeLightMatrix[4];
    vec4 cascadeSplitView;      // x..w = 各级联视空间远边界
    vec4 cascadeWorldExtent;    // x..w = 各级联正交框世界跨度
    vec4 sunShineDirIntensity;  // xyz = 光线传播方向, w = 阳光强度
    vec4 params;                // x = uRefWorldExtent, y = uLightSizeUV, z = blueNoiseSize, w = frameIndex
    ivec4 intParams;            // x = cascadeCount, y = blockerSamples, z = filterSamples
} u;

layout(set = 1, binding = 0) uniform sampler2D gDepth;
layout(set = 1, binding = 1) uniform sampler2D gNormal;
layout(set = 1, binding = 2) uniform sampler2DArray shadowMap;
layout(set = 1, binding = 3) uniform sampler2D blueNoiseTex;

const float MIN_FILTER_TEXELS = 1.5;
const float MAX_FILTER_TEXELS = 12.0;
const float TAU               = 6.2831853;
const float GOLDEN_ANGLE      = 2.39996323;

const vec2 poissonDisk[16] = vec2[](
    vec2(-0.94201624, -0.39906216), vec2(0.94558609, -0.76890725),
    vec2(-0.094184101, -0.92938870), vec2(0.34495938, 0.29387760),
    vec2(-0.91588581, 0.45771432), vec2(-0.81544232, -0.87912464),
    vec2(-0.38277543, 0.27676845), vec2(0.97484398, 0.75648379),
    vec2(0.44323325, -0.97511554), vec2(0.53742981, -0.47373420),
    vec2(-0.26496911, -0.41893023), vec2(0.79197514, 0.19090188),
    vec2(-0.24188840, 0.99706507), vec2(-0.81409955, 0.91437590),
    vec2(0.19984126, 0.78641367), vec2(0.14383161, -0.14100790)
);

float splitAt(int i) {
    return i == 0 ? u.cascadeSplitView.x :
           i == 1 ? u.cascadeSplitView.y :
           i == 2 ? u.cascadeSplitView.z : u.cascadeSplitView.w;
}

float extentAt(int i) {
    return i == 0 ? u.cascadeWorldExtent.x :
           i == 1 ? u.cascadeWorldExtent.y :
           i == 2 ? u.cascadeWorldExtent.z : u.cascadeWorldExtent.w;
}

// 从深度纹理 + 屏幕 UV 重建世界空间位置（Vulkan 深度 [0,1]）
vec3 worldPosFromDepth(vec2 uv, float depth) {
    vec4 clip = vec4(uv * 2.0 - 1.0, depth, 1.0);
    vec4 viewPos = u.invProjection * clip;
    viewPos /= viewPos.w;
    return (u.invView * viewPos).xyz;
}

float CalculateBias(float NdotL) {
    float slope = sqrt(clamp(1.0 - NdotL * NdotL, 0.0, 1.0)) / max(NdotL, 1e-3);
    return clamp(2e-4 * slope + 5e-5, 5e-5, 1e-3);
}

float blueNoise(vec2 fragCoord) {
    vec2 uv = (fragCoord + 0.5) / u.params.z;
    return texture(blueNoiseTex, uv).r;
}

mat2 ditherRotation(vec2 fragCoord) {
    float angle = blueNoise(fragCoord) * TAU + u.params.w * GOLDEN_ANGLE;
    float ca = cos(angle), sa = sin(angle);
    return mat2(ca, -sa, sa, ca);
}

float FindBlockerAvgDepth(vec2 uv, float currentDepth, float searchRadiusUV, mat2 rot, int cascade) {
    float sum = 0.0;
    int count = 0;
    int N = min(u.intParams.y, 16);
    for (int i = 0; i < N; i++) {
        vec2 sUV = uv + rot * poissonDisk[i] * searchRadiusUV;
        float d = texture(shadowMap, vec3(sUV, float(cascade))).r;
        if (d < currentDepth - 2e-4) { sum += d; count++; }
    }
    if (count == 0) return -1.0;
    return sum / float(count);
}

float PCSS_PCF_Filter(vec2 uv, float filterRadiusUV, float currentDepth, mat2 rot, int cascade) {
    float sum = 0.0;
    int N = min(u.intParams.z, 16);
    for (int i = 0; i < N; i++) {
        vec2 sUV = uv + rot * poissonDisk[i] * filterRadiusUV;
        float d = texture(shadowMap, vec3(sUV, float(cascade))).r;
        sum += (currentDepth <= d) ? 1.0 : 0.0;
    }
    return sum / float(N);
}

float ShadowVisibilityCascade(vec3 worldPos, vec3 normal, vec3 lightDir, vec2 screenUV, int cascade) {
    vec4 fragPosLightSpace = u.cascadeLightMatrix[cascade] * vec4(worldPos, 1.0);
    vec3 projCoords = fragPosLightSpace.xyz / fragPosLightSpace.w;
    projCoords.xy = projCoords.xy * 0.5 + 0.5;
    // projCoords.z 已在 [0,1]（Vulkan 深度 / ZO 正交投影）

    if (projCoords.z > 1.0 || projCoords.z < 0.0 ||
        projCoords.x < 0.0 || projCoords.x > 1.0 ||
        projCoords.y < 0.0 || projCoords.y > 1.0) {
        return 1.0;
    }

    float NdotL = max(dot(normal, lightDir), 0.0);
    if (NdotL <= 0.0) return 0.0;   // 背光面：完全阴影

    float bias = CalculateBias(NdotL);
    float currentDepth = projCoords.z - bias;

    ivec3 smSize = textureSize(shadowMap, 0);
    float texelUV = 1.0 / float(smSize.x);

    mat2 rot = ditherRotation(screenUV);

    float extentScale = u.params.x / max(extentAt(cascade), 1e-3);
    float lightSizeUV = u.params.y * extentScale;

    float blocker = FindBlockerAvgDepth(projCoords.xy, currentDepth, lightSizeUV, rot, cascade);
    if (blocker < 0.0) return 1.0;

    float penumbraUV = (currentDepth - blocker) / max(blocker, 1e-4) * lightSizeUV;
    float filterRadiusUV = clamp(penumbraUV,
                                 MIN_FILTER_TEXELS * texelUV,
                                 MAX_FILTER_TEXELS * texelUV * extentScale);

    float visibility = PCSS_PCF_Filter(projCoords.xy, filterRadiusUV, currentDepth, rot, cascade);

    // 边界淡出
    vec2 fade = min(projCoords.xy, 1.0 - projCoords.xy);
    float edgeFade = smoothstep(0.0, 0.05, min(fade.x, fade.y));
    float zFade = 1.0 - smoothstep(0.9, 1.0, projCoords.z);
    visibility = mix(1.0, visibility, edgeFade * zFade);

    return visibility;
}

float ShadowVisibility(vec3 worldPos, vec3 normal, vec3 lightDir, vec2 screenUV) {
    int cascadeCount = u.intParams.x;
    float viewDepth = -(u.view * vec4(worldPos, 1.0)).z;

    int cascade = cascadeCount - 1;
    for (int i = 0; i < cascadeCount; ++i) {
        if (viewDepth < splitAt(i)) { cascade = i; break; }
    }

    float visibility = ShadowVisibilityCascade(worldPos, normal, lightDir, screenUV, cascade);

    if (cascade + 1 < cascadeCount) {
        float splitFar = splitAt(cascade);
        float blendStart = splitFar * 0.9;
        float blend = smoothstep(blendStart, splitFar, viewDepth);
        if (blend > 0.0) {
            float visNext = ShadowVisibilityCascade(worldPos, normal, lightDir, screenUV, cascade + 1);
            visibility = mix(visibility, visNext, blend);
        }
    }
    return visibility;
}

void main() {
    // 可见度目标为半分辨率：把半像素中心对齐到实际采样的全分辨率 G-Buffer 纹素中心，
    // 保证深度/法线与重建世界坐标来自同一像素。
    const vec2 fullSize = vec2(textureSize(gDepth, 0));
    const vec2 uvFull = (floor(vUV * fullSize) + 0.5) / fullSize;
    float depth = texture(gDepth, uvFull).r;
    if (depth >= 1.0) { FragColor = 1.0; return; }          // 天空
    if (u.sunShineDirIntensity.w <= 0.001) { FragColor = 1.0; return; } // 夜晚

    vec3 worldPos = worldPosFromDepth(uvFull, depth);
    vec3 normal = normalize(texture(gNormal, uvFull).xyz);
    vec3 dirLightDir = normalize(-u.sunShineDirIntensity.xyz);
    FragColor = ShadowVisibility(worldPos, normal, dirLightDir, gl_FragCoord.xy);
}
