#include "core/crash_guard.h"

#include <windows.h>

#include <dbghelp.h>   // ★ 只要**类型**（MINIDUMP_TYPE / MINIDUMP_EXCEPTION_INFORMATION）。
                       //   函数本身用 GetProcAddress 现取 ⇒ 不引入 dbghelp.lib 链接依赖。
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <exception>
#include <string>

namespace yj {

namespace {

constexpr int kPageNameMax = 64;
char          g_page[kPageNameMax] = {0};      // 崩溃处理器只读它（写方只是一个 strncpy）

// 崩溃时要写的文件都在 exe 旁边（和 `ui_perf.log` 同一处）——
// 现场只要把这一目录发回来就行。
void exeDir(wchar_t* out, DWORD cap, const wchar_t* leaf)
{
    wchar_t path[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    // 砍掉文件名，留下目录
    for (int i = static_cast<int>(wcslen(path)) - 1; i >= 0; --i)
    {
        if (path[i] == L'\\' || path[i] == L'/')
        {
            path[i] = L'\0';
            break;
        }
    }
    wcsncpy_s(out, cap, path, _TRUNCATE);
    wcsncat_s(out, cap, L"\\", _TRUNCATE);
    wcsncat_s(out, cap, leaf, _TRUNCATE);
}

// 最原始的写文件：不分配、不加锁、失败也不管（崩溃路径上不能要求任何东西成功）
void rawWrite(const wchar_t* path, const char* text, DWORD len, bool append)
{
    HANDLE h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           append ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return;
    if (append)
        SetFilePointer(h, 0, nullptr, FILE_END);
    DWORD wrote = 0;
    WriteFile(h, text, len, &wrote, nullptr);
    CloseHandle(h);
}

// 把 `ui_perf.log` 的最后 nBytes 拷进致命日志 —— 崩溃前"在干什么"就在里面，
// 而且**不依赖**崩溃时日志有没有被完整 flush。
void appendLogTail(HANDLE h, const wchar_t* logPath, DWORD nBytes)
{
    HANDLE in = CreateFileW(logPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (in == INVALID_HANDLE_VALUE)
        return;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(in, &size) || size.QuadPart <= 0)
    {
        CloseHandle(in);
        return;
    }
    LARGE_INTEGER from{};
    from.QuadPart = (size.QuadPart > static_cast<LONGLONG>(nBytes))
                        ? (size.QuadPart - static_cast<LONGLONG>(nBytes))
                        : 0;
    SetFilePointerEx(in, from, nullptr, FILE_BEGIN);

    char buf[4096];
    DWORD got = 0;
    DWORD total = 0;
    while (total < 64u * 1024u &&
           ReadFile(in, buf, sizeof(buf), &got, nullptr) && got > 0)
    {
        DWORD wrote = 0;
        WriteFile(h, buf, got, &wrote, nullptr);
        total += got;
    }
    CloseHandle(in);
}

// 出错地址属于哪个模块、偏移多少 —— 加壳/换版之后**只看偏移就能对上 pdb**
void describeAddress(void* addr, char* out, size_t cap)
{
    out[0] = '\0';
    if (addr == nullptr)
        return;
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(addr), &mod) ||
        mod == nullptr)
        return;
    wchar_t wpath[MAX_PATH] = {0};
    GetModuleFileNameW(mod, wpath, MAX_PATH);
    const wchar_t* name = wcsrchr(wpath, L'\\');
    name = (name != nullptr) ? name + 1 : wpath;
    const unsigned long long off =
        reinterpret_cast<unsigned long long>(addr) -
        reinterpret_cast<unsigned long long>(mod);
    std::snprintf(out, cap, "%ls+0x%llX", name, off);
}

// 主入口：把能拿到的东西都写下来，再放行给系统
LONG WINAPI onUnhandled(EXCEPTION_POINTERS* ep)
{
    DWORD code = 0;
    void* addr = nullptr;
    if (ep != nullptr && ep->ExceptionRecord != nullptr)
    {
        code = ep->ExceptionRecord->ExceptionCode;
        addr = ep->ExceptionRecord->ExceptionAddress;
    }

    char where[128];
    describeAddress(addr, where, sizeof(where));

    SYSTEMTIME st{};
    GetLocalTime(&st);

    wchar_t fatalPath[MAX_PATH] = {0};
    wchar_t logPath[MAX_PATH] = {0};
    wchar_t dmpPath[MAX_PATH] = {0};
    wchar_t dmpLeaf[MAX_PATH] = {0};
    std::swprintf(dmpLeaf, MAX_PATH, L"crash_%04d%02d%02d_%02d%02d%02d.dmp",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    exeDir(fatalPath, MAX_PATH, L"ui_perf_fatal.log");
    exeDir(logPath, MAX_PATH, L"ui_perf.log");
    exeDir(dmpPath, MAX_PATH, dmpLeaf);

    // ---- 1) 写"人看得懂"的那一份（先写它：dump 有可能失败）----
    HANDLE h = CreateFileW(fatalPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE)
    {
        char head[512];
        const int n = std::snprintf(
            head, sizeof(head),
            "\r\n[致命] %04d-%02d-%02d %02d:%02d:%02d 异常码=0x%08lX 出错地址=%s 页面=%s\r\n"
            "[致命] 正常退出会在 ui_perf.log 里写 5 行 [退出] 1/5..5/5；"
            "这份文件出现 = 进程是被异常带走的。\r\n"
            "[致命] minidump = %ls\r\n"
            "[致命] ---- ui_perf.log 末尾 ----\r\n",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
            static_cast<unsigned long>(code), where,
            (g_page[0] != '\0') ? g_page : "(未知)",
            (GetFileAttributesW(dmpPath) == INVALID_FILE_ATTRIBUTES) ? dmpLeaf : dmpLeaf);
        DWORD wrote = 0;
        if (n > 0)
            WriteFile(h, head, static_cast<DWORD>(n), &wrote, nullptr);
        appendLogTail(h, logPath, 8192);
        CloseHandle(h);
    }

    // ---- 2) 写 minidump（dbghelp 现取，失败也不影响上面那份）----
    HMODULE dbg = LoadLibraryW(L"dbghelp.dll");
    if (dbg != nullptr)
    {
        using FnMiniDump = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                         const PMINIDUMP_EXCEPTION_INFORMATION,
                                         const PMINIDUMP_USER_STREAM_INFORMATION,
                                         const PMINIDUMP_CALLBACK_INFORMATION);
        auto fn = reinterpret_cast<FnMiniDump>(
            reinterpret_cast<void*>(GetProcAddress(dbg, "MiniDumpWriteDump")));
        if (fn != nullptr)
        {
            HANDLE dmp = CreateFileW(dmpPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                     CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (dmp != INVALID_HANDLE_VALUE)
            {
                MINIDUMP_EXCEPTION_INFORMATION info{};
                info.ThreadId          = GetCurrentThreadId();
                info.ExceptionPointers = ep;
                info.ClientPointers    = FALSE;
                fn(GetCurrentProcess(), GetCurrentProcessId(), dmp,
                   static_cast<MINIDUMP_TYPE>(MiniDumpWithDataSegs |
                                              MiniDumpWithHandleData),
                   (ep != nullptr) ? &info : nullptr, nullptr, nullptr);
                CloseHandle(dmp);
            }
        }
    }

    return EXCEPTION_CONTINUE_SEARCH;   // ★ 不吞：系统自己的 WER / LocalDumps 照样能收
}

void onTerminate()
{
    // 未捕获的 C++ 异常 / 纯虚调用等等走到这里：没有 EXCEPTION_POINTERS，
    // 就把"在哪一页 + 日志末尾"留下来。
    char where[] = "(terminate)";
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t fatalPath[MAX_PATH] = {0};
    wchar_t logPath[MAX_PATH] = {0};
    exeDir(fatalPath, MAX_PATH, L"ui_perf_fatal.log");
    exeDir(logPath, MAX_PATH, L"ui_perf.log");

    HANDLE h = CreateFileW(fatalPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE)
    {
        char head[512];
        const int n = std::snprintf(
            head, sizeof(head),
            "\r\n[致命] %04d-%02d-%02d %02d:%02d:%02d std::terminate（未捕获的异常）页面=%s\r\n"
            "[致命] ---- ui_perf.log 末尾 ----\r\n",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
            (g_page[0] != '\0') ? g_page : where);
        DWORD wrote = 0;
        if (n > 0)
            WriteFile(h, head, static_cast<DWORD>(n), &wrote, nullptr);
        appendLogTail(h, logPath, 8192);
        CloseHandle(h);
    }
    abort();
}

} // namespace

void installCrashGuard()
{
    SetUnhandledExceptionFilter(&onUnhandled);
    std::set_terminate(&onTerminate);
}

void setCrashPageName(const char* name)
{
    if (name == nullptr)
    {
        g_page[0] = '\0';
        return;
    }
    // 只拷字符串（崩溃处理器不加锁读；64 字节的 memcpy 不会撕裂到看不出来）
    strncpy_s(g_page, kPageNameMax, name, _TRUNCATE);
}

} // namespace yj
