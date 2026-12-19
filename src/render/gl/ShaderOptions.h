#pragma once

// 着色器重编覆盖开关（命令行 --rebuild-shaders / --no-rebuild-shaders）。
// -1 = 未设置（由 RuntimeConfig::forceRecompileShaders 决定），0 = 强制不重编，1 = 强制重编。
// 放在独立无 GL 依赖的头里，供 CliManager 等上层设置，而 Shader 实现位于 render/gl。
void setForceRecompileShadersOverride(int v);
int getForceRecompileShadersOverride();
