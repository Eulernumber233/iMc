#include "DebugUI.h"

#if IMC_TEST_HARNESS

#include <GL/glew.h>
#include <GLFW/glfw3.h>

#include "imgui/imgui.h"
#include "imgui/imgui_impl_glfw.h"
#include "imgui/imgui_impl_opengl3.h"

#include "../item/HeldDisplayRegistry.h"
#include "../item/ItemDefinition.h"
#include "../RuntimeConfig.h"

#if IMC_SHADOW_VSM
#include "TestLights.h"
#endif

#include <sstream>
#include <iostream>
#include <cstdio>

DebugUI::~DebugUI() {
    shutdown();
}

void DebugUI::init(GLFWwindow* window) {
    if (m_inited) return;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;             // 不生成 imgui.ini（不持久化窗口布局）
    ImGui::StyleColorsDark();
    // install_callbacks = true：ImGui 安装自己的 GLFW 回调，并链式转发给
    // World 之前注册的回调（故游戏输入回调仍会触发；由 World 按 isVisible 决定是否处理）
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 460");
    m_inited = true;
}

void DebugUI::shutdown() {
    if (!m_inited) return;
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    m_inited  = false;
    m_visible = false;
}

void DebugUI::toggle(GLFWwindow* window, bool cursorLockedWhenHidden) {
    m_visible = !m_visible;
    if (m_visible) {
        glfwSetInputMode(window, GLFW_CURSOR, GLFW_CURSOR_NORMAL);   // 释放光标去点面板
    } else {
        glfwSetInputMode(window, GLFW_CURSOR,
                         cursorLockedWhenHidden ? GLFW_CURSOR_DISABLED : GLFW_CURSOR_NORMAL);
    }
}

void DebugUI::draw(const ItemDefinition* heldDef, int fbWidth, int fbHeight) {
    if (!m_inited || !m_visible) return;

    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGui::NewFrame();

    buildPanels(heldDef);
    if (m_showDemo) ImGui::ShowDemoWindow(&m_showDemo);

    ImGui::Render();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, fbWidth, fbHeight);
    // OpenGL3 后端会自行备份/恢复 GL 状态，不会把 blend/depth 等泄漏给下一帧
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
}

void DebugUI::buildPanels(const ItemDefinition* heldDef) {
    HeldDisplayRegistry& reg = HeldDisplayRegistry::instance();

    ImGui::Begin("Debug Panel (F1)");
    ImGui::TextUnformatted("held_display live tuning: drag values, applies instantly");
    ImGui::Separator();

    if (ImGui::CollapsingHeader("Temporal effects (test determinism)", ImGuiTreeNodeFlags_DefaultOpen)) {
        RuntimeConfig& rc = RuntimeConfig::getMutable();
        ImGui::Checkbox("Disable TAA + AO accumulation + shadow accumulation",
                        &rc.disableTemporalEffects);
        ImGui::TextDisabled("On: single-frame AO/shadow/TAA (no history).");
        ImGui::TextDisabled("Screenshots become deterministic across runs.");
    }
    ImGui::Separator();

    if (ImGui::CollapsingHeader("First-person arm", ImGuiTreeNodeFlags_DefaultOpen)) {
        FirstPersonHandConfig& a = reg.armMutable();
        ImGui::DragFloat3("offset", &a.offset.x, 0.005f);
        ImGui::DragFloat("pitch", &a.pitch, 0.5f);
        ImGui::DragFloat("yaw",   &a.yaw,   0.5f);
        ImGui::DragFloat("roll",  &a.roll,  0.5f);
        ImGui::DragFloat("scale", &a.scale, 0.005f, 0.01f, 5.0f);
        ImGui::SeparatorText("Swing");
        ImGui::DragFloat("swing_duration",  &a.swingDuration, 0.005f, 0.01f, 2.0f);
        ImGui::DragFloat("swing_pitch_amp", &a.swingPitchAmp, 0.5f);
        ImGui::DragFloat("swing_roll_amp",  &a.swingRollAmp,  0.5f);
        ImGui::DragFloat("swing_lift",      &a.swingLift,     0.005f);
    }

    if (ImGui::CollapsingHeader("Held item TRS", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (heldDef) {
            ImGui::Text("item id: %s", heldDef->id.c_str());
            HeldItemDisplay* d = reg.resolveMutable(*heldDef);

            // 第一人称（屏幕上手里那份）。"##fp" 后缀让 ImGui 的控件 ID 唯一（显示不出）。
            ImGui::SeparatorText("First person (in hand, on screen)");
            HeldTransform& fp = d->firstPerson;
            ImGui::DragFloat3("t (translate)##fp",  &fp.translation.x, 0.005f);
            ImGui::DragFloat3("r (rotate deg)##fp", &fp.rotationDeg.x, 0.5f);
            ImGui::DragFloat("s (scale)##fp",       &fp.scale, 0.005f, 0.01f, 5.0f);

            // 第三人称（挂右手骨骼，按 F3 切到第三人称才看得到效果）。
            ImGui::SeparatorText("Third person (attached to right hand)");
            HeldTransform& tp = d->thirdPerson;
            ImGui::DragFloat3("t (translate)##tp",  &tp.translation.x, 0.005f);
            ImGui::DragFloat3("r (rotate deg)##tp", &tp.rotationDeg.x, 0.5f);
            ImGui::DragFloat("s (scale)##tp",       &tp.scale, 0.005f, 0.01f, 5.0f);

            ImGui::TextDisabled("Tip: press F3 to toggle first/third person while tuning");
            ImGui::TextDisabled("Note: edits the PROFILE this item uses; items sharing it change too");
        } else {
            ImGui::TextDisabled("(Empty hand: select an item slot to tune placement)");
        }
    }

#if IMC_SHADOW_VSM
    // 「Shadow / VSM」面板：模式、参数、统计、测试实体（M0）
    buildShadowPanel();
#endif

    ImGui::Separator();
    if (ImGui::Button("Print values to console (JSON)")) {
        printValuesToConsole(heldDef);
    }
    ImGui::SameLine();
    ImGui::Checkbox("ImGui Demo (learn)", &m_showDemo);
    ImGui::TextDisabled("After tuning: paste console output back into assert/held_display.json");

    ImGui::End();
}

#if IMC_SHADOW_VSM
// ── 「Shadow / VSM」面板（M0）────────────────────────────────
// M0 只提供开关、参数与测试实体；VSM 本身（页表/页渲染）在 M1 才实现，
// 因此这里选 VSM 只是记录配置 + 打日志，渲染仍走 CSM。
void DebugUI::buildShadowPanel() {
    // 默认展开：M0 阶段这是唯一的 VSM 调试入口，省去每次手点展开
    if (!ImGui::CollapsingHeader("Shadow / VSM", ImGuiTreeNodeFlags_DefaultOpen)) return;

    if (!m_shadowCtx || !m_shadowCtx->runtime) {
        ImGui::TextDisabled("(shadow context not bound)");
        return;
    }
    RuntimeConfig& rc = *m_shadowCtx->runtime;

    // ── 统计（放在最上面，避免面板过长时被挤到可视区外）──
    ImGui::Text("pages frustum %u | marked %u | reused %u | rendered %u | hit %.0f%%",
                m_shadowCtx->pagesFrustum, m_shadowCtx->pagesRequested,
                m_shadowCtx->pagesReused, m_shadowCtx->pagesRendered,
                m_shadowCtx->cacheHitRate);
    ImGui::Text("alloc %u | evict %u | pool %u | overflow %u | draws %u",
                m_shadowCtx->pagesAllocated, m_shadowCtx->pagesEvicted,
                m_shadowCtx->poolUsed, m_shadowCtx->overflowPages,
                m_shadowCtx->drawCalls);
    if (m_shadowCtx->overflowPages > 0) {
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.15f, 1.0f),
            "overflow: increase vsm_pool_pages / vsm_level_extent, or reduce page size");
    }
    if (m_shadowCtx->vsmLevelCount > 0) {
        ImGui::TextDisabled("clipmap: %d levels, %d pages/axis",
                            m_shadowCtx->vsmLevelCount, m_shadowCtx->vsmPagesPerAxis);
        for (int i = 0; i < m_shadowCtx->vsmLevelCount; ++i) {
            ImGui::Text("L%d req %u | reuse %u | render %u",
                        i, m_shadowCtx->levelRequested[i],
                        m_shadowCtx->levelReused[i], m_shadowCtx->levelRendered[i]);
        }
    }

    // ── 模式切换 ──
    ImGui::SeparatorText("Mode");
    if (ImGui::RadioButton("CSM", rc.shadowMode == 0)) {
        if (rc.shadowMode != 0) {
            rc.shadowMode = 0;
            std::cout << "[Shadow] mode = CSM" << std::endl;
        }
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("VSM (M1)", rc.shadowMode == 1)) {
        if (rc.shadowMode != 1) {
            rc.shadowMode = 1;
            std::cout << "[Shadow] mode = VSM（M1：单层方向光，CPU 选页 + 页表 + 4-tap PCF）"
                      << std::endl;
        }
    }

    // ── VSM 参数（M1 起消费；页尺寸/池容量改动需 Rebuild）──
    ImGui::SeparatorText("VSM parameters");
    ImGui::DragFloat("inner page world (m)", &rc.vsmPageWorld, 0.5f, 1.0f, 64.0f, "%.2f");
    ImGui::DragInt("page texels",       &rc.vsmPageTexels, 8,     16,    1024);
    ImGui::DragFloat("outer extent (m)",&rc.vsmLevelExtent, 8.0f, 128.0f, 8192.0f, "%.0f");
    ImGui::DragInt("clipmap levels",    &rc.vsmClipmapLevels, 1,   1,      IMC_VSM_MAX_LEVELS);
    ImGui::DragInt("pool pages",        &rc.vsmPoolPages,  16,    16,    4096);
    ImGui::DragFloat("depth bias",      &rc.vsmDepthBias,  0.001f,0.0f,  0.2f, "%.4f");
    ImGui::DragFloat("sun angle step (deg)", &rc.vsmSunAngleStep, 0.01f, 0.05f, 10.0f, "%.2f");
    ImGui::DragInt("page dilation", &rc.vsmPageDilation, 1, 0, 8);
    if (ImGui::Button("Rebuild VSM")) {
        m_shadowCtx->vsmRebuildRequested = true;
        std::cout << "[VSM] Rebuild requested（M0：仅置脏标记，M1 起重建页池纹理）"
                  << std::endl;
    }

    // ── 调试视图 ──
    ImGui::SeparatorText("Debug");
    ImGui::Checkbox("GPU page mark (M2)", &rc.vsmGpuMark);
    ImGui::SameLine();
    ImGui::Checkbox("Page cache (M3)", &rc.vsmPageCache);
    ImGui::DragInt("retention frames", &rc.vsmPageRetentionFrames, 1, 1, 600);
    const char* debugViews[] = { "Off", "Page ID", "Requested / not allocated" };
    ImGui::Combo("debug view", &rc.vsmDebugView, debugViews, 3);

    // ── 测试实体 ──
    ImGui::SeparatorText("Test lights");
    TestLightScene* scene = m_shadowCtx->testLights;
    if (!scene) {
        ImGui::TextDisabled("(test light scene not available)");
        return;
    }

    if (ImGui::Button("Add Point Light")) {
        scene->addLight(TestLightKind::PointLight, m_shadowCtx->spawnPos);
    }
    ImGui::SameLine();
    if (ImGui::Button("Add Glowing Object")) {
        scene->addLight(TestLightKind::EmissiveObject, m_shadowCtx->spawnPos);
    }

    std::vector<TestLight>& lights = scene->lights();
    int removeIndex = -1;
    for (int i = 0; i < (int)lights.size(); ++i) {
        TestLight& l = lights[i];
        ImGui::PushID(i);
        char label[64];
        std::snprintf(label, sizeof(label), "%s #%d",
                      l.kind == TestLightKind::PointLight ? "Point Light" : "Glowing Object",
                      i);
        if (ImGui::TreeNode(label)) {
            ImGui::Checkbox("enabled", &l.enabled);
            ImGui::DragFloat3("position", &l.position.x, 0.1f);
            ImGui::ColorEdit3("color", &l.color.x);
            ImGui::SliderFloat("radius", &l.radius, 0.5f, 32.0f);
            ImGui::SliderFloat("intensity", &l.intensity, 0.0f, 4.0f);
            ImGui::DragFloat("sphere radius", &l.sphereRadius, 0.01f, 0.05f, 3.0f);
            if (ImGui::Button("Remove")) removeIndex = i;
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    // 删除延后到循环外，避免遍历时改变容器大小
    if (removeIndex >= 0) lights.erase(lights.begin() + removeIndex);
}
#endif // IMC_SHADOW_VSM

void DebugUI::printValuesToConsole(const ItemDefinition* heldDef) {
    HeldDisplayRegistry& reg = HeldDisplayRegistry::instance();
    const FirstPersonHandConfig& a = reg.armMutable();

    std::ostringstream os;
    os << "\n===== held_display current values (paste into assert/held_display.json) =====\n";
    os << "\"arm\": {\n";
    os << "  \"offset\": [" << a.offset.x << ", " << a.offset.y << ", " << a.offset.z << "],\n";
    os << "  \"pitch\": " << a.pitch << ", \"yaw\": " << a.yaw
       << ", \"roll\": " << a.roll << ", \"scale\": " << a.scale << ",\n";
    os << "  \"swing_duration\": " << a.swingDuration
       << ", \"swing_pitch_amp\": " << a.swingPitchAmp
       << ", \"swing_roll_amp\": "  << a.swingRollAmp
       << ", \"swing_lift\": "      << a.swingLift << "\n";
    os << "}\n";

    if (heldDef) {
        HeldItemDisplay* d = reg.resolveMutable(*heldDef);
        const HeldTransform& fp = d->firstPerson;
        const HeldTransform& tp = d->thirdPerson;
        os << "// item \"" << heldDef->id << "\" profile (first + third):\n";
        os << "\"first\": {\n";
        os << "  \"t\": [" << fp.translation.x << ", " << fp.translation.y << ", " << fp.translation.z << "],\n";
        os << "  \"r\": [" << fp.rotationDeg.x << ", " << fp.rotationDeg.y << ", " << fp.rotationDeg.z << "],\n";
        os << "  \"s\": " << fp.scale << "\n";
        os << "},\n";
        os << "\"third\": {\n";
        os << "  \"t\": [" << tp.translation.x << ", " << tp.translation.y << ", " << tp.translation.z << "],\n";
        os << "  \"r\": [" << tp.rotationDeg.x << ", " << tp.rotationDeg.y << ", " << tp.rotationDeg.z << "],\n";
        os << "  \"s\": " << tp.scale << "\n";
        os << "}\n";
    }
    std::cout << os.str() << std::endl;
}
#endif // IMC_TEST_HARNESS
