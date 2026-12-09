#pragma once

#include "core/win_path.h"   // 窄字符文件接口要过 sysPath()
#include "core/common.h"     // yj::wallStamp()（日志时间戳）

#include <cstdio>
#include <string>

#include <windows.h>

#include "imgui.h"
#include "app/app.h"
#include "app/theme.h"

namespace yj {
namespace ui {

// ============================ 慢帧记录器 ============================
// 为什么要有它：2026-09-12 相机设置页"卡"，我连着猜错两次 ——
//   先以为是枚举每帧调（改了）、又以为是 3 秒定时枚举（也改了），用户说还是卡。
//   猜是没用的：界面卡 = 某一帧里某一段耗时长，**量出来**才知道是哪一段。
//
// 用法：在自己怀疑的段落开头放 `ui::SlowGuard sg("相机分配表");` ——
//   该段超过阈值就写一行到 exe 旁的 `ui_perf.log`（带毫秒数）。
//   平时零开销（只读一次 ImGui::GetTime）。
namespace perf {

inline std::FILE* file()
{
    static std::FILE* f = []() -> std::FILE* {
        char p[MAX_PATH * 2] = {};
        ::GetModuleFileNameA(nullptr, p, static_cast<DWORD>(sizeof(p)));
        std::string s(p);
        const size_t sl = s.find_last_of("\\/");
        if (sl != std::string::npos) s = s.substr(0, sl);
        s += "/ui_perf.log";
        return std::fopen(sysPath(s).c_str(), "a");
    }();
    return f;
}

// 记一行没有任何耗时含义的备注（比如"切到页面: 相机设置"）。
// ★ 关键用法：**在绘制之前**记 —— 万一某页里卡死不返回，
//   RAII 析构永远不执行（所以 SlowGuard 不会留痕），
//   但这一行已经落盘了，日志最后一条就指出挂在哪一页。
inline void note(const char* text)
{
    std::FILE* f = file();
    if (f == nullptr) return;
    // ★ 2026-10-20：`[  ----  ]` 占位符换成真时间戳（用户要求「要知道什么时候」）。
    std::fprintf(f, "[%s] %s\n", yj::wallStamp(), text);
    std::fflush(f);
}

// 开机清空一次 —— 否则这个日志会无限长下去（每进一次页面记几行）。
// 只保留**本次运行**的记录，排查时不用翻很久以前的。
inline void reset()
{
    char p[MAX_PATH * 2] = {};
    ::GetModuleFileNameA(nullptr, p, static_cast<DWORD>(sizeof(p)));
    std::string s(p);
    const size_t sl = s.find_last_of("\\/");
    if (sl != std::string::npos) s = s.substr(0, sl);
    s += "/ui_perf.log";
    std::FILE* f = std::fopen(sysPath(s).c_str(), "w");   // w = 截断
    if (f) std::fclose(f);
}

// 记一步的耗时（从上一次 step 到这次）。开机白屏排查用：
// 白屏 = 第一帧还没画出来，SlowGuard / 整帧计时**都没用**（它们从帧开始才计）。
// 所以要按"步"记，看白屏那几秒到底花在哪一步。
inline void step(const char* what)
{
    static double last = -1.0;
    const double now = static_cast<double>(::GetTickCount64());
    if (last < 0.0) last = now;
    char buf[192];
    std::snprintf(buf, sizeof(buf), "[启动] %-34s 上一步耗时 %6.0f ms", what, now - last);
    last = now;
    note(buf);
}

inline void log(const char* what, double ms)
{
    std::FILE* f = file();
    if (f == nullptr) return;
    std::fprintf(f, "[%s] [%7.1f ms] %s\n", yj::wallStamp(), ms, what);
    std::fflush(f);
}

} // namespace perf

struct SlowGuard {
    const char* what;
    double      t0;
    explicit SlowGuard(const char* w) : what(w), t0(ImGui::GetTime()) {}
    ~SlowGuard()
    {
        const double ms = (ImGui::GetTime() - t0) * 1000.0;
        if (ms >= 50.0)          // 50ms 已经明显掉帧了；低于这个不值得记
            perf::log(what, ms);
    }
};

// 页面标题（每个页面顶部一致）：大字号 + 一行说明
//
// ⚠ 这里**必须容忍没有 App**：运控的满功能独立窗口跑在**宿主进程**里，
//   那个进程里从来没有 App 对象（`App::instance()` 返回 nullptr）。
//   少了判空，窗口建出来、uiMode 也报对了，**第一次渲染就整个进程没了** ——
//   症状是"窗口一闪、宿主消失、命令没人应"，极难查。
inline void pageTitle(const char* text, const char* subtitle = nullptr)
{
    App* app = App::instance();
    ImFont* title = app ? app->fontTitle() : nullptr;

    if (title)
        ImGui::PushFont(title);
    ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    if (title)
        ImGui::PopFont();

    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    if (subtitle)
        ImGui::TextUnformatted(subtitle);
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 6));
}

// 分区小标题
// ★ 各设置页顶部那条「保存参数」。
//   为什么做成公共的：相机/算法/运控三页都要有，各写一份措辞迟早不一致；
//   而且用户明确提过「每个页我设置好后，起码有个保存参数的按钮吧，都不知道在哪里」。
//   what = 这一页保存的是哪一类（写进提示里，让人知道存的是什么）。
//
// ★ 用页内草稿的页面，要在 `Page::onBeforeSaveConfig` 里把草稿回写 Runtime ——
//   存盘前 App 会调它。见 page.h 的说明（运控页是第一个用户）。
inline void saveBar(const char* what, int part)
{
    App* app = App::instance();
    if (app == nullptr)
        return;   // 宿主进程里没有 App（见 pageTitle 的说明），不画

    ImGui::PushStyleColor(ImGuiCol_Button, theme::okColor());
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.28f, 0.80f, 0.50f, 1.0f));
    if (ImGui::Button("保存参数", ImVec2(130, 36)))
        app->savePageConfigAndReport(part, what);
    ImGui::PopStyleColor(2);

    ImGui::SameLine();
    ImGui::TextDisabled("把本页的%s存成产品目录下的独立 xml", what);
}

// ============================ 卡片与分栏 ============================
//
// ★ 为什么要有这两个：各页原来都是手写
//     BeginChild(id, size, ImGuiChildFlags_Borders) … EndChild()，
//   而「两栏各占一半」的宽度算法**同一个文件里能写出三种**——
//   运控页 `(avail - ItemSpacing) * 0.5f`、另两处 `avail * 0.5f - 8.0f`，
//   结果就是同一页上两栏的宽度对不齐（用户 2026-09-13：「布局很乱，空间很浪费」）。
//   统一到这里，以后想调间距只改一处。
//
//   「半宽」要拿 **GetContentRegionAvail()** 现算，不能缓存 ——
//   窗口大小、导航宽度、滚动条都会影响它。
inline float halfWidth()
{
    return (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
}

inline void section(const char* text)
{
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 2));
}

// 开一张卡片。**必须**与 endCard() 配对。
// title 传 nullptr 就不画标题（有些卡片内容自带标题）。
//
// ★★ **size.y == 0 在这里约定为"高度自适应内容"** —— 与 ImGui 原生语义**相反**。
//   原生 `BeginChild(size)` 里 0 的含义是"**占满剩余空间**"，于是
//   `beginCard(id, ImVec2(0, 0))` 会把卡片拉到整屏高、底下拖出一大片空白，
//   后面所有卡片被顶到屏幕外（用户 2026-09-13 报的「占据空间…一片空的底部」）。
//   要"占满剩余"就显式传一个具体高度；要"贴内容"就传 0。
//
// ⚠⚠ **必须用 `AutoResizeY`，不能用 `AlwaysAutoResize`。**
//   这是 2026-09-13 实际踩过的坑：`ImGuiChildFlags_AlwaysAutoResize` 的语义是
//   "**配合** AutoResizeX/AutoResizeY 使用，即使子窗口隐藏也测量" ——
//   它**自己并不启用自适应**。只加它等于什么都没加，卡片照样撑满整屏。
//   管高度的是 `AutoResizeY`。
//   ⚠ 只加 Y 不加 X：两者同时加按 ImGui 文档的说法会"让滚动区域失去意义"
//     （AutoResizeX 会把宽度也压成内容宽，卡片就窄成一条了）。
inline void beginCard(const char* id, const ImVec2& size, const char* title = nullptr)
{
    ImGuiChildFlags flags = ImGuiChildFlags_Borders;
    if (size.y == 0.0f)
        flags |= ImGuiChildFlags_AutoResizeY;   // ★ 高度贴内容（X 仍占满剩余宽度）
    ImGui::BeginChild(id, size, flags);
    if (title != nullptr && *title != '\0')
        section(title);
}

inline void endCard() { ImGui::EndChild(); }

// 指标卡：一个大数字 + 标签。用于良率/不良率/计数。
// `fontScale` 是给"总计"那种要**更大一号**的场合用的（默认 1.45 是普通指标卡）。
inline void statTile(const char* label, const char* value, ImVec4 color,
                     const ImVec2& size = ImVec2(150, 62), float fontScale = 1.45f)
{
    ImGui::BeginChild(label, size, ImGuiChildFlags_Borders);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextUnformatted(label);
    ImGui::PopStyleColor();
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::SetWindowFontScale(fontScale);
    ImGui::TextUnformatted(value);
    ImGui::SetWindowFontScale(1.0f);
    ImGui::PopStyleColor();
    ImGui::EndChild();
}

// ============ ★★ 数字输入框：**没有加减号** + **边打边生效** ============
//
// 用户 2026-09-13：「输入框那些加或减号去掉，我需要的是直接输入的，
//   刚才试过，直接输入怎么没有效，要点 加号 或减号才有用？」
//
// 这是**两个**独立的问题，一次解决：
//
// ① **加减号去不掉，是因为用的是 `ImGui::InputInt`** ——
//    它内部固定传了步进值，`imgui_widgets.cpp` 里
//    `const bool has_step_buttons = (p_step != NULL);` → 只有 p_step 为空才是纯输入框。
//    所以改用 `InputScalar(..., p_step = nullptr, p_step_fast = nullptr)`。
//
// ② **"直接输入没效"是 imgui 1.92.9 的**行为变更**（不是我们用错）：
//    `imgui.h:1306` 原文 ——
//      「Since 1.92.9 (July 2026), ImGuiItemFlags_LiveEditOnInputScalar is OFF by default.
//         In prior version it was ON for everything.」
//    关掉之后，值**只在"失去激活"时才写回**（回车 / 点到别处 / Tab 走），
//    敲键盘的当下数据是**不动的** —— 看着就像"没生效"。
//    而加减号走的是另一条路（`DataTypeApplyOp` 直接改值），所以"按加减号才灵"。
//    ★ 本工程正好把 imgui 从 1.91.8 升到 1.92.9b（提交 370b07f）→
//      **症状是升级之后才出现的**，不是谁写错了。
//    → 用 `ImGui::PushItemFlag(ImGuiItemFlags_LiveEditOnInputScalar, true)`
//      打开（`PushItemFlag` 是**公开 API**，见 imgui.h:546），恢复边打边生效。
//
// ⚠ 这几个包装器只包**数字**。文本输入不在这里 ——
//   2026-09-15 起文本也按同一口径处理了（`LiveEditOnInputText`），
//   位置在 `App::draw()` 整帧那一次 `PushItemFlag(ImGuiItemFlags_LiveEditOnInput, true)`
//   （理由与验证写在那一处：不这么做的话，"打了名字直接点按钮"会读到旧文本）。
//   ★ 所以：**不要**在这里再给文本加包装器，别搞出两套口径。
inline bool inputInt(const char* label, int* v, float width = 0.0f)
{
    ImGui::PushItemFlag(ImGuiItemFlags_LiveEditOnInputScalar, true);
    if (width > 0.0f)
        ImGui::SetNextItemWidth(width);
    const bool changed = ImGui::InputScalar(label, ImGuiDataType_S32, v,
                                            nullptr, nullptr, "%d");
    ImGui::PopItemFlag();
    return changed;
}

inline bool inputLong(const char* label, long* v, float width = 0.0f)
{
    ImGui::PushItemFlag(ImGuiItemFlags_LiveEditOnInputScalar, true);
    if (width > 0.0f)
        ImGui::SetNextItemWidth(width);
    const bool changed = ImGui::InputScalar(label, ImGuiDataType_S32, v,
                                            nullptr, nullptr, "%ld");
    ImGui::PopItemFlag();
    return changed;
}

// 浮点：`fmt` 决定小数位（"%.1f" / "%.0f" …）。同样没有加减号、边打边生效。
inline bool inputDouble(const char* label, double* v, const char* fmt = "%.3f",
                        float width = 0.0f)
{
    ImGui::PushItemFlag(ImGuiItemFlags_LiveEditOnInputScalar, true);
    if (width > 0.0f)
        ImGui::SetNextItemWidth(width);
    const bool changed = ImGui::InputScalar(label, ImGuiDataType_Double, v,
                                            nullptr, nullptr, fmt);
    ImGui::PopItemFlag();
    return changed;
}

inline bool inputFloat(const char* label, float* v, const char* fmt = "%.3f",
                       float width = 0.0f)
{
    ImGui::PushItemFlag(ImGuiItemFlags_LiveEditOnInputScalar, true);
    if (width > 0.0f)
        ImGui::SetNextItemWidth(width);
    const bool changed = ImGui::InputScalar(label, ImGuiDataType_Float, v,
                                            nullptr, nullptr, fmt);
    ImGui::PopItemFlag();
    return changed;
}

} // namespace ui
} // namespace yj
