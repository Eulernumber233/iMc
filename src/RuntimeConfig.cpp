#include "RuntimeConfig.h"
#include "debug/HotReload.h"
#include <json/json.h>
#include <fstream>
#include <sstream>
#include <iostream>

// 去掉 JSON 中的 C/C++ 风格注释（// 和 /* */），注意不触碰字符串内部
static std::string stripJsonComments(const std::string& src) {
    std::string out;
    out.reserve(src.size());
    bool inString = false;
    bool inLineComment = false;
    bool inBlockComment = false;

    for (size_t i = 0; i < src.size(); ++i) {
        char c = src[i];
        char nc = (i + 1 < src.size()) ? src[i + 1] : '\0';

        if (inLineComment) {
            if (c == '\n') { inLineComment = false; out.push_back(c); }
            continue;
        }
        if (inBlockComment) {
            if (c == '*' && nc == '/') { inBlockComment = false; ++i; }
            continue;
        }
        if (inString) {
            out.push_back(c);
            if (c == '\\') { out.push_back(nc); ++i; } // 跳过转义字符
            else if (c == '"') { inString = false; }
            continue;
        }

        // 非字符串、非注释内
        if (c == '/' && nc == '/') { inLineComment = true; ++i; continue; }
        if (c == '/' && nc == '*') { inBlockComment = true; ++i; continue; }
        if (c == '"') { inString = true; }
        out.push_back(c);
    }
    return out;
}

RuntimeConfig& RuntimeConfig::mutableInstance() {
    static RuntimeConfig cfg;
    return cfg;
}

RuntimeConfig& RuntimeConfig::getMutable() {
    // 确保默认值已从 JSON 加载（get() 内部完成首次加载 + 热重载注册）
    get();
    return mutableInstance();
}

const RuntimeConfig& RuntimeConfig::get() {
    static bool loaded = false;
    if (!loaded) {
        loaded = true;   // 先置位，避免热重载回调里再进 get() 时重复注册
        const char* path = "assets/runtime_config.json";
        mutableInstance().loadFrom(path);
        // 注册热重载：保存 runtime_config.json 后自动重读。注意——只有「每帧读取」
        // 的字段（view_bob / 光照 / 阴影 / AO / 时间比例 等）会即时生效；render_radius /
        // worker_threads / csm_shadow_size 这类只在启动/初始化时消费一次的字段，
        // 热重载会更新内存值但要等下次进世界才生效。
        HotReload::instance().watch(path, [path] {
            mutableInstance().loadFrom(path);
        });
    }
    return mutableInstance();
}

void RuntimeConfig::loadFrom(const std::string& path) {
    std::ifstream ifs(path);
    if (!ifs.good()) {
        std::cout << "[RuntimeConfig] " << path << " not found, using defaults\n";
        return;
    }

    // jsoncpp 0.5.0 的老 API：Reader::parse(string, Value)
    std::stringstream ss;
    ss << ifs.rdbuf();
    std::string content = ss.str();

    // 去掉可能存在的 UTF-8 BOM（某些编辑器保存会带上；jsoncpp 0.5.0 会报
    // Line 1 Column 1 解析失败并静默回退默认值 —— render_radius 默认 8，看起来像
    // “渲染距离被偷偷调小”）。
    if (content.size() >= 3 &&
        static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB &&
        static_cast<unsigned char>(content[2]) == 0xBF) {
        content.erase(0, 3);
    }

    Json::Value root;
    Json::Reader reader;
    std::string clean = stripJsonComments(content);
    if (!reader.parse(clean, root)) {
        std::cerr << "[RuntimeConfig] parse error: "
                  << reader.getFormatedErrorMessages() << " (using defaults)\n";
        return;
    }

    if (root.isMember("use_system_resolution")) useSystemResolution = root["use_system_resolution"].asBool();
    if (root.isMember("window_width")) windowWidth = root["window_width"].asInt();
    if (root.isMember("window_height")) windowHeight = root["window_height"].asInt();
    if (root.isMember("vulkan_validation")) vulkanValidation = root["vulkan_validation"].asBool();
    if (root.isMember("vulkan_vsync")) vulkanVsync = root["vulkan_vsync"].asBool();
    if (root.isMember("render_radius")) renderRadius = root["render_radius"].asInt();
    if (root.isMember("max_inflight_requests")) maxInflightRequests = root["max_inflight_requests"].asInt();
    if (root.isMember("max_uploads_per_frame")) maxUploadsPerFrame = root["max_uploads_per_frame"].asInt();
    if (root.isMember("worker_threads")) workerThreads = root["worker_threads"].asInt();
    if (root.isMember("vertical_cull_ratio")) verticalCullRatio = (float)root["vertical_cull_ratio"].asDouble();
    if (root.isMember("print_profile_every_second")) printProfileEverySecond = root["print_profile_every_second"].asBool();
    if (root.isMember("profile_detailed")) profileDetailed = root["profile_detailed"].asBool();
    if (root.isMember("verbose_texture_loading")) verboseTextureLoading = root["verbose_texture_loading"].asBool();
    if (root.isMember("verbose_shader_loading")) verboseShaderLoading = root["verbose_shader_loading"].asBool();
    if (root.isMember("force_recompile_shaders")) forceRecompileShaders = root["force_recompile_shaders"].asBool();
    if (root.isMember("disable_temporal_effects")) disableTemporalEffects = root["disable_temporal_effects"].asBool();
    if (root.isMember("debug_mode")) debugMode = root["debug_mode"].asBool();
    if (root.isMember("auto_save_interval_sec")) autoSaveIntervalSec = root["auto_save_interval_sec"].asInt();
    if (root.isMember("retain_margin_chunks")) retainMarginChunks = root["retain_margin_chunks"].asInt();
    if (root.isMember("anisotropy")) anisotropy = (float)root["anisotropy"].asDouble();
    if (root.isMember("shadow_blocker_samples")) shadowBlockerSamples = root["shadow_blocker_samples"].asInt();
    if (root.isMember("shadow_filter_samples")) shadowFilterSamples = root["shadow_filter_samples"].asInt();
    if (root.isMember("shadow_light_size")) shadowLightSize = (float)root["shadow_light_size"].asDouble();
    if (root.isMember("csm_cascade_count")) csmCascadeCount = root["csm_cascade_count"].asInt();
    if (root.isMember("csm_split_lambda")) csmSplitLambda = (float)root["csm_split_lambda"].asDouble();
    if (root.isMember("csm_shadow_size")) csmShadowSize = root["csm_shadow_size"].asInt();
    if (root.isMember("shadow_max_distance")) shadowMaxDistance = (float)root["shadow_max_distance"].asDouble();
    if (root.isMember("ao_directions")) aoDirections = root["ao_directions"].asInt();
    if (root.isMember("ao_steps")) aoSteps = root["ao_steps"].asInt();
    if (root.isMember("ao_radius")) aoRadius = (float)root["ao_radius"].asDouble();
    if (root.isMember("ao_intensity")) aoIntensity = (float)root["ao_intensity"].asDouble();
    if (root.isMember("ao_bias")) aoBias = (float)root["ao_bias"].asDouble();
    if (root.isMember("ao_night_strength")) aoNightStrength = (float)root["ao_night_strength"].asDouble();
    if (root.isMember("light_budget")) lightBudget = (float)root["light_budget"].asDouble();
    if (root.isMember("ambient_day")) ambientDay = (float)root["ambient_day"].asDouble();
    if (root.isMember("ambient_night")) ambientNight = (float)root["ambient_night"].asDouble();
    if (root.isMember("sun_strength")) sunStrength = (float)root["sun_strength"].asDouble();
    if (root.isMember("time_scale")) timeScale = (float)root["time_scale"].asDouble();
    if (root.isMember("start_time_hours")) startTimeHours = (float)root["start_time_hours"].asDouble();
    if (root.isMember("view_bob_enabled")) viewBobEnabled = root["view_bob_enabled"].asBool();
    if (root.isMember("view_bob_scale")) viewBobScale = (float)root["view_bob_scale"].asDouble();
    if (root.isMember("view_bob_run_scale")) viewBobRunScale = (float)root["view_bob_run_scale"].asDouble();
    if (root.isMember("disable_ime")) disableIme = root["disable_ime"].asBool();
    if (root.isMember("net_send_rate")) netSendRate = (float)root["net_send_rate"].asDouble();
    if (root.isMember("net_interp_delay")) netInterpDelay = (float)root["net_interp_delay"].asDouble();

#if IMC_SHADOW_VSM
    // VSM（M0：只需读入；页尺寸/池容量在 M1 起触发纹理重建）
    if (root.isMember("shadow_mode")) shadowMode = root["shadow_mode"].asInt();
    if (root.isMember("vsm_page_world")) vsmPageWorld = (float)root["vsm_page_world"].asDouble();
    if (root.isMember("vsm_page_texels")) vsmPageTexels = root["vsm_page_texels"].asInt();
    if (root.isMember("vsm_level_extent")) vsmLevelExtent = (float)root["vsm_level_extent"].asDouble();
    if (root.isMember("vsm_pool_pages")) vsmPoolPages = root["vsm_pool_pages"].asInt();
    if (root.isMember("vsm_depth_bias")) vsmDepthBias = (float)root["vsm_depth_bias"].asDouble();
    if (root.isMember("vsm_debug_view")) vsmDebugView = root["vsm_debug_view"].asInt();
    if (root.isMember("vsm_gpu_mark")) vsmGpuMark = root["vsm_gpu_mark"].asBool();
    if (root.isMember("vsm_page_cache")) vsmPageCache = root["vsm_page_cache"].asBool();
    if (root.isMember("vsm_page_retention_frames")) vsmPageRetentionFrames = root["vsm_page_retention_frames"].asInt();
    if (root.isMember("vsm_sun_angle_step")) vsmSunAngleStep = (float)root["vsm_sun_angle_step"].asDouble();
    if (root.isMember("vsm_page_dilation")) vsmPageDilation = root["vsm_page_dilation"].asInt();
    if (root.isMember("vsm_clipmap_levels")) vsmClipmapLevels = root["vsm_clipmap_levels"].asInt();
    if (root.isMember("vsm_light_size_world")) vsmLightSizeWorld = (float)root["vsm_light_size_world"].asDouble();
    if (root.isMember("vsm_visibility_half_res")) vsmVisibilityHalfRes = root["vsm_visibility_half_res"].asBool();
#endif

    std::cout << "[RuntimeConfig] loaded from " << path
              << " | render_radius=" << renderRadius
              << " worker_threads=" << workerThreads
              << " profile=" << (printProfileEverySecond ? "on" : "off") << std::endl;
}
