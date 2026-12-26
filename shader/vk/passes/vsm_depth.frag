#version 460

// VSM 虚拟阴影 · 页渲染深度片段着色器（Vulkan 版，对应 GL 的 shader/vsm_depth.frag）。
// 深度由硬件写入页池深度附件；只丢弃 BLOCK_ERRER 占位面（复用/释放的 slot）。

layout(location = 0) flat in int vBlockType;

const int BLOCK_ERRER = 255;

void main() {
    if (vBlockType == BLOCK_ERRER) discard;
}
