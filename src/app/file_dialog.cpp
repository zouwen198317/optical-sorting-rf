#include "app/file_dialog.h"

#include <algorithm>

#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>   // ShellExecuteW（WIN32_LEAN_AND_MEAN 下 windows.h 不带它）
#include <shlobj.h>
#include <shobjidl.h>   // IFileOpenDialog / FOS_PICKFOLDERS（大个的选目录对话框）

#include <vector>

namespace yj {
namespace filedlg {

namespace {

std::wstring toWide(const std::string& s)
{
    if (s.empty())
        return std::wstring();
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                                        nullptr, 0);
    if (n <= 0)
        return std::wstring();
    std::wstring w(static_cast<size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

std::string toUtf8(const std::wstring& w)
{
    if (w.empty())
        return std::string();
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                                        nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return std::string();
    std::string s(static_cast<size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &s[0], n,
                          nullptr, nullptr);
    return s;
}

// Win32 要的是"显示名 \0 通配 \0 显示名 \0 通配 \0 \0"这么一串。
// 这里逐段拼进 vector<wchar_t>，不经过任何以 NUL 结尾的 C 字符串，
// 所以段与段之间的 NUL 不会被谁截断。
std::vector<wchar_t> buildFilter(const std::vector<Filter>& filters)
{
    std::vector<wchar_t> buf;
    auto append = [&buf](const std::wstring& w) {
        buf.insert(buf.end(), w.begin(), w.end());
        buf.push_back(L'\0');
    };

    if (filters.empty())
    {
        append(L"所有文件 (*.*)");
        append(L"*.*");
    }
    else
    {
        for (const Filter& f : filters)
        {
            append(toWide(f.first));
            append(toWide(f.second));
        }
    }
    // 整串以双 NUL 收尾
    buf.push_back(L'\0');
    if (buf.size() < 2 || buf[buf.size() - 2] != L'\0')
        buf.push_back(L'\0');
    return buf;
}

} // namespace

bool openFile(const std::string& title, const std::vector<Filter>& filters,
              std::string& outPath)
{
    std::vector<wchar_t> filterBuf = buildFilter(filters);
    std::vector<wchar_t> fileBuf(4096, static_cast<wchar_t>(0));

    const std::wstring wtitle = toWide(title);

    OPENFILENAMEW ofn;
    ::ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = nullptr;
    ofn.lpstrFilter = filterBuf.data();
    ofn.lpstrFile   = fileBuf.data();
    ofn.nMaxFile    = static_cast<DWORD>(fileBuf.size());
    ofn.lpstrTitle  = wtitle.empty() ? nullptr : wtitle.c_str();
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;

    if (!::GetOpenFileNameW(&ofn))
        return false;

    outPath = toUtf8(fileBuf.data());
    return !outPath.empty();
}

bool saveFile(const std::string& title, const std::vector<Filter>& filters,
              const std::string& defaultName, std::string& outPath)
{
    // ★ 与 openFile 的唯一区别是 `GetSaveFileNameW` + `OFN_OVERWRITEPROMPT`。
    //   用户 2026-09-14：「导出 csv，应该是能让我**打开文件夹选择保存哪里**的吧？」
    //   —— 原来那个「导出 CSV」直接写死到 exe 旁的 exports/，操作员连存哪都不知道。
    std::vector<wchar_t> filterBuf = buildFilter(filters);
    std::vector<wchar_t> fileBuf(4096, static_cast<wchar_t>(0));
    if (!defaultName.empty())
    {
        const std::wstring wdef = toWide(defaultName);
        const size_t n = (wdef.size() < fileBuf.size() - 1) ? wdef.size() : fileBuf.size() - 1;
        std::copy(wdef.begin(), wdef.begin() + n, fileBuf.begin());
    }

    const std::wstring wtitle = toWide(title);

    OPENFILENAMEW ofn;
    ::ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = nullptr;
    ofn.lpstrFilter = filterBuf.data();
    ofn.lpstrFile   = fileBuf.data();
    ofn.nMaxFile    = static_cast<DWORD>(fileBuf.size());
    ofn.lpstrTitle  = wtitle.empty() ? nullptr : wtitle.c_str();
    // OFN_OVERWRITEPROMPT：选了已存在的文件会问一句，别默默覆盖。
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER | OFN_OVERWRITEPROMPT;

    if (!::GetSaveFileNameW(&ofn))
        return false;   // 用户取消了 —— 不是错误

    outPath = toUtf8(fileBuf.data());
    return !outPath.empty();
}

bool pickFolder(const std::string& title, std::string& outDir)
{
    // ★★ 用 **IFileDialog + FOS_PICKFOLDERS** —— 就是 Vista 以后那个
    //    **大个的、资源管理器样子**的目录选择框：左边导航栏、
    //    上面地址栏，**可以直接把路径粘进去回车直达**。
    //    用户 2026-09-15：「浏览模型文件夹，**要那种大的弹出的**，
    //    我可以直接复制一个路径，直接到那个文件夹的」。
    //    旧的 SHBrowseForFolder 是那种小树框（虽然带 BIF_EDITBOX），体验差一截。
    //
    //    ★ 降级：IFileDialog 拿不到（老系统/COM 起不来）就回到 SHBrowseForFolder，
    //      不会因为换了对话框把"选目录"这件事搞挂。
    const std::wstring wtitle = toWide(title);

    // COM 可能已经被别人初始化成别的模式（RPC_E_CHANGED_MODE）—— 那也能用，不算失败
    const HRESULT hrInit = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool  weInited = SUCCEEDED(hrInit);

    IFileOpenDialog* dlg = nullptr;
    HRESULT hr = ::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&dlg));

    bool done = false;
    if (SUCCEEDED(hr) && dlg != nullptr)
    {
        DWORD opts = 0;
        if (SUCCEEDED(dlg->GetOptions(&opts)))
            dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        if (!wtitle.empty())
            dlg->SetTitle(wtitle.c_str());

        const HRESULT hrShow = dlg->Show(nullptr);

        // ⚠ 取消 和 "Show 失败" **是两回事**，别混：
        //   · 用户点了取消 → 返回 ECANCELLED/hresult of ERROR_CANCELLED
        //     → 这就是"没选"，**直接返回**（绝不能再弹一个降级对话框烦人）
        //   · Show 真的失败（比如 COM 处在别的 apartment 模式）→ **落到下面的降级分支**
        if (hrShow == HRESULT_FROM_WIN32(ERROR_CANCELLED))
        {
            dlg->Release();
            if (weInited) ::CoUninitialize();
            return false;
        }

        if (SUCCEEDED(hrShow))
        {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item)) && item != nullptr)
            {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path != nullptr)
                {
                    outDir = toUtf8(path);
                    ::CoTaskMemFree(path);
                    done = true;
                }
                item->Release();
            }
        }
        // Show 失败 / GetResult 拿不到 → 不在这里返回，继续走降级
        dlg->Release();
    }

    if (weInited)
        ::CoUninitialize();

    if (done && !outDir.empty())
        return true;

    // ---- 降级：老式 SHBrowseForFolder ----
    BROWSEINFOW bi;
    ::ZeroMemory(&bi, sizeof(bi));
    bi.hwndOwner = nullptr;
    bi.lpszTitle = wtitle.empty() ? nullptr : wtitle.c_str();
    bi.ulFlags   = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;

    LPITEMIDLIST idl = ::SHBrowseForFolderW(&bi);
    if (!idl)
        return false;

    wchar_t buf[MAX_PATH];
    ::ZeroMemory(buf, sizeof(buf));
    const bool ok = ::SHGetPathFromIDListW(idl, buf) != FALSE;
    ::CoTaskMemFree(idl);

    if (!ok)
        return false;
    outDir = toUtf8(buf);
    return !outDir.empty();
}

bool revealInExplorer(const std::string& path)
{
    if (path.empty())
        return false;

    const std::wstring w = toWide(path);
    // 指向文件 → /select 选中它；指向目录 → 直接打开
    const DWORD attr = ::GetFileAttributesW(w.c_str());
    const bool isDir = (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);

    HINSTANCE r = nullptr;
    if (isDir)
    {
        r = ::ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    else
    {
        const std::wstring param = L"/select,\"" + w + L"\"";
        r = ::ShellExecuteW(nullptr, L"open", L"explorer.exe", param.c_str(), nullptr,
                            SW_SHOWNORMAL);
    }
    return reinterpret_cast<intptr_t>(r) > 32;
}

std::string dirNameOf(const std::string& path)
{
    const size_t p = path.find_last_of("/\\");
    if (p == std::string::npos)
        return std::string();
    return path.substr(0, p);
}

} // namespace filedlg
} // namespace yj
