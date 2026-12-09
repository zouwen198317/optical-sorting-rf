#include "ui/test_page.h"

#include <algorithm>
#include <cstdio>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "app/app.h"
#include "app/file_dialog.h"
#include "app/theme.h"
#include "core/common.h"
#include "core/win_path.h"   // 窄字符文件接口要过 sysPath()          // coreLog / nowNs
#include "core/infer/model_path.h" // resolveModelFile / fileExistsAt
#include "core/runtime.h"
#include "ui/judged_overlay.h"    // drawJudgedOverlay / drawSourceTag / reasonText
#include "ui/ui_common.h"

namespace yj {

TestPage::~TestPage()
{
    // 线程要在对象死之前收掉（它可能正卡在载模型那几秒里）
    if (loadTh_.joinable())
        loadTh_.join();
}

const AlgorithmConfig& TestPage::judgeConfig() const
{
    // 规则/ROI/阈值取**当前选中相机**那一份（只读）。
    // ★ 那份配置来自 products/<产品>/algorithm.xml，**跟相机开没开毫无关系** ——
    //   所以没有相机照样拿得到，而且判定结果和产线一致。
    Runtime& rt = Runtime::get();
    int cam = rt.focusedCamera();
    if (cam < 0)
        cam = 0;
    if (cam >= rt.cameraCount())
        cam = rt.cameraCount() - 1;
    if (cam < 0)
        cam = 0;
    return rt.algorithmConfig(cam);   // 越界时它自己返回一个空配置，不会崩
}

// ============================ 模型 ============================

void TestPage::startLoadModel()
{
    if (loading_.load())
        return;                    // 上一次还在载
    if (loadTh_.joinable())
        loadTh_.join();

    std::string why;
    const std::string engine = resolveModelFile(modelDir_, &why);
    if (engine.empty())
    {
        modelOk_  = false;
        modelMsg_ = "★ " + (why.empty() ? std::string("模型文件夹不对") : why);
        App::instance()->setStatus(modelMsg_);
        coreLog(("[测试页] 加载模型被拦下：" + modelMsg_).c_str());
        return;
    }

    // ★★ 载模型要几秒 —— **绝不占界面线程**（工程铁律：不许冻界面）。
    //    工作线程造好，draw() 里 join 之后才取走。
    AlgorithmConfig cfg = judgeConfig();   // 拷一份进去，别让工作线程读共享配置
    cfg.modelPath     = modelDir_;         // ★ 模型用**测试页自己选的**那个文件夹
    cfg.modelUnloaded = false;
    cfg.backend       = 1;                 // 1 = GPU（引擎只能走这条路）

    pending_.reset();
    pendingErr_.clear();
    loading_.store(true);

    {
        char lb[640];
        std::snprintf(lb, sizeof(lb), "[测试页] 开始载模型：%s（后台线程，不冻界面）",
                      modelDir_.c_str());
        coreLog(lb);
    }

    loadTh_ = std::thread([this, cfg]() {
        std::string err;
        std::unique_ptr<IDetector> d = makeDetector(cfg, &err);
        pending_    = std::move(d);
        pendingErr_ = err;
        loading_.store(false);     // ★ 写在最后：界面看到 false 时上面两行已经写完
    });
}

void TestPage::pollLoadModel()
{
    if (loading_.load())
        return;
    if (!loadTh_.joinable())
        return;                    // 没有在跑的载入

    loadTh_.join();                // ★ join 之后读 pending_ 才是安全的

    det_ = std::move(pending_);
    if (det_)
    {
        // 桩会自报家门（detector.h 的 isBuiltinDemo）——
        // ★ 这一条就是"模型到底载上没有"的**真话**，不再像以前那样绿字骗人。
        modelOk_ = !det_->isBuiltinDemo();
        if (modelOk_)
            modelMsg_ = std::string("模型已加载 · ") + det_->backendName();
        else
            modelMsg_ = "内置演示（不是模型）：" +
                        (pendingErr_.empty() ? std::string("没有指定模型") : pendingErr_);
    }
    else
    {
        modelOk_  = false;
        modelMsg_ = "模型加载失败：" +
                    (pendingErr_.empty() ? std::string("原因未知") : pendingErr_);
    }

    {
        char lb[768];
        std::snprintf(lb, sizeof(lb), "[测试页] %s%s", modelMsg_.c_str(),
                      det_ ? "" : "（检测器为空）");
        coreLog(lb);
    }
    App::instance()->setStatus(modelMsg_);
    pendingErr_.clear();
}

void TestPage::releaseModel()
{
    det_.reset();
    modelOk_  = false;
    modelMsg_ = "已释放（显存里的那份引擎还回去了）";
    coreLog("[测试页] 已释放这份检测器");
}

void TestPage::drawModelRow()
{
    ui::section("模型（只支持选文件夹：里面有 best.trt 和 predefined_classes.txt）");

    ImGui::TextUnformatted("文件夹");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(620);
    // 只读展示：这一格**不让手打** —— 路径必须由"选文件夹"产生，
    // 免得手打一个打错的路径又来回猜（算法页那边也吃过这个亏）。
    char buf[1024];
    std::snprintf(buf, sizeof(buf), "%s", modelDir_.c_str());
    ImGui::BeginDisabled(true);
    ImGui::InputText("##testmodelpath", buf, sizeof(buf));
    ImGui::EndDisabled();

    ImGui::SameLine();
    if (ImGui::Button("选择模型文件夹…", ImVec2(160, 0)))
    {
        std::string dir;
        if (filedlg::pickFolder("选择模型文件夹（里面要有 best.trt 和 predefined_classes.txt）",
                                dir))
        {
            std::string why;
            const std::string engine = resolveModelFile(dir, &why);
            std::string slashDir = dir;
            if (!slashDir.empty() && slashDir.back() != '/' && slashDir.back() != '\\')
                slashDir += '/';

            if (engine.empty())
            {
                App::instance()->setStatus("★ " + why);
            }
            else if (!fileExistsAt(slashDir + "predefined_classes.txt"))
            {
                App::instance()->setStatus(
                    "★ 这个文件夹里没有 predefined_classes.txt（类别文件）—— "
                    "模型文件夹里要放 best.trt 和 predefined_classes.txt");
            }
            else
            {
                modelDir_ = dir;
                // ★ 记住了（下次打开还在）：软件级设置，**改了立即存**
                App::instance()->setTestModelDir(dir);
                App::instance()->saveAppSettings();
                App::instance()->setStatus("已选模型文件夹：" + dir);
                coreLog(("[测试页] 选了模型文件夹：" + dir).c_str());
            }
        }
    }

    ImGui::SameLine();
    if (loading_.load())
        ImGui::BeginDisabled(true);
    if (ImGui::Button("加载模型", ImVec2(120, 0)))
        startLoadModel();
    if (loading_.load())
        ImGui::EndDisabled();

    ImGui::SameLine();
    if (!det_)
        ImGui::BeginDisabled(true);
    if (ImGui::Button("释放", ImVec2(90, 0)))
        releaseModel();
    if (!det_)
        ImGui::EndDisabled();

    ImGui::SameLine();
    if (loading_.load())
    {
        ImGui::TextColored(theme::warnColor(), "正在加载模型…（几秒，界面没冻）");
    }
    else if (!modelMsg_.empty())
    {
        // 真引擎 = 绿；内置演示 / 失败 = 黄 / 红
        const ImVec4 col = det_ ? (modelOk_ ? theme::okColor() : theme::warnColor())
                                : theme::ngColor();
        ImGui::TextColored(col, "%s", modelMsg_.c_str());
    }
    else
    {
        ImGui::TextDisabled("还没加载模型");
    }

    // 类别表：**从检测器真实读到的那一份**（读不到就是空）
    if (det_)
    {
        const std::vector<std::string> cls = det_->classNames();
        if (cls.empty())
            ImGui::TextDisabled("类别表：还没读到类别文件 —— 模型文件夹里要放 "
                                "predefined_classes.txt（它和 best.trt 配对出现）");
        else
        {
            ImGui::Text("类别表（%zu 类）：", cls.size());
            ImGui::SameLine();
            for (size_t i = 0; i < cls.size(); ++i)
            {
                if (i)
                    ImGui::SameLine();
                ImGui::TextColored(theme::okColor(), "%zu:%s ", i, cls[i].c_str());
            }
        }
    }
}

// ============================ 图像 ============================

void TestPage::drawImageRow()
{
    ui::section("图像");
    if (ImGui::Button("打开图像…", ImVec2(140, 0)))
    {
        std::string picked;
        const std::vector<filedlg::Filter> filters = {
            {"图片 (*.png;*.bmp;*.jpg;*.jpeg;*.tif;*.tiff)",
             "*.png;*.bmp;*.jpg;*.jpeg;*.tif;*.tiff"},
            {"所有文件 (*.*)", "*.*"},
        };
        if (filedlg::openFile("选择一张图像", filters, picked))
        {
            // ★ IMREAD_UNCHANGED 是**故意的**：保持 Mono8 灰度（现场相机就是灰度）
            cv::Mat m = cv::imread(sysPath(picked), cv::IMREAD_UNCHANGED);
            if (m.empty())
            {
                App::instance()->setStatus("★ 这张图读不出来：" + picked);
                coreLog(("[测试页] ★ 读图失败：" + picked).c_str());
            }
            else
            {
                if (m.channels() == 4)
                {
                    cv::Mat tmp;
                    cv::cvtColor(m, tmp, cv::COLOR_BGRA2BGR);
                    m = tmp;
                }
                img_      = m;
                imgPath_  = picked;
                hasResult_ = false;      // 换了图，上一次的结果就作废
                result_    = JudgedFrame{};
                testMsg_.clear();
                App::instance()->setStatus("已打开图像：" + picked);
                {
                    char lb[640];
                    std::snprintf(lb, sizeof(lb), "[测试页] 打开图像：%s（%dx%d，%d 通道）",
                                  picked.c_str(), img_.cols, img_.rows, img_.channels());
                    coreLog(lb);
                }
            }
        }
    }

    ImGui::SameLine();
    if (!img_.empty())
        ImGui::TextDisabled("%s ｜ %d x %d ｜ %d 通道", imgPath_.c_str(),
                            img_.cols, img_.rows, img_.channels());
    else
        ImGui::TextDisabled("还没打开图像");
}

// ============================ 跑测试 ============================

void TestPage::runTest()
{
    if (!det_ || img_.empty())
        return;

    const AlgorithmConfig& cfg = judgeConfig();   // 只读，不改它

    // ★ ImageBuffer 的 width/height 是**构造时**定的（frame.h），
    //   所以这里 clone 一份再包 —— 之后谁也别再改这个 Mat 的尺寸。
    ImageBufferPtr ib = std::make_shared<ImageBuffer>(img_.clone());

    const uint64_t t0 = nowNs();

    std::vector<Detection> raw;
    std::string err;
    const bool ok = det_->infer(*ib, cfg, raw, &err);

    const uint64_t costUs = (nowNs() - t0) / 1000ULL;

    result_     = JudgedFrame{};
    result_.frameId = ++seq_;
    result_.image   = ib;
    result_.costUs  = costUs;

    if (!ok)
    {
        // ★★ 推理失败**绝不等于**"这张图没有目标"（detector.h 的接口说明）。
        //    当成"无目标"会一路判成 OK —— 那是这个工程最忌讳的假 OK。
        // 2026-10-19：结果只有 OK / NG（算不出来就是 NG），测试页也照此显示。
        result_.state  = ResultState::Ng;
        result_.reason = err.empty() ? "infer_failed" : err;
        testMsg_ = "★ 推理失败：" + result_.reason;
        hasResult_ = true;
        coreLog(("[测试页] ★ 推理失败：" + result_.reason).c_str());
        App::instance()->setStatus(testMsg_);
        return;
    }

    // 完整判定链：类别过滤 → ROI 判定（都是纯逻辑，跟相机无关）
    std::vector<Detection>         accepted;
    std::vector<FilteredDetection> filtered;
    filterDets(raw, cfg.classRules, accepted, &filtered);
    const FrameDecision decision = evaluateFrame(cfg.rois, cfg.classRules, accepted);

    result_.boxes  = std::move(filtered);
    result_.state  = decision.state;
    result_.reason = decision.reason;
    hasResult_     = true;

    {
        char lb[768];
        std::snprintf(lb, sizeof(lb),
                      "[测试页] 测完：检出 %zu 框 → 过滤后 %zu → 判定 %s（%s）｜%llu us",
                      raw.size(), accepted.size(), resultStateName(decision.state),
                      decision.reason.c_str(), static_cast<unsigned long long>(costUs));
        coreLog(lb);
        testMsg_ = lb;
    }
    App::instance()->setStatus(testMsg_);
}

void TestPage::drawRunRow()
{
    ui::section("测试");

    const bool canRun = (det_ != nullptr) && !img_.empty();
    if (!canRun)
        ImGui::BeginDisabled(true);
    ImGui::PushStyleColor(ImGuiCol_Button, theme::okColor());
    if (ImGui::Button("开始测试", ImVec2(160, 38)))
        runTest();
    ImGui::PopStyleColor();
    if (!canRun)
        ImGui::EndDisabled();

    ImGui::SameLine();
    if (!det_)
        ImGui::TextDisabled("先「加载模型」");
    else if (img_.empty())
        ImGui::TextDisabled("先「打开图像」");
    else
        ImGui::TextDisabled("会用「当前选中相机」的规则/ROI/阈值来判（只读，不改产线配置）");

    ImGui::SameLine();
    if (hasResult_)
    {
        const ImVec4 col = (result_.state == ResultState::Ng)      ? theme::ngColor()
                           : (result_.state == ResultState::Ok)    ? theme::okColor()
                                                                   : theme::warnColor();
        ImGui::TextColored(col, "本次结果：%s", resultStateName(result_.state));
    }
}

// ============================ 画布 ============================

void TestPage::drawCanvas()
{
    ui::section("图像与结果");

    ImGui::BeginChild("##test_canvas", ImVec2(0, 0), ImGuiChildFlags_Borders);

    const ImVec2 p0   = ImGui::GetCursorScreenPos();
    const ImVec2 area = ImGui::GetContentRegionAvail();
    // 先占位（拿到交互区），再往上画
    ImGui::InvisibleButton("##canvas_btn", area);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p1(p0.x + area.x, p0.y + area.y);

    if (img_.empty())
    {
        dl->AddText(ImVec2(p0.x + 12, p0.y + 12), IM_COL32(200, 170, 120, 255),
                    "还没有图像 —— 点上面的「打开图像…」选一张。\n"
                    "（这一页不需要相机、不需要板卡，本机就能测）");
        ImGui::EndChild();
        return;
    }

    const ImTextureID tex = tex_.upload(img_);
    const int iw = img_.cols;
    const int ih = img_.rows;

    // ---- 等比缩放并居中（与算法页同一套算法）----
    const float  s  = std::min(area.x / static_cast<float>(iw), area.y / static_cast<float>(ih));
    const float  dw = iw * s, dh = ih * s;
    const ImVec2 org((p0.x + p1.x) * 0.5f - dw * 0.5f, (p0.y + p1.y) * 0.5f - dh * 0.5f);

    dl->PushClipRect(p0, p1, true);
    dl->AddImage(tex, org, ImVec2(org.x + dw, org.y + dh));
    dl->AddRect(org, ImVec2(org.x + dw, org.y + dh), IM_COL32(90, 100, 110, 255));

    auto toScreen = [&](float x, float y) { return ImVec2(org.x + x * s, org.y + y * s); };

    // ---- 当前 ROI（只显示，不拖动）----
    //   用算法页那套配色，一眼看出"规则配在哪、目标落不落得进去"。
    const AlgorithmConfig& cfg = judgeConfig();
    for (size_t i = 0; i < cfg.rois.size(); ++i)
    {
        const RoiRule& r = cfg.rois[i];
        std::string verr;
        const bool okRule = validRoi(r, verr);
        ImU32 col;
        if (!okRule)          col = IM_COL32(220, 70, 60, 255);   // 配错 → 红
        else if (!r.enabled)  col = IM_COL32(120, 130, 140, 220); // 没启用 → 灰
        else                  col = IM_COL32(80, 220, 255, 255);  // 正常 → 青

        const ImVec2 a0 = toScreen(static_cast<float>(r.region.x), static_cast<float>(r.region.y));
        const ImVec2 a1 = toScreen(static_cast<float>(r.region.x + r.region.width),
                                   static_cast<float>(r.region.y + r.region.height));
        dl->AddRect(a0, a1, col, 0.0f, 0, 2.0f);

        char label[128];
        std::snprintf(label, sizeof(label), "%s%s", r.name.c_str(), r.enabled ? "" : "（停用）");
        const ImVec2 ts = ImGui::CalcTextSize(label);
        dl->AddRectFilled(ImVec2(a0.x, a0.y - 18), ImVec2(a0.x + ts.x + 8, a0.y),
                          IM_COL32(0, 0, 0, 150));
        dl->AddText(ImVec2(a0.x + 4, a0.y - 17), col, label);
    }

    // ---- 判定叠加：检测框 + NG/OK 徽标 + 耗时 + 中文原因（与运行页/算法页同一份画法）----
    const ImVec2 clip1(org.x + dw, org.y + dh);
    if (hasResult_)
    {
        ui::drawJudgedOverlay(dl, org, ImVec2(dw, dh), iw, ih, org, clip1, result_);
        ui::drawSourceTag(dl, p0, clip1, "测试结果（这张图）", theme::okColor());
    }
    else
    {
        ui::drawSourceTag(dl, p0, clip1, "还没测 —— 点上面的「开始测试」", theme::warnColor());
    }

    dl->PopClipRect();
    ImGui::EndChild();
}

// ============================ 入口 ============================

void TestPage::draw()
{
    pollLoadModel();     // ★ 先收异步载入的结果（每帧看一眼）

    ui::pageTitle("测试", "不接相机也能测：加载模型 → 打开图像 → 开始测试（走完整判定链）");

    // 第一次进来把上次选的模型文件夹捞出来（存的是软件级设置）
    if (modelDir_.empty())
    {
        const std::string& saved = App::instance()->testModelDir();
        if (!saved.empty())
            modelDir_ = saved;
    }

    drawModelRow();
    drawImageRow();
    drawRunRow();

    ImGui::Dummy(ImVec2(0, 4));
    drawCanvas();
}

} // namespace yj
