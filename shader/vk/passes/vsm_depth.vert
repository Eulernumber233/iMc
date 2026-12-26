#version 460

// VSM 虚拟阴影 · 页渲染深度顶点着色器（Vulkan 版，对应 GL 的 shader/vsm_depth.vert）。
// 与 shadow_mapping_depth.vert 相同，额外用 push constant 的 uSectionBaseOffset 支持
// 「逐页命令子区间」：每页一次 vkCmdDrawIndexedIndirect，gl_DrawID 从 0 重新计数，
// 需要加上该页在全局 sectionBases 数组中的起点偏移。
// 描述符约定：set 3 binding 0 = sectionBases（VSM 每帧槽页基址数组），
//            set 3 binding 1 = QuadTable（模型 quad，复用 VkChunkRenderer 的静态表）。

layout(push_constant) uniform Push {
    mat4 lightSpaceMatrix;
    int uSectionBaseOffset;
} pc;

layout(location = 0) in vec3 aPos;
layout(location = 5) in uint aPacked;        // CUBE: x4|y4|z4|face3|orient4 / MODEL: x4|y4|z4|quadId19|flag
layout(location = 7) in uint aBlockType;     // 16-bit

layout(std430, set = 3, binding = 0) readonly buffer SectionBases {
    vec4 sectionBases[];
};

struct Quad {
    vec4 p0;
    vec4 p1;
    vec4 p2;
    vec4 p3;
    vec4 n;
    vec4 uv01;
    vec4 uv23;
    uvec4 meta;
};
layout(std430, set = 3, binding = 1) readonly buffer QuadTable {
    Quad quads[];
};

layout(location = 0) flat out int vBlockType;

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

void main() {
    vBlockType = int(aBlockType);

    int lx = int( aPacked        & 0xFu);
    int ly = int((aPacked >> 4)  & 0xFu);
    int lz = int((aPacked >> 8)  & 0xFu);

    vec3 sectionBase = sectionBases[pc.uSectionBaseOffset + gl_DrawID].xyz;
    vec3 blockOrigin = sectionBase + vec3(float(lx), float(ly), float(lz));

    if ((aPacked & 0x80000000u) != 0u) {
        // 模型 quad：角点直接从表里取
        uint qid = (aPacked >> 12) & 0x7FFFu;
        Quad q = quads[qid];
        vec4 corner = (gl_VertexIndex == 0) ? q.p0 :
                      (gl_VertexIndex == 1) ? q.p1 :
                      (gl_VertexIndex == 2) ? q.p2 : q.p3;
        vec3 worldPos = blockOrigin + corner.xyz;
        gl_Position = pc.lightSpaceMatrix * vec4(worldPos, 1.0);
        return;
    }

    int face = int((aPacked >> 12) & 0x7u);
    vec3 blockPos = blockOrigin + vec3(0.5);

    mat4 faceMatrix = faceMatrices[face];
    mat4 translation = mat4(1.0);
    translation[3] = vec4(blockPos, 1.0);
    mat4 model = translation * faceMatrix;
    gl_Position = pc.lightSpaceMatrix * model * vec4(aPos, 1.0);
}
