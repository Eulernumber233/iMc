#include "ShaderOptions.h"

namespace {
int g_forceRecompileShadersOverride = -1;
}

void setForceRecompileShadersOverride(int v) { g_forceRecompileShadersOverride = v; }
int getForceRecompileShadersOverride() { return g_forceRecompileShadersOverride; }
