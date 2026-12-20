#version 460

// 区块 G-Buffer 几何 pass 顶点着色器（Vulkan 版，对应 GL 的 shader/g_buffer.vert）。
// 逐实例数据来自 arena VBO 的 binding 1（8 字节 InstanceData），
// section 原点由 set 3 binding 0 的 SectionBases[gl_DrawID] 给出
// （gl_DrawID 需要 Vulkan 1.1 shaderDrawParameters 特性）。
// 描述符约定：
//   set 0: 每帧全局 UBO（视图/投影/太阳）
//   set 2: 材质/纹理（方块纹理数组 sampler2DArray）
//   set 3: 大块只读 SSBO（sectionBases / quad 表 / 端面层查表）

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aTexCoord;
layout(location = 5) in uint aPacked;        // CUBE: x4|y4|z4|face3|orient4 / MODEL: x4|y4|z4|quadId19|flag
layout(location = 7) in uint aBlockType;     // 16-bit
layout(location = 8) in uint aTextureLayer;  // CUBE: 纹理层 / MODEL: localQuadIndex（GPU 不用）

layout(std140, set = 0, binding = 0) uniform FrameUniforms {
    mat4 view;
    mat4 projection;
    mat4 viewProj;
    mat4 invViewProj;
    vec4 cameraPos;
    vec4 sunDir;
    vec4 sunColor;
    vec4 ambientColor;
    vec4 params;
} frame;

// 与 m_commands 同序：第 i 条 indirect 命令对应 sectionBases[i]
layout(std430, set = 3, binding = 0) readonly buffer SectionBases {
    vec4 sectionBases[];   // xyz = (chunkX*16, sectionY*16, chunkZ*16); w 保留
};

// 模型 quad 表（BlockModelRegistry 烘焙）。布局与 C++ GpuQuad 严格一致。
struct Quad {
    vec4 p0;      // xyz = corner0
    vec4 p1;
    vec4 p2;
    vec4 p3;
    vec4 n;       // xyz = normal
    vec4 uv01;    // (u0, v0, u1, v1)
    vec4 uv23;    // (u2, v2, u3, v3)
    uvec4 meta;   // x = textureLayer, y = flags
};
layout(std430, set = 3, binding = 1) readonly buffer QuadTable {
    Quad quads[];
};

// 端面纹理层查表（CPU 端 BlockFaceType::end_layer_by_type 上传）
layout(std430, set = 3, binding = 2) readonly buffer EndLayerLookup {
    int lookup[256];
};

layout(location = 0) out vec3 vWorldPos;
layout(location = 1) out vec3 vNormal;
layout(location = 2) out vec2 vTexCoord;
layout(location = 3) flat out int vBlockType;
layout(location = 4) flat out int vFaceIndex;
layout(location = 5) flat out int vTextureLayer;
layout(location = 6) flat out int vFlags;

const mat4 faceMatrices[6] = mat4[](
    // 0: RIGHT (+X)
    mat4(0,0,-1,0, 0,1,0,0, 1,0,0,0, 0.5,0,0,1),
    // 1: LEFT (-X)
    mat4(0,0,1,0, 0,1,0,0, -1,0,0,0, -0.5,0,0,1),
    // 2: FRONT (+Z)
    mat4(1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0.5,1),
    // 3: BACK (-Z)
    mat4(-1,0,0,0, 0,1,0,0, 0,0,-1,0, 0,0,-0.5,1),
    // 4: UP (+Y)
    mat4(1,0,0,0, 0,0,-1,0, 0,1,0,0, 0,0.5,0,1),
    // 5: DOWN (-Y)
    mat4(1,0,0,0, 0,0,1,0, 0,-1,0,0, 0,-0.5,0,1)
);

// axis 编号：0=X, 1=Z, 2=Y。BlockFace / BlockOrient 0..5 → axis = idx>>1。
const int kVAxis[6] = int[6](2, 2, 2, 2, 1, 1);

bool isEndFace(int face, int orient) {
    if (orient == 0xF) return false;     // ORIENT_NONE
    return (face >> 1) == (orient >> 1);
}

bool shouldRotateUV(int face, int orient) {
    if (orient == 0xF) return false;
    int orientAxis = orient >> 1;
    if (orientAxis == 2) return false;             // 主轴 Y
    if ((face >> 1) == orientAxis) return false;   // 端面
    return kVAxis[face] != orientAxis;             // V 轴已对齐主轴 → 不转
}

void main() {
    int lx = int( aPacked        & 0xFu);
    int ly = int((aPacked >> 4)  & 0xFu);
    int lz = int((aPacked >> 8)  & 0xFu);

    vec3 sectionBase = sectionBases[gl_DrawID].xyz;
    vec3 blockOrigin = sectionBase + vec3(float(lx), float(ly), float(lz));

    if ((aPacked & 0x80000000u) != 0u) {
        // ── 模型 quad 路径（火把等）────────────────────────────────
        uint qid = (aPacked >> 12) & 0x7FFFu;
        Quad q = quads[qid];

        vec4 corner;
        vec2 uv;
        if (gl_VertexIndex == 0)      { corner = q.p0; uv = q.uv01.xy; }
        else if (gl_VertexIndex == 1) { corner = q.p1; uv = q.uv01.zw; }
        else if (gl_VertexIndex == 2) { corner = q.p2; uv = q.uv23.xy; }
        else                       { corner = q.p3; uv = q.uv23.zw; }

        vWorldPos     = blockOrigin + corner.xyz;
        vNormal       = q.n.xyz;
        vTexCoord     = uv;
        vBlockType    = int(aBlockType);
        vFaceIndex    = -1;
        vTextureLayer = int(q.meta.x);
        vFlags        = int(q.meta.y);
        gl_Position = frame.viewProj * vec4(vWorldPos, 1.0);
        return;
    }

    // ── 立方体快速路径 ────────────────────────────────────────────
    int face   = int((aPacked >> 12) & 0x7u);
    int orient = int((aPacked >> 15) & 0xFu);

    vec3 blockPos = blockOrigin + vec3(0.5);

    mat4 faceMatrix = faceMatrices[face];
    mat4 translation = mat4(1.0);
    translation[3] = vec4(blockPos, 1.0);
    mat4 model = translation * faceMatrix;

    vWorldPos = (model * vec4(aPos, 1.0)).xyz;
    vNormal = mat3(faceMatrix) * aNormal;

    vec2 uv = aTexCoord;
    if (shouldRotateUV(face, orient)) {
        uv = vec2(uv.y, 1.0 - uv.x);
    }
    vTexCoord = uv;

    vBlockType = int(aBlockType);
    vFaceIndex = face;

    int layer = int(aTextureLayer);
    if (isEndFace(face, orient)) {
        int endLayer = lookup[int(aBlockType)];
        if (endLayer >= 0) layer = endLayer;
    }
    vTextureLayer = layer;
    vFlags = 0;

    gl_Position = frame.viewProj * vec4(vWorldPos, 1.0);
}
