#version 460

// 正向模型片元着色器（Vulkan 版，对应 GL 的 shader/mode.frag）。
// 阳光 + 环境光 + CSM PCSS 软阴影；纹理 diffuse/normal 在 set 1，
// 阴影深度数组 / 蓝噪声在 set 2。Vulkan 深度 [0,1] 与 ZO 正交矩阵直接比较。

layout(location = 0) in vec3 vWorldPos;
layout(location = 1) in vec3 vNormal;
layout(location = 2) in vec2 vTexCoord;
layout(location = 3) in vec3 vTangent;
layout(location = 4) in vec3 vBitangent;

layout(location = 0) out vec4 FragColor;

layout(std140, set = 0, binding = 0) uniform ForwardUniforms {
    mat4 view;
    mat4 projection;
    mat4 viewProj;
    vec4 cameraPos;
    vec4 sunDir;
    vec4 sunAmbient;
    vec4 sunDiffuse;
    vec4 sunParams;        // x = sunShineIntensity, y = useShadow
    mat4 cascadeLightMatrix[4];
    vec4 cascadeSplitView;
    vec4 cascadeWorldExtent;
    vec4 shadowParams;     // x = blueNoiseSize, y = frameIndex, z = shadowMapSize, w = refWorldExtent
    vec4 pcssParams;       // x = lightSizeUV, y = blockerSamples, z = filterSamples, w = cascadeCount
} u;

layout(set = 1, binding = 0) uniform sampler2D texture_diffuse1;
layout(set = 1, binding = 1) uniform sampler2D texture_normal1;

layout(set = 2, binding = 0) uniform sampler2DArray shadowMap;
layout(set = 2, binding = 1) uniform sampler2D blueNoiseTex;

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

float cascadeSplit(int i) {
    return i == 0 ? u.cascadeSplitView.x : i == 1 ? u.cascadeSplitView.y :
           i == 2 ? u.cascadeSplitView.z : u.cascadeSplitView.w;
}
float cascadeExtent(int i) {
    return i == 0 ? u.cascadeWorldExtent.x : i == 1 ? u.cascadeWorldExtent.y :
           i == 2 ? u.cascadeWorldExtent.z : u.cascadeWorldExtent.w;
}

float CalculateBias(float NdotL) {
    float slope = sqrt(clamp(1.0 - NdotL * NdotL, 0.0, 1.0)) / max(NdotL, 1e-3);
    return clamp(2e-4 * slope + 5e-5, 5e-5, 1e-3);
}

float blueNoise(vec2 fragCoord) {
    vec2 uv = (fragCoord + 0.5) / u.shadowParams.x;
    return texture(blueNoiseTex, uv).r;
}

mat2 ditherRotation(vec2 fragCoord) {
    float angle = blueNoise(fragCoord) * TAU + u.shadowParams.y * GOLDEN_ANGLE;
    float ca = cos(angle), sa = sin(angle);
    return mat2(ca, -sa, sa, ca);
}

float FindBlockerAvgDepth(vec2 uv, float currentDepth, float searchRadiusUV, mat2 rot, int cascade) {
    float sum = 0.0;
    int count = 0;
    int N = min(int(u.pcssParams.y), 16);
    for (int i = 0; i < N; ++i) {
        vec2 sUV = uv + rot * poissonDisk[i] * searchRadiusUV;
        float d = texture(shadowMap, vec3(sUV, float(cascade))).r;
        if (d < currentDepth - 2e-4) { sum += d; count++; }
    }
    if (count == 0) return -1.0;
    return sum / float(count);
}

float PCSS_Filter(vec2 uv, float filterRadiusUV, float currentDepth, mat2 rot, int cascade) {
    float sum = 0.0;
    int N = min(int(u.pcssParams.z), 16);
    for (int i = 0; i < N; ++i) {
        vec2 sUV = uv + rot * poissonDisk[i] * filterRadiusUV;
        float d = texture(shadowMap, vec3(sUV, float(cascade))).r;
        sum += (currentDepth <= d) ? 1.0 : 0.0;
    }
    return sum / float(max(N, 1));
}

float ShadowVisibilityCascade(vec3 worldPos, vec3 normal, vec3 lightDir, vec2 screenUV, int cascade) {
    vec4 fragPosLightSpace = u.cascadeLightMatrix[cascade] * vec4(worldPos, 1.0);
    vec3 projCoords = fragPosLightSpace.xyz / fragPosLightSpace.w;
    projCoords.xy = projCoords.xy * 0.5 + 0.5;

    if (projCoords.z > 1.0 || projCoords.z < 0.0 ||
        projCoords.x < 0.0 || projCoords.x > 1.0 ||
        projCoords.y < 0.0 || projCoords.y > 1.0) {
        return 1.0;
    }

    float NdotL = max(dot(normal, lightDir), 0.0);
    if (NdotL <= 0.0) return 0.0;

    float bias = CalculateBias(NdotL);
    float currentDepth = projCoords.z - bias;

    float texelUV = 1.0 / max(u.shadowParams.z, 1.0);
    mat2 rot = ditherRotation(screenUV);

    float extentScale = u.shadowParams.w / max(cascadeExtent(cascade), 1e-3);
    float lightSizeUV = u.pcssParams.x * extentScale;

    float blocker = FindBlockerAvgDepth(projCoords.xy, currentDepth, lightSizeUV, rot, cascade);
    if (blocker < 0.0) return 1.0;

    float penumbraUV = (currentDepth - blocker) / max(blocker, 1e-4) * lightSizeUV;
    float filterRadiusUV = clamp(penumbraUV,
                                 MIN_FILTER_TEXELS * texelUV,
                                 MAX_FILTER_TEXELS * texelUV * extentScale);

    float visibility = PCSS_Filter(projCoords.xy, filterRadiusUV, currentDepth, rot, cascade);

    vec2 fade = min(projCoords.xy, 1.0 - projCoords.xy);
    float edgeFade = smoothstep(0.0, 0.05, min(fade.x, fade.y));
    float zFade = 1.0 - smoothstep(0.9, 1.0, projCoords.z);
    visibility = mix(1.0, visibility, edgeFade * zFade);
    return visibility;
}

float ShadowVisibility(vec3 worldPos, vec3 normal, vec3 lightDir, vec2 screenUV) {
    int cascadeCount = int(u.pcssParams.w);
    float viewDepth = -(u.view * vec4(worldPos, 1.0)).z;

    int cascade = cascadeCount - 1;
    for (int i = 0; i < cascadeCount; ++i) {
        if (viewDepth < cascadeSplit(i)) { cascade = i; break; }
    }

    float visibility = ShadowVisibilityCascade(worldPos, normal, lightDir, screenUV, cascade);

    if (cascade + 1 < cascadeCount) {
        float splitFar = cascadeSplit(cascade);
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
    vec3 diffuseColor = texture(texture_diffuse1, vTexCoord).rgb;

    vec3 N = normalize(vNormal);
    vec3 normalFromMap = texture(texture_normal1, vTexCoord).rgb;
    vec3 finalNormal = N;
    if (length(normalFromMap) > 0.1) {
        vec3 t = normalize(vTangent);
        vec3 b = normalize(vBitangent);
        vec3 T = normalize(t - dot(t, N) * N);
        vec3 B = normalize(cross(N, T));
        vec3 tangentNormal = normalFromMap * 2.0 - 1.0;
        finalNormal = normalize(mat3(T, B, N) * tangentNormal);
    }

    vec3 dirLightDir = normalize(-u.sunDir.xyz);
    float NdotL = max(dot(finalNormal, dirLightDir), 0.0);

    vec3 ambient = u.sunAmbient.rgb * diffuseColor;
    vec3 dirDiffuse = u.sunDiffuse.rgb * NdotL * diffuseColor;

    float visibility = 1.0;
    if (u.sunParams.x > 0.001 && u.sunParams.y > 0.5 && NdotL > 0.0) {
        visibility = ShadowVisibility(vWorldPos, finalNormal, dirLightDir, gl_FragCoord.xy);
    }

    FragColor = vec4(ambient + visibility * dirDiffuse, 1.0);
}
