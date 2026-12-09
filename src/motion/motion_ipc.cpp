#include "motion/motion_ipc.h"

#include <mmsystem.h>

#include <algorithm>
#include <utility>

namespace yj {

PipeStream::PipeStream(PipeStream&& o) noexcept
    : h_(o.h_), buf_(std::move(o.buf_)), peerClosed_(o.peerClosed_)
{
    o.h_ = nullptr;
    o.peerClosed_ = false;
}

PipeStream& PipeStream::operator=(PipeStream&& o) noexcept
{
    if (this != &o)
    {
        close();
        h_ = o.h_;
        buf_ = std::move(o.buf_);
        peerClosed_ = o.peerClosed_;
        o.h_ = nullptr;
        o.peerClosed_ = false;
    }
    return *this;
}

void PipeStream::close()
{
    if (h_ != nullptr && h_ != INVALID_HANDLE_VALUE)
        ::CloseHandle(h_);
    h_ = nullptr;
}

bool PipeStream::writeBytes(const void* p, std::size_t n)
{
    if (!valid())
        return false;
    const char* c = static_cast<const char*>(p);
    while (n > 0)
    {
        DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(n, 1u << 20));
        DWORD wrote = 0;
        if (!::WriteFile(h_, c, chunk, &wrote, nullptr) || wrote == 0)
            return false;
        c += wrote;
        n -= wrote;
    }
    return true;
}

bool PipeStream::writeLine(const std::string& utf8Line)
{
    if (!writeBytes(utf8Line.data(), utf8Line.size()))
        return false;
    const char nl = '\n';
    return writeBytes(&nl, 1);
}

bool PipeStream::readLine(std::string& out, unsigned timeoutMs)
{
    out.clear();
    if (!valid() || peerClosed_)
        return false;

    const DWORD deadline = ::GetTickCount() + timeoutMs;

    for (;;)
    {
        // 1) 缓冲区里已经有一整行了 → 直接切出来
        const size_t nl = buf_.find('\n');
        if (nl != std::string::npos)
        {
            out.assign(buf_, 0, nl);
            buf_.erase(0, nl + 1);
            if (!out.empty() && out.back() == '\r')
                out.pop_back();
            return true;
        }

        // 2) 没有整行，看内核缓冲里有没有新字节
        DWORD avail = 0;
        if (!::PeekNamedPipe(h_, nullptr, 0, nullptr, &avail, nullptr))
        {
            peerClosed_ = true;
            return false;
        }
        if (avail > 0)
        {
            char tmp[4096];
            DWORD got = 0;
            const DWORD want = static_cast<DWORD>(std::min<std::size_t>(avail, sizeof(tmp)));
            if (!::ReadFile(h_, tmp, want, &got, nullptr) || got == 0)
            {
                peerClosed_ = true;
                return false;
            }
            buf_.append(tmp, got);
            continue;   // 不睡，立刻回到第 1 步 —— 一批报文一次读完
        }

        // 3) 真的没数据了 → 短睡一下再来。
        //
        // 为什么不用 WaitForSingleObject 等内核通知：
        //   同步（非重叠）管道句柄的"置信号"语义并不可靠 —— 实测上它会立刻返回
        //   WAIT_OBJECT_0，此时 Peek 明明说没字节。要是把这种情况当成"对端关了"，
        //   父进程会在握手时就把子进程判死，子进程也会立刻退出，
        //   表现就是"ping 永远没回执"。所以这里只认 PeekNamedPipe 失败
        //   （写端关了 → ERROR_BROKEN_PIPE）这一种关闭信号。
        if (timeoutMs == 0)
            return false;
        // 用有符号差值比较，跨 GetTickCount 的 49.7 天回绕也不会误判
        if (static_cast<long>(::GetTickCount() - deadline) >= 0)
            return false;
        ::Sleep(1);   // 进程内已把定时器粒度提到 1ms（ScopedTimerResolution）
    }
}

bool makePipe(PipePair& out, std::size_t bufSize, bool inheritRead, bool inheritWrite)
{
    SECURITY_ATTRIBUTES saRead {};
    saRead.nLength        = sizeof(saRead);
    saRead.lpSecurityDescriptor = nullptr;
    saRead.bInheritHandle = inheritRead ? TRUE : FALSE;

    SECURITY_ATTRIBUTES saWrite {};
    saWrite.nLength        = sizeof(saWrite);
    saWrite.lpSecurityDescriptor = nullptr;
    saWrite.bInheritHandle = inheritWrite ? TRUE : FALSE;

    HANDLE r = nullptr;
    HANDLE w = nullptr;
    if (!::CreatePipe(&r, &w, &saRead, static_cast<DWORD>(bufSize)))
        return false;

    // CreatePipe 只吃一个 SECURITY_ATTRIBUTES 来决定两端，这里手工把写端改成需要的可继承性。
    if (!::SetHandleInformation(w, HANDLE_FLAG_INHERIT, inheritWrite ? HANDLE_FLAG_INHERIT : 0))
    {
        ::CloseHandle(r);
        ::CloseHandle(w);
        return false;
    }

    out.readEnd  = PipeStream(r);
    out.writeEnd = PipeStream(w);
    return true;
}

ScopedTimerResolution::ScopedTimerResolution()
{
    ::timeBeginPeriod(1);
}

ScopedTimerResolution::~ScopedTimerResolution()
{
    ::timeEndPeriod(1);
}

} // namespace yj
