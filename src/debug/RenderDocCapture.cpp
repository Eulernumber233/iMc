#include "RenderDocCapture.h"
#if IMC_TEST_HARNESS

// ─────────────────────────────────────────────────────────────
// RenderDoc in-app API 动态加载实现。
// 只有进程被 RenderDoc 注入（renderdoccmd capture / inject）时 API 才可用；
// 普通启动时 GetAPI 返回 false，测试台静默降级。
// ─────────────────────────────────────────────────────────────
#include "renderdoc/renderdoc_app.h"

#include <windows.h>
#include <cstdlib>
#include <sstream>

namespace {
std::string jsonEscape(const char* s) {
    std::string out;
    if (!s) return out;
    for (const char* p = s; *p; ++p) {
        char c = *p;
        if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out.push_back(c);
    }
    return out;
}
}

RenderDocCapture::~RenderDocCapture() {
    shutdown();
}

bool RenderDocCapture::initialize(std::string* err) {
    if (m_api) return true;

    // 优先按模块名查找（被 renderdoccmd 启动时 DLL 已在进程里）；
    // 否则用 IMC_RENDERDOC_DLL 或常见安装路径。
    HMODULE mod = LoadLibraryA("renderdoc.dll");
    if (!mod) {
        char envPath[MAX_PATH] = { 0 };
        DWORD n = GetEnvironmentVariableA("IMC_RENDERDOC_DLL", envPath, MAX_PATH);
        if (n > 0 && n < MAX_PATH) mod = LoadLibraryA(envPath);
    }
    if (!mod) {
        mod = LoadLibraryA("G:\\EnginSoft\\RenderDoc\\renderdoc.dll");
    }
    if (!mod) {
        if (err) *err = "renderdoc.dll not loaded (launch via renderdoccmd capture)";
        return false;
    }

    auto getAPI = (pRENDERDOC_GetAPI)GetProcAddress(mod, "RENDERDOC_GetAPI");
    if (!getAPI) {
        if (err) *err = "RENDERDOC_GetAPI not found in renderdoc.dll";
        FreeLibrary(mod);
        return false;
    }

    RENDERDOC_API_1_6_0* api = nullptr;
    if (!getAPI(eRENDERDOC_API_Version_1_6_0, (void**)&api) || !api) {
        if (err) *err = "RENDERDOC_GetAPI failed (not running under RenderDoc?)";
        FreeLibrary(mod);
        return false;
    }

    m_module = (void*)mod;
    m_api = (void*)api;
    return true;
}

void RenderDocCapture::shutdown() {
    // 不 FreeLibrary：renderdoc.dll 可能是 renderdoccmd 注入的，提前卸载会破坏
    // 仍被 GL hook 使用的代码；进程退出时由系统统一清理。这里只放弃句柄。
    m_module = nullptr;
    m_api = nullptr;
}

bool RenderDocCapture::triggerCapture(uint32_t frames, std::string* err) {
    if (!m_api) {
        if (err) *err = "RenderDoc API unavailable";
        return false;
    }
    auto* api = (RENDERDOC_API_1_6_0*)m_api;
    if (frames <= 1) {
        api->TriggerCapture();
    } else {
        api->TriggerMultiFrameCapture(frames);
    }
    return true;
}

std::string RenderDocCapture::statusJson() const {
    std::ostringstream os;
    os << "{";
    os << "\"available\":" << (m_api ? "true" : "false");
    if (m_api) {
        auto* api = (RENDERDOC_API_1_6_0*)m_api;
        const char* tmpl = api->GetCaptureFilePathTemplate();
        os << ",\"capture_path_template\":\"" << jsonEscape(tmpl) << "\"";
        os << ",\"capturing\":" << (api->IsFrameCapturing() ? "true" : "false");
        os << ",\"num_captures\":" << api->GetNumCaptures();
        os << ",\"overlay_bits\":" << api->GetOverlayBits();
    }
    os << "}";
    return os.str();
}

#endif // IMC_TEST_HARNESS
