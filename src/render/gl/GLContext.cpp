#include "GLContext.h"
#include "GLCommon.h"
#include "ShaderOptions.h"
#include "TextureMgr.h"
#include "../../core.h"
#include "../../Data.h"
#include "../../RuntimeConfig.h"
#include "../../chunk/BlockType.h"
#include "../../item/ItemRegistry.h"
#include "imgui/imgui.h"
#include "imgui/imgui_impl_glfw.h"
#include "imgui/imgui_impl_opengl3.h"
#include <iostream>
#include <GLFW/glfw3.h>

namespace {
bool g_glfwInitialized = false;

void loadItemIcons() {
    auto tm = TextureMgr::GetInstance();
    const bool debug = RuntimeConfig::get().debugMode;
    size_t loaded = 0;
    ItemRegistry::instance().forEachMutable([&](ItemDefinition& def) {
        if ((!debug || def.loadInDebug) && !def.iconPath.empty()) {
            // TextureMgr basePath = "assets/textures/"，图标是工作目录相对路径。
            const GLuint id = tm->LoadTexture2DManual(def.iconName, "../../" + def.iconPath, false);
            if (id != 0) { def.iconTexture = TextureHandle{ id }; ++loaded; }
        }
    });
    ItemRegistry::instance().setLoadedIconCount(loaded);
    std::cout << "[Render] loaded " << loaded << " item icon textures ("
              << (debug ? "debug" : "full") << " mode)" << std::endl;
}
} // namespace

namespace render::gl {

bool initPersistentContext(GLFWwindow** outPersistent) {
    if (outPersistent) *outPersistent = nullptr;
    if (!glfwInit()) {
        std::cerr << "GLFW init failed" << std::endl;
        return false;
    }
    g_glfwInitialized = true;

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 6);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHint(GLFW_DEPTH_BITS, 24);

    GLFWwindow* window = glfwCreateWindow(1, 1, "persistent", nullptr, nullptr);
    if (!window) {
        std::cerr << "Persistent GL context creation failed" << std::endl;
        glfwTerminate();
        g_glfwInitialized = false;
        return false;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(0);

    glewExperimental = GL_TRUE;
    if (glewInit() != GLEW_OK) {
        std::cerr << "GLEW init (persistent) failed" << std::endl;
        glfwDestroyWindow(window);
        glfwTerminate();
        g_glfwInitialized = false;
        return false;
    }

    if (outPersistent) *outPersistent = window;
    return true;
}

void shutdownPersistentContext(GLFWwindow* persistent) {
    if (persistent) {
        glfwMakeContextCurrent(persistent);
        glfwDestroyWindow(persistent);
    }
    if (g_glfwInitialized) {
        glfwTerminate();
        g_glfwInitialized = false;
    }
}

void initPersistentResources() {
    // 创建 TextureMgr 单例：解析 textures_config.json 并在当前持久化上下文里创建纹理。
    TextureMgr::GetInstance();
    if (RuntimeConfig::get().verboseTextureLoading)
        std::cout << "[Render] Textures loaded into persistent GL context" << std::endl;

    // 注册纹理层名查表：chunk 侧 BlockFaceType/BlockModelRegistry 通过该函数查层索引。
    BlockFaceType::setTextureLayerLookup([](const char* name) -> int {
        return TextureMgr::GetInstance()->GetTextureLayerIndex(name);
    });

    // 物品图标纹理（需在 ItemRegistry JSON 加载后）。
    loadItemIcons();
}

GLFWwindow* createGameWindow(GLFWwindow* sharedContext) {
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 6);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_VISIBLE, GLFW_TRUE);
    glfwWindowHint(GLFW_DEPTH_BITS, 24);

    GLFWwindow* window = glfwCreateWindow((int)SCR_WIDTH, (int)SCR_HEIGHT,
                                          "Open Window", nullptr, sharedContext);
    if (!window) {
        std::cerr << "Window creation failed" << std::endl;
        return nullptr;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(0);

    glewExperimental = GL_TRUE;
    if (glewInit() != GLEW_OK) {
        std::cerr << "GLEW init failed" << std::endl;
        glfwDestroyWindow(window);
        return nullptr;
    }
    return window;
}

void destroyGameWindow(GLFWwindow* window, GLFWwindow* persistentContext) {
    if (window) {
        glfwDestroyWindow(window);
        if (persistentContext) glfwMakeContextCurrent(persistentContext);
    }
}

void setViewport(int x, int y, int width, int height) {
    glViewport(x, y, width, height);
}

void presentWindow(GLFWwindow* window) {
    glfwSwapBuffers(window);
}

std::vector<int> pollGlErrors() {
    std::vector<int> errors;
    for (int guard = 0; guard < 16; ++guard) {
        const GLenum e = glGetError();
        if (e == GL_NO_ERROR) break;
        errors.push_back((int)e);
    }
    return errors;
}

bool debugUiBackendInit(GLFWwindow* window) {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;             // 不生成 imgui.ini（不持久化窗口布局）
    ImGui::StyleColorsDark();
    // install_callbacks = true：ImGui 安装自己的 GLFW 回调，并链式转发给
    // World 之前注册的回调（故游戏输入回调仍会触发；由 World 按 isVisible 决定是否处理）
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 460");
    return true;
}

void debugUiBackendShutdown() {
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
}

void debugUiBackendNewFrame() {
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGui::NewFrame();
}

void debugUiBackendRender(int fbWidth, int fbHeight) {
    ImGui::Render();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, fbWidth, fbHeight);
    // OpenGL3 后端会自行备份/恢复 GL 状态，不会把 blend/depth 等泄漏给下一帧
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
}

} // namespace render::gl
