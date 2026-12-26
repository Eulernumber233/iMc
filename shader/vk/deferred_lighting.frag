#version 460

// 延迟光照 pass 片元着色器（Vulkan 完整版，对应 GL 的 shader/deferred_lighting.frag）。
// 描述符约定：
//   set 0 binding 0: 每帧光照 UBO（逆矩阵、太阳/环境光、AO/点光参数）
//   set 1 binding 0..5: G-Buffer（gDepth/gNormal/gAlbedo/gProperties/aoTex/shadowVisibility）
//   set 3 binding 0..1: 体素块光照 SSBO（LightCache / SectionMap）

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 FragColor;

const int MAX_POINT_LIGHTS = 4;

layout(std140, set = 0, binding = 0) uniform LightingUniforms {
    mat4 invProjection;
    mat4 invView;
    vec4 sunShineAmbient;
    vec4 sunShineDiffuse;
    vec4 sunShineDir;
    vec4 sunShinePos;
    vec4 viewPosAo;          // xyz = 相机位置, w = aoStrength
    vec4 camSecMin;          // xyz = 相机 section 最小坐标
    vec4 camSecRange;        // xyz = section 坐标范围
    vec4 sunShineIntensity;  // x = 1 (兼容保留)
    ivec4 pointLightCount;   // x = 启用点光数
    vec4 pointLightPos[MAX_POINT_LIGHTS];
    vec4 pointLightColor[MAX_POINT_LIGHTS];
    vec4 pointLightParams[MAX_POINT_LIGHTS]; // x = radius, y = intensity
} u;

layout(set = 1, binding = 0) uniform sampler2D gDepth;
layout(set = 1, binding = 1) uniform sampler2D gNormal;
layout(set = 1, binding = 2) uniform sampler2D gAlbedo;
layout(set = 1, binding = 3) uniform sampler2D gProperties;
layout(set = 1, binding = 4) uniform sampler2D aoTex;
layout(set = 1, binding = 5) uniform sampler2D shadowVisibility;

layout(std430, set = 3, binding = 0) readonly buffer LightCacheSSBO {
    uint lightData[];        // 每 cell: R|G<<8|B<<16|A<<24
};
layout(std430, set = 3, binding = 1) readonly buffer SectionMapSSBO {
    int sectionOffsets[];    // 每 entry: lightData 中的基偏移，-1 = 无光
};

vec3 sampleLightCache(vec3 worldPos) {
    ivec3 camMin = ivec3(u.camSecMin.xyz);
    ivec3 camRange = ivec3(u.camSecRange.xyz);

    ivec3 sec;
    sec.x = int(floor(worldPos.x / 16.0));
    sec.y = int(floor(worldPos.y / 16.0));
    sec.z = int(floor(worldPos.z / 16.0));

    ivec3 rel = sec - camMin;
    if (rel.x < 0 || rel.x >= camRange.x ||
        rel.y < 0 || rel.y >= camRange.y ||
        rel.z < 0 || rel.z >= camRange.z)
        return vec3(0.0);

    int mapIdx = rel.x + rel.y * camRange.x + rel.z * camRange.x * camRange.y;
    if (mapIdx < 0 || mapIdx >= camRange.x * camRange.y * camRange.z)
        return vec3(0.0);

    int dataOffset = sectionOffsets[mapIdx];
    if (dataOffset < 0) return vec3(0.0);

    ivec3 local;
    local.x = int(mod(floor(worldPos.x), 16.0));
    local.y = int(mod(floor(worldPos.y), 16.0));
    local.z = int(mod(floor(worldPos.z), 16.0));
    local = (local + 16) % 16;

    int cellIdx = dataOffset + local.x + local.z * 16 + local.y * 256;
    if (cellIdx < 0) return vec3(0.0);

    uint packedLight = lightData[cellIdx];
    return vec3(float(packedLight & 0xFFu) / 255.0,
                float((packedLight >> 8) & 0xFFu) / 255.0,
                float((packedLight >> 16) & 0xFFu) / 255.0);
}

struct GBufferData {
    vec3 position;
    vec3 normal;
    vec3 albedo;
    int blockType;
    float emissive;
    float roughness;
    float metallic;
};

// 从深度纹理 + 屏幕 UV 重建世界空间位置（Vulkan 深度 [0,1]）
vec3 worldPosFromDepth(vec2 uv, float depth) {
    vec4 clip = vec4(uv * 2.0 - 1.0, depth, 1.0);
    vec4 viewPos = u.invProjection * clip;
    viewPos /= viewPos.w;
    return (u.invView * viewPos).xyz;
}

GBufferData readGBuffer(vec2 texCoord) {
    GBufferData data;
    float depth = texture(gDepth, texCoord).r;
    vec4 normalData = texture(gNormal, texCoord);
    vec4 albedoData = texture(gAlbedo, texCoord);
    vec4 propData = texture(gProperties, texCoord);

    data.position = worldPosFromDepth(texCoord, depth);
    data.normal = normalize(normalData.xyz);
    data.albedo = albedoData.rgb;
    data.blockType = int(propData.r * 255.0);
    data.emissive = propData.g;
    data.roughness = propData.b;
    data.metallic = propData.a;
    return data;
}

void main() {
    float depth = texture(gDepth, vUV).r;
    if (depth >= 0.9999) discard; // 天空：与 GL 一致交由清屏色

    GBufferData data = readGBuffer(vUV);
    if (data.blockType == 0) discard;

    vec3 dirLightDir = normalize(-u.sunShineDir.xyz);
    float dirDiff = max(dot(data.normal, dirLightDir), 0.0);
    vec3 dirDiffuse = u.sunShineDiffuse.rgb * dirDiff * data.albedo;

    float visibility = texture(shadowVisibility, vUV).r;
    vec3 dirLightResult = visibility * dirDiffuse;

    float ao = texture(aoTex, vUV).r;
    float effectiveAO = mix(1.0, ao, u.viewPosAo.w);
    vec3 ambient = u.sunShineAmbient.rgb * data.albedo * effectiveAO;

    vec3 samplePos = data.position + data.normal * 0.01;
    vec3 blockLight = sampleLightCache(samplePos);
    // 体素块光本身已有 flood-fill 的遮挡/距离衰减，不再叠乘屏幕空间 AO（避免双重遮挡）
    vec3 blockLightResult = blockLight * data.albedo;

    vec3 emissiveResult = data.albedo * data.emissive;

    vec3 result = ambient + dirLightResult + blockLightResult + emissiveResult;

    int pointCount = u.pointLightCount.x;
    for (int i = 0; i < pointCount && i < MAX_POINT_LIGHTS; ++i) {
        vec3 Lv = u.pointLightPos[i].xyz - data.position;
        float d2 = dot(Lv, Lv);
        float radius = u.pointLightParams[i].x;
        float r2 = radius * radius;
        if (d2 < r2) {
            float atten = 1.0 - d2 / r2;
            atten *= atten;
            float ndl = max(dot(data.normal, normalize(Lv)), 0.0);
            result += u.pointLightColor[i].rgb * u.pointLightParams[i].y
                    * atten * ndl * data.albedo;
        }
    }

    FragColor = vec4(result, 1.0);
}
