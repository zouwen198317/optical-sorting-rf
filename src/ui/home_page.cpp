#include "ui/home_page.h"

#include <cstdio>

#include "app/app.h"
#include "app/theme.h"
#include "core/alarm.h"
#include "core/runtime.h"
#include "ui/ui_common.h"

namespace yj {

void HomePage::draw()
{
    ui::pageTitle("主页", "产线总览与运行控制");

    drawProjectBar();
    ImGui::Dummy(ImVec2(0, 6));
    drawControlBar();
    ImGui::Dummy(ImVec2(0, 8));
    drawOverview();
    ImGui::Dummy(ImVec2(0, 8));
    drawAlarms();

}

void HomePage::drawProjectBar()
{
    ui::section("当前项目");

    ImGui::SetNextItemWidth(280.0f);
    if (ImGui::BeginCombo("##project",
                          projects_.empty() ? "(无项目)" : projects_[static_cast<size_t>(currentProject_)].c_str()))
    {
        for (int i = 0; i < static_cast<int>(projects_.size()); ++i)
        {
            const bool sel = (i == currentProject_);
            if (ImGui::Selectable(projects_[static_cast<size_t>(i)].c_str(), sel))
                currentProject_ = i;
            if (sel)
                ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    ImGui::SameLine();
    if (ImGui::Button("选项项目…", ImVec2(110, 0)))
        App::instance()->switchPageById("product");

    ImGui::SameLine();
    ImGui::Checkbox("开机默认打开此项目", &bootOpenLast_);
}

void HomePage::drawControlBar()
{
    ui::section("运行控制");

    Runtime& rt = Runtime::get();
    const Runtime::Snap s = rt.snapshot();

    // 用户反馈按钮太小，放大到一眼能点
    const ImVec2 big(190, 66);
    const bool alarm = g_alarms.active();

    // ★ 就绪 = 相机打开 + 模型载入 + 板卡打开（「默认加载工程」做的那三件事）。
    //   「开始」只有在就绪之后才可点 —— 用户 2026-09-12：
    //   「如果某些失败你要状态栏提示，点击开始，也应该不能点击」。
    const bool ready = rt.prepared();

    // ---- 就绪状态 / 失败原因（失败必须看得见，不能只一闪而过）----
    {
        const std::string camErr = rt.lastCameraError();
        if (!ready && !s.running)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
            ImGui::TextUnformatted("● 未就绪 —— 点「默认加载工程」把相机 / 模型 / 运控卡加载起来");
            ImGui::PopStyleColor();
        }
        else if (ready)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
            ImGui::TextUnformatted("● 已就绪");
            ImGui::PopStyleColor();
        }
        if (!camErr.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
            ImGui::TextWrapped("相机：%s", camErr.c_str());
            ImGui::PopStyleColor();
        }
    }

    ImGui::Dummy(ImVec2(0, 6));

    // ---- ★ 初始化：一个勾 + 一个按钮（用户 2026-09-12）----
    //   「默认加载工程不能手工点，是**打勾**，意思是软件自己加载好和初始化好所有东西，
    //     就等点击开始按钮；要加的是**手动初始化按钮** —— 打开软件没有初始化，
    //     那点击就全部初始化好，包括相机打开、算法模型加载好、参数加载、
    //     运控打开设置好，等等」。
    {
        bool autoInit = rt.autoInitOnStart();
        if (ImGui::Checkbox("开机自动初始化", &autoInit))
        {
            rt.setAutoInitOnStart(autoInit);
            // ★ 改了就**立即存**（软件级 app.xml）。
            //   原来只改内存：用户不点任何页的「保存参数」就根本没落盘，
            //   重开软件打勾就没了 —— 用户 2026-09-12 反馈的正是这个。
            App::instance()->saveAppSettings();
            App::instance()->setStatus(autoInit
                ? "已勾选：下次打开软件会自动初始化（相机/模型/参数/运控）"
                : "已取消：下次打开软件不自动初始化，需要手点「初始化」");
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("勾上之后，软件一打开就自己把相机、模型、参数、运控全部加载好，\n"
                              "然后只等按「开始」。");
        ImGui::SameLine();
        ImGui::TextDisabled("（软件打开时自动做一次「初始化」）");

        ImGui::Dummy(ImVec2(0, 4));

        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.30f, 0.46f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.40f, 0.60f, 1.0f));
        if (ImGui::Button("初始化", big))
        {
            // 顺序见 Runtime::initializeAll 的说明：
            //   真机相机打开 → 运控子进程握手 → 载模型 + 开板卡 → 下发参数
            std::string note;
            rt.initializeAll(&note);
            const std::string msg = "初始化：" + note;
            App::instance()->setStatus(msg);
            sayInitResult_ = msg;
        }
        ImGui::PopStyleColor(2);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("相机打开 + 模型载入 + 运控卡连上并打开 + 参数下发。\n"
                              "初始化好之后「开始」才点得动。");

        if (!sayInitResult_.empty())
        {
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
            ImGui::TextWrapped("%s", sayInitResult_.c_str());
            ImGui::PopStyleColor();
        }
    }
    ImGui::Dummy(ImVec2(0, 6));

    // 开始
    ImGui::BeginDisabled(s.running || !ready);
    ImGui::PushStyleColor(ImGuiCol_Button, theme::okColor());
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.28f, 0.80f, 0.50f, 1.0f));
    if (ImGui::Button("开 始", big))
    {
        rt.startRun();
        App::instance()->setStatus("运行中");
    }
    ImGui::PopStyleColor(2);
    ImGui::EndDisabled();
    if (!ready && !s.running && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("还没就绪，不能开始 —— 先点左边的「默认加载工程」。");

    ImGui::SameLine();

    // 停止
    ImGui::BeginDisabled(!s.running);
    ImGui::PushStyleColor(ImGuiCol_Button, theme::ngColor());
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.92f, 0.38f, 0.34f, 1.0f));
    if (ImGui::Button("停 止", big))
    {
        rt.stopRun();
        App::instance()->setStatus("已停止");
    }
    ImGui::PopStyleColor(2);
    ImGui::EndDisabled();

    ImGui::SameLine();

    // 清报警
    ImGui::BeginDisabled(!alarm);
    ImGui::PushStyleColor(ImGuiCol_Button, theme::warnColor());
    if (ImGui::Button("清报警", big))
    {
        g_alarms.clear();
        rt.motion().sendClearAlarm();
        App::instance()->setStatus("报警已清除");
    }
    ImGui::PopStyleColor();
    ImGui::EndDisabled();

    // 状态灯
    ImGui::SameLine();
    ImGui::Dummy(ImVec2(20, 0));
    ImGui::SameLine();
    if (ImFont* f = App::instance()->fontNav())
        ImGui::PushFont(f);
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, s.running ? theme::okColor() : theme::idleColor());
    ImGui::TextUnformatted(s.running ? "● 运行中" : "● 已停止");
    ImGui::PopStyleColor();
    if (alarm)
    {
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, theme::ngColor());
        ImGui::TextUnformatted("   ⚠ 报警");
        ImGui::PopStyleColor();
    }
    if (App::instance()->fontNav())
        ImGui::PopFont();
}

void HomePage::drawOverview()
{
    ui::section("结果统计");

    const Runtime::Snap s = Runtime::get().snapshot();
    char buf[64];

    const long judged = s.ok + s.ng;
    const double yield = judged > 0 ? (100.0 * static_cast<double>(s.ok) / judged) : 0.0;

    std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(judged));
    ui::statTile("已判定", buf, ImVec4(0.88f, 0.90f, 0.92f, 1.0f));
    ImGui::SameLine();
    std::snprintf(buf, sizeof(buf), "%ld", s.ok);
    ui::statTile("OK", buf, theme::okColor());
    ImGui::SameLine();
    std::snprintf(buf, sizeof(buf), "%ld", s.ng);
    ui::statTile("NG", buf, theme::ngColor());
    ImGui::SameLine();
    std::snprintf(buf, sizeof(buf), "%.2f%%", yield);
    ui::statTile("良率", buf, theme::okColor());
    ImGui::SameLine();
    std::snprintf(buf, sizeof(buf), "%.2f%%", judged > 0 ? 100.0 - yield : 0.0);
    ui::statTile("不良率", buf, theme::ngColor());
    ImGui::SameLine();
    std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(s.timeouts));
    ui::statTile("同步超时", buf, s.timeouts > 0 ? theme::ngColor() : theme::idleColor());

    ImGui::Dummy(ImVec2(0, 8));
    // ★ 「计数清零」（用户 2026-09-13 第 6 条）—— 与统计页同一个入口，
    //   调的是早就实现、但一直没人调的 `Runtime::resetCounters()`。
    if (ImGui::Button("计数清零", ImVec2(120, 0)))
    {
        Runtime::get().resetCounters();
        App::instance()->setStatus("统计计数已清零（OK/NG/无效/丢帧 与聚合器统计）");
    }
    ImGui::SameLine();
    if (ImGui::Button("查看完整统计", ImVec2(140, 0)))
        App::instance()->switchPageById("stats");
    ImGui::SameLine();
    if (ImGui::Button("运行画面", ImVec2(140, 0)))
        App::instance()->switchPageById("run");
}

void HomePage::drawAlarms()
{
    ui::section("报警");

    const auto events = g_alarms.recent(8);
    if (events.empty())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::idleColor());
        ImGui::TextUnformatted("无报警");
        ImGui::PopStyleColor();
        return;
    }

    // Wrapped cells cannot provide a useful automatic fixed width. Reserve metadata
    // widths, then share the remaining space between the two long-text columns.
    const float fontSize = ImGui::GetFontSize();
    const float cellPadding = ImGui::GetStyle().CellPadding.x * 2.0f;
    float timeWidth = ImGui::CalcTextSize("发生时间").x;
    float kindWidth = ImGui::CalcTextSize("类型").x;
    for (const AlarmEvent& e : events)
    {
        const float eventTimeWidth = ImGui::CalcTextSize(e.wallTime.empty() ? "-" : e.wallTime.c_str()).x;
        const float eventKindWidth = ImGui::CalcTextSize(alarmKindName(e.kind)).x;
        if (eventTimeWidth > timeWidth) timeWidth = eventTimeWidth;
        if (eventKindWidth > kindWidth) kindWidth = eventKindWidth;
    }
    const float cameraWidth = ImGui::CalcTextSize("相机").x + cellPadding;
    timeWidth += cellPadding;
    kindWidth += cellPadding;
    // A tall alarm list can need a vertical scrollbar inside the table child.
    const float availableWidth = ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ScrollbarSize;
    const float minimumWidth = timeWidth + kindWidth + cameraWidth + fontSize * 32.0f + cellPadding * 4.0f;
    const float innerWidth = availableWidth > minimumWidth ? availableWidth : minimumWidth;
    if (ImGui::BeginTable("##alarms", 5,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                          ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_ScrollX |
                          ImGuiTableFlags_NoSavedSettings, ImVec2(0.0f, 0.0f), innerWidth))
    {
        ImGui::TableSetupColumn("发生时间", ImGuiTableColumnFlags_WidthFixed, timeWidth);
        ImGui::TableSetupColumn("类型", ImGuiTableColumnFlags_WidthFixed, kindWidth);
        ImGui::TableSetupColumn("相机", ImGuiTableColumnFlags_WidthFixed, cameraWidth);
        ImGui::TableSetupColumn("说明", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("建议", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableHeadersRow();

        for (const AlarmEvent& e : events)
        {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(e.wallTime.empty() ? "-" : e.wallTime.c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::PushStyleColor(ImGuiCol_Text, theme::ngColor());
            ImGui::TextUnformatted(alarmKindName(e.kind));
            ImGui::PopStyleColor();
            ImGui::TableSetColumnIndex(2);
            if (e.cameraIndex < 0)
                ImGui::TextUnformatted("全局");
            else
                ImGui::Text("%d", e.cameraIndex + 1);
            ImGui::TableSetColumnIndex(3);
            ImGui::TextWrapped("%s", e.text.c_str());
            ImGui::TableSetColumnIndex(4);
            ImGui::TextWrapped("%s", alarmAdvice(e.kind));
        }
        ImGui::EndTable();
    }
}

} // namespace yj
