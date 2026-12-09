#include "ui/algorithm_page.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "app/app.h"
#include "app/file_dialog.h"
#include "app/theme.h"
#include "core/common.h"   // coreLog
#include "core/infer/model_path.h"
#include "core/runtime.h"
#include "core/win_path.h"   // 窄字符文件接口要过 sysPath()
#include "ui/judged_overlay.h"
#include "ui/ui_common.h"

namespace yj {

void AlgorithmPage::onActivated()
{
    // 从画布右键进来时，Runtime 已经把焦点切到那台相机了
    cam_ = Runtime::get().focusedCamera();
}

void AlgorithmPage::draw()
{
    ui::saveBar("算法设置（模型/阈值/类别过滤/ROI）", Runtime::CfgAlgorithm);
    Runtime& rt = Runtime::get();

    ui::pageTitle("算法设置", "每台相机各自一套算法、模型、过滤与 ROI");

    drawCameraTabs();

    if (rt.cameraCount() == 0 || cam_ < 0 || cam_ >= rt.cameraCount())
    {
        ImGui::TextUnformatted("（没有相机）");
        return;
    }

    AlgorithmConfig& a = rt.algorithmConfigMutable(cam_);
    const CameraConfig& cc = rt.cameraConfig(cam_);

    ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
    ImGui::Text("正在编辑：%s", cc.name.c_str());
    ImGui::PopStyleColor();
    if (cc.hasOutput)
    {
        ImGui::SameLine();
        ImGui::TextDisabled("（带输出相机）");
    }
    ImGui::Dummy(ImVec2(0, 4));

    drawModel();
    drawThresholds();
    drawClassRules();
    drawRois();

    // ★ 最后放图像视图 —— 用户 2026-09-12：
    //   「最后有地方显示一张图，不然我 roi 都不知道放哪里」。
    drawRoiCanvas();

    ImGui::Dummy(ImVec2(0, 8));
    // ★ 名字从「保存并应用本相机算法」改成「应用修改」。
    //   用户 2026-09-12：「里面有个保存并应用本相机算法，也点击了都没有用，
    //   这个改名叫应用修改，**不能叫保存，顶部已经有一个保存了**」。
    //   他说得对：顶部那个「保存参数」才是存盘，这个按钮只是把改好的配置
    //   推给流水线去跑 —— 叫"保存"会让人以为它才是存盘的那个。
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.36f, 0.45f, 1.0f));
    if (ImGui::Button("应用修改", ImVec2(210, 38)))
    {
        rt.applyAlgorithmConfig(cam_);
        App::instance()->setStatus("已把本相机的算法修改推给流水线生效（存盘请点顶部的「保存参数」）");
    }
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("把当前这套参数**推给流水线**立刻生效。\n"
                          "注意它**不写盘** —— 要保存到产品配置请点顶部的「保存参数」。");
    ImGui::SameLine();
    if (ImGui::Button("复制到所有相机", ImVec2(160, 38)))
    {
        const AlgorithmConfig src = a;
        for (int i = 0; i < rt.cameraCount(); ++i)
        {
            if (i == cam_) continue;
            rt.algorithmConfigMutable(i) = src;
            rt.applyAlgorithmConfig(i);
        }
        App::instance()->setStatus("已把本相机算法参数复制到其余相机");
    }
}

void AlgorithmPage::drawCameraTabs()
{
    Runtime& rt = Runtime::get();
    const int n = rt.cameraCount();
    if (n <= 0)
        return;

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(16, 8));
    for (int i = 0; i < n; ++i)
    {
        const CameraConfig& cc = rt.cameraConfig(i);
        char label[80];
        std::snprintf(label, sizeof(label), "%s%s", cc.name.c_str(),
                      cc.hasOutput ? " ★" : "");

        if (i > 0)
            ImGui::SameLine();

        const bool active = (i == cam_);
        ImGui::PushStyleColor(ImGuiCol_Button,
                              active ? ImGui::GetStyle().Colors[ImGuiCol_HeaderActive]
                                     : ImVec4(0.16f, 0.18f, 0.21f, 1.0f));
        if (ImGui::Button(label, ImVec2(108, 34)))
        {
            cam_ = i;
            // ★★ 留痕（2026-09-21）：用户报「算法页点不同相机、删 ROI 会卡死/闪退，
            //    特别是 4 5 6 号相机」。崩溃/卡死时第一个要问的就是"当时在哪台、共几台"——
            //    而 `ui_perf.log` 里原来**一句都没有**，只能靠猜。
            //    顺手把几个"按相机"的数组长度一起打出来：这类"前几台好、后几台崩"
            //    最常见的就是**某个数组没跟着相机数一起长**，长度不相等时日志里当场看得见
            //    （`algorithmConfigMutable` 会按需补齐 algos_，所以它最容易和别人不等）。
            const Runtime::Sizes sz = rt.sizes();
            char lb[288];
            std::snprintf(lb, sizeof(lb),
                          "[算法页] 切到相机%d（共%d台）｜algos=%d camCfgs=%d pipes=%d cameras=%d 底图=%d%s",
                          i + 1, n, sz.algos, sz.camCfgs, sz.pipes, sz.cameras, sz.baseImg,
                          (sz.algos == sz.camCfgs && sz.camCfgs == sz.pipes &&
                           sz.pipes == sz.cameras)
                              ? ""
                              : "  ★★ 长度不一致！");
            coreLog(lb);
        }
        ImGui::PopStyleColor();
    }
    ImGui::PopStyleVar();
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::TextDisabled("★ = 带输出相机（触发统计并给运控发 OK/NG）");
    ImGui::Dummy(ImVec2(0, 2));
}

void AlgorithmPage::drawModel()
{
    AlgorithmConfig& a = Runtime::get().algorithmConfigMutable(cam_);

    ui::section("模型");
    {
        // ★ 挤成一行。用户 2026-09-12：「算法设置里，很多都可以一行就放得下，
        //   为什么拆几行」。
        ImGui::Checkbox("启用本相机算法", &a.enabled);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("勾上 = 这台一直算（有帧就算，跟点不点「开始」无关）；不勾 = 这台完全不处理（画面照出，但没有判定结果）。");

        // ★ 本工程（RF 专用）只有一个算法 —— 用户 2026-09-15：
        //   「如果移植过去，那就没有打勾这个说法了，**直接就是 rf 的算法**，
        //   **不要把 yolo 那套混进来了**」。
        //   所以这里**没有打勾、也没有「推理方式」下拉** ——
        //   那两个都是「imgui_yj 里选哪个算法」才需要的东西，在这里会变成死控件。
        //   （底下的分派也相应地只有 RF 一条路 —— 见 stub_detector.cpp。）
        const char* algos[] = {"RF 检测模型"};
        int algoIdx = 0;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(180);
        ImGui::BeginDisabled(true);   // 只有一种，不让点（保留位置：以后加算法就在这里）
        ImGui::Combo("算法", &algoIdx, algos, 1);
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("本工程专用于 RF 算法，只有这一种。");

        ImGui::SameLine();
        // ★★ 这一格原来是个**死控件**：全工程只有"存盘"和"显示"读它，
        //    **推理根本不看它** —— 真正的尺寸是**引擎从模型文件里读出来的**。
        //    用户 2026-09-15 问过：「模型尺寸不一定都是 640，有可能是其他比如 512，
        //    这个是加载模型要填写的，你这个是可以支持不同的模型尺寸的吧？」
        //    → **支持，而且不用填**：512 / 640 / 任意尺寸都跟着模型走。
        //    所以不再摆一个"填了没用"的输入框 —— 直接写清楚。
        //    （以后要在这里**显示模型真正的尺寸**，得让 IDetector 把 inputSize 报上来）
        ImGui::TextDisabled("输入尺寸：由模型自己决定（不用填）");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("推理尺寸是从**模型文件里读出来**的，512 / 640 / 其他尺寸都支持。\n"
                              "换成别的模型，它就跟着变 —— 所以不需要手填。");
    }

    drawModelFile();
    drawModelStatus();
}

// ★ 模型状态徽标：四态一眼看出，不再是一行小字、也不再靠字符串前缀判色。
void AlgorithmPage::drawModelStatus()
{
    Runtime& rt = Runtime::get();
    const CameraPipeline::ModelState st = rt.algorithmModelState(cam_);

    ImVec4      col  = theme::idleColor();
    std::string head = "未加载模型";
    switch (st)
    {
    case CameraPipeline::ModelState::Loaded:
        col  = theme::okColor();
        head = "模型已加载";
        break;
    case CameraPipeline::ModelState::Loading:
        // 动起来 —— 让人看出"还在载"而不是"卡住了"。载一次要几秒。
        col  = theme::warnColor();
        head = "正在加载模型" + std::string(static_cast<size_t>(static_cast<int>(ImGui::GetTime() * 2.0) % 4), '.');
        break;
    case CameraPipeline::ModelState::Failed:
        col  = theme::ngColor();
        head = "模型加载失败";
        break;
    case CameraPipeline::ModelState::BuiltinDemo:
        // ★★ 黄的、明说"不是模型" —— 用户 2026-09-15：
        //    「提示模型已加载，但运行的时候画面上那么多 defect_crack 0.15…我都没有这些类型」。
        //    以前这里是**绿的「模型已加载」**，而屏幕上跑的是桩造的演示目标。
        //    ⚠ 本工程只有 RF 一个后端，这一格是"模型到底真载上了没有"的唯一一眼判据。
        col  = theme::warnColor();
        head = "内置演示（不是模型）";
        break;
    case CameraPipeline::ModelState::NotLoaded:
    default:
        break;
    }

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(col.x, col.y, col.z, 0.16f));
    ImGui::BeginChild("##mstatus", ImVec2(0, 46), ImGuiChildFlags_Borders);

    const bool loading = (st == CameraPipeline::ModelState::Loading);
    if (loading)
        ImGui::BeginDisabled(true);

    ImGui::PushStyleColor(ImGuiCol_Text, col);
    if (App::instance() && App::instance()->fontTitle())
    {
        ImGui::PushFont(App::instance()->fontTitle());
        ImGui::TextUnformatted(("● " + head).c_str());
        ImGui::PopFont();
    }
    else
    {
        ImGui::TextUnformatted(("● " + head).c_str());
    }
    ImGui::PopStyleColor();

    ImGui::SameLine();
    ImGui::Dummy(ImVec2(14, 0));
    ImGui::SameLine();

    // 右侧跟一句"所以呢"：失败给原因，成功给类别概况
    if (st == CameraPipeline::ModelState::Failed)
    {
        ImGui::TextWrapped("%s", rt.algorithmModelStatus(cam_).c_str());
    }
    else if (st == CameraPipeline::ModelState::BuiltinDemo)
    {
        // ★ 把**为什么回退**原样说出来 —— 这是现场唯一能看到原因的地方
        //   （GUI 的 stdout/stderr 没人接；同一句也已经进了 ui_perf.log）。
        ImGui::TextWrapped("%s", rt.algorithmModelStatus(cam_).c_str());
        ImGui::TextDisabled("画面上会出现演示用的 defect_crack / defect_blob 等目标，**不是真实检测结果**");
    }
    else if (st == CameraPipeline::ModelState::Loaded)
    {
        // ★ 类别名**从来不是从模型里读的** —— 是模型**同文件夹**里的
        //   predefined_classes.txt（用户 2026-09-15：「本来就不从模型读的，
        //   是同一文件夹下面有一个 predefined_classes.txt，一般都配对出现，
        //   **没有才提示**」）。所以这里要点名那个文件，别再说"从模型读到"。
        if (classNames_.empty())
            ImGui::TextDisabled("类别未知（模型文件夹里没有 predefined_classes.txt，按编号配规则）");
        else
            ImGui::TextDisabled("共 %zu 类", classNames_.size());
    }
    else if (st == CameraPipeline::ModelState::NotLoaded)
    {
        ImGui::TextDisabled("选好模型文件夹后点「加载模型」");
    }

    if (loading)
        ImGui::EndDisabled();

    ImGui::EndChild();
    ImGui::PopStyleColor();
}

// 模型文件的管理：挑文件、打开所在文件夹、加载、看状态。
void AlgorithmPage::drawModelFile()
{
    Runtime& rt = Runtime::get();
    AlgorithmConfig& a = rt.algorithmConfigMutable(cam_);

    ui::section("模型文件");

    // ---- 第一行：路径 + 浏览（挤一行）----
    //
    // ★★ **只支持文件夹**（用户 2026-09-15：「那算法设置里面，那改成**只支持文件夹**
    //    加载模型」）。
    //
    //   所以这一格是**只读**的：路径只能由「浏览…」选文件夹产生，**手打不了**。
    //   为什么不让手打：手打能打出一个"文件路径"（老配置里存的 `.../best.trt`），
    //   于是又回到"文件夹还是文件"那条来回猜的路上 —— 而现场约定就是
    //   **一个文件夹，里面 best.trt + predefined_classes.txt**。
    //
    //   ⚠ 底层 `resolveModelFile()` **仍然认文件路径**（老配置不用改一行就能继续载），
    //     这里挡住的只是"新配一个模型"这件事 —— 两者不冲突。
    char buf[1024];
    std::snprintf(buf, sizeof(buf), "%s", a.modelPath.c_str());
    ImGui::SetNextItemWidth(560);
    ImGui::BeginDisabled(true);
    ImGui::InputText("模型文件夹", buf, sizeof(buf));
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("只读 —— 用右边的「浏览…」选文件夹。\n"
                          "文件夹里要放：best.trt（或 best.engine） + predefined_classes.txt");

    ImGui::SameLine();
    if (ImGui::Button("浏览…", ImVec2(90, 0)))
    {
        // ★★ 用户 2026-09-15：「**点击浏览，应该是选择文件夹而不是文件**。
        //    我会做成标准的 **best.trt** 和 **predefined_classes.txt** 类别文件，
        //    **没有这两个文件你就提示就可以了**」。
        //
        // 所以这里选的是**文件夹**，选完立刻检查那两个标准文件在不在；
        //   在 → 把**文件夹**存进 modelPath（引擎自己去找里面的 best.trt）
        //   不在 → 只提示，**不改**原来的路径（别把好的配置弄坏）
        std::string dir;
        if (filedlg::pickFolder("选择模型文件夹（里面要有 best.trt 和 predefined_classes.txt）",
                                dir))
        {
            std::string why;
            const std::string engine = resolveModelFile(dir, &why);
            // 类别文件就在**用户选的这个文件夹**里（不绕引擎那条路，直接查）
            std::string slashDir = dir;
            if (!slashDir.empty() && slashDir.back() != '/' && slashDir.back() != '\\')
                slashDir += '/';

            if (engine.empty())
            {
                pickHint_ = "★ " + why;
                App::instance()->setStatus(pickHint_);
            }
            else if (!fileExistsAt(slashDir + "predefined_classes.txt"))
            {
                // 引擎找得到、类别文件没有 —— 也提示（用户明确要求"这两个文件"）
                pickHint_ = "★ 这个文件夹里没有 predefined_classes.txt（类别文件）—— "
                            "模型文件夹里要放 best.trt 和 predefined_classes.txt";
                App::instance()->setStatus(pickHint_);
            }
            else
            {
                a.modelPath = dir;      // ★ 存**文件夹**，不是文件
                pickHint_.clear();
                App::instance()->setStatus("已选模型文件夹：" + dir);
                {
                    // ★ 记下来（2026-09-15）：用户报"点了加载模型没有任何反应"，
                    //   而日志里**一条都没有** —— 分不清是"没选上"还是"没点着"。
                    //   选了/没选**都留一行**，这种问题下次一眼就能定位。
                    char lb[768];
                    std::snprintf(lb, sizeof(lb), "[算法页] 选了模型文件夹：%s", dir.c_str());
                    coreLog(lb);
                }
            }
        }
        else
        {
            coreLog("[算法页] 「浏览…」没拿到文件夹（用户取消，或那次对话框没弹出来）");
        }
    }

    // 选失败的原因**留在页面上**（状态栏那句话会被后面的操作顶掉，看不到）
    if (!pickHint_.empty())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::ngColor());
        ImGui::TextWrapped("%s", pickHint_.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::SameLine();
    if (ImGui::Button("打开所在文件夹", ImVec2(140, 0)))
    {
        if (!a.modelPath.empty())
            filedlg::revealInExplorer(a.modelPath);
        else
            App::instance()->setStatus("还没设模型路径");
    }

    // ---- 第二行：加载 / 卸载 ----
    ImGui::PushStyleColor(ImGuiCol_Button, theme::okColor());
    if (ImGui::Button("加载模型", ImVec2(150, 38)))
    {
        std::string err;
        const bool ok = rt.loadAlgorithmModel(cam_, &err);
        // ★ 原来是"点完立刻报「模型已加载」"——而真正的载入是**异步**的，
        //   它当时只验证了"文件能被 fopen"。文案与事实不同步，是最误导人的那种。
        //   现在如实说"已开始加载"，到底成没成看上面的状态徽标。
        App::instance()->setStatus(ok ? ("已开始加载模型：" + a.modelPath)
                                      : ("模型加载失败：" + err));
        {
            // ★**点没点着、为什么没开始**都要留痕（2026-09-15：用户报"没有任何反应"，
            //   而日志里一条都没有 —— 那就没法判断到底是哪一步断的）。
            //   注意这里只说明"点着了 + 预校验过没过"；**真正载没载上**
            //   由 `[模型] …` 那几行说（在 recordDetectorResult 里）。
            char lb[1024];
            std::snprintf(lb, sizeof(lb), "[算法页] 点了「加载模型」相机%d 路径=「%s」→ %s%s",
                          cam_ + 1, a.modelPath.c_str(),
                          ok ? "预校验通过，已交给后台载入" : "**没开始载**：",
                          ok ? "" : err.c_str());
            coreLog(lb);
        }
    }
    ImGui::PopStyleColor();
    ImGui::SameLine();
    if (ImGui::Button("卸载", ImVec2(100, 38)))
    {
        std::string err;
        rt.unloadAlgorithmModel(cam_, &err);
        App::instance()->setStatus("已卸载模型（改回内置检测）");
    }

    // ---- 类别名快照（**只取值、不再单独显示一块表**）----
    //
    // ★★ 用户 2026-09-15：「那个**类别表可以不要**，**类别过滤里面本来就有类别**」。
    //    确实重复了：下面「类别过滤」那张表第一列就是类别名，这里再列一遍纯属占地方。
    //
    //    ⚠ 但这一行**必须留着** —— 上面那个模型徽标（`drawModelStatus`）要用它
    //      判断「共 N 类」还是「类别未知（模型文件夹里没有 predefined_classes.txt）」。
    //       它是**从检测器真实读到的那一份**，不是页面自己去读文件（那是老毛病：
    //       页面和检测器认的候选清单不一样，会"界面显示 3 类、实际跑 class_0/1/2"）。
    classNames_ = rt.algorithmClassNames(cam_);

    // ★★ **实际出图尺寸**（用户 2026-09-15）：
    //    「**肯定是按实际尺寸图像预热吧**，但有个问题，**你怎么知道实际尺寸的多少**，
    //      所以，**在算法那里得用户填入实际图像尺寸**」。
    //
    //    它是**预热**用的：载完模型拿一张这个尺寸的黑图先空跑几遍，
    //    把 CUDA 上下文 / cuDNN 按形状选核 / 显存分配这些一次性的钱
    //    在**准备阶段**付掉，不留给第一颗料。尺寸填错了预热就只付一半的钱。
    //    不填（0）= 退回相机配置里的尺寸，日志里会写明用的是哪个。
    //    ⚠ 本工程只有 RF 一个后端 —— 预热尤其要紧（引擎冷启的那几秒没人兜）。
    ImGui::Dummy(ImVec2(0, 6));
    ImGui::TextUnformatted("实际出图尺寸");
    ImGui::SameLine();
    ImGui::TextDisabled("（现场相机实际出图的宽×高，**预热**要用；不填则用相机配置里的尺寸）");
    ImGui::SetNextItemWidth(110);
    ui::inputInt("宽##framew", &a.frameW, 110);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110);
    ui::inputInt("高##frameh", &a.frameH, 110);
    ImGui::SameLine();
    ImGui::TextDisabled("例：与 RF 模型配套的那套出图尺寸");
}

void AlgorithmPage::drawThresholds()
{
    AlgorithmConfig& a = Runtime::get().algorithmConfigMutable(cam_);

    ui::section("后处理阈值");
    // ★ 一行放得下就别拆三行（用户 2026-09-12）。
    ImGui::SetNextItemWidth(220);
    ImGui::SliderFloat("置信度阈值", &a.confThreshold, 0.01f, 1.0f, "%.2f");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(220);
    ImGui::SliderFloat("NMS 阈值", &a.nmsThreshold, 0.01f, 1.0f, "%.2f");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(130);
    ui::inputInt("最大检测数", &a.maxDetections);

    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextUnformatted("这三个值真正传进后处理（参考工程踩过坑：界面能改、后处理读的是写死的常量）。");
    ImGui::PopStyleColor();
}

// 把一组类别规则压成一个签名，用来判断"这一帧到底改没改"。
static float classRulesSignature(const std::vector<ClassFilterRule>& v)
{
    float s = static_cast<float>(v.size()) * 7.0f;
    for (const ClassFilterRule& r : v)
        s += r.classId + (r.enabled ? 1.0f : 0.0f) + r.minConfidence * 3.0f + r.maxConfidence * 5.0f +
             r.minWidth * 0.001f + r.maxWidth * 0.001f + r.minHeight * 0.001f +
             r.maxHeight * 0.001f + r.minArea * 0.00001f + r.maxArea * 0.0000001f;
    return s;
}

void AlgorithmPage::drawClassRules()
{
    Runtime& rt = Runtime::get();
    AlgorithmConfig& a = rt.algorithmConfigMutable(cam_);

    // ★ 留痕：改之前先记签名，表格画完再比一次。
    //   用户报「改了相机 2、保存了，重开还是上一次的状态」，而文件里 algo1
    //   确实一个值都没变 —— 那就必须能回答"这一改到底落到哪台头上了"。
    //   这一行只在**真的改动**时记，不刷屏。
    const float sigBefore = classRulesSignature(a.classRules);

    ui::section("类别过滤（第 12 条）");

    // ★★ 这张表**跟着模型的类别文件走**：类别由模型决定，**不能增、不能删、不能减**。
    //   用户 2026-09-14：「类别过滤表，是跟着模型的类别文件的类别走的，
    //   不能删，也不能减，固定的」。
    //   → 「新增类别」按钮**已删除**（原来加一条 `new_class` 是假数据，
    //     而且下次载入模型时会被 `syncClassRulesToModel` 静默抹掉 —— 加了也白加）。
    //     同理「删除」按钮也去了（见下面那一格）。
    //   ★ 唯一会动这张表的是 **Runtime::syncClassRulesToModel**（换模型时自动同步）。
    //   表里能改的只有：最小/最大置信度、宽高面积上下限、以及「启用」。
    ImGui::TextDisabled("本相机共 %zu 条 —— 类别由「模型类别文件」决定，"
                        "这里只能改阈值和「启用」，不能增删；换模型时自动同步",
                        a.classRules.size());

    // ★ 加 ScrollX：这张表 9 列、总宽上千像素，**窗口窄的时候后面的列会被裁掉**，
    //   而 ImGui 对裁掉的控件**不给 hover/点击** —— 表现就是"最后那几列怎么改都不动，
    //   我明明点了"。加了横向滚动，列永远够得着。
    //   ⚠ 加 ScrollX 后 Resizable 才有意义（否则固定宽列滚不动看得见的部分）。
    if (ImGui::BeginTable("##cls", 9,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                          ImGuiTableFlags_SizingFixedFit |
                          ImGuiTableFlags_ScrollX | ImGuiTableFlags_Resizable))
    {
        ImGui::TableSetupColumn("启用");
        ImGui::TableSetupColumn("OK 类");
        ImGui::TableSetupColumn("ID");
        ImGui::TableSetupColumn("类别名");
        ImGui::TableSetupColumn("最小置信度");
        ImGui::TableSetupColumn("最大置信度");
        ImGui::TableSetupColumn("宽 min/max");
        ImGui::TableSetupColumn("高 min/max");
        ImGui::TableSetupColumn("面积 min/max");
        ImGui::TableHeadersRow();

        for (size_t i = 0; i < a.classRules.size(); ++i)
        {
            ClassFilterRule& r = a.classRules[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::TableNextRow();

            ImGui::TableSetColumnIndex(0);
            ImGui::PushID("en");   ImGui::Checkbox("##v", &r.enabled);            ImGui::PopID();

            // ★★ 「OK 类」——勾上 = 这类检出来算良品。
            //   只作用于**没配 ROI 时的整幅判定**（见 ClassFilterRule::okClass）：
            //   一张图里只要有一个没勾的类别被检出 → 整幅 NG（NG 优先）。
            //   默认不勾 = 缺陷类，方向安全。
            ImGui::TableSetColumnIndex(1);
            ImGui::PushID("ok");
            ImGui::Checkbox("##v", &r.okClass);
            ImGui::PopID();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("勾上 = 这个类别是良品：检出它算 OK。\n"
                                  "没勾 = 缺陷类：检出它就判 NG。\n"
                                  "只在没配 ROI 时生效 —— 配了 ROI 就按 ROI 自己的\n"
                                  "NG / OK 类别表判。一张图里两种都有时，判 NG。");

            ImGui::TableSetColumnIndex(2);
            ImGui::SetNextItemWidth(50);
            ImGui::PushID("id");   ImGui::DragInt("##v", &r.classId, 1.0f, 0, 9999);   ImGui::PopID();

            ImGui::TableSetColumnIndex(3);
            char nb[64];
            std::snprintf(nb, sizeof(nb), "%s", r.className.c_str());
            ImGui::SetNextItemWidth(140);
            if (ImGui::InputText("##v", nb, sizeof(nb)))
                r.className = nb;

            ImGui::TableSetColumnIndex(4);
            ImGui::SetNextItemWidth(90);
            ImGui::PushID("mn");   ImGui::DragFloat("##v", &r.minConfidence, 0.01f, 0.0f, 1.0f, "%.2f");   ImGui::PopID();

            ImGui::TableSetColumnIndex(5);
            ImGui::SetNextItemWidth(90);
            ImGui::PushID("mx");   ImGui::DragFloat("##v", &r.maxConfidence, 0.01f, 0.0f, 1.0f, "%.2f");   ImGui::PopID();

            ImGui::TableSetColumnIndex(6);
            ImGui::SetNextItemWidth(78);
            ImGui::PushID("w1");   ImGui::DragFloat("##v", &r.minWidth, 1.0f, 0.0f, 99999.0f, "%.0f");   ImGui::PopID();
            ImGui::SameLine();
            ImGui::SetNextItemWidth(78);
            ImGui::PushID("w2");   ImGui::DragFloat("##v", &r.maxWidth, 1.0f, 0.0f, 99999.0f, "%.0f");   ImGui::PopID();

            ImGui::TableSetColumnIndex(7);
            ImGui::SetNextItemWidth(78);
            ImGui::PushID("h1");   ImGui::DragFloat("##v", &r.minHeight, 1.0f, 0.0f, 99999.0f, "%.0f");   ImGui::PopID();
            ImGui::SameLine();
            ImGui::SetNextItemWidth(78);
            ImGui::PushID("h2");   ImGui::DragFloat("##v", &r.maxHeight, 1.0f, 0.0f, 99999.0f, "%.0f");   ImGui::PopID();

            ImGui::TableSetColumnIndex(8);
            ImGui::SetNextItemWidth(88);
            ImGui::PushID("a1");   ImGui::DragFloat("##v", &r.minArea, 10.0f, 0.0f, 99999999.0f, "%.0f");   ImGui::PopID();
            ImGui::SameLine();
            ImGui::SetNextItemWidth(88);
            ImGui::PushID("a2");   ImGui::DragFloat("##v", &r.maxArea, 10.0f, 0.0f, 99999999.0f, "%.0f");   ImGui::PopID();

            // ★★ 这里原来有个「删除」按钮 —— **2026-09-14 去掉了**。
            //   用户原话：「类别过滤表，是跟着模型的**类别文件**的类别走的，
            //   **不能删，也不能减，固定的**」。
            //   他说得对，而且删掉会**造成静默错误**：规则一旦被删，那个类别的框
            //   在过滤阶段就被判 `class_rule_missing` 拒掉 —— 而"被拒"在 ROI 那边
            //   等价于"框内没有已配置类别的目标"，于是落到「无目标策略」，
            //   **默认还判 OK**。也就是说：删一条规则 = 这一类缺陷从此不判了，
            //   界面上却看不出任何异常。
            //   → 行的增减只由模型类别文件决定（`Runtime::syncClassRulesToModel`：
            //     同名类别保留用户配的阈值、新类别自动补、消失的类别自动移除）。
            //     这张表里**只有阈值 / 「启用」/「OK 类」是可改的**。

            ImGui::PopID();
        }
        ImGui::EndTable();

    }

    // 改动留痕（只在真改了的时候记一行）
    if (classRulesSignature(a.classRules) != sigBefore)
    {
        char lb[256];
        std::snprintf(lb, sizeof(lb),
                      "[算法页] 改了类别过滤：页面相机下标=%d（共 %d 台） 现在 %zu 条"
                      "%s  —— 这条改动落在 algos_[%d] 上",
                      cam_, rt.cameraCount(), a.classRules.size(),
                      a.classRules.empty()
                          ? ""
                          : (std::string(" 首条 ") + a.classRules[0].className + " maxConf=" +
                             std::to_string(a.classRules[0].maxConfidence)).c_str(),
                      cam_);
        coreLog(lb);
    }
}

void AlgorithmPage::drawRois()
{
    // ★ 慢帧留痕（2026-09-21）：用户报这一页"点相机/删 ROI 会卡"——
    //   这一段一旦超过 50ms 就会往 ui_perf.log 写一行带毫秒数的记录。
    //   平时零开销（只读一次 ImGui::GetTime），见 ui_common.h 里 SlowGuard 的说明。
    ui::SlowGuard sgRoi("算法页 ROI列表+属性");

    AlgorithmConfig& a = Runtime::get().algorithmConfigMutable(cam_);

    ui::section("ROI 判定（第 12 条）");

    // ★ 右键菜单：新增 / 复制 / 重命名 / 删除
    //
    // 用户 2026-09-12：「roi 判定，为什么只有增加 roi，没有删除呢，右键增加删除菜单吧」。
    // 确实 —— 原来**只能加不能删**，加错了就没法回头。
    //
    // 实现上要注意两点：
    //   · 删除**不能在遍历里做**（会让迭代器失效），先记下下标，出了循环再删。
    //   · 重命名走一个小弹窗（ImGui 的 Selectable 不能直接原地编辑）。
    int eraseRoi = -1;
    int cloneRoi = -1;
    // ★★ 行菜单里的「新增 ROI」也**必须出循环再做**（2026-09-21 修）。
    //    原来它当场 `a.rois.push_back(...)` —— 而那会儿正卡在
    //    `for (i < a.rois.size()) { RoiRule& r = a.rois[i]; … }` 里面：
    //    push_back 一旦**触发重新分配**，`r` 立刻变成悬空引用（同一轮里后面还在用它），
    //    而且循环的结束条件也跟着变（多跑一轮）。这正是"删除/新增 ROI 时偶发闪退"那一类
    //    ——见本函数开头那句注释的同一规矩：**遍历里绝不动数组**。
    int addRoi    = -1;

    ImGui::BeginChild("##roi_list", ImVec2(240, 300), ImGuiChildFlags_Borders);

    // 空白处右键 = 新增（不用先找按钮）
    if (ImGui::BeginPopupContextWindow("##roi_blank",
                                       ImGuiPopupFlags_MouseButtonRight |
                                           ImGuiPopupFlags_NoOpenOverItems))
    {
        if (ImGui::MenuItem("新增 ROI"))
        {
            RoiRule r;
            r.ruleId = "roi-" + std::to_string(a.rois.size() + 1);
            r.name   = "ROI-" + std::to_string(a.rois.size() + 1);
            r.region = Rect{100, 100, 300, 200};
            a.rois.push_back(r);
            selectedRoi_ = static_cast<int>(a.rois.size()) - 1;
        }
        ImGui::EndPopup();
    }

    for (int i = 0; i < static_cast<int>(a.rois.size()); ++i)
    {
        ImGui::PushID(i);
        RoiRule& r = a.rois[static_cast<size_t>(i)];
        if (ImGui::Selectable(r.name.c_str(), i == selectedRoi_, 0, ImVec2(0, 26)))
            selectedRoi_ = i;

        // 右键点某一行 → 针对这一行的菜单
        if (ImGui::BeginPopupContextItem("##roi_row"))
        {
            selectedRoi_ = i;   // 右键即选中，免得菜单和选中项对不上
            ImGui::TextDisabled("%s", r.name.c_str());
            ImGui::Separator();
            if (ImGui::MenuItem("新增 ROI"))
                addRoi = i;   // ★ 记下来，出了循环再加（见 addRoi 的说明）
            if (ImGui::MenuItem("复制这个 ROI"))
                cloneRoi = i;
            if (ImGui::MenuItem("重命名…"))
            {
                std::snprintf(renameBuf_, sizeof(renameBuf_), "%s", r.name.c_str());
                renameFor_   = i;
                renameOpen_  = true;
            }
            ImGui::Separator();
            if (ImGui::MenuItem("删除这个 ROI"))
                eraseRoi = i;
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }

    if (ImGui::Button("新增 ROI", ImVec2(-1, 0)))
    {
        RoiRule r;
        r.ruleId = "roi-" + std::to_string(a.rois.size() + 1);
        r.name   = "ROI-" + std::to_string(a.rois.size() + 1);
        r.region = Rect{100, 100, 300, 200};
        a.rois.push_back(r);
        selectedRoi_ = static_cast<int>(a.rois.size()) - 1;
        {
            char lb[192];
            std::snprintf(lb, sizeof(lb), "[算法页] 新增ROI（按钮）：相机%d → %zu 条",
                          cam_ + 1, a.rois.size());
            coreLog(lb);
        }
    }
    ImGui::TextDisabled("右键列表：新增 / 复制 / 重命名 / 删除");
    ImGui::EndChild();

    // ---- 出了遍历再动数组（遍历中删会让迭代器失效）----
    //
    // ★★ 四个动作**全部**在这里做（2026-09-21）：行菜单里的「新增 ROI」原来是在
    //    遍历里当场 push_back 的，一旦触发重新分配，那个 `RoiRule& r` 就是悬空引用 ——
    //    和"删除"同一个坑，只是它更隐蔽（只在 ROI 数量跨过 vector 容量时才发作）。
    if (addRoi >= 0 && addRoi < static_cast<int>(a.rois.size()))
    {
        RoiRule nr;
        nr.ruleId = "roi-" + std::to_string(a.rois.size() + 1);
        nr.name   = "ROI-" + std::to_string(a.rois.size() + 1);
        nr.region = Rect{100, 100, 300, 200};
        a.rois.insert(a.rois.begin() + (addRoi + 1), nr);   // 插在被点的这一条后面
        selectedRoi_ = addRoi + 1;
        Runtime::get().applyAlgorithmConfig(cam_);
        char lb[192];
        std::snprintf(lb, sizeof(lb), "[算法页] 新增ROI（行菜单）：相机%d → %zu 条",
                      cam_ + 1, a.rois.size());
        coreLog(lb);
    }
    if (cloneRoi >= 0 && cloneRoi < static_cast<int>(a.rois.size()))
    {
        RoiRule nr = a.rois[static_cast<size_t>(cloneRoi)];
        nr.ruleId = "roi-" + std::to_string(a.rois.size() + 1);
        nr.name   = nr.name + "_副本";
        a.rois.push_back(nr);
        selectedRoi_ = static_cast<int>(a.rois.size()) - 1;
        Runtime::get().applyAlgorithmConfig(cam_);
        char lb[192];
        std::snprintf(lb, sizeof(lb), "[算法页] 复制ROI：相机%d → %zu 条", cam_ + 1, a.rois.size());
        coreLog(lb);
    }
    if (eraseRoi >= 0 && eraseRoi < static_cast<int>(a.rois.size()))
    {
        // ★ 留痕**写在删之前**：万一后面那一步崩了，日志里至少留下"删的是哪台、第几条"。
        {
            char lb[224];
            std::snprintf(lb, sizeof(lb),
                          "[算法页] 删除ROI：相机%d 第%d条「%s」 %zu → %zu 条（selected=%d）",
                          cam_ + 1, eraseRoi, a.rois[static_cast<size_t>(eraseRoi)].name.c_str(),
                          a.rois.size(), a.rois.size() - 1, selectedRoi_);
            coreLog(lb);
        }
        const std::string gone = a.rois[static_cast<size_t>(eraseRoi)].name;
        a.rois.erase(a.rois.begin() + eraseRoi);
        if (selectedRoi_ >= static_cast<int>(a.rois.size()))
            selectedRoi_ = static_cast<int>(a.rois.size()) - 1;
        Runtime::get().applyAlgorithmConfig(cam_);
        App::instance()->setStatus("已删除 " + gone + "（记得点「保存参数」）");
    }

    // ---- 重命名小弹窗 ----
    if (renameOpen_)
    {
        ImGui::OpenPopup("##roi_rename");
        renameOpen_ = false;
    }
    if (ImGui::BeginPopupModal("##roi_rename", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::TextUnformatted("重命名 ROI");
        ImGui::SetNextItemWidth(280);
        if (ImGui::InputText("##newname", renameBuf_, sizeof(renameBuf_),
                             ImGuiInputTextFlags_EnterReturnsTrue))
        {
            if (renameFor_ >= 0 && renameFor_ < static_cast<int>(a.rois.size()))
            {
                a.rois[static_cast<size_t>(renameFor_)].name = renameBuf_;
                Runtime::get().applyAlgorithmConfig(cam_);
            }
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::Button("确定", ImVec2(120, 34)))
        {
            if (renameFor_ >= 0 && renameFor_ < static_cast<int>(a.rois.size()))
            {
                a.rois[static_cast<size_t>(renameFor_)].name = renameBuf_;
                Runtime::get().applyAlgorithmConfig(cam_);
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("取消", ImVec2(120, 34)))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    ImGui::SameLine();
    ImGui::BeginChild("##roi_props", ImVec2(0, 300), ImGuiChildFlags_Borders);
    if (a.rois.empty() || selectedRoi_ >= static_cast<int>(a.rois.size()))
    {
        ImGui::TextUnformatted("（左侧新增一个 ROI）");
        ImGui::EndChild();
        return;
    }

    RoiRule& r = a.rois[static_cast<size_t>(selectedRoi_)];

    char nb[128];
    std::snprintf(nb, sizeof(nb), "%s", r.name.c_str());
    ImGui::SetNextItemWidth(220);
    if (ImGui::InputText("名称", nb, sizeof(nb)))
        r.name = nb;

    ImGui::SetNextItemWidth(110);
    ImGui::DragInt("X", &r.region.x, 1.0f, 0, 100000);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110);
    ImGui::DragInt("Y", &r.region.y, 1.0f, 0, 100000);
    ImGui::SetNextItemWidth(110);
    ImGui::DragInt("宽", &r.region.width, 1.0f, 0, 100000);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110);
    ImGui::DragInt("高", &r.region.height, 1.0f, 0, 100000);
    ImGui::Checkbox("启用", &r.enabled);

    drawClassRefEditor("NG 类别", r.ngClasses, a);

    const char* modes[] = {"任一命中(Any)", "全部命中(All)"};
    int ngi = (r.ngMatchMode == MatchMode::Any) ? 0 : 1;
    ImGui::SetNextItemWidth(200);
    if (ImGui::Combo("NG 匹配方式", &ngi, modes, 2))
        r.ngMatchMode = (ngi == 0) ? MatchMode::Any : MatchMode::All;

    drawClassRefEditor("OK 类别", r.okClasses, a);

    int oki = (r.okMatchMode == MatchMode::Any) ? 0 : 1;
    ImGui::SetNextItemWidth(200);
    if (ImGui::Combo("OK 匹配方式", &oki, modes, 2))
        r.okMatchMode = (oki == 0) ? MatchMode::Any : MatchMode::All;

    int policy = (r.noObjectPolicy == NoObjectPolicy::Ok) ? 0 : 1;
    const char* policies[] = {"ROI 内无目标 → OK", "ROI 内无目标 → NG"};
    ImGui::SetNextItemWidth(240);
    if (ImGui::Combo("无目标策略", &policy, policies, 2))
        r.noObjectPolicy = (policy == 0) ? NoObjectPolicy::Ok : NoObjectPolicy::Ng;

    ImGui::Checkbox("NG 优先（缺陷一票否决）", &r.ngPriority);

    // 规则自检：把 validRoi 的结果直接显示出来，别等到跑起来才发现配错
    std::string err;
    if (!validRoi(r, err))
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::ngColor());
        ImGui::Text("规则无效：%s", err.c_str());
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::TextDisabled("(?)");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("rule_id_empty / rule_name_empty / roi_size_invalid /\n"
                              "ng_class_invalid / ok_class_invalid /\n"
                              "class_in_ng_and_ok（同一类别不能同时在 NG 与 OK）\n"
                              "—— 「没配类别」**不算无效**：那种 ROI 里只要有目标就判 NG");
    }
    else
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
        ImGui::TextUnformatted("规则有效");
        ImGui::PopStyleColor();
    }

    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextWrapped("命中判定 = 检测框中心点是否落在 ROI 内。"
                       "框内出现「已配置但未达标」的类别时判 NG；"
                       "只有未配置类别的目标进出 ROI 不翻转判定（按无目标策略）。\n"
                       "★ 这条 ROI **一个类别都不配**时：框内只要有通过过滤的目标就判 NG"
                       "（框内没目标仍按「无目标策略」）。");
    ImGui::PopStyleColor();

    ImGui::EndChild();
}

// ★ 底部图像视图：给 ROI 一个"看得见"的落点。
//
// 用户 2026-09-12：「最后有地方显示一张图，不然我 roi 都不知道放哪里」。
// 这也是文档里记的缺口 G7（ROI 原来只能在算法页盲打数字、画布不能画框）。
//
// 交互：
//   · 点框选中；拖框**整体移动**；拖右下角小方块**改尺寸**
//   · 在**空白处拖** = 直接画一个新框
//   · 图像坐标 ↔ 屏幕坐标只在这里换算一次（按 fit 缩放居中）
void AlgorithmPage::drawRoiCanvas()
{
    // ★ 慢帧留痕（2026-09-21）：这一段里有底图/纹理上传、判定帧拷贝，是这一页最重的一段。
    ui::SlowGuard sgCanvas("算法页 ROI画布");

    Runtime& rt = Runtime::get();
    ui::section("ROI 位置（拖动调整；空白处按住拖 = 画新框）");

    if (rt.cameraCount() == 0)
    {
        ImGui::TextUnformatted("（没有相机）");
        return;
    }
    AlgorithmConfig& a = rt.algorithmConfigMutable(cam_);
    CameraPipeline*  pipe = rt.pipeline(cam_);

    // ---- 底图来源（照参考工程编程页：采集一张 / 打开一张）----
    //
    // 用户 2026-09-12：「可以增加按钮，采集一帧图 或打开一张图，在这个图上放 roi，
    //   roi 也可以移动 放大缩小，可以保存，加载的时候，图像也可以一起加载，
    //   记住 roi 和图像坐标系对应」。
    //
    // ★ 为什么要底图而不是直接看实时画面：ROI 存的是**图像像素坐标**，
    //   而实时画面每帧都在动（还可能是硬触发下一帧都不来）。
    //   固定一张图来摆 ROI，坐标才有个稳定的参照。
    {
        cv::Mat base = rt.algorithmBaseImage(cam_);
        const bool hasBase = !base.empty();

        if (ImGui::Button("采集一帧", ImVec2(110, 32)))
        {
            // ★ 采集这条路**每一步都留痕**。
            //   用户 2026-09-12：「点采集一帧，怎么没有图像进来，而且当前相机我都看见有画面了」——
            //   失败在哪一步（没流水线 / 流水线没帧 / 存进去了但画不出来）必须从日志能分辨，
            //   否则只能靠猜。这也是本工程一贯的规矩：静默失败最贵。
            ImageBufferPtr live = pipe ? pipe->latestImage() : nullptr;
            const bool haveLive = (live && !live->mat.empty());

            char lbuf[320];
            std::snprintf(lbuf, sizeof(lbuf),
                          "[底图] 点采集一帧：相机=%d 流水线=%s 该路最新帧=%s%s%s",
                          cam_ + 1, pipe ? "有" : "**没有**", haveLive ? "有" : "**没有**",
                          (haveLive ? " 尺寸=" : ""),
                          haveLive ? (std::to_string(live->mat.cols) + "x" +
                                      std::to_string(live->mat.rows) + " 通道=" +
                                      std::to_string(live->mat.channels())).c_str()
                                   : "");
            coreLog(lbuf);

            if (haveLive)
            {
                rt.setAlgorithmBaseImage(cam_, live->mat.clone());
                const cv::Mat stored = rt.algorithmBaseImage(cam_);
                char sbuf[224];
                std::snprintf(sbuf, sizeof(sbuf),
                              "[底图] 已存为底图：相机=%d 存进去的是 %dx%d（%s）",
                              cam_ + 1, stored.cols, stored.rows,
                              stored.empty() ? "**但取回来是空的！**" : "取回来正常");
                coreLog(sbuf);

                App::instance()->setStatus("已采集一帧作为 ROI 底图（" +
                                           std::to_string(live->mat.cols) + "x" +
                                           std::to_string(live->mat.rows) + "）");
            }
            else
            {
                App::instance()->setStatus(
                    pipe ? "采集失败：这台相机当前没有画面（硬触发模式下不打脉冲就不出帧）"
                         : "采集失败：这一路没有流水线（相机可能没开起来）");
            }
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("把当前实时画面抓一帧下来当底图。\n"
                              "按**原图分辨率**抓，不缩显示尺寸 —— ROI 坐标才对得上。");

        ImGui::SameLine();
        if (ImGui::Button("打开一张图…", ImVec2(130, 32)))
        {
            std::string picked;
            if (filedlg::openFile("选择 ROI 底图",
                                  {{"图片 (*.png;*.bmp;*.jpg;*.jpeg;*.tif;*.tiff)",
                                    "*.png;*.bmp;*.jpg;*.jpeg;*.tif;*.tiff"},
                                   {"所有文件 (*.*)", "*.*"}},
                                  picked))
            {
                // 原样读（不强制转彩色）：相机是 Mono8，底图也保持灰度更贴近现场
                cv::Mat m = cv::imread(sysPath(picked), cv::IMREAD_UNCHANGED);
                if (m.empty())
                {
                    App::instance()->setStatus("打开失败：读不出这张图 —— " + picked);
                }
                else
                {
                    if (m.channels() == 4)          // 带 alpha 的转成 3 通道
                        cv::cvtColor(m, m, cv::COLOR_BGRA2BGR);
                    rt.setAlgorithmBaseImage(cam_, m);
                    App::instance()->setStatus("已把这张图作为 ROI 底图：" + picked);
                }
            }
        }

        ImGui::SameLine();
        ImGui::BeginDisabled(!hasBase);
        if (ImGui::Button("改回实时画面", ImVec2(130, 32)))
        {
            rt.setAlgorithmBaseImage(cam_, cv::Mat{});
            App::instance()->setStatus("已改回用实时画面摆 ROI");
        }
        ImGui::EndDisabled();

        ImGui::SameLine();
        // 画布默认显示"处理后的图"（带框+结论）；勾上这个才只看底图
        ImGui::Checkbox("只看底图", &showBaseOnly_);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("默认显示算法判过的那一帧（带检测框、NG/OK、耗时）；勾上则只看底图，纯粹用来摆 ROI 的参照。");

        ImGui::SameLine();
        if (hasBase)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
            ImGui::Text("底图 %dx%d（随配置一起保存）", base.cols, base.rows);
            ImGui::PopStyleColor();

            // ★★ 底图尺寸 ≠ 实时画面尺寸 = ROI 可能对不上。
            //    参考工程**没有**这个校验，底图一换就静默错位。这里必须说出来。
            ImageBufferPtr live = pipe ? pipe->latestImage() : nullptr;
            if (live && !live->mat.empty() &&
                (live->width != base.cols || live->height != base.rows))
            {
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
                ImGui::Text("⚠ 与实时画面 %dx%d 不一致，ROI 可能对不上",
                            live->width, live->height);
                ImGui::PopStyleColor();
            }
        }
        else
        {
            ImGui::TextDisabled("当前用实时画面摆 ROI（建议先「采集一帧」固定下来）");
        }
    }

    const float  boxW = ImGui::GetContentRegionAvail().x;
    const float  boxH = 420.0f;
    ImGui::BeginChild("##roi_canvas", ImVec2(boxW, boxH), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    const ImVec2 p0   = ImGui::GetCursorScreenPos();
    const ImVec2 area = ImGui::GetContentRegionAvail();
    const ImVec2 p1(p0.x + area.x, p0.y + area.y);

    ImGui::InvisibleButton("##roiarea", area, ImGuiButtonFlags_MouseButtonLeft);
    const bool hovered = ImGui::IsItemHovered();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, p1, IM_COL32(14, 17, 21, 255));

    // ---- ★ 取显示源 ----
    //
    // 用户 2026-09-12：「画布里面应该显示**处理后**、叠加了框和 OK 的图像；
    //   如果没有打勾处理判定这个图，那显示未处理。目前我看画布，
    //   既看不到处理时间耗时，也看不到 NG OK」。
    //
    // 优先级：
    //   ① 算法关掉了            → 底图/实时 + 「未处理」
    //   ② 有判定结果（且没勾"只看底图"）→ **判定的那一帧** + 框 + NG/OK + 耗时
    //   ③ 其余                  → 底图（有的话）/ 实时 + 「未处理」
    //
    // ★ 第 ② 条显示的是**算法真判过的那张图**（`JudgedFrame` 自带它的 image），
    //   不是"把判定往别的图上套" —— 那样框会错位，比不画还糟。
    cv::Mat  base     = rt.algorithmBaseImage(cam_);
    const bool hasBase = !base.empty();
    const JudgedFrame jf = pipe ? pipe->latestJudged() : JudgedFrame{};

    const bool canShowJudged = a.enabled && jf.image && !jf.image->mat.empty();
    const bool usingJudged   = canShowJudged && !showBaseOnly_;

    ImTextureID tex = 0;
    int iw = 0, ih = 0;
    if (usingJudged)
    {
        tex = tex_.upload(jf.image->mat);
        iw  = jf.image->width;
        ih  = jf.image->height;
    }
    else if (hasBase)
    {
        tex = tex_.upload(base);
        iw  = base.cols;
        ih  = base.rows;
    }
    else
    {
        ImageBufferPtr img = pipe ? pipe->latestImage() : nullptr;
        if (img && !img->mat.empty())
        {
            tex = tex_.upload(img->mat);
            iw  = img->width;
            ih  = img->height;
        }
    }

    // 画布用的到底是哪一路、多大、纹理传上去没有 —— 换源时记一次（不刷屏）
    {
        static int  s_lastCam = -1;
        static int  s_lastSrc = -1;   // 0=实时 1=底图 2=无
        static int  s_lastW = -1;
        const int src = usingJudged ? 3 : (hasBase ? 1 : (iw > 0 ? 0 : 2));
        if (cam_ != s_lastCam || src != s_lastSrc || iw != s_lastW)
        {
            s_lastCam = cam_; s_lastSrc = src; s_lastW = iw;
            char cb[256];
            std::snprintf(cb, sizeof(cb),
                          "[底图] 画布取源：相机=%d 用%s 尺寸=%dx%d 纹理=%s",
                          cam_ + 1, src == 3 ? "判定的那一帧（带框）" : (src == 1 ? "底图" : (src == 0 ? "实时画面" : "**什么都没有**")),
                          iw, ih, tex ? "已上传" : "**没传上去**");
            coreLog(cb);
        }
    }

    if (iw <= 0 || ih <= 0)
    {
        dl->AddText(ImVec2(p0.x + 12, p0.y + 12), IM_COL32(200, 170, 120, 255),
                    usingJudged ? "判定的那一帧读不出像素 —— 看日志"
                                : (hasBase ? "底图存在但是读不出像素 —— 看日志 [底图]"
                                           : "这台相机当前没有画面 —— 点上面的「采集一帧」，"
                                             "或把相机切到「连续」/ 点运行页的「开始」。"));
        ImGui::EndChild();
        return;
    }

    // ---- 图像 → 屏幕：等比缩放并居中 ----
    const float  s  = std::min(area.x / static_cast<float>(iw), area.y / static_cast<float>(ih));
    const float  dw = iw * s, dh = ih * s;
    const ImVec2 org((p0.x + p1.x) * 0.5f - dw * 0.5f, (p0.y + p1.y) * 0.5f - dh * 0.5f);

    dl->AddImage(tex, org, ImVec2(org.x + dw, org.y + dh));
    dl->AddRect(org, ImVec2(org.x + dw, org.y + dh), IM_COL32(90, 100, 110, 255));

    // ---- ★★ 叠加：框 + NG/OK + 处理耗时（与运行页共用同一份画法）----
    {
        const ImVec2 clip1(org.x + dw, org.y + dh);
        if (usingJudged)
        {
            ui::drawJudgedOverlay(dl, org, ImVec2(dw, dh), iw, ih, org, clip1, jf);
            char tag[128];
            std::snprintf(tag, sizeof(tag), "实时判定 · 第 %llu 帧",
                          static_cast<unsigned long long>(jf.frameId));
            ui::drawSourceTag(dl, p0, clip1, tag, theme::okColor());
        }
        else if (!a.enabled)
        {
            ui::drawSourceTag(dl, p0, clip1, "未处理 —— 本相机算法已关闭（「启用本相机算法」没打勾）",
                              theme::warnColor());
        }
        else
        {
            ui::drawSourceTag(dl, p0, clip1,
                              hasBase ? "底图 · 未处理（算法没在这张图上跑过）"
                                      : "实时画面 · 未处理（还没有判定结果，点运行页「开始」）",
                              theme::warnColor());
        }
    }

    auto toScreen = [&](float x, float y) {
        return ImVec2(org.x + x * s, org.y + y * s);
    };

    // ---- 拖动状态机 ----
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const float  HS    = 9.0f;   // 右下角手柄边长（屏幕像素）

    // 鼠标是否落在选中 ROI 的缩放手柄上
    auto onHandle = [&](const RoiRule& r) {
        const ImVec2 c = toScreen(static_cast<float>(r.region.x + r.region.width),
                                  static_cast<float>(r.region.y + r.region.height));
        return mouse.x >= c.x - HS && mouse.x <= c.x + HS &&
               mouse.y >= c.y - HS && mouse.y <= c.y + HS;
    };
    auto insideRect = [&](const Rect& r) {
        const ImVec2 a0 = toScreen(static_cast<float>(r.x), static_cast<float>(r.y));
        const ImVec2 a1 = toScreen(static_cast<float>(r.x + r.width),
                                   static_cast<float>(r.y + r.height));
        return mouse.x >= a0.x && mouse.x <= a1.x && mouse.y >= a0.y && mouse.y <= a1.y;
    };

    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
    {
        dragStartMouse_ = mouse;
        dragRoi_        = -1;
        dragResize_     = false;

        // 1) 先看选中那个的右下角手柄
        if (selectedRoi_ >= 0 && selectedRoi_ < static_cast<int>(a.rois.size()) &&
            onHandle(a.rois[static_cast<size_t>(selectedRoi_)]))
        {
            dragRoi_       = selectedRoi_;
            dragResize_    = true;
            dragStartRect_ = a.rois[static_cast<size_t>(selectedRoi_)].region;
        }
        else
        {
            // 2) 再看有没有点在某个框里（**后加的在上层**，所以倒着找）
            for (int i = static_cast<int>(a.rois.size()) - 1; i >= 0; --i)
            {
                if (!insideRect(a.rois[static_cast<size_t>(i)].region))
                    continue;
                dragRoi_       = i;
                dragResize_    = false;
                selectedRoi_   = i;
                dragStartRect_ = a.rois[static_cast<size_t>(i)].region;
                break;
            }
        }

        // 3) 空白处按下 = 画一个新框
        if (dragRoi_ < 0)
        {
            RoiRule r;
            r.ruleId = "roi-" + std::to_string(a.rois.size() + 1);
            r.name   = "ROI-" + std::to_string(a.rois.size() + 1);
            const int ix = static_cast<int>((mouse.x - org.x) / s);
            const int iy = static_cast<int>((mouse.y - org.y) / s);
            r.region = Rect{std::max(0, std::min(ix, iw - 1)),
                            std::max(0, std::min(iy, ih - 1)), 1, 1};
            a.rois.push_back(r);
            selectedRoi_   = static_cast<int>(a.rois.size()) - 1;
            dragRoi_       = selectedRoi_;
            dragResize_    = true;   // 用同一个"右下角"语义：从起点拉出尺寸
            dragStartRect_ = r.region;
        }
    }

    if (dragRoi_ >= 0 && dragRoi_ < static_cast<int>(a.rois.size()))
    {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left))
        {
            const ImVec2 d = ImGui::GetIO().MouseDelta;
            Rect& rg = a.rois[static_cast<size_t>(dragRoi_)].region;

            if (dragResize_)
            {
                rg.width  = std::max(1, dragStartRect_.width +
                                            static_cast<int>((mouse.x - dragStartMouse_.x) / s));
                rg.height = std::max(1, dragStartRect_.height +
                                            static_cast<int>((mouse.y - dragStartMouse_.y) / s));
            }
            else
            {
                rg.x = dragStartRect_.x + static_cast<int>((mouse.x - dragStartMouse_.x) / s);
                rg.y = dragStartRect_.y + static_cast<int>((mouse.y - dragStartMouse_.y) / s);
            }

            // 夹在图像内，别让框跑到图外面去
            if (rg.width  > iw) rg.width  = iw;
            if (rg.height > ih) rg.height = ih;
            if (rg.x < 0) rg.x = 0;
            if (rg.y < 0) rg.y = 0;
            if (rg.x + rg.width  > iw) rg.x = iw - rg.width;
            if (rg.y + rg.height > ih) rg.y = ih - rg.height;
        }
        else
        {
            dragRoi_ = -1;
            // 改完立刻生效（与其它页"改了即生效"一致），不必等「保存并应用」
            rt.applyAlgorithmConfig(cam_);
        }
    }

    // ---- 画所有 ROI ----
    for (int i = 0; i < static_cast<int>(a.rois.size()); ++i)
    {
        const RoiRule& r = a.rois[static_cast<size_t>(i)];
        const ImVec2 a0 = toScreen(static_cast<float>(r.region.x), static_cast<float>(r.region.y));
        const ImVec2 a1 = toScreen(static_cast<float>(r.region.x + r.region.width),
                                   static_cast<float>(r.region.y + r.region.height));

        std::string err;
        const bool ok  = validRoi(r, err);
        const bool sel = (i == selectedRoi_);

        ImU32 col;
        if (!ok)             col = IM_COL32(220, 70, 60, 255);    // 配错了 → 红
        else if (!r.enabled) col = IM_COL32(120, 130, 140, 220);  // 没启用 → 灰
        else                 col = IM_COL32(80, 220, 255, 255);   // 正常 → 青

        dl->AddRect(a0, a1, col, 0.0f, 0, sel ? 3.0f : 1.5f);

        // 名字贴在框左上
        char label[96];
        std::snprintf(label, sizeof(label), "%s%s", r.name.c_str(),
                      r.enabled ? "" : "（停用）");
        const ImVec2 ts = ImGui::CalcTextSize(label);
        dl->AddRectFilled(ImVec2(a0.x, a0.y - 18), ImVec2(a0.x + ts.x + 8, a0.y),
                          IM_COL32(0, 0, 0, 150));
        dl->AddText(ImVec2(a0.x + 4, a0.y - 17), col, label);

        if (sel)
        {
            dl->AddRectFilled(ImVec2(a1.x - HS * 0.5f, a1.y - HS * 0.5f),
                              ImVec2(a1.x + HS * 0.5f, a1.y + HS * 0.5f), col);
        }
    }

    // 尺寸提示（放在右下角，不挡图）
    if (selectedRoi_ >= 0 && selectedRoi_ < static_cast<int>(a.rois.size()))
    {
        const Rect& rg = a.rois[static_cast<size_t>(selectedRoi_)].region;
        char tip[128];
        std::snprintf(tip, sizeof(tip), "%s  X=%d Y=%d  宽=%d 高=%d",
                      a.rois[static_cast<size_t>(selectedRoi_)].name.c_str(),
                      rg.x, rg.y, rg.width, rg.height);
        dl->AddText(ImVec2(org.x + 6, org.y + dh - 20), IM_COL32(200, 215, 230, 255), tip);
    }

    ImGui::EndChild();
    ImGui::TextDisabled("%s 图像坐标 %dx%d · 显示缩放 %.2f×",
                        usingJudged ? "判定结果" : (hasBase ? "底图" : "实时画面"), iw, ih, s);
}

// NG / OK 类别的多选。用类别过滤表里的项做候选。
void AlgorithmPage::drawClassRefEditor(const char* label,
                                       std::vector<ClassRef>& sel,
                                       const AlgorithmConfig& algo)
{
    // ★ **不用折叠节点，直接平铺** —— 永远看得见，没有任何"要点一下"的东西。
    //   用户 2026-09-12 连说了两次：「过滤目标表为什么要点击才出现，要一直出现」。
    //   原来这里是 TreeNode（先是默认折叠，后来改 DefaultOpen 也还是能折起来）——
    //   既然用户要的是"一直出现"，那就**不要这个折叠**。
    ImGui::TextUnformatted(label);
    ImGui::SameLine();
    ImGui::TextDisabled("（勾选参与判定的类别）");

    if (algo.classRules.empty())
    {
        ImGui::TextDisabled("（先在上面的类别过滤里加类别）");
        return;
    }

    for (const ClassFilterRule& cr : algo.classRules)
    {
        bool on = false;
        for (const ClassRef& s : sel)
            if (s.classId == cr.classId)
                on = true;

        ImGui::PushID((std::string(label) + std::to_string(cr.classId)).c_str());
        if (ImGui::Checkbox("##c", &on))
        {
            if (on)
            {
                sel.push_back(makeClassRef(cr.classId, cr.className));
            }
            else
            {
                sel.erase(std::remove_if(sel.begin(), sel.end(),
                                         [&](const ClassRef& s) { return s.classId == cr.classId; }),
                          sel.end());
            }
        }
        ImGui::SameLine();
        ImGui::Text("%s (%d)", cr.className.c_str(), cr.classId);
        ImGui::PopID();
    }
    // 没有 TreePop —— 上面已经不是 TreeNode 了（用户要"一直出现"，不留折叠）
}

} // namespace yj
