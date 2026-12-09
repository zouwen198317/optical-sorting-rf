#include "ui/stats_page.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "app/app.h"
#include "app/theme.h"
#include "core/runtime.h"
#include "core/win_path.h"   // 窄字符文件接口要过 sysPath()
#include "app/file_dialog.h"
#include "ui/ui_common.h"

#include <implot.h>

namespace yj {

namespace {

// 把一串数字写成 CSV。**真的写文件**（原来那个「导出 CSV」只改状态栏文字，是假的）。
bool writeStatsCsv(const std::string& path, const Runtime::StatsSnapshot& snap,
                   long ok, long ng, long invalid, long dropped)
{
    std::FILE* f = std::fopen(sysPath(path).c_str(), "wb");
    if (f == nullptr)
        return false;
    // BOM：Excel 打开中文表头才不乱码（和本工程其它导出同一处理）。
    std::fputs("\xEF\xBB\xBF", f);

    std::fprintf(f, "汇总\n");
    std::fprintf(f, "已判定,%ld\nOK,%ld\nNG,%ld\n无效,%ld\n丢帧,%ld\n",
                 ok + ng + invalid, ok, ng, invalid, dropped);
    const long judged = ok + ng + invalid;
    std::fprintf(f, "良率,%.2f%%\n不良率,%.2f%%\n\n",
                 judged > 0 ? 100.0 * ok / judged : 0.0,
                 judged > 0 ? 100.0 * ng / judged : 0.0);

    std::fprintf(f, "按小时\n小时,产能,NG数,不良率\n");
    for (const auto& h : snap.hours)
        std::fprintf(f, "%02d:00,%lu,%lu,%.2f%%\n", h.hour, h.total, h.ng,
                     h.total > 0 ? 100.0 * h.ng / h.total : 0.0);

    std::fprintf(f, "\n按缺陷类别\n类别,数量\n");
    for (const auto& c : snap.classes)
        std::fprintf(f, "%s,%lu\n", c.name.c_str(), c.count);

    std::fprintf(f, "\n最近记录\n序号,时间,判定,说明\n");
    for (const auto& r : snap.recent)
        std::fprintf(f, "%llu,%s,%s,%s\n",
                     static_cast<unsigned long long>(r.seq), r.time.c_str(),
                     r.ok ? "OK" : "NG", r.note.c_str());

    std::fclose(f);
    return true;
}

} // namespace

void StatsPage::draw()
{
    Runtime& rt = Runtime::get();

    // ★ 每帧拷一份（一把锁，量很小）——后面几个 draw* 共用同一份，
    //   免得三处各拷一次、还可能拷到不同的时刻。
    snap_ = rt.statsSnapshot();

    ui::pageTitle("结果统计", "每颗料的 OK/NG · 良率 · 按小时 · 按缺陷类别");

    // 丢帧是各流水线累计的
    dropped_ = 0;
    for (int i = 0; i < rt.cameraCount(); ++i)
    {
        CameraPipeline* p = rt.pipeline(i);
        if (p)
            dropped_ += static_cast<long>(p->stats().dropped);
    }

    drawSummary();
    ImGui::Dummy(ImVec2(0, 8));

    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;

    // 左：按天   右：按小时（24 小时制，带日期）
    ImGui::BeginChild("##daily", ImVec2(half, 300), ImGuiChildFlags_Borders);
    drawDaily();
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginChild("##hourly", ImVec2(0, 300), ImGuiChildFlags_Borders);
    drawHourly();
    ImGui::EndChild();

    ImGui::Dummy(ImVec2(0, 8));
    ImGui::BeginChild("##byclass", ImVec2(0, 300), ImGuiChildFlags_Borders);
    drawByClass();
    ImGui::EndChild();

    ImGui::Dummy(ImVec2(0, 8));
    ImGui::BeginChild("##recent", ImVec2(0, 0), ImGuiChildFlags_Borders);
    drawRecent();
    ImGui::EndChild();
}

void StatsPage::drawSummary()
{
    const Runtime& rt = Runtime::get();
    const Runtime::Snap rs = rt.snapshot();

    // ============ ★★ 总计（跨运行、跨重启累计，大字）============
    //
    // 用户 2026-09-14：「我需要一个**总产能**、一个**总 NG**、一个**总 OK** 数，
    //   **要大一点**的…… 可以清零，不清零**一直继承**，就是打开软件继续上一次的计数」。
    //
    // ⚠ 与下面那排"本次运行"的数**不是一回事**：
    //   下面那排（已判定/OK/NG/良率…）是 `startRun()` 一开就清零的**本次**统计；
    //   这三个是磁盘上那份 stats.xml 里的累计值，只有「计数清零」能归零。
    //   两排都要 —— 一个看"这一轮跑得怎么样"，一个看"这台机总共跑了多少"。
    {
        char tb[64];
        const float avail = ImGui::GetContentRegionAvail().x;
        const float gap   = ImGui::GetStyle().ItemSpacing.x;
        const int   n     = 4;
        const float tileW = (avail - gap * (n - 1)) / n;

        std::snprintf(tb, sizeof(tb), "%llu",
                      static_cast<unsigned long long>(snap_.pieces));
        ui::statTile("总产能", tb, ImVec4(0.88f, 0.90f, 0.92f, 1.0f), ImVec2(tileW, 84), 2.0f);
        ImGui::SameLine();
        std::snprintf(tb, sizeof(tb), "%llu",
                      static_cast<unsigned long long>(snap_.totalOk));
        ui::statTile("总 OK", tb, theme::okColor(), ImVec2(tileW, 84), 2.0f);
        ImGui::SameLine();
        std::snprintf(tb, sizeof(tb), "%llu",
                      static_cast<unsigned long long>(snap_.totalNg));
        ui::statTile("总 NG", tb, theme::ngColor(), ImVec2(tileW, 84), 2.0f);
        ImGui::SameLine();
        const unsigned long long judgedAll = snap_.totalOk + snap_.totalNg;
        std::snprintf(tb, sizeof(tb), "%.2f%%",
                      judgedAll > 0 ? 100.0 * static_cast<double>(snap_.totalOk) / judgedAll : 0.0);
        ui::statTile("累计良率", tb, theme::okColor(), ImVec2(tileW, 84), 2.0f);
    }

    ImGui::Dummy(ImVec2(0, 10));
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextUnformatted("—— 本次运行 ——");
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0, 2));

    const long ok      = static_cast<long>(rs.ok);
    const long ng      = static_cast<long>(rs.ng);
    const long invalid = static_cast<long>(rs.invalid);
    const long judged  = ok + ng + invalid;
    const double yield = judged > 0 ? (100.0 * static_cast<double>(ok) / judged) : 0.0;

    char buf[64];
    std::snprintf(buf, sizeof(buf), "%ld", judged);
    ui::statTile("已判定", buf, ImVec4(0.88f, 0.90f, 0.92f, 1.0f));
    ImGui::SameLine();
    std::snprintf(buf, sizeof(buf), "%ld", ok);
    ui::statTile("OK", buf, theme::okColor());
    ImGui::SameLine();
    std::snprintf(buf, sizeof(buf), "%ld", ng);
    ui::statTile("NG", buf, theme::ngColor());
    ImGui::SameLine();
    std::snprintf(buf, sizeof(buf), "%.2f%%", yield);
    ui::statTile("良率", buf, theme::okColor());
    ImGui::SameLine();
    std::snprintf(buf, sizeof(buf), "%.2f%%", judged > 0 ? 100.0 - yield : 0.0);
    ui::statTile("不良率", buf, theme::ngColor());
    ImGui::SameLine();
    // 无效 = 推理失败/规则非法那些「没算出来」的。它不是 OK 也不是 NG，
    // 但在运控那边是按 NG 发的（fail-safe），所以这里单独一格让人看得见。
    std::snprintf(buf, sizeof(buf), "%ld", invalid);
    ui::statTile("无效", buf, invalid > 0 ? theme::warnColor() : theme::idleColor());
    ImGui::SameLine();
    std::snprintf(buf, sizeof(buf), "%ld", dropped_);
    ui::statTile("丢帧", buf, dropped_ > 0 ? theme::ngColor() : theme::idleColor());

    ImGui::Dummy(ImVec2(0, 8));
    if (ImGui::Button("计数清零", ImVec2(120, 0)))
    {
        // ★ 清的是**全部**：OK/NG/无效/丢帧 + 聚合器统计 + 按小时/按类别/最近记录。
        //   不清干净的话，会出现"上面归零了、下面还留着上一批的类别数"这种怪画面。
        Runtime::get().resetCounters();
        snap_ = Runtime::get().statsSnapshot();
        if (App::instance())
            App::instance()->setStatus("统计已清零（汇总 / 按小时 / 按类别 / 最近记录）");
    }
    ImGui::SameLine();
    if (ImGui::Button("导出 CSV", ImVec2(120, 0)))
    {
        // ★ 用户 2026-09-14：「导出 csv，应该是能让我**打开文件夹选择保存哪里**的吧？」
        //   —— 原来直接写死到 exe 旁的 exports/，操作员连存哪都不知道。
        //   现在弹「另存为」：能选目录、能改文件名、选到已存在的会问一句覆盖。
        std::string outPath;
        std::time_t t = std::time(nullptr);
        std::tm tmv {};
        localtime_s(&tmv, &t);
        char def[64];
        std::snprintf(def, sizeof(def), "stats_%04d%02d%02d_%02d%02d%02d.csv",
                      tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                      tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
        if (filedlg::saveFile("导出统计为 CSV",
                     { {"CSV 文件", "*.csv"}, {"所有文件", "*.*"} },
                     def, outPath))
        {
            const bool okWrite = writeStatsCsv(outPath, snap_, ok, ng, invalid, dropped_);
            if (App::instance())
                App::instance()->setStatus(okWrite ? ("统计已导出到 " + outPath)
                                                   : ("★ 导出失败，写不进去：" + outPath));
        }
        // 取消 = 什么都不做，不报错
    }
    ImGui::SameLine();
    ImGui::TextDisabled("计数清零不影响正在跑的判定，也不改任何配置");

    // ============ ★★ 进来物料的速度 / 产能（用户 2026-09-14 提，09-15 定口径）============
    //
    //  09-14 用户：「统计那里、本次运行，增加三个显示：进来的物料、速度、一秒钟几颗，
    //    然后乘以 60 就一分钟，然后是小时」——「但不能影响性能和计算」。
    //
    //  09-15 用户看过母工程之后**定了口径**：
    //    「你看看母工程那个 a_baobiao 里是怎么统计一秒一份一个小时多少料的，
    //      **我感觉他那个方式好一点**」
    //    → 照母工程 `w_baobiao::getAverageCount()`：**平均**
    //      （本次运行累计颗数 ÷ 已跑秒数），不是"刚过去一秒"的瞬时值。
    //    → 而且当场拍死："算了，还是**只留平均**，就是母工程那种方式吧，
    //      **不然给人看混乱了**" —— 所以**界面上只有这一栏**，
    //      runtime 里那套按秒分桶的瞬时机制也一起删了（不留死代码）。
    //
    //  ⚠ 这一栏的数是**平均**：料停一会儿不会掉到 0，是把平均值摊薄。
    //    它回答的是「这条线一小时/一班能做多少」，**不是**「此刻来料快不快」。
    ImGui::Dummy(ImVec2(0, 10));
    {
        const Runtime::RateInfo r = rt.rates();

        const float avail = ImGui::GetContentRegionAvail().x;
        const float gap   = ImGui::GetStyle().ItemSpacing.x;
        const int   n     = 3;
        const float tileW = (avail - gap * (n - 1)) / n;

        char tb[64];

        // ================= 进来物料速度 · 平均（产能）=================
        //
        //  算法照**母工程 `w_baobiao`**（用户 2026-09-15：「你看看母工程那个 a_baobiao 里
        //    是怎么统计一秒一份一个小时多少料的，**我感觉他那个方式好一点**」）。
        //
        //    ★ 只留这一栏。**"即时（刚过去 1 秒）"那一栏已经删掉** —— 先把两栏都摆出来
        //      看过，用户当场改口：「算了，还是只留平均，就是母工程那种方式吧，
        //      **不然给人看混乱了**」。所以 `runtime.h` 里那套按秒分桶的机制也一起删了。
        //
        //    `平均颗/秒 = 本次运行累计颗数 ÷ 本次运行秒数（含空转）`，
        //    分/时是同一个数 ×60 / ×3600（母工程 `w_baobiao.cpp:1140-1151` / `:1279-1281`）。
        //    ★ 稳、自洽、能直接回答"一小时/一班能做多少"——这就是它"好一点"的地方。
        ImGui::TextUnformatted("进来物料速度 · 平均（产能）");
        ImGui::SameLine();
        // 如实说明"这个数是哪来的"，别让人对着 0 猜是不是坏了
        if (r.runSec == 0)
            ImGui::TextDisabled("（还没开始：点「开始」以后才有数）");
        else
            ImGui::TextDisabled("（本次运行 %lu 秒进了 %lu 颗，÷ 秒数；分/时是 ×60 / ×3600）",
                                r.runSec, r.runCount);

        // ★★ 这一栏**单独**一个「重新统计」按钮（用户 2026-09-15）：
        //    「平均 那一行…**单独一个按钮 重新统计**，
        //      意思是**单独这个 秒 分 时**重新统计」。
        //    —— 换品种 / 重新调机之后想重新看"**从现在起**的产能"，
        //       而**不想**把总产能/本次运行/按小时/按天/类别一起清掉（那是上面「计数清零」的活）。
        //    ⚠ 所以它调的是 `resetRateStats()`（只清这一栏），**不是** `resetCounters()`。
        {
            const float btnW = 104.0f;
            // 右对齐（与运控页工具条同一个写法）；窗口太窄就不硬挤，让它落回上一行末尾
            if (avail > btnW + 300.0f)
                ImGui::SameLine(avail - btnW);
            if (ImGui::Button("重新统计", ImVec2(btnW, 0)))
            {
                // ⚠ 页里的 `rt` 是 **const 引用**（只用来读）—— 要动状态就走 `Runtime::get()`，
                //   与上面「计数清零」那个按钮同一个写法。
                Runtime::get().resetRateStats();
                if (App::instance())
                    App::instance()->setStatus(
                        "来料速度（颗/秒 · 颗/分 · 颗/时）已从这一刻重新开始统计 —— 其他统计没动");
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("只把**这一栏**重新开始数：颗/秒 · 颗/分 · 颗/时。\n"
                                  "总产能 / 本次运行 / 按小时 / 按天 / 类别 —— **一个都不动**。\n"
                                  "要全清请用上面的「计数清零」。\n\n"
                                  "「已跑秒数」从**重新统计之后的第一颗料**那一刻起算。");
        }

        // 平均值天生带小数，用一位小数（跟母工程 LCD 上那个平均数是同一个东西）
        // —— 不要摆成 "5.0" 那种"看着像整数"的假精度，也别取整（取整就把产能说死了）
        std::snprintf(tb, sizeof(tb), "%.1f", r.avgPerSec);
        ui::statTile("颗 / 秒", tb, theme::okColor(), ImVec2(tileW, 70));
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("平均速度 = 「本次运行累计颗数 ÷ 本次运行秒数」（含空转）。\n"
                              "口径与母工程报表一致：这条产线的「产能」就是它。\n"
                              "料停一会儿不会掉到 0，是被摊薄 —— 这正是「产能」该有的样子。");

        ImGui::SameLine();
        std::snprintf(tb, sizeof(tb), "%lu", r.avgPerMin);
        ui::statTile("颗 / 分", tb, theme::okColor(), ImVec2(tileW, 70));

        ImGui::SameLine();
        std::snprintf(tb, sizeof(tb), "%lu", r.avgPerHour);
        ui::statTile("颗 / 时（推算）", tb, theme::warnColor(), ImVec2(tileW, 70));
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("这一格是推算：平均颗/秒 × 3600。\n"
                              "不可能真等一小时去数，产速稳定时才有意义。");
    }

    ImGui::Dummy(ImVec2(0, 4));
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    // ⚠ TextWrapped 不认 markdown —— 星号会**原样打印**（教训 31），这里用「」
    ImGui::TextWrapped("统计按「产品」自动保存（products/<产品名>/stats.xml）：重开软件会接着数，"
                       "只有点「计数清零」才归零。落盘是「脏了才写 + 至少间隔 60 秒」、"
                       "退出时再补一次 —— 不占磁盘。");
    ImGui::PopStyleColor();
}

// ==================== 按天 ====================
//
// 用户 2026-09-14：「要增加一个**按天统计**，这些都是可以继承，除非清零 ——
//   但如果隔天 或隔小时，这个就不能继承吧，要按**日期/天/小时**。
//   **总数那个才一直继承**」。
//   所以按天这一栏是**一天一行**（新的在最上面），换天就是新的一行。
void StatsPage::drawDaily()
{
    ui::section("按天");

    if (snap_.days.empty())
    {
        ImGui::TextDisabled("还没有数据 —— 点运行页「开始」跑起产线就有了。每天一行。");
        return;
    }

    // 数据是"新的在前"，直接按原序显示即可
    const std::vector<Runtime::DayStat>& days = snap_.days;

    // ---- 直方图：每天的产能 + NG ----
    if (ImPlot::BeginPlot("##daybar", ImVec2(-1, 130),
                          ImPlotFlags_NoLegend | ImPlotFlags_NoMouseText))
    {
        std::vector<double> idx, total, ng;
        for (size_t i = 0; i < days.size(); ++i)
        {
            idx.push_back(static_cast<double>(days.size() - i));   // 左旧右新
            total.push_back(static_cast<double>(days[days.size() - 1 - i].total));
            ng.push_back(static_cast<double>(days[days.size() - 1 - i].ng));
        }
        ImPlot::SetupAxes("天（左旧右新）", "颗数",
                          ImPlotAxisFlags_AutoFit, ImPlotAxisFlags_AutoFit);
        ImPlot::PlotBars("产能", idx.data(), total.data(), static_cast<int>(total.size()), 0.6);
        ImPlot::PlotBars("NG",   idx.data(), ng.data(),    static_cast<int>(ng.size()),    0.6);
        ImPlot::EndPlot();
    }

    if (ImGui::BeginTable("##days", 5,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                          ImGuiTableFlags_SizingFixedFit))
    {
        ImGui::TableSetupColumn("日期");
        ImGui::TableSetupColumn("产能");
        ImGui::TableSetupColumn("OK");
        ImGui::TableSetupColumn("NG");
        ImGui::TableSetupColumn("不良率");
        ImGui::TableHeadersRow();

        for (const auto& d : days)
        {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::Text("%04d-%02d-%02d", d.year, d.month, d.day);
            ImGui::TableSetColumnIndex(1); ImGui::Text("%lu", d.total);
            ImGui::TableSetColumnIndex(2); ImGui::Text("%lu", d.ok);
            ImGui::TableSetColumnIndex(3); ImGui::Text("%lu", d.ng);
            ImGui::TableSetColumnIndex(4);
            const double rate = d.total > 0 ? 100.0 * d.ng / d.total : 0.0;
            ImGui::PushStyleColor(ImGuiCol_Text, rate > 2.0 ? theme::ngColor() : theme::okColor());
            ImGui::Text("%.2f%%", rate);
            ImGui::PopStyleColor();
        }
        ImGui::EndTable();
    }
}

void StatsPage::drawHourly()
{
    ui::section("按小时（24 小时制）");

    if (snap_.hours.empty())
    {
        ImGui::TextDisabled("还没有数据 —— 每小时一行，「日期 + 小时」（昨天的 08:00 和今天是两行）。");
        return;
    }

    // snap_.hours 已经是"新的在前"（插入序），不再排序 —— 排序会把日期顺序打乱。
    const std::vector<Runtime::HourStat>& hours = snap_.hours;

    // ---- 直方图 ----
    if (ImPlot::BeginPlot("##hourbar", ImVec2(-1, 130),
                          ImPlotFlags_NoLegend | ImPlotFlags_NoMouseText))
    {
        std::vector<double> idx, total, ng;
        for (size_t i = 0; i < hours.size(); ++i)
        {
            idx.push_back(static_cast<double>(hours.size() - i));   // 左旧右新
            total.push_back(static_cast<double>(hours[hours.size() - 1 - i].total));
            ng.push_back(static_cast<double>(hours[hours.size() - 1 - i].ng));
        }
        ImPlot::SetupAxes("小时（左旧右新）", "颗数",
                          ImPlotAxisFlags_AutoFit, ImPlotAxisFlags_AutoFit);
        ImPlot::PlotBars("产能", idx.data(), total.data(), static_cast<int>(total.size()), 0.6);
        ImPlot::PlotBars("NG",   idx.data(), ng.data(),    static_cast<int>(ng.size()),    0.6);
        ImPlot::EndPlot();
    }

    if (ImGui::BeginTable("##hours", 5,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                          ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollY,
                          ImVec2(0, 150)))
    {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("日期");
        ImGui::TableSetupColumn("小时");
        ImGui::TableSetupColumn("产能");
        ImGui::TableSetupColumn("NG 数");
        ImGui::TableSetupColumn("不良率");
        ImGui::TableHeadersRow();

        for (const auto& h : hours)
        {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::Text("%04d-%02d-%02d", h.year, h.month, h.day);
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%02d:00", h.hour);          // 24 小时制
            ImGui::TableSetColumnIndex(2); ImGui::Text("%lu", h.total);
            ImGui::TableSetColumnIndex(3); ImGui::Text("%lu", h.ng);
            ImGui::TableSetColumnIndex(4);
            const double rate = h.total > 0 ? 100.0 * h.ng / h.total : 0.0;
            ImGui::PushStyleColor(ImGuiCol_Text, rate > 2.0 ? theme::ngColor() : theme::okColor());
            ImGui::Text("%.2f%%", rate);
            ImGui::PopStyleColor();
        }
        ImGui::EndTable();
    }
}

void StatsPage::drawByClass()
{
    ui::section("按缺陷类别");

    if (snap_.classes.empty())
    {
        ImGui::TextDisabled("还没有数据 —— 类别来自算法检出的框（通过类别过滤的那些）。");
        return;
    }

    // 多的排前面
    std::vector<Runtime::ClassStat> cls = snap_.classes;
    std::sort(cls.begin(), cls.end(),
              [](const Runtime::ClassStat& a, const Runtime::ClassStat& b) { return a.count > b.count; });

    // ---- 饼图（implot）----
    {
        // ⚠ implot 要 `const char* const*`，而我们的名字是 std::string ——
        //   这里借一份指针数组，**cls 在本函数内一直活着**，指针不会悬空。
        std::vector<const char*> names;
        std::vector<double>      values;
        names.reserve(cls.size());
        values.reserve(cls.size());
        for (const auto& c : cls)
        {
            names.push_back(c.name.c_str());
            values.push_back(static_cast<double>(c.count));
        }

        if (ImPlot::BeginPlot("##clspie", ImVec2(-1, 150),
                              ImPlotFlags_NoLegend | ImPlotFlags_NoMouseText))
        {
            ImPlot::SetupAxes(nullptr, nullptr,
                              ImPlotAxisFlags_NoDecorations, ImPlotAxisFlags_NoDecorations);
            ImPlot::PlotPieChart(names.data(), values.data(), static_cast<int>(values.size()),
                                 0.5, 0.5, 0.45, "%.0f", 90.0);
            ImPlot::EndPlot();
        }
    }

    // ---- 表 ----
    if (ImGui::BeginTable("##cls", 2,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                          ImGuiTableFlags_SizingFixedFit))
    {
        ImGui::TableSetupColumn("类别");
        ImGui::TableSetupColumn("数量");
        ImGui::TableHeadersRow();
        for (const auto& c : cls)
        {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted(c.name.c_str());
            ImGui::TableSetColumnIndex(1); ImGui::Text("%lu", c.count);
        }
        ImGui::EndTable();
    }
}

void StatsPage::drawRecent()
{
    ui::section("最近记录");

    ImGui::TextDisabled("每颗料一条，「最新在最上面」，最多留 50 条（随统计一起存盘）");
    if (snap_.recent.empty())
    {
        ImGui::TextDisabled("还没有数据 —— 点运行页「开始」跑起产线就有了。");
        return;
    }

    if (ImGui::BeginTable("##recent_tbl", 4,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                          ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollY,
                          ImVec2(0, 220)))
    {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("序号");
        ImGui::TableSetupColumn("时间");
        ImGui::TableSetupColumn("判定");
        ImGui::TableSetupColumn("说明");
        ImGui::TableHeadersRow();

        for (const auto& r : snap_.recent)
        {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::Text("%llu", static_cast<unsigned long long>(r.seq));
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(r.time.c_str());
            ImGui::TableSetColumnIndex(2);
            ImGui::PushStyleColor(ImGuiCol_Text, r.ok ? theme::okColor() : theme::ngColor());
            ImGui::TextUnformatted(r.ok ? "OK" : "NG");
            ImGui::PopStyleColor();
            ImGui::TableSetColumnIndex(3);
            ImGui::TextUnformatted(r.note.c_str());
        }
        ImGui::EndTable();
    }
}

} // namespace yj
