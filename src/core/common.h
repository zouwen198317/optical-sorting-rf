#pragma once

#include "core/win_path.h"   // 窄字符文件接口要过 sysPath()

#include <cstdio>
#include <string>

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <ctime>

namespace yj {

// 单调时钟（纳秒）。所有跨线程/跨进程的时序比较都用它，
// 不用系统墙上时钟（会被校时跳变影响）。
inline uint64_t nowNs()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

inline uint64_t nowMs()
{
    return nowNs() / 1000000ULL;
}

// ============ ★★ 时间换算是按"单位"过的，不许裸乘常数 ============
//
// `nowNs()` 给的是**纳秒**，而界面上的量有的是秒、有的是毫秒。
// **2026-09-14 真栽过一次**：`motion_host.cpp` 里「延时停机（秒）」被乘了
// 【毫秒→纳秒】的系数（1e6），于是"延时 15 秒"实际只有 **15 毫秒** ——
// 现场表现是"按了停止几乎立刻就停"，用户报「延时这个逻辑你是不是没接上」。
// ⚠ 同一段代码里 `holdMs * 1e6`（毫秒→纳秒）是**对的**，两条并排看极易写混。
//   → 一律走这两个带单位名字的函数；测试里也钉住了换算关系（test_core）。
inline uint64_t secToNs(uint64_t sec) { return sec * 1000000000ULL; }
inline uint64_t msToNs(uint64_t ms)   { return ms * 1000000ULL; }

// ============ ★★ 2026-10-20：日志打点用的**墙上时钟** ============
//
// 用户原话：「**要有时间戳，不然都不知道什么时候的**」。
// 原来日志每行开头是 `[  ----  ]` —— 那是**写死的占位符**（`fprintf(f, "[  ----  ] %s\n")`），
// 一点时间信息都没有。于是现场问「无吹料报警几点几分」，只能靠"第几轮 + 光纤涨到多少"
// 去推算，误差能到几个小时，甚至分不清是昨天还是今天（真栽过一次）。
//
// 输出形如 `2026-10-20 14:23:37.123`（本地时间，毫秒）。
//
// ⚠⚠ **只用于日志打点，绝不许拿它做时序比较**：
//    系统校时 / NTP 会让它**跳变甚至倒退**。跨线程、跨进程的时序一律用上面
//    的 `nowNs()`（单调时钟）—— `BlowStuckDetector` 用 `nowNs` 就是这个原因，
//    改成墙上时钟会让"200 秒看护"随机误停。
//
// ★ 同一毫秒内复用上次算好的字符串：`coreLog` 在**高频路径**上（每颗料好几条），
//   没必要每行都过一遍 `localtime_s`。
inline const char* wallStamp()
{
    using namespace std::chrono;
    static thread_local char    buf[32] = {};
    static thread_local int64_t lastMs  = -1;

    const auto    now = system_clock::now();
    const int64_t ms  = duration_cast<milliseconds>(now.time_since_epoch()).count();
    if (ms == lastMs)
        return buf;                        // 同一毫秒：直接用上次的
    lastMs = ms;

    const std::time_t t = system_clock::to_time_t(now);
    std::tm tm{};
#if defined(_MSC_VER)
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec,
                  static_cast<int>(ms % 1000));
    return buf;
}

} // namespace yj

// 往 exe 旁的 ui_perf.log 追加一行。
// 为什么放这儿：`Runtime` 与相机后端都在 core 层，都不该依赖界面层；
// 但"哪台相机开成没有""触发模式切换失败"这类信息必须落到**同一个日志**里，
// 排查时才能一处看全。（界面层 ui_common.h 里的 ui::perf 写的是同一个文件。）
inline void coreLog(const char* text)
{
    static std::FILE* f = []() -> std::FILE* {
        char p[MAX_PATH * 2] = {};
        ::GetModuleFileNameA(nullptr, p, static_cast<DWORD>(sizeof(p)));
        std::string s(p);
        const size_t sl = s.find_last_of("/\\");
        if (sl != std::string::npos) s = s.substr(0, sl);
        s += "/ui_perf.log";
        // ⚠ coreLog 定义在 `} // namespace yj` **之后**（全局命名空间），所以这里要写 `yj::`
        return std::fopen(yj::sysPath(s).c_str(), "a");
    }();
    if (f == nullptr) return;
    // ★ 2026-10-20：开头的 `[  ----  ]` 占位符换成**真时间戳**（用户要求）。
    std::fprintf(f, "[%s] %s\n", yj::wallStamp(), text);
    std::fflush(f);
}
