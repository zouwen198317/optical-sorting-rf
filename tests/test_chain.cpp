// 链路验证：相机 → 流水线 → 算法 → 显示（无界面）。
//
// 为什么不用界面看：ImGui 窗口在 SSH 会话 0 里起不来（拿不到 GPU 上下文），
// 所以"画面到底有没有出来"没法用眼睛看。这个程序换个办法证明：
// **把"显示通道"拿到的那些帧原样存成 PNG** —— 界面上要上传纹理的就是这些像素，
// 存出来是什么样，界面上就是什么样。
//
// 算法那一环：配置里 backend=1 时会走 TensorRT；模型不在 / 载入失败 / 本机没编 TRT
// 都会**自动回退到桩检测器**（见 makeDetector），也就是用户说的"没有模型就空转"——
// 空转不影响取帧和显示，链路照跑。
//
// ⚠ 安全：只取图、只显示，**不使能、不 jog、不启动运控**。

#include <chrono>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <filesystem>
#include <system_error>
#include <string>
#include <thread>
#include <vector>

#include <opencv2/imgcodecs.hpp>

#include "core/alarm.h"
#include "core/camera/cam_haik.h"
#include "core/runtime.h"

using namespace yj;

static std::FILE* g_log = nullptr;

static void logf(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stdout, fmt, ap);
    std::fflush(stdout);
    if (g_log) { std::vfprintf(g_log, fmt, ap); std::fflush(g_log); }
    va_end(ap);
}

static void runFor(Runtime& rt, int ms)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until)
    {
        std::string r;
        rt.takeStopRequest(r);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    g_log = std::fopen("chain.log", "wb");

    // 用几台相机：默认 2 台。多相机并行是这套架构的重点，最少要看到两路同时出图。
    const int nCam = (argc > 1) ? std::atoi(argv[1]) : 2;
    // 相机名从现场枚举结果来（CCD1 / CCD2-2 / CCD3 / CCD4）
    const char* names[] = {"CCD1", "CCD2-2", "CCD3", "CCD4"};

    logf("================ 链路验证：相机 → 流水线 → 算法 → 显示 ================\n");
    logf("相机台数 = %d\n", nCam);
    logf("海康 SDK = %s\n", CameraHaik::probeSdk() ? "已加载" : "未加载");

    Runtime& rt = Runtime::get();
    rt.buildDefaultRig(nCam);

    int configured = 0;
    for (int i = 0; i < nCam; ++i)
    {
        CameraConfig& c = rt.cameraConfigMutable(i);
        c.vendor = "海康";
        c.serial = names[i % 4];
        c.triggerEnabled  = false;   // ★ 连续模式：不依赖板卡打脉冲，链路能自己跑起来
        c.softwareTrigger = false;
        c.frameRate = 10.0;
        c.width = 0; c.height = 0;   // 交给相机自己的分辨率
        ++configured;
        logf("  相机 %d -> %s（连续模式）\n", i, c.serial.c_str());
    }

    // 算法：backend 保持配置里的值。模型在就走 TensorRT，不在就自动回退桩——
    // 两条路都不影响取帧与显示，这正是要验的。
    for (int i = 0; i < nCam; ++i)
    {
        const AlgorithmConfig& a = rt.algorithmConfig(i);
        logf("  相机 %d 算法：backend=%d model=%s\n", i, a.backend,
             a.modelPath.empty() ? "(空)" : a.modelPath.c_str());
    }

    rt.setUseRealCameras(true);   // 建真实相机（失败会逐台回退合成并在报警里写明）
    rt.startRun();
    logf("\n已启动。跑 6 秒，每秒从**显示通道**存一张图。\n\n");

    const std::string dir = "chain_out";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);   // imwrite 不会自己建目录
    for (int sec = 0; sec < 6; ++sec)
    {
        runFor(rt, 1000);

        logf("--- 第 %d 秒 ---\n", sec + 1);
        for (int i = 0; i < rt.cameraCount(); ++i)
        {
            CameraPipeline* p = rt.pipeline(i);
            if (!p)
                continue;

            const CameraPipeline::Stats st = p->stats();
            ImageBufferPtr img = p->latestImage();   // ★ 就是界面要上传纹理的那份

            logf("  相机%d 交付=%llu 处理=%llu 丢帧=%llu 队列=%zu 背压=%llu 算法耗时=%lluus",
                 i, static_cast<unsigned long long>(st.delivered),
                 static_cast<unsigned long long>(st.processed),
                 static_cast<unsigned long long>(st.dropped),
                 st.queueDepth,
                 static_cast<unsigned long long>(st.backpressure),
                 static_cast<unsigned long long>(st.lastCostUs));

            if (img && !img->mat.empty())
            {
                char path[256];
                std::snprintf(path, sizeof(path), "%s/cam%d_t%d.png", dir.c_str(), i, sec);
                cv::imwrite(path, img->mat);
                logf("  显示帧 %dx%d -> %s\n", img->width, img->height, path);
                // ★ 两个关键数：算法每帧多久 vs 相机回调被堵多久。
                //   后者一大，SDK 内部缓冲就会溢出 —— 那才是相机侧丢帧的真凶。
                logf("  ★ 回调最长被堵 %lluus（>20ms 的次数 %llu）  "
                     "算法上帧 %lluus\n",
                     static_cast<unsigned long long>(st.callbackMaxUs),
                     static_cast<unsigned long long>(st.callbackSlow),
                     static_cast<unsigned long long>(st.lastCostUs));
            }
            else
            {
                logf("  ⚠ 显示通道还没有帧\n");
            }
        }

        // 算法那一环：统计队列被消费了多少（说明"算法→统计"这条也通）
        const Aggregator::Stats ag = rt.aggregator().stats();
        logf("  统计：触发=%llu 消费=%llu 队列=%zu 超时=%llu\n",
             static_cast<unsigned long long>(ag.triggers),
             static_cast<unsigned long long>(ag.consumed),
             ag.queueDepth,
             static_cast<unsigned long long>(ag.stalls));
    }

    rt.stopRun();

    logf("\n================ 汇总 ================\n");
    for (int i = 0; i < rt.cameraCount(); ++i)
    {
        ICamera* cam = rt.camera(0 + i);
        CameraPipeline* p = rt.pipeline(i);
        if (!cam || !p)
            continue;
        const CameraPipeline::Stats st = p->stats();
        logf("相机%d [%s] 相机侧交付=%llu 链路交付=%llu 已处理=%llu 丢=%llu\n",
             i, cam->config().serial.c_str(),
             static_cast<unsigned long long>(cam->deliveredFrames()),
             static_cast<unsigned long long>(st.delivered),
             static_cast<unsigned long long>(st.processed),
             static_cast<unsigned long long>(st.dropped));
    }

    const Runtime::Snap s = rt.snapshot();
    logf("统计：轮次=%llu OK=%ld NG=%ld 超时=%llu\n",
         static_cast<unsigned long long>(s.rounds), s.ok, s.ng,
         static_cast<unsigned long long>(s.timeouts));
    if (!s.lastReason.empty())
        logf("最近判定依据：%s\n", s.lastReason.c_str());

    const auto alarms = g_alarms.recent(5);
    logf("最近报警 %zu 条：\n", alarms.size());
    for (const AlarmEvent& e : alarms)
        logf("  [%s] %s\n", alarmKindName(e.kind), e.text.c_str());

    rt.shutdown();
    logf("\n完成。图片在 %s/\n", dir.c_str());
    return 0;
}
