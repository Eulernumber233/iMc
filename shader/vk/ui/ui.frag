#version 460
// Vulkan UI 片段着色器：逐行对照 GL shader/ui.frag 的语义。
//   - 纯色矩形绑定 1x1 白纹理，普通纹理/数字走 tex * color；
//   - 文本模式：rgb 取顶点颜色（textColor），alpha 取纹理 alpha；
//   - 圆角矩形用元素局部像素坐标做 SDF 裁剪（避免依赖 gl_FragCoord 原点差异）。
layout(set = 0, binding = 0) uniform sampler2D uTexture;

layout(location = 0) in vec2 vUV;
layout(location = 1) in vec4 vColor;
layout(location = 2) in vec4 vRect;
layout(location = 3) in vec2 vLocal;

layout(location = 0) out vec4 outFragColor;

void main() {
    const int flags = int(vRect.w + 0.5);
    const bool isText = (flags & 1) != 0;
    const bool isRounded = (flags & 2) != 0;

    vec4 tex = texture(uTexture, vUV);
    vec4 finalColor;
    if (isText) {
        finalColor = vec4(vColor.rgb, vColor.a * tex.a);
    } else {
        if (tex.a < 0.01) discard;
        finalColor = vec4(tex.rgb * vColor.rgb, tex.a * vColor.a);
    }

    if (isRounded) {
        vec2 halfSize = vRect.xy * 0.5;
        vec2 center = halfSize;
        float radius = vRect.z;
        vec2 q = abs(vLocal - center) - halfSize + radius;
        float dist = min(max(q.x, q.y), 0.0) + length(max(q, vec2(0.0))) - radius;
        if (dist > 0.0) discard;
    }

    outFragColor = finalColor;
}
