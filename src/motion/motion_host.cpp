#include "motion/motion_host.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "core/alarm.h"
#include "core/common.h"
#include "motion/motion_board_mcf.h"   // 只要 kNotImplemented 那个常量（不含板卡 SDK 头）
#include "motion/motion_protocol.h"

namespace yj {

namespace {

// 轴号：母工程 AXIS_COUNT_G = 1，只用轴 0（io_code_index.h:30/52）
constexpr unsigned short kAxis = 0;

// 停机模式：MCDLL_Define.h:201  Axis_Stop_IMD = 0（立即停）
constexpr unsigned short kAxisStopImd     = 0;
constexpr unsigned short kAxisStopSmooth  = 1;

// ⚠ 时间换算（secToNs / msToNs）在 `core/common.h` 里 —— 那边有注释说明
//   为什么不让在这里裸乘常数（2026-09-14 把「秒」当成「毫秒」乘错过一次，
//   于是"延时停机 15 秒"实际只有 15 毫秒）。

// 急停触发方式 → 日志文案（取值见 motion_board.h 的 kEmg*）
const char* emgModeName(int m)
{
    switch (m)
    {
    case kEmgOff:     return "不使用";
    case kEmgLowImd:  return "低电平·立即停";
    case kEmgLowDec:  return "低电平·减速停";
    case kEmgHighImd: return "高电平·立即停";
    case kEmgHighDec: return "高电平·减速停";
    default:          return "未知";
    }
}

void appendStatusFields(proto::Writer& w, const BoardStatus& s)
{
    w.add("opened", s.opened ? 1 : 0);
    w.add("servo",  s.servoEnabled ? 1 : 0);
    w.add("alarm",  s.alarmed ? 1 : 0);
    w.add("moving", s.moving ? 1 : 0);
    // 「停止」下达后轴还在转的剩余毫秒数（0 = 没有在停机）。见 BoardStatus::stopInMs。
    w.add("stopInMs", s.stopInMs);
    w.add("encoderValid", s.encoderValid ? 1 : 0);
    w.add("encoder", static_cast<long long>(s.encoder));
    w.add("position", static_cast<long long>(s.position));
    w.add("cmdSpeed", s.cmdSpeed);
    w.add("curSpeed", s.curSpeed);
    w.add("accel", s.accel);
    w.add("pieces", static_cast<long long>(s.piecesCrossed));
    // 跳过的信号数（母工程 LCD「跳过的信号」）。与 `missed`（停机丢弃）不是一回事。
    w.add("piecePass", static_cast<long long>(s.piecePass));
    w.add("blowOk", static_cast<long long>(s.blowOk));
    w.add("blowNg", static_cast<long long>(s.blowNg));
    w.add("blowCustom", static_cast<long long>(s.blowCustom));
    w.add("blown", static_cast<long long>(s.blownPieces));
    w.add("missed", static_cast<long long>(s.missed));
    // ★ 2026-09-21 吹气模式 A/B：模式1（板卡自动综合）的三个统计。
    //   缺结果（Miss）是"某台相机没在设定时间内给结果"—— 现场就靠它看有没有漏台。
    w.add("blowResOk", static_cast<long long>(s.blowResultOk));
    w.add("blowResNg", static_cast<long long>(s.blowResultNg));
    w.add("blowResMiss", static_cast<long long>(s.blowResultMiss));
    // ★ 真卡上"该吹没吹成"的权威计数（仿真卡恒 0）。见 motion_board.h 的说明。
    w.add("blowLose", static_cast<long long>(s.blowCheckLose));
    w.add("points", static_cast<long long>(s.pointCount));

    // 外部输出位（相机硬触发线接的就是这些）。回带"打了几发"是为了让
    // "点了按钮但板卡没动"这种情况当场看得出来，而不是只剩猜。
    w.add("outPulses", static_cast<long long>(s.outputPulses));
    w.add("outLastIo", static_cast<long long>(s.lastOutputIo));
    w.add("outLastLevel", static_cast<long long>(s.lastOutputLevel));

    // 16 路输入口的电平。**一次读回两个字**（MCF_Get_Input_Net），
    // 所以"刷新输入"不需要单独的命令 —— 状态每拍都带着它，界面上的输入灯是自动更新的。
    // ⚠ 用 unsigned long long 回带：unsigned long 在 32/64 位下宽度不同，
    //   走协议一律按 64 位整数，免得哪天换编译目标悄悄截断。
    w.add("inLo", static_cast<long long>(s.inputLo));
    w.add("inHi", static_cast<long long>(s.inputHi));

    // ---- 档案里那几组参数（现场工程实测值）----
    // 逐项回带，不是打包成一条：协议是 k=v 的，多几个 key 不值钱，
    // 而界面上"读回"按钮要的就是能逐项对着看，打包反而要再解一层。
    w.add("boardSlots", static_cast<long long>(s.boardCameraSlots));

    w.add("ax_axis", static_cast<long long>(s.axis.axisIndex));
    w.add("ax_station", static_cast<long long>(s.axis.stationIndex));
    w.add("ax_stopCurve", static_cast<long long>(s.axis.stopCurve));
    w.add("ax_posMode", static_cast<long long>(s.axis.posMode));
    w.add("ax_initSpeed", s.axis.initSpeed);
    w.add("ax_runSpeed", s.axis.runSpeed);
    w.add("ax_accel", s.axis.accel);
    w.add("ax_jerk", s.axis.jerk);
    w.add("ax_endSpeed", s.axis.endSpeed);
    w.add("ax_dir", static_cast<long long>(s.axis.motionDir));
    w.add("ax_maxSizePos", static_cast<long long>(s.axis.maxSizePos));
    w.add("ax_minSizePos", static_cast<long long>(s.axis.minSizePos));
    w.add("ax_minDistPos", static_cast<long long>(s.axis.minDistPos));
    w.add("ax_minTimeGap", static_cast<long long>(s.axis.minTimeGapMs));
    w.add("ax_inputFilter", static_cast<long long>(s.axis.inputFilter));

    // ★★ 硬件按钮事件计数（父进程靠它做"状态联动" —— 见 motion_host.h 的说明）
    w.add("ev_start", static_cast<long long>(s.evStart));
    w.add("ev_stop",  static_cast<long long>(s.evStop));
    w.add("ev_estop", static_cast<long long>(s.evEstop));
    w.add("ev_selfBlow", static_cast<long long>(s.evSelfStopBlow));
    // ★ 2026-10-20：自停原因 + 欠账颗数（父进程靠它分"200 秒没吹"和"欠账超限"）
    w.add("ev_selfReason", static_cast<long long>(s.selfStopReason));
    w.add("ev_selfValue", static_cast<long long>(s.selfStopValue));

    w.add("io_danbu", static_cast<long long>(s.io.danbu));
    w.add("io_fuwei", static_cast<long long>(s.io.fuwei));
    w.add("io_jiting", static_cast<long long>(s.io.jiting));
    w.add("io_lailiao", static_cast<long long>(s.io.lailiaoganying));
    w.add("io_qidong", static_cast<long long>(s.io.qidong));
    w.add("io_tingzhi", static_cast<long long>(s.io.tingzhi));
    w.add("io_chuliao", static_cast<long long>(s.io.chuliao));
    w.add("io_hongdeng", static_cast<long long>(s.io.hongdeng));
    w.add("io_huangdeng", static_cast<long long>(s.io.huangdeng));
    w.add("io_jinliao", static_cast<long long>(s.io.jinliao));
    w.add("io_lvdeng", static_cast<long long>(s.io.lvdeng));
    w.add("io_zhendongpan", static_cast<long long>(s.io.zhendongpan));
    w.add("io_zhizhen", static_cast<long long>(s.io.zhizhen));
    w.add("io_chuliaokouliux", static_cast<long long>(s.io.chuliaokouliux));

    w.add("sf_idleAlarm", s.safety.idleAlarm ? 1 : 0);
    w.add("sf_idleMin", static_cast<long long>(s.safety.idleAlarmMinutes));
    w.add("sf_stopOnPcDisc", s.safety.stopOnPcDisconnect ? 1 : 0);
    w.add("sf_pcDiscMs", static_cast<long long>(s.safety.pcDisconnectMs));
    w.add("sf_stopOnNoMat", s.safety.stopOnNoMaterial ? 1 : 0);
    w.add("sf_noMatSec", static_cast<long long>(s.safety.noMaterialSec));
    w.add("sf_stopOnBlowStuck", s.safety.stopOnBlowStuck ? 1 : 0);
    w.add("sf_blowStuckSec", static_cast<long long>(s.safety.blowStuckSec));
    // ★ 2026-10-20：自停后自动重启（勾 + 停机完毕后等几秒）
    w.add("sf_blowStuckAutoRestart", s.safety.stopOnBlowStuckAutoRestart ? 1 : 0);
    w.add("sf_blowStuckAutoRestartSec",
          static_cast<long long>(s.safety.blowStuckAutoRestartSec));
    // ★ 2026-10-20：欠账超限停机（判据②）
    w.add("sf_stopOnBlowShortfall", s.safety.stopOnBlowShortfall ? 1 : 0);
    w.add("sf_blowShortfallPieces",
          static_cast<long long>(s.safety.blowShortfallPieces));
    // 拍照脉冲点逐台回带：父进程 setCameraPoint 之后能原样读回来
    for (int i = 0; i < kMaxCameraSlots; ++i)
    {
        const CameraPoint& p = s.points[i];
        if (!p.enabled)
            continue;
        char k[24];
        std::snprintf(k, sizeof(k), "cam%d", i + 1);
        w.add(k, static_cast<long long>(1));
        std::snprintf(k, sizeof(k), "cam%d_pos", i + 1);
        w.add(k, static_cast<long long>(p.position));
        std::snprintf(k, sizeof(k), "cam%d_dir", i + 1);
        w.add(k, static_cast<long long>(p.motionDir));
        std::snprintf(k, sizeof(k), "cam%d_mode", i + 1);
        w.add(k, static_cast<long long>(p.actionMode));
        std::snprintf(k, sizeof(k), "cam%d_io", i + 1);
        w.add(k, static_cast<long long>(p.actionIO));
        std::snprintf(k, sizeof(k), "cam%d_delay", i + 1);
        w.add(k, p.delayMs);
        std::snprintf(k, sizeof(k), "cam%d_trig", i + 1);
        w.add(k, static_cast<long long>(s.cameraTrig[i]));
    }
}

} // namespace

MotionHost::MotionHost(HANDLE resultRead, HANDLE controlRead, HANDLE statusWrite)
    : board_(createMotionBoard(&boardError_)),
      result_(resultRead),
      control_(controlRead),
      status_(statusWrite)
{
    t0Ms_ = nowMs();
    // board_ 可能是空的（MCDLL_NET.dll 加载不到 / 入口不全）。这不拦启动 ——
    // 宿主照样把窗口和三条管道跑起来，让界面能看见**为什么**板卡不可用；
    // 只是所有板卡命令一律回错误，绝不静默当成功。
}

MotionHost::~MotionHost()
{
    quit_.store(true);
    // 宿主没有窗口了，看护循环靠 20ms 的 peerClosed 轮询退出 —— 不需要再唤醒谁。
    if (ctlTh_.joinable())
        ctlTh_.join();
    if (resTh_.joinable())
        resTh_.join();
    if (pubTh_.joinable())
        pubTh_.join();
}

void MotionHost::writeStatus(const std::string& line)
{
    std::lock_guard<std::mutex> lk(statusMtx_);
    // 控制通道和结果通道是两个线程，回执都往这一条管道写，不加锁会交错成半行
    status_.writeLine(line);
}

void MotionHost::replyOk(unsigned long long req)
{
    proto::Writer w;
    w.add("req", static_cast<long long>(req));
    w.add("ok", 1);
    writeStatus(w.line());
}

void MotionHost::replyErr(unsigned long long req, const char* why)
{
    proto::Writer w;
    w.add("req", static_cast<long long>(req));
    w.add("ok", 0);
    w.add("err", std::string(why));
    writeStatus(w.line());
}

void MotionHost::replyBoardResult(unsigned long long req, short rc, const char* what)
{
    if (rc == 0)
    {
        replyOk(req);
        return;
    }

    std::string why;
    if (rc == McfMotionBoard::kNotImplemented)
        why = std::string(what) + "：真板卡上还没接线（仿真卡有这个功能，真卡没有）";
    else
        why = std::string(what) + " 失败，板卡返回 " + std::to_string(static_cast<int>(rc));

    replyErr(req, why.c_str());
}

void MotionHost::replyStatus(unsigned long long req, const char* eventName)
{
    // 用缓存而不是现查：这条函数会被 publishLoop（250ms 一次）和控制线程调，
    // 缓存由 publishLoop 定期刷，够用且不会因为一次慢查询把回执拖后。
    BoardStatus s;
    {
        std::lock_guard<std::mutex> lk(snapMtx_);
        s = snap_;
    }

    proto::Writer w;
    if (eventName != nullptr)
        w.add("event", std::string(eventName));
    else
        w.add("req", static_cast<long long>(req));
    w.add("ok", 1);
    appendStatusFields(w, s);
    w.add("halted", halted_.load() ? 1 : 0);
    w.add("received", static_cast<long long>(received_.load()));
    w.add("applied", static_cast<long long>(applied_.load()));
    w.add("skipped", static_cast<long long>(skipped_.load()));
    w.add("estops", static_cast<long long>(estopCount_.load()));
    // ★ 这一项就是"急停有没有被积压结果挡住"的证据：
    //   它是**处理急停那一刻**已经执行完的结果条数。母工程那种单通道设计下，
    //   它必然等于积压总数（急停在队尾）；两条通道时它应该是个很小的数。
    w.add("estopAt", static_cast<long long>(estopAtApplied_.load()));
    w.add("protoErr", static_cast<long long>(protoErrors_.load()));
    // ★★ 2026-09-21 吹气模式 A/B：把**宿主生效的模式**和"相机结果通道"的收/应用条数回带 ——
    //   对账那一行据此判断"我们上报了几条、宿主真正写给板卡几条"。
    w.add("blowMode", static_cast<long long>(blowMode_));
    w.add("camRecv", static_cast<long long>(camVerdictRecv_.load()));
    w.add("camApplied", static_cast<long long>(camVerdictApplied_.load()));
    // ★★ 2026-09-21 吹气模式 A 的**自校验**（现场就靠这几项判断"我们和板卡的编号还对不对"）：
    //   pieceSync   ＝ 登记次数（≈ 颗数 × 相机数）
    //   pieceMis    ＝ 不一致次数（**长期必须 0**）
    //   pieceFb     ＝ 走外推的次数（越小越好）
    //   boardPiece  ＝ 最近一次板卡认到的件号
    //   camHandle   ＝ 板卡实测"图像处理时间"的最大值(ms) —— 给「结果延时计数」定值用
    w.add("pieceSync", static_cast<long long>(pieceSync_.samples()));
    w.add("pieceMis", static_cast<long long>(pieceSync_.mismatch()));
    w.add("pieceFb", static_cast<long long>(pieceSync_.fallback()));
    w.add("boardPiece", static_cast<long long>(pieceSync_.lastPiece()));
    const auto pair = aggregatePieceTrace_.snapshot();
    w.add("aggSequence", static_cast<long long>(pair.sequence));
    w.add("aggBoardPiece", static_cast<long long>(pair.boardPiece));
    w.add("aggPairN", static_cast<long long>(pair.samples));
    w.add("aggPairMis", static_cast<long long>(pair.mismatches));
    w.add("aggPairEpoch", static_cast<long long>(pair.epoch));
    w.add("aggPieceValid", pair.valid ? 1 : 0);
    w.add("pieceHold", static_cast<long long>(blowPieceSyncWarned_.load()));
    // ★★ 2026-10-19：模式A 下"查不到板卡件号 ⇒ 这一颗没吹"的次数（**必须 0**）。
    w.add("blowSkipped", static_cast<long long>(blowSkipped_.load()));
    w.add("camHandle", static_cast<long long>(camHandleMaxMs_.load()));
    // ★★ 2026-09-23：这个值的**有效性**（现场出现过 2147436373ms 的无效值）
    w.add("camHandleRaw", static_cast<long long>(camHandleRawMax_.load()));
    w.add("camHandleBad", static_cast<long long>(camHandleBad_.load()));
    w.add("camHandleN", static_cast<long long>(camHandleSamples_.load()));
    w.add("stationType", static_cast<long long>(stationType_));
    w.add("stationNumber", static_cast<long long>(stationNumber_));
    w.add("alarmHost", alarm_ ? 1 : 0);
    // ★ 宿主**没有窗口**了（用户 2026-09-12：「运控应急窗口要删除」）。
    //   原来这里回带 hasWindow/winVisible/uiMode/winFail*/uiJobs/uiPosted/hostPid
    //   那一堆字段，随窗口一起删掉 —— 留着就是永远为 0 的死字段，只会误导。
    w.add("upMs", static_cast<long long>(nowMs() - t0Ms_));
    w.add("hbCount", static_cast<long long>(hbCount_.load()));
    w.add("uiSeq", static_cast<long long>(uiSeq_.load()));
    writeStatus(w.line());
}

void MotionHost::event(const std::string& name, const std::string& detail)
{
    proto::Writer w;
    w.add("event", name);
    if (!detail.empty())
        w.add("detail", detail);
    writeStatus(w.line());
}

void MotionHost::refreshSnapshot()
{
    // 板卡查询在**这条线程**上做（publishLoop / 控制线程）—— 它们允许被阻塞。
    if (!board_)
    {
        // 板卡拿不到（MCDLL_NET.dll 缺失 / 入口不全）。
        // ★ 不要编一份假状态填进去：界面上要能一眼看出"没有板卡"，
        //   而不是看到一堆 0 误以为"板卡在、只是没动"。
        std::lock_guard<std::mutex> lk(snapMtx_);
        snap_ = BoardStatus{};
        return;
    }
    BoardStatus s = board_->status();

    // ★★ 硬件按钮**事件计数**是**宿主自己的状态**（板卡不知道），在这里补上 ——
    //    主程序靠比对这三个数做"状态联动"：硬件「开始」= 执行界面那个「开始」。
    //    （见 motion_host.h 里 evStart_ 的说明）
    s.evStart = evStart_;
    s.evStop  = evStop_;
    s.evEstop = evEstop_;
    s.evSelfStopBlow = evSelfStopBlow_;
    // ★ 2026-10-20：自停原因回带（父进程挑报警文案用）
    s.selfStopReason = static_cast<unsigned int>(selfStopReason_);
    s.selfStopValue  = static_cast<unsigned long long>(selfStopValue_ < 0 ? 0 : selfStopValue_);

    // ★ 停机倒计时是**宿主自己的状态**，板卡不知道 —— 在这里补上，
    //   由 refreshSnapshot 统一出口，界面那边就一定能看到（见 BoardStatus::stopInMs）。
    if (stopAtNs_ != 0)
    {
        const uint64_t now = nowNs();
        s.stopInMs = (stopAtNs_ > now) ? static_cast<long long>((stopAtNs_ - now) / 1000000ULL) : 0;
    }

    std::lock_guard<std::mutex> lk(snapMtx_);
    snap_ = std::move(s);
}

bool MotionHost::boardIsOpen()
{
    refreshSnapshot();
    std::lock_guard<std::mutex> lk(snapMtx_);
    return snap_.opened;
}

int MotionHost::run()
{
    // 子进程不走 runtime.cpp 里的 TimerResolutionGuard，得自己把粒度提上来，
    // 否则轮询的三条线程会被 15.6ms 的调度粒度拖住，急停响应就退化回母工程那样了。
    ScopedTimerResolution timerGuard;

    // 先把板卡的调用延时设成 0：宿主启动阶段不接受任何"慢"。
    // （板卡可能拿不到 —— 见 board_ 的说明。仿真卡才有这个量。）
    if (board_)
        board_->setCallDelayMs(0);

    // ★ 宿主**没有窗口**（用户 2026-09-12：「运控应急窗口要删除，不要这个东西」）。
    //   原来这里要建两档窗口（ImGui 满功能 / 纯 Win32 降级），整块已删除。
    //   宿主现在就是一个纯后台进程：跑三条管道、执行控制命令、推状态给主程序。
    //   要操作运控走主程序界面的运控页（经 IPC）—— 不再有"宿主自己那个窗口"这条路。

    // 状态缓存先填一次：第一条 status 回执/推送就要读它。
    refreshSnapshot();

    ctlTh_ = std::thread(&MotionHost::controlLoop, this);
    resTh_ = std::thread(&MotionHost::resultLoop, this);
    pubTh_ = std::thread(&MotionHost::publishLoop, this);

    // 看护循环：两条命令通道都断了 = 主程序没了（或主动关了），宿主自己收工。
    // 靠 peerClosed 发现，不需要主程序发任何"再见"消息。
    while (!quit_.load())
    {
        if (control_.peerClosed() && result_.peerClosed())
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    quit_.store(true);
    if (ctlTh_.joinable())
        ctlTh_.join();
    if (resTh_.joinable())
        resTh_.join();
    if (pubTh_.joinable())
        pubTh_.join();
    return 0;
}

void MotionHost::publishLoop()
{
    // 两件事，节奏不同：
    //   每 50ms   刷一次界面缓存（板卡查询做在这条线程上，它允许被阻塞）
    //   每 250ms  主动推一份状态给主程序
    // 为什么分开：界面（满功能窗口按 1000fps 画）要的是"动起来"，50ms 才够顺；
    // 而 IPC 推给人看的数，250ms 足够，再快是白烧带宽和 CPU。
    //
    // ★ 这是唯一允许被管道写阻塞的线程。主程序万一活着却不读管道（界面卡死、
    //   256KB 缓冲写满），挡住的是它，窗口线程照样在跑、急停照样点得动。
    uint64_t lastPushMs = 0;
    while (!quit_.load())
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (quit_.load())
            break;

        refreshSnapshot();

        const uint64_t now = nowMs();
        if (now - lastPushMs >= 250)
        {
            lastPushMs = now;
            replyStatus(0, "status");
        }
    }
}

void MotionHost::resultLoop()
{
    // ★ 这是「结果通道」线程。它只做一件事：把 result 应用给板卡。
    //   每取一条**先查停机标志** —— 这就是与母工程的关键差别：
    //   母工程的结果和停机在同一条队列里，停机只能排在队尾；
    //   这里停机由 controlLoop 直接置标志，本线程下一轮取件就会发现并整批丢弃。
    while (!quit_.load())
    {
        std::string line;
        if (!result_.readLine(line, 50))
        {
            if (result_.peerClosed())
                break;
            continue;
        }

        proto::Msg m;
        if (!proto::parse(line, m))
        {
            protoErrors_.fetch_add(1);
            continue;
        }
        // ★ 两条消息走同一条通道（都是"结果"类，低频、小报文）：
        //     cmd=result   → 一整颗料的总判定（吹气指令，件号由上位机给）
        //     cmd=camvert  → **某台相机的图像结果**（吹气模式 A/B 的通道，见下）
        const std::string cmd = m.str("cmd");
        if (cmd != "result" && cmd != "camvert")
            continue;

        const int flag = static_cast<int>(m.num("flag", 0));

        // ★★★ 2026-09-21 吹气模式 A/B：**每台相机的图像结果**（cmd=camvert）
        //
        //   官方手册 §3.6：图像处理结果要"在回调里"发给板卡 ——
        //     · 模式1（B）：`Set_Camera_Result_OK/NG_Net(cam)` ⇒ 板卡自动综合后吹气；
        //     · 模式0（A）：`Set_Camera_Result_Data_Net(cam, 1/2)` ⇒ 推板卡件号，
        //       之后由上位机按**板卡件号**发 `Set_Trig_Blow_*`。
        //   ⚠ 这类消息**不受 halted_ 影响**（它不是吹气指令，只是把结果交给板卡；
        //     停机后板卡自己会按"已过吹气口"规则过滤），否则停机瞬间的尾批结果会全丢。
        if (cmd == "camvert")
        {
            const unsigned short cam = static_cast<unsigned short>(m.num("camera", 0));
            const uint64_t round     = static_cast<uint64_t>(m.num("round", 0));
            if (cam >= 1 && cam <= 32)
            {
                camVerdictRecv_.fetch_add(1);
                short rc = 0;
                if (blowMode_ == 1)
                {
                    rc = (flag == 2) ? board_->setCameraResultNg(cam)
                                     : board_->setCameraResultOk(cam);
                }
                else
                {
                    rc = board_->setCameraResultData(
                        cam, static_cast<unsigned long>((flag == 2) ? 2 : 1));
                    // ★★ 吹气模式 A（手册 §3.6.1 模式 0）：**回读板卡给这条结果记的件号**
                    //
                    //   模式0 的吹气指令 `Set_Trig_Blow_*(件号)` 要的是**板卡的件号** ——
                    //   我们发送侧自增的那个号板卡不认（现场"吹气恒 0"的根因之一）。
                    //   板卡给了 `Get_Camera_Result_Updata`（＝"图像结果已更新的物料编号"），
                    //   所以每次写完就读一次，把 (我们的轮次 → 板卡的件号) 记进对齐表：
                    //   等"整颗料的总判定"回来时，就能用**正确的件号**发吹气指令。
                    // ★★ 2026-10-19：**`round != 0` 这个条件删掉**。
                    //   它把"第 0 轮"排除在登记之外 ⇒ 每轮开跑的**第一颗**永远查不到板卡件号，
                    //   只能走外推/退回自己的号去吹。`noteCameraPiece` 自己已忽略 `piece == 0`，
                    //   这里不需要再挡一次 —— 挡掉反而把第一颗推给了"猜"。
                    if (rc == 0)
                    {
                        unsigned long piece = 0;
                        if (board_->getCameraResultUpdata(cam, &piece) == 0 && piece != 0)
                        {
                            pieceSync_.noteCameraPiece(static_cast<int>(cam), round, piece);
                            // ★ 板卡量的"图像处理时间"（触发→收到我们的结果）——
                            //   给「相机结果延时计数」定值用的权威数字（比我们自己的算法耗时准）。
                            //   ★★ 2026-09-23：**必须筛掉无效样本**。现场这个值出现过
                            //      `2147436373 ms`（≈24 天）—— 板卡在"件号/时序不对"时
                            //      回的就是这种数，而「结果延时」寄存器的合法范围只有
                            //      0~655ms（手册 104.3）。不筛的话，一个坏样本会把
                            //      "最大值"永久顶住（现象：这个数只涨不降、而且大得离谱）。
                            unsigned long ht = 0;
                            if (board_->getCameraHandleTime(cam, piece, &ht) == 0 && ht > 0)
                            {
                                unsigned long prevRaw = camHandleRawMax_.load();
                                while (ht > prevRaw &&
                                       !camHandleRawMax_.compare_exchange_weak(prevRaw, ht)) {}

                                if (ht <= BoardStatus::kCamHandleTimeMaxMs)
                                {
                                    camHandleSamples_.fetch_add(1);
                                    unsigned long prev = camHandleMaxMs_.load();
                                    while (ht > prev && !camHandleMaxMs_.compare_exchange_weak(prev, ht)) {}
                                }
                                else
                                {
                                    // 只记数 + 头几次留痕（每颗料都刷屏没有意义）
                                    const unsigned long long n = camHandleBad_.fetch_add(1) + 1;
                                    if (n <= 3 || (n % 5000) == 0)
                                        coreLog(("★[运控] 板卡回的「图像处理时间」超范围（" +
                                                 std::to_string(ht) + " ms，合法 1~" +
                                                 std::to_string(BoardStatus::kCamHandleTimeMaxMs) +
                                                 " ms）—— 当无效样本丢弃（cam=" +
                                                 std::to_string(cam) + " 件号=" +
                                                 std::to_string(piece) + "）").c_str());
                                }
                            }
                        }
                    }
                }
                if (rc == 0)
                    camVerdictApplied_.fetch_add(1);
                else if (camVerdictApplied_.load() < 3 || (camVerdictApplied_.load() % 500) == 0)
                    coreLog(("★[运控] 相机结果上报失败（cam=" + std::to_string(cam) +
                             " rc=" + std::to_string(rc) +
                             "）—— 板卡可能没有这个入口，见 motion_board_mcf 的日志").c_str());
            }
            continue;
        }

        received_.fetch_add(1);

        if (halted_.load())
        {
            // 停机之后积压的结果一律不吹 —— 转盘都停了，这时候吹气只会吹错位置。
            skipped_.fetch_add(1);
            continue;
        }

        const unsigned long piece = static_cast<unsigned long>(m.num("piece", 0));
        const uint64_t      rnd   = static_cast<uint64_t>(m.num("round", 0));
        // ★★ 2026-09-21 吹气模式 A：**吹气要用板卡的件号**（手册 §3.6.1 模式 0）
        //
        //   为什么不能直接用上位机发来的 `piece`：那是**我们发送侧自增**的号，
        //   板卡压根不认识。手册原文「物件**已经过吹气口**后对该物件的指令无效」
        //   ⇒ 号不对就被过滤掉 ⇒ 一颗都不吹（现场"光纤在涨、吹气恒 0"就是这个）。
        //   正确的号来自 `Get_Camera_Result_Updata`：写每台相机结果时就登记好了
        //   （见上面 camvert 那一段）。
        //
        // ★★★ 2026-10-19：**查不到件号就不吹**（原来是"外推 / 退回自己的号"硬吹）。
        //   为什么改：吹错位置**比不吹更糟** —— 不吹最多是漏一颗好料（对账里看得见），
        //   吹错位置是**把好料踢进 NG 箱**，而操作员永远不知道该怪哪一颗。
        //   外推和"用自己的号"本质上都是**猜**，且都落在"手册说指令会被过滤"的区间里。
        bool doBlow = true;
        unsigned long blowPiece = piece;   // 模式B 走不到这条；模式A 下面会覆盖成板卡号
        if (blowMode_ == 0)
        {
            unsigned long bp = 0;
            const bool hasBoardPiece = pieceSync_.pieceForRound(rnd, &bp);
            // 记录同一次归总实际使用的回读映射件号，不读另一个“最新件号”凑数。
            aggregatePieceTrace_.record(rnd, bp, hasBoardPiece);
            if (hasBoardPiece)
            {
                blowPiece = bp;                       // 权威值：板卡自己说这条记在第几号件
            }
            else
            {
                doBlow = false;
                const unsigned long long n = blowPieceSyncWarned_.fetch_add(1) + 1;
                static std::atomic<uint64_t> s_lastMs{0};
                const uint64_t ms = nowNs() / 1000000ULL;
                if (ms - s_lastMs.load() >= 2000ULL)
                {
                    s_lastMs.store(ms);
                    const std::string msg =
                        "★[运控] 模式A：第 " + std::to_string(rnd) +
                        " 轮**查不到板卡件号**（累计 " + std::to_string(n) +
                        " 次）⇒ 这一颗**不发吹气指令**（宁可漏吹，也不吹到隔壁颗）。"
                        "请查 [对账] 的「件号同步」与「相机结果延时计数」";
                    coreLog(msg.c_str());
                    g_alarms.raise(AlarmKind::RoundMismatch, -1, msg);
                }
            }
        }
        if (doBlow)
        {
            board_->triggerBlow(flag, blowPiece);
            applied_.fetch_add(1);   // 板卡真调完了才计数，这样 estopAt 才有意义
        }
        else
        {
            blowSkipped_.fetch_add(1);   // 只计数：这条不进 applied_（板卡一次都没被调用）
        }
    }
}

void MotionHost::controlLoop()
{
    while (!quit_.load())
    {
        std::string line;
        // 超时从 50ms 收到 10ms：窗口上按下的急停也要走这条线程，
        // 10ms 是"人按下去到板卡收到"这一段能接受的排队时间。
        if (control_.readLine(line, 10))
        {
            executeControl(line);
        }
        else if (control_.peerClosed())
        {
            break;
        }

        // external_gpio 的第二拍（延时到点就把输出位复位）。
        // 挂在 10ms 轮询上：实际保持时间 = delay + 最多一个轮询周期的抖动。
        // 对相机触发脉冲足够（那是边沿触发，宽度只要够相机认到），
        // 而且这条路径一次 sleep 都没有，**急停该插队还是插队**。
        servicePendingOutputs();

        // 「启动」后延时打开进料（母工程那 2500ms 的 t2 线程）。
        servicePendingFeeders();

        // 延时停机的收尾（等在途料走完）。
        servicePendingStop();

        // ★★ 硬件按钮（启动/停止/急停的输入位）—— 母工程那三条线程的等价物。
        //   挂在同一条 10ms 轮询上，不另起线程。见 serviceInputButtons 的说明。
        serviceInputButtons();

        // ★★ 安全看护三条 —— 都不新增线程、稳态不新增 SDK 调用：
        //   ① 比时间戳（不碰板卡）
        //   ③ 复用 serviceInputButtons 里已经读回来的那 16 路输入电平
        serviceIdleWarning();
        serviceNoMaterial();
        //   ④ 光纤涨而吹料不涨（2026-09-22）—— 同上：只比快照里的计数
        serviceBlowStuck();

    }
}

void MotionHost::servicePendingFeeders()
{
    if (feederOnAtNs_ == 0 || !board_)
        return;
    if (static_cast<long long>(nowNs() - feederOnAtNs_) < 0)
        return;

    feederOnAtNs_ = 0;

    // 母工程 zhengdongpan_anniu_thred:2712-2722：Sleep(2500) 之后按 Bit_Output_Close
    // 打开 振动盘 / 直振 / 流水线出料口 三个输出位（Close = 动作 = 开）。
    board_->setOutputBit(static_cast<unsigned short>(io_.zhendongpan),    kOutputAction, 0);
    board_->setOutputBit(static_cast<unsigned short>(io_.zhizhen),        kOutputAction, 0);
    board_->setOutputBit(static_cast<unsigned short>(io_.chuliaokouliux), kOutputAction, 0);
}

void MotionHost::servicePendingStop()
{
    if (stopAtNs_ == 0 || !board_)
        return;
    if (static_cast<long long>(nowNs() - stopAtNs_) < 0)
        return;

    stopAtNs_ = 0;

    // ★★★ 这一行是"转盘**为什么自己停了**"的关键证据 —— 必须留痕。
    //   它是**延时**动作：用户在 15 秒前按的那次「停止」，收尾落在这里。
    //   界面上看不出是谁停的，日志里必须看得出来（含它是哪一次停止的收尾）。
    // ★ **到这里才立 halted_**：转盘停了，之后积压的结果不再吹（会吹错位置）。
    //   在那之前（上面那 `stopDelaySec_` 秒里）**照常吹** —— 在途的料要走完流程。
    halted_.store(true);

    coreLog("★[运控] 延时停机到点：关筛选 + 停轴（转盘在这里停）");

    // 到点了：关筛选 → 关流水线出料口 → 黄灯亮 → 停轴。
    // 顺序照母工程 jiankong_tingzhi_ruan_anniu_thred:2739-2767。
    board_->closeSorting();
    board_->setOutputBit(static_cast<unsigned short>(io_.chuliaokouliux), kOutputIdle, 0);
    board_->setOutputBit(static_cast<unsigned short>(io_.hongdeng),  kOutputIdle, 0);
    board_->setOutputBit(static_cast<unsigned short>(io_.lvdeng),    kOutputIdle, 0);
    board_->setOutputBit(static_cast<unsigned short>(io_.huangdeng), kOutputAction, 0);
    board_->axisStop(kAxis, kAxisStopSmooth);
}

void MotionHost::pulseOutput(unsigned short io, unsigned short bank, int holdMs)
{
    if (holdMs < 0)
        holdMs = 0;   // 与母工程 qMax(0, delay) 一致

    // 第一拍：立刻拉低（继电器闭合 = 硬件动作）。相机就是在这个边沿上被触发的。
    // 电平常量以板卡 SDK 为准，见 motion_board.h 的 kOutputAction（= Bit_Output_Close）。
    board_->setOutputBit(io, kOutputAction, bank);

    if (holdMs == 0)
    {
        // 延时为 0 = 脉冲宽度只要够一个边沿。仍然走第二拍，
        // 否则输出位会一直停在"动作"态，下一次就打不出边沿了。
        board_->setOutputBit(io, kOutputIdle, bank);
        return;
    }

    PendingOutput p;
    p.reopenAtNs = nowNs() + msToNs(static_cast<uint64_t>(holdMs));
    p.io         = io;
    p.bank       = bank;
    pendingOutputs_.push_back(p);
}

void MotionHost::servicePendingOutputs()
{
    if (pendingOutputs_.empty())
        return;

    const uint64_t now = nowNs();
    for (size_t i = 0; i < pendingOutputs_.size();)
    {
        if (static_cast<long long>(now - pendingOutputs_[i].reopenAtNs) >= 0)
        {
            // 第二拍：拉回高（继电器断开 = 不动作），为下一次脉冲准备好边沿。
            board_->setOutputBit(pendingOutputs_[i].io, kOutputIdle,
                                 pendingOutputs_[i].bank);
            pendingOutputs_[i] = pendingOutputs_.back();
            pendingOutputs_.pop_back();
        }
        else
        {
            ++i;
        }
    }
}

// ============ ★★ 动作体（IPC 命令 与 硬件输入位共用）============
//
// 母工程里硬件「启动」输入位触发的就是 `on_pb_start_zhuandong_clicked()`
// —— 和界面按钮**同一个槽函数**（a_move_car.cpp:2477）。这里照做。
// 「停止」——与界面「停止」按钮同一条路（母工程 a_move_car.cpp:2522 调的是
// `on_pb_start_zhuandong_tingzhi_clicked()` 那一个槽函数）。
void MotionHost::doStop()
{
    resetNoMaterialMonitor();   // 母工程停止按钮里也重置（a_move_car.cpp:3007）
    resetBlowStuckMonitor();    // ④（停止之后从新一轮重新算）

        // ★★ **这里不立 halted_**（2026-09-14 改）。
        //
        //   原来是"收到停止就先把 halted_ 立起来，积压的结果一律不吹"。
        //   但那与要的语义相反 —— 用户 2026-09-14：
        //     「我点击停止，**转盘上还有料**，留一定时间，是希望**盘上之前过来光纤的，
        //       应该都要拍照和吹料的**。但我发现点了停止，运行画面**都没有拍照和计算了**」。
        //   转盘还要再转 `stopDelaySec_` 秒，这段里在途的料**该拍、该判、该吹**；
        //   提前立 halted_ 就等于把这一批料的结果全丢掉。
        //
        //   → 挪到 `servicePendingStop()`：延时**真到点、真要停轴**时才立。
        //     那之后积压的结果才是"转盘已经停了，再吹只会吹错位置"。
        estopAtApplied_.store(applied_.load());
        feederOnAtNs_ = 0;   // 取消还没到点的进料（刚启动就停的情况）
        // ★ 后面不能再直接停轴了：母工程是"先断进料 → 等在途料走完 → 才关筛选/停轴"。
        //   中间这段延时由 servicePendingStop() 到点执行（挂在 10ms 轮询上，
        //   不 sleep 这条线程 —— 否则这段延时里急停会被排到后面）。
        if (board_)
        {
            // 立刻关进料（不再有新料进来），但**轴继续转**，让在途的料走完。
            board_->setOutputBit(static_cast<unsigned short>(io_.zhendongpan), kOutputIdle, 0);
            board_->setOutputBit(static_cast<unsigned short>(io_.zhizhen),     kOutputIdle, 0);
        }
        // ★★★ **已经在停机中就绝对不要重新计时。**
        //
        //   这里原来是无条件 `stopAtNs_ = now + 15s` —— 后果是
        //   **每按一次「停止」就把停机往后推 15 秒**。操作员看着机器不停、
        //   自然会连按几下，于是**永远停不下来**。
        //   2026-09-13 用户实测：「后面停止不了运作，**很恐怖**」——
        //   运行页的「停止」和运控页的「停止」都救不回来，就是这个原因
        //   （两个按钮走的是同一条 `stop` 命令）。
        //
        //   母工程的语义是"每按一次 detach 一个 Sleep(15s) 的线程"，
        //   **最早那个先到点** —— 按多次**不会推迟**。这里保持一致：
        //   **只认最早的那个期限**（已经在停机中就不再改它）。
        if (stopAtNs_ == 0)
        {
            // ★ 单位是**秒**（界面那个「延时停机 (秒)」）——换算走 secToNs，
            //   别再手写常数（这里错过一次：15 秒被算成了 15 毫秒）。
            stopAtNs_ = nowNs() + secToNs(static_cast<uint64_t>(stopDelaySec_));
            coreLog(("★[运控] 收到「停止」：立即断进料，轴继续转，" +
                     std::to_string(stopDelaySec_) +
                     " 秒后才关筛选/停轴（要立刻停用「急停」）").c_str());
        }
        else
        {
            // 重复按「停止」不该把停机推后 —— 但要让日志能看出来"操作员按了、系统没理"。
            const long long leftMs = static_cast<long long>(stopAtNs_ - nowNs()) / 1000000;
            coreLog(("★[运控] 又收到一次「停止」：停机**已经在倒计时**，不推迟"
                     "（还剩 " + std::to_string(leftMs > 0 ? leftMs : 0) +
                     " ms。要立刻停轴请用「急停」）").c_str());
        }
}

// 「急停」——母工程那条线程不走槽函数，直接控制板卡（红灯 + 逐轴立即停）。
void MotionHost::doEstop()
{
        halted_.store(true);
        estopAtApplied_.store(applied_.load());
        estopCount_.fetch_add(1);
        alarm_ = true;
        board_->setAlarm(true);          // 报警立起来：不清掉就不许再动轴
        board_->axisStop(kAxis, kAxisStopImd);
}

// ============ ★★ 安全与监控三条（宿主侧看护）============
//
// 用户 2026-09-14：「启动几分钟不操作就报警 / 软件和板卡无链接就停止 /
//   无物料几秒就停机 —— 这些，都实现了吗？没有实现你看看母工程是怎么实现的」
// 用户 2026-09-14 补：「这三个，**要打勾才启用**的，你注意到了吧；
//   另外增加这些监控，**没有影响我性能和堵塞卡**吧」
//
// ★ 三条各由自己那个复选框把关（safety_ 里三个 bool），不勾整条不生效。
// ★ 性能：三条都挂在**已有的**节奏上，不新增线程、稳态不新增 SDK 调用 ——
//     ① 比时间戳  ② 只在设置变/开卡时下发两条  ③ 复用 10ms 轮询里已读回的输入
//   （母工程是 3 条 detach 线程 + 每轮各自调 MCF_Get_Input_Bit_Net。）

// ---- ② 断链就停：下发给板卡，之后由**板卡硬件**自己盯 ----
//     母工程 apply_pc_disconnect_stop_guard（a_move_car.cpp:2923-2970）：
//       使能：MCF_Set_Trigger_Output_Bit_Net(io,1) + MCF_Set_Link_TimeOut_Net(ms, 1<<io)
//       取消：MCF_Set_Trigger_Output_Bit_Net(io,0) + MCF_Set_Link_TimeOut_Net(0,0)
//     ⚠ 母工程用的是 `lineEdit_out_zhizhen`（**直振**，默认 10）那个输出位 ——
//       断链时把直振拉掉 = 不再进料。我们照做，用 io_.zhizhen。
void MotionHost::applyLinkTimeoutGuard()
{
    if (!board_)
        return;

    const unsigned short io = static_cast<unsigned short>(io_.zhizhen);
    if (io > 27)   // SDK 的 Bit_Output_0..27
    {
        coreLog("★[运控] 断链保护：直振输出位号非法，跳过");
        return;
    }

    if (!safety_.stopOnPcDisconnect)
    {
        // 取消：两条都要发（母工程就是这么撤销的）
        board_->setTriggerOutputBit(io, false, stationNumber_);
        board_->setLinkTimeout(0, 0, stationNumber_);
        coreLog("★[运控] 断链保护：已关闭");
        return;
    }

    unsigned long ms = static_cast<unsigned long>(safety_.pcDisconnectMs);
    if (ms == 0)
        ms = 1000;   // ⚠ 母工程在解析失败时兜底 1000ms（a_move_car.cpp:2952），照抄
    const unsigned long mask = (1UL << io);
    board_->setTriggerOutputBit(io, true, stationNumber_);
    board_->setLinkTimeout(ms, mask, stationNumber_);
    char buf[176];
    std::snprintf(buf, sizeof(buf),
                  "★[运控] 断链保护已使能：主机 %lu ms 没消息 → 板卡拉掉输出位 %u（直振）",
                  ms, static_cast<unsigned>(io));
    coreLog(buf);
}

// ---- ① 启动几分钟不操作就报警 ----
//     母工程：开卡成功 或 勾上复选框 起算；点「开始」/关卡/取消勾选 → 取消。
//     到点**只点灯**（红亮/绿灭/黄灭），不停机、不弹窗（give_warning，:2841-2846）。
void MotionHost::armIdleWarning(bool on)
{
    if (!on)
    {
        idleArmed_  = false;
        idleWarned_ = false;
        return;
    }
    idleArmed_   = true;
    idleWarned_  = false;
    idleBeginNs_ = nowNs();
    coreLog("★[运控] 不操作报警：已起算");
}

void MotionHost::serviceIdleWarning()
{
    if (!idleArmed_ || idleWarned_ || !board_)
        return;
    const uint64_t need = secToNs(static_cast<uint64_t>(safety_.idleAlarmMinutes > 0
                                                           ? safety_.idleAlarmMinutes : 5)) * 60ULL;
    if (nowNs() - idleBeginNs_ < need)
        return;

    idleWarned_ = true;
    // 红灯亮、绿灯灭、黄灯灭 —— 与母工程 give_warning 一致
    board_->setOutputBit(static_cast<unsigned short>(io_.hongdeng), kOutputAction, stationNumber_);
    board_->setOutputBit(static_cast<unsigned short>(io_.lvdeng),   kOutputIdle,   stationNumber_);
    board_->setOutputBit(static_cast<unsigned short>(io_.huangdeng),kOutputIdle,   stationNumber_);
    coreLog(("★[运控] 开机后 " + std::to_string(safety_.idleAlarmMinutes) +
             " 分钟没有点「开始」—— 已亮红灯提示").c_str());
}

// ---- ③ 无物料停机 ----
//     母工程 check_no_object_warning（:1977-2055）+ jiankong_wuliao_thred（:2057-2082）：
//       · 以输入电平的**翻转**为"有料"事件（任何一次翻转都把计时器归零）
//       · 轴不在转（|速度| <= 0.1）时不计时
//       · 连续 N 秒没翻转 → 立即停机
//     ⚠ 母工程**硬编码读 IN0**；这里按 IO 点号里配的「来料感应」位读
//       （用户 2026-09-14：「就按读我配的那个点号做」）。默认 0 = IN0，行为一致。
void MotionHost::resetNoMaterialMonitor()
{
    noMatLastLevel_    = -1;   // -1 = 还没播种
    noMatLastToggleNs_ = nowNs();
    noMatTriggered_    = false;
}

void MotionHost::serviceNoMaterial()
{
    if (!safety_.stopOnNoMaterial || noMatTriggered_ || !board_)
        return;

    // 轴不在转就不计时（母工程：|velocity| <= 0.1 → 把计时起点顶到当前时刻）
    double vel = 0.0;
    {
        std::lock_guard<std::mutex> lk(snapMtx_);
        if (!snap_.opened)
            return;
        vel = snap_.curSpeed;
    }
    if (vel < 0.0) vel = -vel;
    if (vel <= 0.1)
    {
        noMatLastToggleNs_ = nowNs();
        return;
    }

    const uint64_t need = msToNs(static_cast<uint64_t>(
        (safety_.noMaterialSec > 0 ? safety_.noMaterialSec : 120)) * 1000ULL);
    if (nowNs() - noMatLastToggleNs_ < need)
        return;

    noMatTriggered_ = true;
    coreLog(("★[运控] 无物料停机：连续 " + std::to_string(safety_.noMaterialSec) +
             " 秒没有检测到来料信号变化，立即停机").c_str());

    // 触发动作照母工程 stop_inmidier（:2972-3004）：
    //   停轴 + 关筛选 + 振动盘/直振/流水线出料口断电 + 红灯亮
    halted_.store(true);
    // ★★★ **必须让上位机知道这一停**（2026-09-15 现场）：
    //   用户：「无料停机之后，**开始按钮还是按不了，要点击停止才能开始**」。
    //   真因：这里把轴停了，但**没通知上位机** → 上位机的 `running_` 仍是 true →
    //   运行页「开始」被 `s.running` 挡住（run_page.cpp:109）→ 只能先按一次「停止」。
    //   → 把 `evStop_` 也 +1：上位机 `pollMotionEvents` 一直盯着这个计数
    //     （**与硬件「停止」同一条路**），一变就走 `stopRun()` 收尾、`running_` 归零
    //     → 「开始」立刻可用（加完料直接开始）。
    ++evStop_;
    stopAtNs_       = 0;      // 这条是**立即停**，不走延时停机那套
    feederOnAtNs_   = 0;
    board_->setOutputBit(static_cast<unsigned short>(io_.zhendongpan),    kOutputIdle, stationNumber_);
    board_->setOutputBit(static_cast<unsigned short>(io_.zhizhen),        kOutputIdle, stationNumber_);
    board_->setOutputBit(static_cast<unsigned short>(io_.chuliaokouliux), kOutputIdle, stationNumber_);
    board_->closeSorting();
    board_->setOutputBit(static_cast<unsigned short>(io_.hongdeng),  kOutputAction, stationNumber_);
    board_->setOutputBit(static_cast<unsigned short>(io_.lvdeng),    kOutputIdle,   stationNumber_);
    board_->setOutputBit(static_cast<unsigned short>(io_.huangdeng), kOutputIdle,   stationNumber_);
    board_->axisStop(kAxis, kAxisStopSmooth);
}

// ---- ④ 光纤涨而吹料不涨 → 停机（2026-09-22，用户第 4 条看护）----
//
//   与 ③ 无物料停机**共用同一套停机动作**（停轴 + 关筛选 + 断料 + 红灯 +
//   让上位机收到那次 evStop），但**判据完全不同**，所以两条各看各的：
//
//     ③ 无物料  ：来料感应**电平不再翻转** N 秒      → 没料了
//     ④ 本 条   ：光纤**在涨**、但总吹料**不涨** N 秒 → 有料但没吹出去
//
//   ★ 判据写成"在光纤又涨了一颗的那一拍，看窗口是否已经超时"：
//       · 窗口起点 = 第一次出现"光纤涨、吹料没涨"的时刻；
//       · 期间只要**吹料涨了一次**（OK 或 NG 都算）就立刻重开窗口；
//       · 光纤不再涨 → 不再是本条的判据（没有新料 = ③ 的场子），窗口既不
//         推进也不报警，等下一次光纤上涨时继续。
//     ⇒ 这样"料停了"绝不会被误判成"吹料坏了"（现场最怕的就是误停）。
void MotionHost::resetBlowStuckMonitor()
{
    blowStuckWatch_.reset();
    blowStuckTriggered_ = false;
    // ★ 2026-10-20：欠账判据一起复位 —— 目前挂在 5 个时机上（都在别处调这个函数）：
    //   「开始」、停机收尾、清报警、改阈值、以及 halted 时的每拍。
    blowShortfallWatch_.reset();
    blowShortfallTriggered_ = false;
    selfStopReason_ = 0;
    selfStopValue_  = 0;
}

void MotionHost::serviceBlowStuck()
{
    if (!board_)
        return;

    // 停过机（还没重新开始）就不看 —— 停机之后板卡本来就不吹了。
    //   ★ 这里同时把两条判据的状态一起复位（`resetBlowStuckMonitor` 里也重置欠账检测器）。
    if (halted_.load())
    {
        resetBlowStuckMonitor();
        return;
    }

    // 只用**已经读回来的**那份快照（refreshSnapshot 每 50ms 刷一次），
    // 本函数一次板卡调用都不做。
    unsigned long fiber = 0, blow = 0;
    {
        std::lock_guard<std::mutex> lk(snapMtx_);
        if (!snap_.opened)
        {
            resetBlowStuckMonitor();
            return;
        }
        fiber = snap_.piecesCrossed;
        // ★ 总吹料 = **所有**吹气计数之和，而不是只取 OK+NG：
        //   吹气模式 A（主机综合）走 `Set_Trig_Blow_OK/NG` → blowOk/blowNg 涨；
        //   模式 B（板卡综合）走 `Get_Blow_Result_*` → blowResultOk/Ng 涨；
        //   仿真卡另有一套 blownPieces。
        //   这里**只判"有没有涨"**，所以求和不会因为重复计数而误判 ——
        //   任何一个通道动了，都说明"吹料这条链路是活的"。
        blow = snap_.blowOk + snap_.blowNg + snap_.blowResultOk +
               snap_.blowResultNg + snap_.blownPieces;
    }

    // ========================================================================
    // 判据①（2026-09-22，已有）：光纤在涨、总吹料**一直没涨** 连续 N 秒 → 停机
    //
    //   ★ 判定在 `motion_watchdog.h` 的 `BlowStuckDetector` 里（纯逻辑，有单测）。
    //   ★ 局限（2026-10-20 用户现场）：**吹料偶尔涨一颗就把窗口重开**，
    //     所以"光纤涨很多、只偶尔吹一颗"这种**抓不到** —— 那条交给判据②。
    // ========================================================================
    if (safety_.stopOnBlowStuck && !blowStuckTriggered_)
    {
        const std::uint64_t now       = nowNs();
        const bool          hadWindow = blowStuckWatch_.windowOpen();
        const bool          fire      = blowStuckWatch_.feed(now, fiber, blow,
                                                             safety_.blowStuckSec);
        if (!hadWindow && blowStuckWatch_.windowOpen())
        {
            // 刚刚开始计时 —— 日志里留一笔（现场排查要能看到"从哪一刻起不对"）
            coreLog(("★[运控] 吹料看护：光纤涨到 " + std::to_string(fiber) +
                     "，总吹料停在 " + std::to_string(blow) + " —— 开始计时（上限 " +
                     std::to_string(safety_.blowStuckSec) + " 秒）").c_str());
        }
        if (fire)
        {
            const int sec = (safety_.blowStuckSec > 0) ? safety_.blowStuckSec : 200;
            blowStuckTriggered_ = true;
            coreLog(("★[运控] 吹料看护停机：连续 " + std::to_string(sec) +
                     " 秒光纤在涨（" + std::to_string(fiber) + "）而总吹料没涨（" +
                     std::to_string(blow) + "）—— 立即停机").c_str());
            stopForBlowProblem("连续 N 秒光纤在涨而总吹料没涨", 1, 0);
            return;
        }
    }

    // ========================================================================
    // 判据②（2026-10-20，新增）：**欠账超限**
    //
    //   用户原话：「光纤感应增加很多，但吹气那边偶尔一颗，也是异常情况，怎么监控？」
    //
    //   欠账 = (光纤涨了几颗) − (吹料涨了几次)。每颗料都该吹一次，
    //   所以"欠账只涨不落"就是异常；**偶尔吹一颗只能还 1 笔**，欠账照样往上走
    //   ⇒ 判据①永远抓不到的那种，这条几颗之内就抓住。
    //
    //   ★ B 方案（用户 2026-10-20 选定）：**欠账还清（≤0）就自动归零、基线前移** ——
    //     恢复正常后自己回 0，不会背旧账、不会一次抖动就永久贴着阈值。
    //   ★ 停机动作与判据①**完全同一份**（`stopForBlowProblem`）。
    // ========================================================================
    if (safety_.stopOnBlowShortfall && !blowShortfallTriggered_)
    {
        if (blowShortfallWatch_.feed(true, fiber, blow, safety_.blowShortfallPieces))
        {
            const long long s = blowShortfallWatch_.shortfall();
            const int       k = (safety_.blowShortfallPieces > 0)
                                    ? safety_.blowShortfallPieces
                                    : 0;
            blowShortfallTriggered_ = true;
            coreLog(("★[运控] **吹料欠账停机**：光纤 " + std::to_string(fiber) +
                     " 颗、总吹料 " + std::to_string(blow) +
                     " 次，欠 " + std::to_string(s) + " 颗（上限 " + std::to_string(k) +
                     "）—— 一颗料该吹一次，欠账只涨不落 ⇒ 立即停机").c_str());
            stopForBlowProblem("欠账超限", 2, s);
        }
    }
}

// ============ ★★★ 两条吹料异常判据**共用**的停机动作 ============
//
//   用户要求：「欠账超限就停机……**就和「光纤涨而吹料不涨就停机」这个条件一样停机**，
//   复用那个自动启动的打勾」。
//
//   ⇒ 这段就是原来 `serviceBlowStuck()` 尾巴那一整块，**一行没改**搬过来：
//     停轴 + 关筛选 + 断料 + 绿灯灭 + 红灯（勾了自动重启就不亮）+ ++evSelfStopBlow_ + ++evStop_
//   ⇒ 两条判据都走它 ⇒ 行为逐行一致；自动重启那边也天然复用
//     （父进程就是看 `evSelfStopBlow` 变化来 arm 的）。
void MotionHost::stopForBlowProblem(const char* reason, int reasonCode, long long value)
{
    selfStopReason_ = reasonCode;
    selfStopValue_  = value;

    // 停机动作与 ③ 无物料停机**逐行相同**（照母工程 stop_inmidier）：
    //   停轴 + 关筛选 + 振动盘/直振/流水线出料口断电 + 红灯亮 + 通知上位机
    halted_.store(true);
    // ★ 自停计数**必须在 ++evStop_ 之前**：上位机在同一拍里读到
    //   "evStop 变了 + 自停计数变了"才会去亮那条带原因的报警；
    //   反过来的话，第二次轮询才看到计数，而那时它已经按普通停止处理完了。
    ++evSelfStopBlow_;
    ++evStop_;                    // 上位机靠这个计数走 stopRun() 收尾（同硬件「停止」）
    stopAtNs_     = 0;
    feederOnAtNs_ = 0;
    board_->setOutputBit(static_cast<unsigned short>(io_.zhendongpan),    kOutputIdle, stationNumber_);
    board_->setOutputBit(static_cast<unsigned short>(io_.zhizhen),        kOutputIdle, stationNumber_);
    board_->setOutputBit(static_cast<unsigned short>(io_.chuliaokouliux), kOutputIdle, stationNumber_);
    board_->closeSorting();
    // ★★★ 2026-10-20（用户口径，**只针对这类停机**）：
    //   「自动重启打勾了的话，光纤涨而吹料不涨停机**就不用红灯亮**（蜂鸣器挂在红灯上）。
    //     但**只能是这个类型的停机不亮，其他的都照之前的**。」
    //
    //   ⇒ 勾了「自动重启」⇒ 这次**不点红灯**（不响蜂鸣器）；不勾 ⇒ 照旧点红灯。
    //   ⇒ 欠账超限停机**也是这一类**（用户 2026-10-20：「就和这个条件一样」），同样适用。
    //   ⚠ **只改这一处**：`serviceNoMaterial()`（无物料）、`serviceIdleWarning()`
    //     （不操作报警）、急停、硬件停止……**一行都没动**，全部照旧亮红灯。
    //   ⚠ 这里只是"不点亮"，**不主动去灭灯** —— 万一别的原因已经把红灯点亮
    //     （比如刚报过不操作），不该被这次顺手抹掉。
    //   ★ 兜底：自动重启如果**放弃**（没就绪），父进程会补亮红灯
    //     （`cmd=alarmLight`），免得"停了却无声无光"。
    if (!safety_.stopOnBlowStuckAutoRestart)
        board_->setOutputBit(static_cast<unsigned short>(io_.hongdeng),  kOutputAction, stationNumber_);
    board_->setOutputBit(static_cast<unsigned short>(io_.lvdeng),    kOutputIdle,   stationNumber_);
    board_->setOutputBit(static_cast<unsigned short>(io_.huangdeng), kOutputIdle,   stationNumber_);
    board_->axisStop(kAxis, kAxisStopSmooth);
}

// ============ ★★ 硬件按钮监听（启动 / 停止 / 急停）============
//
// 用户 2026-09-14：「刚才我按了硬件的按钮，没有启动，是不是都没有做？」
//   —— 对，我们这边一条都没有。母工程 a_move_car.cpp:2260-2268 起三条线程：
//        急停 Sleep(30) / 启动 Sleep(50) / 停止 Sleep(50)
//      每轮 `MCF_Get_Input_Bit_Net(点号, &v)`，**低电平（现场低有效）且没触发过**
//      就执行动作 —— 边沿触发，靠一个 0/1 闩防"按住不放反复启动"。
//      ★ 而且它触发的动作**就是界面按钮那个槽函数**
//        （:2477 `on_pb_start_zhuandong_clicked()`）—— 两条路同一份行为。
//
// 我们挂在 controlLoop 上（10ms 一轮），不另起线程：
//   少一条线程少一处要 join 的东西，而且这条循环本来就要读状态。
//
// ⚠ 三个**有意偏离母工程**的地方（都是为了这台带真转盘的机器更安全）：
//   1. **卡没开就不看**。卡没开时输入是浮空的，低电平会当成"按下了"。
//   2. **必须先见过一次"松开"才允许触发**（`armed`）。母工程的闩初值就是"可触发"，
//      上电时若那个输入恰好是低，**机器会自己启动**。
//   3. 每次触发**记一行日志**（谁按的、哪个位）。之前"谁把机器停了"查了半天，
//      硬件按钮和界面按钮在日志里必须分得出来。
void MotionHost::serviceInputButtons()
{
    if (!board_)
        return;
    // ⚠ 这里**不能**用 boardIsOpen() —— 它内部会 refreshSnapshot()，
    //   也就是每 10ms 做一次**完整状态读取**（十几条 SDK 调用），太贵。
    //   直接读 publishLoop 每 250ms 刷新的那份快照就行。
    {
        std::lock_guard<std::mutex> lk(snapMtx_);
        if (!snap_.opened)
        {
            // 卡没开：输入是浮空的，读了会误判成"按下了"。
            // ★ 同时**把基线作废** —— 下次开卡要重新取基线，
            //   否则关卡期间的电平变化会被当成"按下了"。
            inStart_.initialized = inStop_.initialized = inEstop_.initialized = false;
            inStart_.latched     = inStop_.latched     = inEstop_.latched     = false;
            return;
        }
    }

    unsigned long lo = 0, hi = 0;
    // 站号用宿主自己维护的那个（Open 之后由板卡回填实际值）。
    if (board_->getInputs(lo, hi, stationNumber_) != 0)
        return;   // 读不到就不动作（宁可没反应，也不要拿旧值当输入）

    auto bitOf = [&](int io) -> bool {   // 返回**原始电平**：true = 高
        if (io < 0 || io >= 64) return true;   // 点号非法 → 当"没按下"，绝不误触发
        return ((io < 32) ? ((lo >> io) & 1UL) : ((hi >> (io - 32)) & 1UL)) != 0;
    };

    // ★ 急停的"有信号"是高还是低，**由设备接线决定**（用户 2026-09-14：
    //   「急停要增加一个 是 高电平急停 和 是 低电平，这不同的设备接线可能不一样」）。
    //   启动/停止两个按钮沿用现场既有口径：**低有效**（母工程判的就是 `Input6 == 0`）。
    const bool emgActiveHigh = (io_.emgMode == kEmgHighImd || io_.emgMode == kEmgHighDec);
    const bool emgOff        = (io_.emgMode == kEmgOff);

    // ---- ★ ③ 无物料：借**这一次已经读回来的** lo/hi 判「来料感应」位的电平翻转 ----
    //
    //   母工程是另起一条 200ms 线程、每轮再调一次 MCF_Get_Input_Bit_Net(0,...)。
    //   我们**不重复读** —— 这条 10ms 轮询本来就刚把 16 路读回来了，
    //   借同一份数据判即可（用户 2026-09-14：「增加这些监控，没有影响我性能和堵塞卡吧」）。
    //   ⚠ 母工程硬编码 IN0；这里读**用户在 IO 点号里配的**那个位
    //     （用户同日：「就按读我配的那个点号做」）。默认 0 = IN0，行为一致。
    {
        const int io = io_.lailiaoganying;
        bool high = false;
        if (io >= 0 && io < 64)
            high = ((io < 32) ? ((lo >> io) & 1UL) : ((hi >> (io - 32)) & 1UL)) != 0;
        const int level = high ? 1 : 0;
        if (noMatLastLevel_ < 0)
            noMatLastLevel_ = level;              // 第一拍播种（不算一次翻转）
        else if (level != noMatLastLevel_)
        {
            noMatLastLevel_    = level;           // 任何一次翻转 = "有料"，计时归零
            noMatLastToggleNs_ = nowNs();
        }
    }

    // 一个位的完整处理：低=有信号（现场低有效）。
    struct Watch { InputLatch& latch; const char* name; };
    const Watch watches[3] = {
        { inStart_, "启动" },
        { inStop_,  "停止" },
        { inEstop_, "急停" },
    };

    for (int w = 0; w < 3; ++w)
    {
        InputLatch& L = watches[w].latch;
        L.io = (w == 0) ? io_.qidong : (w == 1) ? io_.tingzhi : io_.jiting;

        // 急停选了"不使用"就整条不看了（官方 demo 的第 0 项就是这个意思）
        if (w == 2 && emgOff)
        {
            L.latched = false;
            continue;
        }

        // "有信号"的定义跟着触发极性走：低有效时低=有信号，高有效时高=有信号。
        //   急停按配的极性；启动/停止沿用现场既有口径（低有效，母工程判 Input6==0）。
        const bool raw    = bitOf(L.io);
        const bool active = (w == 2) ? (emgActiveHigh ? raw : !raw)
                                     : !raw;

        // ★ 第一拍只取基线，**不触发** —— 见 motion_host.h 里 InputLatch 的说明。
        if (!L.initialized)
        {
            L.initialized = true;
            L.latched     = active;   // 这一拍就已经按着的话，视作"已触发过"，等松开
            continue;
        }

        if (!active)          // 松开
        {
            L.latched = false;    // 解除闩，下次按下还能触发
            continue;
        }
        if (L.latched)        // 还按着（同一个按下沿已经处理过）
            continue;

        L.latched = true;     // ← 按下沿：**立刻动作**，和点软件按钮一样
        char buf[128];
        std::snprintf(buf, sizeof(buf), "★[运控] 硬件「%s」输入位生效（IO %d）",
                      watches[w].name, L.io);
        coreLog(buf);

        if (w == 0)
        {
            // ★★★ 硬件「启动」**不再自己 jog**（用户 2026-09-15 定的口径）：
            //    「**一律等父进程** —— 软件没有开，肯定不能动吧」。
            //
            //    为什么必须这样（不是保守，是**顺序**问题）：
            //      父进程的「开始」除了起视觉链路，还要**重下拍照配置**
            //      （相机几路 / 吹料口 / **拍照点位** —— 板卡 Close 之后不留）。
            //      子进程自己先 jog 的话，会有一段"**板卡在转、点位还没配**"的空窗期，
            //      那几颗料**白跑**（既有画面又有光纤信号，就是没人判）。
            //    → 现在只**记账**，由父进程走完整的 `startRun()`
            //      （下配置 → 清板卡计数 → `sendStart` → 本子进程的**命令**处理里
            //        `doStart()` 清编码器 + jog）✓ 顺序天然正确。
            //    → 软件没开时按硬件启动，**机器不会动**（有意的，更安全）。
            inStop_.latched = false;          // 启停互斥（母工程 :2475 也是这么做的）
            ++evStart_;
            coreLog("★[运控] 硬件「启动」：**已上报给主程序**（由它走完整启动流程 —— "
                    "下拍照配置 + 起视觉链路 + 发 jog），本进程**不动板卡**");
        }
        else if (w == 1)
        {
            // ★ 停止**照旧本地执行**（板卡侧停 + 15 秒延时停机），**并且上报**。
            //   方向是**安全侧**：软件没开、机器还在转的时候，按停止**必须能停**
            //   （这条 2026-09-14 现场验证过 —— 日志里那句"「停止」是在软件以为
            //     未运行的状态下按的"讲的就是它，是特意保留的行为）。
            inStart_.latched = false;
            ++evStop_;
            doStop();
            coreLog("★[运控] 硬件「停止」：已本地执行，并**上报给主程序**（让界面状态跟上）");
        }
        else
        {
            // ★ 急停由**板卡内部**执行（用户 2026-09-15：「急停是运动控制卡内部控制的，
            //   刚才按了，有效果」）—— 这里调 doEstop() 是再补一道软件侧命令，
            //   并且**上报**，让父进程把状态跟上（清 running_ + 报警）。
            ++evEstop_;
            doEstop();
            coreLog("★[运控] 硬件「急停」：已上报给主程序（界面要立刻显示「已停」+ 报警）");
        }
    }
}

short MotionHost::doStart()
{
        // ★★★ 开跑前**把编码器与命令位置清零** —— 母工程每次「开始」都做。
        //
        //   母工程 `on_pb_start_zhuandong_clicked`（a_move_car.cpp:2676 / :2690）
        //   **调了两次** `on_ps_bianmqinglng_clicked()`（:3118-3139），内容是：
        //       for (i < AXIS_COUNT_G) MCF_Set_Encoder_Net(i, 0, STATION_0);
        //       for (i < AXIS_COUNT_G) MCF_Set_Position_Net(i, 0, STATION_0);
        //       Sleep(30);
        //   注释写着「**编码器清零和队列清零**」。
        //
        //   ★ 为什么**必须**清：拍照脉冲点用的是**绝对编码器位置**
        //     （现场表里是 21234 / 57777 / 97444 / 122222… 这样的递增序列）。
        //     不清零的话，板卡按"上一次跑完停在的那个大数"去找这些点位 ——
        //     **整轮都可能碰不到**，表现就是"不触发拍照"。
        //
        //   ⚠ 我们原来**从来没在开始时清过**（`clearEncoder` 只有运控页那个手动按钮在用）。
        //     用户 2026-09-14 问「demo 是怎么规避的」—— 这就是官方/母工程的做法。
        if (board_)
        {
            const unsigned short axis = static_cast<unsigned short>(axis_.axisIndex);
            board_->setEncoder(axis, 0);
            board_->setPosition(axis, 0);
            coreLog("★[运控] 开跑前已清编码器 / 命令位置（拍照点位是绝对位置，不清会对不上）");
        }

        // ★★ 2026-09-21 吹气模式 A：**新一轮要把件号对齐表清干净**
        //   `Close`（停止的收尾）会把板卡的件号计数复位，所以上一轮的
        //   (轮次 → 板卡件号) 全部作废 —— 不清的话，新一轮会拿上一轮的旧件号去吹，
        //   那正好是"吹错颗/不吹"最容易复现的路径。
        pieceSync_.clear();
        aggregatePieceTrace_.clear();
        blowPieceSyncWarned_.store(0);
        // ★★★ 2026-10-20（用户要求）：「**开始前清 0**」—— 结果通道与吹气的计数
        //   必须和板卡的「吹气 OK/NG」、和屏上的「光纤感应数」是**同一个区间**（本轮）。
        //
        //   原来这四个都**从子进程启动起累计**，全工程没有一处 `store(0)`：
        //     · 运控页「触发吹气」显示的是累计值，而旁边的「吹气 OK/NG」是板卡本轮的
        //       ⇒ 2026-10-20 现场差了 44021（上一次运行的量），看着完全对不上；
        //     · `[对账]` 里 `宿主 收/应用` 是累计、`本机判定 总` 是本轮，一行里混着两个口径。
        //   现在统一成**本轮**。父进程侧对应 `Runtime::startRun()` 里的 `resetCommStats()`。
        received_.store(0);
        applied_.store(0);
        skipped_.store(0);
        blowSkipped_.store(0);
        camVerdictRecv_.store(0);
        camVerdictApplied_.store(0);
        camHandleMaxMs_.store(0);
        camHandleRawMax_.store(0);
        camHandleBad_.store(0);
        camHandleSamples_.store(0);

        // ★ 安全看护：母工程点「开始」时做两件事（a_move_car.cpp:2672-2673 / :2688）——
        //   ① 取消"不操作报警"看护（人已经来操作了）
        //   ② 重置无料监控（新一轮从头算）
        armIdleWarning(false);
        resetNoMaterialMonitor();
        resetBlowStuckMonitor();     // ④（"开始"= 新一轮，基线重取）

        halted_.store(false);

        // ★★★ 取消上一次「停止」**还没到点**的延时停机。
        //
        //   不加这一句的后果 —— 用户 2026-09-13 实测：
        //     「启动，第一次可以看到触发拍照，停止后，再启动，怎么就不触发拍照了，
        //       相机反馈也没有变动，吹气 OK NG 也没有跳动」
        //
        //   机制：`stop` **不发停轴命令**，它只**预约**一次 `stopDelaySec_`（默认 **15 秒**）
        //   之后的收尾（关筛选 + 停轴），这 15 秒里轴照转、让在途的料走完。
        //   用户若在这段窗口里按了「开始」，这里把轴重新 jog 起来了，
        //   **可那次预约还在** → 到点后 `servicePendingStop()` 照样
        //   `closeSorting()` + `axisStop()` → 刚启动的机器**无声无息停掉**：
        //   没有脉冲 → 不触发拍照、相机反馈不动、吹气 OK/NG 不跳。
        //   ★ 最坑的是**界面上看不出是谁停的** —— 转盘停的那一刻没有任何提示。
        //
        //   「开始」的语义就是"让机器跑起来"，所以它**必须作废上一次的停止收尾**。
        //   （母工程是"停止"起独立线程 Sleep 延时后停轴，同样没有取消机制；
        //     这里不复刻那个竞态。）
        if (stopAtNs_ != 0)
        {
            stopAtNs_ = 0;
            coreLog("★[运控] 「开始」作废了上一次「停止」尚未到点的延时停机");
        }

        short rc = 0;
        if (board_)
        {
            // 灯：绿灯亮（母工程 jiankong_qidong_ruan_anniu_thred:2616-2621：
            //   红灯 Open、绿灯 Close、黄灯 Open —— Close 才是"动作"，所以是绿灯亮）
            board_->setOutputBit(static_cast<unsigned short>(io_.hongdeng),  kOutputIdle, 0);
            board_->setOutputBit(static_cast<unsigned short>(io_.lvdeng),    kOutputAction, 0);
            board_->setOutputBit(static_cast<unsigned short>(io_.huangdeng), kOutputIdle, 0);

            // ★ 进料**不在这里开**：母工程是另一个并行线程 Sleep(2500) 之后才开
            //   （zhengdongpan_anniu_thred:2712）。转盘先转、过 2.5 秒再振动进料。
            feederOnAtNs_ = nowNs() + msToNs(2500);   // 母工程那 2.5 秒
            // ★★ 母工程在这里还有一步 `on_pushButton_clicked()` —— 重下**筛选配置**
            //   （相机/吹气点位，a_move_car.cpp:1396-1409）。
            //   ⚠ 2026-09-13 修正：这里**曾经故意不做**（理由："由用户点「下发全部点位」，
            //     不在启动里隐式做"）—— **那个判断是错的**，见 `Runtime::startRun()`
            //     里的说明：板卡在「停止」关筛选之后不保留这些配置，不重下就
            //     **第二次「开始」相机一帧都不拍**。
            //   现在这一遍由**父进程在发 start 之前**下发（Runtime::startRun），
            //   顺序仍然是"先配置、后 Start"，与母工程一致 —— 所以这里不用再补。
            // ★★ 2026-09-21：按选定的**吹气模式**开启筛选（手册 §3.6）——
            //   0 = 用户综合后发吹气指令（A）、1 = 控制卡自动综合（B）。
            rc = board_->startSorting(static_cast<unsigned short>(blowMode_));   // 开启筛选
            if (rc == 0)
            {
                const unsigned short axis = static_cast<unsigned short>(axis_.axisIndex);
                board_->setPulseMode(axis, static_cast<unsigned long>(axis_.motionDir));
                // JOG = 持续速度运行（不是单次走位），转盘就是靠它转起来的。
                rc = board_->jog(axis, axis_.runSpeed, axis_.accel);
            }
        }

    return rc;
}

void MotionHost::executeControl(const std::string& line)
{
    proto::Msg m;
    if (!proto::parse(line, m))
    {
        protoErrors_.fetch_add(1);
        return;
    }

    const std::string cmd = m.str("cmd");
    const unsigned long long req = static_cast<unsigned long long>(m.num("req", 0));

    // ★ 板卡不可用时（MCDLL_NET.dll 加载不到），除下面这几条"不需要板卡"的命令外，
    //   一律当场回错误 —— **绝不静默当成功**。用户 2026-09-12 明确「不要什么仿真」：
    //   宁可界面上明明白白写着"板卡不可用"，也不要一个"点了没反应但没报错"的假象。
    if (!board_ && cmd != "ping" && cmd != "hb" && cmd != "getStatus" &&
        cmd != "quit")
    {
        replyErr(req, boardError_.empty() ? "板卡不可用" : boardError_.c_str());
        return;
    }

    if (cmd == "ping")
    {
        replyOk(req);
    }
    else if (cmd == "hb")
    {
        // 主程序进程心跳。**不回执**：每秒一条，回执纯属白费带宽。
        // ui= 是主界面帧号 —— 心跳只能证明进程活着，帧号停住才说明界面卡死了。
        hbCount_.fetch_add(1);
        hbLastNs_.store(nowNs());
        const unsigned long long ui = static_cast<unsigned long long>(m.num("ui", 0));
        if (ui != uiSeq_.load())
        {
            uiSeq_.store(ui);
            uiSeqChangedNs_.store(nowNs());
        }
    }
    else if (cmd == "open")
    {
        // 卡型号 / 站号可以随命令带过来（页面上有「卡类型」输入框，母工程
        // `lineEdit_banka_leixing`）；不带就用宿主自己记住的那份（开机 prepare 那条路）。
        if (m.has("type"))
            stationType_   = static_cast<unsigned short>(m.num("type", stationType_));
        if (m.has("num"))
            stationNumber_ = static_cast<unsigned short>(m.num("num", stationNumber_));

        // ★ 已经开着就不再调一次 Open。
        //   母工程也是"开了就直接 return"（a_move_car.cpp:2162）；
        //   而对着一张已打开的卡重复 Open 的返回值，SDK 里没有明确语义 ——
        //   拿它当成功或失败都是猜。所以明说"已经开着了"，不静默。
        if (boardIsOpen())
        {
            replyErr(req, "板卡已经打开了");
            return;
        }

        unsigned short type = stationType_;
        unsigned short num  = stationNumber_;
        const short rc = board_->open(&type, &num);
        // SDK 会把**实际识别到的**型号回填进来（母工程 a_move_car.cpp:2182 同）。
        stationType_   = type;
        stationNumber_ = num;

        if (rc != 0)
        {
            // ★★ 以前这里**把返回值丢掉了**，无论成败都回 `ok + event=opened` ——
            //    于是"卡型号填错 → Open 失败"在界面上和"开卡成功"长得一模一样。
            //    开卡是后面所有动作的前提，这一条绝不能报喜不报忧。
            const std::string why = "打开板卡失败，板卡返回 " + std::to_string(static_cast<int>(rc));
            replyErr(req, why.c_str());
            event("openFailed", std::to_string(static_cast<int>(rc)));
            return;
        }

        // ★★ 开卡成功之后：把**急停输入位注册给板卡**（硬件级急停）。
        //
        //   母工程 a_move_car.cpp:2355-2358 在 set_car_huiling_xianwei() 里做这一步
        //   （紧跟着就是 on_pb_shineng_kai_clicked()）：
        //       MCF_Set_EMG_Bit_Net(jiting_input_id, EMG_Trigger_Low_IMD, STATION_0);
        //   有了它，急停是**板卡自己在盯那个输入**（低电平直接停），
        //   不等主机轮询 —— 比下面那条软件监听快得多，也不怕主程序卡住。
        //   ⚠ 这与 serviceInputButtons() 那条软件监听是**两层**，不是二选一；
        //     母工程两层都有。这里若注册失败也**不拦开卡**（打日志，继续）。
        {
            const short emgRc = board_->setEmgBit(
                static_cast<unsigned short>(io_.jiting),
                static_cast<unsigned short>(io_.emgMode), stationNumber_);
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          emgRc == 0 ? "[运控] 急停输入位已注册给板卡（硬件级急停，IO %d，触发方式 %s）"
                                     : "★[运控] 急停输入位注册失败（IO %d，板卡返回 %d）"
                                       " —— 硬件级急停没生效，只剩软件监听那一层",
                          io_.jiting, emgModeName(io_.emgMode), static_cast<int>(emgRc));
            coreLog(buf);
        }

        // ★★★ **开卡成功后无条件先停一次轴。**
        //
        //   用户 2026-09-14 实测（安全事故）：
        //     「软件在运行、转盘在转动，**直接强制关闭软件**而没有停止转动。
        //       重新打开软件，**怎么就开始转了**；点击停止也停不了，因为没有点开始」
        //
        //   **为什么**：板卡是**独立控制器** —— 软件强关时它那边的轴还在 JOG，
        //   软件重开只是"重新连上"，板卡的转动状态**一直在**。
        //   而我们这边认为"没点过开始 = 没在跑"，于是**一条停机命令都不发**。
        //
        //   **母工程就是这么防的**（a_move_car.cpp:2239-2240，在开卡流程里、
        //   下发完脉冲模式之后）：
        //       MCF_Set_Axis_Stop_Profile_Net(0, Vadd, 0, 0, StationNumber);
        //       MCF_Axis_Stop_Net(0, 1, StationNumber);
        //   —— 「先给停机曲线，再立即停轴」。**开卡即归零**，不留上一次的转动状态。
        //   照做。
        {
            const unsigned short axis = static_cast<unsigned short>(axis_.axisIndex);
            board_->setAxisStopProfile(axis, axis_.accel, axis_.jerk,
                                       0 /* Profile: T 型，与母工程传 0 一致 */);
            const short rc = board_->axisStop(axis, kAxisStopSmooth);
            coreLog(rc == 0
                    ? "★[运控] 开卡后已无条件停一次轴（防上次强关软件留下的转动）"
                    : ("★[运控] 开卡后停轴失败，板卡返回 " + std::to_string(static_cast<int>(rc))).c_str());
        }

        // ★★ 开卡成功之后，把两条**安全看护**挂上（母工程在同一处做，:2204-2205 / :2298）：
        //   ② 断链就停 —— 下发两条配置给板卡
        //   ① 不操作报警 —— 从"开卡这一刻"起算（勾着才起算）
        //   ③ 无料监控 —— 重取基线
        applyLinkTimeoutGuard();
        armIdleWarning(safety_.idleAlarm);
        resetNoMaterialMonitor();
        resetBlowStuckMonitor();     // ④

        // 先刷新再回：回执里带的 opened 必须是**这一次**开卡之后的状态，
        // 否则界面点完按钮还是显示"未打开"（快照最多滞后一个 50ms 轮询）。
        refreshSnapshot();
        if (req != 0)
            replyStatus(req);
        else
            event("opened");
    }
    else if (cmd == "close")
    {
        if (!boardIsOpen())
        {
            replyErr(req, "板卡还没打开");
            return;
        }

        const short rc = board_->close();
        if (rc != 0)
        {
            const std::string why = "关闭板卡失败，板卡返回 " + std::to_string(static_cast<int>(rc));
            replyErr(req, why.c_str());
            return;
        }

        // ★ 关卡之后把停机标志立起来：卡已经关了，**在途的 result 绝不能再去吹气**
        //   （resultLoop 每次取件前先查这个标志，查到就整批丢弃，见 :351）。
        //   母工程关卡时做的也是"把监控标志置成停"这件事
        //   （on_ps_close_car_clicked:3104 `jiankong_flag = 1`、:3112 轴速记忆归零），
        //   这里落在 G 自己的停机标志上。
        //   ⚠ 能把它重置回 false 的只有「启动」和「清报警」两条路 —— 与母工程一致。
        halted_.store(true);

        refreshSnapshot();
        if (req != 0)
            replyStatus(req);
        else
            event("closed");
    }
    else if (cmd == "start")
    {
        const short rc = doStart();
        if (rc != 0)
        {
            coreLog(("★[运控] 「开始」失败，板卡返回 " + std::to_string(static_cast<int>(rc))).c_str());
            replyErr(req, ("启动失败，板卡返回 " + std::to_string(static_cast<int>(rc))).c_str());
        }
        else
        {
            coreLog(("★[运控] 「开始」：筛选已开 + 转盘已 jog（速度 " +
                     std::to_string(axis_.runSpeed) + "）").c_str());
            replyStatus(req);   // 带上最新状态，界面能立刻看到速度/筛选状态
        }
    }
    else if (cmd == "jog")
    {
        // 点动：母工程 on_pb_start_zxyd_clicked:3383 / on_pb_start_zhuandong_fxyd_clicked:3400，
        //   两个方向都是"脉冲模式先设 0，再 JOG" —— **方向靠速度的符号**。
        //   注意与「启动」的区别：「启动」用的是转动方向设定 + 开启筛选，
        //   点动不动筛选，纯粹是让轴动起来（调试/手动上料用）。
        const double v = m.real("speed", 0.0);
        const double a = m.real("accel", 0.0);
        if (!board_)
        {
            replyErr(req, "板卡不可用");
        }
        else
        {
            const unsigned short axis = static_cast<unsigned short>(axis_.axisIndex);
            board_->setPulseMode(axis, 0);
            replyBoardResult(req, board_->jog(axis, v, a > 0.0 ? a : axis_.accel), "点动");
        }
    }
    else if (cmd == "stop")
    {
        doStop();
        replyOk(req);
        return;   // 收尾交给 servicePendingStop()
    }
    else if (cmd == "setStopDelay")
    {
        // 延时停机秒数（界面上可填，默认 15）
        int sec = static_cast<int>(m.num("sec", 15));
        if (sec < 0) sec = 0;
        stopDelaySec_ = sec;
        replyOk(req);
    }

    else if (cmd == "estop")
    {
        doEstop();
        replyOk(req);
    }
    else if (cmd == "stopAxisNow")
    {
        // ★★★ **立即停轴，不带报警** —— 退出前用。
        //
        //   与「急停」的区别：急停会立报警闩（不清报警就不许再动轴），
        //   而退出时只是"别把机器留在转动状态"，不该给下次开机留个报警。
        //   （报警闩要靠「清报警」解，现场多一步操作。）
        //
        //   ⚠ 为什么必须有这一条：`stop` 是**延时**停机（预约 N 秒后才停轴），
        //     而退出流程紧接着就 disconnect 子进程 ——
        //     **板卡还没到点就被断开，轴留在转动**。
        //     用户 2026-09-14 正是被这个坑到（强关软件后机器还在转）。
        stopAtNs_     = 0;    // 作废还没到点的延时停机
        feederOnAtNs_ = 0;    // 作废还没到点的进料
        halted_.store(true);
        if (board_)
        {
            const unsigned short axis = static_cast<unsigned short>(axis_.axisIndex);
            board_->setOutputBit(static_cast<unsigned short>(io_.zhendongpan),    kOutputIdle, stationNumber_);
            board_->setOutputBit(static_cast<unsigned short>(io_.zhizhen),        kOutputIdle, stationNumber_);
            board_->setOutputBit(static_cast<unsigned short>(io_.chuliaokouliux), kOutputIdle, stationNumber_);
            board_->setAxisStopProfile(axis, axis_.accel, axis_.jerk, 0);
            board_->axisStop(axis, kAxisStopSmooth);
        }
        coreLog("★[运控] 退出前立即停轴（不带报警）");
        replyOk(req);
    }
    else if (cmd == "clearAlarm")
    {
        alarm_ = false;
        halted_.store(false);            // 清报警同时也解除停机标志，允许继续出结果

        // ★★★ **清三色灯的输出位**（2026-09-15 现场修）。
        //
        //   用户实测：「红灯报警了，点任何一个清报警，红灯报警都还在，
        //   红灯连着蜂鸣器，一直在叫，都清不了。**母工程清报警是可以清这个报警灯的**」。
        //
        //   真因：我们原来只做了逐轴 `AlarmReset` —— 而母工程的「清报警」
        //   （`a_move_car.cpp:2933 clear_warning()`）清的是**三色灯输出位**：
        //       红灯 = Bit_Output_Open (1)  → 断开/灭 ← **蜂鸣器挂在红灯上，灭红灯即停叫**
        //       绿灯 = Bit_Output_Open (1)  → 灭
        //       黄灯 = Bit_Output_Close(0)  → 闭合/亮（待机指示，母工程原样如此）
        //   （值与 `MCDLL_Define.h` 一致：Close=0 低电平/闭合、Open=1 高电平/断开
        //     —— 本工程对应 `kOutputAction=0` / `kOutputIdle=1`，见 motion_board.h:280）
        if (board_)
        {
            board_->setOutputBit(static_cast<unsigned short>(io_.hongdeng),  kOutputIdle,   0);
            board_->setOutputBit(static_cast<unsigned short>(io_.lvdeng),    kOutputIdle,   0);
            board_->setOutputBit(static_cast<unsigned short>(io_.huangdeng), kOutputAction, 0);
        }
        resetNoMaterialMonitor();     // 母工程 clear_warning 第一句就是它
        resetBlowStuckMonitor();      // ④（清报警 = 这一轮重来）
        board_->clearAlarm();         // 顺带把板卡报警位也复位（原来那条，留着无害）
        replyOk(req);
    }
    else if (cmd == "alarmLight")
    {
        // ★★★ 2026-10-20：**只亮红灯**（蜂鸣器挂在红灯上）。
        //   与 `clearAlarm` 正好相反：那个是"灭灯 + 解除停机"，这个只亮灯，
        //   **不动** `halted_`、**不动**任何看护、**不动**板卡报警位。
        //   唯一用途：吹料看护自停按用户口径"勾了自动重启就不亮红灯"
        //   （见 `serviceBlowStuck`），而自动重启又**放弃**了（没就绪）——
        //   这时必须补亮，否则现场"机器停了、没灯、没声、也没重启"。
        if (board_)
            board_->setOutputBit(static_cast<unsigned short>(io_.hongdeng),
                                 kOutputAction, stationNumber_);
        coreLog("★[运控] 补亮红灯（自动重启没成功 —— 这一颗停下来了，需要人看）");
        replyOk(req);
    }
    else if (cmd == "clearCounts")
    {
        aggregatePieceTrace_.clear();
        board_->clearCounts();
        replyOk(req);
    }
    else if (cmd == "clearEncoder")
    {
        board_->clearEncoder();
        replyOk(req);
    }
    // ★★ 「关闭分选」这一对命令 **2026-09-14 又回来了**，但**身份变了**：
    //   原来它是给界面上一个「关闭分选」按钮用的（那个按钮删了 ——
    //   用户「不可能关闭分选」，而且它只关筛选不停轴，是"看着在跑其实没在分选"）。
    //   现在它是**清板卡计数**那条路的一步：
    //     官方 SDK 写明"关闭自动筛选功能**并清除**来料,相机,吹气计数"——
    //     **没有单独的清计数函数**，只能靠 Close。
    //   所以「清板卡计数」按钮走的是 Close → 重下配置 → StartSorting 三步，
    //   这里的两个命令分别对应第一步和第三步。
    //   ⚠ 只开筛选的那个**绝不能**用上面的 "start" 代替 ——
    //     那条会打灯、改进料、**JOG 转盘**，运行中误触发就是事故。
    else if (cmd == "closeSorting")
    {
        aggregatePieceTrace_.clear();
        board_->closeSorting();
        replyOk(req);
    }
    else if (cmd == "startSorting")
    {
        replyBoardResult(req, board_->startSorting(), "开启筛选");
    }
    // ★★ 2026-09-21 吹气模式 A/B（手册 §3.6）：
    //   mode=0 A（用户综合后发吹气指令，我们保留"有效票"口径）；
    //   mode=1 B（控制卡自动综合结果后吹气）。
    //   ⚠ 它只在"开始筛选"那一刻生效（Start 的参数）—— 运行中改只有下次开始才起作用，
    //     所以这里照收，并在日志里写明。
    else if (cmd == "setBlowMode")
    {
        const int mode = static_cast<int>(m.num("mode", 0));
        blowMode_ = (mode == 1) ? 1 : 0;
        coreLog(("★[运控] 吹气模式设为 " + std::string(blowMode_ == 1 ? "B（板卡自动综合）"
                                                                      : "A（用户综合，用板卡件号）") +
                 " —— 在「开始」时随 Sorting_Start 生效").c_str());
        replyOk(req);
    }
    // ★★ 2026-09-21 相机结果延时计数（手册 §3.4）：
    //   "触发相机拍照后延时多少毫秒**件号计数+1**，一般要大于 控制卡从触发到软件出结果的时间"。
    //   逐台相机下发（1..8）；**必须在 Start 之前**（Start 之后板卡禁止改这些参数）。
    else if (cmd == "setCamResultDelay")
    {
        camResultDelayMs_ = m.num("ms", 100.0);
        // ★★ 2026-09-22 改法（用户 2026-09-22 拍板；起因见 motion_host.h 里 camChannels_ 的说明）：
        //   ① **上限用"相机通道数"**，不再写死 1..8（现场 4 路就只发 1..4；9 路也覆盖得到）；
        //   ② **按台记 rc**，并且把板卡的 `-16 没有此轴号/相机号` 当成"这台不存在"**忽略**
        //      （它不是失败，是"没配那么多路"）；只有别的错误码才算失败，并写明**哪一台**。
        const int n = (camChannels_ > 0) ? camChannels_ : 8;   // 没被配置过 ⇒ 退回老的 1..8 兜底
        int okCnt = 0, goneCnt = 0, badCnt = 0;
        int badCam = 0;
        short badRc = 0;
        for (int cam = 1; cam <= n && cam <= 30; ++cam)     // 板卡取值范围 [1,30]（SDK 头 104.1）
        {
            const short r = board_->setTrigCameraDelayMs(static_cast<unsigned short>(cam),
                                                        camResultDelayMs_);
            if (r == 0)
                ++okCnt;
            else if (r == McfMotionBoard::kNoSuchAxisOrCam)
                ++goneCnt;                                   // 预期内：板卡没这么多路相机
            else if (badCnt++ == 0)
            {
                badCam = cam;
                badRc  = r;
            }
        }
        char b[256];
        if (badCnt == 0)
            std::snprintf(b, sizeof(b),
                          "★[运控] 相机结果延时计数 = %.1f ms（按相机通道数逐台下发 1..%d："
                          "成功 %d，跳过(板卡没有这台) %d）—— 它决定板卡件号何时 +1，"
                          "必须大于「触发到出结果」的时间",
                          camResultDelayMs_, n, okCnt, goneCnt);
        else
            std::snprintf(b, sizeof(b),
                          "★★[运控] 相机结果延时计数 = %.1f ms（逐台下发 1..%d：成功 %d，"
                          "跳过 %d，**失败 %d 台**，第一台是 相机%d rc=%d）",
                          camResultDelayMs_, n, okCnt, goneCnt, badCnt, badCam,
                          static_cast<int>(badRc));
        coreLog(b);
        replyBoardResult(req, static_cast<short>((badCnt == 0) ? 0 : badRc), "设置相机结果延时计数");
    }
    else if (cmd == "setServoEnable")
    {
        board_->setServoEnable(static_cast<unsigned short>(m.num("axis", kAxis)),
                               static_cast<unsigned short>(m.num("logic", 0)));
        replyOk(req);
    }
    else if (cmd == "setAxisParams")
    {
        // 轴参数整组下发。字段多但都是标量，一条报文带完 ——
        // 拆成 15 条命令的话，中途断一次就会留下半套参数，
        // 而半套参数下轴照样能转，那是很危险的"看起来正常"。
        AxisParams p;
        p.axisIndex    = static_cast<int>(m.num("axis", 0));
        p.stationIndex = static_cast<int>(m.num("station", 0));
        p.stopCurve    = static_cast<int>(m.num("stopCurve", 0));
        p.posMode      = static_cast<int>(m.num("posMode", 0));
        p.initSpeed    = m.real("initSpeed", 0.0);
        p.runSpeed     = m.real("runSpeed", 20000.0);
        p.accel        = m.real("accel", 100000.0);
        p.jerk         = m.real("jerk", 500000.0);
        p.endSpeed     = m.real("endSpeed", 0.0);
        p.motionDir    = static_cast<int>(m.num("dir", 0));
        p.maxSizePos   = static_cast<long>(m.num("maxSizePos", 0));
        p.minSizePos   = static_cast<long>(m.num("minSizePos", 0));
        p.minDistPos   = static_cast<long>(m.num("minDistPos", 0));
        p.minTimeGapMs = static_cast<int>(m.num("minTimeGap", 0));
        p.inputFilter  = static_cast<int>(m.num("inputFilter", 0));
        // 宿主自己留一份：「启动」时要拿 runSpeed/accel/motionDir 去 JOG。
        // 板卡侧只是收下（母工程本就是分散下发的），所以这里不依赖它回读。
        axis_ = p;
        replyBoardResult(req, board_->setAxisParams(p), "下发轴参数");
    }
    else if (cmd == "setIoMap")
    {
        IoMap im;
        im.danbu          = static_cast<int>(m.num("danbu", im.danbu));
        im.fuwei          = static_cast<int>(m.num("fuwei", im.fuwei));
        im.jiting         = static_cast<int>(m.num("jiting", im.jiting));
        im.lailiaoganying = static_cast<int>(m.num("lailiao", im.lailiaoganying));
        im.qidong         = static_cast<int>(m.num("qidong", im.qidong));
        im.tingzhi        = static_cast<int>(m.num("tingzhi", im.tingzhi));
        im.chuliao        = static_cast<int>(m.num("chuliao", im.chuliao));
        im.hongdeng       = static_cast<int>(m.num("hongdeng", im.hongdeng));
        im.huangdeng      = static_cast<int>(m.num("huangdeng", im.huangdeng));
        im.jinliao        = static_cast<int>(m.num("jinliao", im.jinliao));
        im.lvdeng         = static_cast<int>(m.num("lvdeng", im.lvdeng));
        im.zhendongpan    = static_cast<int>(m.num("zhendongpan", im.zhendongpan));
        im.zhizhen        = static_cast<int>(m.num("zhizhen", im.zhizhen));
        im.chuliaokouliux = static_cast<int>(m.num("chuliaokouliux", im.chuliaokouliux));
        io_ = im;   // 启动/停机序列要用，见 motion_host.h 的说明

        // ★★ 改完 IO 点号**必须重下发断链保护**。
        //
        //   用户 2026-09-14：「如果设置了 500 毫秒无通信，板卡它内部会停机和输出 IO
        //   停止振动 —— 这个**振动/直振是用户设置的，不一定是 10**，这个要注意」。
        //   断链保护用的就是这个位（io_.zhizhen），它**不是常量**；
        //   而这条命令是用户改位号的唯一路径（界面「应用」→ setIoMap）。
        //   少了这一句的后果很隐蔽：**板卡还在盯旧位号** ——
        //   断链时拉掉的是另一个输出，看着像"保护没生效"。
        applyLinkTimeoutGuard();

        replyBoardResult(req, board_->setIoMap(im), "下发 IO 点号映射");
    }
    else if (cmd == "setSafety")
    {
        // ★★ 安全与监控三条（用户 2026-09-14：「启动几分钟不操作就报警 /
        //   软件和板卡无链接就停止 / 无物料几秒就停机 —— 这些，都实现了吗？」）
        //
        //   三条**都各自由一个复选框把关** —— 不勾就整条不生效
        //   （母工程也是这么门控的：checkBox_bucaozuobaojing / checkBox_duoshao_ms_stop_pc
        //     / checkBox_if_warm_no_obj）。
        //
        //   ⚠ 这三条**不在板卡那边实现**（`McfMotionBoard::setSafety` 一直是
        //     `return kNotImplemented`），而是**宿主自己的看护逻辑** + 两条板卡配置：
        //       ① 不操作报警 —— 纯宿主计时（controlLoop 里比时间戳），不碰板卡
        //       ② 断链就停   —— **板卡硬件**在盯主机（主机没消息超过 N 毫秒就把
        //                        指定的输出位拉掉）。宿主只在"设置变了/开卡时"下发两条配置
        //       ③ 无物料停机 —— 宿主复用 10ms 轮询里**已经读回来的** 16 路输入判电平翻转
        //   → 稳态开销 ≈ 0，不新增线程、不新增每帧 SDK 调用。
        MotionSafety sf;
        sf.idleAlarm          = m.num("idleAlarm", 0) != 0;
        sf.idleAlarmMinutes   = static_cast<int>(m.num("idleMin", 1));
        sf.stopOnPcDisconnect = m.num("stopOnPcDisc", 0) != 0;
        sf.pcDisconnectMs     = static_cast<int>(m.num("pcDiscMs", 500));
        sf.stopOnNoMaterial   = m.num("stopOnNoMat", 0) != 0;
        sf.noMaterialSec      = static_cast<int>(m.num("noMatSec", 120));
        sf.stopOnBlowStuck    = m.num("stopOnBlowStuck", 0) != 0;
        sf.blowStuckSec       = static_cast<int>(m.num("blowStuckSec", 200));
        // ★ 2026-10-20：自停后自动重启（**逻辑在父进程** Runtime::pollMotionEvents，
        //   这里只负责存下来 + 回带，好让界面/配置一致）
        sf.stopOnBlowStuckAutoRestart = m.num("blowStuckAutoRestart", 0) != 0;
        sf.blowStuckAutoRestartSec    = static_cast<int>(m.num("blowStuckAutoRestartSec", 2));
        // ★ 2026-10-20：欠账超限停机（判据②）
        sf.stopOnBlowShortfall = m.num("stopOnBlowShortfall", 0) != 0;
        sf.blowShortfallPieces = static_cast<int>(m.num("blowShortfallPieces", 100));
        safety_ = sf;

        applyLinkTimeoutGuard();     // ②
        armIdleWarning(sf.idleAlarm); // ①（勾上就从现在开始算）
        resetNoMaterialMonitor();    // ③（改了阈值就重算）
        resetBlowStuckMonitor();     // ④（改了阈值就重算）

        replyOk(req);
        coreLog(("★[运控] 安全与监控已更新：不操作报警 " +
                 std::string(sf.idleAlarm ? "开" : "关") + "(" +
                 std::to_string(sf.idleAlarmMinutes) + "分) / 断链就停 " +
                 std::string(sf.stopOnPcDisconnect ? "开" : "关") + "(" +
                 std::to_string(sf.pcDisconnectMs) + "ms) / 无物料停机 " +
                 std::string(sf.stopOnNoMaterial ? "开" : "关") + "(" +
                 std::to_string(sf.noMaterialSec) + "秒) / 吹料看护 " +
                 std::string(sf.stopOnBlowStuck ? "开" : "关") + "(" +
                 std::to_string(sf.blowStuckSec) + "秒) / 自停后自动重启 " +
                 std::string(sf.stopOnBlowStuckAutoRestart ? "开" : "关") + "(停机完毕 " +
                 std::to_string(sf.blowStuckAutoRestartSec) + "秒后) / 欠账超限停机 " +
                 std::string(sf.stopOnBlowShortfall ? "开" : "关") + "(" +
                 std::to_string(sf.blowShortfallPieces) + "颗)").c_str());
    }
    else if (cmd == "setBoardCameraSlots")
    {
        replyBoardResult(req, board_->setBoardCameraSlots(static_cast<int>(m.num("n", kMaxCameraSlots))),
                         "设置板卡槽位数");
    }
    else if (cmd == "setCameraBlowConfig")
    {
        // 触发相机数 / 吹料口数（母工程 MCF_Sorting_Camera_Blow_Config_Net）
        const unsigned short cams  = static_cast<unsigned short>(m.num("cameras", 0));
        const unsigned short blows = static_cast<unsigned short>(m.num("blows", 0));
        // ★ 2026-09-22：**记住相机通道数** —— 后面"逐台相机"下发的入口要按它当上限（见 motion_host.h 说明）
        if (cams > 0)
            camChannels_ = static_cast<int>(cams);
        replyBoardResult(req, board_->setCameraBlowConfig(cams, blows), "设置触发相机数/吹料口数");
    }
    else if (cmd == "setSpeed")
    {
        const double v = m.real("v", 0.0);
        const BoardStatus s = board_->status();
        board_->jog(static_cast<unsigned short>(m.num("axis", kAxis)), v, s.accel);
        replyOk(req);
    }
    else if (cmd == "setAccel")
    {
        board_->setAxisStopProfile(static_cast<unsigned short>(m.num("axis", kAxis)),
                                   m.real("a", 0.0), m.real("jerk", 0.0),
                                   static_cast<unsigned short>(m.num("profile", 0)));
        replyOk(req);
    }
    else if (cmd == "setCameraPoint")
    {
        CameraPoint p;
        p.enabled    = m.num("en", 0) != 0;
        p.position   = static_cast<long>(m.num("pos", 1000));
        p.motionDir  = static_cast<unsigned short>(m.num("dir", 0));
        p.actionMode = static_cast<unsigned short>(m.num("mode", 0));
        p.actionIO   = static_cast<unsigned short>(m.num("io", 0));
        p.delayMs    = m.real("delay", 10.0);
        const unsigned short cam = static_cast<unsigned short>(m.num("cam", 0));
        const short rc = board_->setCameraPoint(cam, p);
        // ★ 2026-09-22：**这一行的板卡 rc 以前完全没被看过** —— 于是"某一路没下发成功"
        //   在日志里一个字都没有，现场只能靠猜。现在：非 0 就记一行（写明槽位与 rc）。
        //   ⚠ 板卡回 `-16 没有此轴号/相机号` 时，是"这一路相机没配/超出了相机通道数"
        //     （点位表勾了一行超出 `触发相机数` 的相机位），不是板卡坏了 —— 单独一句话说清楚。
        if (rc != 0)
        {
            char b[224];
            if (rc == McfMotionBoard::kNoSuchAxisOrCam)
                std::snprintf(b, sizeof(b),
                              "★★[运控] 拍照点位第 %u 槽下发被板卡拒收：**没有此相机号**（rc=-16）"
                              "—— 查「触发相机数」够不够，或这行不该勾",
                              static_cast<unsigned>(cam));
            else
                std::snprintf(b, sizeof(b),
                              "★★[运控] 拍照点位第 %u 槽下发失败：板卡返回 rc=%d",
                              static_cast<unsigned>(cam), static_cast<int>(rc));
            coreLog(b);
        }
        replyOk(req);
    }
    else if (cmd == "external_gpio")
    {
        // 母工程 external_gpio（a_move_car_process_host.cpp:154-187）的参数一模一样：
        //   bank = 站号、io = 输出位号、delay = 保持毫秒。
        // **相机的硬触发线就接在这些输出位上**（现场 DOUT0~3），
        // 所以这条命令既是"手动打一发触发相机"，也是第二步踢料/外部信号的同一根杆子。
        //
        // 注意它**不检查停机标志**：这与 result 通道的命令不同 ——
        // 打一发输出位是"动作"，不是"会不会撞机"的判定。要拦也应该由上层拦
        // （母工程就是在 w_baobiao 里检查"是否发送触发信号"和运控是否已打开的）。
        const unsigned short bank = static_cast<unsigned short>(m.num("bank", 0));
        const unsigned short io   = static_cast<unsigned short>(m.num("io", 0));
        const int            delay = static_cast<int>(m.num("delay", 0));

        pulseOutput(io, bank, delay);

        // 立即回一拍的状态：界面上"打了几发"当场就能涨，
        // 而不是等 publishLoop 那 250ms 的定期推送。
        refreshSnapshot();
        replyStatus(req);
    }
    else if (cmd == "set_output_bit")
    {
        // ★ 持续电平置位（不是脉冲）—— 母工程 16 个输出复选框走的就是这条：
        //   on_io_output_checkbox_toggled（a_move_car.cpp:1967）→ set_io_output_bit（:1872）
        //   → `MCF_Set_Output_Bit_Net(index, checked ? Bit_Output_Close : Bit_Output_Open, 0)`。
        //
        //   ⚠ 与 external_gpio 是**两条不同的路**：那条会自己延时后复位（打一发），
        //     这条**停在**给定电平直到再下一次命令。混用会让"勾上"变成"闪一下"。
        //   ⚠ 极性照 SDK 原词：Close = 0 = 低电平 = 继电器闭合 = **动作**。
        const unsigned short io   = static_cast<unsigned short>(m.num("io", 0));
        const bool           on   = m.num("on", 0) != 0;
        // 站号：与 open/close 用的是同一个来源（宿主自己记住的那份）
        const unsigned short bank = static_cast<unsigned short>(m.num("bank", stationNumber_));

        const short rc = board_->setOutputBit(io, on ? kOutputAction : kOutputIdle, bank);
        if (rc != 0)
        {
            replyErr(req, ("置位输出位失败，板卡返回 " + std::to_string(static_cast<int>(rc))).c_str());
            return;
        }

        // 立即回一拍状态：界面上"当前电平"当场就能变，不用等 publishLoop。
        refreshSnapshot();
        replyStatus(req);
    }
    else if (cmd == "set_piece_keep")
    {
        // 不连续物料 / 多感应的保持长度（母工程 checkBox_lianx + lineEdit_wuliao_bulianxwuliao）。
        // 0 = 不启用。弹簧那类一颗料被感应多次的，靠它合并成一颗。
        const unsigned long pulses = static_cast<unsigned long>(m.num("pulses", 0));
        const short rc = board_->setPieceKeepLength(pulses, stationNumber_);
        if (rc != 0)
        {
            replyErr(req, ("设置物料保持长度失败，板卡返回 " + std::to_string(static_cast<int>(rc))).c_str());
            return;
        }
        replyOk(req);
    }
    else if (cmd == "setBoardDelay")
    {
        // 仿真参数：模拟"板卡调用本身要花多久"。
        // 真板卡上没有这一项（它本来就是实测出来的开销），这里显式造出来是为了
        // 让"结果积压"能被稳定复现 —— 否则急停插队这件事根本没法验证。
        board_->setCallDelayMs(static_cast<int>(m.num("ms", 0)));
        replyOk(req);
    }
    else if (cmd == "setPiecePitch")
    {
        board_->setPiecePitch(static_cast<long>(m.num("pulses", 2000)));
        replyOk(req);
    }
    else if (cmd == "getStatus")
    {
        replyStatus(req);
    }
    else if (cmd == "quit")
    {
        replyOk(req);
        quit_.store(true);
    }
    else
    {
        // 不认识的命令不静默吞掉：回一条 error，父进程能看见自己发错了什么。
        proto::Writer w;
        w.add("req", static_cast<long long>(req));
        w.add("ok", 0);
        w.add("err", "unknownCmd");
        w.add("cmd", cmd);
        writeStatus(w.line());
    }
}

// ============================ 命令行分流 ============================

bool motionHostRequested(int argc, char** argv)
{
    for (int i = 1; i < argc; ++i)
    {
        if (argv[i] != nullptr && std::strcmp(argv[i], "--motion-host") == 0)
            return true;
    }
    return false;
}

namespace {

bool parseHandleArg(const char* s, HANDLE* out)
{
    if (s == nullptr || *s == '\0')
        return false;
    // 接受 0x 前缀的十六进制（父进程就是这么传的）
    const char* p = s;
    int base = 10;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
    {
        p += 2;
        base = 16;
    }
    char* end = nullptr;
    const unsigned long long v = std::strtoull(p, &end, base);
    if (end == p || v == 0)
        return false;
    *out = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(v));
    return true;
}

} // namespace

int runMotionHostFromCommandLine(int argc, char** argv)
{
    HANDLE hResult  = nullptr;   // result  通道的读端
    HANDLE hControl = nullptr;   // control 通道的读端
    HANDLE hStatus  = nullptr;   // status  通道的写端

    for (int i = 1; i < argc; ++i)
    {
        const char* a = argv[i];
        if (a == nullptr)
            continue;
        if (std::strncmp(a, "--ch-result=", 12) == 0)
            parseHandleArg(a + 12, &hResult);
        else if (std::strncmp(a, "--ch-control=", 13) == 0)
            parseHandleArg(a + 13, &hControl);
        else if (std::strncmp(a, "--ch-status=", 12) == 0)
            parseHandleArg(a + 12, &hStatus);
    }

    if (hResult == nullptr || hControl == nullptr || hStatus == nullptr)
        return 2;   // 参数不全：父进程给错了命令行，直接退，别装成"在跑"

    MotionHost host(hResult, hControl, hStatus);
    return host.run();
}

} // namespace yj
