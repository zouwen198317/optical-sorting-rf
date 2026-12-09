#include "core/runtime.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include <windows.h>
#include <mmsystem.h>

#include <opencv2/imgcodecs.hpp>   // ROI 底图的 imread / imwrite

#include "core/alarm.h"
#include "core/config_store.h"
#include "core/camera/cam_ds.h"
#include "core/camera/cam_haik.h"
#include "core/camera/cam_mind.h"
#include "core/common.h"
#include "core/win_path.h"   // 窄字符文件接口要过 sysPath()
#include "core/infer/model_path.h"   // resolveModelFile：模型路径可能是**文件夹**

namespace yj {

namespace {


// Windows 默认定时器粒度约 15.6ms —— 这意味着 sleep_for(5ms) 实际可能睡 15ms。
// 本工程大量靠短睡眠实现超时窗口与工位节拍，"50ms 窗口"这种数字要可信，
// 就必须先把粒度提到 1ms。少了这一步，时序类测试会莫名其妙地失败，
// 而且失败得毫无规律（实测：注入 15ms 的算法耗时，等待被抖成 41ms 而误判超时）。
struct TimerResolutionGuard {
    TimerResolutionGuard()  { timeBeginPeriod(1); }
    ~TimerResolutionGuard() { timeEndPeriod(1); }
};

void ensureTimerResolution()
{
    static TimerResolutionGuard guard;
    (void)guard;
}

// 现场拓扑是 5 台全海康、全部硬触发，新建的相机默认照这个来
CameraConfig makeDefaultCameraConfig(int index)
{
    CameraConfig cc;
    char name[64];
    std::snprintf(name, sizeof(name), "相机 %d", index + 1);
    cc.name = name;
    cc.vendor = "海康";   // 现场只上海康与度申两家
    cc.serial = "SYN-" + std::to_string(index + 1);
    cc.width = 640;
    cc.height = 480;
    cc.frameRate = 25.0;
    cc.triggerEnabled = true;      // 现场全硬触发
    cc.softwareTrigger = false;
    cc.triggerLine = 0;
    cc.triggerInputType = CAM_TRIG_POS_EDGE;
    cc.framesPerTrigger = 1;
    cc.exposureUs = 500.0;   // 用户 2026-09-12：默认 500 微秒
    return cc;
}

} // namespace

// 默认拍照脉冲点，见 runtime.h 里的说明（现场真实值）。
void Runtime::fillDefaultMotionPoints(CameraPoint* out)
{
    if (out == nullptr)
        return;
    for (int i = 0; i < kMaxCameraSlots; ++i)
        out[i] = CameraPoint{};

    const long           pos[4]  = { 21234, 57777, 97444, 122222 };
    const unsigned short io[4]   = { 0, 1, 2, 3 };
    const unsigned short mode[4] = { 17, 17, 17, 18 };
    for (int i = 0; i < 4; ++i)
    {
        out[i].enabled      = true;
        out[i].position     = pos[i];
        out[i].motionDir    = 0;
        out[i].actionMode   = mode[i];
        out[i].actionIO     = io[i];
        out[i].delayMs      = 1.0;
        out[i].triggerCount = 0;   // 默认 0（用户 2026-09-13；原来是 1）
    }
}

// ★★ 这条线程同时管"相机参数下发"和"**模型重载**"。
//
//   2026-09-15 查「点了加载模型没有任何反应」时发现：`shutdown()` 里
//   `camApplyQuit_ = true` + join，**而这个标志永远不会被复位** ——
//   于是**只要 shutdown 被调过一次，模型重载就永远没人处理了**
//   （`algoReloadPending_` 挂上去也没人取）。单测里就是这么废掉的：
//   test_core 有几处在用例之间调 `rt.shutdown()` 清台架，之后所有用例的
//   模型重载全是死的 —— 这条线是**测出来的**，不是猜的。
//
//   所以：**线程要能重新起来**。`rebuild()` 是"重新激活"那条路，在那里补一次。
void Runtime::startCamApplyThread()
{
    if (camApplyTh_.joinable())
        return;                       // 还活着，不动它
    camApplyQuit_.store(false);
    camApplyTh_ = std::thread(&Runtime::camApplyLoop, this);
}

Runtime::Runtime()
{
    // ★ 2026-09-21：对账诊断开关（与几何测量页的 YJ_DIAG 同一个开关；不设时零成本）
    {
        const char* v = std::getenv("YJ_DIAG");
        motionAccountDiag_ = (v != nullptr && v[0] == '1');
    }
    // 相机参数下发线程（见 applyCameraConfig 的说明）
    startCamApplyThread();
    imageSaveService_.start();
    coreLog("[启动] 相机参数下发 / 模型重载线程已启动");

    // 填默认拍照脉冲点（现场真实值，见 fillDefaultMotionPoints 的说明）。
    // 产品 xml 里存过的话，loadConfig 会覆盖掉这里。
    fillDefaultMotionPoints(motionPoints_);
}

Runtime::~Runtime()
{
    // 先让下发线程停下来再拆别的（它可能正在调某个相机的 SDK）
    camApplyQuit_.store(true);
    camApplyCv_.notify_all();
    if (camApplyTh_.joinable())
        camApplyTh_.join();
    imageSaveService_.stop();
}

Runtime& Runtime::get()
{
    ensureTimerResolution();
    static Runtime inst;
    return inst;
}

void Runtime::buildDefaultRig(int cameraCount)
{
    if (cameraCount < 1)
        cameraCount = 1;
    if (cameraCount > kMaxCameras)
        cameraCount = kMaxCameras;

    shutdown();
    inject_.assign(static_cast<size_t>(cameraCount), SyntheticOptions{});
    algoDelayUs_.assign(static_cast<size_t>(cameraCount), 0);
    frameCap_.assign(static_cast<size_t>(cameraCount), 32);     // 帧交接缓冲
    resultCap_.assign(static_cast<size_t>(cameraCount), 300);   // 跨相机间距（约 300 颗料）

    // 每台相机各自一套算法配置
    algos_.clear();
    for (int i = 0; i < cameraCount; ++i)
        algos_.push_back(makeDefaultAlgorithm(i));

    // 现场拓扑：只有末相机带输出（它负责触发统计并给运控发 OK/NG）
    outputs_.assign(static_cast<size_t>(cameraCount), false);
    outputs_[static_cast<size_t>(cameraCount - 1)] = true;

    focused_ = 0;
    rebuild();
}

// 加一台相机：保持已有相机与流水线不动，只追加。
// 重跑 rebuild() 也行，但那会把已经跑着的链路全拆了重建，界面上会闪。
void Runtime::addCamera(bool withOutput)
{
    const bool wasRunning = running();
    if (wasRunning)
        stopRun();

    const size_t idx = algos_.size();
    inject_.push_back(SyntheticOptions{});
    algoDelayUs_.push_back(0);
    frameCap_.push_back(32);
    resultCap_.push_back(300);
    algos_.push_back(makeDefaultAlgorithm(static_cast<int>(idx)));
    camCfgs_.push_back(makeDefaultCameraConfig(static_cast<int>(idx)));

    // 带输出相机全局只允许一台（它是统计的触发点）。
    // 新加一台带输出的，就把原来那台的输出身份摘掉。
    if (withOutput)
        outputs_.assign(outputs_.size(), false);
    outputs_.push_back(withOutput);

    focused_ = static_cast<int>(idx);
    rebuild();
    if (wasRunning)
        startRun();
}

// 见头文件：由相机配置派生、必须推给流水线的东西**集中在这里**。
void Runtime::pushDerivedCameraState(int cameraIndex)
{
    if (cameraIndex < 0) return;
    if (cameraIndex >= static_cast<int>(pipes_.size())) return;
    if (cameraIndex >= static_cast<int>(camCfgs_.size())) return;
    if (!pipes_[static_cast<size_t>(cameraIndex)]) return;

    const CameraConfig& cc = camCfgs_[static_cast<size_t>(cameraIndex)];
    CameraPipeline* p = pipes_[static_cast<size_t>(cameraIndex)].get();
    p->setImageTransform(cc.imageXform);      // 旋转 / 镜像
    p->setTriggerMode(cc.triggerEnabled);     // 取帧策略：触发=一帧不丢 / 连续=只留最新
}

void Runtime::setAlgorithmPreview(bool on)
{
    algoPreview_.store(on);
    applyAlgorithmPreview();
}

// 把"试算"状态落到每条流水线上。
// ⚠ 作业在跑时**不插手** —— 那会儿由 startRun/stopRun 管，两边都动会打架。
void Runtime::applyAlgorithmPreview()
{
    if (running_.load())
        return;

    for (auto& p : pipes_)
    {
        if (!p)
            continue;
        if (algoPreview_.load())
        {
            // 试算：判定不进统计（jobActive=false），但工作线程要起来
            p->setJobActive(false);
            p->start();      // 已经起来的话是空操作
        }
        else
        {
            p->stop();
        }
    }
}

void Runtime::applyAlgorithmConfig(int cameraIndex)
{
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(pipes_.size()))
        return;
    if (cameraIndex >= static_cast<int>(algos_.size()))
        return;
    pipes_[static_cast<size_t>(cameraIndex)]
        ->setAlgorithmConfig(algos_[static_cast<size_t>(cameraIndex)]);
    pushParticipation();   // ★ 勾/取消勾算法 ⇒ 参与位立刻生效（见 pushParticipation 说明）
}

// ============================================================================
// ★★★ 2026-09-21：归总改造（与 img_jiheyj 同一套口径）——「参与位」下发
//
//   用户口径：「**汇总台数**：如果某台出 Invalid，可以读取他，但**不在归总算 OK/NG**，
//             忽略他；或者如果不计算那台，**那台就直接算 OK**」；
//             「**没勾算法**，那台相机直接算 OK」。
//
//   ⇒ 一台相机"参与测量"的判据（只看配置，不看这一帧的结果）：
//       · 算法页**勾了**这台（`enabled == true`）⇒ 参与测量；
//       · **没勾**（`enabled == false`，流水线那边这一帧会给出 `algorithm_disabled`）
//         ⇒ **不参与**（当 OK，不计票）。
//   ⇒ 参与位一变（勾/取消勾算法、加/减相机）立刻重下发：
//       调用点 = rebuild()、applyAlgorithmConfig()、startRun()。
//   ⚠ 不参与的台仍然要**读它的结果并清掉队列**（不然那条队列会一直涨），
//     只是不进票数 —— 见 Aggregator::setParticipation。
// ============================================================================
void Runtime::pushParticipation()
{
    if (!agg_)
        return;
    const int n = static_cast<int>(camCfgs_.size());
    if (n <= 0)
    {
        // 配置还没读进来：退回"流水线有几台就几台 + 都参与"
        std::vector<uint8_t> part(std::max<size_t>(1, pipes_.size()), 1);
        agg_->setParticipation(part.data(), static_cast<int>(part.size()));
        return;
    }
    std::vector<uint8_t> part(static_cast<size_t>(n), 0);
    for (int i = 0; i < n; ++i)
    {
        if (i >= static_cast<int>(algos_.size()))
        {
            part[static_cast<size_t>(i)] = 1;   // 没读到算法配置 ⇒ 按"参与"（老行为）
            continue;
        }
        // 本工程只有检测一条路：勾了算法 = 参与测量
        part[static_cast<size_t>(i)] = algos_[static_cast<size_t>(i)].enabled ? 1 : 0;
    }
    agg_->setParticipation(part.data(), n);
}

// 界面上的「加载模型」。
// 只做两件事：把配置推给流水线 + 挂重载标志。真正载入由工作线程在下一轮做 ——
// 在界面线程里直接换检测器会和正在推理的线程抢对象。
bool Runtime::loadAlgorithmModel(int cameraIndex, std::string* error)
{
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(pipes_.size()))
    {
        if (error)
            *error = "相机下标越界";
        return false;
    }
    const AlgorithmConfig& a = algos_[static_cast<size_t>(cameraIndex)];
    if (a.modelPath.empty())
    {
        if (error)
            *error = "模型路径为空";
        return false;
    }
    // 先检查模型在不在 —— 让用户在界面上立刻看到"路径不对"，
    // 而不是等到工作线程重载完才从状态行里发现。
    //
    // ★★ 这里**必须先解析**，不能用 fopen 直接开 a.modelPath：
    //    用户 2026-09-15 起「浏览」存的是**文件夹**（见 model_path.h），
    //    而 Windows 上 fopen 打不开目录（实测 errno=13）——
    //    那样一 fopen 必然失败，界面会弹一句**不符实**的「模型文件打不开：<文件夹>」，
    //    可后台照样把配置推下去、引擎其实载得上（引擎走的就是 resolveModelFile）。
    //    → 校验和真正加载**用同一条解析**，说的才是同一件事。
    std::string why;
    const std::string enginePath = resolveModelFile(a.modelPath, &why);
    if (enginePath.empty())
    {
        if (error)
            *error = why.empty() ? std::string("模型文件打不开：") + a.modelPath : why;
        return false;
    }
    std::FILE* fp = std::fopen(sysPath(enginePath).c_str(), "rb");
    if (!fp)
    {
        if (error)
            *error = "模型文件打不开：" + enginePath;
        return false;
    }
    std::fclose(fp);

    // 点「加载模型」= 解除卸载状态
    if (cameraIndex < static_cast<int>(algos_.size()))
        algos_[static_cast<size_t>(cameraIndex)].modelUnloaded = false;

    applyAlgorithmConfig(cameraIndex);

    // ★ 交给后台线程去载，**不要在这里同步载** —— 载模型要几秒，会把界面冻住。
    //   后台线程会判断该路有没有在跑：没在跑就直接换，在跑就退回延迟重载
    //   （见 CameraPipeline::reloadDetectorNow）。
    if (cameraIndex < kMaxCameras)
    {
        algoReloadPending_[cameraIndex].store(true);
        {
            std::lock_guard<std::mutex> lk(camApplyMtx_);
        }
        camApplyCv_.notify_one();
    }
    else
    {
        // ⚠ 下标越界 = 标志挂不上 = **点了加载永远不会有人去载**。
        //   以前这里**静默什么都不做**（函数照样 return true，界面报"已开始加载"）。
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "[模型] ★相机%d 超出 kMaxCameras(%d)，**重载标志挂不上** —— 不会载",
                      cameraIndex + 1, kMaxCameras);
        coreLog(buf);
    }
    return true;
}

void Runtime::unloadAlgorithmModel(int cameraIndex, std::string* error)
{
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(pipes_.size()))
    {
        if (error)
            *error = "相机下标越界";
        return;
    }
    // ★ 只置"卸载"意图位，**不动用户配的 backend**。
    //   原来是直接 `backend = 0` —— 卸载会把用户的配置改掉，
    //   于是之后再点「加载模型」也只能拿到内置检测（文档里记的 G8）。
    if (cameraIndex < static_cast<int>(algos_.size()))
        algos_[static_cast<size_t>(cameraIndex)].modelUnloaded = true;
    applyAlgorithmConfig(cameraIndex);
    if (cameraIndex < kMaxCameras)
    {
        algoReloadPending_[cameraIndex].store(true);
        {
            std::lock_guard<std::mutex> lk(camApplyMtx_);
        }
        camApplyCv_.notify_one();
    }
}

std::string Runtime::algorithmModelStatus(int cameraIndex) const
{
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(pipes_.size()))
        return "未加载模型";
    return pipes_[static_cast<size_t>(cameraIndex)]->detectorStatus();
}

// ★ 模型状态枚举 —— 界面据此判色/判文案，**不再靠字符串前缀嗅探**。
CameraPipeline::ModelState Runtime::algorithmModelState(int cameraIndex) const
{
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(pipes_.size()))
        return CameraPipeline::ModelState::NotLoaded;
    return pipes_[static_cast<size_t>(cameraIndex)]->modelState();
}

// ★ 本模型实际用的类别名（检测器读的那一份，不是界面自己再读一遍的）
std::vector<std::string> Runtime::algorithmClassNames(int cameraIndex) const
{
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(pipes_.size()))
        return {};
    return pipes_[static_cast<size_t>(cameraIndex)]->detectorClassNames();
}

// ★ 诊断/测试用：见头文件。挂着 = "这次换模型还没等到检测器真建出来"。
bool Runtime::algoSyncPending(int cameraIndex) const
{
    if (cameraIndex < 0 || cameraIndex >= kMaxCameras)
        return false;
    return algoSyncPending_[cameraIndex].load();
}

// ★ 诊断：几个"按相机"的数组各有多少条（见头文件 —— "前几台好、后几台崩"先查这个）。
Runtime::Sizes Runtime::sizes() const
{
    Sizes s;
    s.algos   = static_cast<int>(algos_.size());
    s.camCfgs = static_cast<int>(camCfgs_.size());
    s.pipes   = static_cast<int>(pipes_.size());
    s.cameras = static_cast<int>(cameras_.size());
    {
        std::lock_guard<std::mutex> lk(baseImgMtx_);
        s.baseImg = static_cast<int>(algoBaseImg_.size());
    }
    return s;
}

bool Runtime::syncClassRulesToModel(int cameraIndex, std::string* whatChanged)
{
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(algos_.size()))
        return false;

    const std::vector<std::string> names = algorithmClassNames(cameraIndex);

    // ★★ 留痕（2026-09-21）：这张表**为什么**是现在这几行，日志里必须查得到。
    //
    //   用户报「载的 predefined_classes.txt 明明 7 类，表里只有 6 行」——
    //   这一句把**三条线索摆在同一行**：检测器报回几类（带名字）、
    //   表里现在几行（带名字）、这台相机的模型状态。
    //     · 报回 7 类、表里 6 行  → 是"同步没走到"（本次修的就是它）
    //     · 报回 6 类、表里 6 行  → 检测器读的**不是那份文件** / 跑的是内置演示
    //     · 报回 0 类（中括号空） → 没读到类别文件（桩或载失败）
    //   以前只能靠猜；现在一眼分开。
    {
        auto joinNames = [](const std::vector<ClassFilterRule>& v) {
            std::string s;
            for (size_t k = 0; k < v.size(); ++k)
            {
                if (k) s += ",";
                s += v[k].className;
                if (s.size() > 300) { s += ",…"; break; }   // 防超长刷屏
            }
            return s;
        };
        std::string nm;
        for (size_t k = 0; k < names.size(); ++k)
        {
            if (k) nm += ",";
            nm += names[k];
            if (nm.size() > 300) { nm += ",…"; break; }
        }

        char buf[1024];
        std::snprintf(buf, sizeof(buf),
                      "[类别过滤] 相机%d 同步检查：检测器报回 %zu 类[%s]；表里现有 %zu 行[%s]",
                      cameraIndex + 1, names.size(), nm.c_str(),
                      algos_[static_cast<size_t>(cameraIndex)].classRules.size(),
                      joinNames(algos_[static_cast<size_t>(cameraIndex)].classRules).c_str());
        coreLog(buf);
    }

    // ★ 读不到类别名就**不要动**用户的规则 —— 一次清空是灾难性的。
    if (names.empty())
        return false;

    AlgorithmConfig& a = algos_[static_cast<size_t>(cameraIndex)];

    std::vector<ClassFilterRule> rebuilt;
    rebuilt.reserve(names.size());
    int kept = 0, added = 0;
    for (size_t i = 0; i < names.size(); ++i)
    {
        const std::string& nm = names[i];
        // 同名就沿用用户那条（**阈值全保住**），只把 classId 对齐到模型的编号
        auto it = std::find_if(a.classRules.begin(), a.classRules.end(),
                               [&](const ClassFilterRule& r) { return r.className == nm; });
        ClassFilterRule r = (it != a.classRules.end()) ? *it : ClassFilterRule{};
        if (it != a.classRules.end())
            ++kept;
        else
            ++added;
        r.classId   = static_cast<int>(i);
        r.className = nm;
        rebuilt.push_back(r);
    }

    // 模型里没有了的类别 → 丢掉（数量减法，用来报给用户）
    const int removed = static_cast<int>(a.classRules.size()) - kept;

    const bool changed = (rebuilt.size() != a.classRules.size()) || (added > 0) || (removed > 0);
    if (!changed)
        return false;

    a.classRules = std::move(rebuilt);
    applyAlgorithmConfig(cameraIndex);

    if (whatChanged)
    {
        char buf[224];
        std::snprintf(buf, sizeof(buf),
                      "类别过滤已按模型自动更新：共 %zu 类（保留 %d 条、新增 %d、移除 %d）",
                      a.classRules.size(), kept, added, removed);
        *whatChanged = buf;
    }
    return true;
}

// ================= ★ ROI 底图 =================

void Runtime::setAlgorithmBaseImage(int cameraIndex, const cv::Mat& m)
{
    if (cameraIndex < 0 || cameraIndex >= kMaxCameras)
        return;
    std::lock_guard<std::mutex> lk(baseImgMtx_);
    if (algos_.size() != algoBaseImg_.size())
        algoBaseImg_.resize(algos_.size());
    if (cameraIndex >= static_cast<int>(algoBaseImg_.size()))
        return;

    algoBaseImg_[static_cast<size_t>(cameraIndex)] = m;   // cv::Mat 赋值是浅引用，便宜

    AlgorithmConfig& a = algos_[static_cast<size_t>(cameraIndex)];
    if (m.empty())
    {
        a.baseImageRef.clear();
        a.baseImageW = a.baseImageH = 0;
    }
    else
    {
        a.baseImageW = m.cols;
        a.baseImageH = m.rows;
    }
}

cv::Mat Runtime::algorithmBaseImage(int cameraIndex) const
{
    std::lock_guard<std::mutex> lk(baseImgMtx_);
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(algoBaseImg_.size()))
        return {};
    return algoBaseImg_[static_cast<size_t>(cameraIndex)];
}

bool Runtime::saveAlgorithmBaseImages(const std::string& dir, std::string* error)
{
    std::lock_guard<std::mutex> lk(baseImgMtx_);
    if (algoBaseImg_.size() != algos_.size())
        algoBaseImg_.resize(algos_.size());

    for (size_t i = 0; i < algos_.size(); ++i)
    {
        AlgorithmConfig& a = algos_[i];
        const cv::Mat&   m = algoBaseImg_[i];

        if (m.empty())
        {
            a.baseImageRef.clear();
            a.baseImageW = a.baseImageH = 0;
            continue;
        }

        char name[64];
        std::snprintf(name, sizeof(name), "roi_base_cam%zu.png", i + 1);
        const std::string path = dir + "/" + name;

        // 先写临时文件再改名 —— 中途失败不会留下一个半截的 PNG
        //   （参考工程编程页也是这么做的）。
        const std::string tmp = path + ".tmp.png";
        if (!cv::imwrite(sysPath(tmp), m))
        {
            if (error)
                *error = std::string("底图写盘失败：") + tmp;
            return false;
        }
        // ★★★ **必须先删目标再改名。**
        //
        //   Windows 的 `std::rename` 在**目标已存在时会失败**（POSIX 会覆盖，Windows 不会）。
        //   少了这一句的后果极其隐蔽：第一次保存时 PNG 还不存在 → 成功；
        //   之后每一次都失败 → 而调用方（App::savePageConfig）看到 false 就
        //   **直接返回、根本不去写配置** → 用户看到的是
        //   「我改了、点了保存，重开还是上一次的状态」——**一个参数都没存进去**。
        //
        //   2026-09-12 实测就是这么卡住的，日志里只留了一行
        //   `[配置] ★底图保存失败 底图改名失败：…roi_base_cam1.png`。
        //   `config_store.cpp` 里 XML 的保存**本来就是这么写的**（remove 再 rename），
        //   这里漏抄了那一步。
        std::remove(path.c_str());
        if (std::rename(tmp.c_str(), path.c_str()) != 0)
        {
            std::remove(tmp.c_str());
            if (error)
                *error = std::string("底图改名失败：") + path;
            return false;
        }

        a.baseImageRef = name;
        a.baseImageW   = m.cols;
        a.baseImageH   = m.rows;
    }
    return true;
}

std::string Runtime::verifyAlgorithmFile(const std::string& path) const
{
    ini::Document d;
    if (!ini::load(path, d))
        return "★ 回读校验失败：文件读不回来 " + path;

    std::string out = "回读校验：";
    int bad = 0;
    for (size_t i = 0; i < algos_.size(); ++i)
    {
        const std::string sec = "algo" + std::to_string(i);   // 与 algoSec() 同构
        const AlgorithmConfig& a = algos_[i];

        const long crc = ini::getLong(d, sec, "classrulecount", -1);
        const long roc = ini::getLong(d, sec, "roicount", -1);

        // ★ 光比条数不够：条数一样、**值不一样**时（比如界面在改一个临时对象、
        //   而保存写的是旧值）条数照样对得上。所以再比一个**具体的值**。
        const std::string cr0 = ini::getStr(d, sec, "classrule0");
        float savedMaxConf = -1.0f;
        {
            // "id|名字|启用|minConf|maxConf|..." → 取第 5 段
            int seg = 0;
            size_t b = 0;
            while (b <= cr0.size())
            {
                const size_t e = cr0.find('|', b);
                const std::string f = cr0.substr(b, (e == std::string::npos) ? std::string::npos : e - b);
                if (++seg == 5) { savedMaxConf = static_cast<float>(std::strtod(f.c_str(), nullptr)); break; }
                if (e == std::string::npos) break;
                b = e + 1;
            }
        }
        const float memMaxConf = a.classRules.empty() ? -1.0f : a.classRules[0].maxConfidence;
        const bool okVal = (savedMaxConf < 0.0f) ||
                           (std::fabs(savedMaxConf - memMaxConf) < 0.005f);

        const bool okRule = (crc == static_cast<long>(a.classRules.size()));
        const bool okRoi  = (roc == static_cast<long>(a.rois.size()));
        if (!okRule || !okRoi || !okVal)
            ++bad;

        char buf[224];
        std::snprintf(buf, sizeof(buf), " 相机%zu 规则%ld/%zu%s ROI%ld/%zu%s 首条maxConf %.2f/%.2f%s",
                      i + 1, crc, a.classRules.size(), okRule ? "" : "✗",
                      roc, a.rois.size(), okRoi ? "" : "✗",
                      savedMaxConf, memMaxConf, okVal ? "" : "✗");
        out += buf;
        if (i + 1 < algos_.size())
            out += "；";
    }
    if (bad == 0)
        out += "  —— 全部一致 ✓";
    else
        out += "  —— ★ 有 " + std::to_string(bad) + " 台对不上！";
    return out;
}

bool Runtime::loadAlgorithmBaseImages(const std::string& dir, std::string* error)
{
    std::lock_guard<std::mutex> lk(baseImgMtx_);
    if (algoBaseImg_.size() != algos_.size())
        algoBaseImg_.resize(algos_.size());

    for (size_t i = 0; i < algos_.size(); ++i)
    {
        AlgorithmConfig& a = algos_[i];
        if (a.baseImageRef.empty())
        {
            algoBaseImg_[i] = cv::Mat{};
            continue;
        }

        const std::string path = dir + "/" + a.baseImageRef;
        cv::Mat m = cv::imread(sysPath(path), cv::IMREAD_UNCHANGED);
        if (m.empty())
        {
            algoBaseImg_[i] = cv::Mat{};
            coreLog(("[底图] ★相机 " + std::to_string(i + 1) + " 的 ROI 底图读不到：" + path +
                     "（ROI 仍按原坐标生效，但界面上没有底图可看）").c_str());
            a.baseImageRef.clear();
            a.baseImageW = a.baseImageH = 0;
            if (error)
                *error = "底图读不到：" + path;
            continue;
        }

        algoBaseImg_[i] = m;

        // ★★ 尺寸对不上就是"ROI 与图像坐标系对不上"——这是参考工程**没有**校验、
        //    因而会**静默错位**的那一档。这里必须说出来。
        if (a.baseImageW > 0 && a.baseImageH > 0 &&
            (m.cols != a.baseImageW || m.rows != a.baseImageH))
        {
            char buf[320];
            std::snprintf(buf, sizeof(buf),
                          "[底图] ★相机 %zu 的 ROI 底图尺寸变了（配置记的是 %dx%d，"
                          "文件实际是 %dx%d）——这套 ROI 是按旧尺寸画的，坐标可能对不上，请重新确认",
                          i + 1, a.baseImageW, a.baseImageH, m.cols, m.rows);
            coreLog(buf);
        }
        a.baseImageW = m.cols;
        a.baseImageH = m.rows;
    }
    return true;
}

// 删掉一台相机：五份并列数组都要跟着删，否则下标会错位
void Runtime::removeCamera(int index)
{
    const int n = static_cast<int>(algos_.size());
    if (n <= 1 || index < 0 || index >= n)
        return;   // 至少留一台

    const bool wasRunning = running();
    if (wasRunning)
        stopRun();

    auto drop = [index](auto& vec) {
        if (index < static_cast<int>(vec.size()))
            vec.erase(vec.begin() + index);
    };
    drop(inject_);
    drop(algoDelayUs_);
    drop(frameCap_);
    drop(resultCap_);
    drop(algos_);
    drop(camCfgs_);
    drop(outputs_);

    // 至少保留一台带输出相机，否则统计没触发源
    bool anyOutput = false;
    for (bool b : outputs_)
        if (b) anyOutput = true;
    if (!anyOutput && !outputs_.empty())
        outputs_.back() = true;

    if (focused_ >= static_cast<int>(algos_.size()))
        focused_ = static_cast<int>(algos_.size()) - 1;

    rebuild();
    if (wasRunning)
        startRun();
}

void Runtime::setCameraCount(int count)
{
    if (count < 1) count = 1;
    if (count > kMaxCameras) count = kMaxCameras;

    const bool wasRunning = running();
    if (wasRunning)
        stopRun();

    while (static_cast<int>(algos_.size()) > count)
    {
        const int idx = static_cast<int>(algos_.size()) - 1;
        inject_.erase(inject_.begin() + idx);
        algoDelayUs_.erase(algoDelayUs_.begin() + idx);
        frameCap_.erase(frameCap_.begin() + idx);
        resultCap_.erase(resultCap_.begin() + idx);
        algos_.erase(algos_.begin() + idx);
        camCfgs_.erase(camCfgs_.begin() + idx);
        outputs_.erase(outputs_.begin() + idx);
    }
    while (static_cast<int>(algos_.size()) < count)
    {
        const int idx = static_cast<int>(algos_.size());
        inject_.push_back(SyntheticOptions{});
        algoDelayUs_.push_back(0);
        frameCap_.push_back(32);
        resultCap_.push_back(300);
        algos_.push_back(makeDefaultAlgorithm(idx));
        camCfgs_.push_back(makeDefaultCameraConfig(idx));
        outputs_.push_back(false);
    }

    // 末相机带输出（现场拓扑）
    for (size_t i = 0; i < outputs_.size(); ++i)
        outputs_[i] = (static_cast<int>(i) == count - 1);

    if (focused_ >= count)
        focused_ = count - 1;

    rebuild();
    if (wasRunning)
        startRun();
}

const AlgorithmConfig& Runtime::algorithmConfig(int cameraIndex) const
{
    static const AlgorithmConfig kEmpty;
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(algos_.size()))
        return kEmpty;
    return algos_[static_cast<size_t>(cameraIndex)];
}

// ★★ 「延时停机」这个值**只有这一个写入口**，所以日志就打在它上面
//    （2026-09-15 查「改成 5 秒怎么还是 15 秒」）。
//
//    背景：用户**确定**把它改成了 5 并「应用/保存」了，可运行时日志里打出来的是 15、
//    盘上 `motion.xml` 存的也是 15 —— 那就说明**有东西把它改回去了**。
//    只在界面那一侧打日志抓不到"谁写回来的"（界面只写一次，写回来的是别处），
//    所以记在**唯一写入口**上：谁写、从几写成几，一次就现形。
//
//    ⚠ 值没变就不记（否则每帧回写会刷屏）。
void Runtime::setMotionStopDelaySec(int s)
{
    const int v = (s < 0) ? 0 : s;
    if (v == motionStopDelaySec_)
        return;
    {
        char buf[192];
        std::snprintf(buf, sizeof(buf), "[运控] 延时停机 %d 秒 → %d 秒",
                      motionStopDelaySec_, v);
        coreLog(buf);
    }
    motionStopDelaySec_ = v;
}

// ★★ 2026-09-21 吹气模式 A/B（手册 §3.6）——
//   与上面的延时停机同一套路：这里只**记下**模式并留一行日志，
//   真正的下发给板卡在 `pushMotionFilterConfig()`（= 每次「开始」/清计数那三步里，
//   **必须在 `Sorting_Start` 之前**，手册要求 Close→Start 之间才让写这些参数）。
//   ⚠ 运行中改：只有**下次「开始」**才生效（`Sorting_Start(Mode)` 的参数在开跑那刻定死）。
void Runtime::setMotionBlowMode(int mode)
{
    const int v = (mode == 1) ? 1 : 0;
    if (v == motionBlowMode_)
        return;
    char buf[224];
    std::snprintf(buf, sizeof(buf),
                  "[运控] 吹气模式 %s → %s（%s；运行中改要下次「开始」才生效）",
                  motionBlowMode_ == 1 ? "B 板卡自动综合" : "A 我们综合后发吹气指令",
                  v == 1 ? "B 板卡自动综合" : "A 我们综合后发吹气指令",
                  v == 1 ? "板卡按每台相机结果自己吹气，缺结果按 Miss"
                         : "我们按有效票综合后发 Set_Trig_Blow，件号用板卡的");
    coreLog(buf);
    motionBlowMode_ = v;
}

// ★★ 相机结果延时计数（手册 §3.4）："触发相机拍照后，延时多少毫秒件号计数 +1"。
//
//   ★★ 它和 运控页「拍照点位」表里的**每台相机那一格「延时 (ms)」是同一个板卡寄存器**
//      （`MCF_Sorting_Set_Trig_Camera_Delay_Count_Net`，母工程 SetCameraFunction 也是这么发的）。
//      2026-09-21 实测踩到了：我这一路先发、点位表随后又发一遍 ⇒ **点位表的 1.0ms 把框里的值盖掉**，
//      界面上填 100、板卡收到的是 1。⇒ 现在改成：
//        · **点位表 = 唯一真相**（一台一个值，可以不一样）；
//        · 这个入口 = **一键统一**：把值同时写进各相机点位表 + Runtime，
//          下发的顺序也保证"点位表最后写"（见 pushMotionFilterConfig）。
//   ⚠ 取值规则（手册 §3.4）：**必须大于「触发→软件出结果」的时间**，
//     并且**要小于相邻两颗料的触发间隔**（否则两颗的结果会挤进同一个件号）。
void Runtime::setMotionCamResultDelayMs(double ms)
{
    const double v = (ms < 0.0) ? 0.0 : ms;
    if (v == motionCamResultDelayMs_)
        return;
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "[运控] 相机结果延时计数 %.1f ms → %.1f ms（一键统一：同时写进各相机点位的「延时」，"
                  "必须大于「触发→出结果」、又要小于相邻两颗的间隔）",
                  motionCamResultDelayMs_, v);
    coreLog(buf);
    motionCamResultDelayMs_ = v;
    // 一键统一：相机槽位 1..8 的点位延时一起改（吹气阀那几行不动 —— 它们不是相机）。
    for (int i = 0; i < 8 && i < kMaxCameraSlots; ++i)
        motionPoints_[i].delayMs = v;
}

AlgorithmConfig& Runtime::algorithmConfigMutable(int cameraIndex)
{
    // ★★★ **永远不返回临时对象。**
    //
    //   原来越界时是静默返回一个 `static s_dummy`：界面上照常显示、照常能改，
    //   而所有改动**全丢在它里面**；保存时写的是 algos_ 里的旧值 ——
    //   表现就是「我明明改了、点了保存，重开还是上一次的状态」，而且**不报任何错**。
    //
    //   现场实测（2026-09-12 20:28 的 algorithm.xml）：用户改了"相机 2"，
    //   文件确实重新写过了，但 `algo1` 一个值都没变 —— 编辑根本没进 algos_[1]。
    //
    //   现在改成**按需补齐**：要第 N 台就给第 N 台（不够就补出来）。
    //   宁可多出一条配置，也绝不把用户的输入扔进垃圾桶。
    //   ⚠ 但这只是"不丢"，**下标为什么会越界**本身仍是问题，所以仍然大声记日志。
    if (cameraIndex < 0)
        cameraIndex = 0;

    if (algos_.size() <= static_cast<size_t>(cameraIndex))
    {
        const size_t before = algos_.size();
        while (algos_.size() <= static_cast<size_t>(cameraIndex))
            algos_.push_back(makeDefaultAlgorithm(static_cast<int>(algos_.size())));

        // 补齐 = 有下标不一致，必须留痕（同一批只记一次）
        static size_t s_lastLoggedSize = 0;
        if (s_lastLoggedSize != before)
        {
            s_lastLoggedSize = before;
            char buf[320];
            std::snprintf(buf, sizeof(buf),
                          "[配置] ★★ 算法配置下标越界：请求第 %d 台，algos_ 原来只有 %zu 条"
                          "（camCfgs_ %zu 条 / pipes_ %zu 条）—— **已按需补齐**，"
                          "这次的改动不会丢，但两个数组不同步这件事本身要查",
                          cameraIndex, before, camCfgs_.size(), pipes_.size());
            coreLog(buf);
        }
    }
    return algos_[static_cast<size_t>(cameraIndex)];
}

void Runtime::setFocusedCamera(int index)
{
    const int n = static_cast<int>(algos_.size());
    if (n == 0)
    {
        focused_ = 0;
        return;
    }
    focused_ = (index < 0) ? 0 : (index >= n ? n - 1 : index);
}

int Runtime::aggregatorTimeoutMs() const
{
    return agg_ ? agg_->config().timeoutMs : Aggregator::kDefaultTimeoutMs;
}

void Runtime::setAggregatorTimeoutMs(int ms)
{
    if (agg_)
        agg_->setTimeoutMs(ms);
}

void Runtime::rebuild()
{
    const int n = static_cast<int>(inject_.size());
    if (n == 0)
        return;

    // ★ 这条线程管着"模型重载" —— shutdown 过之后要在这里重新拉起来
    //   （`camApplyQuit_` 在 shutdown 里置 true 后不复位，见 startCamApplyThread）
    startCamApplyThread();
    imageSaveService_.start();

    // 拆之前先确保全停：相机的 SDK 回调线程还在跑的时候销毁对象是 UB
    stopRun();

    // ★★ 拆设备前**必须先把相机停了**。
    //   上一版把"停相机"从 stopRun 里拿掉（那是为了"停止作业不停取图"的语义）之后，
    //   这里就直接 clear() 了 —— 而真实相机还在取流，SDK 回调会打进**已析构**的对象
    //   → 崩溃（test_core 实测 exit=127）。
    //   分工：**停作业**归 stopRun（不停相机）；**停取流**归拆设备（这里和 shutdown）。
    for (auto& c : cameras_)
        if (c) c->stop();

    for (auto& p : pipes_)
        if (p) p->stop();
    imageSaveService_.stop();

    const Aggregator::Config ac = agg_ ? agg_->config() : Aggregator::Config{};
    // 先拆聚合器（它持有流水线裸指针），再拆流水线，最后拆相机
    agg_.reset();
    pipes_.clear();
    cameras_.clear();
    imageSaveService_.start();

    // 相机配置：现场拓扑是 5 台全海康、全部硬触发，所以默认就建成硬触发，
    // 让台架一开始就贴近现场，而不是先跑连续模式再手动切。
    if (static_cast<int>(camCfgs_.size()) != n)
    {
        camCfgs_.resize(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i)
            if (camCfgs_[static_cast<size_t>(i)].name.empty())
                camCfgs_[static_cast<size_t>(i)] = makeDefaultCameraConfig(i);
    }

    setGlobalTriggerBus(&triggerBus_);

    cameraError_.clear();
    int realFailed = 0;

    // 设备全拆了重建 → 上一次的"就绪"作废（模型和流水线对象都已经析构）。
    prepared_.store(false);
    boardOpenedByPrepare_ = false;
    realCamerasOpened_    = 0;

    // ★ 真机模式下先枚举一次设备，把"配置里的名字对不上实际设备"这件事修掉。
    //   为什么必须有这一步：配置是程序第一次用**合成台架**跑时写下的，
    //   serial 会是 SYN-1/SYN-2 这种占位名（makeDefaultCameraConfig 造的）。
    //   切到真机后拿着 SYN-1 去找设备当然找不到 —— 现象就是"海康相机打开失败"，
    //   而设备明明接着。（2026-09-12 在 测试机上正是这个问题。）
    if (useRealCameras_)
    {
        // ★★ 按**每个厂家各自的设备表**认领，而且用**该厂家的第 k 台** ——
        //   不能用"全局相机下标 i"。
        //
        //   ⚠ 这里原来是 `CameraHaik hkEnum; hkEnum.listCameras(found);` +
        //     `c.serial = found[i]` —— 两个毛病，**只在"一个工程混厂家"时才发作**：
        //       ① 只枚举海康，度申的设备表压根没进来；
        //       ② `found[i]` 用的是**全局**下标，而 found 只是**海康**那一份。
        //     例：配置 [度申, 海康A, 海康C]（海康表 = [A,C]）——
        //       工位2 对不上名 → 拿 found[1] = **C**（本该是 A），
        //       工位3 又因 `i < found.size()` 被跳过 → 永远认领不到设备。
        //     **症状是"相机装错工位"**：工位2 拍的是工位3 的图，
        //     而且不报错，只改一行 serial 加一句提示。
        //
        //   → 改成：按相机顺序走，每个厂家自己一份表 + 自己的第 k 台计数器。
        std::map<std::string, int> claimedOfVendor;   // 该厂家已经认领到第几台
        for (int i = 0; i < n; ++i)
        {
            CameraConfig& c = camCfgs_[static_cast<size_t>(i)];
            if (c.vendor.empty())
                continue;

            // 用**缓存**（refresh=false）：开机的 scanCameras() 已经把两家都扫过了，
            //   这里再强制重扫一次没有意义 —— 枚举是慢调用（要等 SDK 超时）。
            //   缓存为空时它自己会去扫（见 availableCameras 的实现）。
            const std::vector<std::string>& found = availableCameras(c.vendor, false);
            const int k = claimedOfVendor[c.vendor]++;
            if (found.empty())
                continue;   // 这家一台都没扫到 —— 打开时会如实报"没开起来"

            bool matched = false;
            for (const std::string& name : found)
                if (name == c.serial) { matched = true; break; }
            if (matched)
                continue;
            if (k >= static_cast<int>(found.size()))
                continue;   // 这家设备不够分，后面的相机留给"打开失败"去报

            // 按**该厂家的第 k 台**认领。枚举顺序不保证稳定，所以只在对不上时用，
            // 并且把改了什么写进 cameraError_ 让界面看得见 —— 不静默改配置。
            const std::string prev = c.serial;
            c.serial = found[static_cast<size_t>(k)];
            if (!cameraError_.empty())
                cameraError_ += "；";
            cameraError_ += "相机" + std::to_string(i + 1) + "（" + c.vendor +
                            "）配置名 \"" + prev + "\" 对不上设备，已按枚举结果改成 \"" +
                            c.serial + "\"";
        }
    }

    for (int i = 0; i < n; ++i)
    {
        CameraConfig cc = camCfgs_[static_cast<size_t>(i)];
        cc.hasOutput = (i < static_cast<int>(outputs_.size())) ? outputs_[static_cast<size_t>(i)] : false;
        camCfgs_[static_cast<size_t>(i)].hasOutput = cc.hasOutput;

        // ★ 工位相位必须在**造相机之前**算好。
        //   顺序写反的话每台相机拿到的都是相位 0，于是所有相机同时触发 ——
        //   现象是各相机交付数完全相同、队首却对不上，而且查半天看不出原因。
        //
        // 料先到 1 号工位、后到末工位，所以第 i 台比第 0 台晚 i 个工位间距。
        // ⚠ 间距是**几百毫秒到 1 秒多**，不是"一个节拍里的一小段" ——
        //   相机 1 和末相机之间隔着很多个节拍（现场约 300 颗料）。
        //   这也是让"末相机不等待"成立的物理前提：前序相机的同一轮结果
        //   早就产出并躺在队列里了。
        if (cc.triggerEnabled && n > 1)
        {
            const uint64_t phaseUs = stationSpacingUs_ * static_cast<uint64_t>(i);
            cc.triggerPhaseUs = static_cast<int>(phaseUs > 2000000000ULL ? 2000000000ULL : phaseUs);
        }
        else
        {
            cc.triggerPhaseUs = 0;
        }
        camCfgs_[static_cast<size_t>(i)].triggerPhaseUs = cc.triggerPhaseUs;
        camCfgs_[static_cast<size_t>(i)].testPulsePos   = cc.testPulsePos;

        std::unique_ptr<ICamera> cam;
        if (useRealCameras_)
        {
            std::string err;
            cam = makeVendorCamera(cc, &err);
            if (!cam)
            {
                ++realFailed;
                if (!cameraError_.empty())
                    cameraError_ += "；";
                cameraError_ += cc.name + "：" + err;
            }
        }
        // ★ 真机上开不起来**不回退成合成相机**（用户 2026-09-12：
        //   「之前点击开始，怎么摄像头显示是仿真画面，这些要彻底删除」）。
        //   开不起来就是开不起来 —— 让它明显缺一路、并在状态里报出来，
        //   也好过悄悄给一张假图：假图能跑完整条链路、算法也会"算出结果"，
        //   而操作员完全不知道自己在看假的。
        //
        //   只有在**合成模式**（useRealCameras_ == false，测试显式要的）下才造合成相机。
        //   ⚠ 这两件事必须分开写：这里的条件是 `!useRealCameras_`，**不是** `!cam` ——
        //     写成 `!cam` 的话真机开不起来时照样会塞一张假图进来，等于没删。
        if (!cam && !useRealCameras_)
            cam = makeSyntheticCamera(cc, inject_[static_cast<size_t>(i)]);

        // ★ 每台相机的开卡结果都记一行 —— 用户报"某个相机画面全黑"时，
        //   第一件要看的就是"这一路到底开成没有"。
        {
            char buf[320];
            if (cam != nullptr)
                std::snprintf(buf, sizeof(buf), "[相机] 第%d路 %s（%s）已打开",
                              i + 1, cc.serial.c_str(), cc.vendor.c_str());
            else
                std::snprintf(buf, sizeof(buf), "[相机] ★第%d路 %s（%s）**没开起来**",
                              i + 1, cc.serial.c_str(), cc.vendor.c_str());
            coreLog(buf);
        }

        cameras_.push_back(std::move(cam));

        CameraPipeline::Config pc;
        pc.queueCapacity  = (i < static_cast<int>(frameCap_.size()))  ? frameCap_[static_cast<size_t>(i)]  : 32;
        // 结果队列按「第一台相机到最后一台相机可能隔约 300 颗料」给深度。
        // 给小了会把前序相机的工作线程堵死，压力一路传回相机回调。
        pc.resultCapacity = (i < static_cast<int>(resultCap_.size())) ? resultCap_[static_cast<size_t>(i)] : 300;
        pc.algoDelayUs    = algoDelayUs_[static_cast<size_t>(i)];
        pc.isOutput       = cc.hasOutput;

        auto pipe = std::make_unique<CameraPipeline>(i, cc, pc);
        // 把这台相机自己的算法配置交给它（每相机一套，不是全局共用）
        if (i < static_cast<int>(algos_.size()))
            pipe->setAlgorithmConfig(algos_[static_cast<size_t>(i)]);
        // 由相机配置派生的东西（图像变换、取帧策略）统一在这一处下发
        pushDerivedCameraState(i);
        pipes_.push_back(std::move(pipe));

        // ★ 把相机的帧回调接到本相机流水线的入口上。
        // 这一步就是「相机回调驱动、一级级往下」的那根线；漏了它整条链路一帧都不流。
        CameraPipeline* rawPipe = pipes_.back().get();
        // ⚠ 必须判空：真机上开不起来的相机现在是 nullptr（不再回退合成）。
        //   那一路的流水线照建（保持下标对齐），但没人往里送帧。
        if (cameras_.back() != nullptr)
            cameras_.back()->setSink([rawPipe](RawFrame&& rf) {
                rawPipe->onRawFrame(std::move(rf));
            });
    }

    // 真实相机开成几台 = 总数 - 回退成合成的台数。合成台架没有设备可开，恒 0。
    realCamerasOpened_ = useRealCameras_ ? (n - realFailed) : 0;

    // ★ 新建的流水线是停着的 —— 按"试算"设置决定要不要立刻把工作线程拉起来
    applyAlgorithmPreview();

    // 有相机没开成 → 报警写明是哪几台、为什么（不静默假装没事）
    if (realFailed > 0)
    {
        g_alarms.raise(AlarmKind::CameraError, -1,
                       std::to_string(realFailed) +
                           " 台真实相机未打开（**该路直接没有相机**，不会回退合成）：" + cameraError_);
    }

    agg_ = std::make_unique<Aggregator>(ac);
    sequenceMonitor_.reset(motion_.lastStatus().aggregatePairEpoch);
    // 所有流水线把判定丢进**同一条"传送"队列**（用户：没有相机同步）。
    // ★★ 2026-09-21 归总改造（与 img_jiheyj 同一套，见 core/aggregator.h 的说明）：
    //   传送队列只是**搬运**；聚合器内部给**每台相机一条自己的待用格子**，
    //   按"这一颗料"（轮次号）从各台格子里取，取走即清 —— 不再"按最旧取 N 条"。
    //   批大小仍然 = 相机数（参与位另行下发，见 pushParticipation）。
    agg_->setBatchSize(n);
    batchSizeForLog_ = n;   // 日志里写"有效票 x/n 台"的兜底分母（见 pushParticipation）
    pushParticipation();   // ★ 参与位（没勾算法的相机 = 不计票、直接当 OK）
    // ★★★ 2026-10-19：**缺票不许判 OK**（口径跟着运行模式走）。
    //
    //   修的是"归总判 NG、却吹到 OK"的第二道口子：某台这一颗没结果时旧口径算"不计票"，
    //   剩下的 OK 票就让整颗判 OK、吹 OK 气 —— 缺席那台是不是 NG，永远没人知道。
    //   （`ignoreIncomplete_` 默认 true，全工程从没调过 ⇒ 2026-09-20 立的
    //     "没凑齐不许判 OK，取 Invalid 照样吹"那条红线是**死代码**。）
    //
    //   硬触发（生产）⇒ false（严格：缺票 ⇒ Invalid ⇒ 照样吹，但吹的是 NG）；
    //   连续模式（调试）⇒ true（那里的帧号根本对不齐，严格要求会全判 NG）。
    agg_->setRequireComplete(allCamerasTriggerMode());
    agg_->setIgnoreIncomplete(!allCamerasTriggerMode());
    // ★★ 脉冲基准**全机共用一份**（见 CameraPipeline::setTriggerBase）：
    //   建流水线时下发指针；`开始` 时把它清回未设，让轮次号从 0 起、显示干净。
    //   ⚠ 只对 `trigId > 0` 的相机后端起作用（真机 trigId 恒 0，走帧号基线那条路）。
    trigBase_.store(~0ULL);
    for (size_t pipeIndex = 0; pipeIndex < pipes_.size(); ++pipeIndex)
    {
        auto& p = pipes_[pipeIndex];
        p->setTriggerBase(&trigBase_);
        Aggregator* agg = agg_.get();
        const int cameraIndex = static_cast<int>(pipeIndex);
        const size_t resultCapacity = pipeIndex < resultCap_.size()
            ? resultCap_[pipeIndex] : 300;
        agg->setCameraQueueCapacity(cameraIndex, resultCapacity);
        p->setResultQueue(
            [agg, cameraIndex](ProcessedResult&& result) {
                return agg->submitCameraResult(cameraIndex, std::move(result));
            },
            [agg, cameraIndex] { return agg->cameraQueueDepth(cameraIndex); });
        p->setResultSink([this](const ProcessedResult& result) {
            submitImageSave(result);
        });
    }

    agg_->setRoundSink([this](const Aggregator::RoundResult& rr) { onRound(rr); });
    agg_->setStopSink([this](const std::string& reason) { onStop(reason); });

    // 末相机算完 → 通知聚合器
    for (auto& p : pipes_)
    {
        // ★★ 2026-09-21 吹气模式 A/B：**每台相机一判完就把结果交给板卡**
        //   （官方手册 §3.6 的"图像处理回调里发结果"）。
        //   落点选在这里而不是聚合器：聚合器只在**凑齐一轮**时才出声，而板卡要的是
        //   "每台各自的结果"，早一步给它，模式 B 才能自己综合、模式 A 才能把件号推起来。
        //   ★ Invalid（算不出来）按 **NG** 上报 —— 见 onRound 里那段 fail-safe 说明。
        //   ⚠ 相机号是 **1 起**的（板卡口径），这里 index_ 是 0 起，所以 +1。
        p->setVerdictSink([this](int camIdx, uint64_t roundId, ResultState st) {
            // ⚠ **没勾算法的台**（`algorithm_disabled`）在流水线里判的是 Invalid。
            //   照我们的口径那台是"直接算 OK"，所以这里必须**先按参与位过一道**：
            //   否则模式 B 下板卡会把每一颗都判成 NG —— 库里根本没有这个相机的算法，
            //   结果每次上报 NG，现场就成了"全 NG"（正是用户最烦的那个症状）。
            bool participates = true;
            if (camIdx >= 0 && camIdx < static_cast<int>(algos_.size()))
            {
                const AlgorithmConfig& a = algos_[static_cast<size_t>(camIdx)];
                // 本工程只有检测一条路：勾了算法 = 参与测量（与 `pushParticipation` 同一口径）
                participates = a.enabled;
            }
            const int flag = (!participates || st == ResultState::Ok) ? 1 : 2;
            motion_.sendCameraVerdict(camIdx + 1, flag, roundId);
        });

        if (p->cameraConfig().hasOutput)
        {
            Aggregator* agg = agg_.get();
            p->setRoundDoneSink([agg](int camIdx, uint64_t roundId) {
                agg->onFrameDone(camIdx, roundId);   // 带输出相机算完 → 触发统计机制
            });
        }
    }
}

const CameraConfig& Runtime::cameraConfig(int i) const
{
    static const CameraConfig kEmpty;
    if (i < 0 || i >= static_cast<int>(camCfgs_.size()))
        return kEmpty;
    return camCfgs_[static_cast<size_t>(i)];
}

CameraConfig& Runtime::cameraConfigMutable(int i)
{
    static CameraConfig s_dummy;
    if (i < 0 || i >= static_cast<int>(camCfgs_.size()))
    {
        s_dummy = CameraConfig{};
        return s_dummy;
    }
    return camCfgs_[static_cast<size_t>(i)];
}

std::string Runtime::imageSaveRoot() const
{
    std::lock_guard<std::mutex> lock(imageSaveMtx_);
    return imageSaveRoot_;
}

void Runtime::setImageSaveRoot(const std::string& root)
{
    std::lock_guard<std::mutex> lock(imageSaveMtx_);
    imageSaveRoot_ = root;
}

void Runtime::setImageSaveProjectName(const std::string& name)
{
    std::lock_guard<std::mutex> lock(imageSaveMtx_);
    imageSaveProjectName_ = name;
}

void Runtime::setImageSaveFlags(int cameraIndex, bool original, bool ok, bool ng)
{
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(camCfgs_.size()))
        return;
    std::lock_guard<std::mutex> lock(imageSaveMtx_);
    CameraConfig& config = camCfgs_[static_cast<size_t>(cameraIndex)];
    config.saveOriginal = original;
    config.saveOk = ok;
    config.saveNg = ng;
}

void Runtime::submitImageSave(const ProcessedResult& result)
{
    if (result.cameraIndex < 0 || result.cameraIndex >= static_cast<int>(camCfgs_.size()))
        return;

    ImageSaveService::Request request;
    {
        std::lock_guard<std::mutex> lock(imageSaveMtx_);
        const CameraConfig& config = camCfgs_[static_cast<size_t>(result.cameraIndex)];
        request.root = imageSaveRoot_;
        request.projectName = imageSaveProjectName_;
        request.cameraName = config.name;
        request.saveOriginal = config.saveOriginal;
        request.saveOk = config.saveOk;
        request.saveNg = config.saveNg;
    }
    request.frameId = result.frameId;
    request.roundId = result.roundId;
    request.image = result.image;
    request.state = result.state;
    imageSaveService_.submit(std::move(request));
}

void Runtime::applyCameraConfig(int i)
{
    if (i < 0 || i >= static_cast<int>(cameras_.size()))
        return;
    if (i >= static_cast<int>(camCfgs_.size()))
        return;

    // ★ 图像变换**在这里就下发**（不等后台线程、也不要求相机存在）：
    //   它只是往流水线里存一个原子量，没有 SDK 调用、不会堵界面；
    //   而且它是**流水线**的属性，相机开没开起来都该生效
    //   （开不起来时那一路的流水线照样建着）。
    // ★ 派生状态统一下发（见 pushDerivedCameraState 的说明：
    //   这里曾经漏过两次，表现都是"界面显示 X、链路还按 Y 走"）
    pushDerivedCameraState(i);

    // ★ 只挂标志，**不在这里调 SDK** —— 见头文件说明（SDK 调用会堵住界面线程）。
    //   下标越界/相机为空在这里就挡掉，后台线程那边只管下发。
    if (cameras_[static_cast<size_t>(i)] == nullptr)
        return;
    camApplyPending_[i].store(true);
    {
        std::lock_guard<std::mutex> lk(camApplyMtx_);
    }
    camApplyCv_.notify_one();
}

// 相机参数下发线程：被 notify 唤醒 → 把挂着的标志逐个下发。
// 一次唤醒可以把多台相机的待下发都做掉（拖滑条时标志会被反复置上，
// 这里天然做了**合并**：连拖十下也只下发当前这一份值）。
void Runtime::camApplyLoop()
{
    while (!camApplyQuit_.load())
    {
        {
            std::unique_lock<std::mutex> lk(camApplyMtx_);
            camApplyCv_.wait_for(lk, std::chrono::milliseconds(200),
                                 [this] { return camApplyQuit_.load(); });
        }
        if (camApplyQuit_.load())
            break;

        // ★★ 硬件按钮事件回收（200ms 一次）—— 必须是**一直跑着**的地方，
        //    挂在界面某页上不行（站在运行页按硬件启动就没人理）。见 pollMotionEvents。
        pollMotionEvents();

        for (int i = 0; i < kMaxCameras; ++i)
        {
            if (!camApplyPending_[i].exchange(false))
                continue;
            if (i >= static_cast<int>(cameras_.size()) || i >= static_cast<int>(camCfgs_.size()))
                continue;
            if (cameras_[static_cast<size_t>(i)] == nullptr)
                continue;
            // 这一句会阻塞 —— 但它现在只阻塞这条后台线程，界面不受影响
            cameras_[static_cast<size_t>(i)]->applyConfig(camCfgs_[static_cast<size_t>(i)]);
        }

        // ★ 模型重载：只在该路**没在跑**时由这条线程代跑。
        //   没在跑时延迟重载的标志没人消费（工作线程只在 start() 里起）——
        //   这正是"开机后没点开始，点加载模型没反应"的原因。
        //   在跑的话 reloadDetectorNow 会自己退回延迟重载，交给工作线程。
        //
        // ★★ 2026-09-15：这条路上的**每一步都留痕**。用户报「点了加载没有任何反应」，
        //    而日志里一条都没有 —— 那就没法判断是"标志没挂上"还是"没人来取"。
        //    （`algoReloadPending_` 是 10 个原子量的数组，消费点只有这一处。）
        for (int i = 0; i < kMaxCameras; ++i)
        {
            if (!algoReloadPending_[i].exchange(false))
                continue;
            {
                char buf[288];
                std::snprintf(buf, sizeof(buf),
                              "[模型] 后台线程收到重载请求：相机%d（流水线 %zu 条）",
                              i + 1, pipes_.size());
                coreLog(buf);
            }
            if (i >= static_cast<int>(pipes_.size()) || pipes_[static_cast<size_t>(i)] == nullptr)
            {
                char buf[288];
                std::snprintf(buf, sizeof(buf),
                              "[模型] ★相机%d 没有对应的流水线（pipes=%zu）—— 这次重载被跳过",
                              i + 1, pipes_.size());
                coreLog(buf);
                continue;
            }
            // 同样会阻塞（载模型几秒），但只阻塞这条后台线程
            const int buildsBefore = pipes_[static_cast<size_t>(i)]->detectorBuildCount();
            pipes_[static_cast<size_t>(i)]->reloadDetectorNow();
            // ★ 载完 → 类别过滤规则跟着新模型的类别表走
            //   （用户 2026-09-12：「换了模型而且模型类别变化，也要一起更新」）
            //
            // ⚠⚠ **必须分清"真建出来了"和"只挂了个牌"**（2026-09-21 修）。
            //   工作线程在跑的时候 `reloadDetectorNow()` **不建检测器** ——
            //   它只挂延迟重载标志就返回（真正的换在 `CameraPipeline::loop()`
            //   开头，还要等下一帧）。那一刻 `algorithmClassNames()` 报的还是
            //   **旧检测器**的类别 → 同步出来跟原来一模一样 → `changed==false`
            //   → 静默跳过。用户报的「载 7 类、表里 6 行」就是这么来的。
            //   → 判据换成 `detectorBuildCount()`：**没涨 = 还没建**，挂起来等。
            if (pipes_[static_cast<size_t>(i)]->detectorBuildCount() != buildsBefore)
            {
                syncClassRulesToModel(i, nullptr);   // 同步建的 → 此刻就是对的
            }
            else
            {
                algoSyncBuildSeen_[i] = buildsBefore;
                algoSyncWaitTicks_[i] = 0;
                algoSyncPending_[i].store(true);
            }
        }

        // ★ 等**延迟重载真的把检测器换掉**之后再同步类别过滤（说明见上面那段）。
        //   每 200ms 看一次 `detectorBuildCount()`：它一变 = 新检测器已经在了，
        //   这时候 `detectorClassNames()` 报的才是新模型的类别。
        //   ⚠ 没帧的时候延迟重载根本不会执行（它挂在 `loop()` 的开头）——
        //     那这里就一直等着，不会拿着旧类别去同步，**也不会白刷日志**。
        for (int i = 0; i < kMaxCameras; ++i)
        {
            if (!algoSyncPending_[i].load())
                continue;
            if (i >= static_cast<int>(pipes_.size()) || pipes_[static_cast<size_t>(i)] == nullptr)
            {
                algoSyncPending_[i].store(false);
                continue;
            }
            if (pipes_[static_cast<size_t>(i)]->detectorBuildCount() == algoSyncBuildSeen_[i])
            {
                // 还没换（工作线程还没走到那一轮）。
                // ★ 等太久就**说一句**：界面上的表现是"点了加载模型，类别表一直不变"，
                //   而那时候日志里**一句都没有** —— 分不清是"没点着"还是"没人来载"。
                //   最常见的原因：延迟重载挂在 `loop()` 开头，**要等一帧**才会执行；
                //   硬触发模式下板卡不动就没有帧 → 一直等（这是已知行为，不是卡死）。
                if (algoSyncWaitTicks_[i] >= 0 && ++algoSyncWaitTicks_[i] >= 10)
                {
                    algoSyncWaitTicks_[i] = -1;   // 只说一次
                    char buf[384];
                    std::snprintf(buf, sizeof(buf),
                                  "[类别过滤] ★相机%d 换模型**还挂着**：检测器还没建出来（等了约 2 秒）——"
                                  "延迟重载要等一帧才执行（硬触发下板卡不动就没有帧）；"
                                  "类别表此刻仍是旧模型的类别",
                                  i + 1);
                    coreLog(buf);
                }
                continue;
            }
            algoSyncPending_[i].store(false);
            algoSyncWaitTicks_[i] = 0;
            syncClassRulesToModel(i, nullptr);
        }
    }
}

namespace {

// 往 note 上追加一句"为什么没就绪"，多句用换行分隔
void appendNote(std::string& note, const std::string& line)
{
    if (line.empty())
        return;
    if (!note.empty())
        note += "\n";
    note += line;
}

} // namespace

// ★★★ 硬件按钮事件回收 —— 口径就一句（用户 2026-09-15）：
//     **硬件「开始」= 执行一次界面那个「开始」**，停止/急停同理。
//
//   为什么这么写（而不是让子进程自己动板卡）：
//     「开始」不只是"让板卡 jog" —— 还要**重下拍照配置**（相机几路/吹料口/
//     **拍照点位**，板卡 Close 后不留）+ 起视觉链路 + 清板卡计数。
//     子进程自己做的话，会有一段"板卡在转、点位还没配"的空窗期，那几颗料白跑。
//     → 所以动作体只有一个：`startRun()`（界面按钮和硬件按钮**走同一个**）。
//
//   用户定的另一半（也照做了）：「**一律等父进程** —— 软件没有开，肯定不能动」：
//     子进程收到硬件「启动」**不动板卡**，只上报；父进程不在就没人执行 → 不动 ✓
//     （而硬件「停止」子进程**照旧本地执行**，方向是安全侧：软件没开也得能停）
void Runtime::pollMotionEvents()
{
    if (!motion_.connected())
        return;

    // ★★★ 诊断（YJ_DIAG=1，最多 1 秒一条）：把"判定 → 发运控 → 宿主 → 板卡"四段摆在一行。
    //   用户 2026-09-21 问：「打开几何测量页，吹料乱/不吹」—— 这一行一比就知道差在哪一段：
    //     · 本机发了几条、丢了几条      ⇒ 视觉侧
    //     · 宿主收/应用/停机丢          ⇒ 结果通道
    //     · 板卡 光纤/吹气OK·NG/真吹/**没吹成** ⇒ 板卡侧（`missed` 就是"该吹没吹"的颗数）
    if (motionAccountDiag_)
    {
        const uint64_t now = nowNs();
        if (now >= motionAccountNextNs_)
        {
            motionAccountNextNs_ = now + 1000000000ULL;
            logMotionAccount("运行中");
        }
    }

    // ⚠ 用 `lastStatus()`（**缓存**）而不是 `status()`：
    //   子进程每 250ms **主动推**一份状态（`motion_client.cpp:373`），缓存一直是最新的 ——
    //   这样这里**不用发 IPC 查询**，也不依赖界面有没有在读状态。
    const BoardStatus st = motion_.lastStatus();
    if (running_.load())
    {
        const std::string reason = sequenceMonitor_.recordBoard(st);
        if (!reason.empty())
        {
            onStop(reason);
        }
    }

    // 第一次：**只取基线** —— 子进程可能已经跑了一会儿，别把历史事件当新的
    if (!evInited_)
    {
        evInited_    = true;
        evStartSeen_ = st.evStart;
        evStopSeen_  = st.evStop;
        evEstopSeen_ = st.evEstop;
        evSelfStopBlowSeen_ = st.evSelfStopBlow;
        return;
    }

    // ========================================================================
    // ★★★ 2026-10-20（用户要求）：**吹料看护自停之后的自动重启**
    //
    //   用户原话：「这种情况的停机，完毕多少秒再自动启动，旁边有输入框输入秒，
    //   默认 2 秒。**因为停机是有延时的，一定要等延时完毕了、停了，才能启动。**
    //   而且启用，也是调用正常的启动按钮。」
    //
    //   时序（每一段都是**事实**，不是猜的钟点）：
    //     t0        判据满足 → 板卡自停，evSelfStopBlow++ → 下面那支把状态机 arm 上
    //     t0        evStop++ → stopRun() → 板卡延时停机 **15 秒**（在途料走完）
    //     t0+15s   stopInMs → 0，serviceStopping 调 finishStopRun() → stopping_=false
    //     t0+15s   ★「停机完毕」→ 从**这一刻**开始计 N 秒（不是从 t0）
    //     t0+17s   startRun() —— 与界面「开始」按钮**同一个函数**
    //
    //   ★ 三条硬规矩在 `AutoRestartAfterBlowStuck` 里（先见"停机中"→ 再见"停机完毕"
    //     → 才计 N 秒 → 只触发一次），这样"必须等延时完毕"是**结构保证**，不靠 sleep 猜。
    //   ★ 只显示、不报警、不停机；次数上限**故意不设**（用户："又不是经常出现"）。
    // ========================================================================
    {
        // 「停机进行中」：视觉侧在收尾，**或者**板卡的延时停机还没到点。
        const bool stopInProgress = stopping_.load() || (st.stopInMs > 0);

        // ★「停机完毕」必须**三条同时成立**，少一条都可能提前启动：
        //   ① 视觉链路收完（`!running() && !stopping_`）
        //   ② 板卡的延时停机倒计时到点（`stopInMs == 0`）
        //   ③ **轴真的不转**（`curSpeed == 0`）
        //   ⚠ 第 ③ 条不能省：`serviceStopping()` 有一条"等太久就**强制收尾**"的兜底，
        //     走那条路时轴**可能还在转**，只靠 ①② 会误判成"停了"。
        const bool stopFinished = !running() && !stopping_.load() && st.opened &&
                                  st.stopInMs == 0 && st.curSpeed == 0;

        const auto act = autoRestart_.feed(nowNs(), stopInProgress, stopFinished,
                                           motionSafety_.blowStuckAutoRestartSec);

        // 只读快照（给界面显示，跨线程用原子量）
        arArmed_.store(autoRestart_.armed());
        arWaitingStop_.store(autoRestart_.waitingStop());
        arRemainMs_.store(static_cast<int>(
            autoRestart_.remainMs(nowNs(), motionSafety_.blowStuckAutoRestartSec)));

        if (act == AutoRestartAfterBlowStuck::Action::Start)
        {
            if (!prepared())
            {
                // ★★★ 2026-10-20：**放弃时必须补亮红灯**。
                //   用户口径是"勾了自动重启就不亮红灯"（`serviceBlowStuck` 里已经没点灯），
                //   可这里放弃了 ⇒ 变成"机器停了 + 没灯 + 没声 + 也没重启" = **静默停机**，
                //   现场完全不知道线停了。所以补一条 `alarmLight` 把红灯（蜂鸣器）点亮。
                coreLog("★[运控] **自动重启放弃**：机器没就绪（prepared=false）"
                        "—— 请人工处理（不会反复尝试）；已补亮红灯提示");
                if (motion_.connected())
                    motion_.sendAlarmLight();
            }
            else
            {
                const int n = arCount_.fetch_add(1) + 1;
                char buf[320];
                std::snprintf(buf, sizeof(buf),
                              "★★[运控] **自动重启**：吹料看护自停 → 停机完毕已过 %d 秒 "
                              "→ startRun()（与界面「开始」**同一条路**，累计第 %d 次）",
                              (motionSafety_.blowStuckAutoRestartSec > 0)
                                  ? motionSafety_.blowStuckAutoRestartSec
                                  : 0,
                              n);
                coreLog(buf);
                startRun();
            }
        }
    }

    // ★ 2026-10-20：这一拍里"吹料看护自停"那一支有没有响过 —— 下面 evStop 那一支
    //   靠它判断**这次停机是不是自停引起的**：不是就立刻把自动重启作废（安全侧优先）。
    bool selfStopThisTick = false;

    // ★ 急停优先：同一拍里就算还有个"启动"，也一并吞掉 —— 不许被它盖过去
    if (st.evEstop != evEstopSeen_)
    {
        evEstopSeen_ = st.evEstop;
        evStartSeen_ = st.evStart;
        evStopSeen_  = st.evStop;
        evSelfStopBlowSeen_ = st.evSelfStopBlow;   // 同一拍里的自停计数一起吞掉
        autoRestart_.disarm();                     // ★ 急停**绝不**自动重启
        coreLog("★★[运控] 收到**硬件急停**事件 → 立即报警 + 收尾（急停本身由板卡执行）");
        g_alarms.raise(AlarmKind::EmergencyStop, -1,
                       "★ 现场按下了硬件急停 —— 板卡已立即停轴；软件这边同步收尾");
        stopRun();
        return;
    }

    // ★★ 2026-09-22：**安全看护自己停的** —— 必须排在下面那个 evStop 之前。
    //
    //   为什么：宿主自停会**同时**把自停计数和 `evStop` 各 +1，而下面那个分支
    //   干完 `stopRun()` 就 `return` 了 —— 放它后面这条报警永远不会亮
    //   （现象就是"机器停了、红灯响了，界面上一句话都不说为什么"）。
    //   ★ 这里**不 return**：下面的 `evStop` 分支还要走 `stopRun()` 收尾。
    //   ⚠ 只有「吹料看护」有这个计数；「无物料停机」是正常生产事件（料走完了），
    //     不亮软件报警 —— 与它原来的行为一致（只亮板卡红灯）。
    if (st.evSelfStopBlow != evSelfStopBlowSeen_)
    {
        evSelfStopBlowSeen_ = st.evSelfStopBlow;
        selfStopThisTick = true;
        const int sec = motionSafety_.blowStuckSec > 0 ? motionSafety_.blowStuckSec : 200;
        // ★ 红灯那句要看**这一轮到底亮没亮**：勾了「自动重启」时 `stopForBlowProblem`
        //   是**不点红灯**的（用户 2026-10-20 口径），这里不能还写"红灯已亮"。
        const char* light = motionSafety_.stopOnBlowStuckAutoRestart
                                ? "（勾了自动重启：这次不亮红灯）"
                                : "机器已停、红灯已亮。";
        char buf[320];
        // ★★ 2026-10-20：两条判据分开报，现场才知道该查哪边 ——
        //   1 = 连续 N 秒光纤在涨而总吹料没涨（彻底停）
        //   2 = 欠账超限（"光纤涨很多、只偶尔吹一颗"那种）
        if (st.selfStopReason == 2)
        {
            std::snprintf(buf, sizeof(buf),
                          "★ 吹料**欠账**停机：已过料的颗数比总吹料多了 %llu 颗"
                          "（上限 %d 颗）—— 一颗料该吹一次，欠账只涨不落。%s",
                          static_cast<unsigned long long>(st.selfStopValue),
                          (motionSafety_.blowShortfallPieces > 0)
                              ? motionSafety_.blowShortfallPieces
                              : 0,
                          light);
        }
        else
        {
            std::snprintf(buf, sizeof(buf),
                          "★ 吹料看护停机：连续 %d 秒「光纤感应数在涨」而「总吹料(OK+NG)没涨」"
                          " —— 吹气链路可能坏了（气阀/DOUT/结果通道）。%s",
                          sec, light);
        }
        coreLog(buf);
        g_alarms.raise(AlarmKind::SafetyStop, -1, buf);

        // ★★★ 2026-10-20（用户要求）：**只有这一种停机**才允许自动重启。
        //   打勾在**停机这一刻**判定 —— 事后再勾不算（本次已经错过）。
        if (motionSafety_.stopOnBlowStuckAutoRestart)
        {
            autoRestart_.arm();
            coreLog(("★[运控] 已登记**自停后自动重启**：等停机真完毕（延时停机 "
                     + std::to_string(motionStopDelaySec_) + " 秒走完）后，再等 "
                     + std::to_string(motionSafety_.blowStuckAutoRestartSec > 0
                                          ? motionSafety_.blowStuckAutoRestartSec
                                          : 0)
                     + " 秒 → 调 startRun()（与界面「开始」同一条路）").c_str());
        }
        else
        {
            autoRestart_.disarm();   // 没勾 ⇒ 本次不自动重启
        }
    }

    if (st.evStop != evStopSeen_)
    {
        evStopSeen_  = st.evStop;
        evStartSeen_ = st.evStart;   // 同一拍里的"启动"一起吞掉（顺序不确定，安全侧优先）
        // ★★★ 2026-10-20：**只有"吹料看护自停"引起的停机**才保留自动重启。
        //   急停/硬件停止/操作员按停止/无物料……一律作废 —— 安全侧永远优先。
        if (!selfStopThisTick)
            autoRestart_.disarm();
        coreLog("★★[运控] 收到**硬件停止**事件 → stopRun()"
                "（板卡侧子进程已经停过了；这里让视觉链路按同一个 15 秒语义收尾）");
        stopRun();
        return;
    }

    if (st.evStart != evStartSeen_)
    {
        evStartSeen_ = st.evStart;
        // ★ 有人（或硬件按钮）自己启动了 ⇒ 自动重启作废，避免"人点了又自动点一次"
        autoRestart_.disarm();
        coreLog("★★[运控] 收到**硬件启动**事件 → startRun()"
                "（与界面「开始」**同一条路**：重下拍照配置 + 起视觉链路 + 发 jog）");
        startRun();
    }
}

void Runtime::prepareDetectorsNow()
{
    // ★★ 先把流水线**停下来**，才能在这里**同步**把检测器建出来。
    //
    //   为什么非这样不可（2026-09-15 现场两次踩）：
    //     · 本函数跑在**开机读完三份配置之后**，是"检测器该拿哪份配置"唯一正确的时点；
    //     · 但 `rebuild()` 末尾的 `applyAlgorithmPreview()`（试算默认开）**已经把
    //       工作线程拉起来了** —— 那时 `prepareDetector` 会判成"运行中"退回延迟重载，
    //       而延迟重载靠 `loop()` 消费，`loop()` 又在等第一帧
    //       → **一直没建**，直到第一颗料到了才去载引擎（几秒）→ 卡顿/丢帧。
    //     · 反过来，如果让 `start()` 里那句同步建，它又发生在
    //       `loadConfig(algorithm.xml)` **之前** → 拿到的是**默认配置（空路径）**
    //       → 直接回退到桩（测试机上就是这么坏的）。
    //   → 所以：**在这里停一下、建好、再按原来的试算状态恢复**。
    //     这个时点相机还没出帧，停一下是**免费**的，不会丢任何东西。
    for (auto& p : pipes_)
        if (p)
            p->stop();

    for (size_t i = 0; i < pipes_.size(); ++i)
    {
        if (!pipes_[i])
            continue;
        pipes_[i]->prepareDetector(nullptr);   // 没在跑 → 同步建（含**预热**）
        // 模型载上了 → 类别过滤规则跟着模型的类别表走（同一件事，别拆开）
        syncClassRulesToModel(static_cast<int>(i), nullptr);
    }

    // 恢复"试算"该有的状态（原来开着的照旧开着）
    applyAlgorithmPreview();
}

Runtime::ReadyState Runtime::prepare(std::string* error)
{
    ReadyState st;
    st.camerasTotal = static_cast<int>(cameras_.size());

    // ★ 运行中不重来：prepareDetector 会换掉 detector_，
    //   而工作线程正在用它推理 —— 那就是数据竞争（见 pipeline.h 的说明）。
    if (running_.load())
    {
        appendNote(st.note, "正在运行中，不能重新准备（先「停止」）");
        st.prepared = prepared_.load();
        if (error)
            *error = st.note;
        return st;
    }

    // ---- 1) 相机 ----
    // ★ 这里**不重复打开设备**。真实相机是在 rebuild() → makeVendorCamera()
    //   里就 open() 的（海康的 open() 末尾直接 startGrabbing），
    //   再开一次等于把同一台设备占两次。所以只如实汇报"这一轮有几台真开着"。
    //   合成台架没有设备可开，整级视为就绪。
    st.camerasReady  = useRealCameras_ ? realCamerasOpened_ : st.camerasTotal;
    st.camerasOpened = (st.camerasTotal > 0 && st.camerasReady >= st.camerasTotal);
    if (!st.camerasOpened && !cameraError_.empty())
        appendNote(st.note, "相机：" + cameraError_);

    // ---- 2) 模型 ----
    //   这才是"就绪"这一级存在的理由：TensorRT 首载要几秒，
    //   留到 startRun() 之后做就会把相机回调堵住 → SDK 内部缓冲溢出 → 丢帧。
    //   放在取流之前做，那几秒物理上不可能再引起丢帧。
    // ★★ 2026-09-21（用户口径）：**没勾算法的相机不参与测量** ⇒ 也不参与"就绪判据"。
    //    不这么改的话，一台"根本不用"的相机会把它自己算进"应有台数"，
    //    于是整机一直显示「未准备好」（而链路其实是好的）。
    //    这类台进归总时按"直接 OK"（不计票）处理，见 Aggregator::setParticipation。
    int modelCams = 0;
    for (size_t i = 0; i < pipes_.size(); ++i)
    {
        if (!pipes_[i])
            continue;
        std::string err;
        if (!pipes_[i]->algorithmConfig().enabled)
        {
            coreLog(("[就绪] 相机" + std::to_string(i + 1) +
                     " 没勾算法 ⇒ 本台不参与测量（归总里直接当 OK、不计票）").c_str());
            continue;
        }
        ++modelCams;
        if (pipes_[i]->prepareDetector(&err))
        {
            // ★★ **只有真引擎才算"模型就绪"**（2026-09-15）。
            //   回退到内置演示（桩）照样能把链路跑起来，但它**不是模型**，
            //   画面上是桩造出来的演示目标 —— 算进 modelsReady 的话，
            //   `准备` 会报"就绪"，而实际跑的不是模型（报得跟事实相反）。
            //   ⚠ 只改"怎么计数"，**不影响能不能跑** —— 桩仍然是可用状态。
            if (pipes_[i]->modelState() == CameraPipeline::ModelState::Loaded)
            {
                ++st.modelsReady;
                // ★ 模型载好了 → 让类别过滤规则跟着模型的类别表走（见 syncClassRulesToModel）
                syncClassRulesToModel(i, nullptr);
            }
            else
            {
                appendNote(st.note, "相机" + std::to_string(i + 1) + " 模型：" +
                                        pipes_[i]->detectorStatus());
            }
        }
        else
            appendNote(st.note, "相机" + std::to_string(i + 1) + " 模型：" +
                                    (err.empty() ? std::string("加载失败") : err));
    }
    st.modelLoaded = (modelCams > 0 && st.modelsReady == modelCams);

    // ---- 3) 板卡 ----
    //   卡真开没开必须**读回来** —— 只发不收的话，板卡没开也会显示"已就绪"，
    //   那正是要避免的假就绪。
    bool openedHere = false;   // 这一轮是不是**我们**开的（决定 unprepare 该不该关）
    if (!motion_.connected())
    {
        appendNote(st.note, "板卡：运控未连接（ensureConnected 没成功）");
    }
    else
    {
        // 卡可能已经被操作员在运控页手动打开过了（页面上有「打开卡」）。
        // 那就别再开一次 —— 对着已打开的卡重复 Open 的返回值没有明确语义，
        // 而且宿主会如实回一句"板卡已经打开了"，那不该被当成初始化失败。
        BoardStatus bs;
        if (motion_.queryStatus(bs, 1000) && bs.opened)
        {
            st.boardOpened = true;
        }
        else
        {
            // ★ 用**同步版** openBoard：它会等板卡回执，失败时把原因带回来
            //   （卡型号填错 / 板卡不可用）。原来只 sendOpen 不看结果，
            //   "卡没开成"最后只剩一个 opened=false，跟"卡根本没接"分不出来。
            std::string oerr;
            if (motion_.openBoard(static_cast<unsigned short>(motionStationType_), 0, &oerr))
            {
                // openBoard 的回执自带刷新过的状态，不用再发一条 getStatus
                st.boardOpened = motion_.lastStatus().opened;
                openedHere     = st.boardOpened;
                if (!st.boardOpened)
                    appendNote(st.note, "板卡：open 回了成功，但读回来仍是未打开");
            }
            else
            {
                // openBoard 说失败，也可能只是因为**上面那条 getStatus 超时了**、
                // 而卡其实开着（那种情况宿主会回"板卡已经打开了"）。
                // 再读一次状态定论 —— 不能把"其实开着"报成"没打开"。
                BoardStatus bs2;
                if (motion_.queryStatus(bs2, 1000) && bs2.opened)
                    st.boardOpened = true;
                else
                    appendNote(st.note, "板卡：" + oerr);
            }
        }
    }

    st.prepared = st.camerasOpened && st.modelLoaded && st.boardOpened;
    prepared_.store(st.prepared);
    // ★ 只有**这一轮真的由 prepare 打开**的卡才记成"归它管"。
    //   手动开的那张不记 —— 否则 unprepare 会去关一张不是它开的卡。
    boardOpenedByPrepare_ = openedHere;

    if (error)
        *error = st.note;
    return st;
}

void Runtime::invalidateReady()
{
    prepared_.store(false);
    boardOpenedByPrepare_ = false;
    coreLog("[就绪] 板卡被手动关闭 —— 「就绪」作废（主页「开始」会点不动，要重走一次初始化）");
}

void Runtime::unprepare()
{
    const bool was = prepared_.exchange(false);

    // 只关"prepare 自己开的那块板卡"；不是它开的绝不碰。
    if (was && boardOpenedByPrepare_ && motion_.connected())
        motion_.sendClose();
    boardOpenedByPrepare_ = false;

    // 模型**不卸**：引擎热着本身就是资产，重载一次又是几秒。
    // 相机**不关**：它们的生命周期归 rebuild()/shutdown() 管，不归 prepare()。
    //   （真实相机的 startGrabbing 在 open() 里就起来了，关掉反而要重新 open。）
}

const std::vector<std::string>& Runtime::availableCameras(const std::string& vendor,
                                                          bool refresh)
{
    auto it = camDevices_.find(vendor);
    if (refresh || it == camDevices_.end())
    {
        std::vector<std::string> v;
        listAvailableCameras(vendor, v);   // ← **唯一**真的去枚举的地方
        it = camDevices_.insert_or_assign(vendor, std::move(v)).first;
        camScanAt_ = static_cast<double>(::GetTickCount64()) / 1000.0;
    }
    return it->second;
}

const std::vector<std::string>& Runtime::cachedCameras(const std::string& vendor) const
{
    static const std::vector<std::string> kEmpty;
    auto it = camDevices_.find(vendor);
    return (it == camDevices_.end()) ? kEmpty : it->second;
}

void Runtime::scanCamerasOnce()
{
    // 开机扫一遍。两个厂商各一次 —— 海康是现场在用的，度申留着备用。
    availableCameras("海康", true);
    availableCameras("度申", true);
    availableCameras("迈德微视", true);
}

void Runtime::listAvailableCameras(const std::string& vendor, std::vector<std::string>& out)
{
    out.clear();
    if (vendor == "度申")
    {
        CameraDs ds;
        ds.listCameras(out);
    }
    else if (vendor == "迈德微视")
    {
        CameraMind mind;
        mind.listCameras(out);
    }
    else
    {
        CameraHaik hk;
        hk.listCameras(out);
    }
}

bool Runtime::initializeAll(std::string* note)
{
    // ★ 一键初始化（用户 2026-09-12）：「打开软件，没有初始化，那点击就全部初始化好，
    //   包括相机打开、算法模型加载好、参数加载、运控打开设置好，等等」。
    //
    //   顺序不能换：
    //     1) 切真机相机 —— 这一步会 rebuild，**相机就在 open() 里打开并开始取流了**；
    //     2) 运控子进程起来并握手 —— prepare() 要靠它才能打开板卡；
    //     3) prepare() —— 载模型（TensorRT 首载几秒，放这儿就发生在取流之前，
    //        物理上不可能再引起"回调被堵→SDK 缓冲溢出→丢帧"）+ 打开板卡；
    //     4) 下发参数 —— IO 点号 / 轴参数 / 拍照脉冲点 / 延时停机。
    //        「运控打开**设置好**」里的"设置好"就是这一步，少了它板卡是开了但没配。
    setUseRealCameras(true);

    motion_.setSpawnChild(true);
    if (!motion_.connected())
        motion_.ensureConnected();

    std::string err;
    const ReadyState st = prepare(&err);

    // 参数下发：板卡开了才有意义（没开的话 setXxx 会直接回错误，不必白试）
    if (st.boardOpened)
    {
        {
            // ★ 连**发送结果**一起记（2026-09-15）：子进程没连上时这一步会静默失败，
            //   而"界面显示 6 秒、实际倒计时 15 秒"就是这么来的 —— 见 startRun 里的重发。
            const bool sent = motion_.sendStopDelaySec(motionStopDelaySec_);
            char buf[224];
            std::snprintf(buf, sizeof(buf),
                          "[运控] 初始化下发：延时停机 %d 秒（送给运控子进程=%s）",
                          motionStopDelaySec_, sent ? "成功" : "★失败（子进程没连上？）");
            coreLog(buf);
        }
        motion_.setIoMap(motionIo_);
        motion_.setAxisParams(motionAxis_);

    // 不连续物料过滤：**勾了才发**（母工程 set_move_car_param 里就是 `if (checkBox_lianx)`
    // 才发 MCF_Sorting_Set_Piece_Keep_Net）。同样每次开始都重下 —— 板卡 Close 之后不留。
    if (motionPieceKeepOn_)
        motion_.setPieceKeepLength(static_cast<unsigned long>(motionPieceKeepLen_));
        // 板卡三项：槽位 / 触发相机数 / 触发吹料位。
        // ★ 顺序照母工程 on_pushButton_clicked:1396-1409：
        //   Camera_Blow_Config **在**逐路下发拍照脉冲点**之前** ——
        //   它告诉板卡"这次要拍几路、有几个吹料口"，板卡据此分配内部资源。
        motion_.setBoardCameraSlots(motionBoardSlots_);
        motion_.setCameraBlowConfig(static_cast<unsigned short>(motionTriggerCameras_),
                                    static_cast<unsigned short>(motionBlowPorts_));
        for (int i = 0; i < kMaxCameraSlots; ++i)
            if (motionPoints_[i].enabled)
                motion_.setCameraPoint(static_cast<unsigned short>(i + 1), motionPoints_[i]);
    }

    if (note)
    {
        *note = std::string(st.prepared ? "就绪" : "未完全就绪") +
                "  相机 " + std::to_string(st.camerasReady) + "/" + std::to_string(st.camerasTotal) +
                "  模型 " + std::to_string(st.modelsReady) +
                "  板卡 " + (st.boardOpened ? "已开" : "未开");
        if (!st.note.empty())
            *note += "  —— " + st.note;
    }
    return st.prepared;
}

bool Runtime::setCameraUserName(int i, const std::string& name, std::string* err)
{
    if (i < 0 || i >= static_cast<int>(cameras_.size()))
    {
        if (err) *err = "相机下标越界";
        return false;
    }
    if (!useRealCameras_)
    {
        if (err) *err = "当前是合成台架，没有真相机可写";
        return false;
    }
    if (cameras_[static_cast<size_t>(i)] == nullptr ||
        !cameras_[static_cast<size_t>(i)]->setUserDefinedName(name))
    {
        if (err) *err = "写回失败：相机没打开、或这家相机不支持改名";
        return false;
    }
    // 同步进配置：这个名字就是下次打开设备用的标识，不一起改的话
    // 重启之后会按旧名字去找设备而找不到。
    if (i < static_cast<int>(camCfgs_.size()))
        camCfgs_[static_cast<size_t>(i)].serial = name;
    return true;
}

// 分步拆除的一步。**顺序不能乱**，理由都在每一步的注释里。
//
// 这个函数是唯一的实现：`shutdown()` 就是把它 0..4 全跑一遍。
// 之所以要拆开，是因为运行页那个「退出」按钮需要**每帧只做一步**，
// 好让界面在把这一步的文案画出来之后再执行（见 App::runOneExitStep）。
void Runtime::setAllCamerasTriggerMode(bool triggerEnabled)
{
    for (size_t i = 0; i < camCfgs_.size(); ++i)
    {
        camCfgs_[i].triggerEnabled = triggerEnabled;
        applyCameraConfig(static_cast<int>(i));   // 逐台下发（含取帧策略）
    }
    coreLog(triggerEnabled ? "[模式] ★ 全机切到【触发（做工）】—— 板卡脉冲硬触发，一帧不丢"
                           : "[模式] ★ 全机切到【连续（不生产）】—— 只留最新帧，仅调试用");
    // ★★ 2026-10-19：缺票口径跟着模式切换，并**要求严格凑齐**（触发=生产口径）。
    //   详细理由见 buildPipelines 里那段说明。
    if (agg_ != nullptr)
    {
        agg_->setRequireComplete(triggerEnabled);
        agg_->setIgnoreIncomplete(!triggerEnabled);
    }
}

bool Runtime::allCamerasTriggerMode() const
{
    if (camCfgs_.empty())
        return true;
    for (const CameraConfig& c : camCfgs_)
        if (!c.triggerEnabled)
            return false;
    return true;
}

void Runtime::shutdownStep(int i)
{
    switch (i)
    {
    case 0:
        // ★★ 先把**相机参数下发线程**停掉，再动任何容器。
        //
        //   它每 200ms 醒一次，循环体是"先查 `i >= cameras_.size()`、再 `cameras_[i]`"——
        //   这两行之间没有锁。原来这条线程只在 `~Runtime()`（**静态析构，main 返回之后**）
        //   才 join，也就是说从清空 `cameras_` 到那时候它一直活着，
        //   正好卡在那两行中间就会读到**已经释放的内存**。
        //
        //   这是「点 X 关软件有时弹异常、有时正常」的另一个来源：
        //   要同时满足"刚好有一条待下发的参数"和"刚好撞上清空"，所以时有时无。
        camApplyQuit_.store(true);
        camApplyCv_.notify_all();
        if (camApplyTh_.joinable())
            camApplyTh_.join();
        coreLog("[退出] 1/5 相机参数下发线程已停");
        break;

    case 1:
        // ★★★ **先立即停轴，再走 stopRun。**
        //   顺序不能反：`stopRun()` 结尾会 `motion_.stop()`（停发送线程），
        //   之后这条命令就发不出去了 —— 而 `stop` 是**延时**停机，
        //   万一子进程在到点前就被 disconnect，**轴就留在转动**。
        //   （用户 2026-09-14 被这个坑到：强关软件后机器还在转。）
        if (motion_.connected())
            motion_.sendStopAxisNow();
        stopRun();
        coreLog("[退出] 2/5 stopRun 完成（流水线/聚合器/运控发送线程已停）");
        break;

    case 2:
        // ★★ 停相机**之前**，无条件把所有流水线队列关掉。
        //
        //   这是"点 X 关机卡死、再也退不出去"的直接原因，而且**必须无条件做**：
        //
        //   `CameraHaik::stop()` → `MV_CC_StopGrabbing()` 会**等正在执行的帧回调返回**。
        //   而帧回调最后一步是 `frameQueue_.push()` —— 那是个"满则永久阻塞"的有界队列
        //   （背压，见 bounded_queue.h）。消费者是流水线工作线程，只在 `start()` 里起。
        //
        //   于是"**开机后没点过「开始」**"这条路上：
        //     相机在 open() 里就 StartGrabbing（连续模式一直出帧，这是设计如此）
        //     → 没有消费者 → 32 帧之后回调永久堵在 push 上
        //     → c->stop() 等这个回调 → **永久卡死**。
        //
        //   更坑的是**画面看着正常**：显示槽写在 push **之前**，所以卡住之后
        //   画面停在最后一帧；现场又是静止白底背光，冻住和实时长得一模一样。
        //
        //   `stopRun()` 里本来就有这套 signalStop，但它开头有一句
        //   `if (!running_.exchange(false)) return;` —— **作业没在跑就直接返回了，
        //   队列根本没关**。所以这里不能再依赖它，必须自己无条件关一遍。
        //   （signalStop 可重入：再关一次已关闭的队列没有副作用。）
        for (auto& p : pipes_)
            p->signalStop();
        coreLog("[退出] 3/5 流水线队列已关（唤醒可能堵在 push 上的相机回调）");

        // 拆设备前必须先把相机停掉，否则回调会打进已析构对象
        for (auto& c : cameras_)
            if (c) c->stop();
        coreLog("[退出] 3/5 相机已停");
        for (auto& p : pipes_)
            if (p) p->stop();
        imageSaveService_.stop();
        break;

    case 3:
        // ★ 运控子进程在这里**明确断掉**，不要留给静态析构。
        //
        //   `stopRun()` 只停**发送线程**；子进程按设计活到 `disconnect()`
        //   （见 motion_client.h：那样是为了让子进程有机会把板卡收尾、轴停）。
        //   留到 `~Runtime()` / `~MotionClient()` 的话，它会和别的全局对象
        //   （日志、报警、配置）一起在退出阶段被拆 —— **静态析构顺序未定义**，
        //   又一类"有时崩有时不崩"。
        motion_.disconnect();
        coreLog("[退出] 4/5 运控子进程已断开");
        break;

    case 4:
        agg_.reset();
        pipes_.clear();
        cameras_.clear();

        // 设备都没了，"就绪"自然作废
        prepared_.store(false);
        boardOpenedByPrepare_ = false;
        realCamerasOpened_    = 0;
        coreLog("[退出] 5/5 流水线与设备已拆");
        break;

    default:
        break;
    }
}

void Runtime::setCameraHasOutput(int index, bool v)
{
    if (index < 0 || index >= static_cast<int>(camCfgs_.size()))
        return;
    if (outputs_.size() != camCfgs_.size())
        outputs_.assign(camCfgs_.size(), false);

    if (v)
    {
        // 只允许一台带输出：勾一台，其余自动取消
        for (size_t i = 0; i < outputs_.size(); ++i)
            outputs_[i] = (static_cast<int>(i) == index);
    }
    else
    {
        outputs_[static_cast<size_t>(index)] = false;
        // 至少保留一台，否则整轮统计没有触发源
        bool any = false;
        for (bool b : outputs_)
            if (b) any = true;
        if (!any && !outputs_.empty())
            outputs_.back() = true;
    }

    for (size_t i = 0; i < camCfgs_.size(); ++i)
        camCfgs_[i].hasOutput = (i < outputs_.size()) ? outputs_[i] : false;
}

void Runtime::shutdown()
{
    const uint64_t tShutdown0 = nowNs();
    coreLog("[退出] Runtime::shutdown 开始");

    for (int i = 0; i < kShutdownSteps; ++i)
        shutdownStep(i);

    char tbuf[160];
    std::snprintf(tbuf, sizeof(tbuf), "[退出] Runtime::shutdown 完成，耗时 %llu ms",
                  static_cast<unsigned long long>((nowNs() - tShutdown0) / 1000000ULL));
    coreLog(tbuf);
}

void Runtime::startRun()
{
    // ★★★ 2026-10-20：**任何一次「开始」都作废待执行的自动重启** ——
    //   操作员/硬件按钮已经自己启起来了，再"自动点一次"没有意义，
    //   而且日志会骗人（写着"自动重启"其实人已经点了）。
    //   ⚠ 放在幂等判断**之前**：已经 running 时也要把待执行的那次清掉。
    autoRestart_.disarm();

    if (running_.exchange(true))
        return;

    // 先收掉预览/上轮工作线程，避免清零后旧计算重新入FIFO。
    // 必须先关结果队列唤醒可能阻塞的push，再join各相机工作线程。
    for (auto& p : pipes_)
    {
        p->setJobActive(false);
        p->signalStop();
    }
    if (agg_) agg_->stop();
    for (auto& p : pipes_) p->stop();
    sequenceMonitor_.reset(motion_.lastStatus().aggregatePairEpoch);

    // 每次真正开始前，无条件清空全部相机结果 FIFO、归总状态和本轮计数。
    stopPending_.store(false);
    // 与运控页的“启动前清零”选项无关，必须在流水线开始产出结果之前完成。
    if (agg_)
        agg_->resetStats();

    // ★★★ 2026-10-20：**每次「开始」把父进程侧的通信计数清零**，这样：
    //   · 「相机反馈」（consumed）与「光纤感应数」（板卡每次开始清）同一区间；
    //   · 「[对账]」里的 `发运控 sent` 与 `宿主 收/应用` 同一区间。
    //   子进程侧那几个（received/applied/skipped）由它自己的 `doStart()` 清零，
    //   否则两边口径不一致 —— 现场会读成"发了一万多颗、宿主只收了六百"。
    motion_.resetCommStats();
    const bool clearBeforeStart = motionClearBeforeStart();

    // ★★ 每次「开始」把**全机脉冲基准**清回未设：轮次号从 0 起（显示干净），
    //   而且各相机**用同一个基准**（见 CameraPipeline::setTriggerBase）。
    trigBase_.store(~0ULL);
    // ★ 「开始」= 取消"停机中"（与宿主那条"开始作废尚未到点的延时停机"是同一条语义，
    //   两处必须一致）。用户 2026-09-14 的那条修复：开始不该被上一次的停机收尾杀掉。
    stopping_.store(false);
    stopArmedSeen_ = false;
    stopDeadlineNs_ = 0;
    // ★★ 2026-10-19：每次「开始」重新钉一次"严格凑齐 + 缺票不许判 OK"（详见 buildPipelines）。
    if (agg_ != nullptr)
    {
        agg_->setRequireComplete(allCamerasTriggerMode());
        agg_->setIgnoreIncomplete(!allCamerasTriggerMode());
    }

    // ★★ 「延时停机」**开跑前重发一次**（2026-09-15）。
    //
    //   子进程（运控宿主）是**独立进程**，它的 `stopDelaySec_` 默认就是 **15 秒**，
    //   只在两种情况下会变：① 「一键初始化」时下发一次；② 界面上改的时候。
    //   于是只要没点过初始化、或者子进程中途重启过、或者换过产品，
    //   它就会**抱着自己的默认 15 秒**跑 —— 而界面上显示的是别的值，谁也不知道。
    //   （这就是"改成 6 秒怎么还是 15 秒"最容易踩的那条路。）
    //   → 每次开跑前重发一次：成本近乎零，但保证"**界面上是多少，就跑多少**"。
    if (motion_.connected())
    {
        const bool sent = motion_.sendStopDelaySec(motionStopDelaySec_);
        char buf[224];
        std::snprintf(buf, sizeof(buf),
                      "[运控] 开跑前重发延时停机：%d 秒（送给子进程=%s）",
                      motionStopDelaySec_, sent ? "成功" : "★失败");
        coreLog(buf);
    }

    ok_.store(0);
    ng_.store(0);
    invalid_.store(0);
    g_alarms.clear();
    // ★ 来料速度也是「本次运行」的数 —— 一起清（见 Runtime::rates 的说明）。
    //   ⚠ 不清的话，停了很久再点开始，头几秒显示的是**上一轮**的速度。
    {
        std::lock_guard<std::mutex> lk(statsMtx_);
        resetRateWindow();
    }

    for (auto& p : pipes_)
        p->resetBaseline();
    coreLog("[FIFO复位] 真正开始前已收完旧工作线程；全部相机结果FIFO、图像队列、业务序号、归总和序号监控已清零；第一张生产帧从1开始");
    pushParticipation();   // ★ 开跑前对齐一次参与位（配置可能刚改过）
    agg_->resetStop();   // 解开上一次的停机闩

    // ★★★ **开跑前把安全项推给宿主**（2026-09-15 现场）：
    //   用户：「多少秒没有物料**打勾了**，打开软件好久都没有料，怎么都没有停；
    //          **手动打勾一下**，他就无料按设定时间停了」。
    //   真因：宿主 `serviceNoMaterial()` 一上来就判 `safety_.stopOnNoMaterial`，
    //   而宿主的 `safety_` **只有上位机发 `setSafety` 时才更新** —— 那条原来只在
    //   「就绪/初始化」和运控页「应用」里发 ✗。**只读配置、不下发 = 勾了也没挂上**，
    //   必须等用户手动再勾一次才发得出去。
    if (motion_.connected())
        motion_.setSafety(motionSafety_);

    motion_.start();
    agg_->start();
    for (auto& p : pipes_) p->start();
    // 所有消费者就绪后才接收本轮生产帧，避免启线程窗口先编号却未入队。
    for (auto& p : pipes_) p->setJobActive(true);

    // 脉冲源先起来，再起相机：硬触发的相机会挂在它上面等脉冲
    triggerBus_.start();

    // 相机最后启动：前面几级先就绪，避免第一帧就撞上空队列
    for (auto& c : cameras_)
        if (c) c->start();

    // ★★ **运控也要启动** —— 用户 2026-09-12 明确：
    //   「开始停止，都要连运动控制的」。
    //   放在最后：等相机已经在抓流了再让转盘转，第一批发出的脉冲不会打空。
    //   （硬触发模式下相机就靠这些脉冲出帧。）
    if (motion_.connected())
    {
        // 开始前先用 Close 清掉板卡侧的来料 / 相机 / 吹气计数。
        // Close 会使筛选配置失效，所以必须放在本次配置下发之前。
        if (clearBeforeStart)
            motion_.sendCloseSorting();

        // ★★★ 每一次「开始」都要**重下一遍筛选配置**（拍照脉冲点 + 吹气配置）。
        //
        //   用户 2026-09-13 实测：「**开始运行可以触发相机，停止后，再点击，
        //   就没有相机触发了**」—— 真凶就是漏了这一步。
        //
        //   为什么必须每次重下：「停止」走到 `servicePendingStop()` 时会
        //   `closeSorting()`（`MCF_Sorting_Close_Net`），**板卡那侧的筛选配置随之作废**。
        //   于是第二次「开始」只剩 Start + JOG —— 板卡不知道要在哪个点位打脉冲，
        //   **相机一帧都拍不到**（相机反馈、吹气 OK/NG 自然也不动）。
        //   第一次「开始」之所以好的，是因为配置是**开机初始化**时下发的、还在板卡里。
        //
        //   母工程 a_move_car.cpp:2644（启动线程里）**每次都调** `on_pushButton_clicked()`，
        //   而它的内容正是 a_move_car.cpp:1396-1409：
        //       MCF_Sorting_Camera_Blow_Config_Net(相机数, 吹气数, 0);
        //       for (i = 1; i <= N; i++) SetCameraFunction(i, StationNumber);
        //   ★ 顺序也要一致：**先重下配置，再 Start**（母工程中间还 xSleep(300)）。
        //
        //   ⚠ 这与 `initializeAll()` 里那次下发**不重复**：那次是"开机把板卡配好"，
        //     这次是"每次开跑前把配置重新装回去"——板卡在 Close 之后不保留。
        pushMotionFilterConfig("开跑前重下筛选配置");

        // ★ 先把板卡的**拍照触发计数清零**，再启动 ——
        //   这样才能拿它和我们实收的帧数对账（用户 2026-09-12：
        //   「只有触发状态下，才有这个『触发多少次、实收多少』显示」）。
        //   两边都从 0 起，差多少就是**丢了几次拍照**。
        motion_.sendClearCounts();

        // 开始前显式清编码器和命令位置；sendStart() 仍保留原有启动流程。
        if (clearBeforeStart)
            motion_.sendClearEncoder();
        motion_.sendStart();
    }
    else
        g_alarms.raise(AlarmKind::CameraError, -1,
                       "已开始视觉链路，但**运控未连接** —— 转盘不会转（到「运控」页连接）");
}

// 把筛选配置（拍几路 / 几个吹料口 + 逐路拍照脉冲点）下发给板卡。
//
// 为什么必须有这么一个函数、而且**每次开始都要调**：
//   「停止」走到 servicePendingStop() 会 closeSorting()（MCF_Sorting_Close_Net），
//   板卡那侧的筛选配置随之作废 —— 不重下的话，下一次「开始」只剩 Start + JOG，
//   板卡不知道在哪个点位打脉冲，**相机一帧都拍不到**。
//   （用户 2026-09-13 实测「停止后再开始就不触发拍照」就是这个。）
void Runtime::pushMotionFilterConfig(const char* why)
{
    if (!motion_.connected())
        return;

    // ★★ 2026-09-21：**这里是"吹气模式"唯一的落地口**（每次「开始」和「清板卡计数」都走它，
    //   而这两条路都会紧跟着 `Sorting_Start(Mode)`）⇒ 在这里把"本次运行生效的模式"钉下来，
    //   与下发给宿主的是**同一个值**，两侧永远不会各说各话。
    //   界面上运行中改单选只影响**下一次**「开始」（见 runtime.h 的 effectiveBlowMode_ 说明）。
    effectiveBlowMode_ = motionBlowMode_;

    // ★★ **物料参数（102 组）也要每次重下** —— 母工程就是把它放在启动线程里的：
    //   `on_pushButton_clicked()`（a_move_car.cpp:1382）→ `set_move_car_param()`（:1347）
    //   发 Piece_Size / Piece_Place / Input_Filter / Piece_Keep，
    //   而 `on_pushButton_clicked()` **全工程只有一处调用点 = :2644，就在启动线程里**。
    //   也就是说：**每次「开始」都重下一遍**。
    //
    //   ⚠ 为什么不能"只在界面点应用时下发"：板卡在 Close（停止的收尾）之后不保留
    //     102/103/104 —— 只在应用时发一次的话，**下一轮开跑就退回默认值**，
    //     而且**没有任何提示**（这正是"物料参数设了没用"的机制）。
    //   ⚠ SDK 还规定这几项只能在 Close→Start 之间写（MCDLL_NET_SORTING.h:113），
    //     而我们现在正好就在那个窗口里（上一轮停止已经 Close 过）。
    motion_.setAxisParams(motionAxis_);

    // ★★★ 顺序（2026-09-22 定稿，**必须按这个顺序**）：
    //   ① `Camera_Blow_Config`（第 104.1 组）**先**发 —— 手册/母工程都是"先告诉板卡要拍几路、
    //      有几个吹料口，板卡据此分配内部资源"，而且宿主后面要按"相机通道数"决定
    //      结果延时的下发范围（`motion_host.cpp` 的 `camChannels_`）。
    //   ② 吹气模式（`Sorting_Start(Mode)` 的入参）。
    //   ③ 结果延时（第 104.3 组）—— 先按统一值兜底，下面点位循环再按点位表逐台覆盖
    //      （**点位表才是唯一真相**；2026-09-21 顺序反过一次，于是"框里填 100、板卡收到 1"）。
    //   ④ 逐路拍照点/吹气点（第 104.2 / 104.4~104.6 组）。
    motion_.setCameraBlowConfig(static_cast<unsigned short>(motionTriggerCameras_),
                                static_cast<unsigned short>(motionBlowPorts_));
    motion_.setBlowMode(motionBlowMode_);
    motion_.setCameraResultDelayMs(motionCamResultDelayMs_);
    int sentPoints = 0;
    for (int i = 0; i < kMaxCameraSlots; ++i)
    {
        if (!motionPoints_[i].enabled)
            continue;
        motion_.setCameraPoint(static_cast<unsigned short>(i + 1), motionPoints_[i]);
        ++sentPoints;
    }
    char buf[176];
    std::snprintf(buf, sizeof(buf),
                  "[运控] %s：相机 %d 路 / 吹料口 %d 个 / 拍照点位 %d 个",
                  (why != nullptr) ? why : "下发筛选配置",
                  motionTriggerCameras_, motionBlowPorts_, sentPoints);
    coreLog(buf);

    // ★★ 把**真正发下去的**每台相机「结果延时」写进日志（2026-09-21）——
    //   这个值以前界面上填一个样、板卡收到另一个样，现场根本无从核对（见上面那段说明）。
    //   顺带按手册的规则提醒：太小 ⇒ 板卡的件号比我们的结果先推进 ⇒ 结果挂到隔壁颗。
    {
        std::string s = "[运控] 各相机「结果延时」(set_trig_camera_delay_count)：";
        bool tooSmall = false;
        double maxDelayMs = 0.0;
        for (int i = 0; i < 8 && i < kMaxCameraSlots; ++i)
        {
            if (!motionPoints_[i].enabled)
                continue;
            s += " 相机" + std::to_string(i + 1) + "=" + std::to_string(motionPoints_[i].delayMs) + "ms";
            if (motionPoints_[i].delayMs < 30.0)
                tooSmall = true;
            if (motionPoints_[i].delayMs > maxDelayMs)
                maxDelayMs = motionPoints_[i].delayMs;
        }
        s += " ｜ 规则：必须 >「触发→出结果」的时间，且 < 相邻两颗的间隔";
        if (tooSmall)
            s += " ★★ 有相机小于 30ms，几乎肯定小于「触发→出结果」的时间 —— 结果是挂到隔壁颗上的";
        // ★★★ 2026-10-19：**"太大"这一半也补上**（原来只查 "太小"）。
        //   规则是两头都卡：`>「触发→出结果」` 且 **`< 相邻两颗的间隔`**。
        //   只查"< 30ms" ⇒ 把延时填成 655ms 也能下发，而节拍只有 ~200ms/颗
        //   ⇒ **655ms ≈ 3.3 颗**：板卡会把结果记到 3 颗之后，汇总判得再对也会吹到隔壁颗。
        const double pps = rates().avgPerSec;
        if (pps > 0.05 && maxDelayMs > 0.0)
        {
            const double intervalMs = 1000.0 / pps;
            if (maxDelayMs >= intervalMs)
            {
                s += " ★★★ 最大延时 " + std::to_string(static_cast<int>(maxDelayMs)) +
                     "ms ≥ 实测节拍 " + std::to_string(static_cast<int>(intervalMs)) +
                     "ms/颗（≈" + std::to_string(maxDelayMs / intervalMs) +
                     " 颗）—— **板卡会把结果记到后面几颗料上，吹气必然吹错颗**；"
                     "请改成小于节拍的值（留一半余量最稳）";
                g_alarms.raise(AlarmKind::RoundMismatch, -1,
                               "「相机结果延时计数」大于来料节拍 —— 吹气会吹错颗，请改小");
            }
        }
        coreLog(s.c_str());
    }
}

// ★★ 把**板卡侧**的那几个计数清零：光纤感应数 / 吹气 OK·NG / 拍照触发数。
//
//   用户 2026-09-14：「光纤感应、吹气 NG、触发拍照数，demo 是怎么清 0 的？」
//   —— **官方 SDK 头写着答案**（MCDLL_NET_SORTING.h:113）：
//       101 关闭自动筛选功能并清除来料,相机,吹气计数
//       MCF_Sorting_Close_Net
//   也就是说**没有单独的"清计数"函数**，只有 Close 这一条路。
//   （原来运控页上那个「清计数」按钮发的是 `MCF_..._ClearCounts` 一类的命令，
//     而母工程压根没有这个调用 —— 我们那个真板卡实现里就是 `return 0;` 空实现，
//     按了什么都不会变。**真正的清计数一直是 Close_Net**。）
//
//   ⚠ 但**不能只发 Close**：它同时会把筛选配置作废（就是"停止后再开始不触发拍照"
//     那个 bug 的根）。所以必须按官方文档的顺序走三步：
//         Close（清计数 + 打开 102/103/104 写窗口）
//         → 重下配置（把写窗口里该有的东西写回去）
//         → Start（关写窗口，重新开始筛选）
//   ★ 这三步**不动轴、不打灯、不改进料** —— 所以运行中按也安全
//     （与「开始」那条路不同：那条会 JOG 转盘）。
void Runtime::clearBoardCounts()
{
    if (!motion_.connected())
    {
        g_alarms.raise(AlarmKind::CameraError, -1,
                       "要清板卡计数，但运控未连接（到「运控」页连子进程）");
        return;
    }

    motion_.sendCloseSorting();                 // 1) 官方唯一的清计数手段
    pushMotionFilterConfig("清板卡计数前重下筛选配置");   // 2) Close 会作废配置，装回去
    motion_.sendStartSorting();                 // 3) 只开筛选：不 JOG、不打灯、不进料

    // 本软件侧的也要跟着归零，否则"光纤感应数 0、实收 37"这种对不上的画面更迷惑。
    resetCounters();
    motion_.resetCommStats();
    coreLog("[运控] 已清板卡计数（Close → 重下配置 → Start），并清零本软件侧统计");
}

Runtime::BoardTotals Runtime::boardTotals() const
{
    return totals_;
}

void Runtime::pollBoardTotals()
{
    const BoardStatus st = motion_.lastStatus();
    if (!st.opened)
    {
        // 卡没开（或子进程没连）：不动累计，也不动基线 ——
        // 否则"关卡→再开卡"这一段会被当成板卡清零，白白丢掉一轮的数。
        return;
    }

    // 比上一拍大 → 累加增量；比上一拍小 → 板卡刚被清零（换了一轮），把这拍当新基线。
    // ⚠ 不能让累计**倒退**，所以变小的时候只重置基线、不加负数。
    if (st.piecesCrossed >= lastPieces_) totals_.pieces += (st.piecesCrossed - lastPieces_);
    if (st.blowOk         >= lastBlowOk_) totals_.blowOk += (st.blowOk - lastBlowOk_);
    if (st.blowNg         >= lastBlowNg_) totals_.blowNg += (st.blowNg - lastBlowNg_);

    lastPieces_ = st.piecesCrossed;
    lastBlowOk_ = st.blowOk;
    lastBlowNg_ = st.blowNg;

    // ★★ 2026-09-21：记**峰值**（见 runtime.h 里 motionPeakStatus_ 的说明）——
    //   停机收尾那条 `[对账]` 要的就是"本轮板卡到底吹了多少"，而 Close 会把计数清零。
    //   这里只往大处走（板卡清零时不动），所以"清零"不会被误当成"没吹"。
    if (st.piecesCrossed > motionPeakStatus_.piecesCrossed) motionPeakStatus_.piecesCrossed = st.piecesCrossed;
    if (st.blowOk        > motionPeakStatus_.blowOk)        motionPeakStatus_.blowOk = st.blowOk;
    if (st.blowNg        > motionPeakStatus_.blowNg)        motionPeakStatus_.blowNg = st.blowNg;
    if (st.blowCustom    > motionPeakStatus_.blowCustom)    motionPeakStatus_.blowCustom = st.blowCustom;
    if (st.blownPieces   > motionPeakStatus_.blownPieces)   motionPeakStatus_.blownPieces = st.blownPieces;
    if (st.missed        > motionPeakStatus_.missed)        motionPeakStatus_.missed = st.missed;
    if (st.blowResultOk   > motionPeakStatus_.blowResultOk)   motionPeakStatus_.blowResultOk = st.blowResultOk;
    if (st.blowResultNg   > motionPeakStatus_.blowResultNg)   motionPeakStatus_.blowResultNg = st.blowResultNg;
    if (st.blowResultMiss > motionPeakStatus_.blowResultMiss) motionPeakStatus_.blowResultMiss = st.blowResultMiss;
    if (st.blowCheckLose  > motionPeakStatus_.blowCheckLose)  motionPeakStatus_.blowCheckLose = st.blowCheckLose;
    for (int i = 0; i < kMaxCameraSlots; ++i)
        if (st.cameraTrig[i] > motionPeakStatus_.cameraTrig[i])
            motionPeakStatus_.cameraTrig[i] = st.cameraTrig[i];
}

void Runtime::serviceStopping()
{
    // 见 runtime.h 里 serviceStopping 的说明：**第二段**的收尾。
    if (!stopping_.load())
    {
        stopArmedSeen_ = false;
        return;
    }

    // 运控没连：没有延时停机这回事，直接收（别把机器卡在"停机中"）
    if (!motion_.connected())
    {
        finishStopRun();
        return;
    }

    // ★ 兜底：等太久了就收（板卡没开时宿主的收尾永远不会执行 —— 见 stopDeadlineNs_）
    if (stopDeadlineNs_ != 0 && nowNs() > stopDeadlineNs_)
    {
        coreLog("★[运控] 停机等待超时（板卡侧收尾没来）—— 强制收尾，避免一直卡在「停机中」");
        finishStopRun();
        return;
    }

    const BoardStatus st = motion_.lastStatus();
    if (st.stopInMs > 0)
    {
        // 板卡已经把延时停机挂上了 —— 记一笔，之后等它到 0
        stopArmedSeen_ = true;
        return;
    }
    if (!stopArmedSeen_)
        return;   // sendStop 还没被板卡收到，再等（收到后 stopInMs 会 > 0）

    // 轴停了 → 现在才拆视觉链路
    finishStopRun();
}
// ============ ★★ 「停止」—— 分两段（2026-09-14 改，与母工程对齐）============
//
// 用户 2026-09-14：
//   「我点击停止，**转盘上还有料**，留一定时间，是希望**盘上之前过来光纤的，
//     应该都要拍照和吹料的**。但我发现，我点击停止了，但运行画面，
//     **都没有拍照和计算了**」
//
// ★ 母工程的语义（a_move_car.cpp 的停机线程）：
//     「停止」= **只断进料**，轴由一个 Sleep(延时) 的线程过 N 秒才停；
//     **那段里视觉链路一直在跑** —— 在途的料照样拍照、判定、吹气。
//
// ★ 我们原来是错的：`stopRun()` 一按下去就 `signalStop()` + `agg_->stop()` +
//   `setJobActive(false)`，把视觉链路**立刻**拆了；而板卡那边轴还要转 15 秒 ——
//   **那 15 秒的料全白拍了**（既有画面、又有光纤信号，就是没人判）。
//
// 现在：
//   ① `stopRun()`（第一段）—— 只发运控「停止」（断进料 + 预约延时停轴），
//      **视觉链路继续跑**，置 `stopping_`。
//   ② `serviceStopping()`（每帧，App 的渲染循环里调）—— 等板卡报"延时收尾已完成"
//      （`BoardStatus::stopInMs` 从 >0 变回 0），**那时才**拆链路。
//
// ⚠ 「开始」会把它取消（`startRun()` 里清 `stopping_`）—— 与宿主的"开始作废
//   尚未到点的延时停机"是同一条语义，两处必须一致。
// ============================================================================
// ★★★ 2026-09-21：一张"判定 → 发运控 → 宿主 → 板卡"的**对账**（只写日志，不改行为）
//
//   用户问「打开几何测量页，吹料乱/不吹」。这几组数摆在一起，就能一步定位：
//
//     本机判定 总N(NG n)  →  发运控 sent（丢 dropped、在队 pending）
//        →  宿主 收 received / 应用 applied / 停机丢 skipped
//        →  板卡 光纤 piecesCrossed / 拍照触发 cameraTrig[] / 吹气OK·NG / 真吹 blownPieces
//           / **没吹成 missed**（`BoardStatus::missed` = "停机丢弃、没吹成的颗数"）
//
//   判读（现场口径）：
//     · `dropped>0` 或 `sent ≠ 应用+停机丢`       ⇒ **我们这边丢**（结果没送到板卡）
//     · `应用 < 发出去的 NG 数` 或 `吹气NG < 应用` ⇒ **板卡侧**（件号对不上 / 来晚了 / 筛选已关）
//     · `missed > 0`                               ⇒ 板卡明确记着"有料没吹成"，再看差几颗
//   ★ 调用点：`pollMotionEvents()`（YJ_DIAG=1 时 1 秒一条）+ `finishStopRun()`（停机收尾**必打**一条）。
// ============================================================================
void Runtime::logMotionAccount(const char* why)
{
    const MotionClient::Stats ms = motion_.stats();
    // ★★ 板卡这几项**取"本轮峰值"**：停机收尾会走 `Sorting_Close`，而 Close 会清板卡计数 ——
    //   直接读"现在"的话收尾那条全是 0（现场看着像"一颗都没吹"，2026-09-21 实测就是这个）。
    //   峰值由 `pollBoardTotals()` 一直记（只往大处走），这里谁大用谁。
    const BoardStatus now  = motion_.lastStatus();
    const BoardStatus peak = motionPeakStatus_;
    BoardStatus bs = now;
    auto mx = [](unsigned long a, unsigned long b) { return (a > b) ? a : b; };
    bs.piecesCrossed  = mx(now.piecesCrossed,  peak.piecesCrossed);
    bs.blowOk         = mx(now.blowOk,         peak.blowOk);
    bs.blowNg         = mx(now.blowNg,         peak.blowNg);
    bs.blowCustom     = mx(now.blowCustom,     peak.blowCustom);
    bs.blownPieces    = mx(now.blownPieces,    peak.blownPieces);
    bs.missed         = mx(now.missed,         peak.missed);
    bs.blowResultOk   = mx(now.blowResultOk,   peak.blowResultOk);
    bs.blowResultNg   = mx(now.blowResultNg,   peak.blowResultNg);
    bs.blowResultMiss = mx(now.blowResultMiss, peak.blowResultMiss);
    bs.blowCheckLose  = mx(now.blowCheckLose,  peak.blowCheckLose);
    for (int i = 0; i < kMaxCameraSlots; ++i)
        bs.cameraTrig[i] = mx(now.cameraTrig[i], peak.cameraTrig[i]);
    const bool boardCleared = (now.piecesCrossed < bs.piecesCrossed) ||
                              (now.blowOk < bs.blowOk) || (now.blowNg < bs.blowNg);
    // ⚠ 这里**不用 printf 家族**：格式串里全是中文，编码一变（UTF-8/GBK）
    //   格式符与实参就可能对不上（实测 MSVC 会报 C4477/C4313）—— 拼接最稳，
    //   而且这行最多每秒一条、停机才一条，开销可以忽略。
    std::string camBuf;
    for (int i = 0; i < kMaxCameraSlots && i < 8; ++i)
    {
        if (bs.cameraTrig[i] == 0)
            continue;
        if (!camBuf.empty())
            camBuf += ",";
        camBuf += std::to_string(i + 1);
        camBuf += ":";
        camBuf += std::to_string(bs.cameraTrig[i]);
    }
    std::string s = "[对账] ";
    s += (bs.blowMode == 1) ? "模式B(板卡综合) " : "模式A(我们综合) ";
    s += (why != nullptr) ? why : "-";
    s += " ｜ 本机判定 总" + std::to_string(ok_.load() + ng_.load() + invalid_.load()) +
         "(NG " + std::to_string(ng_.load()) + ")";
    // ★★ 2026-10-19：**"判完才到的 NG"** + **"缺票"** —— 两个都必须为 0。
    //   前者 = 那一颗当初票没齐就判了 OK、坏料吹走了；后者 = 有相机这一颗没给结果。
    if (agg_ != nullptr)
    {
        const Aggregator::Stats as = agg_->stats();
        s += " ｜ 迟丢结果 " + std::to_string(as.lateDropped) +
             "(其中NG " + std::to_string(as.lateNgDropped) + " ★必须0)";
        s += " 缺票 " + std::to_string(as.partials) + "颗 ★应为0";
    }
    // ⚠ 「总判定」这一路在**模式 B 下我们故意不发**（板卡自己判），所以这项是 0 是正常的；
    //   模式 B 看的是后面那句「相机结果 报…/宿主 收…应用…」。
    s += " ｜ 总判定 发运控 " + std::to_string(ms.sent) +
         " 丢 " + std::to_string(ms.dropped) +
         " 在队 " + std::to_string(ms.pending);
    s += " ｜ 宿主 收 " + std::to_string(ms.childReceived) +
         " 应用 " + std::to_string(ms.childApplied) +
         " 停机丢 " + std::to_string(ms.childSkipped);
    s += " ｜ 板卡 光纤 " + std::to_string(bs.piecesCrossed) +
         " 触发[" + camBuf + "]" +
         " 吹气OK " + std::to_string(bs.blowOk) +
         " 吹气NG " + std::to_string(bs.blowNg) +
         // ★ "吹气未到位"才是真卡上"该吹没吹成"的权威计数（手册 Get_Blow_Check_Lose_Number）；
         //   它要有数得先把气阀的"检查"打开（Blow_*_Check=1）。
         " 吹气未到位 " + std::to_string(bs.blowCheckLose);
    // `真吹/没吹成` 两个是**仿真卡专有**字段（真卡上恒 0）—— 只在有数时才打，免得看着像"没吹"。
    if (bs.blownPieces != 0 || bs.missed != 0)
        s += "(仿真卡：真吹 " + std::to_string(bs.blownPieces) +
             " 没吹成 " + std::to_string(bs.missed) + ")";
    // 板卡计数已经被 Close 清掉时，明确标出来 —— 否则这一行的 0 会被误读成"没吹成"。
    if (boardCleared)
        s += "(板卡已清计数,以上取本轮峰值)";
    // ★ 吹气模式 A/B：把「我们上报了几条相机结果」和「板卡自动综合的 OK/NG/缺结果」也带上 ——
    //   模式 B 出问题时，一眼就能看出是"我们没上报"还是"板卡没综合"。
    s += " ｜ 相机结果 报" + std::to_string(ms.camVerdictOk + ms.camVerdictNg) +
         "(OK " + std::to_string(ms.camVerdictOk) + "/NG " + std::to_string(ms.camVerdictNg) +
         " 丢 " + std::to_string(ms.camVerdictDropped) + ")" +
         " 宿主 收 " + std::to_string(bs.camVerdictRecv) +
         "/应用 " + std::to_string(bs.camVerdictApplied) +
         " ｜ 板卡综合 OK " + std::to_string(bs.blowResultOk) +
         "/NG " + std::to_string(bs.blowResultNg) +
         "/缺 " + std::to_string(bs.blowResultMiss);
    // ★★ 模式A 的件号同步自校验（用户 2026-09-21 的疑问都在这一句里能看出来）：
    //   · 不一致 > 0 ⇒ **我们和板卡的编号已经错开**（吹气会吹错颗）；
    //   · 外推 > 0   ⇒ 有几颗没回读到板卡件号（退回了我们自己的号）；
    //   · 板卡实测处理时间 ⇒ 给「结果延时计数」定值的权威数字（必须小于它才安全）。
    s += " ｜ 件号同步 登记 " + std::to_string(bs.pieceSyncSamples) +
         " 不一致 " + std::to_string(bs.pieceSyncMismatch) +
         " 外推 " + std::to_string(bs.pieceSyncFallback) +
         " 未回读先吹 " + std::to_string(bs.pieceHoldWarned) +
         // ★★ 2026-10-19：查不到件号 ⇒ **这一颗没吹**（宁可漏吹也不吹到隔壁颗）。必须 0。
         " 没吹成(件号没查到) " + std::to_string(bs.blowSkipped) +
         " 板卡件号 " + std::to_string(bs.boardPiece) +
         " 板卡实测处理 " + std::to_string(bs.camHandleMaxMs) + "ms";
    // ★★ 2026-09-23：把这个数的**有效性**也写出来。
    //   现场这一格出现过 `2147436373ms`（≈24 天）—— 用户问"是不是控制卡数溢出、
    //   而且它一直增加"。答案就在这三项里：
    //     · 有效样本 N 个 → 那个 ms 值是从 N 个样本里取的**最大值**；
    //     · 超范围 M 个   → 板卡回了 M 次无效值（>655ms，合法区间只有 0~655）；
    //     · 原始最大 R    → 含无效样本的最大值。R 远大于 ms 值 ⇒ **就是坏样本顶住的**。
    //   ★ 代码里它是**本次运行的最大值锁存**、只在「开始」清零 ⇒
    //     一个坏样本会把这个数永久顶住，看起来就是"只涨不降"。
    s += "（有效样本 " + std::to_string(bs.camHandleValid) +
         " / 超范围 " + std::to_string(bs.camHandleBad) +
         " / 原始最大 " + std::to_string(bs.camHandleRawMax) + "ms）";
    coreLog(s.c_str());
}

void Runtime::stopRun()
{
    // ★★★ **绝不能因为 `running_ == false` 就不发停机命令**（2026-09-14 安全事故后改）。
    //
    //   原来是 `if (!running_.load()) return;` —— "软件以为没在跑就直接返回"。
    //   可 `running_` 只反映"**本软件**点没点过开始"，**不等于板卡停着**。
    //   用户实测：「软件在运行、转盘在转，**直接强关软件**（没停转），
    //   重开之后转盘**自己就开始转**；点停止也停不了 —— 因为没点过开始」。
    //   板卡是**独立控制器**：软件死了它照转；软件重开时它还在转。
    //   这时候本软件认为"没在跑" → 旧代码直接返回 → **一条停机命令都不发**。
    //   → 「停止」的语义就是"让它停下来"，**不能以我们自己的状态为前提**。
    //   （2026-09-15 起：`running_` 只用来决定**发哪种停机命令**，见下 —— 命令照发。）
    const bool wasRunning = running_.load();

    // ★★★ 两种语义，**按"软件以为在不在跑"分开**（2026-09-15 用户定死）。
    //
    //   · **在跑**（wasRunning）→ **策略停**：断进料，轴继续转，让在途料走完
    //     "拍照→判定→吹气"，预约 N 秒后才停轴。视觉链路一个字都不动。
    //   · **没在跑** → **直接停轴**（`sendStopAxisNow`）。
    //
    //   ⚠ 为什么"没在跑"不能再走策略停：那时的**唯一目的**是
    //     「防上次强关软件留下的转动」（板卡是独立控制器，软件死了它照转）。
    //     这要的是**立刻停**；而"预约 N 秒后停轴"在这里只会**凭空起一个倒计时**，
    //     界面就莫名开始倒数 —— 用户 2026-09-15 报的正是这个：
    //       「打开软件，rf 旁边就显示倒数秒，**我什么都没有动**，
    //         但 yj 打开软件却没有这个现象」。
    //     ★ 开机那次的触发点是 `loadConfig → rebuild() → stopRun()`
    //       （`rebuild()` 里那句"拆之前先确保全停"）。而那一刻 `motion.xml`
    //       **还没读**（读配置在 rebuild 之后），所以倒计时用的是**默认 15 秒**，
    //       配置里写的 4/5 秒那时根本没生效 —— 这也是"倒数特别久"的原因。
    //       改成直接停之后：没有预约、没有倒计时，轴立刻停住。
    //     ★ 口径与宿主一致：宿主「开卡后无条件停一次轴」用的也是直接停
    //       （`motion_host.cpp` 的 `axisStop` + 停机曲线，照母工程）。
    //
    //   ⚠⚠ **"没在跑"这一支必须在 `stopping_` 那一步之前返回**，不能进去。
    //       原因：`stopping_` 那条路是"**停机过程**"的状态机，它的收尾
    //       （`serviceStopping`）在等"板卡的预约倒计时走完"。
    //       直接停**没有倒计时可等** → `stopArmedSeen_` 永远是 false →
    //       `serviceStopping` 会**一直不收尾** → `stopping_` 永远挂着 →
    //       **之后按「停止」会被那句 `if (stopping_.exchange(true)) return;` 挡掉**（静默失灵）。
    //       所以这里只"确保它停住"，**不动 `stopping_` / `stopDeadlineNs_`**，
    //       状态机保持干净 —— 之后按下「停止」照样能走完整流程。
    if (!wasRunning)
    {
        if (motion_.connected())
        {
            // 宿主侧会一并**作废**还没到点的预约停轴 / 预约进料，并立即停轴
            // （`motion_host.cpp` 的 `stopAxisNow`）。
            motion_.sendStopAxisNow();
            coreLog("★[运控] 「停止」是在**软件以为未运行**的状态下按的 —— "
                    "**直接停轴**（不走「延时停机」预约，界面不该出现倒计时）；"
                    "板卡可能还留着上次强关软件的转动，这里要的就是立刻停");
        }
        // 没连运控 = 没有轴可停，什么都不用发。
        // ⚠ 也**不调 `finishStopRun()`**：视觉链路本来就没起，没有东西要收尾；
        //   而它会把 pipes/agg 拆一遍 —— 本函数是从 `rebuild()` 里调的，
        //   rebuild 正等着重建这些东西，撞一起是数据竞争。
        return;
    }

    if (stopping_.exchange(true))
        return;   // 已经在下停机了，别重复下

    // ★ 只做这一件事：让运控断进料、并预约 N 秒后停轴。
    //   视觉链路**一个字都不动** —— 在途的料要走完"拍照→判定→吹气"。
    if (motion_.connected())
    {
        motion_.sendStop();
        // 兜底期限：延时秒数 + 5 秒宽限（见 stopDeadlineNs_ 的说明）
        stopDeadlineNs_ = nowNs() +
            secToNs(static_cast<uint64_t>(motionStopDelaySec_ > 0 ? motionStopDelaySec_ : 0)) +
            secToNs(5);
        coreLog(("[运控] 已下达「停止」：断进料，轴继续转 " +
                 std::to_string(motionStopDelaySec_) +
                 " 秒让在途料走完；**视觉链路继续跑**（这段里照样拍照/判定/吹气）").c_str());
    }
    else
    {
        // 运控没连 = 没有"在途料"这回事，直接收尾
        finishStopRun();
    }

    if (!wasRunning)
    {
        // 软件以为没在跑 → 视觉链路本来就没起，**不用收尾**。
        // 但上面那条运控「停止」**已经发出去了** —— 这就是关键：
        // 板卡那边不管在转什么，都会收到"断进料 + 预约停轴"。
        // ⚠ 若板卡侧的收尾没来（卡没开等），`serviceStopping` 的兜底超时会兜住。
        coreLog("★[运控] 「停止」是在**软件以为未运行**的状态下按的 —— "
                "仍然向板卡发了停机命令（板卡可能是上次强关软件时留下的转动）");
    }
}

// 第二段的收尾：**轴真的停了**才走到这里。
// 下面这一整段的顺序是踩过死锁换来的，**一个字都没动**，只换了"什么时候执行"。
void Runtime::finishStopRun()
{
    running_.store(false);
    stopping_.store(false);
    stopArmedSeen_ = false;
    stopDeadlineNs_ = 0;

    // ★ 停机顺序不能随便改。
    //   相机回调线程可能正阻塞在流水线的 frameQueue_.push() 上（这就是背压），
    //   所以必须**先关队列**把那些 push 唤醒，**再**去 join 相机线程；
    //   反过来的话 join 会死等一个永远醒不过来的线程。
    for (auto& p : pipes_)
        p->signalStop();
    // ★★ **不停相机**。用户 2026-09-12：「出图与否与开始/停止按钮没有关系，注意这个」——
    //   他说得对，而且母工程就是这个行为：「停机只停运控，不停视觉链路」
    //   （停机后显示窗口照常刷图，相机一直在出图）。
    //   相机的取流归 rebuild()/shutdown() 管（拆设备时才停）。
    //   停止之后帧照收，只是流水线队列已关、不再处理；而显示通道仍然更新
    //   （显示槽写在队列 push **之前**），所以画面继续刷，只是不算结果。
    triggerBus_.stop();   // 脉冲源停掉：它只是台架里的假脉冲，真实脉冲来自板卡

    // 聚合器必须先停止并关闭每台相机的结果 FIFO，唤醒可能被背压阻塞的流水线。
    // 若先 join 流水线，FIFO 满时工作线程会卡在入队，停止流程也无法完成。
    // 顺序反了的话：聚合器一旦 latch（不再消费结果）→ FIFO 灌满 →
    //   工作线程堵在 push → `p->stop()` join 永远等不到 → **界面卡死**。
    //   2026-09-12 审计发现，原顺序正是反的。
    if (agg_)
        agg_->stop();
    // 停完作业后按"试算"设置把工作线程重新拉起来（用户可能开着试算在调算法）
    for (auto& p : pipes_)
        p->setJobActive(false);
    applyAlgorithmPreview();
    for (auto& p : pipes_)
        p->stop();

    // 工作线程已经退出，读取残留作停机核对；不清掉证据，也不把运行中积压误报。
    std::vector<uint64_t> received, frameDepths, resultDepths;
    int outputCamera = -1;
    for (size_t ci = 0; ci < pipes_.size(); ++ci)
    {
        const auto ps = pipes_[ci]->stats();
        received.push_back(ps.lastFrameId);
        frameDepths.push_back(ps.queueDepth);
        resultDepths.push_back(agg_ ? agg_->cameraQueueDepth(static_cast<int>(ci)) : 0);
        if (pipes_[ci]->cameraConfig().hasOutput) outputCamera = static_cast<int>(ci);
    }
    sequenceMonitor_.recordStoppedQueues(outputCamera, received, frameDepths, resultDepths);

    motion_.stop();

    coreLog("★[运控] 视觉链路已停（这就是「停止」的收尾，轴已经停了）");
    // ★★ 停机收尾**必打一条对账**（不吃性能，一次运行一行）——
    //   出了"尾巴几颗没吹成"就靠这行对账：本机发了多少 NG / 板卡真吹了多少 / **没吹成几颗**。
    logMotionAccount("停机收尾");
}


CameraPipeline* Runtime::pipeline(int i) const
{
    if (i < 0 || i >= static_cast<int>(pipes_.size()))
        return nullptr;
    return pipes_[static_cast<size_t>(i)].get();
}

ICamera* Runtime::camera(int i) const
{
    if (i < 0 || i >= static_cast<int>(cameras_.size()))
        return nullptr;
    return cameras_[static_cast<size_t>(i)].get();
}

// ============ 演示注入 ============
void Runtime::injectDrop(int cameraIndex, int everyN)
{
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(inject_.size()))
        return;
    const bool wasRunning = running();
    if (wasRunning)
        stopRun();
    inject_[static_cast<size_t>(cameraIndex)].dropEveryN = everyN;
    rebuild();
    if (wasRunning)
        startRun();
}

void Runtime::injectDelay(int cameraIndex, int delayMs)
{
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(inject_.size()))
        return;
    const bool wasRunning = running();
    if (wasRunning)
        stopRun();
    inject_[static_cast<size_t>(cameraIndex)].delayMs = delayMs;
    rebuild();
    if (wasRunning)
        startRun();
}

void Runtime::setAlgoDelay(int cameraIndex, int delayUs)
{
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(algoDelayUs_.size()))
        return;
    const bool wasRunning = running();
    if (wasRunning)
        stopRun();
    algoDelayUs_[static_cast<size_t>(cameraIndex)] = delayUs;
    rebuild();
    if (wasRunning)
        startRun();
}

void Runtime::setUseRealCameras(bool on)
{
    if (useRealCameras_ == on)
        return;
    const bool wasRunning = running();
    if (wasRunning)
        stopRun();
    useRealCameras_ = on;
    rebuild();
    if (wasRunning)
        startRun();
}

std::string Runtime::lastCameraError() const
{
    return cameraError_;
}

// cameraIndex < 0 → 所有相机一起改（只重建一次，比逐台调省事）
// ============================ 配置持久化 ============================
//
// 存什么：相机台数 + 每台相机全部字段 + 每台算法（模型/阈值/类别规则/ROI）+
//         运控的间距与统计超时。
// 不存什么：采集缓冲池/丢帧注入那几项 —— 那是调试用的，不该跟着现场配置走。

namespace {

std::string joinIds(const std::vector<int>& v)
{
    std::string s;
    for (size_t i = 0; i < v.size(); ++i)
    {
        if (i) s += ',';
        s += std::to_string(v[i]);
    }
    return s;
}

std::vector<int> splitIds(const std::string& s)
{
    std::vector<int> out;
    size_t p = 0;
    while (p < s.size())
    {
        const size_t c = s.find(',', p);
        const std::string one = s.substr(p, (c == std::string::npos) ? std::string::npos : c - p);
        if (!one.empty())
            out.push_back(static_cast<int>(std::strtol(one.c_str(), nullptr, 10)));
        if (c == std::string::npos)
            break;
        p = c + 1;
    }
    return out;
}

// NG/OK 类别列表序列化成 "1:name,2:name"（id 与名字都要，读回来时名字还得对得上）
std::string joinClassRefs(const std::vector<ClassRef>& v)
{
    std::string s;
    for (size_t i = 0; i < v.size(); ++i)
    {
        if (i) s += ',';
        s += std::to_string(v[i].classId) + ":" + v[i].className;
    }
    return s;
}

std::vector<ClassRef> splitClassRefs(const std::string& s)
{
    std::vector<ClassRef> out;
    size_t p = 0;
    while (p < s.size())
    {
        const size_t c = s.find(',', p);
        const std::string one = s.substr(p, (c == std::string::npos) ? std::string::npos : c - p);
        const size_t colon = one.find(':');
        if (colon != std::string::npos)
        {
            ClassRef r;
            r.classId   = static_cast<int>(std::strtol(one.substr(0, colon).c_str(), nullptr, 10));
            r.className = one.substr(colon + 1);
            out.push_back(r);
        }
        if (c == std::string::npos)
            break;
        p = c + 1;
    }
    return out;
}

std::string camSec(int i)  { return "cam"  + std::to_string(i); }
std::string algoSec(int i) { return "algo" + std::to_string(i); }

} // namespace

// 段名 → 属于哪一页。前缀匹配：cam0/cam1… 都算相机，algo0… 都算算法，
// point1/point20 与 io/axis 都算运控。
int Runtime::configPartOf(const std::string& s)
{
    if (s == "rig" || s.rfind("cam", 0) == 0)
        return CfgCamera;
    if (s.rfind("algo", 0) == 0)
        return CfgAlgorithm;
    return CfgMotion;   // io / axis / pointN
}

bool Runtime::saveConfig(const std::string& path, int parts) const
{
    ini::Document d;

    ini::put(d, "rig", "cameracount", static_cast<long>(camCfgs_.size()));
    ini::put(d, "rig", "stationspacingus", static_cast<long>(stationSpacingUs_));
    ini::put(d, "rig", "userealcams", useRealCameras_);
    {
        std::lock_guard<std::mutex> lock(imageSaveMtx_);
        ini::put(d, "rig", "imagesaveroot", imageSaveRoot_);
    }
    if (agg_)
    {
        const auto aggConfig = agg_->config();
        ini::put(d, "rig", "timeoutms", static_cast<long>(aggConfig.timeoutMs));
        ini::put(d, "io", "missingticketwaitms", static_cast<long>(aggConfig.timeoutMs));
        ini::put(d, "rig", "stoponstall", aggConfig.stopOnStall);
    }

    // 运控 IO 点号：**必须进 ini**。档案 CSV 里没有 直振/流水线出料口 这两项，
    // 只靠档案的话用户改完一重启就回到默认值。
    {
        const IoMap& m = motionIo_;
        ini::put(d, "io", "danbu",         static_cast<long>(m.danbu));
        ini::put(d, "io", "fuwei",         static_cast<long>(m.fuwei));
        ini::put(d, "io", "jiting",        static_cast<long>(m.jiting));
        ini::put(d, "io", "lailiaoganying",static_cast<long>(m.lailiaoganying));
        ini::put(d, "io", "qidong",        static_cast<long>(m.qidong));
        ini::put(d, "io", "tingzhi",       static_cast<long>(m.tingzhi));
        // ⚠ 原来这里还存一项 `yanshitingzhi`（"延时停止"）—— **已删除**（2026-09-15）：
        //   它不是点号（母工程里那个键存的是延时停机秒数），代码里 0 处引用。
        //   延时停机秒数存的是 `io.stopdelaysec`（上面那行）。
        ini::put(d, "io", "chuliao",       static_cast<long>(m.chuliao));
        ini::put(d, "io", "hongdeng",      static_cast<long>(m.hongdeng));
        ini::put(d, "io", "huangdeng",     static_cast<long>(m.huangdeng));
        ini::put(d, "io", "jinliao",       static_cast<long>(m.jinliao));
        ini::put(d, "io", "lvdeng",        static_cast<long>(m.lvdeng));
        ini::put(d, "io", "zhendongpan",   static_cast<long>(m.zhendongpan));
        ini::put(d, "io", "zhizhen",       static_cast<long>(m.zhizhen));
        ini::put(d, "io", "chuliaokouliux",static_cast<long>(m.chuliaokouliux));
        // ★ 急停触发方式（高/低电平）—— 取决于**设备接线**，必须能存住，
        //   否则换台机器/重启就退回默认，而默认不一定对得上那台的接线。
        ini::put(d, "io", "emgmode", static_cast<long>(m.emgMode));
        // ★ 安全与监控三条（原来**一条都没存** —— MotionSafety 根本不是 Runtime 成员）。
        {
            const MotionSafety& sf = motionSafety_;
            const auto monitor = sequenceMonitor_.snapshot();
            ini::put(d, "safety", "stoponcamerasequence", monitor.cameraStopEnabled);
            ini::put(d, "safety", "stoponboardsequence", monitor.boardStopEnabled);
            ini::put(d, "safety", "idlealarm",     sf.idleAlarm ? 1L : 0L);
            ini::put(d, "safety", "idleminutes",   static_cast<long>(sf.idleAlarmMinutes));
            ini::put(d, "safety", "stoponpcdisc",  sf.stopOnPcDisconnect ? 1L : 0L);
            ini::put(d, "safety", "pcdiscms",      static_cast<long>(sf.pcDisconnectMs));
            ini::put(d, "safety", "stoponnomat",   sf.stopOnNoMaterial ? 1L : 0L);
            ini::put(d, "safety", "nomaterialsec", static_cast<long>(sf.noMaterialSec));
            // ★ 2026-09-22 第 4 条看护（光纤涨而吹料不涨 → 停机）
            ini::put(d, "safety", "stoponblowstuck", sf.stopOnBlowStuck ? 1L : 0L);
            ini::put(d, "safety", "blowstucksec",    static_cast<long>(sf.blowStuckSec));
            // ★★★ 2026-10-20：自停后自动重启（**这两行必须存** ——
            //   漏了的话现场"打勾 + 保存 + 应用 + 重开"会变回不勾，
            //   和 `stoponblowstuck` 之类一样是"改了不生效"的经典坑）。
            ini::put(d, "safety", "stoponblowstuckautorestart",
                     sf.stopOnBlowStuckAutoRestart ? 1L : 0L);
            ini::put(d, "safety", "blowstuckautorestartsec",
                     static_cast<long>(sf.blowStuckAutoRestartSec));
            // ★ 2026-10-20 判据②：欠账超限停机
            ini::put(d, "safety", "stoponblowshortfall",
                     sf.stopOnBlowShortfall ? 1L : 0L);
            ini::put(d, "safety", "blowshortfallpieces",
                     static_cast<long>(sf.blowShortfallPieces));
            // 不连续物料过滤（原来**根本没存** —— 只在页面草稿里，重开就回默认）
            ini::put(d, "safety", "piecekeepon",  motionPieceKeepOn_ ? 1L : 0L);
            ini::put(d, "safety", "piecekeeplen", motionPieceKeepLen_);
        }
        ini::put(d, "io", "stopdelaysec",   static_cast<long>(motionStopDelaySec_));
        ini::put(d, "io", "clearbeforestart", motionClearBeforeStart());
        // ★★ 2026-09-21 吹气模式 A/B + 相机结果延时计数（跟产品走；缺了就用默认 A/100ms）
        ini::put(d, "io", "blowmode",          static_cast<long>(motionBlowMode_));
        ini::put(d, "io", "camresultdelayms",  motionCamResultDelayMs_, 1);
        ini::put(d, "io", "boardslots",     static_cast<long>(motionBoardSlots_));
        ini::put(d, "io", "triggercams",    static_cast<long>(motionTriggerCameras_));
        ini::put(d, "io", "blowports",      static_cast<long>(motionBlowPorts_));
        // 卡型号（母工程 lineEdit_banka_leixing）。少了这一行的话，
        // 运控页填的"卡类型"每次重开都回到 2 —— 正是用户最烦的"改了保存又变回去"。
        ini::put(d, "io", "stationtype",    static_cast<long>(motionStationType_));
    }

    // 轴参数（母工程是散在下发流程里的，我们这边整组存）
    {
        const AxisParams& a = motionAxis_;
        ini::put(d, "axis", "index",       static_cast<long>(a.axisIndex));
        ini::put(d, "axis", "station",     static_cast<long>(a.stationIndex));
        ini::put(d, "axis", "stopcurve",   static_cast<long>(a.stopCurve));
        ini::put(d, "axis", "posmode",     static_cast<long>(a.posMode));
        ini::put(d, "axis", "initspeed",   a.initSpeed, 4);
        ini::put(d, "axis", "runspeed",    a.runSpeed,  4);
        ini::put(d, "axis", "accel",       a.accel,     4);
        ini::put(d, "axis", "jerk",        a.jerk,      4);
        ini::put(d, "axis", "endspeed",    a.endSpeed,  4);
        ini::put(d, "axis", "dir",         static_cast<long>(a.motionDir));
        ini::put(d, "axis", "maxsizepos",  static_cast<long>(a.maxSizePos));
        ini::put(d, "axis", "minsizepos",  static_cast<long>(a.minSizePos));
        ini::put(d, "axis", "mindistpos",  static_cast<long>(a.minDistPos));
        ini::put(d, "axis", "mintimegap",  static_cast<long>(a.minTimeGapMs));
        ini::put(d, "axis", "inputfilter", static_cast<long>(a.inputFilter));
    }

    // 拍照脉冲点（20 槽位）—— ★★★ **全部存**（2026-09-15 修）。
    //
    //   原来这里是：
    //       if (!pt.enabled) continue;          // ← 只存"启用"的那些
    //   理由写的是"省得配置文件里塞 20 段大半是空的"。**那是个错得离谱的取舍**：
    //     · `CameraPoint::enabled` 默认 **false**；
    //     · `fillDefaultMotionPoints()` 只把**前 4 个**（相机 1~4）置 true；
    //   → 于是用户改**第 5 个之后的槽位**（相机 5~8 / OK / NG / **吹料口 3~12**）
    //     **一个字都不会写进 xml**，而界面上照常显示他改的值 ——
    //     **下次开软件又变回默认**，而且**哪边都不报错**。
    //
    //   用户 2026-09-15 报的就是这个：
    //     「我修改某个相机的位置，**或吹料**，改了保存或应用都试过，
    //       **打开软件又是原来的**」
    //
    //   → **正确性优先**：20 段 × 7 个字段 ≈ 3~4 KB，不值得为这点体积丢用户的数据。
    for (int i = 0; i < kMaxCameraSlots; ++i)
    {
        const CameraPoint& pt = motionPoints_[i];
        char sec[32];
        std::snprintf(sec, sizeof(sec), "point%d", i + 1);
        // ⚠ 这里必须写**真实的 pt.enabled**。
        //   原来是写死的 `true` —— 那时只存启用的槽位，写 true 碰巧是对的；
        //   2026-09-15 改成"全存"之后，写死 true 会把**没打勾的槽位也变成启用** ✗
        //   （存一次再打开，8 个没启用的槽位全被勾上了）。
        ini::put(d, sec, "enabled",  pt.enabled);
        ini::put(d, sec, "position", static_cast<long>(pt.position));
        ini::put(d, sec, "dir",      static_cast<long>(pt.motionDir));
        ini::put(d, sec, "mode",     static_cast<long>(pt.actionMode));
        ini::put(d, sec, "io",       static_cast<long>(pt.actionIO));
        ini::put(d, sec, "delay",    pt.delayMs, 3);
        ini::put(d, sec, "trigcnt",  static_cast<long>(pt.triggerCount));
    }

    for (size_t i = 0; i < camCfgs_.size(); ++i)
    {
        const CameraConfig& c = camCfgs_[i];
        const std::string s = camSec(static_cast<int>(i));
        ini::put(d, s, "name", c.name);
        ini::put(d, s, "vendor", c.vendor);
        ini::put(d, s, "serial", c.serial);
        ini::put(d, s, "hasoutput", c.hasOutput);
        ini::put(d, s, "width", static_cast<long>(c.width));
        ini::put(d, s, "height", static_cast<long>(c.height));
        ini::put(d, s, "triggerenabled", c.triggerEnabled);
        ini::put(d, s, "softwaretrigger", c.softwareTrigger);
        ini::put(d, s, "triggerline", static_cast<long>(c.triggerLine));
        ini::put(d, s, "triggerinputtype", static_cast<long>(c.triggerInputType));
        ini::put(d, s, "framespertrigger", static_cast<long>(c.framesPerTrigger));
        ini::put(d, s, "autoexposure", c.autoExposure);
        ini::put(d, s, "exposureus", c.exposureUs, 1);
        ini::put(d, s, "analoggain", static_cast<double>(c.analogGain), 2);
        ini::put(d, s, "awboperation", static_cast<long>(c.awbOperation));
        ini::put(d, s, "framerate", c.frameRate, 2);
        ini::put(d, s, "testpulsepos", static_cast<long>(c.testPulsePos));
        // 图像变换（旋转/镜像）。★ 固定键表：这里漏一个键 = 重启后**静默丢失**。
        ini::put(d, s, "rotation", static_cast<long>(c.imageXform.rotation));
        ini::put(d, s, "mirrorh", c.imageXform.mirrorH);
        ini::put(d, s, "mirrorv", c.imageXform.mirrorV);
        ini::put(d, s, "saveoriginal", c.saveOriginal);
        ini::put(d, s, "saveok", c.saveOk);
        ini::put(d, s, "saveng", c.saveNg);
    }

    for (size_t i = 0; i < algos_.size(); ++i)
    {
        const AlgorithmConfig& a = algos_[i];
        const std::string s = algoSec(static_cast<int>(i));
        ini::put(d, s, "enabled", a.enabled);
        ini::put(d, s, "modelpath", a.modelPath);
        ini::put(d, s, "backend", static_cast<long>(a.backend));
        ini::put(d, s, "inputsize", static_cast<long>(a.inputSize));
        // 实际出图尺寸（现场填，**预热**要用 —— 见 AlgorithmConfig::frameW）
        ini::put(d, s, "framew", static_cast<long>(a.frameW));
        ini::put(d, s, "frameh", static_cast<long>(a.frameH));
        ini::put(d, s, "modelunloaded", a.modelUnloaded);
        // ROI 底图：只记**文件名 + 尺寸**，像素本身是旁边的 PNG
        ini::put(d, s, "baseref", a.baseImageRef);
        ini::put(d, s, "basew", static_cast<long>(a.baseImageW));
        ini::put(d, s, "baseh", static_cast<long>(a.baseImageH));
        ini::put(d, s, "confthreshold", static_cast<double>(a.confThreshold), 3);
        ini::put(d, s, "nmsthreshold", static_cast<double>(a.nmsThreshold), 3);
        ini::put(d, s, "maxdetections", static_cast<long>(a.maxDetections));

        // 类别规则：每条一行 key=ruleN
        //   "id|名字|启用|minConf|maxConf|minW|maxW|minH|maxH|minArea|maxArea"
        //
        // ★★ 末尾的 minArea/maxArea 是**补上的**。原来只有 9 段，而这两项
        //    **确实参与判定**（inspection_rules.cpp 里按面积筛框）——
        //    于是用户在界面上设的面积阈值**重启就静默回到默认**，
        //    判定跟着悄悄变了，没有任何提示。这是本轮审计查出的最危险的一条。
        //    读侧同时兼容老的 9 段格式（见 loadConfig）。
        for (size_t k = 0; k < a.classRules.size(); ++k)
        {
            const ClassFilterRule& r = a.classRules[k];
            // ★ 末尾又补了两段（第 12、13 段）：`okClass` 与 `usePhysicalScale` 三件套。
            //   同一个坑第三次了：`okClass`（2026-09-14 新增）参与判定，
            //   **不写盘就是"设了重启就没了"** —— 上次漏 minArea/maxArea 就是这么坏的。
            //   ⚠ 读侧必须继续兼容老格式（9 段 / 11 段），见 loadConfig。
            char buf[640];
            std::snprintf(buf, sizeof(buf),
                          "%d|%s|%d|%.4f|%.4f|%.2f|%.2f|%.2f|%.2f|%.2f|%.2f|%d|%d|%.4f|%.4f",
                          r.classId, r.className.c_str(), r.enabled ? 1 : 0,
                          r.minConfidence, r.maxConfidence,
                          r.minWidth, r.maxWidth, r.minHeight, r.maxHeight,
                          r.minArea, r.maxArea,
                          r.okClass ? 1 : 0, r.usePhysicalScale ? 1 : 0,
                          r.scaleWidth, r.scaleHeight);
            ini::put(d, s, "classrule" + std::to_string(k), buf);
        }
        ini::put(d, s, "classrulecount", static_cast<long>(a.classRules.size()));

        // ROI：每条一行 "ruleId|名字|x|y|w|h|启用|ng列表|ok列表|ngMode|okMode|policy|ngPriority"
        for (size_t k = 0; k < a.rois.size(); ++k)
        {
            const RoiRule& r = a.rois[k];
            char buf[1024];
            std::snprintf(buf, sizeof(buf), "%s|%s|%d|%d|%d|%d|%d|%s|%s|%d|%d|%d|%d",
                          r.ruleId.c_str(), r.name.c_str(),
                          r.region.x, r.region.y, r.region.width, r.region.height,
                          r.enabled ? 1 : 0,
                          joinClassRefs(r.ngClasses).c_str(),
                          joinClassRefs(r.okClasses).c_str(),
                          static_cast<int>(r.ngMatchMode), static_cast<int>(r.okMatchMode),
                          static_cast<int>(r.noObjectPolicy), r.ngPriority ? 1 : 0);
            ini::put(d, s, "roi" + std::to_string(k), buf);
        }
        ini::put(d, s, "roicount", static_cast<long>(a.rois.size()));
    }

    // 按页过滤：只要非全量，就把不属于这一页的段丢掉
    if (parts != CfgAll)
    {
        for (auto it = d.begin(); it != d.end();)
        {
            if ((configPartOf(it->first) & parts) == 0)
                it = d.erase(it);
            else
                ++it;
        }
    }
    return ini::save(path, d);
}

bool Runtime::loadConfig(const std::string& path, int parts)
{
    ini::Document d;
    if (!ini::load(path, d))
        return false;   // 没有配置文件不是错误，用兜底值

    // 按页过滤：只认这一页相关的段，其余段当不存在（读的时候用默认值）。
    // 这样"算法.xml 里混进了一段 io"之类的脏数据不会影响到别的页。
    if (parts != CfgAll)
    {
        for (auto it = d.begin(); it != d.end();)
        {
            if ((configPartOf(it->first) & parts) == 0)
                it = d.erase(it);
            else
                ++it;
        }
    }

    // ★★ 只有**相机那一份**（带 [rig] 的）才定义台数、重建数组。
    //    算法/运控那两份是**叠加**上去的 —— 它们不含 [rig]，
    //    若也按默认台数重建数组，就会把刚读进来的相机配置整个冲掉。
    //
    //    2026-09-12 实测踩到：启动时连着读三份（camera/algorithm/motion），
    //    读 algorithm.xml 时 cameracount 读不到 → 退回默认台数 →
    //    camCfgs_ 被重置成默认值 → 用户改的相机名/台数**当场被冲掉**，
    //    现象就是"刚才能保存，现在又保存不了"。
    const bool definesRig = (parts & CfgCamera) != 0;

    long n = 0;
    bool wasRunning = false;
    if (definesRig)
    {
        n = ini::getLong(d, "rig", "cameracount", kDefaultCameraCount);
        if (n < 1) n = 1;
        if (n > kMaxCameras) n = kMaxCameras;

        wasRunning = running();
        if (wasRunning)
            stopRun();

        // 先把数组铺成 n 份（用兜底默认值），再逐台覆盖成文件里的值
        inject_.assign(static_cast<size_t>(n), SyntheticOptions{});
        algoDelayUs_.assign(static_cast<size_t>(n), 0);
        frameCap_.assign(static_cast<size_t>(n), 32);
        resultCap_.assign(static_cast<size_t>(n), 300);
        camCfgs_.assign(static_cast<size_t>(n), CameraConfig{});
        algos_.clear();
        outputs_.assign(static_cast<size_t>(n), false);

        for (long i = 0; i < n; ++i)
        {
            camCfgs_[static_cast<size_t>(i)] = makeDefaultCameraConfig(static_cast<int>(i));
            algos_.push_back(makeDefaultAlgorithm(static_cast<int>(i)));
        }
    }
    else
    {
        // 叠加路径：**不动**台数与数组，只把文件里有的值盖上去。
        // 各段读的时候用"当前值"当默认值，所以缺的项保持原样。
        //
        // ★★ 数组是空的就**直接返回** —— 没有相机可叠加。
        //   2026-09-12 实测的崩溃：产品目录里只有 algorithm.xml 没有 camera.xml
        //   （用户在算法页单独点过「保存参数」就会这样），于是
        //   camCfgs_ 是空的，而下面的循环会把 n 当成 1 去 camCfgs_[0] / outputs_[0]
        //   —— **空 vector 越界写**，启动即崩。
        if (camCfgs_.empty())
            return true;

        n = static_cast<long>(camCfgs_.size());
        while (algos_.size() < static_cast<size_t>(n))
            algos_.push_back(makeDefaultAlgorithm(static_cast<int>(algos_.size())));
    }

    stationSpacingUs_   = static_cast<uint64_t>(ini::getLong(d, "rig", "stationspacingus",
                                                              static_cast<long>(stationSpacingUs_)));
    // 缺这个键时默认**真机相机**（见 runtime.h 里 useRealCameras_ 的说明）。
    // 只有显式存了 userealcams=0 才用合成台架。
    useRealCameras_     = ini::getBool(d, "rig", "userealcams", true);
    if (definesRig)
    {
        std::lock_guard<std::mutex> lock(imageSaveMtx_);
        imageSaveRoot_ = ini::getStr(d, "rig", "imagesaveroot", imageSaveRoot_);
    }

    // 运控 IO 点号（缺项保持默认值）。存过就以后者为准 —— 这是用户在页面上改过的。
    motionIo_.danbu          = static_cast<int>(ini::getLong(d, "io", "danbu",          motionIo_.danbu));
    motionIo_.fuwei          = static_cast<int>(ini::getLong(d, "io", "fuwei",          motionIo_.fuwei));
    motionIo_.jiting         = static_cast<int>(ini::getLong(d, "io", "jiting",         motionIo_.jiting));
    motionIo_.lailiaoganying = static_cast<int>(ini::getLong(d, "io", "lailiaoganying", motionIo_.lailiaoganying));
    motionIo_.qidong         = static_cast<int>(ini::getLong(d, "io", "qidong",         motionIo_.qidong));
    motionIo_.tingzhi        = static_cast<int>(ini::getLong(d, "io", "tingzhi",        motionIo_.tingzhi));
    // （原来这里读回 `yanshitingzhi` —— 已删除，见保存那处的说明）
    motionIo_.chuliao        = static_cast<int>(ini::getLong(d, "io", "chuliao",        motionIo_.chuliao));
    motionIo_.hongdeng       = static_cast<int>(ini::getLong(d, "io", "hongdeng",       motionIo_.hongdeng));
    motionIo_.huangdeng      = static_cast<int>(ini::getLong(d, "io", "huangdeng",      motionIo_.huangdeng));
    motionIo_.jinliao        = static_cast<int>(ini::getLong(d, "io", "jinliao",        motionIo_.jinliao));
    motionIo_.lvdeng         = static_cast<int>(ini::getLong(d, "io", "lvdeng",         motionIo_.lvdeng));
    motionIo_.zhendongpan    = static_cast<int>(ini::getLong(d, "io", "zhendongpan",    motionIo_.zhendongpan));
    motionIo_.zhizhen        = static_cast<int>(ini::getLong(d, "io", "zhizhen",        motionIo_.zhizhen));
    motionIo_.chuliaokouliux = static_cast<int>(ini::getLong(d, "io", "chuliaokouliux", motionIo_.chuliaokouliux));
    // 老配置没有这一段 → 保留默认 1（低电平立即停），与母工程 a_move_car.cpp:2358 一致。
    motionIo_.emgMode        = static_cast<int>(ini::getLong(d, "io", "emgmode", motionIo_.emgMode));
    // ⚠ 这里直接写成员（不走 setter）—— 但**要留一行**：如果配置文件里读回来的是旧值，
    //   那就是"改完又被配置覆盖回去"的那条路（2026-09-15 查延时停机用）。
    {
        const long v = ini::getLong(d, "io", "stopdelaysec", 15);
        if (static_cast<int>(v) != motionStopDelaySec_)
        {
            char buf[192];
            std::snprintf(buf, sizeof(buf),
                          "[运控] ★读配置：延时停机 %d 秒 → %d 秒（motion.xml 里的值）",
                          motionStopDelaySec_, static_cast<int>(v));
            coreLog(buf);
        }
        motionStopDelaySec_ = static_cast<int>(v);
    }
    motionBoardSlots_        = static_cast<int>(ini::getLong(d, "io", "boardslots",  12));
    if ((parts & CfgMotion) != 0)
    {
        // 本机监控不属于板卡安全结构；旧产品缺字段默认关闭，不继承上一产品。
        setCameraSequenceStop(ini::getBool(d, "safety", "stoponcamerasequence", false));
        setBoardSequenceStop(ini::getBool(d, "safety", "stoponboardsequence", false));
        setMotionClearBeforeStart(ini::getBool(d, "io", "clearbeforestart",
                                              kDefaultMotionClearBeforeStart));
    }
    // ★★ 2026-09-21 吹气模式 A/B + 相机结果延时计数。
    //   ⚠ 老配置没有这两项 ⇒ 保持默认（A / 100ms），**不猜**成 B ——
    //     模式 B 会放弃我们那套"有效票"口径（缺台按 Miss 判），不能悄悄切过去。
    {
        // ⚠ 默认值写**字面量**（不是"当前内存里的值"）：这样"xml 里没有这两项"
        //   ⇔ 一定是 A / 100ms，与"这个进程里之前被谁改过"无关（老配置的口径唯一）。
        const long   bm = ini::getLong(d, "io", "blowmode", 0);
        motionBlowMode_ = (bm == 1) ? 1 : 0;
        // ⚠ 这一项只是界面上那个"一键统一"框的回显值；**真正生效的是每台相机点位表里的
        //   「结果延时」**（见 setMotionCamResultDelayMs）。所以载入点位之后用**相机1**的值
        //   把它对齐（否则框里显示 100、实际发下去的是点位表里的 1.0 —— 现场核对不了）。
        // ⚠ 这里读出来的只是"上次界面里填过的值"，**不是生效值** ——
        //   生效值在点位表（下面 point 段读完之后会对齐，见那里的说明）。
        const double cd = ini::getDouble(d, "io", "camresultdelayms", 100.0);
        motionCamResultDelayMs_ = (cd < 0.0) ? 0.0 : cd;
        char buf[176];
        std::snprintf(buf, sizeof(buf),
                      "[运控] 读配置：吹气模式 = %s，相机结果延时计数 = %.1f ms",
                      motionBlowMode_ == 1 ? "B（板卡自动综合）" : "A（我们综合）",
                      motionCamResultDelayMs_);
        coreLog(buf);
    }
    motionTriggerCameras_    = static_cast<int>(ini::getLong(d, "io", "triggercams", 8));
    motionBlowPorts_         = static_cast<int>(ini::getLong(d, "io", "blowports",   2));
    // 安全与监控三条（老配置没有这一段 → 保持结构体里的默认值）
    motionSafety_.idleAlarm          = ini::getBool(d, "safety", "idlealarm",    motionSafety_.idleAlarm);
    motionSafety_.idleAlarmMinutes   = static_cast<int>(ini::getLong(d, "safety", "idleminutes",   motionSafety_.idleAlarmMinutes));
    motionSafety_.stopOnPcDisconnect = ini::getBool(d, "safety", "stoponpcdisc", motionSafety_.stopOnPcDisconnect);
    motionSafety_.pcDisconnectMs     = static_cast<int>(ini::getLong(d, "safety", "pcdiscms",      motionSafety_.pcDisconnectMs));
    motionSafety_.stopOnNoMaterial   = ini::getBool(d, "safety", "stoponnomat",  motionSafety_.stopOnNoMaterial);
        motionSafety_.noMaterialSec      = static_cast<int>(ini::getLong(d, "safety", "nomaterialsec", motionSafety_.noMaterialSec));
        motionSafety_.stopOnBlowStuck    = ini::getBool(d, "safety", "stoponblowstuck", motionSafety_.stopOnBlowStuck);
        motionSafety_.blowStuckSec       = static_cast<int>(ini::getLong(d, "safety", "blowstucksec", motionSafety_.blowStuckSec));
    // ★★★ 2026-10-20：自停后自动重启（老配置没有这两个键 ⇒ 保持结构体默认：不勾 / 2 秒）
    motionSafety_.stopOnBlowStuckAutoRestart =
        ini::getBool(d, "safety", "stoponblowstuckautorestart",
                     motionSafety_.stopOnBlowStuckAutoRestart);
    motionSafety_.blowStuckAutoRestartSec =
        static_cast<int>(ini::getLong(d, "safety", "blowstuckautorestartsec",
                                      motionSafety_.blowStuckAutoRestartSec));
    // ★ 2026-10-20 判据②：欠账超限停机（老配置没有 ⇒ 保持默认：不勾 / 30 颗）
    motionSafety_.stopOnBlowShortfall =
        ini::getBool(d, "safety", "stoponblowshortfall",
                     motionSafety_.stopOnBlowShortfall);
    motionSafety_.blowShortfallPieces =
        static_cast<int>(ini::getLong(d, "safety", "blowshortfallpieces",
                                      motionSafety_.blowShortfallPieces));
    motionPieceKeepOn_  = ini::getBool(d, "safety", "piecekeepon",  motionPieceKeepOn_);
    motionPieceKeepLen_ = ini::getLong(d, "safety", "piecekeeplen", motionPieceKeepLen_);
    motionStationType_       = static_cast<int>(ini::getLong(d, "io", "stationtype", 2));

    // 轴参数
    motionAxis_.axisIndex    = static_cast<int>(ini::getLong(d, "axis", "index", 0));
    motionAxis_.stationIndex = static_cast<int>(ini::getLong(d, "axis", "station", 0));
    motionAxis_.stopCurve    = static_cast<int>(ini::getLong(d, "axis", "stopcurve", 0));
    motionAxis_.posMode      = static_cast<int>(ini::getLong(d, "axis", "posmode", 0));
    motionAxis_.initSpeed    = ini::getDouble(d, "axis", "initspeed", motionAxis_.initSpeed);
    motionAxis_.runSpeed     = ini::getDouble(d, "axis", "runspeed",  motionAxis_.runSpeed);
    motionAxis_.accel        = ini::getDouble(d, "axis", "accel",     motionAxis_.accel);
    motionAxis_.jerk         = ini::getDouble(d, "axis", "jerk",      motionAxis_.jerk);
    motionAxis_.endSpeed     = ini::getDouble(d, "axis", "endspeed",  motionAxis_.endSpeed);
    motionAxis_.motionDir    = static_cast<int>(ini::getLong(d, "axis", "dir", 0));
    motionAxis_.maxSizePos   = static_cast<long>(ini::getLong(d, "axis", "maxsizepos", 0));
    motionAxis_.minSizePos   = static_cast<long>(ini::getLong(d, "axis", "minsizepos", 0));
    motionAxis_.minDistPos   = static_cast<long>(ini::getLong(d, "axis", "mindistpos", 0));
    motionAxis_.minTimeGapMs = static_cast<int>(ini::getLong(d, "axis", "mintimegap", 0));
    motionAxis_.inputFilter  = static_cast<int>(ini::getLong(d, "axis", "inputfilter", 0));

    // 拍照脉冲点
    for (int i = 0; i < kMaxCameraSlots; ++i)
    {
        char sec[32];
        std::snprintf(sec, sizeof(sec), "point%d", i + 1);
        CameraPoint& pt = motionPoints_[i];
        pt.enabled    = ini::getBool(d, sec, "enabled", false);
        pt.position   = static_cast<long>(ini::getLong(d, sec, "position", pt.position));
        pt.motionDir  = static_cast<unsigned short>(ini::getLong(d, sec, "dir", 0));
        pt.actionMode = static_cast<unsigned short>(ini::getLong(d, sec, "mode", 0));
        pt.actionIO   = static_cast<unsigned short>(ini::getLong(d, sec, "io", 0));
        pt.delayMs    = ini::getDouble(d, sec, "delay", pt.delayMs);
        pt.triggerCount = static_cast<unsigned short>(ini::getLong(d, sec, "trigcnt", 0));
    }
    // ★★ 2026-09-21：把界面上那个"一键统一"框对齐到**真正生效**的值（相机1 的结果延时）。
    //   ⚠ 必须放**点位之后**：点位是从 xml 读的，读之前那格还是旧的内存值。
    //   否则会出现"框里显示 100、板卡收到点位表里的 1.0"，现场没法核对（实测踩过）。
    motionCamResultDelayMs_ = motionPoints_[0].delayMs;

    for (long i = 0; i < n; ++i)
    {
        const std::string s = camSec(static_cast<int>(i));
        CameraConfig& c = camCfgs_[static_cast<size_t>(i)];
        c.name            = ini::getStr(d, s, "name", c.name);
        c.vendor          = ini::getStr(d, s, "vendor", c.vendor);
        c.serial          = ini::getStr(d, s, "serial", c.serial);
        // ★★ 默认值必须用**当前值**，不能写死 false。
        //   叠加路径（读 algorithm.xml / motion.xml）时文件里没有 camN 段，
        //   写死 false 就会把这个字段清掉；紧跟着的 `outputs_[i] = c.hasOutput`
        //   再把"哪一台带输出"一起清空 —— 用户看到的就是
        //   「打勾最后一个相机是带输出，保存后重开又不打勾了」。
        //   （同循环里其它字段都写的是 c.xxx，只有这一处漏了。）
        c.hasOutput       = ini::getBool(d, s, "hasoutput", c.hasOutput);
        c.width           = static_cast<int>(ini::getLong(d, s, "width", c.width));
        c.height          = static_cast<int>(ini::getLong(d, s, "height", c.height));
        c.triggerEnabled  = ini::getBool(d, s, "triggerenabled", c.triggerEnabled);
        c.softwareTrigger = ini::getBool(d, s, "softwaretrigger", c.softwareTrigger);
        c.triggerLine     = static_cast<int>(ini::getLong(d, s, "triggerline", c.triggerLine));
        c.triggerInputType = static_cast<int>(ini::getLong(d, s, "triggerinputtype", c.triggerInputType));
        c.framesPerTrigger = static_cast<int>(ini::getLong(d, s, "framespertrigger", c.framesPerTrigger));
        c.autoExposure    = ini::getBool(d, s, "autoexposure", c.autoExposure);
        c.exposureUs      = ini::getDouble(d, s, "exposureus", c.exposureUs);
        c.analogGain      = static_cast<float>(ini::getDouble(d, s, "analoggain", c.analogGain));
        c.awbOperation    = static_cast<int>(ini::getLong(d, s, "awboperation", c.awbOperation));
        c.frameRate       = ini::getDouble(d, s, "framerate", c.frameRate);
        c.testPulsePos    = static_cast<int>(ini::getLong(d, s, "testpulsepos", c.testPulsePos));
        // 图像变换。★ 默认值一律写 **c.xxx**（当前值），不能写死 ——
        //   叠加路径（只读 algorithm.xml / motion.xml）时文件里没有 camN 段，
        //   写死就会把已经读到的值清掉。同 `hasoutput` 那处的教训。
        c.imageXform.rotation = static_cast<int>(ini::getLong(d, s, "rotation", c.imageXform.rotation));
        c.imageXform.mirrorH  = ini::getBool(d, s, "mirrorh", c.imageXform.mirrorH);
        c.imageXform.mirrorV  = ini::getBool(d, s, "mirrorv", c.imageXform.mirrorV);
        c.saveOriginal        = ini::getBool(d, s, "saveoriginal", c.saveOriginal);
        c.saveOk               = ini::getBool(d, s, "saveok", c.saveOk);
        c.saveNg               = ini::getBool(d, s, "saveng", c.saveNg);
        c.imageXform.normalize();   // 配置里可能是个脏角度
        outputs_[static_cast<size_t>(i)] = c.hasOutput;

        const std::string as = algoSec(static_cast<int>(i));
        AlgorithmConfig& a = algos_[static_cast<size_t>(i)];
        a.enabled       = ini::getBool(d, as, "enabled", a.enabled);
        a.modelPath     = ini::getStr(d, as, "modelpath", a.modelPath);
        a.backend       = static_cast<int>(ini::getLong(d, as, "backend", a.backend));
        a.inputSize     = static_cast<int>(ini::getLong(d, as, "inputsize", a.inputSize));
        // 默认值写**当前值**（叠加路径下写死会把它清掉，同 hasoutput 那处的教训）
        a.frameW        = static_cast<int>(ini::getLong(d, as, "framew", a.frameW));
        a.frameH        = static_cast<int>(ini::getLong(d, as, "frameh", a.frameH));
        // 默认值写**当前值**（叠加路径下写死会把它清掉，见 hasoutput 那处的教训）
        a.modelUnloaded = ini::getBool(d, as, "modelunloaded", a.modelUnloaded);
        a.baseImageRef  = ini::getStr(d, as, "baseref", a.baseImageRef);
        a.baseImageW    = static_cast<int>(ini::getLong(d, as, "basew", a.baseImageW));
        a.baseImageH    = static_cast<int>(ini::getLong(d, as, "baseh", a.baseImageH));
        a.confThreshold = static_cast<float>(ini::getDouble(d, as, "confthreshold", a.confThreshold));
        a.nmsThreshold  = static_cast<float>(ini::getDouble(d, as, "nmsthreshold", a.nmsThreshold));
        a.maxDetections = static_cast<int>(ini::getLong(d, as, "maxdetections", a.maxDetections));

        const long crc = ini::getLong(d, as, "classrulecount", -1);
        if (crc >= 0)
        {
            a.classRules.clear();
            for (long k = 0; k < crc; ++k)
            {
                const std::string v = ini::getStr(d, as, "classrule" + std::to_string(k));
                if (v.empty()) continue;
                // "id|名字|启用|minConf|maxConf|minW|maxW|minH|maxH[|minArea|maxArea]"
                //   末尾两段是后加的：老配置文件只有 9 段，读到就用默认值 ——
                //   **必须容忍**，否则老配置一升级就读不出来了。
                std::vector<std::string> p;
                size_t b = 0;
                while (b <= v.size())
                {
                    const size_t c2 = v.find('|', b);
                    p.push_back(v.substr(b, (c2 == std::string::npos) ? std::string::npos : c2 - b));
                    if (c2 == std::string::npos) break;
                    b = c2 + 1;
                }
                if (p.size() < 9) continue;
                ClassFilterRule r;
                r.classId       = static_cast<int>(std::strtol(p[0].c_str(), nullptr, 10));
                r.className     = p[1];
                r.enabled       = std::strtol(p[2].c_str(), nullptr, 10) != 0;
                r.minConfidence = static_cast<float>(std::strtod(p[3].c_str(), nullptr));
                r.maxConfidence = static_cast<float>(std::strtod(p[4].c_str(), nullptr));
                r.minWidth      = static_cast<float>(std::strtod(p[5].c_str(), nullptr));
                r.maxWidth      = static_cast<float>(std::strtod(p[6].c_str(), nullptr));
                r.minHeight     = static_cast<float>(std::strtod(p[7].c_str(), nullptr));
                r.maxHeight     = static_cast<float>(std::strtod(p[8].c_str(), nullptr));
                // 面积阈值：老格式（9 段）没有 → 保留字段默认值，不要动
                if (p.size() >= 11)
                {
                    r.minArea = static_cast<float>(std::strtod(p[9].c_str(), nullptr));
                    r.maxArea = static_cast<float>(std::strtod(p[10].c_str(), nullptr));
                }
                // 「OK 类」/物理尺寸三件套：9 段与 11 段的老配置都没有 →
                // 保留默认值（okClass 默认 false = 缺陷类，方向安全）。
                if (p.size() >= 12)
                    r.okClass = std::strtol(p[11].c_str(), nullptr, 10) != 0;
                if (p.size() >= 15)
                {
                    r.usePhysicalScale = std::strtol(p[12].c_str(), nullptr, 10) != 0;
                    r.scaleWidth       = static_cast<float>(std::strtod(p[13].c_str(), nullptr));
                    r.scaleHeight      = static_cast<float>(std::strtod(p[14].c_str(), nullptr));
                }
                a.classRules.push_back(r);
            }
        }

        const long rc = ini::getLong(d, as, "roicount", -1);
        if (rc >= 0)
        {
            a.rois.clear();
            for (long k = 0; k < rc; ++k)
            {
                const std::string v = ini::getStr(d, as, "roi" + std::to_string(k));
                if (v.empty()) continue;
                std::vector<std::string> p;
                size_t b = 0;
                while (b <= v.size())
                {
                    const size_t c2 = v.find('|', b);
                    p.push_back(v.substr(b, (c2 == std::string::npos) ? std::string::npos : c2 - b));
                    if (c2 == std::string::npos) break;
                    b = c2 + 1;
                }
                if (p.size() < 13) continue;
                RoiRule r;
                r.ruleId      = p[0];
                r.name        = p[1];
                r.region.x    = static_cast<int>(std::strtol(p[2].c_str(), nullptr, 10));
                r.region.y    = static_cast<int>(std::strtol(p[3].c_str(), nullptr, 10));
                r.region.width  = static_cast<int>(std::strtol(p[4].c_str(), nullptr, 10));
                r.region.height = static_cast<int>(std::strtol(p[5].c_str(), nullptr, 10));
                r.enabled     = std::strtol(p[6].c_str(), nullptr, 10) != 0;
                r.ngClasses   = splitClassRefs(p[7]);
                r.okClasses   = splitClassRefs(p[8]);
                r.ngMatchMode = static_cast<MatchMode>(std::strtol(p[9].c_str(), nullptr, 10));
                r.okMatchMode = static_cast<MatchMode>(std::strtol(p[10].c_str(), nullptr, 10));
                r.noObjectPolicy = static_cast<NoObjectPolicy>(std::strtol(p[11].c_str(), nullptr, 10));
                r.ngPriority  = std::strtol(p[12].c_str(), nullptr, 10) != 0;
                a.rois.push_back(r);
            }
        }
    }

    focused_ = 0;

    // ★★ 只有**相机那一份**才 rebuild。
    //   `rebuild()` 是"拆掉相机+流水线+聚合器重新造一遍" —— 真机模式下
    //   它会把**全部相机重新打开一次**（实测 4 台约 5 秒）。
    //
    //   2026-09-12 实测踩到：启动时连着读三份，而这一句原来**没有守卫**，
    //   于是相机被打开三次 → 开机白等 15 秒（日志里 "后台/读配置+开相机 16129 ms"）。
    //
    //   叠加路径不重建，但算法配置变了要**推给已在跑的流水线**，
    //   否则界面里改的阈值/过滤/ROI 不会生效（流水线是 rebuild 时才拿配置的）。
    if (definesRig)
    {
        rebuild();
    }
    else
    {
        for (size_t i = 0; i < pipes_.size() && i < algos_.size(); ++i)
            if (pipes_[i])
                pipes_[i]->setAlgorithmConfig(algos_[static_cast<size_t>(i)]);
    }

    if (agg_ && definesRig)
    {
        setAggregatorTimeoutMs(static_cast<int>(ini::getLong(
            d, "rig", "timeoutms", Aggregator::kDefaultTimeoutMs)));
        agg_->setStopOnStall(ini::getBool(d, "rig", "stoponstall", true));
    }
    if ((parts & CfgMotion) != 0)
    {
        setAggregatorTimeoutMs(static_cast<int>(ini::getLong(
            d, "io", "missingticketwaitms", aggregatorTimeoutMs())));
    }

    // 只有"重建数组"那条路径才停过链路，也只有它需要重新起来。
    // 叠加路径没停过，自然也不用 startRun（否则会把正在跑的链路重启一遍）。
    if (definesRig && wasRunning)
        startRun();
    return true;
}

void Runtime::setStationSpacingUs(uint64_t us)
{
    if (us == stationSpacingUs_)
        return;
    const bool wasRunning = running();
    if (wasRunning)
        stopRun();
    stationSpacingUs_ = us;
    rebuild();
    if (wasRunning)
        startRun();
}

void Runtime::setQueueCapacity(int cameraIndex, size_t frameCap, size_t resultCap)
{
    if (frameCap_.empty())
        return;

    const bool wasRunning = running();
    if (wasRunning)
        stopRun();

    for (size_t i = 0; i < frameCap_.size(); ++i)
    {
        if (cameraIndex >= 0 && static_cast<int>(i) != cameraIndex)
            continue;
        frameCap_[i]  = frameCap;
        resultCap_[i] = resultCap;
    }

    rebuild();
    if (wasRunning)
        startRun();
}

void Runtime::setLeasePool(int cameraIndex, int size)
{
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(inject_.size()))
        return;
    const bool wasRunning = running();
    if (wasRunning)
        stopRun();
    inject_[static_cast<size_t>(cameraIndex)].leasePoolSize = size;
    rebuild();
    if (wasRunning)
        startRun();
}

void Runtime::clearInjections()
{
    const bool wasRunning = running();
    if (wasRunning)
        stopRun();
    for (auto& o : inject_)
        o = SyntheticOptions{};
    for (auto& d : algoDelayUs_)
        d = 0;
    rebuild();
    if (wasRunning)
        startRun();
}

SyntheticOptions Runtime::injectOptions(int cameraIndex) const
{
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(inject_.size()))
        return {};
    return inject_[static_cast<size_t>(cameraIndex)];
}

int Runtime::algoDelayUs(int cameraIndex) const
{
    if (cameraIndex < 0 || cameraIndex >= static_cast<int>(algoDelayUs_.size()))
        return 0;
    return algoDelayUs_[static_cast<size_t>(cameraIndex)];
}

// ============ 汇总 ============
Runtime::RateInfo Runtime::rates() const
{
    // ★ **读数时才算**（界面每帧读一次；统计页没开就不算）。
    //   ⚠ 流水线/算法那一侧**一行都没加** —— 每颗料只在 tallyPiece 里自增一次。
    std::lock_guard<std::mutex> lk(statsMtx_);

    RateInfo out;
    if (rateStartSec_ == 0)
        return out;   // 还没开始计（刚清零 / 还没开跑）→ 全 0（runSec 也是 0）

    const uint64_t nowSec = static_cast<uint64_t>(std::time(nullptr));

    // ★★ 算法照**母工程 `w_baobiao::getAverageCount()`**（用户 2026-09-15 定的口径）：
    //         平均颗/秒 = 累计颗数 ÷ 本次运行已跑秒数
    //         颗/分 = ×60 、颗/时 = ×3600      ← 三格是同一个数乘出来的
    //    母工程原文（`w_baobiao.cpp:1140-1151`）：
    //        secondsElapsed = m_elapsedTimer.elapsed() / 1000;   // 本次计数至今的秒数
    //        return m_total_tongjizhuanyong / secondsElapsed;      // 累计颗数 ÷ 累计秒数
    //    三格显示在 `:1279-1281`。
    //
    //  ⚠ 分母是 `nowSec - rateStartSec_`（**整秒**，与母工程的 `elapsed()/1000`
    //    同为截断）。所以**开跑第 1 秒内是 0 秒** → 先给 0，
    //    别拿"1 颗 ÷ 0 秒"去编一个数出来。
    if (nowSec > rateStartSec_)
        out.runSec = static_cast<unsigned long>(nowSec - rateStartSec_);
    out.runCount = rateRunCount_;
    if (out.runSec > 0)
        out.avgPerSec = static_cast<double>(rateRunCount_) / static_cast<double>(out.runSec);

    // 用户原话就是"乘以 60 就一分钟，然后是小时"—— **外推**，不是真数了一小时。
    out.avgPerMin  = static_cast<unsigned long>(out.avgPerSec * 60.0 + 0.5);
    out.avgPerHour = static_cast<unsigned long>(out.avgPerSec * 3600.0 + 0.5);
    return out;
}

// ★★ **只清这一栏**（颗/秒 · 颗/分 · 颗/时），别的统计一个都不动 —— 见 runtime.h 的说明。
//   用户 2026-09-15：「平均那一行…单独一个按钮「重新统计」，
//     意思是**单独这个 秒 分 时**重新统计」。
void Runtime::resetRateStats()
{
    std::lock_guard<std::mutex> lk(statsMtx_);
    // 就是「计数清零」里清速度的那一段 —— 语义完全一致（复用同一个私有函数，
    // 免得两处各写一份、将来改一处漏一处）。
    resetRateWindow();
}

Runtime::StatsSnapshot Runtime::statsSnapshot() const
{
    // 一把锁把四样一次拷出来 —— 界面每帧调一次，量很小（类别几十条、
    // 小时最多 24 条、最近记录封顶 kRecentMax 条）。
    std::lock_guard<std::mutex> lk(statsMtx_);
    StatsSnapshot out;
    out.classes = statClasses_;
    out.hours   = statHours_;
    out.days    = statDays_;
    out.recent.assign(statRecent_.begin(), statRecent_.end());
    out.pieces  = statPieces_;
    out.totalOk = statOk_;
    out.totalNg = statNg_;
    return out;
}

// ============ ★★ 统计的持久化 ============
//
// 见 runtime.h 里 setStatsFile 上面那段说明（策略：脏了才写 + ≥60 秒节流 + 退出补一次）。
// 文件是 <产品目录>/stats.xml，与 camera/algorithm/motion 三份配置放一起 ——
// 换产品就是另一套计数（用户要的"按工程"）。

void Runtime::setStatsFile(const std::string& path)
{
    if (path == statFile_)
        return;
    {
        std::lock_guard<std::mutex> lk(statsMtx_);
        statFile_ = path;
        // 换产品 = 换一套计数：先把内存清空再读新的那份，
        // 免得把上一个产品的数接过来（那是最容易出错的地方）。
        statClasses_.clear();
        statHours_.clear();
        statDays_.clear();
        statRecent_.clear();
        statPieces_ = 0;
        statOk_     = 0;
        statNg_     = 0;
        statSeq_    = 0;
    }
    statDirty_   = false;   // 刚清空/刚加载，内存与磁盘一致，不需要写
    statSavedNs_ = 0;
    if (statFile_.empty())
        return;

    ini::Document d;
    if (!ini::load(statFile_, d))
        return;   // 还没有这份统计 —— 不是错误，从头开始数

    std::lock_guard<std::mutex> lk(statsMtx_);
    // 累计值
    if (d.count("totals") != 0)
    {
        const ini::Section& t = d["totals"];
        auto get = [&t](const char* k) -> unsigned long long {
            auto it = t.find(k);
            return (it == t.end()) ? 0ULL : std::strtoull(it->second.c_str(), nullptr, 10);
        };
        statPieces_ = get("pieces");
        statOk_     = get("ok");
        statNg_     = get("ng");
        statSeq_    = get("seq");
    }
    // 按小时
    for (size_t i = 0; ; ++i)
    {
        char sec[24];
        std::snprintf(sec, sizeof(sec), "hour%zu", i);
        auto it = d.find(sec);
        if (it == d.end()) break;
        HourStat h;
        auto num = [&it](const char* k) -> long {
            return (it->second.count(k) != 0) ? std::strtol(it->second.at(k).c_str(), nullptr, 10) : 0L;
        };
        h.year  = static_cast<int>(num("y"));
        h.month = static_cast<int>(num("mo"));
        h.day   = static_cast<int>(num("d"));
        h.hour  = static_cast<int>(num("h"));
        h.total = std::strtoul(it->second.count("total") ? it->second.at("total").c_str() : "0", nullptr, 10);
        h.ng    = std::strtoul(it->second.count("ng")    ? it->second.at("ng").c_str()    : "0", nullptr, 10);
        statHours_.push_back(h);
    }
    // 按天
    for (size_t i = 0; ; ++i)
    {
        char sec[24];
        std::snprintf(sec, sizeof(sec), "day%zu", i);
        auto it = d.find(sec);
        if (it == d.end()) break;
        DayStat dd;
        auto num = [&it](const char* k) -> long {
            return (it->second.count(k) != 0) ? std::strtol(it->second.at(k).c_str(), nullptr, 10) : 0L;
        };
        dd.year  = static_cast<int>(num("y"));
        dd.month = static_cast<int>(num("mo"));
        dd.day   = static_cast<int>(num("d"));
        dd.total = std::strtoul(it->second.count("total") ? it->second.at("total").c_str() : "0", nullptr, 10);
        dd.ok    = std::strtoul(it->second.count("ok")    ? it->second.at("ok").c_str()    : "0", nullptr, 10);
        dd.ng    = std::strtoul(it->second.count("ng")    ? it->second.at("ng").c_str()    : "0", nullptr, 10);
        statDays_.push_back(dd);
    }
    // 按类别
    for (size_t i = 0; ; ++i)
    {
        char sec[24];
        std::snprintf(sec, sizeof(sec), "class%zu", i);
        auto it = d.find(sec);
        if (it == d.end()) break;
        ClassStat c;
        c.name  = it->second.count("name") ? it->second.at("name") : "";
        c.count = std::strtoul(it->second.count("count") ? it->second.at("count").c_str() : "0", nullptr, 10);
        if (!c.name.empty())
            statClasses_.push_back(c);
    }
    // 最近记录（存的就是"新的在前"的顺序，读回来直接 push_back 保持原序）
    for (size_t i = 0; i < kStatsRecentMax; ++i)
    {
        char sec[24];
        std::snprintf(sec, sizeof(sec), "recent%zu", i);
        auto it = d.find(sec);
        if (it == d.end()) break;
        PieceRecord r;
        r.seq  = std::strtoull(it->second.count("seq") ? it->second.at("seq").c_str() : "0", nullptr, 10);
        r.time = it->second.count("time") ? it->second.at("time") : "";
        r.ok   = (it->second.count("ok") ? std::atoi(it->second.at("ok").c_str()) : 0) != 0;
        r.note = it->second.count("note") ? it->second.at("note") : "";
        statRecent_.push_back(r);
    }
    coreLog(("[统计] 已接上上一次的计数：" + std::to_string(statPieces_) +
             " 颗 / 类别 " + std::to_string(statClasses_.size()) +
             " 种 / 记录 " + std::to_string(statRecent_.size()) + " 条").c_str());
}

bool Runtime::saveStats()
{
    if (statFile_.empty())
        return false;

    ini::Document d;
    {
        std::lock_guard<std::mutex> lk(statsMtx_);
        {
            ini::Section s;
            s["pieces"] = std::to_string(statPieces_);
            s["ok"]     = std::to_string(statOk_);
            s["ng"]     = std::to_string(statNg_);
            s["seq"]    = std::to_string(statSeq_);
            d["totals"] = s;
        }
        for (size_t i = 0; i < statHours_.size(); ++i)
        {
            ini::Section s;
            s["y"]     = std::to_string(statHours_[i].year);
            s["mo"]    = std::to_string(statHours_[i].month);
            s["d"]     = std::to_string(statHours_[i].day);
            s["h"]     = std::to_string(statHours_[i].hour);
            s["total"] = std::to_string(statHours_[i].total);
            s["ng"]    = std::to_string(statHours_[i].ng);
            d["hour" + std::to_string(i)] = s;
        }
        for (size_t i = 0; i < statDays_.size(); ++i)
        {
            ini::Section s;
            s["y"]     = std::to_string(statDays_[i].year);
            s["mo"]    = std::to_string(statDays_[i].month);
            s["d"]     = std::to_string(statDays_[i].day);
            s["total"] = std::to_string(statDays_[i].total);
            s["ok"]    = std::to_string(statDays_[i].ok);
            s["ng"]    = std::to_string(statDays_[i].ng);
            d["day" + std::to_string(i)] = s;
        }
        for (size_t i = 0; i < statClasses_.size(); ++i)
        {
            ini::Section s;
            s["name"]  = statClasses_[i].name;
            s["count"] = std::to_string(statClasses_[i].count);
            d["class" + std::to_string(i)] = s;
        }
        for (size_t i = 0; i < statRecent_.size(); ++i)
        {
            ini::Section s;
            s["seq"]  = std::to_string(statRecent_[i].seq);
            s["time"] = statRecent_[i].time;
            s["ok"]   = statRecent_[i].ok ? "1" : "0";
            s["note"] = statRecent_[i].note;
            d["recent" + std::to_string(i)] = s;
        }
    }

    const bool ok = ini::save(statFile_, d);   // 内部已走 .tmp + remove + rename
    if (ok)
    {
        statDirty_   = false;
        statSavedNs_ = nowNs();
    }
    return ok;
}

void Runtime::serviceStatsAutosave()
{
    // 用户 2026-09-14：「这些记录要**轻量**，不然硬盘频繁写那就麻烦，
    //   看看有什么策略，是关软件写一次还是**一分钟写一次**」。
    //   → 两个条件都要求：**脏了** 且 **距上次 ≥60 秒**。
    //   产线在跑时最多一分钟一次；闲着一次都不写（不脏就不写）。
    //   ⚠ 绝不"每颗料写一次" —— 那是每秒几次的磁盘写。
    if (!statDirty_ || statFile_.empty())
        return;
    if (statSavedNs_ != 0 && (nowNs() - statSavedNs_) < secToNs(60))
        return;
    saveStats();
}

void Runtime::tallyPiece(const Aggregator::RoundResult& rr)
{
    // ⚠ 这里**每颗料才跑一次**（不是每帧）—— 统计的开销就在这一处，
    //   逐帧热路径里一行都没加（按类别的合并是在流水线里顺手做的）。
    std::lock_guard<std::mutex> lk(statsMtx_);
    statDirty_ = true;   // 交给 serviceStatsAutosave 节流落盘（见那里的策略）
    ++statPieces_;                                  // 总产能

    // ★ 进来物料的**平均速度/产能**：每颗料只做两件事 ——
    //   记下"本次计数从哪一秒起"（第一次才记）+ 累计颗数 +1。
    //   真正的除法在 `rates()` 里做，而它**只在统计页开着**的时候才被调到。
    //   （原来这里还维护一个"按秒分桶的环形"来算**即时**速度；2026-09-15 用户定了
    //    "只留平均"，那套机制连同 `kRateWinSec` 一起删了 —— 不留死代码。）
    {
        const uint64_t nowSec = static_cast<uint64_t>(std::time(nullptr));
        if (rateStartSec_ == 0)
            rateStartSec_ = nowSec;   // 本次计数的起点（rates() 靠它算"已跑几秒"）
        ++rateRunCount_;              // 本次运行累计颗数
    }
    if (rr.state == ResultState::Ok)      ++statOk_;
    else if (rr.state == ResultState::Ng) ++statNg_;
    // ⚠ Invalid（没算出来）**不计进总 OK/NG** —— 它既不是良品也不是缺陷，
    //   单独在"本次运行"那一排的「无效」格里体现。硬塞进 NG 会把不良率算虚高。

    // ---- 取一次本地时间，按 **日期+小时** 与 **日期** 两个维度分桶 ----
    //
    //   ★ 键里**必须带日期**：隔天/隔小时就是**新的一桶**，不能把昨天的数接过来
    //     （用户 2026-09-14 自己点出来的：「如果隔天 或隔小时，这个就不能继承吧」）。
    //     只有"总产能/总OK/总NG"才是无限累计。
    int Y = 0, M = 0, D = 0, H = 0;
    {
        std::time_t t = std::time(nullptr);
        std::tm tmv {};
#if defined(_WIN32)
        localtime_s(&tmv, &t);
#else
        localtime_r(&t, &tmv);
#endif
        Y = tmv.tm_year + 1900;
        M = tmv.tm_mon + 1;
        D = tmv.tm_mday;
        H = tmv.tm_hour;      // 0..23，24 小时制
    }

    const bool isOk  = (rr.state == ResultState::Ok);
    const bool isNg  = (rr.state == ResultState::Ng);

    // ---- 按小时（键 = 日期 + 小时；新的插在最前）----
    {
        HourStat* slot = nullptr;
        for (auto& h : statHours_)
            if (h.year == Y && h.month == M && h.day == D && h.hour == H) { slot = &h; break; }
        if (slot == nullptr)
        {
            HourStat n;
            n.year = Y; n.month = M; n.day = D; n.hour = H;
            statHours_.insert(statHours_.begin(), n);   // 新的在前
            slot = &statHours_.front();
            // 有界：只留最近 kStatsHourMax 个小时桶（落盘也轻）
            while (statHours_.size() > kStatsHourMax)
                statHours_.pop_back();
        }
        ++slot->total;
        if (isNg) ++slot->ng;
    }

    // ---- 按天（键 = 日期；新的插在最前）----
    {
        DayStat* slot = nullptr;
        for (auto& d : statDays_)
            if (d.year == Y && d.month == M && d.day == D) { slot = &d; break; }
        if (slot == nullptr)
        {
            DayStat n;
            n.year = Y; n.month = M; n.day = D;
            statDays_.insert(statDays_.begin(), n);
            slot = &statDays_.front();
            while (statDays_.size() > kStatsDayMax)
                statDays_.pop_back();
        }
        ++slot->total;
        if (isOk) ++slot->ok;
        else if (isNg) ++slot->ng;
    }

    // ---- 按缺陷类别 ----
    for (const auto& kv : rr.classHits)
    {
        ClassStat* slot = nullptr;
        for (auto& c : statClasses_)
            if (c.name == kv.first) { slot = &c; break; }
        if (slot == nullptr)
        {
            statClasses_.push_back(ClassStat{kv.first, 0});
            slot = &statClasses_.back();
        }
        slot->count += static_cast<unsigned long>(kv.second);
    }

    // ---- 最近记录 ----
    {
        PieceRecord rec;
        rec.seq = ++statSeq_;
        {
            std::time_t t = std::time(nullptr);
            std::tm tmv {};
#if defined(_WIN32)
            localtime_s(&tmv, &t);
#else
            localtime_r(&t, &tmv);
#endif
            char tb[16];
            std::snprintf(tb, sizeof(tb), "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
            rec.time = tb;
        }
        rec.camera = -1;   // 哪台触发的由聚合器给（这里不追踪，界面显示"本轮"）
        rec.ok     = (rr.state == ResultState::Ok);
        rec.note   = rr.reason;
        for (const auto& kv : rr.classHits)
        {
            if (!rec.note.empty()) rec.note += " ";
            rec.note += kv.first;
        }
        statRecent_.push_front(rec);
        while (statRecent_.size() > kStatsRecentMax)
            statRecent_.pop_back();
    }
}

void Runtime::onRound(const Aggregator::RoundResult& rr)
{
    // 判定来自各相机自己的「检测 → 类别过滤 → ROI 判定」，
    // 聚合器按一票否决汇总（任一相机 NG → 本轮 NG）。
    //
    // ★★★ 2026-10-19（用户口径）：**一个触发只产出一个结果：OK 或 NG**。
    //   第三种状态（Invalid/无效/没测到）在这一层已经不存在 —— 流水线那边
    //   "算不出来/判不了"一律给 NG，"没勾算法"一律给 OK。
    //   这里留 `default` 只是防御：真出现第三种，也**按 NG 计**，绝不当"弃权"。
    switch (rr.state)
    {
    case ResultState::Ok:
        ok_.fetch_add(1);
        break;
    case ResultState::Ng:
        ng_.fetch_add(1);
        break;
    default:
        ng_.fetch_add(1);
        break;
    }
    lastReason_ = rr.reason;

    // 发给运控：异步、非阻塞，视觉这边绝不等它。
    // flag 语义对齐母工程 chulijieguo_hanshu_vst：1=OK、2=NG。
    //
    // ★ Invalid（推理失败/规则非法…）这里按 **NG** 发，是**有意为之的 fail-safe**：
    //   只有明确 Ok 才发 OK；"不知道"宁可当 NG 吹掉一颗好料，也不能当 OK 放走缺陷。
    //   正经的处置是让操作员看到报警（pipeline 已经 raise 了 InferError），
    //   而不是让这一颗悄悄过去。
    const bool ok = (rr.state == ResultState::Ok);
    // ★★ 2026-09-21 吹气模式 A/B（手册 §3.6）：
    //   `onRound` 这条是"**一整颗料的总判定**⇒吹气指令"（`Set_Trig_Blow_OK/NG`）。
    //     · 模式 **A**（我们自己综合）：**发** —— 这是现场口径；
    //     · 模式 **B**（板卡自动综合）：**不发** —— 板卡已经按每台相机的上报自己判了、
    //       自己吹了（见 `pipeline.h` 的 VerdictSink / `pushMotionFilterConfig`）。
    //       这里再发一条就是"两个人同时吹同一颗料"，会打架。
    //   ⚠ 无论哪种模式，`ok_/ng_/invalid_` 与下面那行 `[汇总]` 日志**照旧**：
    //     统计是我们自己的账，不受吹气模式影响。
    // ⚠ 用**本次运行生效的模式**（`effectiveBlowMode_`），不是界面上刚点的那个 ——
    //   运行中改单选要下次「开始」才切（见 runtime.h 的说明），否则会出现
    //   "我们不发指令了、板卡却还没切到自动综合" ⇒ 中间那段一颗都不吹。
    if (effectiveBlowMode_ == 0)
        motion_.sendResult(rr.roundId, ok);

    // ★★★ 2026-09-21 归总改造：**每一个判决都留痕**（对齐 img_jiheyj 那套）。
    //
    //   现场最容易混的一件事：**画面显示的是"最新一帧"的判定，而被踢的是"很久以前那一轮"** ——
    //   从 1 号相机到吹料口可能隔几十颗料，所以"屏幕上都是 OK"和被踢的那一颗**未必是同一颗料**。
    //   ⇒ 把"哪一轮、判了什么、有效票几台、为什么"写进日志：一颗料一行，和画面无关，可以直接对号。
    {
        // ★★★ 2026-10-19：日志里也只有 **OK / NG** 两种（不再出现"无效/没测到"）——
        //   "算不出来"已经是 NG，原因里会写清是"算不出来"还是"真超差"。
        const char* st = (rr.state == ResultState::Ok) ? "OK" : "NG";
        const int partCams = (agg_ != nullptr) ? agg_->stats().partCams : 0;
        const int denom    = (partCams > 0) ? partCams : batchSizeForLog_;
        // 与实际出队同一快照；全OK轮同样保留，不拿界面最新图代替。
        const std::string message = "[汇总] 第 " + std::to_string(rr.roundId) + " 轮 → " + st +
            " ｜ 有效票 " + std::to_string(rr.consumed) + "/" + std::to_string(denom) +
            " 台（参与测量） ｜ 等待 " + std::to_string(rr.waitUs) + " us ｜ 实际取票 " +
            rr.cameraVoteLabels + " ｜ " + (rr.reason.empty() ? "（没有附加原因）" : rr.reason);
        coreLog(message.c_str());
    }

    // ★ 统计汇总（每颗料一次）—— 用户 2026-09-14 要的「结果统计」四个数
    tallyPiece(rr);
    // 当前组已正常判定和发送，再决定是否申请正常停机；不锁归总，在途料照常处理。
    const std::string monitorReason = sequenceMonitor_.recordRound(rr);
    if (!monitorReason.empty())
    {
        onStop(monitorReason);
    }
}

void Runtime::onStop(const std::string& reason)
{
    coreLog(("[操作事件][自动正常停机请求] " + reason).c_str());
    // 同步失败 → 报警 + 停机（与母工程一致：give_warning + 停转盘）。
    //
    // 这里不能直接 stopRun()：本函数跑在末相机的流水线线程上，
    // 而 stopRun() 会 join 流水线线程 —— 自己 join 自己 = 立刻死锁。
    // 所以只挂一个待停标志，由界面线程在下一帧执行真正的停机。
    {
        std::lock_guard<std::mutex> lk(stopMtx_);
        stopReason_ = reason;
    }
    stopPending_.store(true);
}

bool Runtime::takeStopRequest(std::string& reason)
{
    if (!stopPending_.exchange(false))
        return false;
    {
        std::lock_guard<std::mutex> lk(stopMtx_);
        reason = stopReason_;
    }
    return true;
}

Runtime::Snap Runtime::snapshot() const
{
    Snap s;
    s.running = running_.load();
    if (agg_)
    {
        const Aggregator::Stats a = agg_->stats();
        s.rounds      = a.triggers;
        s.zeroWait    = a.zeroWaitTriggers;
        s.timeouts    = a.stalls;
        // ★★ 2026-10-19：**缺票**颗数（正常应为 0）—— 现场靠它判断"是不是某台在慢"
        s.missingVotes = a.partials;
        s.maxWaitUs   = a.maxWaitUs;
        s.lastRoundId = a.lastRoundId;
    }
    s.ok        = ok_.load();
    s.ng        = ng_.load();
    s.invalid   = invalid_.load();
    s.alarm     = g_alarms.active();
    s.lastReason = lastReason_;
    return s;
}

void Runtime::resetCounters()
{
    stopPending_.store(false);
    const BoardStatus monitorBaseline = motion_.lastStatus();
    sequenceMonitor_.reset(monitorBaseline.aggregatePairEpoch,
                           monitorBaseline.aggregatePairMismatches, monitorBaseline.aggregatePairSamples);
    // ★★ 2026-09-21：「计数清零」/「开始」时**峰值基线也要归零** ——
    //   否则下一轮的对账会把上一轮的峰值当成这一轮的（对账就骗人了）。
    motionPeakStatus_ = BoardStatus{};
    // ★★ 这是个**用户动作**，必须留痕（2026-09-15 用户报「点了计数清零怎么没有用」）。
    //
    //   为什么非记不可：它是"**归零**"、不是"**冻住**" ——
    //   产线在跑的话，清完下一秒就又有数了。所以事后要能区分这两种情况：
    //     · 日志里**没有**这一行  → 那一下点击根本没到（UI 那一侧的问题）
    //     · 日志里**有**、而且记下了"清掉了多少" → 清是真的清了，数字又涨回来是**正常的**
    //   不记的话，这两种现象在界面上长得一模一样，说不清。
    {
        std::lock_guard<std::mutex> lk(statsMtx_);
        char buf[320];
        std::snprintf(buf, sizeof(buf),
                      "[统计] 「计数清零」被点了：清掉 —— 本次(OK=%ld NG=%ld 无效=%ld) "
                      "累计(产能=%lld 类别=%zu 小时=%zu 天=%zu 最近=%zu)",
                      ok_.load(), ng_.load(), invalid_.load(),
                      static_cast<long long>(statPieces_),
                      statClasses_.size(), statHours_.size(),
                      statDays_.size(), statRecent_.size());
        coreLog(buf);
    }

    ok_.store(0);
    ng_.store(0);
    invalid_.store(0);
    if (agg_)
        agg_->resetStats();
    // 聚合器 resetStats 同时清空各相机结果 FIFO 和归总统计，没有归总触发队列。
    // 停机清零时，编号与待处理旧图一并复位；下次生产帧从1开始。
    for (auto& p : pipes_)
        p->resetBaseline();

    // ★ 板卡计数的累计值也归零（用户 2026-09-14：「清 0 放到清计数」）——
    //   他就是靠这一行做"某一轮"的对账：光纤感应数 vs 相机反馈 vs 吹气总和。
    //   ⚠ 基线**不能**一起清成 0：板卡当前值可能是 37，清成 0 的话
    //     下一拍会把 37 当成"这一拍的增量"再加一遍。基线保持不动，
    //     累计归零即可 —— 之后每一拍只加**增量**，从归零那一刻算起。
    totals_ = BoardTotals{};

    // 统计汇总也一并清零（「计数清零」要清得干净，别留下一半）
    {
        std::lock_guard<std::mutex> lk(statsMtx_);
        statClasses_.clear();
        statHours_.clear();
        statDays_.clear();
        statRecent_.clear();
        statPieces_ = 0;
        statOk_     = 0;
        statNg_     = 0;
        statSeq_    = 0;
        // ★ 来料速度那三格也在这一屏上，一起清 —— 否则点了「计数清零」
        //   数字全归零、唯独速度还挂着上一秒的值，看着像没清干净。
        resetRateWindow();
    }
    // ★ 清零要**立刻落盘**：不然刚清完就掉电/崩溃，下次启动又把旧数读回来，
    //   操作员会以为"清不掉"。这是响应用户点击，不在热路径上。
    statDirty_   = true;
    statSavedNs_ = 0;
    saveStats();
}

} // namespace yj
