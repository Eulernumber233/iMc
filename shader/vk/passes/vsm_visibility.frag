#version 460

// VSM 虚拟阴影 · clipmap 阴影可见度采样（Vulkan 版，对应 GL 的 shader/vsm_visibility.frag）。
// 输入：G-Buffer 深度/法线 + 每层页表 + 共享物理页池；输出 R8 阳光可见度 [0,1]。
// 差异：
//   - Vulkan 深度 [0,1]：worldPosFromDepth 直接取 depth；光空间 ndc.z ∈ [0,1] 直接比较；
//   - 页表 / 页请求位图改为 SSBO（set 0 binding 1/2），按 level*P² + page 索引；
//   - 其它标量/矩阵参数收进 set 0 的 VsmVisUniforms UBO；
//   - 输入图在 set 1：gDepth / gNormal / vsmPool / blueNoiseTex。

#ifndef MAX_VSM_LEVELS
#define MAX_VSM_LEVELS 4
#endif

layout(location = 0) in vec2 vUV;
layout(location = 0) out float FragColor;

layout(std140, set = 0, binding = 0) uniform VsmVisUniforms {
    mat4 invProjection;
    mat4 invView;
    mat4 vsmLevelVP[MAX_VSM_LEVELS];
    vec4 sunShineDirIntensity;    // xyz = 光线传播方向, w = 阳光强度
    vec4 viewPosBlend;            // xyz = 相机位置, w = blendBand
    vec4 levelParams[MAX_VSM_LEVELS]; // 每层: x = pageWorld, y = depthRange, z = texelWorld, w = farDistance
    vec4 poolInvParams;           // xy = 1/池纹理边长, z = pagesPerAxis(as float), w = pageTexels(as float)
    vec4 params;                  // x = pagesPerAxis(int), y = pageTexels(int), z = levelCount, w = depthBias
    vec4 pcssParams;              // x = lightSizeWorld, y = blockerSamples, z = filterSamples, w = debugView
    ivec4 noiseParams;            // x = blueNoiseSize, y = frameIndex
} u;

layout(set = 1, binding = 0) uniform sampler2D gDepth;
layout(set = 1, binding = 1) uniform sampler2D gNormal;
layout(set = 1, binding = 2) uniform sampler2D vsmPool;
layout(set = 1, binding = 3) uniform sampler2D blueNoiseTex;

layout(std430, set = 0, binding = 1) readonly buffer PageTable {
    uint pageTable[];
};
layout(std430, set = 0, binding = 2) readonly buffer PageRequest {
    uint pageRequest[];
};

const float TAU          = 6.2831853;
const float GOLDEN_ANGLE = 2.39996323;

// 与 CSM 相同的 Poisson 盘：保证两套阴影的采样分布一致。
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

int pagesPerAxis() { return int(u.params.x); }
int pageTexels()   { return int(u.params.y); }
int levelCount()   { return int(u.params.z); }

float levelPageWorld(int level)  { return u.levelParams[level].x; }
float levelDepthRange(int level) { return u.levelParams[level].y; }
float levelTexelWorld(int level) { return u.levelParams[level].z; }
float levelFar(int level)        { return u.levelParams[level].w; }

uint readPageEntry(int level, ivec2 page) {
    const int P = pagesPerAxis();
    return pageTable[level * P * P + page.y * P + page.x];
}

uint readPageRequest(int level, ivec2 page) {
    const int P = pagesPerAxis();
    return pageRequest[level * P * P + page.y * P + page.x];
}

// 从 G-Buffer 深度重建世界空间位置（Vulkan 深度 [0,1]）
vec3 worldPosFromDepth(vec2 uv, float depth) {
    vec4 clip = vec4(uv * 2.0 - 1.0, depth, 1.0);
    vec4 viewPos = u.invProjection * clip;
    viewPos /= viewPos.w;
    return (u.invView * viewPos).xyz;
}

// 单个虚拟纹素 → 页表（指定层）→ 物理池 → 遮挡物深度（窗口空间 [0,1]）。
// 页未分配/无数据返回 -1.0（视为完全受光）。
float fetchOccluder(int level, vec2 virtualTexel) {
    const int P = pagesPerAxis();
    const int T = pageTexels();
    ivec2 vtMax = ivec2(P * T - 1);
    ivec2 vt = clamp(ivec2(floor(virtualTexel)), ivec2(0), vtMax);
    ivec2 page  = vt / T;
    ivec2 local = vt - page * T;

    uint entry = readPageEntry(level, page);
    if ((entry & 0x80000000u) == 0u) return -1.0;   // 该页未分配 → 无遮挡

    ivec2 phys = ivec2(int(entry & 0x3FFu), int((entry >> 10) & 0x3FFu));
    ivec2 poolTexel = phys * T + local;
    return texelFetch(vsmPool, poolTexel, 0).r;
}

// 双线性重建：在虚拟纹素空间对 4 个邻域纹素做深度插值（每个邻域独立经页表
// 解析到物理池，故跨页采样也正确）。无效纹素（页未分配）按 1.0（无遮挡）参与插值。
float fetchOccluderBilinear(int level, vec2 virtualTexel) {
    const int P = pagesPerAxis();
    const int T = pageTexels();
    vec2 p = virtualTexel - 0.5;              // 纹素中心为 .5 的连续坐标
    vec2 f = fract(p);
    ivec2 i0 = ivec2(floor(p));
    ivec2 vtMax = ivec2(P * T - 1);

    // 快路径：2×2 邻域落在同一页内（约 126/128 概率）→ 页表只取一次
    if (i0.x >= 0 && i0.y >= 0 && i0.x + 1 <= vtMax.x && i0.y + 1 <= vtMax.y) {
        ivec2 vt = i0;
        ivec2 page = vt / T;
        ivec2 local = vt - page * T;
        if (local.x + 1 < T && local.y + 1 < T) {
            uint entry = readPageEntry(level, page);
            if ((entry & 0x80000000u) == 0u) return 1.0;   // 未分配 → 无遮挡
            ivec2 phys = ivec2(int(entry & 0x3FFu), int((entry >> 10) & 0x3FFu));
            ivec2 base = phys * T + local;
            // 同页快路径：池采样器 LINEAR，硬件双线性一次 texture() 完成 2×2 插值。
            // 归一化坐标取 base+f 的纹素中心位置，使硬件权重恰为 f。
            vec2 uv = (vec2(base) + f + 0.5) * u.poolInvParams.xy;
            return texture(vsmPool, uv).r;
        }
    }

    // 慢路径：跨页/边界，逐角经页表解析。
    float d00 = fetchOccluder(level, vec2(i0));
    float d10 = fetchOccluder(level, vec2(i0 + ivec2(1, 0)));
    float d01 = fetchOccluder(level, vec2(i0 + ivec2(0, 1)));
    float d11 = fetchOccluder(level, vec2(i0 + ivec2(1, 1)));
    if (d00 < 0.0) d00 = 1.0;
    if (d10 < 0.0) d10 = 1.0;
    if (d01 < 0.0) d01 = 1.0;
    if (d11 < 0.0) d11 = 1.0;
    return mix(mix(d00, d10, f.x), mix(d01, d11, f.x), f.y);
}

// ── 中心页表项缓存 ─────────────────────────────────────────────
float fetchOccluderCached(int level, vec2 virtualTexel,
                          ivec2 centerPage, ivec2 centerPhys, bool centerValid) {
    const int P = pagesPerAxis();
    const int T = pageTexels();
    ivec2 vtMax = ivec2(P * T - 1);
    ivec2 vt = clamp(ivec2(floor(virtualTexel)), ivec2(0), vtMax);
    ivec2 page  = vt / T;
    ivec2 local = vt - page * T;
    ivec2 phys;
    if (page == centerPage) {
        if (!centerValid) return -1.0;
        phys = centerPhys;
    } else {
        uint entry = readPageEntry(level, page);
        if ((entry & 0x80000000u) == 0u) return -1.0;
        phys = ivec2(int(entry & 0x3FFu), int((entry >> 10) & 0x3FFu));
    }
    return texelFetch(vsmPool, phys * T + local, 0).r;
}

// 双线性 + 中心页表缓存
float fetchOccluderBilinearCached(int level, vec2 virtualTexel,
                                  ivec2 centerPage, ivec2 centerPhys, bool centerValid) {
    const int P = pagesPerAxis();
    const int T = pageTexels();
    vec2 p = virtualTexel - 0.5;
    vec2 f = fract(p);
    ivec2 i0 = ivec2(floor(p));
    ivec2 vtMax = ivec2(P * T - 1);
    if (i0.x >= 0 && i0.y >= 0 && i0.x + 1 <= vtMax.x && i0.y + 1 <= vtMax.y) {
        ivec2 page  = i0 / T;
        ivec2 local = i0 - page * T;
        if (local.x + 1 < T && local.y + 1 < T && page == centerPage) {
            if (!centerValid) return 1.0;
            ivec2 base = centerPhys * T + local;
            vec2 uv = (vec2(base) + f + 0.5) * u.poolInvParams.xy;
            return texture(vsmPool, uv).r;
        }
    }
    return fetchOccluderBilinear(level, virtualTexel);
}

// 调试：中心 tap 的 (receiverDepth - occluder) 换算回世界米数。
float debugDepthDelta(int level, vec3 worldPos, vec3 N, float NdotL) {
    const int P = pagesPerAxis();
    const int T = pageTexels();
    vec3 Pw = worldPos + N * (1.5 * levelTexelWorld(level) * (1.0 - NdotL));
    vec4 clip = u.vsmLevelVP[level] * vec4(Pw, 1.0);
    if (abs(clip.w) < 1e-7) return 0.5;
    vec3 ndc = clip.xyz / clip.w;
    vec2 uv = ndc.xy * 0.5 + 0.5;
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) return 0.5;
    if (ndc.z < 0.0 || ndc.z > 1.0) return 0.5;
    float receiverDepth = ndc.z;
    vec2 virtualTexel = uv * float(P * T) - 0.5;
    float occluder = fetchOccluder(level, virtualTexel);
    if (occluder < 0.0) return 0.5;
    float d = (receiverDepth - occluder) * levelDepthRange(level);
    return clamp(0.5 + d / 0.10, 0.0, 1.0);
}

// 调试：中心 tap 采到的遮挡物归一化深度（1.0 = 无数据/远）。
float debugOccluderDepth(int level, vec3 worldPos, vec3 N, float NdotL) {
    const int P = pagesPerAxis();
    const int T = pageTexels();
    vec3 Pw = worldPos + N * (1.5 * levelTexelWorld(level) * (1.0 - NdotL));
    vec4 clip = u.vsmLevelVP[level] * vec4(Pw, 1.0);
    if (abs(clip.w) < 1e-7) return 1.0;
    vec3 ndc = clip.xyz / clip.w;
    vec2 uv = ndc.xy * 0.5 + 0.5;
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) return 1.0;
    vec2 virtualTexel = uv * float(P * T) - 0.5;
    float d = fetchOccluder(level, virtualTexel);
    return (d < 0.0) ? 1.0 : d;
}

// 采样盘上的第 i 个点（黄金角向日葵分布）
vec2 diskTap(int i, int n) {
    float r = sqrt((float(i) + 0.5) / float(max(n, 1)));
    float a = float(i) * GOLDEN_ANGLE;
    return vec2(cos(a), sin(a)) * r;
}

// 在指定层采样 PCSS 软可见度。返回 1=受光，0=阴影。
float sampleLevel(int level, vec3 worldPos, vec3 N, vec3 L,
                  float NdotL, mat2 rot) {
    const int P = pagesPerAxis();
    const int T = pageTexels();
    vec3 Pw = worldPos + N * (1.5 * levelTexelWorld(level) * (1.0 - NdotL));

    vec4 clip = u.vsmLevelVP[level] * vec4(Pw, 1.0);
    if (abs(clip.w) < 1e-7) return 1.0;
    vec3 ndc = clip.xyz / clip.w;
    vec2 uv = ndc.xy * 0.5 + 0.5;
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) return 1.0;
    if (ndc.z < 0.0 || ndc.z > 1.0) return 1.0;
    float receiverDepth = ndc.z;

    vec2 virtualTexel = uv * float(P * T) - 0.5;

    // 斜率相关深度偏置（世界米）
    float slope = sqrt(max(1.0 - NdotL * NdotL, 0.0)) / max(NdotL, 0.15);
    float worldBias = u.params.w
                    + levelTexelWorld(level) * (0.4 + 0.6 * min(slope, 8.0));
    float bias = worldBias / max(levelDepthRange(level), 1.0);

    vec2 baseTexel = virtualTexel;

    // 中心页表项：解析一次，供本像素所有同页 tap 复用
    ivec2 vtMaxC   = ivec2(P * T - 1);
    ivec2 centerVt = clamp(ivec2(floor(baseTexel)), ivec2(0), vtMaxC);
    ivec2 centerPage = centerVt / T;
    uint  centerEntry = readPageEntry(level, centerPage);
    bool  centerValid = (centerEntry & 0x80000000u) != 0u;
    ivec2 centerPhys  = ivec2(int(centerEntry & 0x3FFu), int((centerEntry >> 10) & 0x3FFu));

    // 搜索半径（虚拟 texel）
    float searchTexels = clamp(u.pcssParams.x / max(levelTexelWorld(level), 1e-5),
                               1.0, 128.0);

    // ── 1) blocker search ──
    int nb = min(int(u.pcssParams.y), 16);
    float blockerSum = 0.0;
    int blockerCount = 0;
    for (int i = 0; i < nb; ++i) {
        float d = fetchOccluderCached(level, baseTexel + rot * poissonDisk[i] * searchTexels,
                                      centerPage, centerPhys, centerValid);
        if (d >= 0.0 && d + bias < receiverDepth) {
            blockerSum += d;
            blockerCount++;
        }
    }
    if (blockerCount == 0) return 1.0;

    float blockerDepth = blockerSum / float(blockerCount);

    // ── 2) penumbra ──
    float penumbraTexels = (receiverDepth - blockerDepth)
                         / max(blockerDepth, 1e-4) * searchTexels;
    float radiusTexels = clamp(penumbraTexels, 3.0, searchTexels);

    // ── 3) PCF ──
    int nf = min(int(u.pcssParams.z), 16);
    float vis = 0.0;
    for (int i = 0; i < nf; ++i) {
        float d = fetchOccluderBilinearCached(level,
                        baseTexel + rot * diskTap(i, nf) * radiusTexels,
                        centerPage, centerPhys, centerValid);
        vis += (d + bias >= receiverDepth) ? 1.0 : 0.0;
    }
    vis /= float(nf);

    vec2 fade = min(uv, 1.0 - uv);
    float edgeFade = smoothstep(0.0, 2.0 / float(P), min(fade.x, fade.y));
    return mix(1.0, vis, edgeFade);
}

int selectLayer(float dist) {
    const int lc = levelCount();
    int layer = lc - 1;
    for (int i = 0; i < lc; ++i) {
        if (dist < levelFar(i)) { layer = i; break; }
    }
    return layer;
}

void main() {
    // 可见度目标为半分辨率：对齐到实际采样的全分辨率 G-Buffer 纹素中心
    const vec2 fullSize = vec2(textureSize(gDepth, 0));
    const vec2 uvFull = (floor(vUV * fullSize) + 0.5) / fullSize;
    float depth = texture(gDepth, uvFull).r;
    if (depth >= 1.0) { FragColor = 1.0; return; }
    float sunIntensity = u.sunShineDirIntensity.w;
    if (sunIntensity <= 0.001) { FragColor = 1.0; return; }

    vec3 worldPos = worldPosFromDepth(uvFull, depth);
    vec3 N = normalize(texture(gNormal, uvFull).xyz);
    vec3 L = normalize(-u.sunShineDirIntensity.xyz);
    float NdotL = max(dot(N, L), 0.0);
    if (NdotL <= 0.0) { FragColor = 0.0; return; }

    const int P = pagesPerAxis();
    const int lc = levelCount();
    const float blendBand = u.viewPosBlend.w;
    const int debugView = int(u.pcssParams.w);

    float dist = length(worldPos - u.viewPosBlend.xyz);
    int layer = selectLayer(dist);

    // 蓝噪声旋转盘
    vec2 noiseUV = (gl_FragCoord.xy + 0.5) / float(u.noiseParams.x);
    vec3 bn = texture(blueNoiseTex, noiseUV).rgb;
    float angle = bn.r * TAU + float(u.noiseParams.y) * GOLDEN_ANGLE;
    float ca = cos(angle), sa = sin(angle);
    mat2 rot = mat2(ca, -sa, sa, ca);

    // ── 调试视图（输出仍进 R8 可见度，仅调试用）──
    if (debugView == 3) {
        FragColor = debugDepthDelta(layer, worldPos, N, NdotL);
        return;
    }
    if (debugView == 4) {
        FragColor = debugOccluderDepth(layer, worldPos, N, NdotL);
        return;
    }
    if (debugView == 5) {
        vec4 clip = u.vsmLevelVP[layer] * vec4(worldPos, 1.0);
        FragColor = clamp(clip.z / clip.w, 0.0, 1.0);
        return;
    }
    if (debugView != 0) {
        vec4 clip = u.vsmLevelVP[layer] * vec4(worldPos, 1.0);
        vec3 ndc = clip.xyz / clip.w;
        vec2 uv = ndc.xy * 0.5 + 0.5;
        if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) {
            FragColor = 1.0; return;
        }
        ivec2 page = clamp(ivec2(uv * float(P)), ivec2(0), ivec2(P - 1));
        if (debugView == 1) {
            FragColor = fract(sin(dot(vec2(page) + vec2(float(layer) * 37.0),
                                      vec2(12.9898, 78.233))) * 43758.5453);
        } else {
            uint req   = readPageRequest(layer, page);
            uint entry = readPageEntry(layer, page);
            bool valid = (entry & 0x80000000u) != 0u;
            FragColor = (!valid && (req & 1u) != 0u) ? 0.0 : 1.0;
        }
        return;
    }

    float vis = sampleLevel(layer, worldPos, N, L, NdotL, rot);

    // 层边界混合
    if (layer + 1 < lc && dist > levelFar(layer) - blendBand) {
        float visNext = sampleLevel(layer + 1, worldPos, N, L, NdotL, rot);
        float t = smoothstep(levelFar(layer) - blendBand,
                             levelFar(layer) + blendBand, dist);
        vis = mix(vis, visNext, t);
    }
    else if (layer > 0 && dist < levelFar(layer - 1) + blendBand) {
        float visPrev = sampleLevel(layer - 1, worldPos, N, L, NdotL, rot);
        float t = smoothstep(levelFar(layer - 1) - blendBand,
                             levelFar(layer - 1) + blendBand, dist);
        vis = mix(visPrev, vis, t);
    }

    FragColor = vis;
}
