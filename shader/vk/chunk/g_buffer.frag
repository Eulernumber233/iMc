#version 460

// 区块 G-Buffer 片元着色器（Vulkan 版，对应 GL 的 shader/g_buffer.frag）。
// 输出 4 张颜色附件（格式与 GL 版一致）：
//   location 0 gPosition   RGBA16F  xyz = 世界坐标, w = 线性视距
//   location 1 gNormal     RGBA16F  xyz = 世界空间法线
//   location 2 gAlbedo     RGBA8    rgb = 纹理反照率, a = alpha
//   location 3 gProperties RGBA8    r = blockType/255, g = 自发光, b = 粗糙度, a = 金属度

const int FACEFRONT = 2;
const int FACEBACK = 3;
const int FACERIGHT = 0;
const int FACELEFT = 1;
const int FACEUP = 4;
const int FACEDOWN = 5;

const int BLOCK_ERRER = 255;
const int BLOCK_AIR = 0;
const int BLOCK_STONE = 1;
const int BLOCK_DIRT = 2;
const int BLOCK_GRASS = 3;
const int BLOCK_WATER = 4;
const int BLOCK_SAND = 5;
const int BLOCK_WOOD = 6;
const int BLOCK_LEAVES = 7;

layout(location = 0) in vec3 vWorldPos;
layout(location = 1) in vec3 vNormal;
layout(location = 2) in vec2 vTexCoord;
layout(location = 3) flat in int vBlockType;
layout(location = 4) flat in int vFaceIndex;
layout(location = 5) flat in int vTextureLayer;
layout(location = 6) flat in int vFlags;          // 模型 quad 标志（bit0 = alpha test）

layout(location = 0) out vec4 gPosition;
layout(location = 1) out vec4 gNormal;
layout(location = 2) out vec4 gAlbedo;
layout(location = 3) out vec4 gProperties;

layout(set = 2, binding = 0) uniform sampler2DArray uTextureArray;

// 与投影矩阵（perspectiveRH_ZO, near/far）一致
const float NEAR = 0.1;
const float FAR = 1000.0;

// Vulkan 深度 [0,1]（右手系 ZO）→ 线性视距（正值）
float LinearizeDepth(float depth) {
    return (NEAR * FAR) / (FAR - depth * (FAR - NEAR));
}

void main() {
    if (vBlockType == BLOCK_ERRER) discard;
    gPosition = vec4(vWorldPos, LinearizeDepth(gl_FragCoord.z));
    gNormal = vec4(normalize(vNormal), 0.0);

    vec4 albedo = texture(uTextureArray, vec3(vTexCoord, vTextureLayer));

    // 模型方块（火把等）贴图带透明区域：alpha 测试丢弃
    if ((vFlags & 1) != 0 && albedo.a < 0.5) discard;
    gAlbedo = albedo;

    // 草方块顶面特殊颜色调制
    if (vBlockType == BLOCK_GRASS && vFaceIndex == FACEUP) {
        gAlbedo.rgb *= vec3(140.0, 230.0, 60.0) / 255.0;
    }

    gProperties = vec4(
        float(vBlockType) / 255.0,
        0.0,
        0.8,
        0.0
    );
}
