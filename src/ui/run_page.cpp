#include "ui/run_page.h"

#include <algorithm>
#include <cstdio>

#include <opencv2/imgcodecs.hpp>

#include "app/app.h"
#include "app/theme.h"
#include "core/alarm.h"
#include "core/runtime.h"
#include "core/win_path.h"
#include "ui/judged_overlay.h"
#include "ui/ui_common.h"

namespace yj {

void RunPage::onActivated()
{
    syncCanvases();
}

void RunPage::syncCanvases()
{
    Runtime& rt = Runtime::get();
    const int n = rt.cameraCount();
    if (n == 0)
    {
        canvases_.clear();
        syncedCount_ = 0;
        return;
    }
    if (syncedCount_ != n)
    {
        canvases_.clear();
        for (int i = 0; i < n; ++i)
            canvases_.push_back(std::make_unique<Canvas>());
        syncedCount_ = n;
        maximized_ = -1;
    }

    for (int i = 0; i < n; ++i)
    {
        const CameraConfig& config = rt.cameraConfig(i);
        Canvas& canvas = *canvases_[static_cast<size_t>(i)];
        canvas.name = config.name;
        canvas.hasOutput = config.hasOutput;
        canvas.saveOriginal = config.saveOriginal;
        canvas.saveOk = config.saveOk;
        canvas.saveNg = config.saveNg;
    }
}

void RunPage::draw()
{
    // ★★ 显示开关（十字/网格/叠加/跟随判定/列数）**存在 App 的软件级设置里**
    //    （`<exe 旁>/app.xml`，改了立即存）—— 见 app.h 里 RunView 的说明。
    //    每帧从这里取一次：画的永远是"存下来的那一份"，不会出现
    //    "存了一套、画的是另一套"（用户 2026-09-21：取消了十字架，重开还得是取消的）。
    if (App* app = App::instance())
    {
        const RunView& rv = app->runView();
        columns_      = rv.columns;
        showGrid_     = rv.grid;
        showCross_    = rv.cross;
        showOverlay_  = rv.overlay;
        followJudged_ = rv.followJudged;
    }

    syncCanvases();
    ui::pageTitle("运行画面", "多相机并行 · 右键出菜单 · 滚轮缩放 / 拖动平移");

    if (canvases_.empty())
    {
        ImGui::TextUnformatted("（没有相机，请到「相机设置」添加）");
        return;
    }

    drawToolbar();
    ImGui::Dummy(ImVec2(0, 6));

    const int n = static_cast<int>(canvases_.size());

    // 双击放大：这一路占满画面区，其余不画
    if (maximized_ >= 0 && maximized_ < n)
    {
        const ImVec2 full = ImGui::GetContentRegionAvail();
        drawCanvas(maximized_, full);

        ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
        ImGui::TextUnformatted("已放大 —— 右键菜单里有「复位视图」");
        ImGui::PopStyleColor();
        return;
    }

    const float avail   = ImGui::GetContentRegionAvail().x;
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const int   cols    = std::min(columns_, n);
    const float cellW   = (avail - spacing * (cols - 1)) / static_cast<float>(cols);
    const float cellH   = cellW * 0.66f;

    for (int i = 0; i < n; ++i)
    {
        if (i % cols != 0)
            ImGui::SameLine();
        drawCanvas(i, ImVec2(cellW, cellH));
    }
}

void RunPage::drawToolbar()
{
    Runtime& rt = Runtime::get();
    const Runtime::Snap s = rt.snapshot();

    // 运行控制
    //
    // ★★ 「准备好了没有」要**写在按钮上**（用户 2026-09-15）：
    //    「打开软件，就要加载好模型，而不是等物料到了才加载吧；另外，加载成功模型，
    //      内部用**一样大小的图像，预热模型**，这些都在**准备阶段**，
    //      **只有这些都做了才能说准备好，不然开始按钮显示未准备好**」。
    //    现场就是因为"没准备好也能点"，第一颗料赶上了引擎首载那几秒 → 卡顿/丢帧。
    //
    //    ⚠ **只显示、不锁死**：就绪判定本身出问题时（比如压根没点过「初始化」），
    //      锁死会把操作员关在门外 —— 那比"按钮难看一点"严重得多。
    //      真要锁死：把下面 `const bool lock = false;` 改成 `!ready` 即可。
    const bool ready = rt.prepared();
    const bool lock  = false;

    ImGui::BeginDisabled(s.running || (!ready && lock));
    if (ready)
        ImGui::PushStyleColor(ImGuiCol_Button, theme::okColor());
    else
        ImGui::PushStyleColor(ImGuiCol_Button, theme::warnColor());
    if (ImGui::Button(ready ? "开 始" : "未准备好", ImVec2(130, 46)))
    {
        rt.startRun();
        App::instance()->setStatus("运行中");
    }
    ImGui::PopStyleColor();
    const bool hovered = ImGui::IsItemHovered();
    ImGui::EndDisabled();
    if (!ready && hovered)
        ImGui::SetTooltip(
            "还没准备好 —— 「相机 / 模型 / 板卡」里有一项没到位：\n"
            "  · 相机：没开起来（看 ui_perf.log 的 [相机] 那几行）\n"
            "  · 模型：还没载上（算法页那一行的括号里写了为什么）\n"
            "  · 板卡：运控没连上\n"
            "主页的「一键初始化」会把这三件一次做完（模型载入 + **预热**都在这一步）。\n"
            "⚠ 现在**只是提示、没有锁死** —— 怕就绪判定本身有问题时把你关在门外。");

    ImGui::SameLine();
    // ★★★ **「停止」永远可点，不置灰**（2026-09-14 修，安全事故）。
    //
    //   原来这里是 `BeginDisabled(!s.running)` —— 软件**以为**没在跑时那个按钮是灰的、点不动。
    //   而 `running_` 只反映"**本软件**点没点过开始"，**不等于板卡停着**：
    //   用户实测「软件在跑、转盘在转，直接强关软件，重开之后转盘**自己就转**了」
    //   —— 板卡那边的轴根本没停（它是独立控制器，软件死了它照转）。
    //   这时候界面显示"未运行"、停止按钮又是灰的 → **操作员没有任何办法从软件停它**。
    //   「停止」的语义就是"让它停下来"，**不能以我们自己的状态为前提**。
    ImGui::PushStyleColor(ImGuiCol_Button, theme::ngColor());
    if (ImGui::Button("停 止", ImVec2(130, 46)))
    {
        ui::perf::note("[操作事件][用户停止] 来源=运行页");
        rt.stopRun();
        // ★ 文案不能只写"已停止" —— 停机是**延时**的（先断进料，等轴上的料走完
        //   才关筛选/停轴，默认 15 秒）。写"已停止"而机器还在转，
        //   操作员只会以为**没停掉**（用户 2026-09-13：「停止不了运作，很恐怖」）。
        App::instance()->setStatus("停机中：已断进料，在途料走完才停轴（要立刻停请用「急停」）");
    }
    ImGui::PopStyleColor();

    // ★★★ 停机倒计时 —— **就画在「停止」旁边**。
    //   这一格是用户 2026-09-13 说"很恐怖"的直接解药：
    //   机器在转、界面上必须说清楚"它是在停，还剩几秒"。
    //   数据来自宿主（`BoardStatus::stopInMs`），所以**运控页按的停止这里也看得见**。
    {
        const long long stopMs = rt.motion().lastStatus().stopInMs;
        if (stopMs > 0)
        {
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
            ImGui::AlignTextToFramePadding();
            ImGui::Text("⏱ 停机中：还剩 %.1f 秒停轴", static_cast<double>(stopMs) / 1000.0);
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("「停止」是先断进料、让轴上的料走完才停轴（延时停机）。\n"
                                  "这段时间轴会继续转，这是**正常**的。\n"
                                  "要立刻停轴：用运控页的「急停」。\n"
                                  "嫌等太久：运控页的「延时停机」秒数改小（0 = 立刻停）。");
        }
    }

    // ★ 清报警 —— 用户 2026-09-12：「把清报警按钮也要放一个到运行页来」。
    //   原来只有主页有。运行页是盯着产线时用的，报警亮在这里却要跑去主页清，
    //   多走一趟。与主页那个**行为完全一致**（清报警表 + 给板卡发清报警）。
    ImGui::SameLine();
    {
        const bool alarm = g_alarms.active();
        ImGui::BeginDisabled(!alarm);
        ImGui::PushStyleColor(ImGuiCol_Button, theme::warnColor());
        if (ImGui::Button("清报警", ImVec2(110, 46)))
        {
            g_alarms.clear();
            rt.motion().sendClearAlarm();
            App::instance()->setStatus("报警已清除");
        }
        ImGui::PopStyleColor();
        ImGui::EndDisabled();
        if (alarm)
        {
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
            ImGui::TextUnformatted("有报警");
            ImGui::PopStyleColor();
        }
    }

    // ---- ★★ 做工模式总开关（全机一起切）----
    //
    // 用户 2026-09-12：「运行页要有做工总开关：连续模式 / 触发模式（默认硬件触发）
    // 的切换，是**切换所有相机**」。
    //
    // 触发 = 做工（板卡脉冲 → 硬触发，一帧不丢）；连续 = 不生产（只留最新，调试用）。
    // 切到连续要确认一次 —— 那不是生产状态。
    ImGui::SameLine();
    ImGui::Dummy(ImVec2(16, 0));
    ImGui::SameLine();
    ImGui::TextUnformatted("做工模式");
    ImGui::SameLine();
    {
        const bool allTrig = rt.allCamerasTriggerMode();
        const bool anyTrig = !allTrig;

        ImGui::PushStyleColor(ImGuiCol_Button,
                              anyTrig ? ImGui::GetStyle().Colors[ImGuiCol_HeaderActive]
                                      : ImVec4(0.16f, 0.18f, 0.21f, 1.0f));
        if (ImGui::Button("触 发", ImVec2(84, 34)))
        {
            rt.setAllCamerasTriggerMode(true);
            App::instance()->setStatus("全机已切到【触发（做工）】—— 板卡脉冲硬触发，一帧不丢");
        }
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("做工状态：板卡打脉冲 → 相机硬触发，**每帧都判、一帧不丢**。");

        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button,
                              !allTrig ? ImGui::GetStyle().Colors[ImGuiCol_HeaderActive]
                                       : ImVec4(0.16f, 0.18f, 0.21f, 1.0f));
        if (ImGui::Button("连 续", ImVec2(84, 34)))
            ImGui::OpenPopup("##ask_cont_all");
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("不生产的状态：相机自己按帧率出图，算法跟不上时只处理最新帧；只能用来调试/看现场。");
    }

    if (ImGui::BeginPopupModal("##ask_cont_all", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
        ImGui::TextUnformatted("把**所有相机**切到「连续（不生产）」吗？");
        ImGui::PopStyleColor();
        ImGui::Separator();
        ImGui::TextUnformatted("· 连续模式下算法跟不上出图时只处理最新帧，中间的帧算法根本没看过 —— 有缺陷也发现不了。· 它不是做工状态，只用于调试/看现场。· 要正式做工，切回「触发」。");
        ImGui::Dummy(ImVec2(0, 6));
        ImGui::PushStyleColor(ImGuiCol_Button, theme::warnColor());
        if (ImGui::Button("确认切到连续", ImVec2(170, 36)))
        {
            rt.setAllCamerasTriggerMode(false);
            App::instance()->setStatus("全机已切到【连续（不生产）】—— 调完记得切回触发");
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (ImGui::Button("取消", ImVec2(120, 36)))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    ImGui::SameLine();
    ImGui::Dummy(ImVec2(14, 0));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80);
    // ★★ 这五个开关**改了就存**（app.xml，与产品无关）—— 用户 2026-09-21：
    //    「我取消十字架，**要保存这个状态**，下次启动就不应该有这个十字架」。
    //    所以每个控件都收它的返回值（改没改），改了就立刻写盘，
    //    不用去别的页点「保存参数」（运行页本来就没有那个按钮）。
    bool viewChanged = false;
    viewChanged |= ImGui::SliderInt("列数", &columns_, 1, 4);
    ImGui::SameLine();
    viewChanged |= ImGui::Checkbox("网格", &showGrid_);
    ImGui::SameLine();
    viewChanged |= ImGui::Checkbox("十字", &showCross_);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("图像正中心的十字线（贯穿整幅画面），对准 / 看偏心用。\n"
                          "这个开关**会记住** —— 取消了，下次开软件还是没有。");
    ImGui::SameLine();
    viewChanged |= ImGui::Checkbox("叠加", &showOverlay_);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("在画面上叠加检测框、整幅判定、算法耗时。");
    ImGui::SameLine();
    viewChanged |= ImGui::Checkbox("跟随判定", &followJudged_);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("关（默认）= 显示实时画面；\n"
                          "  连续模式算法跟不上出图时，画面上的这一帧可能**还没判完**，\n"
                          "  此时不会画框（免得把上一帧的结论画在这一帧上）。\n"
                          "开 = 显示「最近判完的那一帧」+ 它的框，永远对得上 —— 调算法时用。");
    if (viewChanged)
    {
        if (App* app = App::instance())
        {
            RunView v;
            v.cross        = showCross_;
            v.grid         = showGrid_;
            v.overlay      = showOverlay_;
            v.followJudged = followJudged_;
            v.columns      = columns_;
            app->setRunView(v);   // ← 立即写 app.xml
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("全部复位视图"))
    {
        maximized_ = -1;
        for (auto& c : canvases_)
        {
            c->zoom = 1.0f;
            c->pan = ImVec2(0, 0);
        }
    }
    // （原来这里有一行「双击画面 = 放大 / 复原」的灰字提示，
    //   用户 2026-09-12：「那个 双击画面=放大 复原 去掉」—— 已删。
    //   双击放大这个功能本身还在，只是不再挂提示文字。）

    // 运行指标
    ImGui::SameLine();
    ImGui::Dummy(ImVec2(16, 0));
    ImGui::SameLine();
    ImGui::Text("轮次 %llu", static_cast<unsigned long long>(s.lastRoundId));
    ImGui::SameLine();
    ImGui::Text("  零等待 %llu / 超时 %llu",
                static_cast<unsigned long long>(s.zeroWait),
                static_cast<unsigned long long>(s.timeouts));
    // ★★ 2026-10-19：**缺票**（有参与测量的相机没给结果）单独一格，正常恒为 0。
    //   缺票现在会判「没测到」+ 报警，但**不停机**（先观察一批），
    //   所以必须让人一眼看见它是不是在涨 —— 涨了就是某台在慢 / 漏触发。
    ImGui::SameLine();
    if (s.missingVotes == 0)
        ImGui::TextDisabled("  缺票 0");
    else
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
        ImGui::Text("  缺票 %llu ★", static_cast<unsigned long long>(s.missingVotes));
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("这一轮有参与测量的相机**没给结果**（半齐）——\n"
                              "会判「没测到」→ 照吹但算 NG，并报警（不停机）。\n"
                              "看 `[汇总]` 那行末尾的 c1=..c5=，缺的那台显示 `-`。");
    }

    // 上传路径：PBO 取到就是硬件加速生效，否则是 CPU 直传
    ImGui::SameLine();
    ImGui::Dummy(ImVec2(12, 0));
    ImGui::SameLine();
    if (TextureSlot::pboAvailable())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
        ImGui::TextUnformatted("PBO 加速");
    }
    else
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
        ImGui::TextUnformatted("CPU 直传");
    }
    ImGui::PopStyleColor();

    // ---- ★ 退出：把作业停掉、相机与板卡资源放掉，再走 ----
    //
    // 用户 2026-09-12：「能否有一个明显的退出按钮，释放资源等等，不然就卡死一样」。
    //
    // 为什么要有它（而不是直接点窗口那个 X）：
    //   点 X 只是给窗口发 WM_CLOSE，真正拆资源发生在之后 —— 那几秒窗口不泵消息，
    //   用户看到的就是"卡死"。这个按钮走的是**分步退出**：每帧只做一步，
    //   并且把"正在关哪一步"画在屏幕上（见 App::runOneExitStep），
    //   所以既看得见进度，又确实是**按正确顺序**把资源放掉。
    //
    // 位置刻意放在工具栏**最右边**、离「停止」很远 —— 这台机器带真转盘，
    // 误点「停止」只是停作业，误点「退出」会把整条链路拆掉，两者代价差很多。
    ImGui::SameLine();
    ImGui::Dummy(ImVec2(24, 0));
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.52f, 0.15f, 0.13f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.68f, 0.21f, 0.18f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.40f, 0.11f, 0.10f, 1.0f));
    const bool askExit = ImGui::Button("退 出", ImVec2(110, 46));
    ImGui::PopStyleColor(3);

    if (askExit)
        ImGui::OpenPopup("##confirm_exit");

    if (ImGui::BeginPopupModal("##confirm_exit", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::TextUnformatted("确认退出？");
        ImGui::Separator();
        ImGui::TextUnformatted(
            s.running ? "· 作业正在运行，会先停作业\n"
                        "· 相机会停止取流并关闭\n"
                        "· 运控子进程会断开（板卡收尾）\n"
                        "· 当前参数会写盘"
                      : "· 相机会停止取流并关闭\n"
                        "· 运控子进程会断开（板卡收尾）\n"
                        "· 当前参数会写盘");
        ImGui::Dummy(ImVec2(0, 6));

        ImGui::PushStyleColor(ImGuiCol_Button, theme::ngColor());
        if (ImGui::Button("确认退出", ImVec2(140, 40)))
        {
            ImGui::CloseCurrentPopup();
            if (App* app = App::instance())
                app->beginExit();
        }
        ImGui::PopStyleColor();

        ImGui::SameLine();
        if (ImGui::Button("取消", ImVec2(140, 40)))
            ImGui::CloseCurrentPopup();

        ImGui::EndPopup();
    }
}

void RunPage::drawCanvas(int index, const ImVec2& size)
{
    Runtime& rt = Runtime::get();
    CameraPipeline* pipe = rt.pipeline(index);
    Canvas& c = *canvases_[static_cast<size_t>(index)];

    ImGui::PushID(index);
    ImGui::BeginChild("##canvas", size, ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    const ImVec2 p0    = ImGui::GetCursorScreenPos();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const ImVec2 p1(p0.x + avail.x, p0.y + avail.y);

    const float hitHeight = std::max(1.0f, avail.y - 34.0f);
    ImGui::InvisibleButton("##hit", ImVec2(avail.x, hitHeight),
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, p1, IM_COL32(14, 17, 21, 255));

    // ---- 取要显示的那一帧并上传纹理 ----
    //
    // ★★ 这里有个**必须讲清楚**的取舍（用户 2026-09-12 提的问题）：
    //   显示通道与算法通道是两条独立的路，延迟不同。**连续模式下算法跟不上出图速度**
    //   （25fps 出图 vs 算一帧几十毫秒），显示的最新帧和最近判完的那帧**不是同一帧**；
    //   硬触发节拍慢，算法跟得上，两者就是同一帧。
    //
    //   所以叠加**必须按帧号配对**，绝不能"把最近一次判定画在最新一帧上" ——
    //   那是把 A 帧的结论画在 B 帧上，操作员会以为缺陷在那个位置。
    //
    //   两种模式：
    //     实时（默认）：显示最新帧；**只有它刚好判完了才画框**，否则明说"本帧未判定"
    //     跟随判定    ：显示"最近判完的那一帧"+它的框，**永远自洽**（慢一个算法耗时）
    const JudgedFrame jf = pipe ? pipe->latestJudged() : JudgedFrame{};
    const uint64_t    liveFrame = pipe ? pipe->latestFrameId() : 0;

    ImageBufferPtr img;
    uint64_t       shownFrame = 0;
    if (followJudged_ && jf.image && !jf.image->mat.empty())
    {
        img        = jf.image;
        shownFrame = jf.frameId;
    }
    else
    {
        img        = pipe ? pipe->latestImage() : nullptr;
        shownFrame = liveFrame;
    }

    ImTextureID texId = 0;
    int iw = 0, ih = 0;
    if (img && !img->mat.empty())
    {
        texId = c.tex.upload(img->mat);
        iw = img->width;
        ih = img->height;
    }
    // 这一帧判完了没有：帧号对得上才算判完（0 表示还没有过任何判定）
    const bool judgedThisFrame = (jf.frameId != 0 && jf.frameId == shownFrame);

    // ---- 缩放平移（第 11 条）----
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool hovered = ImGui::IsItemHovered();

    auto layout = [&](float zoom, ImVec2 pan, ImVec2& tl, ImVec2& disp) {
        const float fit = std::min(avail.x / static_cast<float>(iw),
                                   avail.y / static_cast<float>(ih)) * zoom;
        disp = ImVec2(iw * fit, ih * fit);
        const ImVec2 center((p0.x + p1.x) * 0.5f + pan.x, (p0.y + p1.y) * 0.5f + pan.y);
        tl = ImVec2(center.x - disp.x * 0.5f, center.y - disp.y * 0.5f);
    };

    if (iw > 0 && ih > 0)
    {
        ImVec2 tl, disp;
        layout(c.zoom, c.pan, tl, disp);

        // 滚轮缩放：锚定光标下的图像点，缩放前后该点不动
        const float wheel = ImGui::GetIO().MouseWheel;
        if (hovered && wheel != 0.0f)
        {
            const float u = (mouse.x - tl.x) / disp.x;
            const float v = (mouse.y - tl.y) / disp.y;

            float nz = c.zoom * (wheel > 0.0f ? 1.15f : (1.0f / 1.15f));
            nz = (nz < 0.05f) ? 0.05f : (nz > 50.0f ? 50.0f : nz);

            ImVec2 tl2, disp2;
            layout(nz, c.pan, tl2, disp2);
            // 解出保持 (u,v) 落点不变所需的 pan
            const float newTlX = mouse.x - u * disp2.x;
            const float newTlY = mouse.y - v * disp2.y;
            const ImVec2 center2(newTlX + disp2.x * 0.5f, newTlY + disp2.y * 0.5f);
            c.pan = ImVec2(center2.x - (p0.x + p1.x) * 0.5f,
                           center2.y - (p0.y + p1.y) * 0.5f);
            c.zoom = nz;
            layout(c.zoom, c.pan, tl, disp);
        }

        if (hovered && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
        {
            const ImVec2 d = ImGui::GetIO().MouseDelta;
            c.pan.x += d.x;
            c.pan.y += d.y;
            layout(c.zoom, c.pan, tl, disp);
        }

        // 双击放大 / 再双击复原（复位视图在右键菜单里另有一项）
        if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
        {
            if (maximized_ == index)
            {
                maximized_ = -1;
            }
            else
            {
                maximized_ = index;
                c.zoom = 1.0f;
                c.pan = ImVec2(0, 0);
                layout(c.zoom, c.pan, tl, disp);
            }
        }

        // ★★ 只画「图像矩形」与「视口矩形」的**交集**，UV 从交集算。
        //
        //   原来是把图像铺满整个视口 p0..p1，UV 由视口反推 ——
        //   只要图像没有盖满视口（**平移时必然如此**，缩放到 1 倍以下也是），
        //   UV 就会跑出 [0,1] 之外。而纹理是 GL_CLAMP + GL_LINEAR
        //   （见 texture.cpp），于是**图像边缘那一列/一行像素被拉成一大片**
        //   填满空出来的区域。一拖动，那片"拉出来的边"就跟着动，
        //   看上去就是**拖影 / 残影**。
        //
        //   为什么只有某一路相机明显：这个机制对四路是一样的，
        //   但**看不看得见取决于边缘像素长什么样** —— 边缘是白亮/有内容的
        //   那一路会拖出一条醒目的亮带，边缘本来就暗且均匀的那几路看不出来。
        //
        //   改成只画交集并夹住 UV：UV 恒在 [0,1] 内，边缘那个机制从根上没有了；
        //   图像完全移出视口时干脆什么都不画（原来是画满屏的拉伸边）。
        const float ix0 = std::max(p0.x, tl.x);
        const float iy0 = std::max(p0.y, tl.y);
        const float ix1 = std::min(p1.x, tl.x + disp.x);
        const float iy1 = std::min(p1.y, tl.y + disp.y);

        if (ix1 > ix0 && iy1 > iy0)
        {
            const ImVec2 uv0((ix0 - tl.x) / disp.x, (iy0 - tl.y) / disp.y);
            const ImVec2 uv1((ix1 - tl.x) / disp.x, (iy1 - tl.y) / disp.y);
            dl->AddImage(texId, ImVec2(ix0, iy0), ImVec2(ix1, iy1), uv0, uv1);
        }

        if (showGrid_)
        {
            // 图像坐标系网格（每 64 像素一条），跟着缩放平移走
            const float step = 64.0f * (disp.x / static_cast<float>(iw));
            if (step > 6.0f)
            {
                for (float x = tl.x; x < p1.x; x += step)
                    if (x >= p0.x)
                        dl->AddLine(ImVec2(x, p0.y), ImVec2(x, p1.y), IM_COL32(255, 255, 255, 18));
                for (float y = tl.y; y < p1.y; y += step)
                    if (y >= p0.y)
                        dl->AddLine(ImVec2(p0.x, y), ImVec2(p1.x, y), IM_COL32(255, 255, 255, 18));
            }
        }

        if (showCross_)
        {
            // 贯穿整张图像的**十字线**（0~w 的横线 + 0~h 的竖线），交于图像正中心。
            //
            // 用户 2026-09-12 明确纠正过：「不是十字架，是 0~h / 0~w 的交叉**十字线**」
            // —— 所以是两条**贯穿图像**的整线，不是中心那个小加号。
            //
            // 端点取**图像矩形**（tl ~ tl+disp），不是视口矩形：
            // 放大后线仍然铺满整张图，不会出现"线到头了但图还有"。
            // 图像中心恒为 tl + disp/2，**与 zoom 无关**（缩放是绕中心做的），
            // 所以它只跟着平移走。
            const float cx = tl.x + disp.x * 0.5f;
            const float cy = tl.y + disp.y * 0.5f;

            // 压到画布矩形内：图像被拖到画布外时，线不会画进旁边那台相机那格
            dl->PushClipRect(p0, p1, true);

            // 画两遍：先深色粗线打底，再亮色细线盖上去。
            // 现场是**白底背光**（Mono8 灰度图），单用一种颜色必然有看不见的时候。
            // ★ 红色（用户 2026-09-12：「十字线外需要是红色，而且再细一点」）。
            //   原来打底是黑色 3px + 芯 1px，整体看着 3px 粗。现在打底收成 2px 深红、
            //   芯 1px 亮红 —— 整体细了一档，且是红的。
            //   本行要改成别的颜色只动这两个常量即可。
            for (int pass = 0; pass < 2; ++pass)
            {
                const bool  under = (pass == 0);
                const ImU32 col   = under ? IM_COL32(120, 0, 0, 200) : IM_COL32(255, 45, 45, 235);
                const float th    = under ? 2.0f : 1.0f;

                dl->AddLine(ImVec2(tl.x, cy), ImVec2(tl.x + disp.x, cy), col, th);   // 横线 0~w
                dl->AddLine(ImVec2(cx, tl.y), ImVec2(cx, tl.y + disp.y), col, th);   // 竖线 0~h
            }

            dl->PopClipRect();
        }

        // ---- ★★ 检测框 / 整幅判定 / 算法耗时 叠加 ----
        //
        //   用户 2026-09-12：「在运行页画面叠加检测框，和这幅画是 NG 还是 OK，
        //   另外处理时间是多少毫秒」。
        //
        //   ★ 铁律：**只有帧号对得上才画框**。
        //     连续模式算法跟不上出图时，画面上的这一帧还没判完；
        //     此时把"最近一次判定"画上去就是 **A 帧的结论画在 B 帧上**。
        //     宁可明说"本帧未判定"。
        if (showOverlay_)
        {
            if (judgedThisFrame)
            {
                ui::drawJudgedOverlay(dl, tl, disp, iw, ih, p0, p1, jf);
            }
            else
            {
                // 这一帧还没判完 —— 明说，并把**落后多少**报出来。
                // 这个数本身就是"算法跟不跟得上出图"的直接指标。
                const uint64_t lag = (liveFrame > jf.frameId) ? (liveFrame - jf.frameId) : 0;
                char tb[256];
                std::snprintf(tb, sizeof(tb), "本帧尚未判定 —— 落后 %llu 帧",
                              static_cast<unsigned long long>(lag));
                ui::drawSourceTag(dl, p0, p1, tb, theme::warnColor());
            }
        }
    }
    else
    {
        dl->AddText(ImVec2(p0.x + avail.x * 0.5f - 40, p0.y + avail.y * 0.5f),
                    IM_COL32(120, 132, 145, 255), "无信号");
    }

    // ---- 左上角：名字 + 输出标记 + ★模式徽标 ----
    //
    // ★ 模式必须**画在脸上**（用户 2026-09-12：「触发模式和连续模式，
    //   每个相机的状态要严格通报，让其他模块都知道，不然很麻烦」）。
    //   取帧策略是按模式分流的（触发=一帧不丢 / 连续=只留最新），
    //   这件事直接影响"会不会漏检"，所以操作员必须一眼看得出这一路是什么模式、
    //   以及它现在是"一帧不丢"还是"只留最新"。
    {
        // ★ 说**准确**的模式名，别把"硬触发"和"软触发"混成一个"触发"：
        //   现场生产是**硬触发**（板卡 DOUT 打脉冲 → 相机 LINE0），
        //   软触发是点一下出一帧的调试手段 —— 两者语义不同，徽标上要分得清。
        //   `modeName()` 给的就是"连续 / 软触发 / 硬触发"。
        const CameraConfig& cc0 = rt.cameraConfig(index);
        const bool trig = cc0.triggerEnabled;
        char modeBuf[64];
        std::snprintf(modeBuf, sizeof(modeBuf), "%s · %s", cc0.modeName(),
                      trig ? "一帧不丢" : "只留最新");
        const char* modeTxt = modeBuf;
        const ImU32 modeCol = trig ? IM_COL32(120, 220, 160, 255)   // 触发=绿（生产语义）
                                   : IM_COL32(235, 185, 90, 255);   // 连续=琥珀（调试语义）

        const ImVec2 ns = ImGui::CalcTextSize(c.name.c_str());
        const ImVec2 ms = ImGui::CalcTextSize(modeTxt);
        float w = ns.x + 14.0f + ms.x + 14.0f;
        if (c.hasOutput)
            w += 54.0f;

        dl->AddRectFilled(ImVec2(p0.x, p0.y), ImVec2(p0.x + w, p0.y + 24),
                          IM_COL32(0, 0, 0, 140));
        dl->AddText(ImVec2(p0.x + 6, p0.y + 4),
                    c.hasOutput ? IM_COL32(120, 220, 160, 255) : IM_COL32(190, 200, 210, 255),
                    c.name.c_str());
        dl->AddText(ImVec2(p0.x + 6 + ns.x + 12, p0.y + 4), modeCol, modeTxt);
        if (c.hasOutput)
            dl->AddText(ImVec2(p0.x + 6 + ns.x + 12 + ms.x + 12, p0.y + 4),
                        IM_COL32(120, 220, 160, 255), "· 输出");
    }

    // ---- 右上角：队列水位与背压（第 14 条的可观测性）----
    if (pipe)
    {
        const CameraPipeline::Stats st = pipe->stats();
        char buf[160];
        // ★ 「跳」= 连续模式下被"只留最新"主动跳过的帧数（触发模式恒 0）。
        //   它和「丢」（相机侧丢帧）分开显示：丢是**故障**要查，跳是**调试模式的取舍**。
        // ★ 触发模式下「丢」= **真丢帧**（触发了没拿到图，那几颗料没被检过）；
        //   连续模式下没有触发这回事，同一个计数只是"相机自己跳了号"，
        //   **不是丢帧** —— 所以那里改叫「漏」，免得把两件事混成一个数。
        const bool trigMode = rt.cameraConfig(index).triggerEnabled;
        std::snprintf(buf, sizeof(buf), "F%llu  Q%zu  BP%llu  %s%llu  跳%llu  堵%llu  %lluus",
                      static_cast<unsigned long long>(st.lastFrameId),
                      st.queueDepth,
                      static_cast<unsigned long long>(st.backpressure),
                      trigMode ? "丢" : "漏",
                      static_cast<unsigned long long>(trigMode ? st.dropped : st.camGap),
                      static_cast<unsigned long long>(st.decimated),
                      static_cast<unsigned long long>(st.callbackSlow),
                      static_cast<unsigned long long>(st.lastCostUs));
        // ★ 挪到**右下角** —— 右上角让给大号 NG/OK 结论（用户要求）
        // ★ 触发模式下再补一行**对账**：板卡打了多少次触发 vs 我们实收多少帧。
        //   用户 2026-09-12：「只有触发状态下，才有这个『触发多少次、实收多少』显示」。
        //
        //   为什么这行比"帧号跳号"更硬：帧号是**相机自报**（依赖"一次触发一帧"）；
        //   板卡计数是**外部事实** —— 它打了 N 发，我们只收到 M 帧，差的就是
        //   **过了工位却没被检过的料**。而且它跟帧率变不变毫无关系。
        char recon[192] = {};
        if (trigMode)
        {
            const BoardStatus bs = rt.motion().lastStatus();
            const unsigned long trig = (index < kMaxCameraSlots) ? bs.cameraTrig[index] : 0UL;
            const unsigned long got  = static_cast<unsigned long>(st.delivered);
            const long diff = static_cast<long>(trig) - static_cast<long>(got);
            std::snprintf(recon, sizeof(recon), "板卡触发 %lu   实收 %lu   差 %ld",
                          trig, got, diff);
        }

        const ImVec2 ts = ImGui::CalcTextSize(buf);
        dl->AddRectFilled(ImVec2(p1.x - ts.x - 12, p1.y - 22), ImVec2(p1.x, p1.y),
                          IM_COL32(0, 0, 0, 130));
        const bool hot = (st.backpressure > 0) || (st.dropped > 0);
        dl->AddText(ImVec2(p1.x - ts.x - 6, p1.y - 20),
                    hot ? IM_COL32(235, 175, 70, 255) : IM_COL32(150, 165, 180, 255), buf);

        if (trigMode && recon[0] != 0)
        {
            const ImVec2 rs = ImGui::CalcTextSize(recon);
            dl->AddRectFilled(ImVec2(p1.x - rs.x - 12, p1.y - 42), ImVec2(p1.x, p1.y - 22),
                              IM_COL32(0, 0, 0, 140));
            // 差 != 0 说明有料没被拍到 —— 用醒目色
            const long diff = static_cast<long>(
                (index < kMaxCameraSlots ? rt.motion().lastStatus().cameraTrig[index] : 0UL)) -
                static_cast<long>(st.delivered);
            dl->AddText(ImVec2(p1.x - rs.x - 6, p1.y - 40),
                        (diff != 0) ? IM_COL32(235, 120, 70, 255) : IM_COL32(150, 190, 160, 255),
                        recon);
        }
    }

    // ---- 右键菜单（第 6 条）----
    if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
    {
        selected_ = index;
        ImGui::OpenPopup("##canvas_menu");
    }
    drawContextMenu(index);

    ImGui::SetCursorScreenPos(ImVec2(p0.x + 8.0f, p0.y + avail.y - 28.0f));
    bool saveChanged = false;
    saveChanged |= ImGui::Checkbox("原图", &c.saveOriginal);
    ImGui::SameLine();
    saveChanged |= ImGui::Checkbox("OK", &c.saveOk);
    ImGui::SameLine();
    saveChanged |= ImGui::Checkbox("NG", &c.saveNg);
    if (saveChanged)
    {
        rt.setImageSaveFlags(index, c.saveOriginal, c.saveOk, c.saveNg);
        if (App* app = App::instance())
            app->savePageConfig(Runtime::CfgCamera);
    }

    ImGui::EndChild();
    ImGui::PopID();
}

void RunPage::drawContextMenu(int index)
{
    Canvas& c = *canvases_[static_cast<size_t>(index)];

    if (!ImGui::BeginPopup("##canvas_menu"))
        return;

    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextUnformatted(c.name.c_str());
    ImGui::PopStyleColor();
    ImGui::Separator();

    // 先把焦点切到这台相机，设置页就会打开这一台的配置
    if (ImGui::MenuItem("设置相机"))
    {
        Runtime::get().setFocusedCamera(index);
        App::instance()->switchPageById("camera");
    }
    if (ImGui::MenuItem("设置算法"))
    {
        Runtime::get().setFocusedCamera(index);
        App::instance()->switchPageById("algorithm");
    }
    ImGui::Separator();
    if (ImGui::MenuItem("保存图像"))
    {
        Runtime& rt = Runtime::get();
        CameraPipeline* p = rt.pipeline(index);
        ImageBufferPtr img = p ? p->latestImage() : nullptr;
        if (img && !img->mat.empty())
        {
            char path[128];
            std::snprintf(path, sizeof(path), "capture_cam%d_f%llu.png", index + 1,
                          static_cast<unsigned long long>(p->stats().lastFrameId));
            const bool ok = cv::imwrite(sysPath(path), img->mat);
            App::instance()->setStatus(ok ? (std::string("已保存 ") + path)
                                          : (std::string("保存失败 ") + path));
        }
        else
        {
            App::instance()->setStatus("保存图像：当前无画面");
        }
    }
    ImGui::Separator();
    if (ImGui::MenuItem("复位视图"))
    {
        c.zoom = 1.0f;
        c.pan = ImVec2(0, 0);
    }

    ImGui::EndPopup();
}

} // namespace yj
