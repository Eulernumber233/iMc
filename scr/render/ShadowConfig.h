#pragma once
// ─────────────────────────────────────────────────────────────
// VSM 移植 · M0 开关（见 G:/Data/DocsInternship/VSM/VSM-iMc-Port-Design.md §3.1）
// 用途：编译期选择是否编入 VSM 相关代码（测试实体、ImGui 面板、点光项）。
// 约定：现有文件里所有 VSM 新增代码都用 #if IMC_SHADOW_VSM … #endif 包裹；
//       宏关闭时必须能编译，且行为与旧版 CSM 完全一致。
// 注意：必须放在任何 #if 之前被包含（RenderSystem.h / RuntimeConfig.h 文件头）。
// ─────────────────────────────────────────────────────────────

// 1 = 编译 VSM 路径（CSM 仍保留，可运行时切换）；0 = 全部编掉，只剩 CSM
#ifndef IMC_SHADOW_VSM
#define IMC_SHADOW_VSM 1
#endif

// 0 = 正常阴影；1 = 页可视化（页 id 伪彩）；2 = 请求未分配高亮（M1 起使用）
#ifndef IMC_VSM_DEBUG_VIEW
#define IMC_VSM_DEBUG_VIEW 0
#endif

// 点光数量上限：C++ 循环数组与 deferred_lighting.frag 的 uniform 数组共用同一份数据。
// 通过 Shader 的「预定义宏注入」把 MAX_POINT_LIGHTS 传给 GLSL（见 Shader.h）。
#define IMC_MAX_POINT_LIGHTS 4

// VSM clipmap 最大层数：C++ 数组与 vsm_mark/vsm_visibility 的 uniform 数组共用。
// 通过 Shader 预定义宏注入 MAX_VSM_LEVELS。
#define IMC_VSM_MAX_LEVELS 4

// 两级 stringize：先把宏展开成数字，再转成字符串
#define IMC_SHADOW_STRINGIFY_INNER_(x) #x
#define IMC_SHADOW_STRINGIFY(x) IMC_SHADOW_STRINGIFY_INNER_(x)
