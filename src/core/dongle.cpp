#include "core/dongle.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>

#include <windows.h>

#include "core/alarm.h"
#include "core/common.h"   // coreLog

namespace yj {

namespace {

using CheckFn = int (*)();

std::mutex g_mtx;          // 保护下面的加载与调用（UI 线程 + 巡检线程都会进来）
HMODULE    g_mod   = nullptr;
CheckFn    g_fn    = nullptr;
bool       g_tried = false;   // 只尝试载入一次（失败也不反复 LoadLibrary 刷屏）

std::atomic<bool> g_lost{false};
std::atomic<bool> g_quit{false};
std::thread       g_th;

// 只在 g_mtx 里调
void ensureLoaded()
{
    if (g_tried)
        return;
    g_tried = true;

    // ⚠ 只给**文件名**：Windows 的默认搜索顺序里第一站就是"exe 所在目录"
    //   —— 与 CMake 拷到 build/Release、deploy.bat 推到测试机那两处一致。
    g_mod = ::LoadLibraryA("yuanjing_ai_yuesu.dll");
    if (g_mod == nullptr)
    {
        const std::string msg = "★[加密狗] 载入 yuanjing_ai_yuesu.dll 失败（GetLastError=" +
                                std::to_string(::GetLastError()) +
                                "）—— 它要和 exe 同目录，而且它依赖的 ViKey.dll 也要在";
        coreLog(msg.c_str());
        return;
    }
    g_fn = reinterpret_cast<CheckFn>(::GetProcAddress(g_mod, "jianchashifou_youjiamigou"));
    if (g_fn == nullptr)
        coreLog("★[加密狗] yuanjing_ai_yuesu.dll 里没有导出 jianchashifou_youjiamigou —— "
                "dll 版本不对？");
}

} // namespace

bool donglePresent(std::string* why)
{
    std::lock_guard<std::mutex> lk(g_mtx);
    ensureLoaded();

    if (g_fn == nullptr)
    {
        // ★ 与"没插狗"分开说：这一条要查**部署**（dll 漏发 / 放错目录）
        if (why) *why = "加密狗组件缺失（yuanjing_ai_yuesu.dll / ViKey.dll 要在 exe 旁边）";
        return false;
    }

    const int rc = g_fn();          // -1 = 没插 / 被拔掉（母工程就是这么判的）
    // ★ 把**原始返回值**记下来：这个 dll 没有文档，只有母工程那句 `-1 == 没狗`。
    //   2026-09-15 开发机上**没插狗却走到"已检测到"** → 返回值不是 -1，
    //   所以必须留痕，才能在插狗/没狗两种机器上对出它到底返回什么。
    if (rc == -1)
    {
        coreLog("★[加密狗] 检查返回 -1 —— 没插狗 / 被拔掉");
        if (why) *why = "没有检测到加密狗（请插入）";
        return false;
    }
    {
        static int s_lastLogged = 12345;      // 只在返回值**变化**时记一行，别刷屏
        if (rc != s_lastLogged)
        {
            s_lastLogged = rc;
            const std::string m = "★[加密狗] 检查返回 " + std::to_string(rc) +
                                  "（非 -1，按母工程的判据算「有狗」）";
            coreLog(m.c_str());
        }
    }
    return true;
}

bool dongleLost()
{
    return g_lost.load();
}

void startDongleWatch()
{
    if (g_th.joinable())
        return;                     // 已经起了
    g_quit.store(false);
    g_th = std::thread([] {
        // 每 10 秒查一次（母工程同节奏）。分段睡是为了能及时退出。
        while (!g_quit.load())
        {
            for (int i = 0; i < 100 && !g_quit.load(); ++i)     // 100 × 100ms = 10 秒
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (g_quit.load())
                break;

            std::string why;
            const bool ok = donglePresent(&why);

            if (!ok && !g_lost.exchange(true))
            {
                // ★ **只在"刚掉"那一拍**报警 + 记日志（否则每 10 秒刷一次，日志会被淹）
                const std::string msg = "★[加密狗] " + why + " —— 界面提示并**停机**";
                coreLog(msg.c_str());
                g_alarms.raise(AlarmKind::DongleMissing, -1,
                               "★ 加密狗被拔出（或未插）—— 已停机，插回后重新点「开始」");
            }
            else if (ok && g_lost.exchange(false))
            {
                coreLog("★[加密狗] 已插回，恢复正常");
            }
        }
    });
}

void stopDongleWatch()
{
    g_quit.store(true);
    if (g_th.joinable())
        g_th.join();
}

} // namespace yj
