#version 430 core
// ─────────────────────────────────────────────────────────────
// VSM 移植 · M4：clipmap 阴影可见度采样（PCSS 软半影）
// 输入：G-Buffer 深度/法线 + 每层页表（2D array）+ 共享物理页池。
// 按世界距离选层；层边界过渡带内采样相邻两层并混合。
//
// 每层不再是固定 4-tap PCF，而是与 CSM 同语义的 PCSS：
//   1) blocker search：在光源世界尺寸对应的搜索半径内估计平均遮挡深度；
//   2) penumbra：半影半径 = (receiver - blocker) / blocker × 搜索半径；
//   3) PCF：16 点 Poisson 盘在自适应半径内平均可见度。
// 这样阴影边界由硬阶梯变成连续半影，且半影宽度与 CSM 的 shadow_light_size 一致。
//
// 输出：R8 阳光可见度 [0,1]，下游 shadow_accumulate / deferred_lighting 不变。
// 调用方：VirtualShadowMap::visibilityPass。
// ─────────────────────────────────────────────────────────────
#ifndef MAX_VSM_LEVELS
#define MAX_VSM_LEVELS 4
#endif

in vec2 vTexCoord;
out float FragColor;

uniform sampler2D gDepth;
uniform sampler2D gNormal;
uniform mat4 invProjection;
uniform mat4 invView;

uniform vec3  sunShineDir;
uniform float sunShineIntensity;
uniform vec3  uViewPos;

uniform sampler2D        vsmPool;        // 共享物理页池（DEPTH_COMPONENT32F）
uniform usampler2DArray  vsmPageTable;   // R32UI array：每层一张页表
uniform usampler2DArray  vsmPageRequest; // R32UI array：GPU 页标记位图（调试用）

uniform mat4  vsmLevelVP[MAX_VSM_LEVELS];
uniform float vsmLevelPageWorld[MAX_VSM_LEVELS];
uniform float vsmLevelDepthRange[MAX_VSM_LEVELS];
uniform float vsmLevelTexelWorld[MAX_VSM_LEVELS];
uniform float vsmLevelFar[MAX_VSM_LEVELS];
uniform int   vsmLevelCount;
uniform float vsmBlendBand;
uniform int   vsmPagesPerAxis;
uniform int   vsmPageTexels;
uniform vec2  vsmPoolInvSize;      // 1/池纹理边长（硬件双线性 PCF）
uniform float vsmDepthBias;

uniform float vsmLightSizeWorld;   // PCSS 光源世界尺寸（米）
uniform int   vsmBlockerSamples;   // blocker 搜索抽样数
uniform int   vsmFilterSamples;    // PCF 抽样数

uniform int        vsmDebugView;
uniform sampler2D  blueNoiseTex;
uniform int        blueNoiseSize;
uniform int        frameIndex;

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

vec3 worldPosFromDepth(vec2 uv, float depth) {
    vec4 clip = vec4(uv * 2.0 - 1.0, depth * 2.0 - 1.0, 1.0);
    vec4 viewPos = invProjection * clip;
    viewPos /= viewPos.w;
    return (invView * viewPos).xyz;
}

// 单个虚拟纹素 → 页表（指定层）→ 物理池 → 遮挡物深度（窗口空间 [0,1]）。
// 页未分配/无数据返回 -1.0（视为完全受光）。
float fetchOccluder(int level, vec2 virtualTexel) {
    ivec2 vtMax = ivec2(vsmPagesPerAxis * vsmPageTexels - 1);
    ivec2 vt = clamp(ivec2(floor(virtualTexel)), ivec2(0), vtMax);
    ivec2 page  = vt / vsmPageTexels;
    ivec2 local = vt - page * vsmPageTexels;

    uint entry = texelFetch(vsmPageTable, ivec3(page, level), 0).r;
    if ((entry & 0x80000000u) == 0u) return -1.0;   // 该页未分配 → 无遮挡

    ivec2 phys = ivec2(int(entry & 0x3FFu), int((entry >> 10) & 0x3FFu));
    ivec2 poolTexel = phys * vsmPageTexels + local;
    return texelFetch(vsmPool, poolTexel, 0).r;
}

// 双线性重建：在虚拟纹素空间对 4 个邻域纹素做深度插值（每个邻域独立经页表
// 解析到物理池，故跨页采样也正确）。平面（如地面）在光源正交空间里的深度是
// 光照 XY 的线性函数，最近邻 texelFetch 会得到 ±0.5 texel 的锯齿，与格子拍频
// 形成规则斜纹/acne；双线性插值对线性场是精确的，能整体消除该锯齿。
// 无效纹素（页未分配）按 1.0（无遮挡）参与插值，避免边缘突然变黑。
float fetchOccluderBilinear(int level, vec2 virtualTexel) {
    vec2 p = virtualTexel - 0.5;              // 纹素中心为 .5 的连续坐标
    vec2 f = fract(p);
    ivec2 i0 = ivec2(floor(p));
    ivec2 vtMax = ivec2(vsmPagesPerAxis * vsmPageTexels - 1);

    // 快路径：2×2 邻域落在同一页内（约 126/128 概率）→ 页表只取一次，
    // 省 3 次页表取值，是双线性 PCF 的主要性能开销来源。
    if (i0.x >= 0 && i0.y >= 0 && i0.x + 1 <= vtMax.x && i0.y + 1 <= vtMax.y) {
        ivec2 vt = i0;
        ivec2 page = vt / vsmPageTexels;
        ivec2 local = vt - page * vsmPageTexels;
        if (local.x + 1 < vsmPageTexels && local.y + 1 < vsmPageTexels) {
            uint entry = texelFetch(vsmPageTable, ivec3(page, level), 0).r;
            if ((entry & 0x80000000u) == 0u) return 1.0;   // 未分配 → 无遮挡
            ivec2 phys = ivec2(int(entry & 0x3FFu), int((entry >> 10) & 0x3FFu));
            ivec2 base = phys * vsmPageTexels + local;
            // 同页快路径：池纹理是 GL_LINEAR，硬件双线性一次 texture() 完成 2×2 插值
            // （等价于下面 4 次 texelFetch 的 mix，且省 3 次采样与 6 次 ALU）。
            // 归一化坐标取 base+f 的纹素中心位置，使硬件权重恰为 f。
            vec2 uv = (vec2(base) + f + 0.5) * vsmPoolInvSize;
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
// 一个像素的 blocker/PCF 抽样（除少数跨页 tap 外）绝大多数落在同一页。
// 把中心 tap 的页表项解析一次，同页 tap 直接复用物理页基址，省掉每个 tap
// 一次「R32UI 页表取值 → 依赖物理地址再取池」的串行延迟链，这是 PCSS
// 可见度 pass 的主要延迟来源。跨页 tap 仍回退到逐 tap 查表，语义完全等价。
float fetchOccluderCached(int level, vec2 virtualTexel,
                          ivec2 centerPage, ivec2 centerPhys, bool centerValid) {
    ivec2 vtMax = ivec2(vsmPagesPerAxis * vsmPageTexels - 1);
    ivec2 vt = clamp(ivec2(floor(virtualTexel)), ivec2(0), vtMax);
    ivec2 page  = vt / vsmPageTexels;
    ivec2 local = vt - page * vsmPageTexels;
    ivec2 phys;
    if (page == centerPage) {
        if (!centerValid) return -1.0;
        phys = centerPhys;
    } else {
        uint entry = texelFetch(vsmPageTable, ivec3(page, level), 0).r;
        if ((entry & 0x80000000u) == 0u) return -1.0;
        phys = ivec2(int(entry & 0x3FFu), int((entry >> 10) & 0x3FFu));
    }
    return texelFetch(vsmPool, phys * vsmPageTexels + local, 0).r;
}

// 双线性 + 中心页表缓存：2×2 邻域与中心同页时直接复用缓存基址，
// 走一次硬件双线性 texture()；否则回退到完整双线性路径。
float fetchOccluderBilinearCached(int level, vec2 virtualTexel,
                                  ivec2 centerPage, ivec2 centerPhys, bool centerValid) {
    vec2 p = virtualTexel - 0.5;
    vec2 f = fract(p);
    ivec2 i0 = ivec2(floor(p));
    ivec2 vtMax = ivec2(vsmPagesPerAxis * vsmPageTexels - 1);
    if (i0.x >= 0 && i0.y >= 0 && i0.x + 1 <= vtMax.x && i0.y + 1 <= vtMax.y) {
        ivec2 page  = i0 / vsmPageTexels;
        ivec2 local = i0 - page * vsmPageTexels;
        if (local.x + 1 < vsmPageTexels && local.y + 1 < vsmPageTexels
            && page == centerPage) {
            if (!centerValid) return 1.0;
            ivec2 base = centerPhys * vsmPageTexels + local;
            vec2 uv = (vec2(base) + f + 0.5) * vsmPoolInvSize;
            return texture(vsmPool, uv).r;
        }
    }
    return fetchOccluderBilinear(level, virtualTexel);
}

// 调试：中心 tap 的 (receiverDepth - occluder) 换算回世界米数。0.5=相等，
// 白=接收点更远（按常态应该是受光），黑=遮挡物更远（异常）。
float debugDepthDelta(int level, vec3 worldPos, vec3 N, float NdotL) {
    vec3 P = worldPos + N * (1.5 * vsmLevelTexelWorld[level] * (1.0 - NdotL));
    vec4 clip = vsmLevelVP[level] * vec4(P, 1.0);
    if (abs(clip.w) < 1e-7) return 0.5;
    vec3 ndc = clip.xyz / clip.w;
    vec2 uv = ndc.xy * 0.5 + 0.5;
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) return 0.5;
    if (ndc.z < -1.0 || ndc.z > 1.0) return 0.5;
    float receiverDepth = ndc.z * 0.5 + 0.5;
    vec2 virtualTexel = uv * float(vsmPagesPerAxis * vsmPageTexels) - 0.5;
    float occluder = fetchOccluder(level, virtualTexel);
    if (occluder < 0.0) return 0.5;
    float d = (receiverDepth - occluder) * vsmLevelDepthRange[level];
    return clamp(0.5 + d / 0.10, 0.0, 1.0);   // ±0.05m
}

// 调试：中心 tap 采到的遮挡物归一化深度（1.0 = 无数据/远）。
float debugOccluderDepth(int level, vec3 worldPos, vec3 N, float NdotL) {
    vec3 P = worldPos + N * (1.5 * vsmLevelTexelWorld[level] * (1.0 - NdotL));
    vec4 clip = vsmLevelVP[level] * vec4(P, 1.0);
    if (abs(clip.w) < 1e-7) return 1.0;
    vec3 ndc = clip.xyz / clip.w;
    vec2 uv = ndc.xy * 0.5 + 0.5;
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) return 1.0;
    vec2 virtualTexel = uv * float(vsmPagesPerAxis * vsmPageTexels) - 0.5;
    float d = fetchOccluder(level, virtualTexel);
    return (d < 0.0) ? 1.0 : d;
}

// 采样盘上的第 i 个点（黄金角向日葵分布）：比「Poisson 盘前 n 个点」更均匀
// （常见 16 点 Poisson 盘取前 8 个会偏向左下、缺象限），逐像素蓝噪声旋转后
// 频谱更接近白噪声，能压掉 shadowvis 分块 FFT 里的规则尖峰。
vec2 diskTap(int i, int n) {
    float r = sqrt((float(i) + 0.5) / float(max(n, 1)));
    float a = float(i) * GOLDEN_ANGLE;
    return vec2(cos(a), sin(a)) * r;
}

// 在指定层采样 PCSS 软可见度。返回 1=受光，0=阴影。
float sampleLevel(int level, vec3 worldPos, vec3 N, vec3 L,
                  float NdotL, mat2 rot) {
    // 法线偏移：按该层纹素世界尺度把接收点推离表面
    vec3 P = worldPos + N * (1.5 * vsmLevelTexelWorld[level] * (1.0 - NdotL));

    vec4 clip = vsmLevelVP[level] * vec4(P, 1.0);
    if (abs(clip.w) < 1e-7) return 1.0;
    vec3 ndc = clip.xyz / clip.w;
    vec2 uv = ndc.xy * 0.5 + 0.5;
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) return 1.0;
    if (ndc.z < -1.0 || ndc.z > 1.0) return 1.0;
    float receiverDepth = ndc.z * 0.5 + 0.5;

    vec2 virtualTexel = uv * float(vsmPagesPerAxis * vsmPageTexels) - 0.5;

    // 斜率相关深度偏置（世界米）：正对面 ~1 texel，掠射面按 tan(theta) 放大。
    float slope = sqrt(max(1.0 - NdotL * NdotL, 0.0)) / max(NdotL, 0.15);
    float worldBias = vsmDepthBias
                    + vsmLevelTexelWorld[level] * (0.4 + 0.6 * min(slope, 8.0));
    float bias = worldBias / max(vsmLevelDepthRange[level], 1.0);

    // 说明：此前用「深度阈值抖动 + 亚纹素抖动」试图把最近邻采样的锯齿打散，
    // 实测（vsm_light_size_world=0.05 对照）条纹几乎不变，证明条纹来自最近邻
    // texelFetch 对线性深度场的量化，而非 PCSS 抽样分布。现改为双线性重建
    // （fetchOccluderBilinear），锯齿从源头消除，故移除两处抖动（它们只引入噪声）。
    vec2 baseTexel = virtualTexel;

    // 中心页表项：解析一次，供本像素所有同页 tap 复用（见 fetchOccluderCached）。
    // 页表是 R32UI 数组纹理，每次取值后还要依赖其读地址再取池，形成串行延迟链；
    // 缓存后约 15/16 的 tap 不再各自付一次页表取值。
    ivec2 vtMaxC   = ivec2(vsmPagesPerAxis * vsmPageTexels - 1);
    ivec2 centerVt = clamp(ivec2(floor(baseTexel)), ivec2(0), vtMaxC);
    ivec2 centerPage = centerVt / vsmPageTexels;
    uint  centerEntry = texelFetch(vsmPageTable, ivec3(centerPage, level), 0).r;
    bool  centerValid = (centerEntry & 0x80000000u) != 0u;
    ivec2 centerPhys  = ivec2(int(centerEntry & 0x3FFu), int((centerEntry >> 10) & 0x3FFu));

    // 搜索半径（虚拟 texel）：光源世界尺寸 / 该层 texel 世界尺寸。
    // 上限放宽到 128 texel（L0 约 4m）：原来 32 texel 的硬夹把 L0 半影封顶在 1m，
    // 与 CSM 的有效半影（约 1.4m 搜索半径）不一致，表现为地面软阴影比 CSM 明显小/淡。
    // 仍保留上限避免远层抽样过稀。
    float searchTexels = clamp(vsmLightSizeWorld / max(vsmLevelTexelWorld[level], 1e-5),
                               1.0, 128.0);

    // ── 1) blocker search：估计平均遮挡深度 ──
    // 这里用最近邻即可：blocker 只贡献「平均深度」，锯齿零均值会在平均中抵消，
    // 且省下 3 次额外取值（性能关键，双线性只在决定可见度的 PCF 里用）。
    // 分布沿用 Poisson 盘（与 CSM 一致）：其外圈点更多，估计的半影更接近 CSM；
    // 黄金角螺旋只用于第 3 步的 PCF（那里需要频谱均匀来压条纹）。
    int nb = min(vsmBlockerSamples, 16);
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
    if (blockerCount == 0) return 1.0;   // 无遮挡

    float blockerDepth = blockerSum / float(blockerCount);

    // ── 2) penumbra：半影半径随遮挡距离线性增长（与 CSM 公式一致）──
    float penumbraTexels = (receiverDepth - blockerDepth)
                         / max(blockerDepth, 1e-4) * searchTexels;
    // 半影半径下限从 1.5 提到 3.0 texel：CSM 的近级联纹素更细、其软半影把地面
    // 自遮挡与硬阴影边一起抹平；VSM 用 3 texel 下限得到同等软化度——地面自遮挡
    // 暗化量更接近 CSM（降低 shadowvis 均值差），同时墙面硬阴影边变柔、FFT 尖峰下降。
    float radiusTexels = clamp(penumbraTexels, 3.0, searchTexels);

    // ── 3) PCF：自适应半径内的可见度平均 ──
    int nf = min(vsmFilterSamples, 16);
    float vis = 0.0;
    for (int i = 0; i < nf; ++i) {
        float d = fetchOccluderBilinearCached(level, baseTexel + rot * diskTap(i, nf) * radiusTexels,
                                              centerPage, centerPhys, centerValid);
        vis += (d + bias >= receiverDepth) ? 1.0 : 0.0;
    }
    vis /= float(nf);

    vec2 fade = min(uv, 1.0 - uv);
    float edgeFade = smoothstep(0.0, 2.0 / float(vsmPagesPerAxis), min(fade.x, fade.y));
    return mix(1.0, vis, edgeFade);
}

int selectLayer(float dist) {
    int layer = vsmLevelCount - 1;
    for (int i = 0; i < vsmLevelCount; ++i) {
        if (dist < vsmLevelFar[i]) { layer = i; break; }
    }
    return layer;
}

void main() {
    float depth = texture(gDepth, vTexCoord).r;
    if (depth >= 1.0) { FragColor = 1.0; return; }
    if (sunShineIntensity <= 0.001) { FragColor = 1.0; return; }

    vec3 worldPos = worldPosFromDepth(vTexCoord, depth);
    vec3 N = normalize(texture(gNormal, vTexCoord).xyz);
    vec3 L = normalize(-sunShineDir);
    float NdotL = max(dot(N, L), 0.0);
    if (NdotL <= 0.0) { FragColor = 0.0; return; }

    float dist = length(worldPos - uViewPos);
    int layer = selectLayer(dist);

    // 蓝噪声旋转盘：每像素角度固定（时域累积靠 frameIndex 逐帧转动）。
    // 提到 main() 里算一次，层边界混合调用两次 sampleLevel 时不再重复 sin/cos + 采样。
    vec2 noiseUV = (gl_FragCoord.xy + 0.5) / float(blueNoiseSize);
    vec3 bn = texture(blueNoiseTex, noiseUV).rgb;
    float angle = bn.r * TAU + float(frameIndex) * GOLDEN_ANGLE;
    float ca = cos(angle), sa = sin(angle);
    mat2 rot = mat2(ca, -sa, sa, ca);

    // ── 调试视图（输出仍进 R8 可见度，仅调试用）── // TODO 着色器里的调试同样使用调试宏包裹，cpu端传入
    if (vsmDebugView == 3) {
        FragColor = debugDepthDelta(layer, worldPos, N, NdotL);
        return;
    }
    if (vsmDebugView == 4) {
        // 遮挡物归一化深度原始值（1.0 = 无数据/未渲染）
        FragColor = debugOccluderDepth(layer, worldPos, N, NdotL);
        return;
    }
    if (vsmDebugView == 5) {
        // 接收点在该层的归一化深度（与 debug4 对比可判断遮挡物是否存在）
        vec4 clip = vsmLevelVP[layer] * vec4(worldPos, 1.0);
        FragColor = clamp(clip.z / clip.w * 0.5 + 0.5, 0.0, 1.0);
        return;
    }
    if (vsmDebugView != 0) {
        vec4 clip = vsmLevelVP[layer] * vec4(worldPos, 1.0);
        vec3 ndc = clip.xyz / clip.w;
        vec2 uv = ndc.xy * 0.5 + 0.5;
        if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) {
            FragColor = 1.0; return;
        }
        ivec2 page = clamp(ivec2(uv * float(vsmPagesPerAxis)),
                           ivec2(0), ivec2(vsmPagesPerAxis - 1));
        if (vsmDebugView == 1) {
            // 层号 + 页坐标的稳定 hash
            FragColor = fract(sin(dot(vec2(page) + vec2(float(layer) * 37.0),
                                      vec2(12.9898, 78.233))) * 43758.5453);
        } else {
            uint req   = texelFetch(vsmPageRequest, ivec3(page, layer), 0).r;
            uint entry = texelFetch(vsmPageTable, ivec3(page, layer), 0).r;
            bool valid = (entry & 0x80000000u) != 0u;
            FragColor = (!valid && (req & 1u) != 0u) ? 0.0 : 1.0;
        }
        return;
    }

    float vis = sampleLevel(layer, worldPos, N, L, NdotL, rot);

    // 层边界混合：阈值两侧使用同一对层和同一个 t，保证连续。
    // 上边界：当前层的远端 → 与下一层混合。
    if (layer + 1 < vsmLevelCount && dist > vsmLevelFar[layer] - vsmBlendBand) {
        float visNext = sampleLevel(layer + 1, worldPos, N, L, NdotL, rot);
        float t = smoothstep(vsmLevelFar[layer] - vsmBlendBand,
                             vsmLevelFar[layer] + vsmBlendBand, dist);
        vis = mix(vis, visNext, t);
    }
    // 下边界：当前层的近端 → 与上一层混合（同一 t 公式）
    else if (layer > 0 && dist < vsmLevelFar[layer - 1] + vsmBlendBand) {
        float visPrev = sampleLevel(layer - 1, worldPos, N, L, NdotL, rot);
        float t = smoothstep(vsmLevelFar[layer - 1] - vsmBlendBand,
                             vsmLevelFar[layer - 1] + vsmBlendBand, dist);
        vis = mix(visPrev, vis, t);
    }

    FragColor = vis;
}
