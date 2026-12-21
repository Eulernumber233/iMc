#version 460

// CSM 阴影深度 pass 片元着色器（Vulkan 版，对应 GL 的 shader/shadow_mapping_depth.frag）。
// 深度由硬件写入深度附件，无颜色输出；仅丢弃 BLOCK_ERRER 占位面。

layout(location = 0) flat in int vBlockType;

const int BLOCK_ERRER = 255;

void main() {
    if (vBlockType == BLOCK_ERRER) discard;
}
