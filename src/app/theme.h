#pragma once

#include "imgui.h"

namespace yj {
namespace theme {

// 工业视觉深色主题：底色压暗，让画面/检测框跳出来。
// 配色刻意避开饱和色，只保留一个青色作强调色。
inline void apply()
{
    ImGuiStyle& s = ImGui::GetStyle();
    ImGui::StyleColorsDark();

    s.WindowRounding    = 0.0f;
    s.ChildRounding     = 2.0f;
    s.FrameRounding     = 2.0f;
    s.PopupRounding     = 2.0f;
    s.ScrollbarRounding = 2.0f;
    s.GrabRounding      = 2.0f;
    s.TabRounding       = 2.0f;

    s.WindowBorderSize  = 0.0f;
    s.ChildBorderSize   = 1.0f;
    s.FrameBorderSize   = 1.0f;
    s.PopupBorderSize   = 1.0f;

    s.WindowPadding     = ImVec2(10, 10);
    s.FramePadding      = ImVec2(8, 5);
    s.ItemSpacing       = ImVec2(8, 6);
    s.ItemInnerSpacing  = ImVec2(6, 5);
    s.ScrollbarSize     = 13.0f;
    s.GrabMinSize       = 9.0f;

    ImVec4* c = s.Colors;
    const ImVec4 accent      = ImVec4(0.11f, 0.52f, 0.64f, 1.00f);
    const ImVec4 accentHover = ImVec4(0.15f, 0.62f, 0.75f, 1.00f);
    const ImVec4 accentAct   = ImVec4(0.09f, 0.44f, 0.55f, 1.00f);

    c[ImGuiCol_Text]                  = ImVec4(0.88f, 0.90f, 0.92f, 1.00f);
    c[ImGuiCol_TextDisabled]          = ImVec4(0.45f, 0.50f, 0.55f, 1.00f);
    c[ImGuiCol_WindowBg]              = ImVec4(0.070f, 0.082f, 0.094f, 1.00f);
    c[ImGuiCol_ChildBg]               = ImVec4(0.094f, 0.106f, 0.121f, 1.00f);
    c[ImGuiCol_PopupBg]               = ImVec4(0.094f, 0.106f, 0.121f, 0.98f);
    c[ImGuiCol_Border]                = ImVec4(0.180f, 0.204f, 0.227f, 1.00f);
    c[ImGuiCol_BorderShadow]          = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    c[ImGuiCol_FrameBg]               = ImVec4(0.145f, 0.165f, 0.184f, 1.00f);
    c[ImGuiCol_FrameBgHovered]        = ImVec4(0.196f, 0.224f, 0.247f, 1.00f);
    c[ImGuiCol_FrameBgActive]         = ImVec4(0.235f, 0.267f, 0.294f, 1.00f);
    // ★★ 标题栏**必须与窗口底色分得开**（用户 2026-09-13 晚：
    //    「窗口顶部的信息栏也是黑色的，都看不清哪个是窗口边界，怕点错了」）。
    //    原来 TitleBg 和 WindowBg **是同一个颜色**（0.070,0.082,0.094），
    //    于是浮动窗口/独立弹窗的标题栏**看不见**，窗口边界也认不出来。
    //    现在用强调色的暗调：聚焦=青调亮一档，失焦=同色相暗一档（顺带能看出哪个窗口有焦点）。
    //    ⚠ 只有**带标题栏的浮动窗口**用这几个色（主体窗口的导航/内容区是 child，不受影响），
    //      所以改这里不会动到主界面版式。
    c[ImGuiCol_TitleBg]               = ImVec4(0.071f, 0.153f, 0.192f, 1.00f);
    c[ImGuiCol_TitleBgActive]         = ImVec4(0.094f, 0.259f, 0.318f, 1.00f);
    c[ImGuiCol_TitleBgCollapsed]      = ImVec4(0.071f, 0.153f, 0.192f, 1.00f);
    c[ImGuiCol_MenuBarBg]             = ImVec4(0.094f, 0.106f, 0.121f, 1.00f);
    c[ImGuiCol_ScrollbarBg]           = ImVec4(0.070f, 0.082f, 0.094f, 1.00f);
    c[ImGuiCol_ScrollbarGrab]         = ImVec4(0.235f, 0.267f, 0.294f, 1.00f);
    c[ImGuiCol_ScrollbarGrabHovered]  = ImVec4(0.290f, 0.325f, 0.357f, 1.00f);
    c[ImGuiCol_ScrollbarGrabActive]   = accent;
    c[ImGuiCol_CheckMark]             = accent;
    c[ImGuiCol_SliderGrab]            = accent;
    c[ImGuiCol_SliderGrabActive]      = accentHover;
    c[ImGuiCol_Button]                = ImVec4(0.180f, 0.204f, 0.227f, 1.00f);
    c[ImGuiCol_ButtonHovered]         = ImVec4(0.235f, 0.267f, 0.294f, 1.00f);
    c[ImGuiCol_ButtonActive]          = accentAct;
    c[ImGuiCol_Header]                = ImVec4(0.180f, 0.204f, 0.227f, 1.00f);
    c[ImGuiCol_HeaderHovered]         = ImVec4(0.235f, 0.267f, 0.294f, 1.00f);
    c[ImGuiCol_HeaderActive]          = accentAct;
    c[ImGuiCol_Separator]             = ImVec4(0.180f, 0.204f, 0.227f, 1.00f);
    c[ImGuiCol_SeparatorHovered]      = accent;
    c[ImGuiCol_SeparatorActive]       = accentHover;
    c[ImGuiCol_ResizeGrip]            = ImVec4(0.235f, 0.267f, 0.294f, 1.00f);
    c[ImGuiCol_ResizeGripHovered]     = accent;
    c[ImGuiCol_ResizeGripActive]      = accentHover;
    c[ImGuiCol_Tab]                   = ImVec4(0.121f, 0.137f, 0.153f, 1.00f);
    c[ImGuiCol_TabHovered]            = ImVec4(0.196f, 0.224f, 0.247f, 1.00f);
    c[ImGuiCol_TabSelected]           = ImVec4(0.176f, 0.216f, 0.235f, 1.00f);
    c[ImGuiCol_TabSelectedOverline]   = accent;
    c[ImGuiCol_TabDimmed]             = ImVec4(0.098f, 0.110f, 0.125f, 1.00f);
    c[ImGuiCol_TabDimmedSelected]     = ImVec4(0.145f, 0.165f, 0.184f, 1.00f);
    c[ImGuiCol_PlotLines]             = ImVec4(0.60f, 0.68f, 0.74f, 1.00f);
    c[ImGuiCol_PlotLinesHovered]      = accentHover;
    c[ImGuiCol_PlotHistogram]         = accent;
    c[ImGuiCol_PlotHistogramHovered]  = accentHover;
    c[ImGuiCol_TableHeaderBg]         = ImVec4(0.121f, 0.137f, 0.153f, 1.00f);
    c[ImGuiCol_TableBorderStrong]     = ImVec4(0.180f, 0.204f, 0.227f, 1.00f);
    c[ImGuiCol_TableBorderLight]      = ImVec4(0.145f, 0.165f, 0.184f, 1.00f);
    c[ImGuiCol_TableRowBg]            = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    c[ImGuiCol_TableRowBgAlt]         = ImVec4(1.00f, 1.00f, 1.00f, 0.020f);
    c[ImGuiCol_TextSelectedBg]        = ImVec4(accent.x, accent.y, accent.z, 0.35f);
    c[ImGuiCol_NavCursor]             = accent;
    c[ImGuiCol_ModalWindowDimBg]      = ImVec4(0.04f, 0.05f, 0.06f, 0.75f);
}

// 语义色：统计页/状态条按状态取色（与强调色分开，不占 accent）
inline ImVec4 okColor()      { return ImVec4(0.24f, 0.72f, 0.44f, 1.0f); }
inline ImVec4 ngColor()      { return ImVec4(0.86f, 0.32f, 0.28f, 1.0f); }
inline ImVec4 warnColor()    { return ImVec4(0.85f, 0.63f, 0.24f, 1.0f); }
inline ImVec4 idleColor()    { return ImVec4(0.45f, 0.50f, 0.55f, 1.0f); }

} // namespace theme
} // namespace yj
