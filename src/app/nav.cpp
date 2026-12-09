#include "app/nav.h"

#include "app/app.h"
#include "app/theme.h"

namespace yj {
namespace nav {

namespace {
constexpr float kItemHeight = 50.0f;   // 用户反馈原来的导航项太小
constexpr float kItemGap    = 4.0f;
constexpr float kBrandGap   = 10.0f;
}

void draw(App& app, float width)
{
    ImGui::BeginChild("##yj_nav", ImVec2(width, 0), ImGuiChildFlags_Borders);

    // ---- 品牌区 ----
    {
        ImGui::Dummy(ImVec2(0, kBrandGap));
        ImGui::PushFont(app.fontTitle());
        ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
        ImGui::TextUnformatted("元井");
        ImGui::SameLine(0, 0);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.90f, 0.92f, 0.94f, 1.0f));
        ImGui::TextUnformatted("AI");
        ImGui::PopStyleColor();
        ImGui::PopStyleColor();
        ImGui::PopFont();

        ImGui::PushFont(app.fontNav());
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.82f, 0.86f, 0.90f, 1.0f));
        ImGui::TextUnformatted("光学筛选机");
        ImGui::PopStyleColor();
        ImGui::PopFont();

        ImGui::Dummy(ImVec2(0, 8));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, 8));
    }

    // ---- 导航项 ----
    const float itemWidth = width - ImGui::GetStyle().WindowPadding.x * 2.0f;
    ImGui::PushFont(app.fontNav());
    for (int i = 0; i < app.pageCount(); ++i)
    {
        Page* p = app.pageAt(i);
        // ★ 高亮 = **"这一页现在看得见"**（2026-09-13 晚改）：
        //   运行画面常驻内容区 → 恒亮；其余页 → 它的弹窗开着才亮。
        //   原来是 `i == currentPage()`（"当前页"），而内容区现在固定是运行画面，
        //   那个语义已经不成立了。
        const bool active = (i == app.contentPageIndex()) || app.isPageDetached(i);

        // 选中项左侧加一条强调色竖条，比只换底色更容易一眼看到
        const ImVec2 itemPos = ImGui::GetCursorScreenPos();
        if (active)
        {
            ImGui::GetWindowDrawList()->AddRectFilled(
                ImVec2(itemPos.x - 4, itemPos.y + 6),
                ImVec2(itemPos.x - 1, itemPos.y + kItemHeight - 6),
                ImGui::GetColorU32(theme::okColor()));
        }

        if (active)
        {
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyle().Colors[ImGuiCol_HeaderActive]);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
        }
        else
        {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.11f, 0.13f, 0.15f, 1.0f));
        }

        if (ImGui::Button(p->title(), ImVec2(itemWidth, kItemHeight)))
            app.switchPage(i);

        // ★★ 右键菜单：「在新窗口中打开 / 关闭」——用户 2026-09-13 第 4 条：
        //   「我要看着运控页，看着画面调试，你这个架构，我看不了」
        //   「或者运行页右键菜单有打开某窗口？」
        //
        //   打开之后这一页会变成一个**真正的独立 OS 窗口**（可拖到第二个显示器），
        //   内容与主窗口**同一份数据、天然同步** —— 所以可以一边看运控一边看画面。
        //   机制是 imgui docking 分支的**多视口**（见 app.cpp 的 ViewportsEnable）。
        const bool detached = app.isPageDetached(i);
        if (ImGui::BeginPopupContextItem(("##navctx" + std::to_string(i)).c_str()))
        {
            if (detached)
            {
                if (ImGui::MenuItem("收回主窗口"))
                    app.setPageDetached(i, false);
            }
            else
            {
                if (ImGui::MenuItem("在新窗口中打开"))
                    app.setPageDetached(i, true);
            }
            ImGui::Separator();
            ImGui::TextDisabled(detached ? "（当前已独立显示）" : "（右键可开独立窗口）");
            ImGui::EndPopup();
        }

        ImGui::PopStyleColor(active ? 2 : 1);
        ImGui::Dummy(ImVec2(0, kItemGap));
    }
    ImGui::PopFont();

    ImGui::EndChild();
}

} // namespace nav
} // namespace yj
