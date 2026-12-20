#include "RenderBackend.h"
#include "../RuntimeConfig.h"
#include <cctype>
#include <iostream>

namespace {

int g_override = -1;          // -1 = 未覆盖，0 = OpenGL，1 = Vulkan
bool g_resolved = false;
RenderBackend g_active = RenderBackend::OpenGL;

std::string toLowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

} // namespace

bool parseRenderBackendName(const std::string& name, RenderBackend* out) {
    const std::string s = toLowerAscii(name);
    if (s == "opengl" || s == "gl") {
        if (out) *out = RenderBackend::OpenGL;
        return true;
    }
    if (s == "vulkan" || s == "vk") {
        if (out) *out = RenderBackend::Vulkan;
        return true;
    }
    return false;
}

const char* renderBackendName(RenderBackend backend) {
    switch (backend) {
    case RenderBackend::OpenGL: return "opengl";
    case RenderBackend::Vulkan: return "vulkan";
    }
    return "unknown";
}

void setRenderBackendOverride(RenderBackend backend) {
    g_override = static_cast<int>(backend);
    g_resolved = false;
}

void clearRenderBackendOverride() {
    g_override = -1;
    g_resolved = false;
}

RenderBackend getActiveRenderBackend() {
    if (g_resolved) return g_active;

    if (g_override >= 0) {
        g_active = static_cast<RenderBackend>(g_override);
    } else {
        const std::string& cfgName = RuntimeConfig::get().renderBackend;
        RenderBackend parsed = RenderBackend::OpenGL;
        if (parseRenderBackendName(cfgName, &parsed)) {
            g_active = parsed;
        } else {
            std::cerr << "[RenderBackend] 未知的 render_backend=\"" << cfgName
                      << "\"，回退到 opengl（可选 opengl / vulkan）" << std::endl;
            g_active = RenderBackend::OpenGL;
        }
    }
    g_resolved = true;
    std::cout << "[RenderBackend] " << renderBackendName(g_active) << std::endl;
    return g_active;
}
