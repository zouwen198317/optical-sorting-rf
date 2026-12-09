#include "ui/camera_page.h"

#include <cstdio>
#include <cstring>

#include "app/app.h"
#include "app/theme.h"
#include "core/camera/cam_ds.h"
#include "core/camera/cam_haik.h"
#include "core/camera/cam_mind.h"
#include "core/runtime.h"
#include "ui/ui_common.h"

namespace yj {

void CameraPage::onActivated()
{
    // 从画布右键进来时，Runtime 已经把焦点切到那台相机了
    selected_ = Runtime::get().focusedCamera();
    // ★ 这次进入逐段记日志：万一卡死，日志最后一条就是卡在哪一段。
    traceOnce_ = true;
}

void CameraPage::draw()
{
    // ★ 逐段留痕（只在刚进这一页的那一帧记）：
    //   卡死时不返回 → RAII 析构不执行 → 只有"进入某段"的痕迹能留下。
    //   日志最后一条 = **卡在哪一段**。
    const bool trace = traceOnce_;
    auto mark = [trace](const char* step) { if (trace) ui::perf::note(step); };

    mark("  相机页/1 进入 draw");
    ui::SlowGuard sgPage("相机设置页 整页");

    mark("  相机页/2 saveBar");
    ui::saveBar("相机设置（台数/厂商/每台设备/触发/曝光等）", Runtime::CfgCamera);

    mark("  相机页/3 pageTitle");
    ui::pageTitle("相机设置", "回调驱动 · 连续与触发走同一条回调 · 带输出相机负责触发统计并给运控发 OK/NG");

    mark("  相机页/4 drawList 开始");
    drawList();
    mark("  相机页/5 drawList 结束");
    ImGui::SameLine();
    ImGui::BeginChild("##cam_detail", ImVec2(0, 0), ImGuiChildFlags_Borders);
    drawDetail();
    ImGui::EndChild();
}

void CameraPage::drawList()
{
    ImGui::BeginChild("##cam_list", ImVec2(350.0f, 0), ImGuiChildFlags_Borders);

    Runtime& rt0 = Runtime::get();

    // ---- 相机来源 ----
    // ★ 「合成台架」和「打开真实相机」两个按钮**都删了**（用户 2026-09-12：
    //   「打开真实相机，这个要删除吧，没有仿真这一说」）。
    //   产品里**只有真机相机这一条路**，没有可切的东西 —— 留个按钮只会让人以为
    //   还有别的模式。相机在「初始化」/「默认加载」时就打开了。
    {
        ImGui::TextDisabled("真机相机（无仿真）。相机的打开在「初始化」时完成。");

        ImGui::SameLine();
        if (CameraHaik::probeSdk())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
            ImGui::TextUnformatted("海康SDK✓");
        }
        else
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
            ImGui::TextUnformatted("海康SDK✗");
        }
        ImGui::PopStyleColor();

        ImGui::SameLine();
        if (CameraMind::probeSdk())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
            ImGui::TextUnformatted("迈德微视SDK✓");
        }
        else
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
            ImGui::TextUnformatted("迈德微视SDK✗");
        }
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (CameraDs::probeSdk())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
            ImGui::TextUnformatted("度申SDK✓");
        }
        else
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
            ImGui::TextUnformatted("度申SDK✗");
        }
        ImGui::PopStyleColor();

        // 开不起来的相机要摆在明面上（合并成一条，不再分"真机/台架"两种说法 —— 只有真机）
        if (!rt0.lastCameraError().empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::ngColor());
            ImGui::TextWrapped("未能打开的相机：%s", rt0.lastCameraError().c_str());
            ImGui::PopStyleColor();
        }
        ImGui::Dummy(ImVec2(0, 4));
    }

    // 相机数是可变的：现场 1~10 台都可能
    int count = rt0.cameraCount();
    ImGui::SetNextItemWidth(120);
    if (ui::inputInt("相机数量", &count))
        rt0.setCameraCount(count);
    ImGui::SameLine();
    ImGui::TextDisabled("(1 ~ %d)", Runtime::kMaxCameras);

    if (ImGui::Button("添加相机", ImVec2(160, 40)))
        addCamera(false);
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, theme::okColor());
    if (ImGui::Button("添加带输出相机", ImVec2(160, 40)))
        addCamera(true);
    ImGui::PopStyleColor();

    ImGui::SameLine();
    ImGui::BeginDisabled(rt0.cameraCount() <= 1);
    if (ImGui::Button("删除选中", ImVec2(110, 40)))
    {
        rt0.removeCamera(selected_);
        if (selected_ >= rt0.cameraCount())
            selected_ = rt0.cameraCount() - 1;
        App::instance()->setStatus("已删除相机");
    }
    ImGui::EndDisabled();

    ImGui::Dummy(ImVec2(0, 4));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 4));

    for (int i = 0; i < rt0.cameraCount(); ++i)
    {
        ImGui::PushID(i);
        const CameraConfig& c = rt0.cameraConfig(i);
        if (ImGui::Selectable(c.name.c_str(), i == selected_, 0, ImVec2(0, 28)))
            selected_ = i;

        ImGui::SameLine(200);
        ImGui::PushStyleColor(ImGuiCol_Text,
                              c.triggerEnabled ? theme::warnColor() : theme::idleColor());
        ImGui::TextUnformatted(c.triggerEnabled ? "触发" : "连续");
        ImGui::PopStyleColor();

        if (c.hasOutput)
        {
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
            ImGui::TextUnformatted("输出");
            ImGui::PopStyleColor();
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
}

void CameraPage::addCamera(bool withOutput)
{
    Runtime::get().addCamera(withOutput);
    selected_ = Runtime::get().cameraCount() - 1;
    App::instance()->setStatus(std::string("已添加") + (withOutput ? "带输出" : "") + "相机");
}

void CameraPage::drawDetail()
{
    Runtime& rt = Runtime::get();
    if (rt.cameraCount() == 0)
    {
        ImGui::TextUnformatted("（无相机，请先添加）");
        return;
    }
    if (selected_ < 0 || selected_ >= rt.cameraCount())
        selected_ = 0;

    CameraConfig& c = rt.cameraConfigMutable(selected_);

    ui::SlowGuard sgDevice("  设备段");
    // ★ 设备列表刷新（**唯一**会真的枚举的地方之一，另一处是开机那一次）。
    //   用户 2026-09-12 把规则说清楚了：
    //   「开机扫描枚举一次，然后界面上刷新、根据厂商函数枚举一次，其余都不能实时枚举；
    //     枚举出来就选择哪个名称的相机就可以了」。
    if (ImGui::Button("刷新设备列表", ImVec2(150, 34)))
    {
        ui::SlowGuard sgRefresh("  刷新设备列表(枚举)");
        Runtime::get().availableCameras("海康", true);
        Runtime::get().availableCameras("度申", true);
        Runtime::get().availableCameras("迈德微视", true);
        const size_t n = Runtime::get().cachedCameras(c.vendor).size();
        App::instance()->setStatus("设备列表已刷新：" + std::to_string(n) + " 台");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("（开机扫过一次；列表为空就点刷新。选好名字 → 保存参数 → 重开软件生效）");

    ui::section("设备");
    {
        char buf[128];

        // ★ **从枚举到的真实设备里选**，不是手打名字。
        //   用户 2026-09-12：「相机1 到相机2 要可以设置选择哪个相机才行，
        //   不能相机1 然后配到后面的相机了」—— 手打名字一个字打错，
        //   这一路就会去开别的相机（或者干脆开不起来），而且看不出来。
        //   下拉里列的就是 MVS 里那些用户名（chUserDefinedName）；
        //   它同时是**打开设备用的标识**（按名字找设备），选完要重建链路才生效。
        {
            // ⚠ 用 cachedCameras（**绝不枚举**）。界面里任何地方都不许触发枚举 ——
            //   缓存没有就显示"点刷新"，这是 2026-09-12 那次卡死之后定下的规矩。
            const std::vector<std::string>& devs = Runtime::get().cachedCameras(c.vendor);

            ImGui::SetNextItemWidth(260);
            if (ImGui::BeginCombo("相机（从接着的设备里选）", c.serial.c_str()))
            {
                for (const std::string& d : devs)
                {
                    const bool sel = (d == c.serial);
                    // 同一个设备被别的槽位占了就标出来 —— 一台相机只能属于一个槽位
                    // 同一台相机允许配到多路（用户 2026-09-12 明确），所以不做唯一性检查
                    if (ImGui::Selectable(d.c_str(), sel))
                        c.serial = d;
                    if (sel)
                        ImGui::SetItemDefaultFocus();
                }
                if (devs.empty())
                    ImGui::TextDisabled("（列表是空的 —— 点上面的「刷新设备列表」）");
                ImGui::EndCombo();
            }
            ImGui::SameLine();
            if (devs.empty())
            {
                // 用户 2026-09-12：「不要主动去枚举，没有就提示、空白，要让手工自己刷新」
                ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
                ImGui::TextUnformatted("设备列表为空 —— 点上面「刷新设备列表」枚举一次");
                ImGui::PopStyleColor();
            }
            else
            {
                ImGui::TextDisabled("（接着的 %d 台）", static_cast<int>(devs.size()));
            }
        }

        // 写回相机本身：改的只是 G 的配置，MVS 客户端那边看不到；
        // 要点这个按钮才真的写进相机（DeviceUserID）。
        ImGui::SameLine();
        if (ImGui::Button("写入相机", ImVec2(110, 0)))
        {
            std::string err;
            if (Runtime::get().setCameraUserName(selected_, c.serial, &err))
                App::instance()->setStatus("相机名已写回：相机 " + std::to_string(selected_ + 1) +
                                           " -> " + c.serial);
            else
                App::instance()->setStatus("写回相机名失败：" + err);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("把当前名字写进相机本身（MVS 的 DeviceUserID）。\n"
                              "需要这台是真机且已经打开。改名后建议重建链路再继续。");

        // 现场目前只用两家：海康 与 度申。
        // 两者的后端实现在第二期接到 <src/core/camera/> 下，接口已经留好。
        int vendorCount = 0;
        const char* const* vendors = supportedVendors(&vendorCount);
        int vi = 0;
        for (int index = 0; index < vendorCount; ++index)
            if (c.vendor == vendors[index]) vi = index;
        ImGui::SetNextItemWidth(160);
        if (ImGui::Combo("厂商", &vi, vendors, vendorCount))
            c.vendor = vendors[vi];

        ImGui::SameLine();
        // ★ 如实提示：换厂商要重开才生效。原来这里只写"已接入的后端：海康 / 度申"，
        //   没有说"要重开" —— 与上面设备名下拉那条提示不在一处，用户会以为切完就换 SDK。
        ImGui::TextDisabled("（已接入的后端：海康 / 度申 / 迈德微视 —— 换厂商要保存参数 + 重开软件）");

        // ★ 不能直接绑 &c.hasOutput —— `rebuild()` 会用 `outputs_` **反向覆盖**
        //   camCfgs_[i].hasOutput，直接改配置的话下一次重建（加/删相机、读配置）
        //   就把它**悄悄抹掉**，而界面上勾还是勾着的。必须走 Runtime 的入口，
        //   它同时改 outputs_ 与 camCfgs_，并强制只允许一台带输出。
        {
            bool hasOut = c.hasOutput;
            if (ImGui::Checkbox("带输出（触发统计 + 给运控发 OK/NG）", &hasOut))
            {
                Runtime::get().setCameraHasOutput(selected_, hasOut);
                App::instance()->setStatus(hasOut
                    ? ("已把 " + c.name + " 设为带输出相机（只允许一台，其余的已自动取消）"
                       "—— 保存参数并重开软件后生效")
                    : ("已取消 " + c.name + " 的带输出标记 —— 保存参数并重开软件后生效"));
            }
            ImGui::SameLine();
            ImGui::TextDisabled("（保存参数 + 重开软件后生效）");
        }
    }

    drawMode();
    drawExposure();
    drawTransform();
    drawSyncAndDrop();
    // ★ 「调试注入」整段**已删除**（用户 2026-09-12：「生命注入/取消注入这两个按钮也去掉」）。
    //   它是给**合成台架**做丢帧/延迟注入调试用的，跟「不要仿真」这条方向冲突 ——
    //   产品里不该有「人为制造丢帧」的开关。
    //   合成相关的调试能力仍在 Runtime::injectDrop / setAlgoDelay 里，测试直接用，界面不暴露。

    ImGui::Dummy(ImVec2(0, 8));
    // ★ 「应用」按钮**已去掉** —— 相机参数（曝光/增益/触发模式/帧率）改了**立即生效**，
    //   由后台线程异步下发给相机 SDK，界面不会等它。
    //   用户 2026-09-12：「要马上见效的，怎么下面还有一个什么应用」。
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
        ImGui::TextUnformatted("相机参数改了立即生效（后台异步下发，界面不等 SDK）");
        ImGui::PopStyleColor();
    }
    ImGui::SameLine();
    if (ImGui::Button("连接测试", ImVec2(130, 36)))
        App::instance()->setStatus("连接测试：" + c.name + "（待接厂商 SDK）");

    // 这一帧走完了，说明没卡；不用再记
    if (traceOnce_)
    {
        ui::perf::note("  相机页/99 draw 正常走完");
        traceOnce_ = false;
    }
}

void CameraPage::drawMode()
{
    Runtime& rt = Runtime::get();
    CameraConfig& c = rt.cameraConfigMutable(selected_);

    ui::section("采集模式");

    // 连续 / 触发 两个大按钮，比下拉框直观
    const ImVec2 bs(150, 42);
    const bool cont = !c.triggerEnabled;

    // ★★★ 这两个按钮**必须下发**，否则就是最坑的一种假象：
    //   界面高亮显示"连续"，而相机**还在硬触发**里等脉冲 ——
    //   转盘不转就一帧都不出，运行画面全黑，而人会以为是链路坏了。
    //   用户 2026-09-12：「我相机设置，开始是触发的，我点击到连续，
    //   怎么运行画面都没有图像，哪里有没有同步好了吗」——就是这个。
    //
    //   ⚠ 历史上的教训：8ddd0e8 那次提交的 message 写着"两个按钮都紧跟一句
    //     applyCameraConfig"，但**那次 diff 根本没碰这两行**（它只删了注入段）。
    //     于是"已修复"被记进了文档，bug 却一直在。**改完要核对 diff，别信描述。**
    if (cont) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyle().Colors[ImGuiCol_HeaderActive]);
    if (ImGui::Button("连 续", bs))
    {
        // ★ 从**触发**切到**连续**要先确认 —— 这两者的语义差别很大：
        //   触发（生产）：每帧都判，**一帧不丢**
        //   连续（调试）：算法跟不上时**只处理最新帧**，中间的帧算法根本没看过
        //   所以连续模式**不能用于生产**（漏检）。切之前必须让人知道。
        if (c.triggerEnabled)
            askContinuous_ = true;      // 弹确认框
        else
            Runtime::get().applyCameraConfig(selected_);
    }
    if (cont) ImGui::PopStyleColor();

    // ---- 「触发 → 连续」的确认框 ----
    if (askContinuous_)
    {
        ImGui::OpenPopup("##ask_continuous");
        askContinuous_ = false;
    }
    if (ImGui::BeginPopupModal("##ask_continuous", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
        ImGui::TextUnformatted("要把这一路切到「连续」模式吗？");
        ImGui::PopStyleColor();
        ImGui::Separator();
        ImGui::TextUnformatted(
            "· 连续模式下，算法跟不上出图速度时**只处理最新帧**，\n"
            "  中间那些帧算法**根本没看过** —— 有缺陷也发现不了。\n"
            "· 所以连续模式**只用于调试 / 看现场，不能用于生产**。\n"
            "· 生产请用「触发」：每帧都判，一帧不丢。");
        ImGui::Dummy(ImVec2(0, 6));
        ImGui::PushStyleColor(ImGuiCol_Button, theme::warnColor());
        if (ImGui::Button("确认切到连续", ImVec2(160, 36)))
        {
            Runtime::get().cameraConfigMutable(selected_).triggerEnabled = false;
            Runtime::get().applyCameraConfig(selected_);
            App::instance()->setStatus("已切到连续模式（调试用）—— 记得调完切回触发");
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (ImGui::Button("取消", ImVec2(120, 36)))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    ImGui::SameLine();
    if (!cont) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyle().Colors[ImGuiCol_HeaderActive]);
    if (ImGui::Button("触 发", bs))
    {
        c.triggerEnabled = true;
        Runtime::get().applyCameraConfig(selected_);
    }
    if (!cont) ImGui::PopStyleColor();

    ImGui::SameLine();
    ImGui::TextDisabled(cont ? "相机自己按帧率出图" : "帧由脉冲决定");

    // ★ 连续模式下**常驻**一条醒目提示 —— 切的时候确认过一次还不够，
    //   因为"现在处于调试模式"这件事必须在整个使用期间都看得见
    //   （运行页也有对应的模式徽标，两边呼应）。
    if (cont)
    {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.85f, 0.63f, 0.24f, 0.20f));
        ImGui::BeginChild("##cont_warn", ImVec2(0, 40), ImGuiChildFlags_Borders);
        ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
        ImGui::TextWrapped("⚠ 当前是【连续（调试）】模式 —— 算法跟不上时只处理最新帧，"
                           "中间的帧不看。**生产请切回「触发」**（每帧都判，一帧不丢）。");
        ImGui::PopStyleColor();
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextWrapped("两种模式取图**走的是同一条回调**：连续模式是相机按帧率回调，"
                       "触发模式是收到脉冲后再回调。上层算法与显示完全感知不到区别，"
                       "所以切模式不会影响链路。");
    ImGui::PopStyleColor();

    if (c.triggerEnabled)
    {
        ImGui::Dummy(ImVec2(0, 4));

        // 软触发 / 硬触发
        ImGui::TextUnformatted("触发源");
        ImGui::SameLine(120);
        if (ImGui::RadioButton("硬触发（板卡脉冲）", !c.softwareTrigger))
        {
            c.softwareTrigger = false;
            Runtime::get().applyCameraConfig(selected_);
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("软触发（软件放行）", c.softwareTrigger))
        {
            c.softwareTrigger = true;
            Runtime::get().applyCameraConfig(selected_);
        }

        if (c.softwareTrigger)
        {
            if (ImGui::Button("软触发一次", ImVec2(140, 32)))
            {
                if (ICamera* cam = rt.camera(selected_))
                    cam->softTrigger();
            }
        }
        else
        {
            ImGui::SetNextItemWidth(160);
            if (ui::inputInt("触发输入线", &c.triggerLine))
                Runtime::get().applyCameraConfig(selected_);

            const char* types[] = {"下降沿", "低电平", "上升沿", "高电平"};
            int ti = c.triggerInputType - 1;
            if (ti < 0 || ti > 3) ti = 2;
            ImGui::SetNextItemWidth(160);
            if (ImGui::Combo("触发输入类型", &ti, types, 4))
            {
                c.triggerInputType = ti + 1;
                Runtime::get().applyCameraConfig(selected_);
            }

            ImGui::SetNextItemWidth(160);
            const bool frameCountChanged = ui::inputInt("单次触发帧数", &c.framesPerTrigger);
            if (c.framesPerTrigger < 1) c.framesPerTrigger = 1;
            if (frameCountChanged && c.vendor == "迈德微视")
                Runtime::get().applyCameraConfig(selected_);
            // ⚠ 如实说明：这个值**没有下发给真机**（真机的等效节点是
            //   AcquisitionBurstFrameCount，还没接）。现在只有合成台架读它。
            //   标出来，免得又成一个"界面能改、相机不理"的死控件。
            ImGui::SameLine();
            ImGui::TextDisabled(c.vendor == "迈德微视"
                ? "（通过 SDK 下发单次触发帧数）" : "（仅台架用，未下发给真机）");

            ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
            ImGui::Text("当前脉冲号：%llu",
                        static_cast<unsigned long long>(rt.triggerBus().currentTick()));
            ImGui::PopStyleColor();
        }
    }
    else
    {
        ImGui::SetNextItemWidth(160);
        if (ui::inputDouble("帧率 (fps)", &c.frameRate, "%.1f"))
            Runtime::get().applyCameraConfig(selected_);
        if (c.frameRate < 1.0) c.frameRate = 1.0;
    }
}

void CameraPage::drawExposure()
{
    CameraConfig& c = Runtime::get().cameraConfigMutable(selected_);

    ui::section("曝光与增益");
    {
        // ★ 改了就**立即生效**（异步下发），所以**没有「应用」按钮**。
        //   用户 2026-09-12：「我点击更改曝光时间和增益，要马上见效的，
        //   怎么下面还有一个什么应用」。
        bool changed = false;
        changed |= ImGui::Checkbox("自动曝光", &c.autoExposure);
        ImGui::BeginDisabled(c.autoExposure);
        ImGui::SetNextItemWidth(180);
        // InputDouble/InputFloat 带 step 时**自带 +/- 按钮**（DragFloat 没有）——
        // 用户要的"加减按钮"就是这个。增益原来用的 DragFloat，所以一个按钮都没有。
        changed |= ui::inputDouble("曝光 (us)", &c.exposureUs, "%.0f");
        ImGui::EndDisabled();

        ImGui::SetNextItemWidth(180);
        changed |= ui::inputFloat("模拟增益", &c.analogGain, "%.1f");
        if (c.analogGain < 0.0f) c.analogGain = 0.0f;

        // ★ 白平衡原来在这块**外面** —— 改了不触发下发。
        //   （而且相机侧当时也根本没发它，等于是个纯画着玩的控件。）
        const char* awb[] = {"关闭", "一次", "连续"};
        ImGui::SetNextItemWidth(180);
        changed |= ImGui::Combo("白平衡", &c.awbOperation, awb, 3);

        if (changed)
            Runtime::get().applyCameraConfig(selected_);
    }

    ui::section("图像保存");
    {
        bool changed = false;
        changed |= ImGui::Checkbox("保存原图", &c.saveOriginal);
        ImGui::SameLine();
        changed |= ImGui::Checkbox("保存 OK", &c.saveOk);
        ImGui::SameLine();
        changed |= ImGui::Checkbox("保存 NG", &c.saveNg);
        if (changed)
        {
            Runtime::get().setImageSaveFlags(selected_, c.saveOriginal, c.saveOk, c.saveNg);
            App::instance()->savePageConfig(Runtime::CfgCamera);
        }
    }
}

void CameraPage::drawTransform()
{
    CameraConfig& c = Runtime::get().cameraConfigMutable(selected_);

    ui::section("图像变换");
    {
        // 用户 2026-09-12：「相机设置增加旋转 90/180/270 度、左右/上下镜像」。
        //
        // ★ 这里改的是**像素本身**（做在流水线入口），所以：
        //     · 运行画面看到的就是变换后的图
        //     · 算法判定、ROI、以及「保存图像」用的**也是同一张图**
        //   刻意**不**用"显示层翻转"那种做法 —— 那会变成画面转了、判定没转。
        //
        // ⚠ 转换之后 **ROI 的坐标含义跟着变**（ROI 是画在这张图上的），
        //   需要到「算法设置」页**人工调整 ROI 数值**。
        bool changed = false;

        const char* rot[] = {"0°", "90°（顺时针）", "180°", "270°（顺时针）"};
        int ri = c.imageXform.rotation / 90;          // 0..3
        if (ri < 0 || ri > 3) ri = 0;
        ImGui::SetNextItemWidth(200);
        if (ImGui::Combo("旋转", &ri, rot, 4))
        {
            c.imageXform.rotation = ri * 90;
            changed = true;
        }

        changed |= ImGui::Checkbox("左右镜像", &c.imageXform.mirrorH);
        ImGui::SameLine();
        changed |= ImGui::Checkbox("上下镜像", &c.imageXform.mirrorV);

        // 先镜像后旋转 —— 顺序写进界面，免得两处理解不一致
        ImGui::TextDisabled("顺序：先镜像，再旋转");
        if (c.imageXform.rotation == 90 || c.imageXform.rotation == 270)
            ImGui::TextDisabled("90°/270° 会交换宽高，画面按新宽高自适应");

        if (!c.imageXform.isIdentity())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
            ImGui::TextWrapped("已开启图像变换 —— 算法设置页的 ROI 坐标含义随之改变，请人工确认。");
            ImGui::PopStyleColor();
            ImGui::SameLine();
            if (ImGui::SmallButton("复位变换"))
            {
                c.imageXform = ImageTransform{};
                changed = true;
            }
        }

        if (changed)
            Runtime::get().applyCameraConfig(selected_);
    }

}

void CameraPage::drawSyncAndDrop()
{
    Runtime& rt = Runtime::get();

    ui::section("同步与丢帧（第 21 条）");

    int timeoutMs = rt.aggregator().config().timeoutMs;
    ImGui::SetNextItemWidth(160);
    if (ui::inputInt("超时窗口 (ms)", &timeoutMs))
        rt.aggregator().setTimeoutMs(timeoutMs < 0 ? 0 : timeoutMs);
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("末相机算完时前序相机通常已就绪，正常路径不等待；\n"
                          "缺少当前 FIFO 序号时按 NG，并只在首页显示软件告警，不自动停机。");

    ImGui::TextDisabled("缺票处理：按 NG + 首页告警（不发送报警灯信号，不自动停机）");

    CameraPipeline* p = rt.pipeline(selected_);
    if (p)
    {
        const CameraPipeline::Stats st = p->stats();
        ImGui::Dummy(ImVec2(0, 4));
        ImGui::Text("交付 %llu   丢帧 %llu   已处理 %llu   帧队列 %zu   结果队列 %zu   背压 %llu",
                    static_cast<unsigned long long>(st.delivered),
                    static_cast<unsigned long long>(st.dropped),
                    static_cast<unsigned long long>(st.processed),
                    st.queueDepth, st.resultDepth,
                    static_cast<unsigned long long>(st.backpressure));
        if (st.dropped > 0)
        {
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, theme::ngColor());
            ImGui::TextUnformatted("  ⚠ 有丢帧");
            ImGui::PopStyleColor();
        }
    }
}


} // namespace yj
