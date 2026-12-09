#pragma once

// Win32 匿名管道封装（父进程与子进程共用）。
//
// 母工程用的是 Qt 的 QLocalServer/QLocalSocket（a_move_car_process_host.cpp:56、
// a_move_car_process_proxy.cpp:22），本质是**有名字的**管道，靠名字握手。
// 本工程没有 Qt，改用 CreatPipe 造匿名管道 + 把句柄值当命令行参数传给子进程——
// 这是 Win32 的等价物，而且少一次"名字冲突/残留"的失败模式。
//
// ★ 与母工程的关键差别：母工程只有一条 socket，结果和停机命令在同一条队列里排队，
//   于是 stop 插不到积压的 result 前面（现场现象："点了停止 LCD 还在飞快跳数"）。
//   这里每条通道各自一条管道，停机走控制通道，物理上不可能被结果挡住。

#include <windows.h>

#include <cstddef>
#include <string>

namespace yj {

// 管道的一端。父与子都只是"持有一个句柄"，所以读写两端共用这一个类。
class PipeStream {
public:
    PipeStream() = default;
    explicit PipeStream(HANDLE h) : h_(h) {}
    ~PipeStream() { close(); }

    PipeStream(PipeStream&& o) noexcept;
    PipeStream& operator=(PipeStream&& o) noexcept;
    PipeStream(const PipeStream&)            = delete;
    PipeStream& operator=(const PipeStream&) = delete;

    bool   valid() const { return h_ != nullptr && h_ != INVALID_HANDLE_VALUE; }
    HANDLE raw() const { return h_; }
    bool   peerClosed() const { return peerClosed_; }

    bool writeLine(const std::string& utf8Line);   // 自动补 '\n'，写全才返回 true
    bool writeBytes(const void* p, std::size_t n);

    // 按行读，最多等 timeoutMs（0 = 非阻塞）。返回 false = 超时或对端已关。
    bool readLine(std::string& out, unsigned timeoutMs = 100);

    void close();

private:
    HANDLE      h_ = nullptr;
    std::string buf_;         // 跨调用保留的半行
    bool        peerClosed_ = false;
};

struct PipePair {
    PipeStream readEnd;    // 读的一端
    PipeStream writeEnd;   // 写的一端
};

// 造一条匿名管道。两端各自决定要不要可继承（给子进程用的那一端必须可继承）。
// bufSize 是内核缓冲；result 通道是高频的，给小了父进程的写会阻塞在 WriteFile 上。
bool makePipe(PipePair& out, std::size_t bufSize, bool inheritRead, bool inheritWrite);

// 把定时器粒度提到 1ms。
// 为什么要：Windows 默认粒度约 15.6ms，Sleep(1)/wait_for(1ms) 实际会睡 15ms 以上。
// 运控子进程靠短超时轮询两条管道来保证"急停能被立刻看见"，
// 不提高粒度的话急停响应会被抖到十几毫秒，与母工程的老毛病就没区别了。
// （runtime.cpp 里对主进程也做了同样的事，但子进程不走那条路，必须自己来。）
class ScopedTimerResolution {
public:
    ScopedTimerResolution();
    ~ScopedTimerResolution();
    ScopedTimerResolution(const ScopedTimerResolution&)            = delete;
    ScopedTimerResolution& operator=(const ScopedTimerResolution&) = delete;
};

} // namespace yj
