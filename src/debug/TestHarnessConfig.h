#pragma once
// ─────────────────────────────────────────────────────────────
// 自动化测试开关与启动选项（P0/P1 测试台）
// 用途：把 iMc 变成可由外部脚本驱动的被测进程。宏关闭时所有测试钩子不编译，
//       正常游戏行为与未接入测试台时完全一致。
// 主要结构：IMC_TEST_HARNESS 编译期开关；TestHarnessOptions 进程级启动选项
//           （由 CliManager 解析命令行写入，World/TestHarness 读取）。
// 调用方：CliManager（解析命令行）、World（创建 TestHarness）、各类测试钩子。
// ─────────────────────────────────────────────────────────────

#ifndef IMC_TEST_HARNESS
#define IMC_TEST_HARNESS 1
#endif

#if IMC_TEST_HARNESS
#include <cstdint>
#include <string>

struct TestHarnessOptions {
    bool     enabled          = false;  // 是否启动 127.0.0.1 自动化控制通道
    uint16_t port             = 60012;  // 控制通道端口
    bool     testMode         = false;  // 确定性测试模式（冻结时间/固定步长/关镜头抖动等）
    bool     fixedDtEnabled   = false;  // 是否用固定模拟步长
    float    fixedDt          = 1.0f / 60.0f;
    bool     exitAfterWorld   = false;  // 世界结束后退出进程（不回到主菜单）
    float    exitAfterSeconds = -1.0f;  // >0：运行多少秒后自动关闭（看门狗）
    std::string savesRoot;              // 空 = 默认 "saves"；测试时指向独立目录
    bool     noTemporal       = false;  // 关闭 TAA / AO 累积 / 阴影累积
    bool     noSave           = false;  // 预留：不落盘（当前由独立 savesRoot 隔离）
    bool     lockInput        = false;  // --lock-input：忽略物理鼠标/键盘，并释放光标
    std::string vkScreenshotPath;       // --vk-screenshot <path>：渲染几帧后读回最终画面并退出（调试）
    std::string vkScreenshotPass = "final"; // --vk-screenshot-pass <pass>：指定 --vk-screenshot 读回的 pass
};

inline TestHarnessOptions& testHarnessOptions() {
    static TestHarnessOptions s;
    return s;
}
#endif
