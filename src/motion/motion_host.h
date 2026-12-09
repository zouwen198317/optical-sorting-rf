#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "motion/motion_board.h"
#include "motion/aggregate_piece_trace.h"
#include "motion/motion_ipc.h"
#include "motion/piece_sync.h"   // ★ 吹气模式 A：轮次号 ↔ 板卡件号 的对齐器（见该文件说明）
#include "motion/motion_watchdog.h"   // ★ 第 4 条看护的判据（纯逻辑，可单测）

namespace yj {

// ============================ 运控子进程宿主 ============================
// 对应母工程的 a_move_car_process_host.cpp（那里是个 QObject + QLocalServer）。
//
// ★ 与母工程最大的差别：**两条命令通道 + 两个线程**。
//   母工程只有一条 socket、一个事件循环：`result`（每颗料一条，高频）和 `estop`
//   （人命关天，低频）排在同一个队列里按到达顺序处理。结果是急停要等前面
//   积压的几百条 result 全部走完才轮到 —— 现场现象就是"点了停止 LCD 还在飞快跳数"。
//   这里：
//     · result 通道 → resultLoop 线程：逐条取、逐条吹
//     · 控制通道   → controlLoop 线程：**立刻执行**，并置停机标志
//     · resultLoop 每取一条**先查停机标志**，置上了就直接丢弃
//   于是急停的生效时间只取决于"控制线程被调度到"（毫秒级），
//   与 result 通道积压多少条无关 —— 这一条有 tests/test_motion.cpp 专门盯着。
//
// ★ 线程分工（每个线程的"能阻塞多久"是设计过的，不是随手分的）：
//     main  看护循环（20ms 轮询两条命令通道是否都断开）。**不做任何阻塞的事**。
//     ctl   读控制命令 + 执行。可以有板卡调用那么久的延迟。
//     res   读结果 + 吹气。可以有板卡调用那么久的延迟，但每次取件前查停机标志。
//     pub   每 250ms 推一份状态给主程序。**唯一允许被管道写阻塞的线程** ——
//           万一主程序进程活着却不读管道（界面卡死、缓冲区写满），挡住的只能是它。
//
// ★ 宿主**没有窗口**（用户 2026-09-12 要求删掉应急窗口）。
//   原来还有一条"窗口线程 → 队列 → 控制线程"的写操作通路，随窗口一起删了。
class MotionHost {
public:
    // 默认 false = 认真板卡；MCDLL_NET.dll 加载不到就拿不到板卡，
    // 宿主照常起但所有板卡命令回错误 —— **绝不静默回退仿真**。
    MotionHost(HANDLE resultRead, HANDLE controlRead, HANDLE statusWrite);
    ~MotionHost();

    MotionHost(const MotionHost&)            = delete;
    MotionHost& operator=(const MotionHost&) = delete;

    int run();   // 起三条工作线程 + 看护循环，直到 quit 或两条命令通道都断开

private:
    void controlLoop();
    void resultLoop();
    void publishLoop();

    // 状态快照缓存。publishLoop（允许阻塞的线程）定期刷，
    // replyStatus / 状态推送都读它 —— 控制线程因此不用现查板卡。
    void refreshSnapshot();

    // 控制命令的执行体。跑在 controlLoop 线程上 —— 所以这里绝不能做慢事，
    // 否则急停就跟母工程一样被排到后面去了。
    void executeControl(const std::string& line);

    // ============ ★★ 动作体：IPC 命令 与 硬件输入位 **共用这一份** ============
    //
    // 母工程 a_move_car.cpp:2477 里，硬件「启动」输入位触发的动作就是
    // `on_pb_start_zhuandong_clicked()` —— **和界面按钮同一个槽函数**。
    // 这里照做：命令处理只负责回执，动作体抽出来给两条路共用。
    // 分开写两份的话，硬件按钮和界面按钮迟早走成两套行为。
    short doStart();     // 返回板卡 rc（0 = 成功）
    void  doStop();
    void  doEstop();

    // ★★ 硬件按钮监听（母工程那三条 jiankong_*_yinganniu_thred 的等价物）
    //
    //   母工程 a_move_car.cpp:2260-2268 起三条 detached 线程：
    //     急停 Sleep(30) / 启动 Sleep(50) / 停止 Sleep(50)
    //   每轮读一次对应 IO 点号的输入位，**低电平且没触发过**就执行动作（边沿）。
    //   我们挂在 controlLoop 上（10ms 一轮），不另起线程。
    void serviceInputButtons();

    // ============ ★★ 安全与监控三条（母工程那三套看护的等价物）============
    //
    //   三条**各自由一个复选框把关**（safety_ 里那三个 bool），不勾就整条不生效。
    //   全部挂在已有的轮询/帧钩子上，**不新增线程、稳态不新增 SDK 调用**。
    //
    //   ② 断链就停：把「主机没消息超过 N 毫秒 → 板卡把某输出位拉掉」这套配置下发给板卡。
    //      现场接的是**直振**（断料即停）。不勾就发 (0,0) 撤销。
    //      母工程 apply_pc_disconnect_stop_guard（a_move_car.cpp:2923-2970）。
    void applyLinkTimeoutGuard();

    //   ① 启动几分钟不操作就报警：从"开卡"或"勾上这个框"起算，到点**只点灯**
    //      （红亮/绿灭/黄灭），不停机、不弹窗 —— 与母工程 give_warning 一致。
    //      点「开始」/关卡时取消。母工程 idle_start_warning_supervisor_loop（:2900-2921）。
    void armIdleWarning(bool on);
    void serviceIdleWarning();

    //   ③ 无物料停机：以「来料感应输入位的**电平翻转**」为有料事件；
    //      连续 N 秒没有翻转、且轴在转 → 立即停机（停轴 + 关筛选 + 断料 + 红灯）。
    //      母工程 check_no_object_warning + stop_inmidier（:1977-2055 / :2972-3004）。
    //      ⚠ 母工程硬编码读 IN0；这里按**用户在 IO 点号里配的来料感应位**读。
    void serviceNoMaterial();
    void resetNoMaterialMonitor();

    //   ④ 光纤涨而吹料不涨 → 停机（2026-09-22 用户新增的第 4 条看护）
    //
    //      判据（用户原话）：「光纤感应数有增加，而吹料不管是 NG 还是 OK，
    //      就是**总吹料没有增加**，一定时间内（比如默认 200 秒）→ 就停机」。
    //      现场含义：料一颗颗过去了，但一个都没吹出去 ——
    //      吹气链路（气阀 / DOUT / 结果通道）坏了，再转只会往下游堆废品。
    //
    //      ★ 数据来源就是 `refreshSnapshot()` 每 50ms 已经读回来的那几个计数，
    //        **不新增 SDK 调用、不新增线程**（挂在既有 10ms 控制轮询上）。
    //      ★★ 只在"光纤**又**涨了一颗"的那一拍判超时：光纤不再涨 = 没有新料，
    //        那是「无物料停机」那条的事，不该由这条报（否则两条会抢着停）。
    void serviceBlowStuck();
    void resetBlowStuckMonitor();

    // ★★★ 2026-10-20（用户要求）：**两条吹料异常判据共用的停机动作**。
    //
    //   用户原话：「欠账超限就停机……**就和「光纤涨而吹料不涨就停机」这个条件一样停机**，
    //   复用那个自动启动的打勾」。
    //
    //   ⇒ 停轴 + 关筛选 + 断料 + 绿灯灭 + 红灯（勾了自动重启就不亮）+ ++evSelfStopBlow_ + ++evStop_
    //     这一整段**只写一份**，两条判据都走它，保证行为逐行一致。
    //   ⇒ `reason` 进日志；`reasonCode` 回传给父进程用来挑报警文案
    //     （1 = 200 秒没吹 / 2 = 欠账超限）；`value` = 欠账颗数（判据①时传 0）。
    void stopForBlowProblem(const char* reason, int reasonCode, long long value);

    MotionSafety safety_;          // 安全与监控配置（由 setSafety 命令送进来）
    // ① 不操作报警
    bool     idleArmed_  = false;
    bool     idleWarned_ = false;
    uint64_t idleBeginNs_ = 0;
    // ③ 无物料停机（-1 = 还没播种过第一拍）
    int      noMatLastLevel_ = -1;
    uint64_t noMatLastToggleNs_ = 0;
    bool     noMatTriggered_ = false;
    // ④ 光纤涨而吹料不涨（0 = 这个窗口还没开）
    BlowStuckDetector blowStuckWatch_;        // ★ 判据（见 motion_watchdog.h）
    bool              blowStuckTriggered_ = false;
    // ⑤ 2026-10-20：**欠账超限**（光纤比吹料多出 K 颗就停）—— 抓"偶尔吹一颗"那种
    BlowShortfallDetector blowShortfallWatch_;
    bool                  blowShortfallTriggered_ = false;
    // 自停原因回带（给父进程挑报警文案）：0 无 / 1 200秒没吹 / 2 欠账超限
    int                  selfStopReason_ = 0;
    long long            selfStopValue_  = 0;

    // 输入位监听的状态：每个位一份闩。
    //
    //   latched     = 已触发、等松开（防"按住不放反复启动"）
    //   initialized = 已经取过基线
    //
    // ★ 判定是**按下沿**（不是松开）：一按下去就动作 ——
    //   用户 2026-09-14：「按下去启动，那就应该**类似点击软件按钮那样启动**，
    //   而不是松开才启动」。
    //
    // ★ initialized 这一层是**我们比母工程多的**，为了不"自己启动"：
    //   开卡的**第一拍只取基线、不触发**（那时读到什么就认什么）。
    //   之后只有相对这个基线的**变化**才动作。
    //   母工程的闩初值直接就是"可触发"，上电时若那个输入恰好是低（浮点/常闭），
    //   机器会自己启动。
    //   ⚠ 代价：开卡那一瞬间如果按钮**正按着**，那次不算（要再按一下）；
    //     松开着的正常情况不受影响 —— 按下去立刻动作。
    struct InputLatch {
        int  io          = -1;
        bool latched     = false;
        bool initialized = false;
    };
    InputLatch inStart_;
    InputLatch inStop_;
    InputLatch inEstop_;

    // ★★★ 硬件按钮**事件计数** —— 每按一下（按下沿）+1，随状态报给主程序。
    //
    //   用户 2026-09-15：「我按硬件**开始**按钮就是**要启动的**…这两个按钮是**同步的**，
    //   有个**状态联动**的问题吧」—— 原来硬件事件**只活在子进程里**，父进程完全不知道：
    //     · 硬件「启动」→ 只有板卡 jog（链路没起、拍照配置没重下）→ 转盘转但**黑屏**
    //     · 硬件「停止」/ 急停 → 父进程也不知道 → **界面还显示"在跑"**
    //   现在子进程只**记账**，父进程比对变化后走 `Runtime::startRun()/stopRun()`
    //   —— 和界面按钮**完全同一条路**。
    //
    //   ⚠ 用计数不用布尔：按钮是**电平**信号，按住不放会一直高；
    //     计数 = 边沿一次 +1，语义最准。
    unsigned int evStart_ = 0;
    unsigned int evStop_  = 0;
    unsigned int evEstop_ = 0;
    // ★★ 2026-09-22：**安全看护自停**的边沿计数（目前只有「吹料看护」）。
    //   理由与上面三个相同，另外多一条：上位机要靠它区分
    //   "人按的停止"和"看护自己停的"—— 后者要在界面报警列表里留一条**带原因**的记录
    //   （见 BoardStatus::evSelfStopBlow / Runtime::pollMotionEvents）。
    //   ⚠ 无物料停机**不加**这个计数：它是正常生产事件（料走完了），
    //     给它亮报警只会天天响红灯；那条保持"只亮板卡红灯"的老行为。
    unsigned int evSelfStopBlow_ = 0;

    // ---- external_gpio（母工程 a_move_car_process_host.cpp:160-187）----
    // 打一发外部输出位 = **两拍**：立刻 Close（低电平/动作）→ 延时 → Open（高电平/不动作）。
    // 相机的硬触发线接的就是这些位号，所以这就是"手动触发拍照"那根杆子。
    //
    // ★ 第二拍绝不能靠在 controlLoop 里 sleep(delay) 实现 —— 那会把急停排到延时后面，
    //   正是这套"两条通道 + 两个线程"架构当初要消灭的现象。
    //   母工程用 QTimer::singleShot；这里没有 Qt 事件循环，而 controlLoop 本来
    //   就以 10ms 为周期轮询（readLine(line, 10) 超时即返回），就挂在它上面。
    struct PendingOutput {
        uint64_t       reopenAtNs = 0;
        unsigned short io         = 0;
        unsigned short bank       = 0;
    };
    std::vector<PendingOutput> pendingOutputs_;
    // 到点的输出位拉回"不动作"。**只在 controlLoop 里调**（它是唯一该碰板卡的线程之一）。
    void servicePendingOutputs();
    // 排一发脉冲。holdMs < 0 归零（与母工程 qMax(0, delay) 一致）。
    void pulseOutput(unsigned short io, unsigned short bank, int holdMs);

    void writeStatus(const std::string& line);
    void replyOk(unsigned long long req);
    void replyErr(unsigned long long req, const char* why);
    // 把板卡返回值转成回执：0 = 成功；其余一律回**错误**，包括
    // `McfMotionBoard::kNotImplemented`（真卡上还没接线的那几个）。
    // ★ 绝不给"设了但其实没下发"的假象 —— 在这台带真实转盘的机器上，
    //   那种"看起来正常"比直接报错危险得多。
    void replyBoardResult(unsigned long long req, short rc, const char* what);
    // eventName != nullptr → 当成主动推送的 event=status；否则当成对 req 的回执
    void replyStatus(unsigned long long req, const char* eventName = nullptr);
    void event(const std::string& name, const std::string& detail = std::string());

    // 真板卡。**可能为 null** —— 用户 2026-09-12 明确「不要什么仿真」，
    // 所以 MCDLL_NET.dll 加载不到时工厂返回 nullptr 而不是回退仿真卡。
    // 这时宿主照常起（管道照跑，界面能看见原因），但所有板卡命令回错误。
    std::unique_ptr<IMotionBoard> board_;
    std::string                   boardError_;   // 板卡不可用的原因（给界面看）

    PipeStream result_;    // 父 → 子：高频结果
    PipeStream control_;   // 父 → 子：低频控制 / 急停
    PipeStream status_;    // 子 → 父：回执与事件

    std::mutex statusMtx_; // 三个线程都会往 status 通道写

    std::thread ctlTh_;
    std::thread resTh_;
    std::thread pubTh_;

    // ★ 宿主**没有窗口**（用户 2026-09-12：「运控应急窗口要删除，不要这个东西」）。
    //   原来这里有一条"窗口线程 → uiQueue_ → controlLoop"的写操作队列，
    //   以及那个队列的耗时探测（uiProbe）、宿主自己的板卡 facade —— 全随窗口一起删了。
    //   宿主现在就是一个纯后台进程：跑三条管道、执行控制命令、推状态。

    // 界面状态缓存（board_->status() 的结果，由 publishLoop 定期刷新）
    mutable std::mutex snapMtx_;
    BoardStatus        snap_;

    std::atomic<bool>          quit_{false};
    std::atomic<bool>          halted_{false};   // ★ 停机标志：result 线程每次取件前查它
    std::atomic<unsigned long long> received_{0};
    std::atomic<unsigned long long> applied_{0};
    std::atomic<unsigned long long> skipped_{0};
    std::atomic<unsigned long long> estopCount_{0};
    std::atomic<unsigned long long> estopAtApplied_{0};
    std::atomic<unsigned long long> protoErrors_{0};
    // ★★ 2026-09-21 吹气模式 A/B（手册 §3.6）：
    //   blowMode_ = 0 用户综合（A）/ 1 控制卡自动综合（B）—— 由上位机下发、Start 时用；
    //   camResultDelayMs_ = 相机结果延时计数（§3.4），Start 前逐台下发给板卡。
    int    blowMode_          = 0;
    double camResultDelayMs_  = 100.0;
    // 相机结果通道的计数（诊断/对账用：收了多少条、应用到板卡多少条）
    std::atomic<unsigned long long> camVerdictRecv_{0};
    std::atomic<unsigned long long> camVerdictApplied_{0};
    // ★★ 2026-09-21 吹气模式 A：轮次号 ↔ **板卡件号** 的对齐器（见 motion/piece_sync.h）。
    //   · 每写完一条相机结果就回读 `Get_Camera_Result_Updata` 把 (轮次, 件号) 登记进来；
    //   · 收到"整颗料的总判定"时，用**板卡的件号**发吹气指令（我们自己的号板卡不认）；
    //   · `pieceSync_.mismatch()` 长期必须是 0（非 0 = 编号已经错开，要报警）。
    PieceSync pieceSync_;
    AggregatePieceTrace aggregatePieceTrace_;
    // 板卡实测"图像处理时间"（手册 Get_Camera_Handle_Time）：给「结果延时计数」定值用。
    //   ★★ 2026-09-23：**只统计有效样本**（1..kCamHandleTimeMaxMs）。
    //     现场出现 2147436373ms 那种无效值（板卡在件号/时序不对时回的），
    //     如果不筛，它会把这几个"最大值"永久顶住 —— 见 BoardStatus 里那段说明。
    std::atomic<unsigned long> camHandleMaxMs_{0};    // 本次运行里**有效**样本的最大值
    std::atomic<unsigned long> camHandleRawMax_{0};   // 含无效样本的原始最大值（排查用）
    std::atomic<unsigned long long> camHandleSamples_{0};   // 有效样本数
    std::atomic<unsigned long long> camHandleBad_{0};       // 无效（超范围）样本数
    // 模式A 里"还没回读到板卡件号就先发吹气"的次数（**不该长期非 0** —— 会吹错/不吹）
    std::atomic<unsigned long long> blowPieceSyncWarned_{0};
    // ★★ 2026-10-19：模式A 下**查不到板卡件号 ⇒ 这一颗没吹**的次数（必须 0）。
    //   与上面那个语义不同：上面是"以前会猜一个号硬吹"，现在改成"不吹"
    //   （宁可漏吹一颗，也不吹到隔壁颗把好料踢进 NG 箱）。
    std::atomic<unsigned long long> blowSkipped_{0};
    // ★ 2026-09-22：父进程发下来的**相机通道数**（`MCF_Sorting_Camera_Blow_Config_Net` 的第一个参数）。
    //   用途：凡是"逐台相机"下发的入口（现在是「结果延时」）都按**它**当上限，
    //   别再写死 `1..8` —— 写死会干两件坏事：
    //     ① 现场只有 4 路时，给第 5~8 路下发会被板卡回 `-16 没有此轴号/相机号`，
    //        而我们把"第一个非 0 的 rc"当整批结果打出去 ⇒ 日志里看着像"延时没设上"（其实是好的）；
    //     ② 现场哪天用 9 路以上相机，`1..8` 会把 **9..N 路的结果延时漏设** ⇒ 那几台串颗。
    //   `0` = 还没被配置过（老宿主 / 刚起进程）⇒ 退回老的 `1..8` 兜底。
    int camChannels_ = 0;

    // ---- 主程序心跳 ----
    // 心跳只能证明主程序**进程**还活着；帧号停住才是"界面卡死"的证据。
    // 两者分开报，是为了让现场能一眼分清"主程序没了"和"主程序还在但界面死了"。
    std::atomic<unsigned long long> hbCount_{0};
    std::atomic<unsigned long long> hbLastNs_{0};
    std::atomic<unsigned long long> uiSeq_{0};
    std::atomic<unsigned long long> uiSeqChangedNs_{0};
    // 注：原来还有 winCreatedMs_（建窗耗时）与 uiWorkUs_/uiWorkDone_（窗口线程写操作探测），
    // 随应急窗口一起删了。

    // 轴参数：面板下发时收下，「启动」时拿去 JOG（母工程本就是分散下发的）。
    AxisParams axis_;
    // IO 点号：启动/停机序列要按它开关 振动盘/直振/流水线出料口/灯。
    IoMap      io_;

    // ---- 「启动」后延时打开进料 ----
    // 母工程 on_pb_start_zhuandong_clicked:2694-2696 开两个**并行**线程：
    //   t1 转盘（亮灯→开筛选→JOG），t2 进料（Sleep(2500) 后才开振动盘/直振/出料口）。
    // 所以**转盘先转，2.5 秒后才振动进料**。
    // 这里用同一个 10ms 轮询延迟触发，不另起线程也不 sleep controlLoop。
    uint64_t feederOnAtNs_ = 0;   // 0 = 没有待打开的进料
    void servicePendingFeeders();

    // ---- 延时停机 ----
    // 母工程 jiankong_tingzhi_ruan_anniu_thred:2730 先 Sleep(延时) 再关筛选 ——
    // **等在途那批料走完**。立刻关的话在途物料会被丢。默认 15 秒。
    int      stopDelaySec_ = 15;
    uint64_t stopAtNs_     = 0;   // 0 = 没有待执行的停机收尾
    void servicePendingStop();

    bool     alarm_ = false;

    // 板卡当前开着没有 —— **现查**，不用那 50ms 一轮的快照。
    // 开卡/关卡会改变后面所有动作的语义（对着关着的卡吹气 vs 对开着的卡），
    // 不能拿一份最多滞后 50ms 的状态去决定"要不要真的调 Open"。
    // 只在控制线程上调（允许被板卡调用阻塞）。
    bool boardIsOpen();

    unsigned short stationType_   = 2;   // 卡型号（母工程 lineEdit_banka_leixing，现场 2）
    unsigned short stationNumber_ = 0;   // 站号（SDK 在 Open 之后回填实际值）

    uint64_t t0Ms_ = 0;   // 宿主启动时刻（状态里回带 upMs = 已运行多久）
};

// ---- 命令行分流（照母工程 main.cpp:255-267 的做法）----
//
// 命令行里带 --motion-host 就返回 true，main 据此走"当宿主"的分支，
// 而不是起主界面。为什么用**同一个 EXE** 而不是单独一个 exe：
// 母工程就是这么做的（a_move_car_process_proxy.cpp:93 起的是 applicationFilePath()），
// 好处是分发时只有一个文件，不担心子进程 exe 被漏拷、版本被搞混。
bool motionHostRequested(int argc, char** argv);

// 解析 --ch-result/--ch-control/--ch-status 三个句柄参数并跑宿主。
// 参数缺失 / 句柄无效 → 返回非 0（调用方直接当进程退出码）。
int runMotionHostFromCommandLine(int argc, char** argv);

} // namespace yj
