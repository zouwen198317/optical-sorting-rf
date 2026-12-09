#include "motion/motion_client.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

#include <windows.h>

#include "core/common.h"
#include "motion/motion_ipc.h"
#include "motion/motion_protocol.h"

namespace yj {

namespace {

// 把子进程回的报文解析成板卡状态。
// getStatus 的回执和周期性的 event=status 走的是同一份字段，
// 所以只写一遍 —— 两处各写一遍的话，以后加字段必然漏一处。
void parseStatus(const proto::Msg& m, BoardStatus& s)
{
    s.opened       = m.num("opened", 0) != 0;
    // 卡型号 / 站号：宿主一直在回带这两个字段，但**在此之前没人解析** ——
    // 于是界面上那个「卡类型」永远只能显示用户自己填的，看不到板卡实际认成了什么。
    s.stationType   = static_cast<unsigned short>(m.num("stationType", 0));
    s.stationNumber = static_cast<unsigned short>(m.num("stationNumber", 0));
    s.servoEnabled = m.num("servo", 0) != 0;
    s.alarmed      = m.num("alarm", 0) != 0;
    s.moving       = m.num("moving", 0) != 0;
    // 「停止」已下达、轴还在转时的剩余毫秒数（0 = 没有在停机）。见 BoardStatus::stopInMs。
    s.stopInMs     = static_cast<long long>(m.num("stopInMs", 0));
    s.encoder      = static_cast<long>(m.num("encoder", 0));
    s.encoderValid = m.num("encoderValid", 0) != 0;
    s.position     = static_cast<long>(m.num("position", 0));
    s.cmdSpeed     = m.real("cmdSpeed", 0.0);
    s.curSpeed     = m.real("curSpeed", 0.0);
    s.accel        = m.real("accel", 0.0);
    s.piecesCrossed = static_cast<unsigned long>(m.num("pieces", 0));
    s.blowOk       = static_cast<unsigned long>(m.num("blowOk", 0));
    s.blowNg       = static_cast<unsigned long>(m.num("blowNg", 0));
    s.blowCustom   = static_cast<unsigned long>(m.num("blowCustom", 0));
    s.blownPieces  = static_cast<unsigned long>(m.num("blown", 0));
    s.missed       = static_cast<unsigned long>(m.num("missed", 0));
    // ★ 2026-09-21 吹气模式 A/B：模式1 的综合统计 + 宿主生效的模式与相机结果通道计数。
    //   缺失时保持 0（**不猜**）—— 老宿主不发这些字段时，界面上就是 0，不会假装有。
    s.blowResultOk   = static_cast<unsigned long>(m.num("blowResOk", 0));
    s.blowResultNg   = static_cast<unsigned long>(m.num("blowResNg", 0));
    s.blowResultMiss = static_cast<unsigned long>(m.num("blowResMiss", 0));
    s.blowCheckLose  = static_cast<unsigned long>(m.num("blowLose", 0));
    s.blowMode       = static_cast<unsigned short>(m.num("blowMode", 0));
    s.camVerdictRecv    = static_cast<unsigned long long>(m.num("camRecv", 0));
    s.camVerdictApplied = static_cast<unsigned long long>(m.num("camApplied", 0));
    // ★★ 2026-09-21 吹气模式 A 的自校验 + 板卡实测处理时间（缺失保持 0，不猜）
    s.pieceSyncSamples  = static_cast<unsigned long long>(m.num("pieceSync", 0));
    s.pieceSyncMismatch = static_cast<unsigned long long>(m.num("pieceMis", 0));
    s.pieceSyncFallback = static_cast<unsigned long long>(m.num("pieceFb", 0));
    s.pieceHoldWarned   = static_cast<unsigned long long>(m.num("pieceHold", 0));
    // ★★ 2026-10-19：模式A 下"查不到件号 ⇒ 没吹"的次数（**必须 0**）
    s.blowSkipped       = static_cast<unsigned long long>(m.num("blowSkipped", 0));
    s.boardPiece        = static_cast<unsigned long>(m.num("boardPiece", 0));
    s.aggregateSequence = static_cast<uint64_t>(m.num("aggSequence", 0));
    s.aggregateBoardPiece = static_cast<uint64_t>(m.num("aggBoardPiece", 0));
    s.aggregatePairSamples = static_cast<uint64_t>(m.num("aggPairN", 0));
    s.aggregatePairMismatches = static_cast<uint64_t>(m.num("aggPairMis", 0));
    s.aggregatePairEpoch = static_cast<uint64_t>(m.num("aggPairEpoch", 0));
    s.aggregatePieceValid = m.num("aggPieceValid", 0) != 0;
    s.camHandleMaxMs    = static_cast<unsigned long>(m.num("camHandle", 0));
    // ★★ 2026-09-23：这个值的有效性与样本数（现场出现过 2147436373ms 的无效值）
    s.camHandleRawMax   = static_cast<unsigned long>(m.num("camHandleRaw", 0));
    s.camHandleBad      = static_cast<unsigned long long>(m.num("camHandleBad", 0));
    s.camHandleValid    = static_cast<unsigned long long>(m.num("camHandleN", 0));
    s.pointCount   = static_cast<int>(m.num("points", 0));
    s.hostUpMs     = static_cast<unsigned long long>(m.num("upMs", 0));
    s.hbCount      = static_cast<unsigned long long>(m.num("hbCount", 0));
    s.uiSeq        = static_cast<unsigned long long>(m.num("uiSeq", 0));
    // 注：原来这里还解析 hasWindow/winVisible/winFail*/hostPid/winCreatedMs/uiMode/
    // uiModeNote 一组"宿主应急窗口"字段 —— 随窗口一起删了（2026-09-12）。

    // 外部输出位（相机硬触发线接的就是这些）。
    // 回带"打了几发"是为了让"点了按钮但板卡没动"当场看得出来。
    s.outputPulses    = static_cast<unsigned long>(m.num("outPulses", 0));
    s.lastOutputIo    = static_cast<unsigned short>(m.num("outLastIo", 0));
    s.lastOutputLevel = static_cast<unsigned short>(m.num("outLastLevel", 1));
    // 16 路输入口电平（缺失时保持 0 = 没读到，**不猜**）
    s.inputLo = static_cast<unsigned long>(m.num("inLo", 0));
    s.inputHi = static_cast<unsigned long>(m.num("inHi", 0));
    // 跳过的信号数（缺失时 0 —— 老宿主不发这个字段时界面显示 0，不猜）
    s.piecePass = static_cast<unsigned long>(m.num("piecePass", 0));

    // 档案里那几组参数：字段名与 motion_host.cpp 的 appendStatusFields 一一对应
    s.boardCameraSlots = static_cast<int>(m.num("boardSlots", kMaxCameraSlots));

    s.axis.axisIndex    = static_cast<int>(m.num("ax_axis", 0));
    s.axis.stationIndex = static_cast<int>(m.num("ax_station", 0));
    s.axis.stopCurve    = static_cast<int>(m.num("ax_stopCurve", 0));
    s.axis.posMode      = static_cast<int>(m.num("ax_posMode", 0));
    s.axis.initSpeed    = m.real("ax_initSpeed", 0.0);
    s.axis.runSpeed     = m.real("ax_runSpeed", 0.0);
    s.axis.accel        = m.real("ax_accel", 0.0);
    s.axis.jerk         = m.real("ax_jerk", 0.0);
    s.axis.endSpeed     = m.real("ax_endSpeed", 0.0);
    s.axis.motionDir    = static_cast<int>(m.num("ax_dir", 0));
    s.axis.maxSizePos   = static_cast<long>(m.num("ax_maxSizePos", 0));
    s.axis.minSizePos   = static_cast<long>(m.num("ax_minSizePos", 0));
    s.axis.minDistPos   = static_cast<long>(m.num("ax_minDistPos", 0));
    s.axis.minTimeGapMs = static_cast<int>(m.num("ax_minTimeGap", 0));
    s.axis.inputFilter  = static_cast<int>(m.num("ax_inputFilter", 0));

    // ★★ 硬件按钮事件计数（主程序靠它做"状态联动"：硬件「开始」= 执行界面「开始」）
    s.evStart = static_cast<unsigned int>(m.num("ev_start", 0));
    s.evStop  = static_cast<unsigned int>(m.num("ev_stop",  0));
    s.evEstop = static_cast<unsigned int>(m.num("ev_estop", 0));
    // ★ 2026-09-22：安全看护自停计数（目前只有「吹料看护」这条会 +1）。
    //   上位机靠它区分"人按的停止"和"看护自己停的"，后者要亮一条带原因的报警。
    s.evSelfStopBlow = static_cast<unsigned int>(m.num("ev_selfBlow", 0));
    // ★ 2026-10-20：自停原因（1 = 200 秒没吹 / 2 = 欠账超限）+ 欠账颗数
    s.selfStopReason = static_cast<unsigned int>(m.num("ev_selfReason", 0));
    s.selfStopValue  = static_cast<unsigned long long>(m.num("ev_selfValue", 0));

    s.io.danbu          = static_cast<int>(m.num("io_danbu", 0));
    s.io.fuwei          = static_cast<int>(m.num("io_fuwei", 0));
    s.io.jiting         = static_cast<int>(m.num("io_jiting", 0));
    s.io.lailiaoganying = static_cast<int>(m.num("io_lailiao", 0));
    s.io.qidong         = static_cast<int>(m.num("io_qidong", 0));
    s.io.tingzhi        = static_cast<int>(m.num("io_tingzhi", 0));
    s.io.chuliao        = static_cast<int>(m.num("io_chuliao", 0));
    s.io.hongdeng       = static_cast<int>(m.num("io_hongdeng", 0));
    s.io.huangdeng      = static_cast<int>(m.num("io_huangdeng", 0));
    s.io.jinliao        = static_cast<int>(m.num("io_jinliao", 0));
    s.io.lvdeng         = static_cast<int>(m.num("io_lvdeng", 0));
    s.io.zhendongpan    = static_cast<int>(m.num("io_zhendongpan", 0));
    s.io.zhizhen        = static_cast<int>(m.num("io_zhizhen", 0));
    s.io.chuliaokouliux = static_cast<int>(m.num("io_chuliaokouliux", 0));

    s.safety.idleAlarm          = m.num("sf_idleAlarm", 0) != 0;
    s.safety.idleAlarmMinutes   = static_cast<int>(m.num("sf_idleMin", 0));
    s.safety.stopOnPcDisconnect = m.num("sf_stopOnPcDisc", 0) != 0;
    s.safety.pcDisconnectMs     = static_cast<int>(m.num("sf_pcDiscMs", 0));
    s.safety.stopOnNoMaterial   = m.num("sf_stopOnNoMat", 0) != 0;
    s.safety.noMaterialSec      = static_cast<int>(m.num("sf_noMatSec", 0));
    s.safety.stopOnBlowStuck    = m.num("sf_stopOnBlowStuck", 0) != 0;
    s.safety.blowStuckSec       = static_cast<int>(m.num("sf_blowStuckSec", 0));
    // ★ 2026-10-20：吹料看护自停后的自动重启
    s.safety.stopOnBlowStuckAutoRestart =
        m.num("sf_blowStuckAutoRestart", 0) != 0;
    s.safety.blowStuckAutoRestartSec =
        static_cast<int>(m.num("sf_blowStuckAutoRestartSec", 2));
    // ★ 2026-10-20：欠账超限停机（判据②）
    s.safety.stopOnBlowShortfall =
        m.num("sf_stopOnBlowShortfall", 0) != 0;
    s.safety.blowShortfallPieces =
        static_cast<int>(m.num("sf_blowShortfallPieces", 100));

    for (int i = 0; i < kMaxCameraSlots; ++i)
    {
        char k[24];
        std::snprintf(k, sizeof(k), "cam%d", i + 1);
        if (m.num(k, 0) == 0)
            continue;
        CameraPoint& p = s.points[i];
        p.enabled = true;
        std::snprintf(k, sizeof(k), "cam%d_pos", i + 1);
        p.position = static_cast<long>(m.num(k, 1000));
        std::snprintf(k, sizeof(k), "cam%d_dir", i + 1);
        p.motionDir = static_cast<unsigned short>(m.num(k, 0));
        std::snprintf(k, sizeof(k), "cam%d_mode", i + 1);
        p.actionMode = static_cast<unsigned short>(m.num(k, 0));
        std::snprintf(k, sizeof(k), "cam%d_io", i + 1);
        p.actionIO = static_cast<unsigned short>(m.num(k, 0));
        std::snprintf(k, sizeof(k), "cam%d_delay", i + 1);
        p.delayMs = m.real(k, 0.0);
        std::snprintf(k, sizeof(k), "cam%d_trig", i + 1);
        s.cameraTrig[i] = static_cast<unsigned long>(m.num(k, 0));
    }
}

// 子进程侧的运行计数（和板卡状态不是一回事，单独放）
struct ChildCounters {
    uint64_t received   = 0;
    uint64_t applied    = 0;
    uint64_t skipped    = 0;
    uint64_t estops     = 0;
    uint64_t estopAt    = 0;
    uint64_t protoErrors = 0;
    bool     halted     = false;
};

} // namespace

// ============================ 实现体 ============================
// 所有 Win32 细节都关在这里，头文件保持干净（runtime.h 会包含 motion_client.h，
// 不该顺带把 windows.h 灌进整条包含链）。
struct MotionClient::Impl {
    HANDLE process = nullptr;
    DWORD  pid     = 0;

    PipeStream resultWrite;    // 父 → 子（结果）
    PipeStream controlWrite;   // 父 → 子（控制/急停）
    PipeStream statusRead;     // 子 → 父（回执/事件）

    std::thread       statusTh;
    std::atomic<bool> statusQuit{false};
    // 心跳线程：从连上到断开，一直每 1s 报一次"主程序进程还活着"。
    // 为什么不挂在发送线程上：发送线程只在 start() 之后才跑，也就是说
    // 主程序开着但还没按"启动"的这段时间是没有心跳的 —— 应急窗口上会一直显示
    // "未收到"，看着像出了故障。而"主程序还在不在"跟跑没跑，是两回事。
    std::thread       hbTh;
    std::atomic<bool> hbQuit{false};
    std::atomic<uint64_t> hbLastNs{0};   // 心跳线程自己用：距离上一条够 1s 了吗

    std::atomic<uint64_t> nextReq{1};

    // 回执配对：控制线程按 req 把回执塞进 replies，等待方醒来取走。
    // 有请求 ID 才能这么干 —— 母工程没有 ID，只能按到达顺序猜。
    std::mutex              waitMtx;
    std::condition_variable waitCv;
    std::map<uint64_t, std::string> replies;

    std::mutex  ctlMtx;        // 控制通道写锁：多个线程都可能发控制命令
    std::mutex  statusMtx;     // 保护 lastStatus / lastCounters
    BoardStatus   lastStatus;
    ChildCounters lastCounters;
    uint64_t childAppliedBaseline = 0;  // 由 statusMtx 保护
};

MotionClient::MotionClient() : impl_(std::make_unique<Impl>()) {}

MotionClient::~MotionClient()
{
    stop();
    disconnect();
}

void MotionClient::setConfig(const Config& c)
{
    std::lock_guard<std::mutex> lk(cfgMtx_);
    cfg_ = c;
}

MotionClient::Config MotionClient::config() const
{
    std::lock_guard<std::mutex> lk(cfgMtx_);
    return cfg_;
}

void MotionClient::setSpawnChild(bool on)
{
    std::lock_guard<std::mutex> lk(cfgMtx_);
    cfg_.spawnChild = on;
}

bool MotionClient::spawnChild() const
{
    std::lock_guard<std::mutex> lk(cfgMtx_);
    return cfg_.spawnChild;
}

std::string MotionClient::lastError() const
{
    std::lock_guard<std::mutex> lk(errMtx_);
    return lastError_;
}

// ============================ 起子进程 ============================
bool MotionClient::ensureConnected()
{
    if (connected_.load())
        return true;

    Config cfg;
    {
        std::lock_guard<std::mutex> lk(cfgMtx_);
        cfg = cfg_;
    }
    if (!cfg.spawnChild)
        return false;

    // ---- 宿主 exe 路径 ----
    std::wstring exe = cfg.hostExe;
    if (exe.empty())
    {
        wchar_t buf[MAX_PATH * 2] = {};
        const DWORD n = ::GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
        if (n == 0)
            return false;
        exe.assign(buf, n);
    }

    // ---- 三条管道 ----
    // 方向   父端          子端          谁可继承
    // result  写(writeEnd)  读(readEnd)   读端给子
    // control 写(writeEnd)  读(readEnd)   读端给子
    // status  读(readEnd)   写(writeEnd)  写端给子
    PipePair resultPipe, controlPipe, statusPipe;
    // 缓冲给大：result 是高频的，4KB 一秒就写满，父进程的发送线程会堵在 WriteFile 上
    if (!makePipe(resultPipe, 256 * 1024, /*inheritRead=*/true, /*inheritWrite=*/false) ||
        !makePipe(controlPipe, 8 * 1024,  /*inheritRead=*/true, /*inheritWrite=*/false) ||
        !makePipe(statusPipe, 256 * 1024, /*inheritRead=*/false, /*inheritWrite=*/true))
    {
        std::lock_guard<std::mutex> lk(errMtx_);
        lastError_ = "创建匿名管道失败";
        return false;
    }

    // ---- 命令行：把三个句柄的**数值**传过去 ----
    // 句柄继承是按原值复制进子进程句柄表的，所以子进程拿到的值就是父进程看到的这个值。
    const HANDLE childResult  = resultPipe.readEnd.raw();
    const HANDLE childControl = controlPipe.readEnd.raw();
    const HANDLE childStatus  = statusPipe.writeEnd.raw();

    wchar_t cmd[1024];
    // 命令行参数：宿主是同一个 exe + `--motion-host`（见 motion_host.cpp 的参数解析）。
    // 生产路径不带它 → 宿主认真板卡 → MCDLL_NET.dll 加载不到就没有板卡，
    // 而不是悄悄给一张仿真卡（用户 2026-09-12：「不要什么仿真」）。
    std::swprintf(cmd, 1024,
                  L"\"%ls\" --motion-host --ch-result=0x%llX --ch-control=0x%llX --ch-status=0x%llX%ls",
                  exe.c_str(),
                  static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(childResult)),
                  static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(childControl)),
                  static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(childStatus)),
                  L"");

    // ---- 只把这 3 个句柄交给子进程 ----
    // 不用 PROC_THREAD_ATTRIBUTE_HANDLE_LIST 的话，bInheritHandles=TRUE 会把父进程
    // 所有可继承句柄（相机 SDK 的设备句柄、日志文件…）一股脑复制给子进程。
    STARTUPINFOEXW si {};
    si.StartupInfo.cb = sizeof(si);
    SIZE_T attrSize = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<char> attrBuf(attrSize > 0 ? attrSize : 1);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());

    HANDLE inherit[3] = { childResult, childControl, childStatus };
    bool attrOk = ::InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attrSize) != FALSE;
    if (attrOk)
    {
        attrOk = ::UpdateProcThreadAttribute(si.lpAttributeList, 0,
                                             PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                             inherit, sizeof(inherit),
                                             nullptr, nullptr) != FALSE;
    }

    PROCESS_INFORMATION pi {};
    std::vector<wchar_t> cmdLine(cmd, cmd + std::wcslen(cmd) + 1);

    BOOL ok = FALSE;
    DWORD lastErr = 0;
    if (attrOk)
    {
        ok = ::CreateProcessW(
            exe.c_str(),
            cmdLine.data(),
            nullptr, nullptr,
            TRUE,                                        // bInheritHandles
            EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW,
            nullptr, nullptr,
            reinterpret_cast<LPSTARTUPINFOW>(&si), &pi);
        if (!ok)
            lastErr = ::GetLastError();
        ::DeleteProcThreadAttributeList(si.lpAttributeList);
    }
    else
    {
        lastErr = ::GetLastError();
    }

    if (!ok)
    {
        std::lock_guard<std::mutex> lk(errMtx_);
        lastError_ = "起运控子进程失败，GetLastError=" + std::to_string(lastErr);
        return false;
    }

    ::CloseHandle(pi.hThread);
    impl_->process = pi.hProcess;
    impl_->pid     = pi.dwProcessId;

    // 父进程这边把"给子进程用的那一端"关掉，否则管道永远等不到 EOF
    resultPipe.readEnd.close();
    controlPipe.readEnd.close();
    statusPipe.writeEnd.close();

    impl_->resultWrite  = std::move(resultPipe.writeEnd);
    impl_->controlWrite = std::move(controlPipe.writeEnd);
    impl_->statusRead   = std::move(statusPipe.readEnd);

    // ---- 回执/事件读取线程 ----
    impl_->statusQuit.store(false);
    impl_->statusTh = std::thread([this]() {
        while (!impl_->statusQuit.load())
        {
            std::string line;
            if (!impl_->statusRead.readLine(line, 50))
            {
                if (impl_->statusRead.peerClosed())
                    break;   // 子进程没了
                continue;
            }

            proto::Msg m;
            if (!proto::parse(line, m))
                continue;

            if (m.has("req"))
            {
                const uint64_t id = static_cast<uint64_t>(m.num("req", 0));
                // req=0 是宿主那条应急窗口按钮产生的回执（它没有请求方）。
                // 存进去也没人取，只会白占一个位置 —— 直接忽略。
                if (id != 0)
                {
                    std::lock_guard<std::mutex> lk(impl_->waitMtx);
                    impl_->replies[id] = line;
                    impl_->waitCv.notify_all();
                }
            }
            else if (m.str("event") == "status")
            {
                // 子进程每 250ms 主动推一份状态。有了它，UI 读 lastStatus()/stats()
                // 永远是新鲜的，不用为了看一个编码器值去开一次 IPC 往返。
                std::lock_guard<std::mutex> lk(impl_->statusMtx);
                parseStatus(m, impl_->lastStatus);
                ChildCounters& c = impl_->lastCounters;
                c.received    = static_cast<uint64_t>(m.num("received", 0));
                c.applied     = static_cast<uint64_t>(m.num("applied", 0));
                c.skipped     = static_cast<uint64_t>(m.num("skipped", 0));
                c.estops      = static_cast<uint64_t>(m.num("estops", 0));
                c.estopAt     = static_cast<uint64_t>(m.num("estopAt", 0));
                c.protoErrors = static_cast<uint64_t>(m.num("protoErr", 0));
                c.halted      = m.num("halted", 0) != 0;
            }
            else if (m.str("event") == "opened")
            {
                std::lock_guard<std::mutex> lk(impl_->statusMtx);
                impl_->lastStatus.opened = true;
            }
            else if (m.str("event") == "openFailed")
            {
                // 走 sendOpen()（只发不等）那条路开卡失败时，这里是**唯一**能接住它的地方 ——
                // 没有它就只剩一个 opened=false，和"卡根本没接"长得一模一样。
                // （界面走的是同步的 openBoard()，那条路自己带失败原因，不靠这里。）
                std::lock_guard<std::mutex> lk(errMtx_);
                lastError_ = "打开板卡失败，板卡返回 " + m.str("detail", "?");
            }
        }
    });

    // ---- 握手：能来回一趟才算连上 ----
    // 不握手就"当它连上了"的话，子进程其实崩了的情况会被蒙混过去，
    // 一直到第一次急停没反应才发现，那时候已经在现场了。
    connected_.store(true);
    if (!ping(cfg.connectTimeoutMs))
    {
        connected_.store(false);
        closeChild();
        std::lock_guard<std::mutex> lk(errMtx_);
        if (lastError_.empty())
            lastError_ = "运控子进程起来了但握手失败";
        return false;
    }

    // 连上就开始报心跳（不等 start()）——"主程序还在不在"跟"跑没跑"是两回事，
    // 应急窗口上那行状态从连上那一刻起就该是准的。
    impl_->hbQuit.store(false);
    impl_->hbLastNs.store(0);
    impl_->hbTh = std::thread(&MotionClient::heartbeatLoop, this);
    return true;
}

void MotionClient::closeChild()
{
    connected_.store(false);

    impl_->hbQuit.store(true);
    if (impl_->hbTh.joinable())
        impl_->hbTh.join();
    impl_->statusQuit.store(true);
    if (impl_->statusTh.joinable())
        impl_->statusTh.join();
    {
        std::lock_guard<std::mutex> lock(impl_->statusMtx);
        impl_->lastStatus = {};
        impl_->lastCounters = {};
        impl_->childAppliedBaseline = 0;
    }

    impl_->resultWrite.close();
    impl_->controlWrite.close();
    impl_->statusRead.close();

    if (impl_->process != nullptr)
    {
        if (::WaitForSingleObject(impl_->process, 200) == WAIT_TIMEOUT)
            ::TerminateProcess(impl_->process, 0);
        ::CloseHandle(impl_->process);
        impl_->process = nullptr;
    }
    impl_->pid = 0;
}

// ============================ 启动 / 停止 ============================
void MotionClient::start()
{
    if (running_.exchange(true))
        return;
    quit_.store(false);
    queue_.reopen();

    Config cfg;
    {
        std::lock_guard<std::mutex> lk(cfgMtx_);
        cfg = cfg_;
    }
    if (cfg.spawnChild)
        ensureConnected();   // 起不来也不拦着 —— 视觉链路照跑，stats 里能看见没连上

    th_ = std::thread(&MotionClient::senderLoop, this);
}

void MotionClient::stop()
{
    if (!running_.exchange(false))
        return;
    quit_.store(true);
    queue_.close();
    if (th_.joinable())
        th_.join();
    // 子进程**不**在这里杀（见头文件里的说明）：它活到 disconnect() / 析构。
    // 发送线程退出后队列里可能还压着几条没写出去的结果，
    // 下次 start() 前 queue_.reopen() 会把它们清掉（stop 之后再到的判定本来就过期了）。
}

void MotionClient::disconnect()
{
    if (connected_.load() && impl_->controlWrite.valid())
    {
        // 礼貌地请子进程自己退，超时就杀了它。
        // 先发 quit 是为了让子进程有机会把板卡收尾（关筛选、轴停），
        // 直接 TerminateProcess 会让板卡停在一个说不清的状态上。
        writeControl("quit", {});
    }
    closeChild();
}

// ============================ 结果通道 ============================
void MotionClient::sendResult(uint64_t roundId, bool ok)
{
    sendResultFlag(roundId, ok ? 1 : 2);
}

void MotionClient::sendResultFlag(uint64_t roundId, int flag)
{
    // 件号在**发送侧**自增，与子进程是否收到无关 ——
    // 母工程也是这么做的（a_move_car_process_proxy.cpp:335：
    // `Virtual_Piece_Cross_Camera.fetch_add(1)`），因为件号代表"第几颗料"，
    // 是转盘上的物理事实，而不是"成功发出去几条"。
    // 板卡那边的 MCF_Sorting_Set_Trig_Blow_*_Net(piece) 要的就是这个号。
    Item it;
    it.camera     = 0;                            // 0 = 总判定（吹气指令）
    it.roundId    = virtualPiece_.fetch_add(1);   // 从 1 起，与母工程一致
    it.resultId   = roundId;                      // 轮次号另带一份，只用于追溯
    it.flag       = flag;
    it.enqueuedNs = nowNs();

    // 非阻塞：队列满就丢，并**不**回头影响视觉链路。
    // 丢的条数记在 dropped 里 —— "宁可丢一条运控指令，也不让视觉卡一帧"。
    if (queue_.pushFor(std::move(it), 0))
        sent_.fetch_add(1);
    else
        dropped_.fetch_add(1);
}

// ============================================================================
// ★★ 2026-09-21 吹气模式 A/B：**每台相机一算出结果就上报**
//
//   官方手册 §3.6 明确：图片结果要"在**图像处理回调函数**里"发给板卡 ——
//   模式1（B）靠它让板卡自己综合吹气；模式0（A）靠它把板卡件号推起来，
//   我们再按**板卡件号**发吹气指令。
//
//   ⚠ 与 sendResultFlag 一样**非阻塞**（队列满就丢并计数）—— 视觉线程绝不许被运控拖住。
//     丢的条数记在 camVerdictDropped（非 0 就是违反"每一帧都不能少"，要报警）。
// ============================================================================
void MotionClient::sendCameraVerdict(int cam, int flag, uint64_t roundId)
{
    if (cam < 1 || cam > kMaxCameraSlots)
        return;
    Item it;
    it.camera     = cam;                 // >0 ⇒ 宿主按"相机结果"处理
    it.roundId    = 0;                   // 相机结果不带件号（件号由板卡自己管）
    it.resultId   = roundId;             // ★ 模式A 靠它把"我们的轮"对上"板卡的件"
    const int fl  = (flag == 2) ? 2 : 1;
    it.flag       = fl;
    it.enqueuedNs = nowNs();

    if (queue_.pushFor(std::move(it), 0))
    {
        if (fl == 2)
            camVerdictNg_.fetch_add(1);
        else
            camVerdictOk_.fetch_add(1);
    }
    else
    {
        camVerdictDropped_.fetch_add(1);
    }
}

void MotionClient::senderLoop()
{
    Item it;
    while (!quit_.load())
    {
        const uint64_t cadence = cadenceUs_.load();
        const bool got = queue_.popFor(it, 5);

        if (got)
        {
            bool delivered = false;
            if (connected_.load() && impl_->resultWrite.valid())
            {
                // 只做这一件事：把结果写进 result 通道。
                // 这里阻塞（管道满了）没关系 —— 阻塞的是本线程，不是视觉线程。
                proto::Writer w;
                if (it.camera > 0)
                {
                    // ★★ 2026-09-21：**某台相机的图像结果**（吹气模式 A/B 的通道）。
                    //   件号不带 —— 板卡自己按"触发+延时计数"管件号（手册 §3.4/§3.6）。
                    w.add("cmd", std::string("camvert"));
                    w.add("camera", static_cast<long long>(it.camera));
                    w.add("flag", static_cast<long long>(it.flag));
                    // ★ 2026-09-21：带**轮次号** —— 模式A 要用它查"这一轮板卡的件号"
                    //   （见 motion/piece_sync.h）。模式B 用不到，但一起带着，协议只有一份。
                    w.add("round", static_cast<long long>(it.resultId));
                }
                else
                {
                    w.add("cmd", std::string("result"));
                    w.add("piece", static_cast<long long>(it.roundId));   // 件号
                    w.add("flag", static_cast<long long>(it.flag));
                    w.add("round", static_cast<long long>(it.resultId));  // 追溯用
                }

                delivered = impl_->resultWrite.writeLine(w.line());
                if (!delivered)
                {
                    // 写失败 = 子进程没了。不在这里重连（重连要 CreateProcess，很慢），
                    // 只记状态，由上层决定要不要再 ensureConnected()。
                    connected_.store(false);
                }
            }
            (void)delivered;
            consumed_.fetch_add(1);
            const uint64_t latUs = (nowNs() - it.enqueuedNs) / 1000ULL;
            if (latUs > maxLatencyUs_.load())
                maxLatencyUs_.store(latUs);
        }

        // 节拍统计：无论走子进程还是桩，都记一笔"运控自己的节奏"
        const uint64_t now = nowNs();
        const uint64_t last = lastTickNs_.exchange(now);
        if (last != 0 && (now - last) >= cadence * 1000ULL)
        {
            ticks_.fetch_add(1);
            cadenceSumUs_.fetch_add((now - last) / 1000ULL);
            cadenceSamples_.fetch_add(1);
        }

    }
}

void MotionClient::heartbeatLoop()
{
    // ★ 每 1s 给宿主报一次"主程序进程还活着"，顺带把主界面帧号带过去。
    //   为什么要它：应急窗口上那行"主程序：..."是操作员判断"还能不能靠主界面"
    //   的唯一依据。管道通只能说明还没断，说明不了对面还在正常呼吸。
    //   为什么放在**独立线程**上：即使主界面线程整个卡死，这条线程照样在发 ——
    //   于是宿主那边就能区分"进程死了"（心跳断）和"界面死了"（心跳在、帧号停住）。
    while (!impl_->hbQuit.load())
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (impl_->hbQuit.load())
            break;

        // ⚠ 时间戳只能在"真的发了"之后才更新。
        //   先前写成每轮轮询都先 exchange 一次，于是 now-last 永远是 500ms、
        //   永远小于 1s —— 心跳只发出第一条就再也不发了。
        //   现象是应急窗口上心跳条数一直停在 1、帧号永远不动，看着像主界面卡死。
        const uint64_t now = nowNs();
        const uint64_t last = hbLastNs_.load();
        if (last != 0 && (now - last) < 1000000000ULL)
            continue;   // 不到 1s

        if (connected_.load() && impl_->controlWrite.valid())
        {
            proto::Writer w;
            w.add("cmd", std::string("hb"));
            w.add("hb", static_cast<long long>(hbSent_.fetch_add(1)));
            w.add("ui", static_cast<long long>(uiSeq_.load()));
            std::lock_guard<std::mutex> lk(impl_->ctlMtx);
            if (impl_->controlWrite.writeLine(w.line()))
                hbLastNs_.store(now);
        }
    }
}

// ============================ 控制通道 ============================
bool MotionClient::writeControl(
    const char* cmd,
    const std::initializer_list<std::pair<const char*, std::string>>& args)
{
    if (!connected_.load() || !impl_->controlWrite.valid())
        return false;

    proto::Writer w;
    w.add("cmd", std::string(cmd));
    for (const auto& kv : args)
        w.add(kv.first, kv.second);

    // 控制通道是低频的，管道（8KB）不可能被这些小报文填满，
    // 所以这里直接同步写、不排任何队 —— 这正是急停能插队的前提。
    std::lock_guard<std::mutex> lk(impl_->ctlMtx);
    return impl_->controlWrite.writeLine(w.line());
}

bool MotionClient::controlSync(
    const char* cmd,
    const std::initializer_list<std::pair<const char*, std::string>>& args,
    std::string* replyLine,
    int timeoutMs)
{
    if (!connected_.load() || !impl_->controlWrite.valid())
        return false;

    const uint64_t id = impl_->nextReq.fetch_add(1);

    proto::Writer w;
    w.add("cmd", std::string(cmd));
    for (const auto& kv : args)
        w.add(kv.first, kv.second);
    w.add("req", static_cast<long long>(id));

    {
        std::lock_guard<std::mutex> lk(impl_->ctlMtx);
        if (!impl_->controlWrite.writeLine(w.line()))
            return false;
    }

    // 先写后等：回执可能在 writeLine 返回之前就已经到了，
    // 而它一定会在 waitMtx 下被放进 replies —— 所以下面加锁时必然看得见。
    std::unique_lock<std::mutex> lk(impl_->waitMtx);
    const bool ok = impl_->waitCv.wait_for(
        lk, std::chrono::milliseconds(timeoutMs),
        [this, id] { return impl_->replies.find(id) != impl_->replies.end(); });
    if (!ok)
        return false;

    if (replyLine)
        *replyLine = impl_->replies[id];
    impl_->replies.erase(id);
    return true;
}

bool MotionClient::sendStart()
{
    stopped_.store(false);
    if (!writeControl("start", {}))
        return false;
    std::lock_guard<std::mutex> lock(impl_->statusMtx);
    // 宿主在开始时重新从 0 计数。上一次的软件清零基线不能跨次运行。
    impl_->childAppliedBaseline = 0;
    return true;
}
bool MotionClient::sendStopDelaySec(int sec)
{
    return writeControl("setStopDelay", { { "sec", std::to_string(sec < 0 ? 0 : sec) } });
}

bool MotionClient::sendStop()
{
    stopped_.store(true);
    return writeControl("stop", {});
}
bool MotionClient::sendEstop()
{
    stopped_.store(true);
    return writeControl("estop", {});
}
bool MotionClient::sendClearAlarm()
{
    stopped_.store(false);
    return writeControl("clearAlarm", {});
}
// ★ 2026-10-20：**只亮红灯**（不灭、不清任何看护、不动板卡报警位）。
//   唯一用途见 motion_host 的 `cmd=alarmLight`：吹料看护自停时按用户口径
//   "勾了自动重启就不亮红灯"，可万一自动重启**放弃**了，就必须补亮 ——
//   否则现场是"机器停了、没灯、没声、也没重启"，谁都不知道线停了。
bool MotionClient::sendAlarmLight()
{
    return writeControl("alarmLight", {});
}
bool MotionClient::sendCloseSorting()
{
    return writeControl("closeSorting", {});
}

bool MotionClient::sendStartSorting()
{
    return writeControl("startSorting", {});
}

// ★★ 2026-09-21 吹气模式（手册 §3.6）：
//   0 = 用户综合所有相机结果后发送吹气指令（我们的 A 模式）；
//   1 = 控制卡自动综合结果后吹气（B 模式）。
//   ⚠ 它在"开始筛选"那一刻生效（`Sorting_Start(Mode)`），运行中改不了。
bool MotionClient::setBlowMode(int mode)
{
    const int m = (mode == 1) ? 1 : 0;
    return writeControl("setBlowMode", { { "mode", std::to_string(m) } });
}

// ★★ 2026-09-21 相机结果延时计数（手册 §3.4）：
//   "触发相机拍照后延时多少毫秒**件号计数+1**，一般要大于 控制卡从触发到软件出结果的时间"。
//   设小了 ⇒ 板卡件号比我们的结果先走 ⇒ 结果挂到隔壁颗（官方明确警告过）。
bool MotionClient::setCameraResultDelayMs(double ms)
{
    if (ms < 0.0)
        ms = 0.0;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.3f", ms);
    return writeControl("setCamResultDelay", { { "ms", std::string(buf) } });
}

bool MotionClient::sendClearCounts()
{
    // 母工程清计数时会把件号复位（a_move_car_process_proxy.cpp:303 `store(1)`），
    // 不清的话下一次吹气会用上一批的件号，板卡会吹到错误的料上。
    virtualPiece_.store(1);
    return writeControl("clearCounts", {});
}
bool MotionClient::sendStopAxisNow()
{
    return writeControl("stopAxisNow", {});
}

bool MotionClient::sendClearEncoder() { return writeControl("clearEncoder", {}); }
bool MotionClient::sendJog(double signedSpeed, double accel)
{
    // 负速度 = 反方向（母工程 on_pb_start_zhuandong_fxyd_clicked:3412 传的就是 0-Vmax）。
    char v[64] = {};
    std::snprintf(v, sizeof(v), "%.6f", signedSpeed);
    char a[64] = {};
    std::snprintf(a, sizeof(a), "%.6f", accel);
    return writeControl("jog", { { "speed", v }, { "accel", a } });
}

bool MotionClient::sendOpen(unsigned short stationType, unsigned short stationNumber)
{
    return writeControl("open", { { "type", std::to_string(stationType) },
                                  { "num",  std::to_string(stationNumber) } });
}
bool MotionClient::sendClose()        { return writeControl("close", {}); }

namespace {

// 把 "req=N ok=0/1 [err=...]" 这种回执解成人话。
// 回执连 ok 字段都没有（比如回的是 event=...）也当失败 —— 那条不是给我们等的这一条命令的。
std::string replyReason(const std::string& line, const char* what)
{
    proto::Msg m;
    if (proto::parse(line, m) && m.num("ok", 0) != 0)
        return std::string();

    const std::string err = m.has("err") ? m.str("err") : std::string();
    if (!err.empty())
        return std::string(what) + "：" + err;
    return std::string(what) + "：板卡没有回执（报文对不上）";
}

} // namespace

// ★ 同步版：**等板卡真的回了成/败**才返回。
//   为什么不复用 sendOpen + queryStatus：那两步之间有个窗口 ——
//   open 失败时 queryStatus 只会读出 opened=false，**失败原因全丢了**；
//   而"卡型号填错"和"卡根本没接"在界面上长得一模一样。
bool MotionClient::openBoard(unsigned short stationType, unsigned short stationNumber,
                             std::string* err)
{
    std::string line;
    const bool got = controlSync("open",
                                 { { "type", std::to_string(stationType) },
                                   { "num",  std::to_string(stationNumber) } },
                                 &line, 3000);   // 开卡要调 SDK，比普通命令慢，给 3 秒
    if (!got)
    {
        if (err) *err = "运控子进程没有回执（没连上，或开卡超时）";
        return false;
    }

    const std::string why = replyReason(line, "打开板卡失败");
    if (!why.empty())
    {
        if (err) *err = why;
        return false;
    }

    // ★ 宿主回的这条回执**自带刷新过的状态**（open 处理里先 refreshSnapshot 再回），
    //   所以直接拿它更新 lastStatus —— 不必再多发一条 getStatus，
    //   界面点完按钮这一帧显示的就是"已打开"，不会先闪一下"未打开"。
    adoptStatusReply(line);
    return true;
}

bool MotionClient::closeBoard(std::string* err)
{
    std::string line;
    if (!controlSync("close", {}, &line, 3000))
    {
        if (err) *err = "运控子进程没有回执（没连上，或关卡超时）";
        return false;
    }

    const std::string why = replyReason(line, "关闭板卡失败");
    if (!why.empty())
    {
        if (err) *err = why;
        return false;
    }

    adoptStatusReply(line);   // 同 openBoard：回执自带刷新过的状态
    return true;
}

void MotionClient::adoptStatusReply(const std::string& line)
{
    proto::Msg m;
    if (!proto::parse(line, m) || m.num("ok", 0) == 0)
        return;   // 解不动 / 不是成功的回执 —— 调用方已经按失败处理过了

    BoardStatus s;
    parseStatus(m, s);
    std::lock_guard<std::mutex> lk(impl_->statusMtx);
    impl_->lastStatus = s;
}

bool MotionClient::sendExternalGpio(unsigned short bank, unsigned short io, int holdMs)
{
    if (holdMs < 0)
        holdMs = 0;   // 与母工程 qMax(0, delay) 一致
    return writeControl("external_gpio", { { "bank",  std::to_string(bank) },
                                           { "io",    std::to_string(io) },
                                           { "delay", std::to_string(holdMs) } });
}

bool MotionClient::setPieceKeepLength(unsigned long pulses)
{
    // 母工程 MCF_Sorting_Set_Piece_Keep_Net(zhi, STATION_0)，zhi 取自
    // lineEdit_wuliao_bulianxwuliao（a_move_car.cpp:1375-1376 / 2292-2293）。
    return writeControl("set_piece_keep", { { "pulses", std::to_string(pulses) } });
}

int MotionClient::clearResultQueue()
{
    // ★ 「清队列」（母工程 `pushButton_qingduilie`）。
    //
    //   新版没有"宿主的积压队列"可清 —— 宿主的 resultLoop 是**流式**消费的，
    //   取一条应用一条（motion_host.cpp:333）。真正会积压的是**主程序侧这个待发队列**
    //   （视觉跑得比运控快时，结果堆在这里等发送）。
    //   所以"清队列"在这里 = **把还没发出去的结果丢掉**，并如实返回丢了几条。
    //
    //   ⚠ 丢掉的是"还没告诉运控的判定结果" → 这些料**不会被吹**。
    //     调用方（界面）必须把条数报给操作员，不能静默丢掉。
    int n = 0;
    Item it;
    while (queue_.tryPop(it))
        ++n;
    if (n > 0)
        dropped_.fetch_add(static_cast<uint64_t>(n));
    return n;
}

bool MotionClient::setOutputBit(unsigned short io, bool on)
{
    // 与 external_gpio 的区别：这一位**停在**给定电平，不自动复位。
    // 「输出测试」那 16 个复选框用它（勾上就一直输出，取消才放开）。
    return writeControl("set_output_bit", { { "io", std::to_string(io) },
                                            { "on", on ? "1" : "0" } });
}

bool MotionClient::setServoEnable(unsigned short axis, bool enable)
{
    // 极性：**0 = Close（闭合/动作）= 使能有效**，1 = Open（断开/不动作）。
    // 母工程 on_pb_shineng_kai_clicked:3169 用的就是 0。
    return writeControl("setServoEnable", { { "axis", std::to_string(axis) },
                                            { "logic", enable ? "0" : "1" } });
}

bool MotionClient::setSpeed(double pulsesPerSec)
{
    return writeControl("setSpeed", { { "v", proto::fmt(pulsesPerSec) } });
}

bool MotionClient::setAccel(double pulsesPerSec2)
{
    return writeControl("setAccel", { { "a", proto::fmt(pulsesPerSec2) } });
}

bool MotionClient::setCameraPoint(unsigned short cam, const CameraPoint& p)
{
    return writeControl("setCameraPoint",
                        { { "cam", std::to_string(cam) },
                          { "en", p.enabled ? "1" : "0" },
                          { "pos", std::to_string(p.position) },
                          { "dir", std::to_string(p.motionDir) },
                          { "mode", std::to_string(p.actionMode) },
                          { "io", std::to_string(p.actionIO) },
                          { "delay", proto::fmt(p.delayMs) } });
}

// 下面这 4 个用 controlSync（带 req 等回执），不是 writeControl：
// "设完能读回来"这条要求的前提是"设下去了"，拿到回执才算真设下去了。
bool MotionClient::setAxisParams(const AxisParams& p)
{
    std::string line;
    return controlSync("setAxisParams",
                       { { "axis", std::to_string(p.axisIndex) },
                         { "station", std::to_string(p.stationIndex) },
                         { "stopCurve", std::to_string(p.stopCurve) },
                         { "posMode", std::to_string(p.posMode) },
                         { "initSpeed", proto::fmt(p.initSpeed) },
                         { "runSpeed", proto::fmt(p.runSpeed) },
                         { "accel", proto::fmt(p.accel) },
                         { "jerk", proto::fmt(p.jerk) },
                         { "endSpeed", proto::fmt(p.endSpeed) },
                         { "dir", std::to_string(p.motionDir) },
                         { "maxSizePos", std::to_string(p.maxSizePos) },
                         { "minSizePos", std::to_string(p.minSizePos) },
                         { "minDistPos", std::to_string(p.minDistPos) },
                         { "minTimeGap", std::to_string(p.minTimeGapMs) },
                         { "inputFilter", std::to_string(p.inputFilter) } },
                       &line, 1000);
}

bool MotionClient::setIoMap(const IoMap& m)
{
    std::string line;
    return controlSync("setIoMap",
                       { { "danbu", std::to_string(m.danbu) },
                         { "fuwei", std::to_string(m.fuwei) },
                         { "jiting", std::to_string(m.jiting) },
                         { "lailiao", std::to_string(m.lailiaoganying) },
                         { "qidong", std::to_string(m.qidong) },
                         { "tingzhi", std::to_string(m.tingzhi) },
                         { "chuliao", std::to_string(m.chuliao) },
                         { "hongdeng", std::to_string(m.hongdeng) },
                         { "huangdeng", std::to_string(m.huangdeng) },
                         { "jinliao", std::to_string(m.jinliao) },
                         { "lvdeng", std::to_string(m.lvdeng) },
                         { "zhendongpan", std::to_string(m.zhendongpan) },
                         { "zhizhen", std::to_string(m.zhizhen) },
                         { "chuliaokouliux", std::to_string(m.chuliaokouliux) } },
                       &line, 1000);
}

bool MotionClient::setSafety(const MotionSafety& s)
{
    std::string line;
    return controlSync("setSafety",
                       { { "idleAlarm", s.idleAlarm ? "1" : "0" },
                         { "idleMin", std::to_string(s.idleAlarmMinutes) },
                         { "stopOnPcDisc", s.stopOnPcDisconnect ? "1" : "0" },
                         { "pcDiscMs", std::to_string(s.pcDisconnectMs) },
                         { "stopOnNoMat", s.stopOnNoMaterial ? "1" : "0" },
                         { "noMatSec", std::to_string(s.noMaterialSec) },
                         // ★ 2026-09-22 第 4 条看护（光纤涨而吹料不涨 → 停机）
                         { "stopOnBlowStuck", s.stopOnBlowStuck ? "1" : "0" },
                         { "blowStuckSec", std::to_string(s.blowStuckSec) },
                         // ★ 2026-10-20：自停后自动重启（勾 + 停机完毕后等几秒）
                         { "blowStuckAutoRestart",
                           s.stopOnBlowStuckAutoRestart ? "1" : "0" },
                         { "blowStuckAutoRestartSec",
                           std::to_string(s.blowStuckAutoRestartSec) },
                         // ★ 2026-10-20 判据②：欠账超限就停机（和上面「光纤涨而吹料不涨」同一套停机）
                         { "stopOnBlowShortfall",
                           s.stopOnBlowShortfall ? "1" : "0" },
                         { "blowShortfallPieces",
                           std::to_string(s.blowShortfallPieces) } },
                       &line, 1000);
}

bool MotionClient::setCameraBlowConfig(unsigned short cameraNumber, unsigned short blowNumber)
{
    return writeControl("setCameraBlowConfig", { { "cameras", std::to_string(cameraNumber) },
                                                  { "blows",   std::to_string(blowNumber) } });
}

bool MotionClient::setBoardCameraSlots(int n)
{
    std::string line;
    return controlSync("setBoardCameraSlots", { { "n", std::to_string(n) } }, &line, 1000);
}

bool MotionClient::setBoardDelayMs(int ms)
{
    return writeControl("setBoardDelay", { { "ms", std::to_string(ms) } });
}

bool MotionClient::setPiecePitch(long pulses)
{
    return writeControl("setPiecePitch", { { "pulses", std::to_string(pulses) } });
}

bool MotionClient::ping(int timeoutMs)
{
    std::string reply;
    return controlSync("ping", {}, &reply, timeoutMs);
}

bool MotionClient::queryStatus(BoardStatus& out, int timeoutMs)
{
    std::string line;
    if (!controlSync("getStatus", {}, &line, timeoutMs))
        return false;

    proto::Msg m;
    if (!proto::parse(line, m))
        return false;
    if (m.num("ok", 0) == 0)
        return false;

    // 解析回一份板卡状态。字段名与 motion_host.cpp 的 appendStatusFields 一一对应 ——
    // 两边任何一侧改了字段名，这里就读回默认值，测试会立刻抓到。
    BoardStatus s;
    parseStatus(m, s);

    {
        std::lock_guard<std::mutex> lk(impl_->statusMtx);
        impl_->lastStatus = s;
        ChildCounters& c = impl_->lastCounters;
        c.received    = static_cast<uint64_t>(m.num("received", 0));
        c.applied     = static_cast<uint64_t>(m.num("applied", 0));
        c.skipped     = static_cast<uint64_t>(m.num("skipped", 0));
        c.estops      = static_cast<uint64_t>(m.num("estops", 0));
        c.estopAt     = static_cast<uint64_t>(m.num("estopAt", 0));
        c.protoErrors = static_cast<uint64_t>(m.num("protoErr", 0));
        c.halted      = m.num("halted", 0) != 0;
    }
    out = s;
    return true;
}

BoardStatus MotionClient::lastStatus() const
{
    std::lock_guard<std::mutex> lk(impl_->statusMtx);
    return impl_->lastStatus;
}

// ============================ 统计 ============================
MotionClient::Stats MotionClient::stats() const
{
    Stats s;
    s.sent         = sent_.load();
    s.consumed     = consumed_.load();
    s.pending      = queue_.size();
    s.dropped      = dropped_.load();
    s.maxLatencyUs = maxLatencyUs_.load();
    s.ticks        = ticks_.load();
    s.stopped      = stopped_.load();
    s.connected    = connected_.load();
    const uint64_t n = cadenceSamples_.load();
    s.cadenceUs = (n > 0) ? (cadenceSumUs_.load() / n) : 0;

    // 子进程侧的计数：读缓存的那份就够（子进程每 250ms 主动推一份，
    // status 线程负责刷新）。这样 UI 读 stats() 既不阻塞、也不用开 IPC 往返。
    std::lock_guard<std::mutex> lk(impl_->statusMtx);
    s.childReceived = impl_->lastCounters.received;
    s.childApplied  = impl_->lastCounters.applied;
    if (s.childApplied < impl_->childAppliedBaseline)
        impl_->childAppliedBaseline = 0;
    s.childAppliedSinceClear = s.childApplied - impl_->childAppliedBaseline;
    s.childSkipped  = impl_->lastCounters.skipped;
    s.childEstopAt  = impl_->lastCounters.estopAt;
    s.protoErrors   = impl_->lastCounters.protoErrors;
    // ★★ 2026-09-21：相机结果通道的计数（对账用；非 0 丢包就是违反"一帧都不能少"）
    s.camVerdictOk      = camVerdictOk_.load();
    s.camVerdictNg      = camVerdictNg_.load();
    s.camVerdictDropped = camVerdictDropped_.load();
    return s;
}

void MotionClient::resetChildAppliedBaseline()
{
    std::lock_guard<std::mutex> lock(impl_->statusMtx);
    impl_->childAppliedBaseline = impl_->lastCounters.applied;
}

} // namespace yj
