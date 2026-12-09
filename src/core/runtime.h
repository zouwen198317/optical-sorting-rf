#pragma once

#include <atomic>
#include <deque>
#include <mutex>
#include <vector>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "core/aggregator.h"
#include "core/result_sequence_monitor.h"
#include "core/algorithm_config.h"
#include "core/camera/camera.h"
#include "core/image_save_service.h"
#include "core/pipeline.h"
#include "core/trigger_bus.h"
#include "motion/motion_client.h"
#include "motion/motion_watchdog.h"   // AutoRestartAfterBlowStuck（纯逻辑，可单测）

namespace yj {

// 运行时总装：相机 → 每条流水线 → 聚合器 → 运控。
// UI 只跟它打交道，不直接碰线程细节。
class Runtime {
public:
    static Runtime& get();

    // 按现场拓扑建一套：N 台相机，最后一台是带输出相机
    void buildDefaultRig(int cameraCount = 5);
    void shutdown();

    // ★ 设置"哪一台是带输出相机"。**必须走这里**，不要在界面上直接改
    //   `cameraConfigMutable(i).hasOutput`：
    //   `rebuild()` 会用 `outputs_` **反向覆盖** camCfgs_[i].hasOutput，
    //   直接改配置的话，下一次重建（加/删相机、读配置）就把它**悄悄抹掉**，
    //   而界面上勾还是勾着的。
    //
    // 顺带强制**唯一**（勾一台，其余自动取消）——原来界面允许勾两台，
    // 那会让同一轮被触发两次统计。至少保留一台，否则统计没有触发源。
    //
    // ⚠ 不重建链路：流水线的 isOutput 是**建的时候**定的，
    //   要「保存参数 + 重开软件」才真正换过来（界面上会提示）。
    void setCameraHasOutput(int index, bool v);

    // ★★ **全机模式总开关**（运行页那个「做工模式」）—— 用户 2026-09-12：
    //   「运行页要有个做工总开关：连续模式 / 触发模式（默认硬件触发）的切换，
    //    **是切换所有相机**」。
    //
    //   触发 = 做工（板卡脉冲 → 相机硬触发，**一帧不丢**）；
    //   连续 = 不生产（相机自己按帧率出图，只留最新）。默认**触发**。
    void setAllCamerasTriggerMode(bool triggerEnabled);
    // 是不是**所有**相机都在触发模式（有一台不是就返回 false，界面据此显示"混合"）
    bool allCamerasTriggerMode() const;

    // ---- ★ 分步退出（运行页那个「退出」按钮走这里）----
    //
    // 用户 2026-09-12：「能否有一个明显的退出按钮，释放资源等等，不然就卡死一样」。
    //
    // 为什么要分步：一次性拆完要阻塞好几秒（join 流水线线程、停相机、断子进程），
    // 窗口在这期间**不泵消息** —— 用户看到的就是"卡死"。
    // 拆成 5 步之后，界面每帧只做一步，并且能把"正在关哪一步"画在屏幕上。
    //
    // ⚠ **顺序不能乱**（每一步都和 shutdown() 共用同一份实现，不会两处走偏）：
    //     先停后台下发线程 → 再停作业 → 再停相机 → 再断运控 → 最后拆容器。
    static constexpr int kShutdownSteps = 5;
    void shutdownStep(int i);

    // ---- ★ 两段式：先「初始化/就绪」，再「开始」----
    //
    // 用户要的流程：**打开软件 → 一切都加载/打开/就绪 → 点开始 → 正式工作**
    //（运控转 → 硬触发 → 拍照 → 算法 → 显示）。
    //
    // 为什么必须拆开：就绪阶段要做几件**慢**事 —— 打开相机（几百 ms）、
    // 载 TensorRT 引擎（几秒）、打开板卡。这些若留到「开始」里现做，
    // 那几秒内帧已经在往队列里灌了 → 回调被堵 → **相机 SDK 缓冲溢出 → 丢帧**。
    // 实测首跑丢过 10 帧，引擎热了之后就不丢 —— 差别就在这里。
    //
    // prepare() 之后界面显示「就绪」，startRun() 才真正取流。
    struct ReadyState {
        bool camerasOpened = false;   // 相机已打开（设备已占用）
        int  camerasReady  = 0;       // 有几台就绪
        int  camerasTotal  = 0;
        bool modelLoaded   = false;   // 模型已载入（引擎已热）
        int  modelsReady   = 0;
        bool boardOpened   = false;   // 板卡已打开
        bool prepared      = false;   // 以上全好
        std::string note;             // 没就绪时写为什么
    };
    ReadyState prepare(std::string* error = nullptr);

    // ★★ **只把"模型"这一级建起来**（逐台载检测器 + 类别规则跟着模型走）。
    //
    // 为什么不直接用它替代 prepare()：`prepare()` 是"开跑前的准备"——它还会去
    // 开板卡、汇总"相机/模型/板卡"三级就绪状态。而**建模型这件事跟相机、板卡、
    // 跑不跑都没有关系**。
    //
    // 用户 2026-09-15：
    //   「**我本机也有显卡和模型，难道就不能在本机测了吗**」
    //   「**如果没有相机，那算法也要构建好 —— 不能因为没有相机，算法就不能用**」
    //
    // 所以在**开机读完配置之后无条件调一次**：没相机、没板卡、没点过「初始化」，
    // 算法页照样能把模型载上、把类别表读出来（后面还要加"打开图像/测试图像"，
    // 那条路更不该依赖相机）。
    void prepareDetectorsNow();

    // ★★★ **硬件按钮事件回收**（每 200ms 一次，由 `camApplyLoop` 调）。
    //
    //   用户 2026-09-15：「我按硬件**开始**按钮就是**要启动的**，为什么还要按一次界面上开始？
    //   这两个按钮是**同步的**，有个**状态联动**的问题吧」——
    //   所以口径就一句：**硬件「开始」= 执行一次界面那个「开始」**（`startRun()`），
    //   停止/急停同理。
    //
    //   实现上唯一绕的一步：**按钮信号是在运控子进程里收到的**（板卡归它管），
    //   所以子进程只在状态里**记三个计数**（每按一下 +1），这里比对变化后执行 ——
    //   和界面按钮**完全同一条路**。
    //
    //   ⚠ 必须在**一直跑着的地方**回收：挂在界面某一页上不行 ——
    //     站在运行页按硬件启动就没人理了。所以放 `camApplyLoop`（200ms）。
    void pollMotionEvents();
    // ★★ 2026-09-21：一张"判定 → 发运控 → 宿主 → 板卡"的**对账**（只写日志，不改行为）。
    //   用途：用户问"吹料乱/不吹" —— 这几个数一比就知道差在哪一段（我们/宿主/板卡）。
    //   调用点：`pollMotionEvents()`（YJ_DIAG=1 时每 1 秒一条）+ `finishStopRun()`（每次都打）。
    void logMotionAccount(const char* why);
    bool       prepared() const { return prepared_.load(); }
    void       unprepare();

    // ★ 操作员在运控页手动**关掉了板卡** —— 之前那次「就绪」当场作废。
    //
    //   为什么必须清：主页的「开始」是用 `prepared()` 把门的
    //   （`home_page.cpp:68`，用户 2026-09-12：「如果某些失败……点击开始，也应该不能点击」）。
    //   不清的话，界面还写着「● 已就绪」、「开始」照样点得动，而卡已经是关的 ——
    //   正是本工程反复在打的那类"界面说的和事实不符"，而且这一处直接表现为
    //   "点了开始，机器一点反应都没有"。
    //
    //   ⚠ 只作废、**不自动恢复**：手动开卡只证明卡是开的，
    //     相机/模型那两项当前什么状态这边并不知道，替用户宣布"就绪"又是猜。
    //     要恢复就重新走一次「默认加载工程」（initializeAll）。
    void invalidateReady();

    void startRun();
    // 把筛选配置（拍几路 / 吹料口数 + 逐路拍照脉冲点）下发给板卡。
    // 每次「开始」都要调 —— 板卡在 Close（停止的收尾）之后不保留这些。
    void pushMotionFilterConfig(const char* why);
    void stopRun();

    // ★★ 「停止」是**两段**的（2026-09-14 改，与母工程对齐）。
    //
    //   用户 2026-09-14：
    //     「我点击停止，**转盘上还有料**，留一定时间，是希望**盘上之前过来光纤的，
    //       应该都要拍照和吹料的**。但我发现点了停止，运行画面**都没有拍照和计算了**」
    //
    //   母工程的语义：「停止」= **只断进料**，轴靠一个 `Sleep(延时)` 的线程
    //   过 N 秒才停；**那段里视觉链路一直在跑**，在途的料照样拍照/判定/吹气。
    //   我们原来是"停止 = 立刻关流水线队列 + 停聚合器 + setJobActive(false)"，
    //   而板卡那边轴还要转 15 秒 —— 于是**那 15 秒的料全白拍了**。
    //
    //   现在：
    //     ① `stopRun()` —— 只发运控「停止」（断进料 + 预约延时停轴），
    //        **视觉链路继续跑**，置 `stopping_`。
    //     ② `serviceStopping()`（每帧）—— 等板卡报"延时收尾已完成"（`stopInMs` 到 0），
    //        **那时才**拆视觉链路（`finishStopRun()`）。
    void serviceStopping();
    // 第二段的收尾（轴真停了才执行）—— 由 serviceStopping 调，不该从别处直接调。
    void finishStopRun();

    // ★★ 试算：**不点「开始」也让算法跑起来**，只给界面看判定结果
    //   （不计数、不触发轮次、不给运控发 OK/NG）。
    //
    //   用户 2026-09-12 实测：「算法也打开启用了，为什么看不到 NG 或 OK，
    //   只显示本帧尚未判定」—— 因为推理原来只在点「开始」后才跑。
    //   而调算法时不该逼人先启动整条链路（虽然「开始」并不动转盘，但没人知道）。
    //   默认**开**；关掉就是老的"必须点开始才有判定"。
    void setAlgorithmPreview(bool on);
    bool algorithmPreview() const { return algoPreview_.load(); }
    bool running() const { return running_.load(); }
    // ★ 2026-10-20：给「自动重启」看状态用 —— 停机第二阶段还没收完。
    bool stopping() const { return stopping_.load(); }

    // ★ 2026-10-20：「吹料看护自停 → 自动重启」的**只读快照**。
    //   界面拿它画一行灰度小字（`等待停机完毕…` / `1.4 秒后自动启动` / `已自动重启 2 次`）。
    //   ⚠ **只显示** —— 不报警、不停机、不参与任何判据。
    struct AutoRestartInfo
    {
        bool armed       = false;   // 这次自停后正在等（停机中 或 倒计时中）
        bool waitingStop = false;   // 还在等"停机完毕"（延时停机没走完）
        int  remainMs    = 0;       // 倒计时剩余毫秒（只在倒计时阶段有意义）
        int  count       = 0;       // 本次运行已自动重启次数
    };
    AutoRestartInfo autoRestartInfo() const
    {
        AutoRestartInfo o;
        o.armed       = arArmed_.load();
        o.waitingStop = arWaitingStop_.load();
        o.remainMs    = arRemainMs_.load();
        o.count       = arCount_.load();
        return o;
    }

    int             cameraCount() const { return static_cast<int>(pipes_.size()); }
    CameraPipeline* pipeline(int i) const;
    ICamera*        camera(int i) const;

    // 相机配置（相机设置页直接绑这份，不再在页面里存一份影子状态）
    const CameraConfig& cameraConfig(int i) const;
    CameraConfig&       cameraConfigMutable(int i);
    std::string imageSaveRoot() const;
    void        setImageSaveRoot(const std::string& root);
    void        setImageSaveProjectName(const std::string& name);
    void        setImageSaveFlags(int cameraIndex, bool original, bool ok, bool ng);
    // 把改好的配置推给相机运行体（连续/触发模式、曝光、帧率等运行中可变）
    // ★★ 相机参数**异步**下发。
    //   为什么不能同步：底下是 `MV_CC_SetFloatValue` 之类的**厂商 SDK 调用**，
    //   走网络写相机寄存器，可能阻塞到几百毫秒甚至更久。
    //   2026-09-12 实测：用户在相机页改了增益点「应用」，**整个界面冻住**
    //   （日志最后停在"相机页/99 draw 正常走完"，之后一帧都没有）。
    //   现在这个方法只**挂个待下发标志**就返回，真正的 SDK 调用由一条后台线程做 ——
    //   界面永远不会被相机 SDK 堵住。
    void                applyCameraConfig(int i);

    // 把相机名写回**相机本身**（MVS 的 DeviceUserID = 枚举出来的 UserDefinedName）。
    // 需要那台相机是**真机且已打开**；仿真/未打开返回 false 并写明原因。
    // 注意：G 的 CameraConfig::serial 存的就是这个名字，而它同时是**打开设备用的标识** ——
    // 改完名字要 rebuild 才能按新名字重新匹配。
    bool                setCameraUserName(int i, const std::string& name, std::string* err);

    // 枚举某厂商当前接着的设备名（MVS 用户名）。相机页那个「选哪台」下拉用它。
    // 放这儿而不是让界面直接调 SDK：界面层不该包含厂商头文件。
    static void listAvailableCameras(const std::string& vendor, std::vector<std::string>& out);

    // ★★ 设备列表：**开机枚举一次，之后只读缓存**。
    //   用户 2026-09-12 把规则说得很清楚：
    //     「开机扫描枚举一次，然后界面上刷新、根据厂商函数枚举一次，
    //       其余都不能实时枚举；枚举出来就选择哪个名称的相机就可以了」。
    //   所以：**唯一会真的枚举的入口就是这里**，而且只有 refresh=true 才枚举。
    //   界面任何地方都不许自己去调 SDK 枚举 —— 那正是之前卡的原因。
    // ★★ **绝不枚举**的只读版本 —— 界面只许用这个。
    //   缓存里没有就返回空列表，界面显示"点刷新"，**绝不自己去枚举**。
    //   为什么非要分两个函数：光靠注释约定"别在渲染里调枚举"是不够的 ——
    //   2026-09-12 相机设置页反复卡死，每次都是我"以为"某处不会枚举。
    //   把枚举能力从界面拿掉，才是结构上不可能犯这个错。
    const std::vector<std::string>& cachedCameras(const std::string& vendor) const;
    bool camerasScanned(const std::string& vendor) const
    { return camDevices_.find(vendor) != camDevices_.end(); }

    // ⚠ 会枚举（缓存未命中时）。**只许在开机扫描和"刷新设备列表"里调**。
    const std::vector<std::string>& availableCameras(const std::string& vendor,
                                                     bool refresh = false);
    // 开一次机扫一遍（两个厂商各枚举一次）。App::init 里调。
    void scanCamerasOnce();
    double lastCameraScanTime() const { return camScanAt_; }

    // ---- 运控的 IO 点号 ----
    // 为什么放在 Runtime 里而不是只留在运控页：**页面上改了要能留住**。
    // 原来这些只从档案 CSV 读，而 直振/流水线出料口 两项根本不在档案里 ——
    // 用户改完一重启就回到默认值，等于白改。
    const IoMap& motionIo() const { return motionIo_; }
    void         setMotionIo(const IoMap& m) { motionIo_ = m; }

    // ★ 延时停机秒数。母工程 `yanchangjimiao()`（a_move_car.cpp:4222）取的是
    //   `lineEdit_out_yancchangchangjimiao`，**默认 15 秒**（用户 2026-09-12 确认）。
    //   含义：按「停止」后**不马上关筛选**，先让在途的这批料走完，再关筛选/停轴 ——
    //   立刻关的话在途物料会被丢掉。要能在界面上填。
    int  motionStopDelaySec() const { return motionStopDelaySec_; }
    bool motionClearBeforeStart() const { return motionClearBeforeStart_.load(); }
    void setMotionClearBeforeStart(bool enabled) { motionClearBeforeStart_.store(enabled); }
    // ⚠ 定义在 runtime.cpp —— **它要记一行日志**（唯一写入口，见那里的说明）
    void setMotionStopDelaySec(int s);

    // ★★ 2026-09-21 吹气模式 A/B（手册 §3.6）——
    //   0 = **A**：用户（我们）综合所有相机结果后发吹气指令 `Set_Trig_Blow_*`（现场口径）；
    //   1 = **B**：每台相机结果发给板卡，**控制卡自己综合后吹气**。
    //   ⚠ 它只在「开始」那一刻随 `Sorting_Start(Mode)` 生效，运行中改**下次开始**才起作用。
    //   与延时停机一样放 Runtime 的原因：配置存档（motion.xml）与"开始前下发"都在这儿。
    int  motionBlowMode() const { return motionBlowMode_; }
    void setMotionBlowMode(int mode);
    // ★ 相机结果延时计数（手册 §3.4）：触发拍照后**延时多少毫秒件号 +1**。
    //   必须 > "触发→软件出结果"的时间，否则结果会挂到隔壁颗料上。
    double motionCamResultDelayMs() const { return motionCamResultDelayMs_; }
    void   setMotionCamResultDelayMs(double ms);

    // 轴参数 / 拍照脉冲点：运控页下发时同步到这里，「初始化」时一并下发。
    // 为什么放 Runtime 而不是只留在页面草稿里：初始化要把**整机**配好，
    // 而这些参数只有页面知道的话，初始化就没法把它们下发给板卡。
    // ---- 板卡槽位 / 触发相机数 / 触发吹料位（板卡三项配置）----
    // 板卡槽位 = 母工程 lineEdit_xiangjishu（档案 model/base/xiangjishu）。
    //   用户 2026-09-12：「板卡槽位，默认写 12」。
    //   ⚠ 现场档案里这个值是 **20**，与用户口述的 12 不一致 —— 界面上可改，
    //     已按用户要求把默认值定成 12。
    // 触发相机数 / 触发吹料位 = MCF_Sorting_Camera_Blow_Config_Net 的两个参数，
    //  母工程取自 lineEdit_xiangjishu_paizhao / lineEdit_chuiqishui（吹料口默认 12）。
    int  motionBoardSlots() const { return motionBoardSlots_; }
    void setMotionBoardSlots(int n) { motionBoardSlots_ = (n < 1) ? 1 : n; }
    int  motionTriggerCameras() const { return motionTriggerCameras_; }
    void setMotionTriggerCameras(int n) { motionTriggerCameras_ = (n < 1) ? 1 : n; }
    int  motionBlowPorts() const { return motionBlowPorts_; }

    // ★★ 安全与监控（档案 ui 段那三条）——
    //   用户 2026-09-14：「启动几分钟不操作就报警 / 软件和板卡无链接就停止 /
    //   无物料几秒就停机 —— 这些，都实现了吗？」
    //   **原来一条都没实现**，而且 `MotionSafety` 连本类成员都不是 ——
    //   所以连"存进配置"都做不到，重启必回默认。
    //   这一段先把**存取**接上（界面「应用/保存参数」能存住），
    //   实际动作另行接（见 motion_host 里的看护逻辑）。
    // ★ 「不连续物料过滤脉冲」（母工程 checkBox_lianx + lineEdit_wuliao_bulianxwuliao）。
    //   多感应/弹簧那类料：一颗被光纤连续感应多次，按这个长度并成一颗。
    //   ⚠ 原来它**只在运控页的草稿里** —— 既存不住、也不参与"每次开始重下配置"，
    //     而母工程 set_move_car_param 是**每次开始都发**的（勾选时）。
    bool motionPieceKeepOn() const { return motionPieceKeepOn_; }
    void setMotionPieceKeepOn(bool on) { motionPieceKeepOn_ = on; }
    long motionPieceKeepLen() const { return motionPieceKeepLen_; }
    void setMotionPieceKeepLen(long v) { motionPieceKeepLen_ = (v < 0) ? 0 : v; }

    const MotionSafety& motionSafety() const { return motionSafety_; }
    void setMotionSafety(const MotionSafety& s) { motionSafety_ = s; }
    ResultSequenceMonitor::Snapshot sequenceMonitor() const { return sequenceMonitor_.snapshot(); }
    void setCameraSequenceStop(bool enabled) { sequenceMonitor_.setCameraStop(enabled); }
    void setBoardSequenceStop(bool enabled) { sequenceMonitor_.setBoardStop(enabled); }
    void setMotionBlowPorts(int n) { motionBlowPorts_ = (n < 1) ? 1 : n; }

    // ★ 卡型号 = 母工程 `lineEdit_banka_leixing`（a_move_car.cpp:2178），**默认 2**（现场值）。
    //   它只是 Open 的**请求值** —— SDK 会把实际识别到的型号回填，
    //   要显示"实际是什么卡"看 BoardStatus::stationType。
    //   放在 Runtime 里是为了让「初始化」那条路（没人点界面）也能带上正确的型号。
    int  motionStationType() const { return motionStationType_; }
    void setMotionStationType(int t) { motionStationType_ = (t < 0) ? 0 : t; }

    const AxisParams& motionAxis() const { return motionAxis_; }
    void setMotionAxis(const AxisParams& a) { motionAxis_ = a; }
    const CameraPoint* motionPoints() const { return motionPoints_; }
    void setMotionPoints(const CameraPoint* p)
    {
        for (int i = 0; i < kMaxCameraSlots; ++i)
            motionPoints_[i] = p[i];
    }

    // ★ 一键初始化：相机打开 + 模型载入 + 运控卡连上并打开 + 参数下发。
    //   用户 2026-09-12：「打开软件，没有初始化，那点击就全部初始化好，
    //   包括相机打开、算法模型加载好、参数加载、运控打开设置好，等等」。
    //   返回是否全部就绪；note 里写清哪一步没成。
    bool initializeAll(std::string* note);

    // 开机自动初始化（界面上那个勾）。进 ini，下次启动自己跑一遍 initializeAll。
    bool autoInitOnStart() const { return autoInitOnStart_; }
    void setAutoInitOnStart(bool on) { autoInitOnStart_ = on; }

    TriggerBus& triggerBus() { return triggerBus_; }

    Aggregator&   aggregator() { return *agg_; }
    int aggregatorTimeoutMs() const;
    void setAggregatorTimeoutMs(int ms);
    MotionClient& motion()     { return motion_; }

    // ---- 相机来源：合成（台架） / 真实（海康·度申 SDK）----
    // 切到真实相机时，逐台调 makeVendorCamera；**任何一台开不起来**（DLL 缺失、
    // 没接相机、序列号对不上）就那一台回退成合成相机并在报警里写明原因 ——
    // 整条线不会因为一台相机起不来就全废，也不会静默假装没事。
    void setUseRealCameras(bool on);
    bool useRealCameras() const { return useRealCameras_; }
    // 上一次真实相机建立时的告警（空 = 全部就绪）
    std::string lastCameraError() const;

    // ---- 演示注入（会重建对应相机）----
    void injectDrop(int cameraIndex, int everyN);
    void injectDelay(int cameraIndex, int delayMs);
    void setAlgoDelay(int cameraIndex, int delayUs);
    // 采集缓冲池深度（0 = 关闭，用不限量的帧池）。开成 3 就是模型 SDK 的小缓冲池
    void setLeasePool(int cameraIndex, int size);

    // 队列深度。默认 帧 32 / 结果 300（300 是因为第一台到最后一台相机之间
    // 可能隔约 300 颗料）。不同现场间距不同，所以留成可调；测试也靠它
    // 把容量调小来快速触发背压路径，免得为了填满 300 深要跑十几秒。
    void setQueueCapacity(int cameraIndex, size_t frameCap, size_t resultCap);

    // 相邻相机之间的时间间距（us）。现场是**几百毫秒到 1 秒多**，
    // 不是"一个节拍里的一小段" —— 相机 1 和末相机之间隔着很多个节拍。
    //
    // ★ 这条决定了队列要多深：
    //     需要的队列深度 ≈ 相位总跨度 ÷ 帧周期
    //   例：跨度 12s（相邻 3s × 4 段）、周期 40ms → 300 颗料。
    //   跟用户给的"300 颗料间隔"对得上。
    void setStationSpacingUs(uint64_t us);
    uint64_t stationSpacingUs() const { return stationSpacingUs_; }

    void clearInjections();

    SyntheticOptions injectOptions(int cameraIndex) const;
    int              algoDelayUs(int cameraIndex) const;

    // ---- 每台相机各自一套算法配置（模型/阈值/过滤/ROI）----
    const AlgorithmConfig& algorithmConfig(int cameraIndex) const;
    AlgorithmConfig&       algorithmConfigMutable(int cameraIndex);
    // 把改好的算法配置推给流水线（阈值/过滤表/ROI 运行中可变，不必重建链路）
    void                   applyAlgorithmConfig(int cameraIndex);
    // ★ 2026-09-21：归总改造 —— 把「参与位」下发给聚合器（见 runtime.cpp 的说明）
    void                   pushParticipation();

    // ---- 模型加载（界面上的「加载模型 / 卸载」）----
    // load 会把配置推给流水线并请求重载；真正重建检测器在工作线程里做
    // （见 CameraPipeline::requestReloadDetector 的说明）。
    bool        loadAlgorithmModel(int cameraIndex, std::string* error);
    void        unloadAlgorithmModel(int cameraIndex, std::string* error);
    std::string algorithmModelStatus(int cameraIndex) const;
    // ★ 模型状态（枚举，界面判色用）+ 本模型实际用的类别名（**检测器读的那一份**）。
    //   类别名不再让界面自己读文件 —— 原来两边的候选文件清单不一致，
    //   会出现"界面显示 3 类、实际跑的是 class_0/1/2"，而且没人提示。
    CameraPipeline::ModelState algorithmModelState(int cameraIndex) const;
    std::vector<std::string>   algorithmClassNames(int cameraIndex) const;

    // ★★ 诊断：几个"按相机"的数组各有多少条。
    //
    //   用户 2026-09-21：「算法页点不同相机、删 ROI 会卡死或闪退，**特别是 4 5 6 号**」。
    //   这类"前几台好好的、后几台崩"的现象，第一个要排除的就是
    //   **几个按相机的数组长度不一致**（`algos_` 会被 `algorithmConfigMutable`
    //   按需补齐、`camCfgs_`/`pipes_`/`cameras_` 各自维护）——
    //   长度一旦不一致，按下标访问就有一路会越界。
    //   所以换相机时把四个数字一起写进日志，**不相等当场就看得见**。
    struct Sizes {
        int algos   = 0;   // 算法配置条数
        int camCfgs = 0;   // 相机配置条数
        int pipes   = 0;   // 流水线条数（== cameraCount()）
        int cameras = 0;   // 相机对象条数
        int baseImg = 0;   // ROI 底图条数
    };
    Sizes sizes() const;

    // ★ 有没有"挂着等检测器真建好"的类别过滤同步（诊断/测试用）。
    //
    //   为什么会有"挂着"这个状态：流水线在工作线程跑着的时候，换模型**只能延迟**
    //   ——`reloadDetectorNow()` 只挂牌不建（真正的换在 `CameraPipeline::loop()`
    //   开头，还要等下一帧）。那段时间里检测器报的还是**旧类别**，
    //   拿它去同步类别过滤表 = 表永远跟不上新模型（2026-09-21 修的那个 bug）。
    bool algoSyncPending(int cameraIndex) const;

    // ★ 类别过滤规则**跟着模型的类别表走**。
    //
    // 用户 2026-09-12：「我那个『按类别表重建过滤规则』这个按钮去掉，搞不懂为什么要有这个东西」
    //                「如果换了模型而且模型类别变化，也要一起更新的」。
    //
    // 所以不再是"用户点按钮重建"，而是**换模型后自动同步**：
    //   · 同名类别 → **保留用户已经配好的阈值**（只把 classId 对齐）
    //   · 新出现的类别 → 按默认规则补一条
    //   · 模型里没有了的类别 → 移除
    //
    // ⚠ 读不到类别名（classNames 为空）时**什么都不做** ——
    //   否则会把用户辛苦配的规则一次清空，那是灾难。
    //
    // 载入模型的两条路（开机 prepare、界面点加载）都会自动调它。
    bool syncClassRulesToModel(int cameraIndex, std::string* whatChanged = nullptr);

    // ---- ★ ROI 底图（摆 ROI 用的静态图）----
    // 为什么放 Runtime 而不是算法页：它要**跟着配置一起存/读**，
    // 而存读的入口在 App::savePageConfig / 开机加载那两处，拿不到页面的成员。
    // 传空 Mat = 清掉底图（改回"用实时画面"）。
    void     setAlgorithmBaseImage(int cameraIndex, const cv::Mat& m);
    cv::Mat  algorithmBaseImage(int cameraIndex) const;   // 空 = 没有底图

    // 底图落盘/读盘：写在配置文件**旁边**，文件名记进配置的 baseImageRef。
    // ★ 保存顺序很讲究：**先写图、再写配置** —— 配置里引用的文件必须已经存在，
    //   否则会出现"配置说有底图、文件却没有"。读盘时反过来先读配置再按 ref 找图。
    bool saveAlgorithmBaseImages(const std::string& dir, std::string* error);

    // ★★ **保存后回读校验**（用户 2026-09-12：「算法设置里面没有一个能保存成功的」）。
    //
    //   为什么需要它：界面那句"保存成功"来自**写入函数的返回值** ——
    //   它只说明 fopen/写盘没出错，**不代表内容真的进去了**。
    //   这个工程已经吃过好几次"以为存住了"的账（`ini::put` 那个 char[] bug
    //   就是写盘"成功"、内容却是 "1"）。
    //
    //   这个方法把刚写下去的文件**读回来**，逐台比对"文件里的条数"与"内存里的条数"，
    //   返回一行能直接显示给人看的话。对不上就明说对不上。
    std::string verifyAlgorithmFile(const std::string& path) const;
    bool loadAlgorithmBaseImages(const std::string& dir, std::string* error);

    // 相机数可变：现场可能是 1~10 台中的任意数量。
    // ★ 用户明确「不一定有 5 个相机，这些都是自定义的，不要写死，一定要可以设置」——
    //   所以**不在代码里预设台数**：启动时从配置文件读，读不到才用下面的兜底值，
    //   界面上随时可改，退出时写回。
    static constexpr int kMaxCameras = 10;
    static constexpr int kDefaultCameraCount = 5;   // 仅"第一次运行、没有配置文件"时的兜底
    void                   addCamera(bool withOutput);
    void                   removeCamera(int index);
    void                   setCameraCount(int count);

    // ---- 配置持久化（相机台架 + 每台算法 + 运控参数）----
    // 路径由 App 决定（exe 旁的 imgui_yj.ini）。保存失败返回 false，不抛。
    // ---- ★ 配置按"页"分文件保存 ----
    // 用户 2026-09-12：「每一页的保存写他自己的 xml 参数；点击产品保存，
    //   所有页参数都保存一下」。
    // 所以把配置按段分成三份，各写各的文件：
    //   CfgCamera    → rig + camN      （相机设置页）
    //   CfgAlgorithm → algoN           （算法设置页）
    //   CfgMotion    → io + axis + pointN（运控页）
    // 实现上是**按段过滤后再落盘**，而不是把两个大函数切开 ——
    // 改动面小得多，也不会漏掉某一段。
    enum CfgPart { CfgCamera = 1, CfgAlgorithm = 2, CfgMotion = 4, CfgAll = 7 };
    bool saveConfig(const std::string& path, int parts = CfgAll) const;
    bool loadConfig(const std::string& path, int parts = CfgAll);
    // 某一段属于哪一页（给上面两个函数做过滤用）
    static int configPartOf(const std::string& section);

    // 当前「正在看哪台相机」。画布右键的「设置相机 / 设置算法」会把它切过去，
    // 相机页与算法页跟着显示这一台。
    int  focusedCamera() const { return focused_; }
    void setFocusedCamera(int index);

    // ---- 汇总快照 ----
    struct Snap {
        bool     running     = false;
        uint64_t rounds      = 0;
        uint64_t zeroWait    = 0;
        uint64_t timeouts    = 0;
        // ★★ 2026-10-19：**缺票**颗数（这一轮有参与测量的相机没给结果 = 半齐）。
        //   现在会判「没测到」+ 报警，但**不停机**（现场口径：先观察一批），
        //   所以要有一个数让人盯着看：**正常应为 0**。
        uint64_t missingVotes = 0;
        uint64_t maxWaitUs   = 0;
        uint64_t lastRoundId = 0;
        long     ok          = 0;
        long     ng          = 0;
        long     invalid     = 0;
        bool     alarm       = false;
        std::string lastReason;
    };
    Snap snapshot() const;
    void resetCounters();

    // ============ ★★ 统计汇总（结果统计页用）============
    //
    // 用户 2026-09-14：「结果统计里面好像都没有东西 —— 每颗物料的 NG 或 OK、
    //   多少物料 / 多少 NG / 多少 OK、良率不良率、**每种缺陷类型的统计**，
    //   这些都要完善吧，我看见都是空的。**记住这个统计不能影响性能或计算**」。
    //
    // ★ 性能红线：这一份**只在"每颗料判完"时累加一次**（Runtime::onRound），
    //   **不进逐帧热路径**；读的那边（界面）加一把锁拷贝出来。
    //   逐帧的 `classHits` 是在流水线里顺手并的（一台相机一帧 0~3 项），
    //   相对同一帧里的图像处理可以忽略。
    // 「最近记录」最多留这么多条 —— 有界，免得跑一整天把内存吃满。
    //   界面那张表也就显示十几行，200 条足够翻看。
    // 用户 2026-09-14：「**最近 50 条**，是最新的在上面，最旧的在下面」。
    //   （内存里也只留 50 条 —— 再多界面也看不完，而且要落盘，越少越轻。）
    // 分桶也**有界**（用户要"轻量"）：小时桶留最近 72 个（3 天）、天桶留最近 60 天。
    // 落盘时也只写这么多，文件始终是几 KB。
    static constexpr size_t kStatsHourMax = 72;
    static constexpr size_t kStatsDayMax  = 60;

    static constexpr size_t kStatsRecentMax = 50;

    struct ClassStat  { std::string name; unsigned long count = 0; };
    // ★★ 分桶必须**带日期**（用户 2026-09-14 自己指出的）：
    //   「有按小时的统计，小时按 **24 小时制**，还有，要增加一个**按天统计**，
    //     这些都是可以继承，除非清零 —— 但**如果隔天 或隔小时，这个就不能继承吧**，
    //     要按**日期/天/小时**。**总数那个才一直继承**」。
    //   所以：小时桶的键 = **日期 + 小时**（昨天的 08:00 和今天的 08:00 是两行）；
    //         天桶的键 = **日期**；而"总产能/总OK/总NG"才是无限累计。
    struct HourStat {
        int year = 0, month = 0, day = 0, hour = 0;   // 本地时间
        unsigned long total = 0;
        unsigned long ng = 0;
    };
    struct DayStat {
        int year = 0, month = 0, day = 0;
        unsigned long total = 0;
        unsigned long ok = 0;
        unsigned long ng = 0;
    };
    struct PieceRecord {
        unsigned long long seq = 0;
        std::string time;        // HH:MM:SS
        int         camera = -1; // 触发统计的那台相机（末相机）
        bool        ok = false;
        std::string note;        // 判定依据 / 命中的类别
    };
    // 一次性把这四样拷出来给界面用（一把锁，界面每帧拷一次，量很小）
    struct StatsSnapshot {
        std::vector<ClassStat>   classes;
        std::vector<HourStat>    hours;    // 按日期+小时（新的在前）
        std::vector<DayStat>     days;     // 按天（新的在前）
        std::vector<PieceRecord> recent;   // 最近 N 条，新的在前

        // ★★ **总计**（用户 2026-09-14：「我需要一个总产能、一个总 NG、一个总 OK 数，
        //   要大一点的…… 可以清零，不清零**一直继承**，就是打开软件继续上一次的计数」）。
        //   ⚠ 与 `Runtime::snapshot()` 里那组 ok/ng/invalid **不是一回事**：
        //     那组是**本次运行**的（`startRun()` 一开就跑 `ok_=0`），
        //     供运行页/统计页看"这一轮跑得怎么样"。
        //     这三个是**跨运行、跨重启累计**的，只有「计数清零」能归零。
        unsigned long long       pieces = 0;   // 总产能（累计判过的颗数）
        unsigned long long       totalOk = 0;  // 总 OK
        unsigned long long       totalNg = 0;  // 总 NG
    };
    StatsSnapshot statsSnapshot() const;

    // 每颗料累加（由 onRound 调；加锁，但一秒钟也就几次）
    void tallyPiece(const Aggregator::RoundResult& rr);

    // ============ ★★ 统计的**持久化**（跨重启接着数）============
    //
    // 用户 2026-09-14：「最好是**按工程**，能自动保存计数结果……
    //   重新打开软件，之前的记录还在，而且**能接上**，除非手动清 0。
    //   这些记录要**轻量**，不然硬盘频繁写那就麻烦，
    //   看看有什么策略，是关软件写一次还是**一分钟写一次**」。
    //
    // ★ 策略（他给的两个选项，这里**都要**）：
    //     · **脏了才写 + 距上次 ≥60 秒**（serviceStatsAutosave，挂在渲染帧上）——
    //       产线在跑时最多一分钟一次；闲着**一次都不写**。
    //     · **退出时补一次**（saveStats，App 拆除时调）。
    //   文件很小（几 KB）、走 .tmp + rename（掉电不会留半个文件）。
    //   ⚠ 绝不"每颗料写一次"：那是每秒几次的磁盘写，正是他担心的。
    //
    // ★ 文件落在**产品目录**里（products/<产品名>/stats.xml）——
    //   换产品就是另一套计数，这就是他要的"按工程"。
    //   ⚠ 路径由 App 注入（产品目录是 App 的概念，Runtime 不知道）——
    //     没注入过就**不落盘**（照样计数，只是不持久）。
    void setStatsFile(const std::string& path);   // 换产品时调；路径变了立刻重载
    bool saveStats();
    void serviceStatsAutosave();                  // 每帧调（内部按 60 秒节流）

    // ★★ 清**板卡侧**的计数：光纤感应数 / 吹气 OK·NG / 拍照触发数。
    //   官方 SDK 的唯一手段是 Close_Net（它"关闭筛选并清除来料,相机,吹气计数"），
    //   所以要 Close → 重下配置 → 只开筛选三步 —— **不动轴**，运行中按也安全。
    void clearBoardCounts();

    // ================= ★★ 板卡计数的「累计值」 =================
    //
    // 用户 2026-09-14：「在实时状态增加一行，记录光纤感应和吹气总数（含 NG 和 OK），
    //   不然**停止运行这几个实时数据就消失了**。……清 0 放到清计数，
    //   因为我想知道**某一轮**光纤感应数和相机反馈是否相等、或者相机反馈是否和
    //   吹气总和相等」。
    //
    // 为什么要"累计"：板卡自己数的那几个（光纤感应数 / 吹气 OK·NG）在
    // **「停止」的收尾关筛选时会被板卡清零**（Close_Net 的原话就是"并清除…计数"）——
    // 所以实时那行是**本轮**的数，一停就归零，上一轮的数就找不回来了。
    // 这里在软件侧把它们**攒起来**，跨轮不清，只有「清计数」能归零。
    //
    // ★ 累计的做法：逐拍取板卡值，比上一拍**大**就把增量加上；
    //   比上一拍**小**说明板卡刚被清零（换了一轮），这一拍作为新基线。
    //   这样即使某一轮结束时没抓到最后一次读数，也不会把整轮算丢（误差 ≤ 一次轮询）。
    struct BoardTotals {
        unsigned long pieces = 0;    // 累计光纤感应数
        unsigned long blowOk = 0;    // 累计吹气 OK
        unsigned long blowNg = 0;    // 累计吹气 NG
        unsigned long blowAll() const { return blowOk + blowNg; }
    };
    BoardTotals boardTotals() const;

    // 每帧调一次（App 的渲染循环里），把板卡当前值并进累计。
    void pollBoardTotals();

    // 聚合器线程发现同步失败时只挂标志，由界面线程在下一帧执行停机
    // （聚合器线程不能自己 join 自己）。返回 true 表示取到了一次待停请求。
    bool takeStopRequest(std::string& reason);

    // ============ ★★ 进来物料的「平均速度 · 产能」（颗/秒 · 颗/分 · 颗/时）============
    //
    // 用户 2026-09-14：「统计那里、本次运行，增加三个显示：**进来的物料、速度、
    //   一秒钟几颗，然后乘以 60 就一分钟，然后是小时**」——
    //   **但不能影响性能和计算**。
    //
    // ★★ 算法**照母工程 `w_baobiao`**（用户 2026-09-15：「你看看母工程那个 a_baobiao
    //   里是怎么统计一秒一份一个小时多少料的，**我感觉他那个方式好一点**」）：
    //
    //       平均颗/秒 = 本次运行**累计颗数** ÷ 本次运行**已跑秒数**
    //       颗/分 = ×60 、颗/时 = ×3600        ← 三格是**同一个数**乘出来的
    //
    //   母工程原文（`w_baobiao.cpp:1140-1151` 的 `getAverageCount()`）就是这个式子，
    //   秒/分/时三格显示在 `:1279-1281`。
    //
    //   ★ 特征（也是它"好一点"的地方）：**稳**。分母是全程秒数（**含空转**），
    //     所以 · 数值只随时间平滑变化，不像"刚过去 1 秒"那样 ×60 之后乱跳；
    //          · 三格永远自洽（分 = 秒×60），不会出现"秒 4、分 300"这种对不上的；
    //          · 料停一会儿是被**摊薄**，不会掉到 0 —— 这更接近现场说的"产能"。
    //
    //   ⚠⚠ **2026-09-15 定：只留这一栏，"即时（刚过去 1 秒）"那一栏删掉了。**
    //     先把两栏都做了、界面上摆出来看，用户当场改口：
    //       「算了，还是只留平均，就是母工程那种方式吧，**不然给人看混乱了**」
    //     → 于是**连按秒分桶的机制一起删了**（不留死代码：那套环形 deque
    //       + kRateWinSec 只服务于"即时"，留着就是没人读的写）。
    //       现在 `tallyPiece` 里每颗料只剩：**记一次起点 + 自增一次**。
    //
    // ★ 性能：`tallyPiece()` 里每颗料就两次操作（那颗料本来就要走这个函数），
    //   不排队、不求和、不分配内存。**流水线/算法那一侧一行都没加。**
    //
    // ★★ 这三格挂在「本次运行」那一排底下，所以**开跑就重来** ——
    //   `startRun()` 与 `resetCounters()` 都会清掉它（见 `resetRateWindow()`）。
    //   ⚠ 不清的话，停了很久再点「开始」，头几秒显示的是**上一轮**的产能 ——
    //     机器根本没在进料，"颗/分 240"挂在那儿**比不显示还误导人**。
    struct RateInfo {
        double        avgPerSec  = 0.0;   // 本次运行累计颗数 ÷ 已跑秒数
        unsigned long avgPerMin  = 0;     // avgPerSec × 60
        unsigned long avgPerHour = 0;     // avgPerSec × 3600
        unsigned long runSec     = 0;     // 本次运行已经跑了多少秒（0 = 还没开始）
        unsigned long runCount   = 0;     // 本次运行累计进了多少颗
        // ⚠ `runSec == 0` 时三个速度**都是 0**（开跑第 1 秒内还没得可除）——
        //   界面要如实说"还没开始"，别让人对着 0 猜是不是坏了。
    };
    RateInfo rates() const;

    // ★★ **只把这一栏**（颗/秒 · 颗/分 · 颗/时）重新开始统计 —— 其它统计一个都不动。
    //
    //   用户 2026-09-15：「平均 那一行…**单独一个按钮「重新统计」**，
    //     意思是**单独这个 秒 分 时**重新统计」。
    //
    //   用途：换了品种 / 重新调机之后，想重新看"**从现在起**的产能"，
    //   而**不想**把总产能 / 本次运行 / 按小时 / 按天 / 类别一起清掉
    //   （那是「计数清零」的活，`resetCounters()`）。
    //
    //   语义与「计数清零」里清速度那一段**完全一致**：累计颗数与起点都归零，
    //   下一颗料到达时把起点重新记为那一秒（所以"已跑秒数"从**有料**那一刻起算）。
    void resetRateStats();


private:

    uint64_t      rateStartSec_ = 0;   // 本次计数从哪一秒起（0 = 还没开始）
    unsigned long rateRunCount_ = 0;   // 本次运行累计颗数
    void resetRateWindow() { rateStartSec_ = 0; rateRunCount_ = 0; }

    // 板卡计数累计（见 boardTotals()）。last* 是**上一拍**的板卡值。
    // ⚠ 这几个只在 UI 线程动（pollBoardTotals 由渲染循环调），不加锁。
    BoardTotals   totals_;
    unsigned long lastPieces_ = 0;
    unsigned long lastBlowOk_ = 0;
    unsigned long lastBlowNg_ = 0;

    // ★★ 把「由相机配置**派生**、必须推给流水线」的东西**集中在这一处**。
    //
    //   为什么要集中：这些都是**派生状态** —— 配置改了它们必须跟着变，
    //   而漏推一处**不会报任何错**，表现是"界面显示 X、链路还按 Y 走"。
    //   2026-09-12 就漏过两次：
    //     · 「连 续 / 触 发」按钮根本没下发（界面说连续、相机还在等脉冲）
    //     · 取帧策略没跟着模式下发（界面说连续、流水线还在按触发堵相机）
    //   以后再加这类字段（比如将来加"是否参与统计"），**只改这一个函数**。
    //
    //   调用点只有两个：rebuild()（建流水线时）与 applyCameraConfig()（配置改了）。
    void pushDerivedCameraState(int cameraIndex);
    // 把"试算"状态落到每条流水线（见 setAlgorithmPreview）
    void applyAlgorithmPreview();

    Runtime();   // 构造函数里填默认拍照点（数组不能用函数返回值初始化）
    ~Runtime();

    // ---- 相机参数的异步下发线程 ----
    void camApplyLoop();
    // ★★ 把"相机参数下发 / **模型重载**"那条线程（重新）拉起来。
    //   `shutdown()` 会 `camApplyQuit_ = true` + join，而那个标志**不复位** ——
    //   所以 shutdown 之后必须靠这里才能再起来（否则模型重载永远没人处理）。
    //   见 runtime.cpp 里的说明：这条是 2026-09-15 **测出来的**，不是猜的。
    void startCamApplyThread();

    // 硬件按钮事件：上一次见过的计数（比对用）+ 是否取过基线
    unsigned int evStartSeen_ = 0;
    unsigned int evStopSeen_  = 0;
    unsigned int evEstopSeen_ = 0;
    // ★ 2026-09-22：安全看护自停（吹料看护）的边沿计数 —— 见 pollMotionEvents
    unsigned int evSelfStopBlowSeen_ = 0;
    bool         evInited_    = false;
    std::thread             camApplyTh_;
    std::atomic<bool>       camApplyQuit_{false};
    std::mutex              camApplyMtx_;
    std::condition_variable camApplyCv_;
    std::atomic<bool>       camApplyPending_[kMaxCameras] = {};
    // ★ 模型重载（只在该路**没在跑**时由这条后台线程代跑）。
    //   见 CameraPipeline::reloadDetectorNow 的说明：运行中不能换检测器，
    //   而没在跑的时候延迟重载的标志又没人消费 —— 所以走这里。
    std::atomic<bool>       algoReloadPending_[kMaxCameras] = {};

    // ★★ 类别过滤**要等检测器真的换成新的**再同步（2026-09-21 查出的真 bug）。
    //
    //   现象（用户报）：`predefined_classes.txt` 明明 7 类，类别过滤表里只有 6 行。
    //
    //   根因：流水线在工作线程跑着的时候，`reloadDetectorNow()` **不建检测器** ——
    //   它只挂一个"延迟重载"标志就返回，真正的换在 `CameraPipeline::loop()`
    //   开头（而且要**等下一帧到了**才走到）。而原来这里紧接着就调
    //   `syncClassRulesToModel()` → `algorithmClassNames()` 报的还是**旧检测器**
    //   的类别名 → 重建出来的表和原来的一模一样 → `changed == false`
    //   → **静默跳过，一句提示都没有**。于是表永远跟不上新模型。
    //
    //   判据用 `detectorBuildCount()`（已有的公开接口，"检测器建过几次"）：
    //   它**只在真建出检测器时 +1**，所以"涨了"= 新检测器已经在用了。
    std::atomic<bool>       algoSyncPending_[kMaxCameras] = {};
    int                     algoSyncBuildSeen_[kMaxCameras] = {};   // 挂标志时的建次数
    // 挂起期间数了多少个 200ms tick（-1 = 已经提示过，别刷屏）。
    // 攒到 2 秒就在日志里说一句"还挂着" —— 等得久是**已知行为**（延迟重载要等一帧），
    // 但界面上和"点了没反应"长得一模一样，不说就看不出区别。
    int                     algoSyncWaitTicks_[kMaxCameras] = {};

    // ROI 底图像素（不进配置；配置里只记文件名与尺寸）
    mutable std::mutex      baseImgMtx_;
    std::vector<cv::Mat>    algoBaseImg_;

    void rebuild();
    void onRound(const Aggregator::RoundResult& rr);
    void onStop(const std::string& reason);
    void submitImageSave(const ProcessedResult& result);

    std::vector<std::unique_ptr<ICamera>>        cameras_;
    std::vector<std::unique_ptr<CameraPipeline>> pipes_;
    std::unique_ptr<Aggregator>                  agg_;
    MotionClient                                 motion_;
    ImageSaveService                             imageSaveService_;
    mutable std::mutex                           imageSaveMtx_;
    std::string                                  imageSaveRoot_;
    std::string                                  imageSaveProjectName_;

    // 运控 IO 点号（进 ini，见 motionIo() 的说明）
    IoMap       motionIo_;
    AxisParams  motionAxis_;
    // 设备列表缓存（按厂商）—— 见 availableCameras() 的说明。**不要绕过它去枚举**。
    std::map<std::string, std::vector<std::string>> camDevices_;
    double camScanAt_ = -1.0;

    int motionBoardSlots_     = 12;   // 板卡槽位（用户 2026-09-12：默认 12）
    int motionTriggerCameras_ = 8;    // 触发相机数（用户 2026-09-12：默认 8）
    int motionBlowPorts_      = 2;
    // 安全与监控（档案 ui 段那三条）。默认值就在结构体里 —— 现场档案那套。
    // ---- 统计汇总（见 statsSnapshot 的说明）----
    mutable std::mutex  statsMtx_;
    std::vector<ClassStat>   statClasses_;
    std::vector<DayStat>     statDays_;
    std::vector<HourStat>    statHours_;
    std::deque<PieceRecord>  statRecent_;      // 环形：只留最近 kRecentMax 条
    unsigned long long       statPieces_ = 0;   // 总产能（跨重启累计）
    unsigned long long       statOk_     = 0;   // 总 OK
    unsigned long long       statNg_     = 0;   // 总 NG
    unsigned long long       statSeq_    = 0;

    // 持久化：文件路径 + 脏标志 + 上次落盘时刻
    std::string      statFile_;
    bool             statDirty_   = false;
    uint64_t         statSavedNs_ = 0;

    MotionSafety motionSafety_;
    ResultSequenceMonitor sequenceMonitor_;
    // 不连续物料过滤脉冲（见 motionPieceKeepOn 的说明）
    bool motionPieceKeepOn_  = false;
    long motionPieceKeepLen_ = 0;
    // 卡型号（母工程 lineEdit_banka_leixing）。现场测试机是"类型 2、数量 1"
    // （docs/现场与测试环境.md），与 MotionHost 的默认值一致。
    int motionStationType_    = 2;
    // ★ 拍照脉冲点的**默认值**（用户 2026-09-12：「就按照我之前给的设置为默认」）。
    //   现场工程 示例产品 的真实值（控制与通信/motion_control_archive.csv）：
    //     device0 点位 21234 输出位号 0 动作 17 延时 1
    //     device1 点位 57777 输出位号 1 动作 17 延时 1
    //     device2 点位 97444 输出位号 2 动作 17 延时 1
    //     device3 点位 122222 输出位号 3 动作 18 延时 1
    //   这样新工程不用一个个手填；用户改了会被产品 xml 覆盖。
    CameraPoint motionPoints_[kMaxCameraSlots];   // 初值在构造函数里填，见 makeDefaultMotionPoints()
    // 把默认拍照点填进 out（**不要**写成返回数组：C++ 里数组不能按值返回，
    // lambda 返回它会退化成指针，然后赋值给数组就是编译错）。
    static void fillDefaultMotionPoints(CameraPoint* out);
    bool        autoInitOnStart_ = false;
    int   motionStopDelaySec_ = 15;   // 默认 15 秒，见 motionStopDelaySec() 的说明
    static constexpr bool kDefaultMotionClearBeforeStart = false;
    std::atomic<bool> motionClearBeforeStart_{kDefaultMotionClearBeforeStart};
    // ★★ 2026-09-21 吹气模式 A/B（手册 §3.6）：默认 **A**（保住现场口径；方案见
    //   docs\说明_2026-09-21_运控吹气模式A_B_实施方案.md）。B 由运控页切。
    int    motionBlowMode_         = 0;
    double motionCamResultDelayMs_ = 100.0;   // 手册建议 > "触发→出结果"的时间
    // ★★ 2026-09-21：**本次运行真正生效的**吹气模式（在「开始」那一刻、与下发给宿主
    //   同一个值的地方钉下来 —— 见 `pushMotionFilterConfig()`）。
    //
    //   为什么不能直接用 motionBlowMode_：用户在**运行中**把单选一改，`motionBlowMode_` 立刻变了，
    //   可是宿主那边的模式要等下一次「开始」（`Sorting_Start(Mode)` 才生效）——
    //   两边一旦不一致就会出现：切到 B 的那一瞬间我们不再发总判定，而板卡也还没切到"自动综合"
    //   ⇒ **中间这一段一颗都不吹**（现场最难查的那种"跑着跑着不吹了"）。
    //   所以：**改单选 → 下次「开始」才生效，两侧同时切**，运行期间用这个快照。
    int    effectiveBlowMode_      = 0;

    // ★★★ 轮次号的**全机共用脉冲基准**（见 CameraPipeline::setTriggerBase）：
    //   所有相机用同一个基准算 `trigId - 基准`，同一颗料在各相机上才是同一个轮次号。
    //   原来每台各记基准 ⇒ 同一颗料轮次号差常数 ⇒ 一轮永远凑不齐 ⇒ 全判 NG。
    //   ⚠ 只作用于 `trigId > 0` 的相机后端；真机（海康/度申，trigId 恒 0）走帧号基线那条路。
    std::atomic<uint64_t> trigBase_{~0ULL};
    // ★ 2026-09-21：对账诊断（只有 YJ_DIAG=1 时才每 1 秒打一条；停机收尾那条不受它控制）
    bool     motionAccountDiag_   = false;
    uint64_t motionAccountNextNs_ = 0;
    // ★★ 2026-09-21：**本轮运行期间板卡计数的峰值**。
    //   为什么需要它：停机收尾会 `Sorting_Close`，而 Close **会清板卡计数** ——
    //   直接读"现在"的话，收尾那条对账全是 0（现场看着像"一颗都没吹"）。
    //   所以运行中一直记峰值，收尾时按峰值报（谁大用谁），并标出来。
    BoardStatus motionPeakStatus_{};
    std::vector<SyntheticOptions> inject_;
    std::vector<int>              algoDelayUs_;
    std::vector<AlgorithmConfig>  algos_;
    // ★ 2026-09-21：日志里"有效票 x/n 台"的兜底分母（参与位取不到时用它）
    int                           batchSizeForLog_ = 1;
    std::vector<CameraConfig>     camCfgs_;
    std::vector<size_t>           frameCap_;
    std::vector<size_t>           resultCap_;
    // ★★ **默认开**。用户 2026-09-12 把口径说死了：
    //   「**不管有没有点开始，只要算法启用了某个相机，那他就要一直算**；
    //     启用算法、有图像来就要计算」。
    //   所以：工作线程**随相机打开就起来**，启用算法的相机**一直在判**，
    //   跟点不点「开始」无关（点开始只是**额外**把判定计入统计）。
    //   不想处理某台 → 到算法设置页把它那个「启用本相机算法」去掉勾。
    std::atomic<bool>             algoPreview_{true};
    std::vector<bool>             outputs_;   // 哪一台是带输出相机（只允许一台）
    int                           focused_ = 0;

    // ★ 默认**用真机相机**（用户 2026-09-12：「开始，是整个软件开始，应该有个默认加载，
    //   如果加载了相机都是准备好了的，有硬件触发，那就应该有图像」）。
    //   原来是 false = 默认合成台架 —— 结果就是在真机上打 DOUT 触发相机，画面毫无反应，
    //   因为跑的根本是合成相机（它们不理板卡，自己在内部定时器上出图）。
    //   开不起来的那一台仍会逐台回退成合成并在报警里写明原因，不会把整条线拖死。
    bool        useRealCameras_ = true;
    std::string cameraError_;
    // rebuild() 里真实相机**真正打开成功**了几台（合成台架恒 0）。
    // prepare() 靠它汇报"相机这一级就绪没有"，而不是去重复打开设备 ——
    // 真实相机是在 rebuild() → makeVendorCamera() 里就 open() 的。
    int         realCamerasOpened_ = 0;
    // 相邻相机间距。台架默认只给 1 个节拍（40ms）：
    // 取值只影响**合成台架**的仿真，真实相机模式下相位由板卡的脉冲点位决定。
    // 现场实值是几百 ms ~ 1s+，那会让 5 台跨度 1.2s 以上、测试热身都跑不完；
    // 要按现场尺度仿真，界面上或在测试里显式设。
    uint64_t    stationSpacingUs_ = 40000;

    // 硬触发脉冲源：走硬触发模式的相机都挂在这一串脉冲上，
    // 因此 5 路的轮次号由同一个脉冲号给出，天然对齐。
    TriggerBus triggerBus_;

    std::atomic<bool>   running_{false};
    // 「停止」已下达、但轴还在转（在途料要走完）—— 见 serviceStopping 的说明。
    std::atomic<bool>   stopping_{false};
    // 是否**已经看到**板卡把延时停机挂上了（stopInMs > 0）。
    //   ⚠ 不能只看"stopInMs == 0"就收尾：sendStop 是异步的，收到之前它也是 0。
    bool                stopArmedSeen_ = false;
    // ★ 兜底：停机最多等多久（延时秒数 + 宽限）。
    //   ⚠ 为什么必须有：宿主的延时收尾是"到点才执行"，而它开头是
    //     `if (stopAtNs_ == 0 || !board_) return;` —— **板卡没开时它永远不执行**，
    //     `stopInMs` 就一直是 >0，我们会**永远停在"停机中"**（视觉链路不拆、界面不对劲）。
    //     有这条兜底，最坏情况也只是晚一点收工。
    uint64_t            stopDeadlineNs_ = 0;

    // ================= ★★ 2026-10-20：吹料看护自停后的**自动重启** =================
    //
    //   用户要求：「停机完毕多少秒再自动启动（输入框，默认 2 秒）。因为停机是有延时的，
    //   **一定要等延时完毕了、停了，才能启动**。而且启用也是调用正常的启动按钮。」
    //
    //   实际执行点在 `pollMotionEvents()` —— 它每 200ms 跑一次、站在任何页面都有效、
    //   界面卡了也不受影响（和"硬件开始按钮 → startRun()"是同一个通道）。
    //
    //   ★ 状态机本身是纯逻辑（`AutoRestartAfterBlowStuck`），"必须先看到停机中、
    //     再看到停机完毕、然后才计 N 秒"这三条硬规矩都在里面，有单测。
    //   ★ 下面是给界面读的**只读快照**（`autoRestartInfo()`），走原子量避免跨线程竞争。
    AutoRestartAfterBlowStuck autoRestart_;
    std::atomic<bool>     arArmed_{false};        // 正在等（停机中 或 倒计时中）
    std::atomic<bool>     arWaitingStop_{false};  // 还在等"停机完毕"
    std::atomic<int>      arRemainMs_{0};         // 倒计时剩余毫秒（只显示）
    std::atomic<int>      arCount_{0};            // 已自动重启次数（只显示）
    // ---- 两段式第一段的结果（prepare 置位，startRun 不碰它）----
    std::atomic<bool>   prepared_{false};
    // prepare() 打开的板卡由 unprepare() 负责关回去；**不是它开的就不动**。
    bool                boardOpenedByPrepare_ = false;

    std::atomic<long>   ok_{0};
    std::atomic<long>   ng_{0};
    std::atomic<long>   invalid_{0};
    std::string         lastReason_;

    std::atomic<bool>   stopPending_{false};
    mutable std::mutex  stopMtx_;
    std::string         stopReason_;
};

} // namespace yj
