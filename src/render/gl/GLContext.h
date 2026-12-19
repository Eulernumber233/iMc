#pragma once
#include <vector>
struct GLFWwindow;

// OpenGL 上下文/窗口渲染侧初始化与持久资源管理。
// 平台侧（CliManager）负责菜单、输入、窗口位置/图标/IME；GL 上下文、GLEW、
// TextureMgr / 物品图标等 GL 资源全部集中在这里，避免上层直接调用 GL API。
namespace render::gl {

bool initPersistentContext(GLFWwindow** outPersistent);
void shutdownPersistentContext(GLFWwindow* persistent);

// 在持久化上下文资源初始化完成后调用（TextureMgr 加载纹理、注册纹理层查表、加载物品图标）。
void initPersistentResources();

GLFWwindow* createGameWindow(GLFWwindow* sharedContext);
void destroyGameWindow(GLFWwindow* window, GLFWwindow* persistentContext);

void setViewport(int x, int y, int width, int height);
void presentWindow(GLFWwindow* window);

// 取出并清空当前 OpenGL 错误队列（调试/自动化门禁用）。
std::vector<int> pollGlErrors();

// Dear ImGui OpenGL3 后端封装（GL/ImGui 后端细节留在 render/gl 内部）。
bool debugUiBackendInit(GLFWwindow* window);
void debugUiBackendShutdown();
void debugUiBackendNewFrame();
void debugUiBackendRender(int fbWidth, int fbHeight);

} // namespace render::gl
