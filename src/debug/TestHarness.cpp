#include "TestHarness.h"
#if IMC_TEST_HARNESS

// ─────────────────────────────────────────────────────────────
// 运行时测试台实现（P0/P1）：命令解析、跨帧等待/动画、截图、统计、
// VSM 状态导出。所有 GL 操作都在主线程、renderSystem.render 之后。
// 接口/调用方见 TestHarness.h。
// ─────────────────────────────────────────────────────────────

#include "AutomationServer.h"
#include "RenderDocCapture.h"
#include "../World.h"
#include "../Player.h"
#include "../Camera.h"
#include "../render/RenderSystem.h"
#include "../render/debug/TestLights.h"
#include "../chunk/ChunkManager.h"
#include "../chunk/ChunkWorkerPool.h"
#include "../chunk/BlockType.h"
#include "../RuntimeConfig.h"
#include "../item/ItemRegistry.h"
#include "../item/DroppedItem.h"
#include "Profiler.h"

#include <json/json.h>
#include <GLFW/glfw3.h>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <sstream>

namespace {

glm::vec3 jsonVec3(const Json::Value& v, const glm::vec3& def = glm::vec3(0.0f)) {
    if (!v.isArray() || v.size() < 3) return def;
    // jsoncpp 0.5.0 的 operator[] 对 int 字面量重载不明确，显式用 UInt 下标。
    const Json::Value::UInt i0 = 0, i1 = 1, i2 = 2;
    return glm::vec3((float)v[i0].asDouble(), (float)v[i1].asDouble(), (float)v[i2].asDouble());
}

Json::Value vec3Json(const glm::vec3& v) {
    Json::Value a(Json::arrayValue);
    a.append(v.x); a.append(v.y); a.append(v.z);
    return a;
}

int jsonInt(const Json::Value& v, const char* key, int def) {
    return (v.isMember(key) && v[key].isInt()) ? v[key].asInt() : def;
}

float jsonFloat(const Json::Value& v, const char* key, float def) {
    return (v.isMember(key) && (v[key].isDouble() || v[key].isInt()))
        ? (float)v[key].asDouble() : def;
}

bool jsonBool(const Json::Value& v, const char* key, bool def) {
    return (v.isMember(key) && v[key].isBool()) ? v[key].asBool() : def;
}

std::string jsonString(const Json::Value& v, const char* key, const std::string& def) {
    return (v.isMember(key) && v[key].isString()) ? v[key].asString() : def;
}

BlockType parseBlockType(const Json::Value& v, bool& ok) {
    ok = true;
    if (v.isInt()) {
        int t = v.asInt();
        if (t >= 0 && t < (int)BLOCK_COUNT) return (BlockType)t;
        ok = false;
        return BLOCK_AIR;
    }
    std::string s = v.isString() ? v.asString() : "air";
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    if (s == "air") return BLOCK_AIR;
    if (s == "stone") return BLOCK_STONE;
    if (s == "dirt") return BLOCK_DIRT;
    if (s == "grass") return BLOCK_GRASS;
    if (s == "water") return BLOCK_WATER;
    if (s == "sand") return BLOCK_SAND;
    if (s == "wood") return BLOCK_WOOD;
    if (s == "leaves") return BLOCK_LEAVES;
    if (s == "glowstone") return BLOCK_GLOWSTONE;
    if (s == "torch") return BLOCK_TORCH;
    ok = false;
    return BLOCK_AIR;
}

std::string makeResponse(int id, const Json::Value& result) {
    Json::Value resp;
    resp["id"] = id;
    resp["ok"] = true;
    resp["result"] = result;
    Json::FastWriter w;
    return w.write(resp);
}

std::string makeError(int id, const std::string& msg) {
    Json::Value resp;
    resp["id"] = id;
    resp["ok"] = false;
    resp["error"] = msg;
    Json::FastWriter w;
    return w.write(resp);
}

} // namespace

TestHarness::TestHarness(World* world, GLFWwindow* window)
    : m_world(world), m_window(window) {}

TestHarness::~TestHarness() {
    shutdown();
}

bool TestHarness::initialize(uint16_t port, std::string* err) {
    m_server = std::make_unique<AutomationServer>();
    if (!m_server->start(port, err)) {
        m_server.reset();
        return false;
    }
    m_port = port;
    m_startTime = glfwGetTime();
    m_lastTime = m_startTime;

    // RenderDoc 是可选能力：只有进程被 renderdoccmd 注入时 API 才可用。
    {
        std::string rdErr;
        if (m_renderdoc.initialize(&rdErr)) {
            std::cout << "[Harness] RenderDoc capture API ready: "
                      << m_renderdoc.statusJson() << std::endl;
        } else {
            std::cout << "[Harness] RenderDoc unavailable (" << rdErr
                      << "); use --renderdoc to launch via renderdoccmd" << std::endl;
        }
    }

    std::cout << "[Harness] automation listening on 127.0.0.1:" << port << std::endl;
    return true;
}

void TestHarness::shutdown() {
    m_renderdoc.shutdown();
    if (m_server) {
        m_server->stop();
        m_server.reset();
    }
}

void TestHarness::beginFrame(float /*deltaTime*/) {
    double now = glfwGetTime();
    double dt = now - m_lastTime;
    if (dt < 0.0) dt = 0.0;
    m_lastTime = now;
    m_realDelta = (float)dt;

    // 瞬时 FPS 的 EMA：保证启动不足 0.5s 时 stats 也有值（窗口平均随后接管）。
    if (m_realDelta > 1e-6f) {
        float inst = 1.0f / m_realDelta;
        if (m_fps <= 0.0f) m_fps = inst;
        else m_fps = m_fps * 0.95f + inst * 0.05f;
    }

    if (m_traceActive && m_realDelta > 0.0f) {
        m_traceMs.push_back(m_realDelta * 1000.0f);
    }

    m_fpsAccum += dt;
    ++m_fpsFrames;
    if (m_fpsAccum >= 0.5) {
        m_fps = (float)((double)m_fpsFrames / m_fpsAccum);
        m_fpsAccum = 0.0;
        m_fpsFrames = 0;
    }
    ++m_frameCount;

    // 动画必须在 player->update 之前写入位姿，否则会被物理/相机更新覆盖。
    updateAnimation();
    updateWaits();

    const TestHarnessOptions& opt = testHarnessOptions();
    if (opt.exitAfterSeconds > 0.0f &&
        now - m_startTime >= (double)opt.exitAfterSeconds) {
        glfwSetWindowShouldClose(m_window, GLFW_TRUE);
    }
}

void TestHarness::endFrame() {
    if (!m_server) return;
    // 连续帧截图进行中：每帧渲染完成后读回本帧画面（不再处理其它命令，避免干扰）
    if (m_burst.active) {
        auto rs = m_world->getRenderSystem();
        if (!rs) {
            m_burst.error = "render system unavailable";
            m_burst.remaining = 0;
        } else {
            if (m_burst.counter % m_burst.every == 0) {
                char name[64];
                std::snprintf(name, sizeof(name), "_%04d.ppm", m_burst.captured);
                const std::string path = m_burst.prefix + name;
                std::string err;
                if (rs->capturePassToPPM(m_burst.pass, path, &err)) {
                    m_burst.files.push_back(path);
                } else {
                    m_burst.error = err;
                }
                ++m_burst.captured;
            }
            ++m_burst.counter;
            --m_burst.remaining;
        }
        if (m_burst.remaining <= 0) {
            m_burst.active = false;
            Json::Value r;
            r["count"] = m_burst.captured;
            Json::Value files(Json::arrayValue);
            for (const auto& f : m_burst.files) files.append(f);
            r["files"] = files;
            r["ok"] = m_burst.error.empty();
            if (!m_burst.error.empty()) r["error"] = m_burst.error;
            if (m_pendingKind == "burst") {
                m_pendingResponse = makeResponse(m_pendingId, r);
                m_hasPendingResponse = true;
                sendPendingResponse();
            }
            return;
        }
        return;
    }
    // 一帧只处理一条命令：命令生效点固定在「本帧渲染完成之后」，
    // 因此 screenshot 读到的就是当前帧的 FBO 内容。
    m_server->poll([this](const std::string& line) { return handleCommand(line); });
}

void TestHarness::sendPendingResponse() {
    if (!m_hasPendingResponse) return;
    if (m_server) m_server->sendRaw(m_pendingResponse);
    m_hasPendingResponse = false;
    m_pendingResponse.clear();
    m_pendingKind.clear();
}

void TestHarness::updateWaits() {
    if (m_waitRemaining > 0) {
        --m_waitRemaining;
        if (m_waitRemaining == 0) sendPendingResponse();
    }

    if (!m_waitUntil.active) return;

    int loaded = 0, active = 0, blockReady = 0, mesh = 0, light = 0, pending = 0;
    bool ok = waitUntilSatisfied(loaded, active, blockReady, mesh, light, pending);
    auto now = std::chrono::steady_clock::now();
    double elapsedMs = std::chrono::duration<double, std::milli>(now - m_waitUntil.start).count();

    if (ok || elapsedMs >= m_waitUntil.timeoutMs) {
        Json::Value r;
        r["satisfied"] = ok;
        r["elapsed_ms"] = elapsedMs;
        r["loaded_chunks"] = loaded;
        r["active_chunks"] = active;
        r["block_ready"] = blockReady;
        r["mesh_in_flight"] = mesh;
        r["light_in_flight"] = light;
        r["pending_light_changes"] = pending;
        m_pendingResponse = makeResponse(m_pendingId, r);
        m_hasPendingResponse = true;
        m_waitUntil.active = false;
        sendPendingResponse();
    }
}

bool TestHarness::waitUntilSatisfied(int& loaded, int& active, int& blockReady,
                                     int& meshInFlight, int& lightInFlight,
                                     int& pendingLightChanges) {
    auto cm = m_world->getChunkManager();
    if (!cm) return false;
    loaded = cm->getLoadedChunkCount();
    active = cm->getActiveChunkCount();
    blockReady = cm->getBlockReadyCount();
    meshInFlight = cm->getMeshInFlightCount();
    lightInFlight = cm->getLightInFlightCount();
    pendingLightChanges = cm->getPendingLightChangeCount();

    if (m_waitUntil.loadedChunks >= 0 && loaded < m_waitUntil.loadedChunks) return false;
    if (m_waitUntil.activeChunks >= 0 && active < m_waitUntil.activeChunks) return false;
    if (m_waitUntil.blockReady >= 0 && blockReady != m_waitUntil.blockReady) return false;
    if (m_waitUntil.meshInFlight >= 0 && meshInFlight > m_waitUntil.meshInFlight) return false;
    if (m_waitUntil.lightInFlight >= 0 && lightInFlight > m_waitUntil.lightInFlight) return false;
    if (m_waitUntil.pendingLightChanges >= 0 && pendingLightChanges > m_waitUntil.pendingLightChanges) return false;
    if (m_waitUntil.minFrame >= 0 && m_frameCount < m_waitUntil.minFrame) return false;
    return true;
}

void TestHarness::applyEyeAndLook(const glm::vec3& eye, const glm::vec3& target,
                                  bool hasYaw, float yaw, bool hasPitch, float pitch) {
    auto p = m_world->getPlayer();
    auto cam = m_world->getCamera();
    if (!p || !cam) return;

    p->setEyePosition(eye);

    if (hasYaw || hasPitch) {
        if (!hasYaw) yaw = cam->Yaw;
        if (!hasPitch) pitch = cam->Pitch;
    } else {
        // 由目标点反推 yaw/pitch（Camera 前向公式：x=cosYaw*cosPitch, y=sinPitch, z=sinYaw*cosPitch）
        glm::vec3 dir = target - eye;
        if (glm::dot(dir, dir) < 1e-8f) dir = glm::vec3(0.0f, 0.0f, -1.0f);
        dir = glm::normalize(dir);
        yaw = glm::degrees(std::atan2(dir.z, dir.x));
        pitch = glm::degrees(std::asin(glm::clamp(dir.y, -1.0f, 1.0f)));
    }
    p->setLook(yaw, pitch);
}

void TestHarness::updateAnimation() {
    if (m_anim.mode == AnimMode::None) return;

    auto p = m_world->getPlayer();
    auto cam = m_world->getCamera();
    if (!p || !cam) { m_anim.mode = AnimMode::None; return; }

    float t;
    if (m_anim.timed && m_anim.durationSec > 0.0) {
        const double elapsed = glfwGetTime() - m_anim.startTime;
        t = static_cast<float>(elapsed / m_anim.durationSec);
    } else {
        t = (m_anim.total > 0) ? (float)(m_anim.frame + 1) / (float)m_anim.total : 1.0f;
    }
    t = glm::clamp(t, 0.0f, 1.0f);
    glm::vec3 eye = glm::mix(m_anim.startEye, m_anim.endEye, t);
    float yaw = glm::mix(m_anim.startYaw, m_anim.endYaw, t);
    float pitch = glm::mix(m_anim.startPitch, m_anim.endPitch, t);

    if (m_anim.hasLookTarget) {
        glm::vec3 dir = m_anim.lookTarget - eye;
        if (glm::dot(dir, dir) < 1e-8f) dir = glm::vec3(0.0f, 0.0f, -1.0f);
        dir = glm::normalize(dir);
        yaw = glm::degrees(std::atan2(dir.z, dir.x));
        pitch = glm::degrees(std::asin(glm::clamp(dir.y, -1.0f, 1.0f)));
    }
    applyEyeAndLook(eye, m_anim.lookTarget, true, yaw, true, pitch);

    ++m_anim.frame;
    const bool animDone = m_anim.timed && m_anim.durationSec > 0.0
        ? (t >= 1.0f)
        : (m_anim.frame >= m_anim.total);
    if (animDone) {
        m_anim.mode = AnimMode::None;
        if (m_pendingKind == "animate") {
            Json::Value r;
            r["frames"] = m_anim.total;
            r["eye"] = vec3Json(m_world->getPlayer()->getEyePosition());
            r["yaw"] = m_world->getCamera()->Yaw;
            r["pitch"] = m_world->getCamera()->Pitch;
            m_pendingResponse = makeResponse(m_pendingId, r);
            m_hasPendingResponse = true;
            sendPendingResponse();
        }
    }
}

std::string TestHarness::buildStatsJson() {
    Json::Value r;
    r["frame"] = (int)m_frameCount;
    r["fps"] = m_fps;
    r["real_delta_ms"] = m_realDelta * 1000.0f;
    r["anim_running"] = (m_anim.mode != AnimMode::None);
    r["anim_frame"] = m_anim.frame;
    r["anim_total"] = m_anim.total;

    auto p = m_world->getPlayer();
    auto cam = m_world->getCamera();
    auto rs = m_world->getRenderSystem();
    auto cm = m_world->getChunkManager();

    if (p && cam) {
        r["camera"]["eye"] = vec3Json(p->getEyePosition());
        r["camera"]["yaw"] = cam->Yaw;
        r["camera"]["pitch"] = cam->Pitch;
        r["player"]["position"] = vec3Json(p->getPosition());
        r["player"]["spectator"] = (p->getMoveMode() == Player::MoveMode::Spectator);
        r["player"]["on_ground"] = p->isOnGround();
    }
    if (rs) {
        r["time"]["hours"] = rs->getWorldTime();
        r["time"]["scale"] = rs->getTimeScale();
        r["time"]["sun_moving"] = rs->isSunMoving();
        r["time"]["sun_intensity"] = rs->getSunIntensity();
        r["render"]["frame_index"] = rs->getFrameIndex();
        r["render"]["width"] = rs->getScreenWidth();
        r["render"]["height"] = rs->getScreenHeight();
        r["render"]["draw_calls"] = rs->getDrawCalls();
        r["render"]["instances"] = rs->getTotalInstances();

#if IMC_SHADOW_VSM
        const ShadowDebugContext* ctx = rs->getShadowDebugContext();
        if (ctx) {
            Json::Value v;
            v["shadow_mode"] = (int)RuntimeConfig::get().shadowMode;
            v["pages_requested"] = (int)ctx->pagesRequested;
            v["pages_frustum"] = (int)ctx->pagesFrustum;
            v["pages_reused"] = (int)ctx->pagesReused;
            v["pages_allocated"] = (int)ctx->pagesAllocated;
            v["pages_evicted"] = (int)ctx->pagesEvicted;
            v["pages_rendered"] = (int)ctx->pagesRendered;
            v["pool_used"] = (int)ctx->poolUsed;
            v["overflow_pages"] = (int)ctx->overflowPages;
            v["draw_calls"] = (int)ctx->drawCalls;
            v["cache_hit_rate"] = ctx->cacheHitRate;
            v["level_count"] = ctx->vsmLevelCount;
            v["pages_per_axis"] = ctx->vsmPagesPerAxis;
            Json::Value levels(Json::arrayValue);
            for (int i = 0; i < IMC_VSM_MAX_LEVELS; ++i) {
                Json::Value lv;
                lv["requested"] = (int)ctx->levelRequested[i];
                lv["reused"] = (int)ctx->levelReused[i];
                lv["rendered"] = (int)ctx->levelRendered[i];
                levels.append(lv);
            }
            v["levels"] = levels;
            r["vsm"] = v;
        }
#endif
    }
    if (cm) {
        r["chunks"]["loaded"] = cm->getLoadedChunkCount();
        r["chunks"]["active"] = cm->getActiveChunkCount();
        r["chunks"]["block_ready"] = cm->getBlockReadyCount();
        r["chunks"]["mesh_in_flight"] = cm->getMeshInFlightCount();
        r["chunks"]["light_in_flight"] = cm->getLightInFlightCount();
        r["chunks"]["pending_light_changes"] = cm->getPendingLightChangeCount();
        r["chunks"]["pending_block_data"] = (int)cm->getPendingBlockDataCount();
        r["chunks"]["pending_mesh_results"] = (int)cm->getPendingMeshResultCount();
        r["chunks"]["pending_light_results"] = (int)cm->getPendingLightResultCount();
        r["chunks"]["missing_queue"] = (int)cm->getMissingQueueSize();
        r["chunks"]["missing_cursor"] = (int)cm->getMissingCursor();
        r["chunks"]["need_scan"] = cm->getNeedChunkScan();
        {
            const ChunkWorkerPool::Stats ws = cm->getWorkerPool().stats();
            Json::Value w;
            w["pending"] = (int)cm->getWorkerPool().pendingCount();
            w["build_queue"] = (int)ws.buildQueue;
            w["mesh_queue"] = (int)ws.meshQueue;
            w["light_queue"] = (int)ws.lightQueue;
            w["build_count"] = (double)ws.buildCount;
            w["mesh_count"] = (double)ws.meshCount;
            w["light_count"] = (double)ws.lightCount;
            w["build_avg_ms"] = ws.buildCount ? (double)ws.buildNs / 1e6 / (double)ws.buildCount : 0.0;
            w["mesh_avg_ms"] = ws.meshCount ? (double)ws.meshNs / 1e6 / (double)ws.meshCount : 0.0;
            w["light_avg_ms"] = ws.lightCount ? (double)ws.lightNs / 1e6 / (double)ws.lightCount : 0.0;
            r["workers"] = w;
        }
    }

    const TestHarnessOptions& opt = testHarnessOptions();
    r["harness"]["test_mode"] = opt.testMode;
    r["harness"]["no_temporal"] = opt.noTemporal;
    r["harness"]["disable_temporal_effects"] = RuntimeConfig::get().disableTemporalEffects;

    // 渲染错误（不吞掉，便于自动化门禁）：Vulkan Validation Error 收集到 validation_errors。
    // gl_errors 保留字段（恒为空数组）以兼容旧报告/脚本。
    Json::Value glErrors(Json::arrayValue);
    Json::Value validationErrors(Json::arrayValue);
    if (rs) {
        for (const std::string& e : rs->drainRenderValidationErrors()) {
            validationErrors.append(e);
        }
    }
    r["gl_errors"] = glErrors;
    r["validation_errors"] = validationErrors;

    // Profiler 快照（JSON 字符串，解析失败则原样返回）
    std::string prof = Profiler::snapshotJson();
    if (!prof.empty()) {
        Json::Value pv;
        Json::Reader pr;
        if (pr.parse(prof, pv)) r["profiler"] = pv;
        else r["profiler_json"] = prof;
    }
    return Json::FastWriter().write(r);
}

bool TestHarness::applyConfig(const std::string& key, const Json::Value& value,
                              bool& restartRequired) {
    RuntimeConfig& rc = RuntimeConfig::getMutable();
    restartRequired = false;

    auto asFloat = [&]() { return (float)value.asDouble(); };
    auto asInt = [&]() { return value.asInt(); };
    auto asBool = [&]() { return value.asBool(); };

#if IMC_SHADOW_VSM
    if (key == "shadow_mode") { rc.shadowMode = asInt(); m_world->getRenderSystem()->requestVsmRebuild(); }
    else if (key == "vsm_page_world") { rc.vsmPageWorld = asFloat(); m_world->getRenderSystem()->requestVsmRebuild(); }
    else if (key == "vsm_page_texels") { rc.vsmPageTexels = asInt(); m_world->getRenderSystem()->requestVsmRebuild(); restartRequired = true; }
    else if (key == "vsm_level_extent") { rc.vsmLevelExtent = asFloat(); m_world->getRenderSystem()->requestVsmRebuild(); }
    else if (key == "vsm_clipmap_levels") { rc.vsmClipmapLevels = asInt(); m_world->getRenderSystem()->requestVsmRebuild(); }
    else if (key == "vsm_pool_pages") { rc.vsmPoolPages = asInt(); m_world->getRenderSystem()->requestVsmRebuild(); restartRequired = true; }
    else if (key == "vsm_depth_bias") { rc.vsmDepthBias = asFloat(); }
    else if (key == "vsm_debug_view") { rc.vsmDebugView = asInt(); }
    else if (key == "vsm_gpu_mark") { rc.vsmGpuMark = asBool(); }
    else if (key == "vsm_page_cache") { rc.vsmPageCache = asBool(); }
    else if (key == "vsm_page_retention_frames") { rc.vsmPageRetentionFrames = asInt(); }
    else if (key == "vsm_sun_angle_step") { rc.vsmSunAngleStep = asFloat(); }
    else if (key == "vsm_page_dilation") { rc.vsmPageDilation = asInt(); }
    else
#endif
    if (key == "disable_temporal_effects") { rc.disableTemporalEffects = asBool(); }
    else if (key == "time_scale") { rc.timeScale = asFloat(); m_world->getRenderSystem()->setTimeScale(asFloat()); }
    else if (key == "view_bob_enabled") { rc.viewBobEnabled = asBool(); }
    else if (key == "sun_strength") { rc.sunStrength = asFloat(); }
    else if (key == "ambient_day") { rc.ambientDay = asFloat(); }
    else if (key == "ambient_night") { rc.ambientNight = asFloat(); }
    else if (key == "light_budget") { rc.lightBudget = asFloat(); }
    else if (key == "shadow_max_distance") { rc.shadowMaxDistance = asFloat(); }
    else if (key == "shadow_blocker_samples") { rc.shadowBlockerSamples = asInt(); }
    else if (key == "shadow_filter_samples") { rc.shadowFilterSamples = asInt(); }
    else if (key == "shadow_light_size") { rc.shadowLightSize = asFloat(); }
    else if (key == "csm_cascade_count") { rc.csmCascadeCount = asInt(); restartRequired = true; }
    else if (key == "csm_shadow_size") { rc.csmShadowSize = asInt(); restartRequired = true; }
    else if (key == "render_radius") { rc.renderRadius = asInt(); restartRequired = true; }
    else if (key == "worker_threads") { rc.workerThreads = asInt(); restartRequired = true; }
    else if (key == "max_inflight_requests") { rc.maxInflightRequests = asInt(); }
    else if (key == "max_uploads_per_frame") { rc.maxUploadsPerFrame = asInt(); }
    else {
        return false;
    }
    return true;
}

std::string TestHarness::handleCommand(const std::string& line) {
    Json::Value cmd;
    Json::Reader reader;
    if (!reader.parse(line, cmd) || !cmd.isObject()) {
        return makeError(0, "JSON parse error");
    }

    int id = jsonInt(cmd, "id", 0);
    std::string name = jsonString(cmd, "cmd", "");
    auto p = m_world->getPlayer();
    auto cam = m_world->getCamera();
    auto rs = m_world->getRenderSystem();
    auto cm = m_world->getChunkManager();

    try {
        if (name == "ping") {
            Json::Value r;
            r["harness"] = true;
            r["frame"] = (int)m_frameCount;
            r["port"] = (int)m_port;
            return makeResponse(id, r);
        }

        if (name == "camera.set") {
            if (!p || !cam) return makeError(id, "player/camera unavailable");
            if (jsonBool(cmd, "spectator", false)) p->setSpectatorMode(true);

            bool hasEye = cmd.isMember("eye") || cmd.isMember("offset");
            glm::vec3 eye = p->getEyePosition();
            if (cmd.isMember("eye")) eye = jsonVec3(cmd["eye"], eye);
            else if (cmd.isMember("offset")) eye = p->getPosition() + jsonVec3(cmd["offset"]);

            bool hasTarget = false;
            glm::vec3 target(0.0f);
            if (cmd.isMember("look_at")) { target = jsonVec3(cmd["look_at"]); hasTarget = true; }
            else if (jsonBool(cmd, "look_at_player", false)) {
                target = p->getPosition() + glm::vec3(0.0f, 1.0f, 0.0f);
                hasTarget = true;
            }

            bool hasYaw = cmd.isMember("yaw");
            bool hasPitch = cmd.isMember("pitch");
            float yaw = hasYaw ? (float)cmd["yaw"].asDouble() : cam->Yaw;
            float pitch = hasPitch ? (float)cmd["pitch"].asDouble() : cam->Pitch;
            if (hasTarget) {
                applyEyeAndLook(eye, target, false, 0.0f, false, 0.0f);
            } else {
                // 没有目标点时保持/使用给定 yaw/pitch，绝不能误把 target=(0,0,0) 当注视点。
                if (!hasYaw) yaw = cam->Yaw;
                if (!hasPitch) pitch = cam->Pitch;
                applyEyeAndLook(eye, target, true, yaw, true, pitch);
            }

            Json::Value r;
            r["eye"] = vec3Json(p->getEyePosition());
            r["yaw"] = cam->Yaw;
            r["pitch"] = cam->Pitch;
            (void)hasEye;
            return makeResponse(id, r);
        }

        if (name == "camera.animate") {
            if (!p || !cam) return makeError(id, "player/camera unavailable");
            int frames = std::max(1, jsonInt(cmd, "frames", 60));
            glm::vec3 startEye = cmd.isMember("from_eye") ? jsonVec3(cmd["from_eye"]) : p->getEyePosition();
            glm::vec3 endEye = cmd.isMember("to_eye") ? jsonVec3(cmd["to_eye"]) : startEye;
            float startYaw = cmd.isMember("from_yaw") ? (float)cmd["from_yaw"].asDouble() : cam->Yaw;
            float endYaw = cmd.isMember("to_yaw") ? (float)cmd["to_yaw"].asDouble() : startYaw;
            float startPitch = cmd.isMember("from_pitch") ? (float)cmd["from_pitch"].asDouble() : cam->Pitch;
            float endPitch = cmd.isMember("to_pitch") ? (float)cmd["to_pitch"].asDouble() : startPitch;

            m_anim = AnimState{};
            m_anim.mode = AnimMode::Linear;
            m_anim.total = frames;
            m_anim.frame = 0;
            m_anim.startEye = startEye;
            m_anim.endEye = endEye;
            m_anim.startYaw = startYaw;
            m_anim.endYaw = endYaw;
            m_anim.startPitch = startPitch;
            m_anim.endPitch = endPitch;
            const double durationSec = (cmd.isMember("duration_sec") && cmd["duration_sec"].isDouble())
                ? cmd["duration_sec"].asDouble()
                : (cmd.isMember("duration_sec") && cmd["duration_sec"].isInt()
                   ? (double)cmd["duration_sec"].asInt() : 0.0);
            if (durationSec > 0.0) {
                m_anim.timed = true;
                m_anim.startTime = glfwGetTime();
                m_anim.durationSec = durationSec;
            }
            if (cmd.isMember("look_at")) {
                m_anim.hasLookTarget = true;
                m_anim.lookTarget = jsonVec3(cmd["look_at"]);
            }
            applyEyeAndLook(startEye, m_anim.lookTarget, true, startYaw, true, startPitch);

            if (jsonBool(cmd, "async", false)) {
                // 参考式（非阻塞）：立即返回，动画在后续帧继续推进；
                // 客户端可在此期间发送 trace/capture 等命令。
                m_pendingKind.clear();
                m_hasPendingResponse = false;
                Json::Value r;
                r["started"] = true;
                r["frames"] = frames;
                return makeResponse(id, r);
            }
            m_pendingId = id;
            m_pendingKind = "animate";
            m_hasPendingResponse = false;
            return "";
        }

        if (name == "player.spectator") {
            if (!p) return makeError(id, "player unavailable");
            p->setSpectatorMode(jsonBool(cmd, "enabled", true));
            Json::Value r;
            r["spectator"] = (p->getMoveMode() == Player::MoveMode::Spectator);
            return makeResponse(id, r);
        }

        if (name == "player.teleport") {
            if (!p) return makeError(id, "player unavailable");
            if (!cmd.isMember("pos")) return makeError(id, "missing pos");
            p->setPosition(jsonVec3(cmd["pos"]));
            Json::Value r;
            r["position"] = vec3Json(p->getPosition());
            return makeResponse(id, r);
        }

        if (name == "player.look") {
            if (!p) return makeError(id, "player unavailable");
            float yaw = jsonFloat(cmd, "yaw", cam ? cam->Yaw : 0.0f);
            float pitch = jsonFloat(cmd, "pitch", cam ? cam->Pitch : 0.0f);
            p->setLook(yaw, pitch);
            Json::Value r;
            r["yaw"] = yaw;
            r["pitch"] = pitch;
            return makeResponse(id, r);
        }

        if (name == "player.third_person") {
            if (!p) return makeError(id, "player unavailable");
            const bool en = jsonBool(cmd, "enabled", true);
            if (p->isThirdPerson() != en) p->toggleThirdPerson();
            Json::Value r;
            r["third_person"] = p->isThirdPerson();
            return makeResponse(id, r);
        }

        if (name == "dropped.spawn") {
            if (!p) return makeError(id, "player unavailable");
            std::string itemId = jsonString(cmd, "item", "stone");
            const ItemDefinition* def = ItemRegistry::instance().get(itemId);
            if (!def) return makeError(id, "unknown item: " + itemId);
            ItemStack st;
            st.def = def;
            st.count = std::max(1, jsonInt(cmd, "count", 1));
            glm::vec3 pos = cmd.isMember("pos") ? jsonVec3(cmd["pos"])
                                                : p->getPosition() + glm::vec3(0.0f, 0.0f, 2.0f);
            glm::vec3 vel = cmd.isMember("vel") ? jsonVec3(cmd["vel"]) : glm::vec3(0.0f);
            DroppedItemManager* mgr = m_world->getDroppedItemManager();
            if (!mgr) return makeError(id, "dropped item manager unavailable");
            mgr->spawn(st, pos, vel);
            Json::Value r;
            r["count"] = (int)mgr->count();
            return makeResponse(id, r);
        }

        if (name == "trace.start") {
            m_traceMs.clear();
            m_traceMs.reserve(std::max(16, jsonInt(cmd, "reserve", 512)));
            m_traceActive = true;
            Json::Value r;
            r["recording"] = true;
            return makeResponse(id, r);
        }

        if (name == "trace.stop") {
            m_traceActive = false;
            const size_t n = m_traceMs.size();
            std::vector<float> sorted = m_traceMs;
            std::sort(sorted.begin(), sorted.end());
            auto pct = [&](double p) -> float {
                if (sorted.empty()) return 0.0f;
                size_t idx = (size_t)std::min<double>(
                    (double)(sorted.size() - 1), std::max(0.0, p * (double)(sorted.size() - 1)));
                return sorted[idx];
            };
            auto countOver = [&](float ms) -> int {
                int c = 0;
                for (float v : m_traceMs) if (v > ms) ++c;
                return c;
            };
            Json::Value r;
            double sum = 0.0;
            for (float v : m_traceMs) sum += v;
            r["count"] = (int)n;
            r["avg_ms"] = n ? (sum / (double)n) : 0.0;
            r["min_ms"] = n ? (double)sorted.front() : 0.0;
            r["max_ms"] = n ? (double)sorted.back() : 0.0;
            r["p50_ms"] = (double)pct(0.50);
            r["p90_ms"] = (double)pct(0.90);
            r["p95_ms"] = (double)pct(0.95);
            r["p99_ms"] = (double)pct(0.99);
            r["fps_avg"] = n ? (1000.0 / (sum / (double)n)) : 0.0;
            r["over_20ms"] = countOver(20.0f);
            r["over_33ms"] = countOver(33.3f);
            r["over_50ms"] = countOver(50.0f);
            if (jsonBool(cmd, "include_samples", false)) {
                Json::Value arr(Json::arrayValue);
                for (float v : m_traceMs) arr.append(v);
                r["samples_ms"] = arr;
            }
            return makeResponse(id, r);
        }

        if (name == "capture.burst") {
            if (!rs) return makeError(id, "render system unavailable");
            m_burst = BurstState{};
            m_burst.active = true;
            m_burst.total = std::max(1, jsonInt(cmd, "count", 8));
            m_burst.remaining = m_burst.total;
            m_burst.every = std::max(1, jsonInt(cmd, "every", 1));
            m_burst.prefix = jsonString(cmd, "prefix", "burst");
            m_burst.pass = jsonString(cmd, "pass", "final");
            if (jsonBool(cmd, "async", false)) {
                m_pendingKind.clear();
                m_hasPendingResponse = false;
                Json::Value r;
                r["started"] = true;
                r["count"] = m_burst.total;
                return makeResponse(id, r);
            }
            m_pendingId = id;
            m_pendingKind = "burst";
            m_hasPendingResponse = false;
            return "";
        }

        if (name == "wait") {
            int frames = std::max(0, jsonInt(cmd, "frames", 1));
            if (frames == 0) {
                Json::Value r;
                r["frames"] = 0;
                return makeResponse(id, r);
            }
            m_waitRemaining = frames;
            Json::Value r;
            r["frames"] = frames;
            m_pendingId = id;
            m_pendingKind = "wait";
            m_pendingResponse = makeResponse(id, r);
            m_hasPendingResponse = true;
            return "";
        }

        if (name == "wait_until") {
            m_waitUntil = WaitUntil{};
            m_waitUntil.active = true;
            m_waitUntil.loadedChunks = jsonInt(cmd, "loaded_chunks", -1);
            m_waitUntil.activeChunks = jsonInt(cmd, "active_chunks", -1);
            m_waitUntil.blockReady = jsonInt(cmd, "block_ready", -1);
            m_waitUntil.meshInFlight = jsonInt(cmd, "mesh_in_flight", -1);
            m_waitUntil.lightInFlight = jsonInt(cmd, "light_in_flight", -1);
            m_waitUntil.pendingLightChanges = jsonInt(cmd, "pending_light_changes", -1);
            m_waitUntil.minFrame = jsonInt(cmd, "min_frame", -1);
            m_waitUntil.timeoutMs = jsonFloat(cmd, "timeout_ms", 30000.0f);
            m_waitUntil.start = std::chrono::steady_clock::now();
            m_pendingId = id;
            m_pendingKind = "wait_until";
            m_hasPendingResponse = false;
            return "";
        }

        if (name == "config.set") {
            bool restart = false;
            Json::Value applied(Json::arrayValue);
            Json::Value unknown(Json::arrayValue);
            Json::Value restartKeys(Json::arrayValue);
            if (cmd.isMember("json") && cmd["json"].isObject()) {
                const Json::Value& obj = cmd["json"];
                for (auto it = obj.begin(); it != obj.end(); ++it) {
                    bool rr = false;
                    if (applyConfig(it.key().asString(), *it, rr)) {
                        applied.append(it.key().asString());
                        if (rr) { restart = true; restartKeys.append(it.key().asString()); }
                    } else {
                        unknown.append(it.key().asString());
                    }
                }
            } else {
                std::string key = jsonString(cmd, "key", "");
                if (key.empty() || !cmd.isMember("value")) return makeError(id, "missing key/value");
                bool rr = false;
                if (!applyConfig(key, cmd["value"], rr)) return makeError(id, "unknown key: " + key);
                applied.append(key);
                if (rr) { restart = true; restartKeys.append(key); }
            }
            Json::Value r;
            r["applied"] = applied;
            r["unknown"] = unknown;
            r["restart_required"] = restart;
            r["restart_keys"] = restartKeys;
            return makeResponse(id, r);
        }

        if (name == "time.set") {
            if (!rs) return makeError(id, "render system unavailable");
            float hours = jsonFloat(cmd, "hours", rs->getWorldTime());
            bool freeze = jsonBool(cmd, "freeze", true);
            rs->setWorldTime(hours);
            rs->setSunMoving(!freeze);
            if (freeze) {
                rs->setTimeScale(0.0f);
                RuntimeConfig::getMutable().timeScale = 0.0f;
            }
            Json::Value r;
            r["hours"] = rs->getWorldTime();
            r["frozen"] = freeze;
            return makeResponse(id, r);
        }

        if (name == "screenshot") {
            if (!rs) return makeError(id, "render system unavailable");
            std::string base = jsonString(cmd, "path", "screenshot.ppm");
            std::vector<std::string> passes;
            if (cmd.isMember("pass")) {
                if (cmd["pass"].isArray()) {
                    for (Json::Value::UInt i = 0; i < cmd["pass"].size(); ++i)
                        passes.push_back(cmd["pass"][i].asString());
                } else {
                    passes.push_back(cmd["pass"].asString());
                }
            }
            if (passes.empty()) passes.push_back("final");

            Json::Value files(Json::arrayValue);
            bool allOk = true;
            for (const auto& pass : passes) {
                // base 是 JSON 里的 UTF-8 路径；C++20 下 u8path/u8string 已改走
                // char8_t，这里用 u8string 显式往返，避免含中文的目录名被按
                // ANSI 代码页写坏。
                auto pathFromUtf8 = [](const std::string& s) {
                    return std::filesystem::path(std::u8string(s.begin(), s.end()));
                };
                auto pathToUtf8 = [](const std::filesystem::path& p) {
                    const std::u8string u8 = p.u8string();
                    return std::string(u8.begin(), u8.end());
                };
                std::filesystem::path out = pathFromUtf8(base);
                if (passes.size() > 1) {
                    const std::string stem = pathToUtf8(out.stem());
                    const std::string ext = pathToUtf8(out.extension());
                    out = out.parent_path() / pathFromUtf8(stem + "_" + pass + ext);
                }
                std::string err;
                const std::string outUtf8 = pathToUtf8(out);
                bool ok = rs->capturePassToPPM(pass, outUtf8, &err);
                if (!ok) allOk = false;
                Json::Value f;
                f["pass"] = pass;
                f["path"] = outUtf8;
                f["ok"] = ok;
                if (!ok) f["error"] = err;
                files.append(f);
            }
            Json::Value r;
            r["files"] = files;
            r["ok"] = allOk;
            return makeResponse(id, r);
        }

        if (name == "stats") {
            Json::Value r;
            Json::Reader pr;
            std::string s = buildStatsJson();
            if (!pr.parse(s, r)) return makeError(id, "stats serialization failed");
            if (jsonBool(cmd, "reset_profiler", false)) Profiler::reset();
            return makeResponse(id, r);
        }

        if (name == "profiler.reset") {
            Profiler::reset();
            return makeResponse(id, Json::Value(true));
        }

        if (name == "vsm.dump") {
#if IMC_SHADOW_VSM
            if (!rs) return makeError(id, "render system unavailable");
            std::string path = jsonString(cmd, "path", "vsm_dump.json");
            std::string err;
            bool ok = rs->dumpVsmState(path);
            Json::Value r;
            r["ok"] = ok;
            r["path"] = path;
            if (!ok) r["error"] = err;
            return makeResponse(id, r);
#else
            return makeError(id, "IMC_SHADOW_VSM disabled");
#endif
        }

#if IMC_SHADOW_VSM
        if (name == "entity.add") {
            if (!rs) return makeError(id, "render system unavailable");
            TestLightScene* scene = rs->getTestLights();
            if (!scene) return makeError(id, "test light scene unavailable");
            TestLight l;
            std::string kind = jsonString(cmd, "kind", "point");
            l.kind = (kind == "emissive") ? TestLightKind::EmissiveObject : TestLightKind::PointLight;
            const ShadowDebugContext* ctx = rs->getShadowDebugContext();
            l.position = cmd.isMember("pos")
                ? jsonVec3(cmd["pos"])
                : (ctx ? ctx->spawnPos : glm::vec3(0.0f));
            if (cmd.isMember("color")) l.color = jsonVec3(cmd["color"], l.color);
            l.radius = jsonFloat(cmd, "radius", l.radius);
            l.intensity = jsonFloat(cmd, "intensity", l.intensity);
            l.sphereRadius = jsonFloat(cmd, "sphere_radius", l.sphereRadius);
            l.enabled = jsonBool(cmd, "enabled", true);
            scene->lights().push_back(l);
            Json::Value r;
            r["index"] = (int)scene->lights().size() - 1;
            return makeResponse(id, r);
        }

        if (name == "entity.remove") {
            if (!rs) return makeError(id, "render system unavailable");
            TestLightScene* scene = rs->getTestLights();
            if (!scene) return makeError(id, "test light scene unavailable");
            int idx = jsonInt(cmd, "index", -1);
            if (idx < 0 || idx >= (int)scene->lights().size()) return makeError(id, "bad index");
            scene->lights().erase(scene->lights().begin() + idx);
            return makeResponse(id, Json::Value(true));
        }

        if (name == "entity.clear") {
            if (!rs) return makeError(id, "render system unavailable");
            TestLightScene* scene = rs->getTestLights();
            if (!scene) return makeError(id, "test light scene unavailable");
            scene->lights().clear();
            return makeResponse(id, Json::Value(true));
        }

        if (name == "entity.list") {
            if (!rs) return makeError(id, "render system unavailable");
            TestLightScene* scene = rs->getTestLights();
            if (!scene) return makeError(id, "test light scene unavailable");
            Json::Value arr(Json::arrayValue);
            for (size_t i = 0; i < scene->lights().size(); ++i) {
                const TestLight& l = scene->lights()[i];
                Json::Value e;
                e["index"] = (int)i;
                e["kind"] = (l.kind == TestLightKind::EmissiveObject) ? "emissive" : "point";
                e["enabled"] = l.enabled;
                e["position"] = vec3Json(l.position);
                e["color"] = vec3Json(l.color);
                e["radius"] = l.radius;
                e["intensity"] = l.intensity;
                e["sphere_radius"] = l.sphereRadius;
                arr.append(e);
            }
            Json::Value r;
            r["lights"] = arr;
            return makeResponse(id, r);
        }
#endif

        if (name == "block.set") {
            if (!cm) return makeError(id, "chunk manager unavailable");
            if (!cmd.isMember("pos") || !cmd.isMember("type")) return makeError(id, "missing pos/type");
            glm::vec3 pf = jsonVec3(cmd["pos"]);
            glm::ivec3 pos((int)std::lround(pf.x), (int)std::lround(pf.y), (int)std::lround(pf.z));
            bool typeOk = false;
            BlockType t = parseBlockType(cmd["type"], typeOk);
            if (!typeOk) return makeError(id, "unknown block type");
            uint8_t orient = (uint8_t)jsonInt(cmd, "orient", (int)ORIENT_NONE);
            cm->setBlock(pos, BlockState(t, orient));
            Json::Value r;
            r["pos"] = vec3Json(glm::vec3(pos));
            return makeResponse(id, r);
        }

        if (name == "block.fill") {
            if (!cm) return makeError(id, "chunk manager unavailable");
            if (!cmd.isMember("min") || !cmd.isMember("max") || !cmd.isMember("type"))
                return makeError(id, "missing min/max/type");
            glm::vec3 mn = jsonVec3(cmd["min"]);
            glm::vec3 mx = jsonVec3(cmd["max"]);
            bool typeOk = false;
            BlockType t = parseBlockType(cmd["type"], typeOk);
            if (!typeOk) return makeError(id, "unknown block type");
            int count = 0;
            for (int x = (int)std::lround(mn.x); x <= (int)std::lround(mx.x); ++x)
                for (int y = (int)std::lround(mn.y); y <= (int)std::lround(mx.y); ++y)
                    for (int z = (int)std::lround(mn.z); z <= (int)std::lround(mx.z); ++z) {
                        cm->setBlock(glm::ivec3(x, y, z), BlockState(t));
                        ++count;
                    }
            Json::Value r;
            r["count"] = count;
            return makeResponse(id, r);
        }

        if (name == "particles.weather") {
            if (!rs) return makeError(id, "render system unavailable");
            rs->toggleWeather();
            Json::Value r;
            r["count"] = rs->getParticleCount();
            return makeResponse(id, r);
        }

        if (name == "particles.debris") {
            if (!rs) return makeError(id, "render system unavailable");
            glm::vec3 pos = cmd.isMember("pos") ? jsonVec3(cmd["pos"])
                                                : (p ? p->getPosition() + glm::vec3(0.0f, 0.0f, 2.0f)
                                                     : glm::vec3(0.0f));
            bool typeOk = false;
            BlockType t = parseBlockType(cmd.isMember("type") ? cmd["type"].asString() : "stone", typeOk);
            if (!typeOk) t = BLOCK_STONE;
            rs->emitBlockDebris(pos, t, jsonInt(cmd, "count", 50));
            Json::Value r;
            r["count"] = rs->getParticleCount();
            return makeResponse(id, r);
        }

        if (name == "gl.error") {
            // 仅 Vulkan 后端：保留命令以兼容旧脚本，恒返回空数组
            Json::Value arr(Json::arrayValue);
            return makeResponse(id, arr);
        }

        if (name == "renderdoc.capture") {
            uint32_t frames = (uint32_t)std::max(1, jsonInt(cmd, "frames", 1));
            std::string err;
            bool ok = m_renderdoc.triggerCapture(frames, &err);
            Json::Value r;
            r["ok"] = ok;
            r["frames"] = (int)frames;
            if (!ok) r["error"] = err;
            Json::Value status;
            Json::Reader rd;
            if (rd.parse(m_renderdoc.statusJson(), status)) r["status"] = status;
            return makeResponse(id, r);
        }

        if (name == "renderdoc.status") {
            Json::Value status;
            Json::Reader rd;
            if (!rd.parse(m_renderdoc.statusJson(), status)) {
                return makeError(id, "RenderDoc status serialization failed");
            }
            return makeResponse(id, status);
        }

        if (name == "quit") {
            glfwSetWindowShouldClose(m_window, GLFW_TRUE);
            return makeResponse(id, Json::Value(true));
        }

        return makeError(id, "unknown cmd: " + name);
    } catch (const std::exception& e) {
        return makeError(id, std::string("exception: ") + e.what());
    }
}

#endif // IMC_TEST_HARNESS
