#include "core/pipeline.h"

#include <chrono>
#include <cstdio>

#include "core/common.h"

namespace yj {

CameraPipeline::CameraPipeline(int index, CameraConfig camCfg, Config cfg)
    : index_(index),
      camCfg_(std::move(camCfg)),
      cfg_(cfg),
      frameQueue_(cfg.queueCapacity)
{
    // 取帧策略一开始就按配置里的模式定（触发=一帧不丢 / 连续=只留最新）
    triggerMode_.store(camCfg_.triggerEnabled);
}

CameraPipeline::~CameraPipeline()
{
    stop();
}

void CameraPipeline::setAlgorithmConfig(const AlgorithmConfig& cfg)
{
    bool modelChanged = false;
    bool hadBuilt     = true;
    std::string whyKey;
    {
        std::lock_guard<std::mutex> lk(algoMtx_);
        // ★★ **模型那几项变了 → 自己挂一次重载**，别等谁来点按钮。
        //
        //   为什么必须在这里做（用户 2026-09-15）：
        //     「**我选择了新的模型文件夹，也要能正常变更，随时变模型的**」
        //     「**如果没有相机，那算法也要构建好** —— 不能因为没有相机，
        //       算法就不能用」
        //
        //   原来是这样散的：配置读进来只更新 `algo_`，**检测器要等下一次
        //   `prepareDetector()` 才会重建** —— 而那个调用点只有「初始化/就绪」
        //   和「开始」。于是：没相机 / 没点过初始化 / 只改了模型，都会出现
        //   "配置是新的、跑的还是旧的"。
        //   诊断时真踩到过：开机 `rebuild()` 里就先把流水线 start 了（那时
        //   `algorithm.xml` **还没读**），检测器拿默认值建好之后**再也换不掉**。
        //
        //   放在这里之后：**任何**把新配置推给流水线的路径（读配置、界面改模型、
        //   换产品）都会自动触发重建，谁都不用记得再点一下。
        // ⚠ C++17 不会由 `==` 自动生成 `!=`，所以写 `!(a == b)`（别指望 C++20 那条规则）
        modelChanged = (!haveBuilt_ || !(builtKey_ == keyOf(cfg)));
        hadBuilt     = haveBuilt_;
        if (modelChanged)
            whyKey = builtKey_.modelPath;   // 原来是拿哪份模型建的（对不上的时候用来看）
        algo_ = cfg;
    }
    if (modelChanged)
    {
        // ★★ 留痕（2026-09-21）：**这一行 = "要重载引擎了"**（载一次几秒 + 预热 5 遍）。
        //
        //   用户报「算法页点相机、删 ROI 会卡死」—— 而 `applyAlgorithmConfig` 是 ROI
        //   每次增删改都会走的入口，它一路走到这里；**改个 ROI 不该重载引擎**
        //   （`DetectorKey` 只看 模型路径/后端/卸载位 三项，本来就排除了 ROI）。
        //   所以这句话什么时候打、打几次，直接回答"卡是不是卡在重载引擎上"：
        //     · 删一次 ROI 就跟一行 → 那就是"每改一下就重载一次引擎"，卡得有道理了；
        //     · 一行都没有 → 卡在别处（这一段就排除掉了）。
        //   ⚠ 只在真挂了重载时打（不是每帧），不会刷屏。
        char buf[384];
        std::snprintf(buf, sizeof(buf),
                      "[模型] ★相机%d setAlgorithmConfig 判定「模型变了」→ **挂上重载**"
                      "（之前建过=%d 之前那份 modelPath=「%s」｜现在 modelPath=「%s」backend=%d 卸载位=%d）",
                      index_ + 1, hadBuilt ? 1 : 0, whyKey.c_str(), cfg.modelPath.c_str(),
                      cfg.backend, cfg.modelUnloaded ? 1 : 0);
        coreLog(buf);
        requestReloadDetector();
    }
}

const AlgorithmConfig& CameraPipeline::algorithmConfig() const
{
    // 返回的是内部引用，调用方拿到后要立刻用；跨线程改配置时以 setAlgorithmConfig 为准
    std::lock_guard<std::mutex> lk(algoMtx_);
    return algo_;
}

void CameraPipeline::setModelStatus(ModelState st, const std::string& msg,
                                    const std::vector<std::string>& cls)
{
    std::lock_guard<std::mutex> lk(statusMtx_);
    modelState_         = st;
    detectorStatus_     = msg;
    detectorClassNames_ = cls;
}

CameraPipeline::ModelState CameraPipeline::modelState() const
{
    std::lock_guard<std::mutex> lk(statusMtx_);
    return modelState_;
}

std::string CameraPipeline::detectorStatus() const
{
    std::lock_guard<std::mutex> lk(statusMtx_);
    return detectorStatus_.empty() ? std::string("未加载模型") : detectorStatus_;
}

std::vector<std::string> CameraPipeline::detectorClassNames() const
{
    std::lock_guard<std::mutex> lk(statusMtx_);
    return detectorClassNames_;
}

std::string CameraPipeline::detectorBackend() const
{
    return detector_ ? detector_->backendName() : "-";
}

// 载入结束后统一记状态：**成功与失败两条路都走这里**，不再两处各拼一遍字符串
// （原来 prepareDetector 与 loop 里的重载各有一份完全相同的拼装逻辑）。
void CameraPipeline::recordDetectorResult(const IDetector* det, const std::string& err)
{
    if (det == nullptr)
    {
        const std::string msg =
            "模型加载失败：" + (err.empty() ? std::string("原因未知") : err);
        setModelStatus(ModelState::Failed, msg, {});
        {
            char buf[768];
            std::snprintf(buf, sizeof(buf), "[模型] 相机%d %s", index_ + 1, msg.c_str());
            coreLog(buf);
        }
        return;
    }

    // ★★ 「回退到内置演示」**不能报成"模型已加载"**（2026-09-15 现场的真问题）。
    //
    //   用户配好模型、点了「加载模型」，界面绿徽标写着「模型已加载」，
    //   可画面上跑的是桩**造出来的演示目标**（defect_crack / defect_blob …）——
    //   他说「**我都没有这些类型**」。
    //   真因就在这儿：桩是**非空指针**，而原来只看 `det != nullptr` 就一律置 Loaded。
    //
    //   现在：**桩走自己的状态（BuiltinDemo）**，界面显示黄的「内置演示（不是模型）」，
    //   并且**不算模型就绪**（Runtime::prepare 的 modelsReady）。
    if (det->isBuiltinDemo())
    {
        // err 空 = 调用方没给原因（用户自己点的「卸载」，或这条后端分支本来就不写原因）；
        // err 非空 = 真没载上，把原因原样带上 —— 这句话是现场唯一能看到的线索，
        //            因为 GUI 的 stdout/stderr 没人接（见下面 coreLog 那两句）。
        // ⚠ 措辞要**中性**：不能说死是"已卸载" —— `backend != 1` 那条路也会是空原因。
        const std::string why = err.empty() ? std::string("没有指定模型（或已点「卸载」）") : err;
        const std::string msg = "内置演示（不是模型）：" + why;
        setModelStatus(ModelState::BuiltinDemo, msg, det->classNames());
        {
            char buf[768];
            std::snprintf(buf, sizeof(buf),
                          "[模型] ★相机%d 回退到内置演示，**画面上会出现演示用的 "
                          "defect_crack / defect_blob 等目标，不是真实检测结果**：%s",
                          index_ + 1, why.c_str());
            coreLog(buf);
        }
        return;
    }

    // 载到了真引擎：哪怕 err 非空也只是"降级说明"（比如没读到类别文件走了 class_N），
    // 状态仍是 Loaded；err 的内容已经拼进这里的括号里了。
    std::string msg = std::string("模型已加载 · ") + det->backendName();
    if (!err.empty())
        msg += "（" + err + "）";
    setModelStatus(ModelState::Loaded, msg, det->classNames());
    {
        const std::vector<std::string> cls = det->classNames();
        char buf[768];
        std::snprintf(buf, sizeof(buf), "[模型] 相机%d %s｜类别 %zu 个%s", index_ + 1,
                      msg.c_str(), cls.size(),
                      cls.empty()
                          ? "（模型文件夹里没找到 predefined_classes.txt —— 按编号 class_N 配规则）"
                          : "");
        coreLog(buf);
    }
}

void CameraPipeline::resetBaseline()
{
    {
        std::lock_guard<std::mutex> lock(sequenceMutex_);
        resetEpoch_.fetch_add(1);
        frameSequence_.store(0);
    }
    baseFrameId_.store(kUnset);
    baseTrigId_.store(kUnset);
    lastFrameId_.store(0);
    haveLast_.store(false);
    delivered_.store(0);
    dropped_.store(0);
    decimated_.store(0);
    camGap_.store(0);
    processed_.store(0);
    backpressure_.store(0);
    lastCostUs_.store(0);
    cbMaxUs_.store(0);
    cbSlow_.store(0);
    // ★★ 2026-09-21：**把原始帧队列也清空**（用户："点开始，队列里的东西要清 0 吧？"）。
    //   停止/试算期间相机还在出图，`onRawFrame` 走"只留最新帧"（pushLatest），
    //   队列里**最多剩 1 帧** —— 但它属于**开始之前**那一刻（那颗料早走过去了）。
    //   不清的话这一帧会被当成新一轮的"第 0 轮"去判、去吹 ⇒ 可能错吹一颗。
    //   ★ 只在「开始」清（本函数就是「开始」时调的）；「停止」不清 —— 延时停机那
    //     十几秒在途料还要靠链路继续判。
    //   （父工程 ImguiV8Pro 在 startRun 里做的是同一件事：`cams.clearFrames(camId)`。）
    frameQueue_.clear();
    {
        std::lock_guard<std::mutex> lk(mtx_);
        latest_.reset();
        latestRound_ = 0;
        latestFrame_ = 0;
        refreshedAt_ = 0;
    }
    {
        std::lock_guard<std::mutex> lk(judgedMtx_);
        judged_ = JudgedFrame{};
    }
}

CameraPipeline::DetectorKey CameraPipeline::keyOf(const AlgorithmConfig& a)
{
    DetectorKey k;
    k.modelPath     = a.modelPath;
    k.backend       = a.backend;
    k.modelUnloaded = a.modelUnloaded;
    return k;
}

void CameraPipeline::noteDetectorBuilt(const AlgorithmConfig& a)
{
    builtKey_  = keyOf(a);
    haveBuilt_ = true;
    // ★★ 计数（2026-09-21 补上）：三个"建检测器"的地方都走它，所以在这里 +1 最准。
    //
    //   ⚠ 原来**这里根本没有这一句** —— 而头文件写着"只在 noteDetectorBuilt 里 +1"。
    //     于是 `detectorBuildCount()` **恒等于 0**：
    //       · 用它写的用例（`test_core` 里"开始之后第一帧不会再载一次模型"）
    //         成了 **0 == 0 的假通过**，那个坑再来一次也照样绿；
    //       · `Runtime` 侧"等检测器真建出来再同步类别过滤"**永远等不到**（见 runtime.h）。
    //     —— 是 2026-09-21 给类别过滤表写回归用例时，被"建次数一直是 0"当场揪出来的。
    detectorBuilds_.fetch_add(1);
}

void CameraPipeline::warmUpDetector(const AlgorithmConfig& algo)
{
    // ★★ **空跑几遍**（用户 2026-09-15：「模型连续**空跑 5 次**预热」）。
    //
    //   为什么不止一遍：
    //     · **第 1 遍最贵** —— CUDA 上下文创建、cuDNN 建句柄并按形状选核、
    //       显存分配，全在这一遍里；
    //     · 后面几遍把**惰性缓存**填上（cuDNN 的算法缓存、TRT 的显存池），
    //       并且让驱动把这块显存真正"落"下来 —— 之后产线上的第一颗料
    //       才真的不用再付任何一次性的钱。
    //   代价：一遍 ~18ms（测试机实测），5 遍不到 0.1 秒，而且是在**准备阶段**
    //   的后台线程里跑的（不冻界面、不出帧）。
    constexpr int kWarmUpRounds = 5;

    // ★ 尺寸按**"实际出图尺寸"**来（用户 2026-09-15：「**肯定是按实际尺寸图像预热**，
    //   但你怎么知道实际尺寸？所以**在算法那里得用户填入实际图像尺寸**」）。
    //
    //   取法（依次退让，日志里会写明用的是哪一个）：
    //     ① `algo.frameW/frameH` —— 现场在算法页填的实际尺寸（**首选**）
    //     ② 相机配置里的宽高 —— 老配置里可能有，但它常年是 640x480 的默认值
    //     ③ 1280x1024 兜底
    //   ⚠ 尺寸不对，预热就只付了一半的钱（cuDNN 选核与显存分配都是**按形状**做的）。
    const char* sizeFrom = "算法页填的实际尺寸";
    int w = algo.frameW;
    int h = algo.frameH;
    if (w <= 0 || h <= 0)
    {
        sizeFrom = "相机配置里的尺寸（算法页没填实际尺寸）";
        w = camCfg_.width  > 0 ? camCfg_.width  : 1280;
        h = camCfg_.height > 0 ? camCfg_.height : 1024;
    }

    cv::Mat black(h, w, CV_8UC3, cv::Scalar(0, 0, 0));
    auto img = std::make_shared<ImageBuffer>(std::move(black));

    std::vector<Detection> sink;   // 预热结果**丢掉**，只要那些一次性开销付掉
    std::string err;
    bool ok = true;
    uint64_t firstUs = 0, totalUs = 0;

    for (int i = 0; i < kWarmUpRounds; ++i)
    {
        const uint64_t t0 = nowNs();
        const bool one = detector_->infer(*img, algo, sink, &err);
        const uint64_t us = (nowNs() - t0) / 1000ULL;
        if (i == 0)
            firstUs = us;
        totalUs += us;
        if (!one)
        {
            ok = false;
            break;      // 第一遍就失败就没必要接着空跑
        }
        sink.clear();
    }

    char buf[384];
    std::snprintf(buf, sizeof(buf),
                  "[模型] 相机%d 预热 %dx%d ×%d：%s（共 %llu ms，首遍 %llu ms）｜尺寸来源：%s",
                  index_ + 1, w, h, kWarmUpRounds,
                  ok ? "完成" : "★失败（第一帧可能还是会卡一下）",
                  static_cast<unsigned long long>(totalUs / 1000ULL),
                  static_cast<unsigned long long>(firstUs / 1000ULL), sizeFrom);
    coreLog(buf);
}

bool CameraPipeline::prepareDetector(std::string* error)
{
    AlgorithmConfig algo;
    {
        std::lock_guard<std::mutex> lk(algoMtx_);
        algo = algo_;
    }

    // ★★ 已经载好了、**而且是"这份模型配置"建的** → 不重载（引擎载一次要几秒）。
    //
    //   这里原来是裸的 `if (detector_) return true;` —— 只要建过一次就永远不再建，
    //   哪怕配置后来变了。开机顺序恰好会踩到它（见 pipeline.h 里 DetectorKey 的说明）：
    //   `rebuild()` 里 `applyAlgorithmPreview()` 会先把流水线 start 起来，
    //   那会儿 `algorithm.xml` **还没读**，于是检测器是拿**默认配置**建的；
    //   等真配置推下来，这个 early-return 让它**再也换不掉**。
    //
    //   ⚠ 只在**模型那三项**变了才重建；改阈值/ROI/类别规则**不重载引擎**。
    if (detector_ && haveBuilt_ && builtKey_ == keyOf(algo))
    {
        // ★ 当前这份配置**已经建好了** → 任何"待重载"都是多余的，清掉。
        //   （不清的话它会在**第一帧**被执行一次 —— 硬触发下就是"点开始那一刻"，
        //     白白载一次引擎 + 预热一遍。见 prepareDetector 末尾那段说明。）
        reloadPending_.store(false);
        return true;
    }

    // ⚠⚠ **工作线程正在跑的时候不能就地换 `detector_`** ——
    //   它会与正在推理的线程抢同一个对象（数据竞争，表现是随机崩溃或脏结果，
    //   是最难查的一类）。"算法预览"默认就是开的，所以这条**一定会**碰到。
    //   → 挂延迟重载，交给工作线程在下一轮循环开头换（与 reloadDetectorNow 同一条路）。
    //
    //   ★ 这里**返回 true**是对的：链路照样跑（先跑旧的/桩），
    //     换检测器是异步的，界面上的模型徽标会在换完之后自己更新。
    //
    //   ⚠⚠ **判据必须是"工作线程真的在跑"（`th_.joinable()`），不能只看 `running_`**
    //      —— 2026-09-15 现场栽在这上面，而且是我自己引入的：
    //        `start()` 是**先** `running_.exchange(true)`，**再**调
    //        `if (!detector_) prepareDetector(nullptr)`，最后才起线程。
    //        原来那样是安全的（那时线程还不存在）；但只看 `running_` 的话，
    //        这一句会被判成"运行中"→ 退回延迟重载 → **空操作**。
    //        而延迟重载要靠 `loop()` 消费，`loop()` 又卡在"等第一帧"上 ——
    //        于是**开机根本没建检测器**，直到第一帧到了才去载引擎（几秒），
    //        那几秒正好把相机回调堵住。
    //        → 现场现象：**点「开始」之后卡顿一下，然后"一下子又不堵了"**，
    //          日志里的铁证是 `[链路] 收到第一帧` 出现在 `[模型] 模型已加载` **之前**。
    if (running_.load() && th_.joinable())
    {
        requestReloadDetector();
        if (error)
            error->clear();
        return true;
    }

    // ★ 先把状态置成"正在载"：引擎要几秒，界面必须看得出来，
    //   否则那几秒显示的是上一次的旧状态（"已加载"），越看越糊涂。
    setModelStatus(ModelState::Loading, "正在加载模型…", {});

    std::string err;
    detector_ = makeDetector(algo, &err);
    noteDetectorBuilt(algo);

    recordDetectorResult(detector_.get(), err);

    // ★★ **预热**：只有真引擎才要预热（桩没什么可预的）。
    //    放在**准备阶段**，紧跟着载入做完 —— 用户 2026-09-15：
    //    「加载成功模型，内部用**一样大小的图像，预热模型**，这些都在**准备阶段**，
    //      只有这些都做了才能说准备好」。
    //    ★★ 用户 2026-09-15 把规矩说全了：
    //        「**加载模型后就预热**，包括**重新换模型、加载模型也预热**；
    //          **点击开始命令就不能预热**」。
    //        → 所以"换模型/加载模型"那条路（`loop()` 里的延迟重载）**也预热** ✓；
    //          要禁的是"**排到点开始那一刻才预热**"—— 那个由下面那句清标志解决。
    if (detector_ && !detector_->isBuiltinDemo())
        warmUpDetector(algo);

    // ★★★ **同步建好之后必须把"待重载"清掉**（2026-09-15 用户现场问题，见下一段注释）。
    reloadPending_.store(false);

    if (error)
        *error = err;
    return detector_ != nullptr;
}

bool CameraPipeline::reloadDetectorNow(std::string* error)
{
    // 工作线程**真的在跑** → 不能在这里换（会与它抢 detector_），退回延迟重载
    // ⚠ 判据同上：必须连 `th_.joinable()` 一起看 —— 光看 `running_` 会把
    //   "start() 里还没起线程"那一小段也算成"在跑"，见 prepareDetector 的长注释。
    if (running_.load() && th_.joinable())
    {
        requestReloadDetector();
        if (error)
            error->clear();
        return true;
    }

    AlgorithmConfig algo;
    {
        std::lock_guard<std::mutex> lk(algoMtx_);
        algo = algo_;
    }

    setModelStatus(ModelState::Loading, "正在加载模型…", {});

    std::string err;
    std::unique_ptr<IDetector> fresh = makeDetector(algo, &err);
    noteDetectorBuilt(algo);   // 记下"这个检测器是拿这份配置建的"
    recordDetectorResult(fresh.get(), err);

    // fresh 为空 = 彻底失败：保留原检测器，别把链路弄瘫（与工作线程那条路一致）
    if (fresh)
        detector_ = std::move(fresh);

    // ★ 换了引擎也要预热 —— 用户 2026-09-15：「加载模型后就预热，包括重新换模型」。
    if (detector_ && !detector_->isBuiltinDemo())
        warmUpDetector(algo);

    // ★★★ **同步建好之后必须把"待重载"清掉**（2026-09-15 用户现场那个坑的修法）。
    //    `setAlgorithmConfig()` 在配置推下来时挂过一次 reloadPending_，
    //    而准备阶段这里已经**同步**把它建好+预热好了 —— 标志还留着的话，
    //    工作线程会在**第一帧**再建一次 + 再预热一次；硬触发模式下"第一帧"
    //    就是**点「开始」之后那一下** → 正是用户要禁掉的"开始才预热"。
    //    → 清了它，开始那一刻就没有重载可做 ✓
    reloadPending_.store(false);

    if (error)
        *error = err;
    return fresh != nullptr;
}

// ★★ 重建检测器 + 预热（**"加载模型"这件事的唯一实现**，工作线程里调）。
//
//   两个触发点都走它：
//     ① 有帧那条路：`loop()` 拿到一帧之后发现 `reloadPending_` 挂着；
//     ② **空转那条路**：一帧都没有时，`loop()` 的 20ms 超时里顺手做掉（2026-09-21 加）。
//
//   为什么要有 ②（用户 2026-09-21 的要求）：
//     「我点击加载模型，**无论有没有换新的模型**，都要更新和预热一次 ——
//       就是我手动点击加载模型，都要重新加载」。
//     而原来延迟重载**只能靠"下一帧"来触发** —— 硬触发模式下板卡不动就没有帧，
//     于是**点了「加载模型」要等到点开始之后的第一帧才真载**：
//       · 界面上就是"点了没反应"（用户 2026-09-15 报过一模一样的话）；
//       · 而且那一次载引擎 + 5 遍预热**正好砸在开始的头几帧上**
//         （测试机实测 148/187/387/276 ms，还抢同一张 GPU）→
//         "前几张没框 → 第 4、5 帧一下子框很多"。
//     现在改成空转也能做 → 开始那一刻是干净的。
//
//   ★ 预热：只有真引擎才预热（桩没什么可预的）。用户 2026-09-15 定的规矩：
//     「**加载模型后就预热**，包括**重新换模型、加载模型也预热**；
//       **点击开始命令就不能预热**」—— 所以这里必须预热，而"点开始"那条路
//     靠 `prepareDetector()` 末尾清 `reloadPending_` 来保证**没有重载可做**。
void CameraPipeline::rebuildDetectorAndWarmUp()
{
    AlgorithmConfig algo;
    {
        std::lock_guard<std::mutex> lk(algoMtx_);
        algo = algo_;
    }

    std::string err;
    std::unique_ptr<IDetector> fresh = makeDetector(algo, &err);
    noteDetectorBuilt(algo);   // 记下"这个检测器是拿这份配置建的"（含建次数 +1）
    recordDetectorResult(fresh.get(), err);

    // ★ 这句话**必须进 ui_perf.log**（2026-09-21）：GUI 没有控制台，printf 等于没写。
    //   它是"点了一次「加载模型」→ 真的重载了一次"的唯一凭据 ——
    //   用户问的就是这件事（"我点加载模型都要重新加载，目前是不是这样"）。
    coreLog(("[模型] 相机" + std::to_string(index_ + 1) + " 重载完成（" +
             camCfg_.name + "）：" + detectorStatus())
                .c_str());

    // fresh 为空说明彻底失败：保留原检测器，别把链路弄瘫（与 reloadDetectorNow 一致）
    if (fresh)
        detector_ = std::move(fresh);

    if (detector_ && !detector_->isBuiltinDemo())
        warmUpDetector(algo);
}

void CameraPipeline::start()
{
    if (running_.exchange(true))
        return;
    quit_.store(false);
    frameQueue_.reopen();

    // 兜底：没走过 prepareDetector 就直接 start（老调用路径），这里补一次。
    // 但**正常流程应当在「初始化/就绪」阶段就载好** —— 见 prepareDetector 的说明。
    if (!detector_)
        prepareDetector(nullptr);

    th_ = std::thread(&CameraPipeline::loop, this);
}

void CameraPipeline::signalStop()
{
    quit_.store(true);
    frameQueue_.close();   // 唤醒阻塞在 push 的相机回调线程
    // 统计队列由 Aggregator 持有、统一关闭，这里不碰
}

void CameraPipeline::stop()
{
    const bool wasRunning = running_.exchange(false);
    signalStop();
    if (wasRunning && th_.joinable())
        th_.join();
}

// ============ 图像变换（旋转 / 镜像）============

void CameraPipeline::setImageTransform(const ImageTransform& xf)
{
    ImageTransform n = xf;
    n.normalize();   // 非法角度当 0，别让配置里一个脏值把整条链路的图转歪
    const int packed = ((n.rotation / 90) & 0x3) | (n.mirrorH ? 0x4 : 0) | (n.mirrorV ? 0x8 : 0);
    xformPacked_.store(packed, std::memory_order_relaxed);
}

void CameraPipeline::setTriggerMode(bool triggerEnabled)
{
    const bool was = triggerMode_.exchange(triggerEnabled, std::memory_order_relaxed);
    if (was == triggerEnabled)
        return;   // 没变就不记，免得刷屏

    // ★ 模式变更**必须留痕**：它决定"会不会漏检"（触发=每帧都判 / 连续=只留最新），
    //   是个语义级的开关，不是普通参数。用户 2026-09-12：
    //   「触发模式和连续模式，每个相机的状态要严格通报，让其他模块都知道，不然很麻烦」。
    char buf[288];
    std::snprintf(buf, sizeof(buf),
                  "[链路] 相机%d 取帧策略切换 → %s（%s）",
                  index_ + 1,
                  triggerEnabled ? "触发 · 一帧不丢" : "连续 · 只留最新",
                  triggerEnabled ? "每帧都要判，绝不丢帧"
                                 : "算法跟不上时只处理最新帧 —— 调试用，不用于生产");
    coreLog(buf);
}

ImageTransform CameraPipeline::imageTransform() const
{
    const int p = xformPacked_.load(std::memory_order_relaxed);
    ImageTransform xf;
    xf.rotation = ((p & 0x3) * 90) % 360;
    xf.mirrorH  = (p & 0x4) != 0;
    xf.mirrorV  = (p & 0x8) != 0;
    return xf;
}

// 变换一帧并**重建 ImageBuffer**。
//
// ⚠ 必须重建，不能只换 `mat`：`ImageBuffer::width/height/channels` 只在构造时
//   算一次（frame.h），而显示端读的正是 `width/height`（run_page.cpp）。
//   只换 mat 会让宽高**静默不同步**，而且不报错。
static ImageBufferPtr transformImageBuffer(const ImageBufferPtr& in, const ImageTransform& xf)
{
    if (!in)
        return in;
    cv::Mat out;
    xf.apply(in->mat, out);
    if (out.empty())
        return in;
    return std::make_shared<ImageBuffer>(std::move(out));
}

// ============ 相机 SDK 回调线程 ============
void CameraPipeline::onRawFrame(RawFrame&& raw)
{
    const uint64_t arrivalEpoch = resetEpoch_.load();
    // ★ 交付链路的第一站。用户报黑屏时，这里有没有记，直接分界：
    //   记了 = 帧到了流水线（问题在显示/纹理那一侧）；
    //   没记 = 帧根本没到（问题在相机回调或 sink 那一侧）。
    static std::atomic<bool> s_firstLogged[16];
    if (index_ >= 0 && index_ < 16 && !s_firstLogged[index_].exchange(true))
    {
        char buf[224];
        std::snprintf(buf, sizeof(buf),
                      "[链路] 第%d路流水线**收到第一帧**（帧号 %llu，%dx%d）",
                      index_ + 1, static_cast<unsigned long long>(raw.sdkFrameNum),
                      raw.image ? raw.image->width : 0, raw.image ? raw.image->height : 0);
        coreLog(buf);
    }
    // ★ 量「这个回调被堵了多久」。它是相机侧丢帧的直接原因：
    //   回调不返回，SDK 内部缓冲就会溢出 —— 那是架构救不回来的。
    const uint64_t cbT0 = nowNs();

    if (!raw.image)
        return;

    // ---- 丢帧检测：靠帧号连续性，当场就报（第 21 条）----
    // 母工程没有这一步：它靠各算法各自 ++ 轮次号，丢帧要等整轮对不上才发现，
    // 而且一旦错位就永久错位。这里在回调当帧就把缺口抓出来。
    const uint64_t base = baseFrameId_.load();
    if (base == kUnset)
    {
        baseFrameId_.store(raw.sdkFrameNum);
    }
    else if (haveLast_.load())
    {
        const uint64_t last = lastFrameId_.load();
        if (raw.sdkFrameNum > last + 1)
        {
            const uint64_t missed = raw.sdkFrameNum - last - 1;

            // ★★ **什么叫"丢帧"**（用户 2026-09-12 定的口径）：
            //   「真正的丢帧，是**触发了而拿不到图像**才算丢帧」——
            //   触发模式下**一个脉冲一张图**，帧号跳号就意味着一颗料
            //   **过了工位却没被检过**，那是漏检，必须报警。
            //
            //   连续模式**不是**这么回事：相机自己按帧率走，没有人触发，
            //   也就没有"哪颗料被漏检"。那里跳号只是相机自己漏了几帧 ——
            //   值钱的是"知道"，不是"报警"。所以只计数 + 记日志。
            if (!triggerMode_.load())
            {
                // ⚠ **这里不能 return** —— 后面还有显示槽和入队，
                //   一 return 整条链路在连续模式下就断了。
                camGap_.fetch_add(missed);
                // 只记一次，别把日志刷爆（这不是报警）
                static std::atomic<bool> s_gapLogged{false};
                if (!s_gapLogged.exchange(true))
                    coreLog("[连续] 相机自己跳了帧号（**不算丢帧**：连续模式没有触发，"
                            "也就没有漏检）—— 只计数，不报警");
            }
            else
            {
                dropped_.fetch_add(missed);

            // ★ 报警里**直接给出"是不是被我们堵的"** —— 用户 2026-09-12 问：
            //   「主页里的报警『丢帧 帧号』，是**计算不过来的丢帧**还是什么缺 1 帧？」
            //
            //   这条报警的判据是**相机 SDK 自己报的帧号跳号**（nFrameNum），
            //   丢的是**相机侧**的帧，不是我们这边丢的。
            //   而相机侧丢帧最常见的成因，恰恰是**我们的回调被堵住** →
            //   SDK 内部缓冲溢出 → 它自己丢。
            //   所以把「本路回调曾最长阻塞多久」一并写进报警：
            //   超过 20ms 就基本可以断定是"被我们堵的"，没超过就不是我们的锅。
                const uint64_t cbMax = cbMaxUs_.load();
                char buf[320];
                std::snprintf(buf, sizeof(buf),
                          "%s 触发丢帧：帧号 %llu→%llu，缺 %llu 帧"
                          "（**触发了但没拿到图像**，那几颗料没被检过；本路回调曾最长阻塞 %.1f ms%s）",
                          camCfg_.name.c_str(),
                          static_cast<unsigned long long>(last + 1),
                          static_cast<unsigned long long>(raw.sdkFrameNum - 1),
                          static_cast<unsigned long long>(missed),
                          cbMax / 1000.0,
                          (cbMax > 20000ULL) ? " —— 多半是被我们堵的，查算法耗时/队列" : " —— 不是我们堵的");
                g_alarms.raise(AlarmKind::FrameDrop, index_, buf);
            }
        }
        else if (raw.sdkFrameNum <= last)
        {
            // 相机重启或帧号回绕：重置基线，不当成丢帧
            baseFrameId_.store(raw.sdkFrameNum);
        }
    }
    lastFrameId_.store(raw.sdkFrameNum);
    haveLast_.store(true);
    delivered_.fetch_add(1);

    // ★★ 每 100 帧报一次累计（2026-09-15 查「点了开始但**不拍照**」用）。
    //
    //   上面那条「收到第一帧」**只有一次** —— 之后相机是不是**一直**在出图，
    //   日志里根本看不出来。而"不拍照"这个故障要回答的恰恰是这件事：
    //     · 有帧 → 触发是好的，问题在板卡脉冲之后的判定/显示那侧
    //     · 没帧 → **触发没来**（板卡没发脉冲 / 相机不在触发模式 / 线/点位不对）
    //   低频（每 100 帧一行）是刻意的：连续模式 30fps 也就 3 秒一行，
    //   既看得出"还在不在出图"，又不会把日志刷爆。
    {
        const uint64_t n = delivered_.load();
        if (n > 0 && (n % 100) == 0)
        {
            char buf[224];
            std::snprintf(buf, sizeof(buf), "[链路] 相机%d 累计收到 %llu 帧（%s）",
                          index_ + 1, static_cast<unsigned long long>(n),
                          triggerMode_.load() ? "触发模式" : "连续模式");
            coreLog(buf);
        }
    }

    // ---- 业务帧号 = 本相机 FIFO 序号 ----
    // 生产帧在接收时只编号一次；后续图像、判定、FIFO及上报沿用此号。
    // SDK/触发编号只留在底层诊断，不再决定物料身份。预览不消耗生产序号。
    Frame f;
    {
        std::lock_guard<std::mutex> lock(sequenceMutex_);
        if (arrivalEpoch != resetEpoch_.load()) return;
        f.resetEpoch = arrivalEpoch;
        f.production = jobActive_.load();
        f.frameId = f.production ? frameSequence_.fetch_add(1) + 1 : delivered_.load();
    }
    f.roundId = f.frameId;
    f.hostNs      = raw.hostNs;
    f.cameraIndex = index_;
    f.image       = std::move(raw.image);

    // ---- ★ 图像变换（旋转 / 镜像）----
    //
    // ★★ 位置是**硬约束**：必须在**写显示槽之前**（下面那一段）。
    //   显示槽与算法通道（frameQueue_ 里那份）是
    //   **同一个 shared_ptr<const ImageBuffer>**。只改一边就会变成
    //   "画面转了、判定没转" —— 而且两条路各自都"正常"，最难查。
    //   做在这里，显示 / 算法 / ROI 判定 / 保存图像 拿到的是**同一张图**。
    //
    // ★ 恒等变换**原样返回、一个像素都不碰** —— 没开变换就不付任何代价。
    {
        const ImageTransform xf = imageTransform();
        if (!xf.isIdentity())
            f.image = transformImageBuffer(f.image, xf);
    }

    if (f.resetEpoch != resetEpoch_.load()) return;
    // ---- 显示通道：单槽覆盖，永远只留最新一帧 ----
    // 与算法通道完全分离：显示慢了只影响自己，绝不拖住算法，更不会传回相机。
    {
        std::lock_guard<std::mutex> lk(mtx_);
        latest_      = f.image;
        latestRound_ = f.roundId;
        latestFrame_ = f.frameId;
        refreshedAt_ = nowNs();
    }

    // ---- 算法通道：有界队列，满则在这里阻塞（背压）----
    //
    // ★★ **作业没在跑的时候，不要往这个队列里塞。**
    //
    //   这个队列是"满则永久阻塞"的（背压：绝不丢帧，压力传回相机）。
    //   而它的消费者 `loop()` 只在 `start()` 里起 —— 也就是只在**点了「开始」之后**。
    //
    //   链路本身没毛病，坑在**开机后、还没点「开始」**那一段：
    //     连续模式下相机在 open() 里就 StartGrabbing，一直出帧；
    //     没有消费者 → 32 帧（队列深度）之后，相机回调就**永久堵死**在 push 上。
    //     显示槽写在 push 之前，所以画面停在最后一帧 —— 现场是静止白底背光，
    //     **冻住和实时长得一模一样**，根本看不出来。
    //
    //   最恶毒的后果在关机：`MV_CC_StopGrabbing()` 要等这个回调返回，
    //   而它永远不返回 → 点 X 关不掉、再点就"未响应"。
    //
    //   所以：没在跑就只走显示通道。这与"停止之后帧照收、只是不算结果"
    //   是同一个语义（停机时队列已关，push 本来就返回 false 丢掉）。
    if (!running_.load())
        return;

    // ★★ 取帧策略**按模式分流**（用户 2026-09-12）。
    //
    //   触发（现场生产）：有界 + 满则阻塞 —— **一帧不丢**。这是红线，不许动。
    //     压力传回相机（相机侧丢帧报警），而不是我们这边堆积。
    //
    //   连续（调试 / 看现场）：**只留最新帧**，绝不阻塞。
    //     那里算法跟不上出图时，回头处理 32 帧前的旧图毫无意义 ——
    //     要的是"当前这一帧"，而且堵住回调会让相机也跟着丢帧。
    //     代价说清楚：**中间那些帧算法根本没看过**，所以只能用于调试，
    //     不能用于生产（现场生产用的是硬触发，走上面那条）。
    if (jobActive_.load() && triggerMode_.load())
    {
        // 背压计数要在**进队列之前**判断。用「push 耗时 > 阈值」的写法会漏掉最严重的情况：
        // 下游彻底停住时这个 push 永远不返回，耗时型计数一次都加不上，
        // 界面上就会显示"零背压"——恰恰是最堵的时候看起来最健康。
        if (frameQueue_.size() >= frameQueue_.capacity())
            backpressure_.fetch_add(1);

        if (!frameQueue_.push(std::move(f)))
            return; // 队列已关闭，停机中
    }
    else
    {
        // ★ 试算（作业没在跑）或连续模式：**只留最新**，绝不阻塞。
        //   试算尤其不能阻塞 —— 一旦把相机回调堵住，画面就先卡了。
        size_t discarded = 0;
        if (!frameQueue_.pushLatest(std::move(f), &discarded))
            return; // 队列已关闭，停机中
        // ★ 丢了几条就记几条 —— 静默丢帧是这个工程最忌讳的事。
        //   它和 `dropped`（相机侧丢帧）分开：那个是故障，这个是调试模式下的取舍。
        if (discarded > 0)
            decimated_.fetch_add(discarded);
    }

    const uint64_t cbUs = (nowNs() - cbT0) / 1000ULL;
    if (cbUs > cbMaxUs_.load())
        cbMaxUs_.store(cbUs);
    if (cbUs > 20000ULL)   // 20ms 以上记一次：这就是"把相机堵住了"
        cbSlow_.fetch_add(1);
}

// ============ 流水线工作线程 ============
void CameraPipeline::loop()
{
    Frame f;
    while (!quit_.load())
    {
        // ★★ 等帧**带超时**（2026-09-21）—— 只为了"**没有帧的时候也能把「加载模型」做掉**"。
        //
        //   原来这里是 `pop(f)` **死等**：延迟重载挂在下面（帧来了才执行），
        //   而硬触发模式下**板卡不动就没有帧** → 点了「加载模型」要等到
        //   点开始之后的第一帧才真载（界面上就是"点了没反应"，而且开始那几帧
        //   全被载引擎+预热占掉）。用户 2026-09-21 把要求说死了：
        //   「我点击加载模型，**无论有没有换新的模型**，都要更新和预热一次」。
        //
        //   ⚠ 帧正常来时 `popFor` **立刻返回**（条件变量，不是轮询）→
        //     生产链路那条路一个字节都没变，只是多了一个"空转时"的入口。
        if (!frameQueue_.popFor(f, 20))
        {
            if (quit_.load())
                break;   // 队列已关闭且排空
            // 空转：有挂着的重载就**现在**做掉（含预热），不必等帧
            if (reloadPending_.exchange(false))
                rebuildDetectorAndWarmUp();
            continue;
        }

        if (f.resetEpoch != resetEpoch_.load()) continue;
        const uint64_t t0 = nowNs();

        AlgorithmConfig algo;
        {
            std::lock_guard<std::mutex> lk(algoMtx_);
            algo = algo_;
        }

        // 延迟重载：界面点了「加载模型」的话，在这里（工作线程里）重建检测器。
        // 放在循环开头、拿到 algo 之后，既不会与上一轮的推理抢对象，
        // 又能拿到最新的配置。
        //
        // ⚠ 具体做什么**都在 `rebuildDetectorAndWarmUp()` 里**（重建 + 记状态 + 预热）——
        //   空转那条路（上面 20ms 超时）走的是**同一个函数**，两处不能各写一份，
        //   否则"点了加载模型到底做了什么"就有两种答案。
        if (reloadPending_.exchange(false))
            rebuildDetectorAndWarmUp();

        // ---- 一级级往下：检测 → 类别过滤 → ROI 判定 ----
        // 三段分开：检测器可换（桩/ONNX/TensorRT），过滤与 ROI 是纯逻辑，所有后端共用。
        std::vector<Detection> raw;
        std::vector<Detection> accepted;
        std::vector<FilteredDetection> filtered;   // 逐框：通过没通过、为什么（给界面叠加用）
        FrameDecision decision;

        if (!algo.enabled)
        {
            // ★★★ 2026-10-19（用户口径）：**一个相机触发就只有一个结果：OK 或 NG**。
            //   没勾算法的那台按口径"**直接算 OK**" ⇒ 这里必须显式给 Ok。
            //   （原来只写 reason、state 停在默认的 `Invalid`，再靠参与位挡掉；
            //     现在不留第三种状态，少一条要靠下游兜底的路径。）
            decision.state  = ResultState::Ok;
            decision.reason = "algorithm_disabled";
        }
        else
        {
            std::string inferErr;
            const bool inferOk = (detector_ && f.image)
                                     ? detector_->infer(*f.image, algo, raw, &inferErr)
                                     : false;
            if (!inferOk)
            {
                // ★ 推理失败**不等于**"这一帧没有目标"。
                //   照原样把空框往下走，ROI 会落到「无目标 → 按 noObjectPolicy」，
                //   默认就判成 OK —— 推理挂了却发 OK，是产线上最不该有的失败模式。
                //
                // ★★★ 2026-10-19（用户口径）：**不再有 Invalid 这种结果** ——
                //   一个触发只产出一个结果，要么 OK、要么 NG。
                //   "**算不出来 ⇒ NG**"（参与测量却给不出判定，就是不能算合格）。
                //   报警照旧保留：操作员必须知道"这是判不了，不是真超差"。
                decision.state  = ResultState::Ng;
                decision.reason = inferErr.empty() ? "infer_failed" : inferErr;
                g_alarms.raise(AlarmKind::InferError, index_,
                               camCfg_.name + " 推理失败（按口径算 NG）：" + decision.reason);
            }
            else
            {
                // ★ 把**逐框的通过/拒绝原因**一并留下来（第四个参数），
                //   界面叠加时要画"哪些框被过滤掉了、为什么" —— 调参全靠它。
                filterDets(raw, algo.classRules, accepted, &filtered);
                // 第三参传类别过滤表：**没配 ROI 时的整幅判定**要靠它查
                // 每个检出的类别有没有被勾成「OK 类」（见 ClassFilterRule::okClass）。
                decision = evaluateFrame(algo.rois, algo.classRules, accepted);
            }
        }

        // 桩算法耗时注入（用来演示背压传导），真实推理时不会再睡
        if (cfg_.algoDelayUs > 0)
            std::this_thread::sleep_for(std::chrono::microseconds(cfg_.algoDelayUs));

        // 复位时正在计算的旧帧，不得覆盖本轮判定槽、计数或进入新FIFO。
        if (f.resetEpoch != resetEpoch_.load()) continue;
        const uint64_t costUs = (nowNs() - t0) / 1000ULL;
        lastCostUs_.store(costUs);
        processed_.fetch_add(1);

        // ★★ 写"判定槽" —— 给界面按帧号配对用。
        //   关键：**连这一帧的图像一起带上**。这样"跟随判定"模式下界面
        //   显示的就是"判的这一帧"，永远不会出现 A 帧结论画在 B 帧上。
        {
            std::lock_guard<std::mutex> lk(judgedMtx_);
            judged_.frameId   = f.frameId;
            judged_.roundId   = f.roundId;
            judged_.image     = f.image;
            judged_.boxes     = std::move(filtered);
            judged_.state     = decision.state;
            judged_.reason    = decision.reason;
            judged_.costUs    = costUs;
            judged_.hasOutput = cfg_.isOutput;
        }

        ProcessedResult r;
        r.roundId       = f.roundId;
        r.frameId       = f.frameId;
        r.cameraIndex   = index_;
        r.costUs        = costUs;
        r.hasOutput     = cfg_.isOutput;
        r.image         = f.image;
        r.state         = decision.state;
        r.reason        = decision.reason;
        r.rawCount      = static_cast<int>(raw.size());
        r.acceptedCount = static_cast<int>(accepted.size());
        r.roiCount      = static_cast<int>(decision.roiEvaluations.size());

        // ★ 按类别小计（给统计页的「按缺陷类别」）—— 只统计**通过过滤**的框。
        //   同一类别在 0~3 个框里线性找一下就行，不值得为它上 map。
        for (const Detection& d : accepted)
        {
            bool merged = false;
            for (auto& kv : r.classHits)
            {
                if (kv.first == d.className) { ++kv.second; merged = true; break; }
            }
            if (!merged)
                r.classHits.emplace_back(d.className, 1);
        }

        // ★★ **只有作业在跑时才进统计队列**。
        //   试算（没点「开始」）只更新判定槽给界面看，**不计数、不触发轮次、不吹料** ——
        //   否则调算法的时候统计就被搅了，而且结果队列还会被灌满把工作线程堵死。
        if (!f.production || !jobActive_.load() || f.resetEpoch != resetEpoch_.load())
            continue;

        if (resultSink_)
            resultSink_(r);

        // ★★ 2026-09-21 吹气模式 A/B：**判完就上报板卡**（官方手册 §3.6 的"图像处理回调"）。
        //   放在入队**之前**：统计队列的背压（满了会阻塞）绝不能把上报拖晚 ——
        //   板卡的件号计数与"结果处理时间"是硬时限，晚了就挂到隔壁颗料上去了。
        //   ★ Invalid（算不出来）也照报，由 Runtime 决定按 NG 上报（模式 B 里板卡
        //     没有"不计票"这一说，绝不能让它悄悄过去）。
        // A save callback may span a reset; recheck before board/FIFO submission.
        if (f.resetEpoch != resetEpoch_.load()) continue;
        if (verdictSink_)
            verdictSink_(index_, f.roundId, decision.state);

        // 只写入本台相机的独立结果 FIFO，其他相机不会共用这个队列。
        // 队列满则阻塞在这里（背压）；队列已关闭说明停机了，直接退出。
        if (!resultEnqueue_ || !resultEnqueue_(std::move(r)))
            break;

        // 末相机先入自己的 FIFO，再在本工作线程同步归总一组并发送总结果。
        if (cfg_.isOutput && roundDone_)
            roundDone_(index_, f.roundId);
    }
}

// ============ 访问器 ============
ImageBufferPtr CameraPipeline::latestImage() const
{
    std::lock_guard<std::mutex> lk(mtx_);
    return latest_;
}

uint64_t CameraPipeline::latestFrameId() const
{
    std::lock_guard<std::mutex> lk(mtx_);
    return latestFrame_;
}

JudgedFrame CameraPipeline::latestJudged() const
{
    std::lock_guard<std::mutex> lk(judgedMtx_);
    return judged_;   // 值拷贝：界面拿到的是**自洽的一份**，用的时候不会被工作线程改
}

uint64_t CameraPipeline::latestRoundId() const
{
    std::lock_guard<std::mutex> lk(mtx_);
    return latestRound_;
}

uint64_t CameraPipeline::refreshedAtNs() const
{
    std::lock_guard<std::mutex> lk(mtx_);
    return refreshedAt_;
}

CameraPipeline::Stats CameraPipeline::stats() const
{
    Stats s;
    s.delivered    = delivered_.load();
    s.dropped      = dropped_.load();
    s.processed    = processed_.load();
    s.backpressure = backpressure_.load();
    s.decimated    = decimated_.load();
    s.camGap       = camGap_.load();
    s.queueDepth   = frameQueue_.size();
    s.lastFrameId  = frameSequence_.load();
    s.lastCostUs    = lastCostUs_.load();
    s.callbackMaxUs = cbMaxUs_.load();
    s.callbackSlow  = cbSlow_.load();
    s.resultDepth  = resultDepth_ ? resultDepth_() : 0;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        s.lastRoundId = latestRound_;
    }
    return s;
}

} // namespace yj
