// ============ Windows 路径编码：UTF-8 ←→ 系统 ANSI 代码页 ============
//
// ★ 起因（用户 2026-09-15 实测）：
//   「我保存工程，如果工程名是中文，保存的路径的文件夹显示是中文乱码」
//
// ★ 本工程的约定是**内部一律 UTF-8**（ImGui 是 UTF-8；文件对话框也已经用
//   `GetOpenFileNameW / IFileDialog` 再转成 UTF-8，见 `app/file_dialog.cpp:22/35`）。
//   但 Windows 上那些**窄字符文件接口**（`CreateDirectoryA` / `fopen` / `std::ifstream` /
//   tinyxml2 的 `SaveFile` / OpenCV 的 `imread/imwrite`）拿到这串字节后，
//   是按**系统 ANSI 代码页**去解释的 —— 于是：
//     · 系统 ANSI = **GBK**（开发机就是这样）→ 目录名落地成乱码 `榛樿浜у搧`
//     · 系统 ANSI = **UTF-8**（部分系统如此）→ 目录名是对的
//   同一条代码在两台机器上两种现象，就是这么来的。
//
// ★ 修法：**在跨进 OS 的那一步转一次**（本文件），接口本身不动：
//     `sysPath(u8)`     —— 传给窄字符文件接口用
//     `fromSysPath(b)`  —— 把 `FindFirstFileA` 之类拿回来的名字转回 UTF-8 给界面
//   ⚠ **纯 ASCII 路径是恒等变换**（exe 目录、日志那些），所以包上去没有副作用；
//     系统 ANSI 就是 UTF-8 的机器上也是恒等（转一圈回来一模一样）。
//
// ★ `looksLikeLegacyName()` 是给**旧目录名迁移**用的，见那个函数的说明。

#pragma once

#include <string>
#include <vector>
#include <windows.h>

namespace yj {

// UTF-8（内部）→ 系统 ANSI 代码页（窄字符文件接口）。
inline std::string sysPath(const std::string& u8)
{
    if (u8.empty())
        return u8;

    // 纯 ASCII：绝大多数路径都是（还有日志、exe 旁那些），直接原样返回
    bool ascii = true;
    for (unsigned char c : u8)
        if (c >= 0x80) { ascii = false; break; }
    if (ascii)
        return u8;

    // UTF-8 → UTF-16
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), static_cast<int>(u8.size()),
                                        nullptr, 0);
    if (n <= 0)
        return u8;                       // 不是合法 UTF-8 → 原样传（别把调用方的字符串吃掉）
    std::wstring w(static_cast<size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), static_cast<int>(u8.size()), &w[0], n);

    // UTF-16 → ANSI
    const int m = ::WideCharToMultiByte(CP_ACP, 0, w.c_str(), static_cast<int>(w.size()),
                                        nullptr, 0, nullptr, nullptr);
    if (m <= 0)
        return u8;
    std::string out(static_cast<size_t>(m), '\0');
    ::WideCharToMultiByte(CP_ACP, 0, w.c_str(), static_cast<int>(w.size()), &out[0], m,
                          nullptr, nullptr);
    return out;
}

// 反向：窄字符接口给我的名字（ANSI 字节）→ UTF-8（界面要显示的那份）。
inline std::string fromSysPath(const std::string& sys)
{
    if (sys.empty())
        return sys;

    bool ascii = true;
    for (unsigned char c : sys)
        if (c >= 0x80) { ascii = false; break; }
    if (ascii)
        return sys;

    const int n = ::MultiByteToWideChar(CP_ACP, 0, sys.c_str(), static_cast<int>(sys.size()),
                                        nullptr, 0);
    if (n <= 0)
        return sys;
    std::wstring w(static_cast<size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_ACP, 0, sys.c_str(), static_cast<int>(sys.size()), &w[0], n);

    const int m = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                                        nullptr, 0, nullptr, nullptr);
    if (m <= 0)
        return sys;
    std::string out(static_cast<size_t>(m), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &out[0], m,
                          nullptr, nullptr);
    return out;
}

// 这串字节是不是**合法 UTF-8**（且含非 ASCII）。
inline bool isValidUtf8NonAscii(const std::string& s)
{
    bool nonAscii = false;
    for (unsigned char c : s)
        if (c >= 0x80) { nonAscii = true; break; }
    if (!nonAscii)
        return false;
    // MB_ERR_INVALID_CHARS：不合法就返回 0 —— 比手写校验表可靠
    return ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(),
                                 static_cast<int>(s.size()), nullptr, 0) > 0;
}

// ★★ **旧写法写出来的目录名**识别（2026-09-15 一次性迁移用）。
//
//   旧代码是 `CreateDirectoryA(utf8 字节)`：
//     · Windows 把这串字节按 **ANSI 解码** → 盘上真正的名字是"UTF-8 字节被当 ANSI 读"的结果
//       （开发机上就是 `榛樿浜у搧` 这种）；
//     · 再用 `FindFirstFileA` 读回来，拿到的字节**正好还是当初那串 UTF-8**。
//   → 所以判据很简单：**这串字节本身是合法 UTF-8（且含非 ASCII）**，
//     那它就是"被写坏的名字"，而它**按 UTF-8 解出来的就是本意**（`*intendedUtf8`）。
//
//   ⚠ 正确写法的名字（`sysPath` 之后的 GBK 字节）**不是**合法 UTF-8 → 不会误判 ✓
//   ⚠ 在 ANSI=UTF-8 的机器上（测试机），旧目录名**本来就是对的**，
//     这里会返回 true 但 `sysPath(intended) == diskBytes` —— 调用方用"新旧一样就跳过"挡掉 ✓
inline bool looksLikeLegacyName(const std::string& diskBytes, std::string* intendedUtf8)
{
    if (!isValidUtf8NonAscii(diskBytes))
        return false;
    if (intendedUtf8)
        *intendedUtf8 = diskBytes;      // 本意就是它按 UTF-8 解出来的那串
    return true;
}

// ★★ **路径前缀比较**：`path` 是不是 `dir` 里的东西？（2026-09-24）
//
//   起因（img_jiheyj 那边评估产品改名时逐处核出来的）：`<产品目录>` 底下那几个
//   **指针**是靠"前缀比较"认出来的 —— `products/<名字>/jihe/camN.xml` 是不是在这个
//   产品目录底下。但两边来的路不一样：
//     · 产品目录那一串是**代码拼**的：`exeDir_ + "/products/" + 名字` ⇒ **正斜杠**；
//     · 用户用文件对话框挑的那一串是**系统给的**：`C:\…\cam1.xml`
//       ⇒ **反斜杠**（`GetOpenFileNameW` / `IFileDialog` 就是这么返回的）。
//   直接 `compare(0, n, dir)` ⇒ **比不中** ⇒ 改名/复制之后那个指针还指着老目录。
//   ★ 顺带还有两个坑：Windows 路径**不区分大小写**（用户手打 `c:\…`、盘上是 `C:\…`），
//     以及目录串**结尾带不带分隔符**（`…/甲产品` vs `…/甲产品/`）。
//
//   ⇒ 这个函数把三件事一次做对：
//     ① `\` 与 `/` 等价；② ASCII 大小写不敏感；③ 结尾的分隔符可有可无。
//     **但边界必须对齐**：`…/默认产品2` 不能被 `…/默认产品` 命中（下一个字符必须是分隔符）。
//
//   命中时把"`dir` 占掉的字节数"写给 `*prefixLen` —— 调用方用它切尾巴
//   （`path.substr(prefixLen)` 就是相对部分，**含**开头那个分隔符）。
//   ⚠ 字节数按 **`path`** 算（大小写折叠不改变字节数）—— 中文按字节比，不受影响。
//
//   ★ 本工程（imgui_rf）目前**没有几何测量**（RF-DETR 那一路的模型路径是用户自己挑的
//     共享模型目录，不走"产品内的指针"），也就还没有调用点；四个工程同源、
//     口径放同一处，将来接几何（或别的"产品内指针"）时直接用 —— 免得各写一份
//     又各踩一次"分隔符/大小写"的坑。
inline bool pathWithinDir(const std::string& path, const std::string& dir, size_t* prefixLen)
{
    if (prefixLen)
        *prefixLen = 0;
    if (path.empty() || dir.empty())
        return false;
    size_t d = dir.size();
    while (d > 0 && (dir[d - 1] == '/' || dir[d - 1] == '\\'))
        --d;                                  // ③ 目录串结尾的分隔符先去掉
    if (d == 0 || path.size() < d)
        return false;
    for (size_t i = 0; i < d; ++i)
    {
        unsigned char a = static_cast<unsigned char>(path[i]);    // ① + ②
        unsigned char b = static_cast<unsigned char>(dir[i]);
        if (a == '\\') a = '/';
        if (b == '\\') b = '/';
        if (a >= 'a' && a <= 'z') a = static_cast<unsigned char>(a - 'a' + 'A');
        if (b >= 'a' && b <= 'z') b = static_cast<unsigned char>(b - 'a' + 'A');
        if (a != b)
            return false;
    }
    if (path.size() == d)                     // 就是它自己（没有尾巴）
    {
        if (prefixLen)
            *prefixLen = d;
        return true;
    }
    const char sep = path[d];                 // ★ 边界：下一个字符必须是分隔符
    if (sep != '/' && sep != '\\')
        return false;
    if (prefixLen)
        *prefixLen = d;
    return true;
}

} // namespace yj
