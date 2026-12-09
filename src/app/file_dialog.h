#pragma once

#include <string>
#include <utility>
#include <vector>

namespace yj {

// 原生文件/文件夹交互。
//
// 刻意用 Win32 原生对话框，不引第三方 ImGui 文件对话框库：
//   · 少一个依赖，少一处版本兼容风险
//   · 现场要的就是 Windows 原生那种（能记住上次目录、能粘路径、支持网络路径）
// 代价是只能在 Windows 上用 —— 本工程本来就只有 Windows。
namespace filedlg {

// 文件类型过滤器：{显示名, 通配}。
//
// ⚠ 为什么不用 Win32 那种"双零分隔的 const char*"：
//   那个格式**靠内嵌 NUL 分隔**，而 C 字符串字面量一旦内嵌 \0，
//   任何按 const char* 收的地方（包括 std::string 构造）都会在第一个 NUL 截断，
//   实测还会把 MSVC 的词法器搞出 C2001。用显式的 pair 列表，这些都绕开了。
using Filter = std::pair<std::string, std::string>;   // {"模型文件", "*.trt;*.onnx"}

// 「打开文件」。filters 为空时给一个"所有文件 (*.*)"。返回 false 表示用户取消。
// 路径是 UTF-8。
bool openFile(const std::string& title,
              const std::vector<Filter>& filters,
              std::string& outPath);

// 「选择文件夹」。返回 false 表示取消。路径是 UTF-8。
// 「另存为」——带文件名输入框、能选目录、选已存在的文件会问一句覆盖。
// ★ 用户 2026-09-14：「导出 csv，应该是能让我**打开文件夹选择保存哪里**的吧？」
//   返回 false = 用户取消（不是错误，调用方别报错）。
bool saveFile(const std::string& title, const std::vector<Filter>& filters,
              const std::string& defaultName, std::string& outPath);

bool pickFolder(const std::string& title, std::string& outDir);

// 在资源管理器里定位到某个文件/文件夹（选中它）。
// path 指向文件时定位到该文件；指向目录时打开该目录。
bool revealInExplorer(const std::string& path);

// 取某个路径所在的目录（纯字符串处理，不碰文件系统）
std::string dirNameOf(const std::string& path);

} // namespace filedlg
} // namespace yj
