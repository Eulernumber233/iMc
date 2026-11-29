#version 460 core
// ─────────────────────────────────────────────────────────────
// VSM 移植 · M1：页渲染深度片段着色器（实例化路径）
// 深度由硬件写入池纹理；只丢弃 BLOCK_ERRER 占位面（复用/释放的 slot）。
// 调用方：VirtualShadowMap::renderPages。
// ─────────────────────────────────────────────────────────────

flat in int vBlockType;

const int BLOCK_ERRER = 255;

void main() {
    if (vBlockType == BLOCK_ERRER) discard;
    // 深度由硬件写入深度附件，无颜色输出。
}
