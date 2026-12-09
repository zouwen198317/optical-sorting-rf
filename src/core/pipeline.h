#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "core/alarm.h"
#include "core/algorithm_config.h"
#include "core/bounded_queue.h"
#include "core/camera/camera.h"
#include "core/frame.h"
#include "core/infer/detector.h"

namespace yj {

// 单相机流水线（第 7 条：回调驱动，一级级往下驱动算法与显示）。
//
//   相机 SDK 回调线程            本流水线工作线程
//        onRawFrame()                 loop()
//          ├ 查丢帧 → 报警              ├ 取帧
//          ├ 打 roundId                ├ 跑算法（本期是桩）
//          └ push 到有界队列 ────────►  ├ 结果入结果队列
//            (满则阻塞 = 背压)          ├ 发布最新帧给显示（覆盖式，允许丢）
//                                       └ 末相机：通知聚合器本轮完成
//
// 「不丢帧」与「不堵显示」是两条独立通道：
//   - 算法通道：有界队列 + 阻塞 = 不丢，压力传回相机
//   - 显示通道：单槽覆盖 = 永远只留最新一帧，慢了就跳，绝不拖住算法
class CameraPipeline {
public:
    struct Config {
        // 算法通道队列深度。这是**帧的交接缓冲**，不是积压缓冲 ——
        // 只要算法跟得上，它常年是 0~1。真正会积压的是结果队列。
        size_t queueCapacity = 32;

        // 结果队列深度。★ 不能小。
        // 现场从第一台相机到最后一台相机之间可能隔着**约 300 颗料**，
        // 也就是说 1 号相机算完的那一颗，要在队列里等将近 300 轮才轮到
        // 末相机来汇总。队列比这小，1 号相机的工作线程就会被堵住，
        // 而它一堵，压力会一路传回相机回调 —— 整条线一起停。
        // 所以默认按 300 给。
        size_t resultCapacity = 300;

        int    algoDelayUs   = 0;    // 桩算法耗时，用来演示背压传导
        bool   isOutput      = false;// 末相机：算完触发统计
    };

    CameraPipeline(int index, CameraConfig camCfg, Config cfg);
    ~CameraPipeline();

    CameraPipeline(const CameraPipeline&)            = delete;
    CameraPipeline& operator=(const CameraPipeline&) = delete;

    // ---- 相机 SDK 回调线程调用 ----
    void onRawFrame(RawFrame&& raw);

    // ---- 生命周期 ----
    // ★ 预加载检测器（载模型）。**必须由「初始化/就绪」阶段调，不要留给首帧**。
    //
    // 为什么：TensorRT 引擎首次载入要**几秒**。若留到 start() 里现载，
    // 那几秒里工作线程还没开始取帧，帧队列被灌满 → 回调阻塞 → **相机 SDK 内部缓冲溢出 → 丢帧**。
    // 实测首跑丢过 10 帧（两台相机在同一帧号上一起丢，是典型的"被我们堵住"），
    // 之后几跑都是 0 —— 差别就在引擎是不是冷的。
    // 拆出"就绪"阶段之后，这几秒发生在**取流之前**，物理上不可能再引起丢帧。
    bool prepareDetector(std::string* error = nullptr);
    bool detectorReady() const { return detector_ != nullptr; }

    void start();   // 重置帧号基线并启动工作线程
    void stop();

    // 只关队列 + 置退出位，**不 join**。
    // 停机必须先调它、再停相机：相机回调线程可能正阻塞在 frameQueue_.push() 上，
    // 若先 join 相机就会死等；关掉队列把 push 唤醒返回，相机线程才能退出来。
    void signalStop();

    // ---- 显示通道：最新一帧（覆盖式）----
    ImageBufferPtr latestImage() const;
    uint64_t       latestRoundId() const;
    // ★ 显示槽里那一帧的**帧号** —— 界面靠它判断"画面上这一帧判完了没有"
    uint64_t       latestFrameId() const;

    // ---- ★ 判定通道：最近"判完"的那一帧（覆盖式单槽）----
    //
    // 与显示槽是**两条独立的路**：连续模式下算法跟不上出图时，两者不是同一帧。
    // 界面必须按 frameId 配对，绝不能把最近一次判定画在最新一帧上。
    JudgedFrame latestJudged() const;
    uint64_t       refreshedAtNs() const;

    // ★ **检测器建过几次**（2026-09-15 加，为了钉住一个现场坑）。
    //
    //   正常应当**只建一次**（开机/准备阶段那次，见 prepareDetector）。
    //   次数的意义：**多一次就是"又在别的时候载了一次模型"** ——
    //   用户 2026-09-15 现场就是"点开始之后第一帧又载一次 + 预热一次"，
    //   那几帧全被占掉（表现：前几张没框 → 第 4、5 帧一下子框很多）。
    //   ⚠ 这是"静默"的：载两次也能跑，只是开始那一刻多花 ~1 秒（4 台还抢 GPU）。
    int detectorBuildCount() const { return detectorBuilds_.load(); }

    // 有没有挂着的"待重载"（诊断/测试用）。正常在**准备阶段之后**必须是 false ——
    // 挂着就意味着它会在第一帧（= 点开始那一刻）才执行一次载模型+预热。
    bool reloadPending() const { return reloadPending_.load(); }

    // ---- 统计通道 ----
    // 没有相机同步。判定写入本相机独立FIFO，归总各取一条最老结果。
    // 流水线自己不持有结果队列。
    using ResultEnqueueSink = std::function<bool(ProcessedResult&&)>;
    using ResultDepthSink = std::function<size_t()>;
    void setResultQueue(ResultEnqueueSink enqueue, ResultDepthSink depth)
    {
        resultEnqueue_ = std::move(enqueue);
        resultDepth_ = std::move(depth);
    }
    // 保留旧调用接口；业务编号已统一为本相机frameSequence_，不再用脉冲基准。
    void setTriggerBase(std::atomic<uint64_t>* base) { trigBase_ = base; }

    // 末相机算完一轮的通知（聚合器注册）
    using RoundDoneSink = std::function<void(int cameraIndex, uint64_t roundId)>;
    void setRoundDoneSink(RoundDoneSink sink) { roundDone_ = std::move(sink); }

    // ★★ 2026-09-21 吹气模式 A/B：**每台相机一判完就把结果交给板卡**。
    //
    //   官方手册 §3.6（高速自动筛选卡编程手册）明确要求：图像处理结果要
    //   「**在图像处理回调函数中**调用」`Set_Camera_Result_*` 通知板卡 ——
    //     · 模式1（B）：板卡自己按每台结果综合，然后吹气（我们不用再发吹气指令）；
    //     · 模式0（A）：它把**板卡的件号**推起来，我们再按件号发吹气指令。
    //   现场症状（光纤在涨、吹气恒 0）的根因就是我们**从来没走这条通道**。
    //
    //   ⚠ 只在 `jobActive_`（作业在跑）时调：试算/连续模式只给界面看，**不发板卡** ——
    //     否则调参数时板卡会被灌进一堆没有对应实物的结果。
    //   ⚠ 在**入统计队列之前**调：队列背压（满了会阻塞）不能把上报拖晚，
    //     板卡的"件号计数 + 结果处理时间窗"是硬时限，晚了就挂到隔壁颗去了。
    //   ★★ 2026-09-21：参数里加**轮次号** —— 吹气模式 A（模式0）的吹气指令用的是
    //     **板卡的件号**，而"这条结果属于哪一轮"只有我们这边知道（见 motion/piece_sync.h）。
    using VerdictSink = std::function<void(int cameraIndex, uint64_t roundId, ResultState state)>;
    void setVerdictSink(VerdictSink sink) { verdictSink_ = std::move(sink); }

    using ResultSink = std::function<void(const ProcessedResult& result)>;
    void setResultSink(ResultSink sink) { resultSink_ = std::move(sink); }

    // ---- ★★ 「已经载好的检测器，是不是**这份配置**建的」----
    //
    // 为什么需要它（2026-09-15 现场定位到的真 bug）：
    //   `Runtime::rebuild()` 建完流水线，末尾就 `applyAlgorithmPreview()`，
    //   而它会 `p->start()` —— `start()` 里有兜底 `if (!detector_) prepareDetector()`。
    //   可是开机顺序是：
    //       ① loadConfig(camera.xml)   ← **这一步才 rebuild()**
    //       ② 之后才 loadConfig(algorithm.xml)
    //   于是**检测器是拿"还没读到算法配置"的默认值建的**；等配置读进来、
    //   `setAlgorithmConfig()` 把它推下来时，`prepareDetector()` 见
    //   `detector_` 已经存在就**直接 return true** —— 那个默认值建的检测器
    //   **再也换不掉了**。（`setUseRealCameras(true)` 在 `initializeAll` 里
    //   因为值没变直接 return，所以不会第二次 rebuild 救回来。）
    //
    //   以前看不出来，是因为 `makeDefaultAlgorithm()` 里写死的默认模型路径
    //   **正好就是 测试机上那个模型** —— 拿默认值建反而能载上，问题被掩盖了。
    //   2026-09-15 那条默认路径清空之后，这条路立刻变成「回退到内置演示」，
    //   而且**点「加载模型」也救不回来**（同一个 early-return）。
    //
    // 判据只取**换模型才有意义的三个字段**：阈值 / ROI / 类别规则改了
    // **不该重载引擎**（载一次要几秒，改个阈值就重载是不可接受的）。
    struct DetectorKey {
        std::string modelPath;
        int         backend       = 0;
        bool        modelUnloaded = false;
        bool operator==(const DetectorKey& o) const
        {
            return modelPath == o.modelPath && backend == o.backend &&
                   modelUnloaded == o.modelUnloaded;
        }
    };

    // ---- 诊断 ----
    struct Stats {
        uint64_t delivered    = 0;  // 相机交上来的帧数
        uint64_t dropped      = 0;  // 检测到的丢帧数（累计）
        uint64_t processed    = 0;  // 已跑完算法的帧数
        uint64_t backpressure = 0;  // 因队列满而被阻塞的次数
        // ★ 连续模式下**被"只留最新"策略主动跳过**的帧数（触发模式恒为 0）。
        //   它和 `dropped`（相机侧丢帧）是两回事，要分开看：
        //   dropped 是**故障**（要查），decimated 是**调试模式下有意的取舍**。
        uint64_t decimated   = 0;
        // ★ 连续模式下**相机自己跳号**的帧数。它**不是丢帧** ——
        //   连续模式没有脉冲，没有人"触发"，也就没有"哪颗料被漏检"这回事
        //   （用户 2026-09-12：「真正的丢帧，是**触发了而拿不到图像**才算」）。
        //   只计数 + 记日志，**不报警**。
        uint64_t camGap      = 0;
        // ★ 相机回调（onRawFrame）里花掉的最长时间 —— 也就是「相机被我们堵了多久」。
        //   堵久了 SDK 内部缓冲会溢出，表现为**相机侧丢帧**（帧号跳号），
        //   而那个丢帧架构救不回来（只能靠处理够快，这是物理约束）。
        uint64_t callbackMaxUs = 0;
        uint64_t callbackSlow  = 0;  // 超过 20ms 的次数
        size_t   queueDepth   = 0;
        size_t   resultDepth  = 0;
        uint64_t lastFrameId  = 0;
        uint64_t lastRoundId  = 0;
        uint64_t lastCostUs   = 0;
    };
    Stats stats() const;

    int                 cameraIndex()  const { return index_; }
    const CameraConfig& cameraConfig() const { return camCfg_; }

    void resetBaseline();

    // ---- ★ 图像变换（旋转 / 镜像）----
    // 界面线程/后台线程调用，相机回调线程读。打包成一个原子量，**无锁**：
    // 回调线程每帧都要读它，不能在那里加锁。
    void          setImageTransform(const ImageTransform& xf);
    ImageTransform imageTransform() const;

    // ★ 这一路是**触发**还是**连续** —— 决定算法通道的取帧策略：
    //   触发（现场生产）：有界 + 满则阻塞，**一帧不丢**（红线）
    //   连续（调试/看现场）：只留最新帧，绝不阻塞、绝不把相机堵住
    //
    // ⚠ 必须由 Runtime 在相机配置变更时下发：`camCfg_` 是**建流水线时**拷的，
    //   用户在相机页切模式不会自动更新它 —— 不同步的话切了模式策略还是旧的。
    void setTriggerMode(bool triggerEnabled);
    bool triggerMode() const { return triggerMode_.load(); }

    // ★★ 「作业是否在跑」—— 决定**判定结果要不要进统计**。
    //
    //   为什么要跟"工作线程在不在"分开：
    //   用户 2026-09-12 实测反馈：「算法也打开启用了，为什么看不到 NG 或 OK，
    //   只显示本帧尚未判定」—— 因为推理跑在**工作线程**里，而那个线程原来只在
    //   点「开始」时才起来。**调算法不该逼人先把整条链路启动起来。**
    //
    //   现在：工作线程随相机打开就起来（试算用），但**只有作业在跑时**
    //   判定才进统计队列、才触发轮次 —— 试算不计数、不吹料。
    void setJobActive(bool v) { jobActive_.store(v, std::memory_order_relaxed); }
    bool jobActive() const { return jobActive_.load(); }

    // 本相机的算法配置（模型/阈值/类别过滤/ROI）。运行中可换。
    void setAlgorithmConfig(const AlgorithmConfig& cfg);
    const AlgorithmConfig& algorithmConfig() const;

    // 重新载入模型（界面上的「加载模型 / 卸载」）。
    //
    // ★ 走**延迟重载**：这里只挂一个标志，真正的重建由工作线程在下一轮循环开头做。
    //   直接在界面线程里换 detector_ 会与正在推理的工作线程抢同一个对象 —— 那是数据竞争，
    //   而它的表现是随机的崩溃或脏结果，最难查的一类。
    void requestReloadDetector() { reloadPending_.store(true); }

    // ★ 在**没有运行**的时候立刻把模型换掉（界面点「加载模型」时用）。
    //
    //   为什么需要它：延迟重载的标志是**工作线程**在 loop() 开头消费的，
    //   而 loop() 只在 start()（点了「开始」）里起线程 ——
    //   于是"开机后没点过开始就点加载模型"，标志挂了**永远没人消费**，
    //   模型根本没载，界面却已经报成功。
    //
    //   ⚠ 只在**没在跑**时用：那会儿工作线程不存在，detector_ 没有并发访问者。
    //     正在跑就退回到 requestReloadDetector（交给工作线程），
    //     绝不与正在推理的线程抢对象（那是数据竞争，表现是随机崩溃/脏结果）。
    bool reloadDetectorNow(std::string* error = nullptr);

    // ★★ 重建检测器 + **预热**。`loop()` 里两条路都走它（有帧那条、空转那条）——
    //    "点一次「加载模型」就重载一次"这件事必须**只有一个实现**，否则两条路会走岔。
    //
    //   ⚠ 只能在**工作线程自己**里调（它要换 `detector_`）。界面线程那条路是
    //     `reloadDetectorNow()`（工作线程没在跑时才敢就地换）。
    void rebuildDetectorAndWarmUp();

    bool isRunning() const { return running_.load(); }

    // ---- ★ 模型状态（供界面显示）----
    //
    // ★ 用**枚举**，不要靠字符串前缀嗅探。原来界面是
    //   `st.rfind("加载失败",0)==0` 判色 —— 文案一改就全错；
    //   而且"正在加载"这个状态**根本不存在**（引擎要载几秒，那几秒界面显示的是旧状态）。
    enum class ModelState {
        NotLoaded,     // 没配模型 / 还没载
        Loading,       // 正在载（几秒级，界面要看得出来）
        Loaded,        // ★ 载好了 —— **指的是真引擎**（.trt / .engine 那条路）
        // ★★ 回退到**内置演示（桩）**：链路能跑，但**没有真模型在跑**，
        //    画面上的框是桩**造出来的演示目标**（defect_crack / defect_blob …）。
        //
        //    为什么必须单独一个状态（用户 2026-09-15 现场）：
        //    「**提示模型已加载**，但运行的时候画面上那么多 defect_crack 0.15…
        //      **我都没有这些类型**」。原来桩（非空指针）也报 `Loaded`，
        //    于是绿徽标写着"模型已加载"、屏幕上跑的是演示数据 —— 报得跟事实相反。
        //    ⚠ 它**不算"模型就绪"**（见 Runtime::prepare 的 modelsReady）。
        BuiltinDemo,
        Failed,        // 载失败（详细原因见 message）
    };
    ModelState modelState() const;
    // 人类可读的一行（已含状态本身），界面直接显示
    std::string detectorStatus() const;

    // ★ 本模型实际用的类别名（来自检测器读的那一份，不是界面自己再读一遍的）。
    //   读不到时为空 —— 界面据此提示「类别未知」。
    std::vector<std::string> detectorClassNames() const;
    // 当前检测器的后端名（"stub" / "TensorRT" / "-"）
    std::string detectorBackend() const;

private:
    void loop();

    int          index_;
    CameraConfig camCfg_;
    Config       cfg_;

    BoundedQueue<Frame> frameQueue_;

    // 仅本相机的结果 FIFO（由 Aggregator 持有，Runtime 接上）。
    // 满了就阻塞，压力顺着「本相机结果 FIFO → 帧队列 → 相机回调」传回去。
    ResultEnqueueSink resultEnqueue_;
    ResultDepthSink resultDepth_;

    mutable std::mutex mtx_;
    ImageBufferPtr     latest_;
    uint64_t           latestRound_  = 0;
    uint64_t           latestFrame_  = 0;   // 显示槽那一帧的帧号（配对用）
    uint64_t           refreshedAt_  = 0;

    // 判定槽（工作线程写、界面线程读）
    mutable std::mutex judgedMtx_;
    JudgedFrame        judged_;

    std::thread       th_;
    std::atomic<bool> quit_{false};
    std::atomic<bool> running_{false};

    // 本相机唯一的生产帧/FIFO序号。开始、清零时置0；第一张生产帧为1。
    std::atomic<uint64_t> frameSequence_{0};
    std::mutex sequenceMutex_; // 仅保护业务取号与复位；不包算法、存图、板卡调用
    std::atomic<uint64_t> resetEpoch_{0};
    // SDK 帧号基线仅用于底层跳帧诊断，不作为业务帧号。
    std::atomic<uint64_t> baseFrameId_{kUnset};
    std::atomic<uint64_t> baseTrigId_{kUnset};
    // ★ 全机共用的脉冲基准（见 setTriggerBase 的说明）—— 由 Runtime 持有并下发。
    std::atomic<uint64_t>* trigBase_ = nullptr;
    std::atomic<uint64_t> lastFrameId_{0};
    std::atomic<bool>     haveLast_{false};

    std::atomic<uint64_t> delivered_{0};
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> processed_{0};
    std::atomic<uint64_t> backpressure_{0};
    std::atomic<uint64_t> decimated_{0};     // 连续模式下"只留最新"跳过的帧数
    std::atomic<uint64_t> camGap_{0};        // 连续模式下相机自己跳号的帧数（不算丢帧）
    std::atomic<bool>     triggerMode_{true};// 触发(true) / 连续(false) —— 取帧策略由它决定
    std::atomic<bool>     jobActive_{false}; // 作业在跑 = 判定进统计；false = 只是试算
    std::atomic<uint64_t> lastCostUs_{0};
    std::atomic<uint64_t> cbMaxUs_{0};
    std::atomic<uint64_t> cbSlow_{0};

    RoundDoneSink roundDone_;
    VerdictSink   verdictSink_;
    ResultSink    resultSink_;

    // 本相机的算法：检测器 + 配置。检测器只跑在 loop 线程里，不用加锁；
    // 配置可能被界面线程改，用算法配置的读写各自持锁拷一份。
    std::unique_ptr<IDetector> detector_;
    mutable std::mutex         algoMtx_;
    AlgorithmConfig            algo_;

    // 建 detector_ 时用的那份"换模型才有意义"的字段（见上面 DetectorKey 的说明）。
    // `haveBuilt_` = 建过；没有它就没法区分"还没建"和"建了、但 key 恰好等于默认值"。
    DetectorKey builtKey_;
    bool        haveBuilt_ = false;
    static DetectorKey keyOf(const AlgorithmConfig& a);
    // 建完检测器统一记一笔（三个建的地方都走它，别各写各的）
    void noteDetectorBuilt(const AlgorithmConfig& a);

    // ★★ **预热**：拿一张和画面同尺寸的黑图先跑一次推理。
    //
    //   用户 2026-09-15：「加载成功模型，**内部用一样大小的图像，预热模型**，
    //   这些都在**准备阶段**，只有这些都做了才能说准备好」。
    //
    //   为什么必须预热：**引擎载上 ≠ 第一帧不卡**。第一次 `infer` 还要付
    //   CUDA 上下文创建 / cuDNN 选核 / 显存分配 的钱（而且是**按形状**选的），
    //   不预热那笔钱就摊在**第一颗料**上 —— 现场就是"点开始卡一下、
    //   然后一下子又不堵了"。在准备阶段付掉，产线上就看不出来。
    void warmUpDetector(const AlgorithmConfig& algo);

    std::atomic<bool> reloadPending_{false};
    // "检测器建过几次" —— 只在 noteDetectorBuilt 里 +1（三个建的地方都走它）。
    std::atomic<int>  detectorBuilds_{0};

    // 图像变换，打包成一个整数：
    //   位 0-1 = rotation/90（0..3）、位 2 = mirrorH、位 3 = mirrorV
    // 用原子量而不是加锁：相机回调线程每帧都要读，那里不能有锁。
    std::atomic<int> xformPacked_{0};
    // 载入状态：状态机 + 一行文案 + 类别名快照，都在 statusMtx_ 下读写。
    // 类别名**存快照**而不是每次去问 detector_：detector_ 归工作线程所有，
    // 界面线程直接读它会与"正在换检测器"撞车（数据竞争）。
    void setModelStatus(ModelState st, const std::string& msg, const std::vector<std::string>& cls);
    // 载入结束后统一记状态（成功/失败两条路共用一份拼装逻辑）
    void recordDetectorResult(const IDetector* det, const std::string& err);
    mutable std::mutex statusMtx_;
    ModelState         modelState_ = ModelState::NotLoaded;
    std::string        detectorStatus_;   // 最近一次载入的结果（成功/失败原因）
    std::vector<std::string> detectorClassNames_;

    static constexpr uint64_t kUnset = ~0ULL;
};

} // namespace yj
