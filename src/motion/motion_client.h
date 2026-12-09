#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "core/bounded_queue.h"
#include "motion/motion_board.h"

namespace yj {

// 运控客户端（第 4 条）。第一期是进程内桩，第二期起改成**真子进程**：
//
//   父进程(视觉/统计) ──┐
//                       │  CreateProcess(同一个 EXE + --motion-host)
//                       ├── 管道①  result   父→子  高频：每颗料一条判定
//                       ├── 管道②  control  父→子  低频：急停/清报警/设速度/脉冲点位
//                       └── 管道③  status   子→父  回执与事件
//
// 为什么是三条而不是母工程的一条 socket（a_move_car_process_proxy.cpp:22 起）：
//   母工程把高频的 result 和低频的 stop/estop 塞在同一条 socket 里，
//   两者按到达顺序排队。结果是**急停要等前面几百条 result 走完才轮到**，
//   现场表现就是"点了停止 LCD 还在飞快跳数"。
//   拆成两条**命令**通道之后，急停物理上不可能被结果挡住；
//   子进程再用两个线程分别读，控制线程置停机标志、结果线程取件前查它，
//   于是急停的生效时间只取决于线程调度，与积压深度无关。
//   第三条（status）是回执/事件通道，方向相反，与"急停能不能插队"无关 ——
//   它存在只是为了能"设置完读回来"，而不是靠猜。
//
// 另外补上母工程缺的三样：协议版本号、请求 ID、结果的件号（母工程也有一半）。
class MotionClient {
public:
    struct Config {
        // ★ 是否真的起子进程。
        //   默认**关**：测试 exe（test_core/test_rules）里 main() 不处理 --motion-host，
        //   一旦默认自动起子进程，它们会把自己再拉一份、并行跑一遍测试 —— 那是灾难。
        //   生产路径由 App 在初始化时打开（src/app/app.cpp 的 App::init）。
        bool         spawnChild = false;
        // 宿主 exe。空 = 当前模块（与母工程 applicationFilePath() 同义）。
        std::wstring hostExe;
        int          connectTimeoutMs = 3000;
    };

    struct Stats {
        uint64_t sent        = 0;   // 已发出的结果数
        uint64_t consumed    = 0;   // 已交出去（写进管道 / 桩消费）的结果数
        uint64_t pending     = 0;   // 尚在队列里
        uint64_t dropped     = 0;   // 队列满被丢掉的（就是"发不出去"的真实代价）
        uint64_t maxLatencyUs = 0;  // 从交卷到被消费的最长排队
        uint64_t cadenceUs   = 0;   // 实际平均节拍
        uint64_t ticks       = 0;   // 节拍数
        bool     stopped     = false;
        // ---- 以下来自子进程（未接子进程时全 0）----
        bool     connected   = false;
        uint64_t childReceived = 0; // 子进程收到的结果条数
        uint64_t childApplied  = 0; // 子进程调用板卡吹气的原始次数
        uint64_t childAppliedSinceClear = 0; // 运控页显示值
        uint64_t childSkipped  = 0; // 因停机被丢弃的积压结果
        uint64_t childEstopAt  = 0; // 处理急停那一刻已执行的结果数（越小越好）
        uint64_t protoErrors   = 0;
        // ---- ★★ 2026-09-21 吹气模式 A/B：相机结果通道 ----
        uint64_t camVerdictOk  = 0; // 我们上报给板卡的"某台相机 OK"条数
        uint64_t camVerdictNg  = 0; // 我们上报给板卡的"某台相机 NG"条数
        uint64_t camVerdictDropped = 0; // 上报队列满被丢的（非零就是违反"一帧都不能少"）
    };

    MotionClient();
    ~MotionClient();

    MotionClient(const MotionClient&)            = delete;
    MotionClient& operator=(const MotionClient&) = delete;

    void setConfig(const Config& c);
    Config config() const;
    // 便捷开关（App 初始化时打开；测试自己决定）
    void setSpawnChild(bool on);
    bool spawnChild() const;

    // 起子进程 + 建三条管道 + 握手。已连上时直接返回 true。
    // 失败返回 false —— 调用方自己决定要不要继续（视觉链路不因为运控起不来就停）。
    bool ensureConnected();
    bool connected() const { return connected_.load(); }
    std::string lastError() const;

    // start/stop 只管**发送线程** —— 子进程活到 disconnect() 为止。
    // 为什么不让 stop() 顺手把子进程杀掉：母工程也是让子进程活满整个代理的生命周期
    // （a_move_car_process_proxy 构造时起、析构时才停），
    // 因为 Runtime 每次 rebuild 都会 stopRun/startRun 一轮，
    // 每轮都 CreateProcess+握手的话，一次相机数调整要多花几百毫秒，且板卡状态会被反复重置。
    void start();
    void stop();
    // 显式断开并关掉子进程（析构里也会做）
    void disconnect();

    // ================= 结果通道（必须非阻塞） =================
    // 调用者是视觉/统计线程，绝不允许运控侧的慢动作把视觉链路拖住。
    void sendResult(uint64_t roundId, bool ok);
    // flag 语义与母工程 chulijieguo_hanshu_vst 一致（a_move_car.cpp:3027）：
    //   1=OK、2=NG、3..12=自定义出料口(param=flag-2)
    void sendResultFlag(uint64_t roundId, int flag);

    // ★★ 2026-09-21 吹气模式 A/B：**每台相机一算出结果就上报**（官方手册 §3.6 要求）。
    //   `cam` 是 1 起的相机号；flag 1=OK、2=NG（我们的 Invalid 也按 NG 上报）。
    //   宿主侧按当前吹气模式分派：
    //     · 模式1（B 板卡自动综合）：`MCF_Sorting_Set_Camera_Result_OK/NG_Net(cam)`
    //     · 模式0（A 我们自己综合）：`MCF_Sorting_Set_Camera_Result_Data_Net(cam, flag)`
    //   走的是**已有的结果通道**（非阻塞、容量 4096），不会拖住视觉线程。
    //   ★★ 2026-09-21（吹气模式 A）：还要带上**轮次号** —— 模式0 的吹气用的是
    //     **板卡的件号**，而"这条结果属于哪一轮"只有我们这边知道；
    //     宿主靠 (轮次 → 板卡件号) 的对齐表才能发出正确的吹气指令
    //     （见 motion/piece_sync.h 的说明）。
    void sendCameraVerdict(int cam, int flag, uint64_t roundId);

    // ★ 吹气模式（手册 §3.6）：0 = 用户综合（A）、1 = 板卡自动综合（B）。
    //   ⚠ 它在"开始筛选"那一刻定（`Sorting_Start(Mode)`），运行中改不了。
    bool setBlowMode(int mode);
    // ★ 相机结果延时计数（手册 §3.4）：触发拍照后延时多少毫秒**件号+1**。
    //   必须大于"触发→软件出结果"的时间（否则结果挂到隔壁颗）。
    bool setCameraResultDelayMs(double ms);

    // 件号：与母工程 Virtual_Piece_Cross_Camera 同义（从 1 起，每条结果 +1）
    uint64_t virtualPiece() const { return virtualPiece_.load(); }

    // ================= 控制通道（低频，绝不排在结果后面） =================
    // 主界面帧号 +1。主程序每画一帧调一次。
    // 为什么需要它：宿主那边的"进程心跳"只能证明主程序**进程**还活着，
    // 区分不了"主程序活着但界面已经卡死"。帧号停住才是卡死的直接证据 ——
    // 状态里回带的 uiSeq 就是它，主程序卡死时这个数会停住。
    void pokeUi() { uiSeq_.fetch_add(1); }
    uint64_t uiSeq() const { return uiSeq_.load(); }

    bool sendStart();
    bool sendStop();          // 正常停机（轴平滑停，走宿主存的延时停机秒数）
    // 延时停机秒数：按「停止」后先等在途料走完再关筛选/停轴。默认 15。
    bool sendStopDelaySec(int sec);
    bool sendEstop();         // 急停（轴立即停 + 报警）
    bool sendClearAlarm();
    // ★ 2026-10-20：**只亮红灯**（蜂鸣器挂在红灯上）。与 `sendClearAlarm` 相反。
    //   唯一用途：吹料看护自停时"勾了自动重启就不亮红灯"，而自动重启**放弃**时补亮。
    bool sendAlarmLight();
    bool sendClearCounts();
    // 关闭筛选 —— **官方文档写明的唯一"清来料/相机/吹气计数"手段**。
    // ⚠ 它会同时作废筛选配置，所以调用方必须跟着重下配置再 sendStartSorting()。
    bool sendCloseSorting();
    // 只开筛选：不 JOG、不打灯、不改进料（与 sendStart 那条完整启动路不同）。
    bool sendStartSorting();
    bool sendClearEncoder();
    // ★ 立即停轴 + 断进料，**不带报警** —— 退出前用（见宿主那条命令的说明）。
    bool sendStopAxisNow();

    // ---- 打开板卡 / 关闭板卡 ----
    //
    // ★ 上面那组 `ensureConnected/disconnect` 管的是**子进程 IPC**，这两个管的是**板卡**。
    //   用户 2026-09-12：「打开卡 / 关闭卡这两个按钮怎么没有？」
    //
    // 两组 API，用途分得很清楚，**别混用**：
    //   sendOpen/sendClose —— 发了就算（写进控制管道即返回 true）。
    //     给 Runtime::prepare/unprepare 用：那两处是初始化的一个步骤，
    //     "卡到底开没开"由随后的 queryStatus 读回来判，不看这里的返回值。
    //   openBoard/closeBoard —— **同步等回执**，等板卡真的回了成/败才算数。
    //     给界面用：点了按钮必须当场知道结果，不能靠"过一会儿看状态变没变"。
    //
    // stationType：卡型号（母工程 `lineEdit_banka_leixing`，现场是 2）。
    //   ⚠ 它是**请求值**：SDK 的 Open 会把实际识别到的型号**回填**进 stationType_，
    //     所以要显示"实际是什么卡"得看 BoardStatus::stationType（status() 里）。
    bool sendOpen(unsigned short stationType = 2, unsigned short stationNumber = 0);
    bool sendClose();
    bool openBoard(unsigned short stationType, unsigned short stationNumber,
                   std::string* err = nullptr);
    bool closeBoard(std::string* err = nullptr);

    // ---- 外部输出位：打一发脉冲（母工程 chufa_waishe / external_gpio）----
    // **相机的硬触发线就接在这些输出位上**（现场 DOUT0~3），
    // 所以这是"手动触发一次拍照"的入口；第二步转盘转起来后，板卡按点位自动打的
    // 也是同一批位号（CameraPoint::actionIO）。
    //
    // 语义照抄母工程：立刻 Close(低电平/动作) → 延时 holdMs → Open(高电平/不动作)。
    // **空闲态是高电平**，脉冲是往下拉的那一拍（MCDLL_Define.h:119-120）。
    //
    // 走**控制通道**：这条命令要能被急停插队，绝不能排在结果通道后面。
    bool sendExternalGpio(unsigned short bank, unsigned short io, int holdMs);
    // ★ 持续电平置位（不自动复位）—— 与 sendExternalGpio 的"打一发"不同，
    //   见 IMotionFacade::setOutputBit 的说明。
    bool setOutputBit(unsigned short io, bool on);
    // ★ 「清队列」：把**还没发出去**的结果丢掉，返回丢了几条。
    //   见实现里的说明 —— 新版要清的是主程序侧这个待发队列，不是宿主的。
    int  clearResultQueue();
    // 不连续物料/多感应的保持长度（脉冲，0 = 不启用）。见 IMotionFacade 的说明。
    bool setPieceKeepLength(unsigned long pulses);
    bool setServoEnable(unsigned short axis, bool enable);
    // 点动：正/负方向靠 signedSpeed 的符号（母工程就是这么做的）。
    bool sendJog(double signedSpeed, double accel);
    bool setSpeed(double pulsesPerSec);      // MCF_JOG_Net 的 dMaxV
    bool setAccel(double pulsesPerSec2);     // MCF_Set_Axis_Stop_Profile_Net 的 dMaxA
    bool setCameraPoint(unsigned short cam, const CameraPoint& p);
    // ---- 现场档案里的那几组参数（整组下发，设完能用 queryStatus 读回来）----
    // 为什么整组下发而不是逐项：拆成十几条命令的话，中途断一次就留下半套参数，
    // 而半套参数下轴照样能转 —— 那种"看起来正常"最危险。
    bool setAxisParams(const AxisParams& p);
    bool setIoMap(const IoMap& m);
    bool setSafety(const MotionSafety& s);
    bool setBoardCameraSlots(int n);
    // 触发相机数 / 吹料口数（母工程 MCF_Sorting_Camera_Blow_Config_Net）
    bool setCameraBlowConfig(unsigned short cameraNumber, unsigned short blowNumber);
    // 仿真参数：板卡调用耗时 / 料距。真板卡接上后这两项就没有意义了。
    bool setBoardDelayMs(int ms);
    bool setPiecePitch(long pulses);

    // 同步取回子进程状态（带超时）。用于"设置完读回来"，也用于测试。
    bool       queryStatus(BoardStatus& out, int timeoutMs = 1000);
    // 最近一次读到的状态（由 status 线程持续刷新，非阻塞，UI 可以直接读）
    BoardStatus lastStatus() const;
    bool       ping(int timeoutMs = 1000);

    Stats  stats() const;
    void   setCadenceUs(uint64_t us) { cadenceUs_.store(us); }

    // ★★ 把**父进程侧**的通信统计清零 —— 界面上那个「相机反馈」就是这里的 consumed。
    //
    //   用户 2026-09-14：「相机反馈这个数字能清0吗」。
    //   它统计"已交给运控的结果数"，从**进程启动**起一直累加，从来没有归零的路 ——
    //   而「清计数」按钮原来只发了一条板卡命令，那条命令本身还是空实现
    //   （母工程不发板卡命令），**按了什么都不会变**。
    //
    //   子进程原始计数照常累计，「触发吹气」和「已吹气」的显示从本次清零起算。
    void resetCommStats()
    {
        sent_.store(0);
        consumed_.store(0);
        dropped_.store(0);
        maxLatencyUs_.store(0);
        ticks_.store(0);
        cadenceSumUs_.store(0);
        cadenceSamples_.store(0);
        // ★ 2026-09-21：相机结果通道的计数也跟着「清计数」归零
        camVerdictOk_.store(0);
        camVerdictNg_.store(0);
        camVerdictDropped_.store(0);
        resetChildAppliedBaseline();
    }

private:
    struct Item {
        uint64_t roundId;     // 件号（= 母工程的 Virtual_Piece_Cross_Camera）
        uint64_t resultId;    // 聚合器给的轮次号，只用于追溯
        int      flag;        // 1=OK、2=NG、3..12=自定义出料口
        // ★★ 2026-09-21：>0 = 这是"**某台相机的图像结果**"（1 起的相机号），
        //   0 = 老语义（一整颗料的总判定 → 吹气指令）。见 sendCameraVerdict 的说明。
        int      camera;
        uint64_t enqueuedNs;
    };

    void senderLoop();
    void heartbeatLoop();
    bool writeControl(const char* cmd,
                      const std::initializer_list<std::pair<const char*, std::string>>& args);
    bool controlSync(const char* cmd,
                     const std::initializer_list<std::pair<const char*, std::string>>& args,
                     std::string* replyLine,
                     int timeoutMs);
    void closeChild();
    void resetChildAppliedBaseline();

    // 把一条**自带状态字段**的回执（open/close 的回复）解进 lastStatus。
    // 单独抽出来是因为 queryStatus 那条路要等一次额外的往返，而 open/close 的回执
    // 本来就是刷新过的 —— 两条路各写一遍解析，以后加字段必然漏一处。
    void adoptStatusReply(const std::string& line);

    struct Impl;                       // 管道/进程句柄都藏在 .cpp 里，头文件不引 windows.h
    std::unique_ptr<Impl> impl_;

    Config cfg_;
    mutable std::mutex cfgMtx_;
    mutable std::mutex errMtx_;
    std::string        lastError_;

    BoundedQueue<Item>    queue_{4096};
    std::thread           th_;
    std::atomic<bool>     quit_{false};
    std::atomic<bool>     running_{false};
    std::atomic<bool>     connected_{false};
    std::atomic<uint64_t> cadenceUs_{20000}; // 默认 20ms 一个工位节拍（桩模式用）

    std::atomic<uint64_t> sent_{0};
    std::atomic<uint64_t> consumed_{0};
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> maxLatencyUs_{0};
    std::atomic<uint64_t> ticks_{0};
    std::atomic<uint64_t> lastTickNs_{0};
    std::atomic<uint64_t> cadenceSumUs_{0};
    std::atomic<uint64_t> cadenceSamples_{0};
    std::atomic<bool>     stopped_{false};
    std::atomic<uint64_t> virtualPiece_{1};
    // ★★ 2026-09-21 相机结果通道的计数（见 Stats）
    std::atomic<uint64_t> camVerdictOk_{0};
    std::atomic<uint64_t> camVerdictNg_{0};
    std::atomic<uint64_t> camVerdictDropped_{0};
    std::atomic<uint64_t> uiSeq_{0};      // 主界面帧号（pokeUi 自增，心跳里带给宿主）
    std::atomic<uint64_t> hbSent_{0};     // 已发心跳条数
    std::atomic<uint64_t> hbLastNs_{0};   // 上次发心跳的时刻（发送线程自己用）
};

} // namespace yj
