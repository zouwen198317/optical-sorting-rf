// 运控子进程测试。
//
// 验的是**第 4 条（运控独立子进程）**，而不是"能不能动板卡"（板卡这一期是仿真）。
//
// 1) 子进程能起来、能连上（IPC 通）
// 2) 发 result 能被子进程收到并计数（OK/NG/自定义出料口三种 flag 语义）
// 3) ★ 急停能插队 —— 这是与母工程的关键差别，必须测到：
//      母工程 result 和 stop/estop 共用一条 socket（a_move_car_process_proxy.cpp:22 起），
//      急停只能排在积压结果的后面，现场现象就是"点了停止 LCD 还在飞快跳数"。
//      本工程拆成两条命令通道，急停走控制通道，结果线程取件前查停机标志，
//      所以"处理急停那一刻已执行的条数"必须是个很小的数。
// 4) 设置速度 / 加速度 / 脉冲点位后能读回来
// 5) 编码器随速度推进、到脉冲点位就触发拍照计数（用户点名的三项）
//
// 跑法：build\Release\test_motion.exe，退出码 0 = 全过。

#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>

#include <windows.h>

#include "motion/motion_client.h"
#include "motion/motion_host.h"
#include "motion/motion_protocol.h"

using namespace yj;

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& what)
{
    if (cond)
    {
        std::printf("  [PASS] %s\n", what.c_str());
        ++g_pass;
    }
    else
    {
        std::printf("  [FAIL] %s\n", what.c_str());
        ++g_fail;
    }
}

static void sleepMs(int ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

namespace {

// 主程序 EXE 的完整路径（宿主就是它）。同目录下没有就返回空串。
std::wstring appExePath()
{
    wchar_t self[MAX_PATH * 2] = {};
    ::GetModuleFileNameW(nullptr, self, MAX_PATH * 2);
    std::wstring dir(self);
    const size_t slash = dir.find_last_of(L'\\');
    dir = (slash == std::wstring::npos) ? std::wstring() : dir.substr(0, slash + 1);
    const std::wstring p = dir + L"imgui_yj.exe";
    return (::GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) ? std::wstring() : p;
}

} // namespace

int main(int argc, char** argv)
{
    // ★ 必须放在最前面：子进程就是**本 exe**（与母工程 a_move_car_process_proxy.cpp:93
    //   起 applicationFilePath() 同源）。少了这一段，客户端拉起来的"宿主"会再跑一遍
    //   整个测试 —— 表现是测试莫名其妙变慢、结果互相覆盖。
    if (motionHostRequested(argc, argv))
        return runMotionHostFromCommandLine(argc, argv);

    // 关掉缓冲：这个测试会起子进程、跨进程发消息，万一崩了，
    // 带缓冲的 stdout 会把"崩之前打印到哪了"一起丢掉 —— 那就没法定位了。
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // ============ 用例 0：协议层（版本号 + 解析） ============
    std::printf("\n=== 用例0：协议带版本号，缺版本号的报文一律拒绝 ===\n");
    {
        proto::Writer w;
        w.add("cmd", std::string("result")).add("piece", 17).add("flag", 2);
        const std::string line = w.line();
        check(line == "v1 cmd=result piece=17 flag=2\n", "组装出来的报文带版本号：v1 cmd=...");

        proto::Msg m;
        check(proto::parse(line, m), "自己组装的报文能被解析");
        check(m.str("cmd") == "result" && m.num("piece", 0) == 17 && m.num("flag", 0) == 2,
              "字段读回来正确");

        check(!proto::parse("{\"cmd\":\"result\",\"piece\":17}", m),
              "没有版本号的报文被拒绝（母工程那种裸 JSON 混进来就是这条挡住）");
        check(!proto::parse("v9 cmd=result piece=17", m),
              "版本号不认识被拒绝（不猜、不兼容）");
        check(!proto::parse("v1 cmd=result flag", m),
              "第二个 token 起缺 '=' 的畸形报文被拒绝");
    }

    // ============ 用例 1：子进程能起来、能连上 ============
    std::printf("\n=== 用例1：运控子进程能起来并握手 ===\n");
    MotionClient mc;
    mc.setSpawnChild(true);   // 本 exe 自己当宿主（main 第一行会分流）
    // ★★ 2026-09-13：仿真板卡已**整块删除**（用户：「彻底把仿真的东西去掉」）。
    //   所以本测试**必须有真板卡**（MCDLL_NET.dll + 卡）才能跑。
    //
    //   ⚠ 没有真卡时：宿主的 board_ 是空指针，所有板卡命令会被宿主挡下并回
    //     「板卡不可用」，下面那批断言会**大声失败**（返回非 0）——
    //     这是**故意的**：宁可红，也不要一个静默跳过、看着全绿的假象。
    //     真板卡本来就零覆盖（"关卡后打不开卡"那个 bug 就是这么漏掉的），
    //     再让它静默通过就等于把最后一道网也撤了。
    //   跑法：在 测试机上跑（那里有 MCDLL_NET.dll）。
    mc.setCadenceUs(1000);

    const bool connected = mc.ensureConnected();
    check(connected, "子进程起来了且 ping 有回执（IPC 通）");
    if (!connected)
    {
        std::printf("  [ERROR] 连接失败：%s\n", mc.lastError().c_str());
        std::printf("\n结果：PASS=%d FAIL=%d\n", g_pass, g_fail);
        return 1;
    }
    check(mc.connected(), "connected() 为真");
    check(mc.ping(1000), "再 ping 一次也有回执");

    mc.start();   // 起发送线程，之后 sendResult* 才真的会送到子进程

    BoardStatus st;
    check(mc.queryStatus(st, 1500), "getStatus 有回执");
    check(!st.opened && !st.encoderValid, "开卡前没有有效编码器快照");

    mc.sendOpen();
    sleepMs(150);
    check(mc.queryStatus(st, 1500), "开卡后 getStatus 有回执");
    check(st.opened, "开卡后 opened=true");
    check(st.encoderValid && st.encoder == 0, "初始编码器位置有效且为0");

    // ============ 用例 1b：★ 打开卡 / 关闭卡（运控页顶部那两个按钮走的就是这条路）============
    //
    // 与上面 sendOpen() 的区别：那是"发了就算"（初始化用），这两个**同步等回执**（界面用）。
    // 必须测到的三件事：
    //   1) 成败要如实 —— 卡型号填错 / 卡没开，不能回一句"成功"了事；
    //   2) 失败要带**原因** —— 光一个 false，界面上分不出"卡已开着"和"卡根本没接"；
    //   3) 重复开卡不能静默当成功（母工程也是"开了就直接 return"）。
    //   ⚠ 这一节管的是**板卡**，与 ensureConnected/disconnect 的**子进程 IPC** 是两回事。
    std::printf("\n=== 用例1b：★ 打开卡 / 关闭卡（同步、失败带原因）===\n");
    {
        // 卡现在开着（用例1 刚开的）—— 再点一次「打开卡」不该静默当成功
        std::string err;
        check(!mc.openBoard(2, 0, &err), "卡已开着时再开卡返回失败（不是假成功）");
        check(err.find("已经打开") != std::string::npos,
              "失败原因是「板卡已经打开了」而不是笼统的失败（实得：" + err + "）");

        // 关卡
        err.clear();
        check(mc.closeBoard(&err), "关闭卡成功（实得 err=" + err + "）");
        check(!mc.lastStatus().opened, "关卡后 lastStatus().opened=false（回执里就带回来了）");

        // 没开就关卡 —— 不能白跑一趟还说成功
        err.clear();
        check(!mc.closeBoard(&err), "卡没开时关卡返回失败");
        check(err.find("还没打开") != std::string::npos,
              "失败原因是「板卡还没打开」（实得：" + err + "）");

        // 开卡：型号随命令下发，板卡回读
        err.clear();
        check(mc.openBoard(2, 0, &err), "打开卡成功（实得 err=" + err + "）");
        const BoardStatus os = mc.lastStatus();
        check(os.opened, "开卡后 lastStatus().opened=true");
        check(os.stationType == 2,
              "卡型号回读 = " + std::to_string(os.stationType) + "（现场是 2）");
        check(mc.queryStatus(st, 1500) && st.opened, "开卡后 getStatus 也读到 opened=true");

        // ---- ★ 输入口回读：板卡 → 宿主 → 协议 → 客户端，整条链路 ----
        //
        // 仿真板卡 `getInputs` 回的是**写死的**图案 0x0000FFFF（motion_board.cpp）
        // —— 它不模拟输入接线，存在的意义就是让这条链路能被断言到。
        // 真板上这个数是 `MCF_Get_Input_Net` 读回来的实际电平。
        check(st.inputLo == 0x0000FFFFUL,
              "★ 16 路输入经 IPC 原样回带：inputLo = 0x" +
                  [](unsigned long v) {
                      char b[32]; std::snprintf(b, sizeof(b), "%08lX", v); return std::string(b);
                  }(st.inputLo) + "（期望 0000FFFF）");
        check(st.inputHi == 0, "★ inputHi 回带 = 0");

        // ---- ★ 输出位**持续**置位（与"打一发"的脉冲是两条路）----
        check(mc.setOutputBit(5, true), "setOutputBit(DO5, 动作) 命令发出");
        sleepMs(120);
        check(mc.queryStatus(st, 1500), "置位后 getStatus 有回执");
        check(st.lastOutputIo == 5, "最近位号 = " + std::to_string(st.lastOutputIo) + "（期望 5）");
        // 动作 = Bit_Output_Close = 低电平 = 0。极性照 SDK 原词，见 motion_board.h。
        check(st.lastOutputLevel == 0,
              "DO5 置为动作后电平 = " + std::to_string(st.lastOutputLevel) + "（0=低/闭合）");

        check(mc.setOutputBit(5, false), "setOutputBit(DO5, 放开) 命令发出");
        sleepMs(120);
        check(mc.queryStatus(st, 1500), "放开后 getStatus 有回执");
        check(st.lastOutputLevel == 1,
              "DO5 放开后电平 = " + std::to_string(st.lastOutputLevel) + "（1=高/断开）");
    }

    // ============ 用例 2：result 能被收到并计数 ============
    std::printf("\n=== 用例2：result 被收到并计数（OK/NG/自定义出料口）===\n");
    mc.sendClearAlarm();   // 保证不在停机状态
    mc.sendClearCounts();
    sleepMs(120);

    mc.sendResultFlag(1, 1);   // flag=1 → OK
    mc.sendResultFlag(2, 2);   // flag=2 → NG
    mc.sendResultFlag(3, 2);   // flag=2 → NG
    mc.sendResultFlag(4, 5);   // flag=5 → 自定义出料口 param=3
    mc.sendResultFlag(5, 1);   // flag=1 → OK
    sleepMs(400);

    check(mc.queryStatus(st, 1500), "发完结果后 getStatus 有回执");
    check(st.blowOk == 2, "flag=1 记进 OK 计数（期望 2，实得 " + std::to_string(st.blowOk) + "）");
    check(st.blowNg == 2, "flag=2 记进 NG 计数（期望 2，实得 " + std::to_string(st.blowNg) + "）");
    check(st.blowCustom == 1, "flag=3..12 记进自定义出料口计数（期望 1，实得 " +
                                  std::to_string(st.blowCustom) + "）");

    MotionClient::Stats s = mc.stats();
    check(s.childReceived >= 5, "子进程侧的接收计数动了（" + std::to_string(s.childReceived) + "）");
    check(s.childApplied == 5, "5 条全部真的调了板卡（" + std::to_string(s.childApplied) + "）");

    // ============ 用例 2.5：★ external_gpio —— 打一发输出位 ============
    // 现场 DOUT0~3 接的就是相机的硬触发线，所以这条通路 = "手动触发一次拍照"。
    // 两拍必须都在：只打第一拍的话输出位会一直停在"动作"态，
    // 下一次就没有边沿了 —— 现象是相机只有第一张、后面全死，很难查。
    std::printf("\n=== 用例2.5：★ external_gpio 打一发输出位（相机触发线接的就是它）===\n");
    {
        BoardStatus b0;
        check(mc.queryStatus(b0, 1500), "打脉冲前 getStatus 有回执");
        const unsigned long pulses0 = b0.outputPulses;

        // 站号 0、位号 1、保持 30ms
        check(mc.sendExternalGpio(0, 1, 30), "external_gpio 命令写进控制通道");

        sleepMs(80);
        BoardStatus b1;
        check(mc.queryStatus(b1, 1500), "打脉冲后 getStatus 有回执");
        check(b1.outputPulses == pulses0 + 1,
              "outputPulses 恰好 +1（按'一发'计，不是两拍算两次；实得 " +
                  std::to_string(b1.outputPulses - pulses0) + "）");
        check(b1.lastOutputIo == 1,
              "最近一次打的是位号 1（实得 " + std::to_string(b1.lastOutputIo) + "）");

        // 第二拍：延时到点必须复位回"不动作"
        sleepMs(200);
        BoardStatus b2;
        check(mc.queryStatus(b2, 1500), "复位后 getStatus 有回执");
        check(b2.lastOutputLevel == 1,
              "延时到点已复位成高电平/不动作（实得 " + std::to_string(b2.lastOutputLevel) + "）");
        check(b2.outputPulses == pulses0 + 1, "复位那一拍不再计入发数（仍是 +1）");

        // 延时为 0 也必须走第二拍，否则输出位停在动作态，下次没有边沿
        check(mc.sendExternalGpio(0, 2, 0), "delay=0 的命令也能发出去");
        sleepMs(120);
        BoardStatus b3;
        check(mc.queryStatus(b3, 1500), "delay=0 后 getStatus 有回执");
        check(b3.outputPulses == pulses0 + 2, "delay=0 也算一发");
        check(b3.lastOutputLevel == 1, "delay=0 也复位了（不会停在动作态）");

        // 负数延时归零（母工程 qMax(0, delay)），不能当异常吞掉不发
        check(mc.sendExternalGpio(0, 3, -5), "负延时被归零后仍可发送");
        sleepMs(120);
        BoardStatus b4;
        check(mc.queryStatus(b4, 1500), "负延时后 getStatus 有回执");
        check(b4.outputPulses == pulses0 + 3, "负延时也照样算一发");
        check(b4.lastOutputIo == 3, "位号 3 被真的打到了（实得 " +
                                        std::to_string(b4.lastOutputIo) + "）");
    }

    // ============ 用例 3：★ 急停能插队 ============
    std::printf("\n=== 用例3：★ 急停在积压结果前面被处理（与母工程的关键差别）===\n");
    mc.sendClearAlarm();
    mc.sendClearCounts();
    mc.setBoardDelayMs(5);   // 每次板卡调用 5ms —— 200 条结果就是 1 秒的积压
    sleepMs(150);

    // 清计数之后的执行基线：子进程的 applied 是**累计值**（从宿主启动起算，不随清计数归零），
    // 而 blowNg 会被清计数归零。拿它俩直接比就错了 —— 要先减掉基线。
    mc.queryStatus(st, 1500);
    const uint64_t baseApplied = mc.stats().childApplied;

    const int kBatch = 200;
    for (int i = 0; i < kBatch; ++i)
        mc.sendResultFlag(1000 + i, 2);   // 全 NG

    // 稍微等一下，让子进程确实处在"正在一条条吹"的状态里，
    // 否则积压还没形成，急停"插队"就没什么可插的了。
    sleepMs(30);

    const auto estopSentNs = std::chrono::steady_clock::now();
    check(mc.sendEstop(), "急停命令写进**控制通道**成功");
    sleepMs(600);

    check(mc.queryStatus(st, 1500), "急停后 getStatus 有回执");
    s = mc.stats();

    std::printf("  [INFO] 收到=%llu 已执行=%llu 已丢弃=%llu 处理急停时已执行=%llu\n",
                static_cast<unsigned long long>(s.childReceived),
                static_cast<unsigned long long>(s.childApplied),
                static_cast<unsigned long long>(s.childSkipped),
                static_cast<unsigned long long>(s.childEstopAt));

    check(s.childReceived >= static_cast<uint64_t>(kBatch * 3 / 4),
          "子进程收到了绝大部分结果（" + std::to_string(s.childReceived) + "/" +
              std::to_string(kBatch) + "）");
    // ★ 核心断言：急停被处理的那一刻，绝大多数结果还**没**执行。
    //   母工程那种单通道设计下这个数会等于积压总数（200）—— 急停排在队尾。
    check(s.childEstopAt <= 25,
          "★ 急停在积压结果前面被处理（处理时只执行了 " + std::to_string(s.childEstopAt) +
              " 条，<=25）");
    check(s.childApplied <= s.childEstopAt + 2,
          "急停之后没有新的结果被吹（执行总数 " + std::to_string(s.childApplied) +
              " ≈ 处理急停时的 " + std::to_string(s.childEstopAt) + "）");
    check(s.childSkipped >= static_cast<uint64_t>(kBatch / 2),
          "积压的结果被整批丢弃而不是继续吹（丢弃 " + std::to_string(s.childSkipped) + " 条）");
    check(s.childApplied + s.childSkipped == s.childReceived,
          "收条数 = 已执行 + 已丢弃（一条不多一条不少）");
    check(st.blowNg == s.childApplied - baseApplied,
          "板卡 NG 计数 = 清计数之后真的执行过的条数（" + std::to_string(st.blowNg) +
              "）—— 丢弃的确实一条都没吹");
    check(st.alarmed, "急停同时把报警立起来了");

    // ============ 用例 4：设置之后能读回来 ============
    std::printf("\n=== 用例4：速度/加速度/脉冲点位设置后能读回来 ===\n");
    mc.sendClearAlarm();
    mc.sendClearCounts();
    mc.setBoardDelayMs(0);
    sleepMs(120);

    check(mc.setSpeed(12000.0), "下发速度 12000 脉冲/秒");
    check(mc.setAccel(60000.0), "下发加速度 60000 脉冲/秒²");

    CameraPoint c1;
    c1.enabled    = true;
    c1.position   = 1500;
    c1.motionDir  = 0;
    c1.actionMode = 1;
    c1.actionIO   = 3;
    c1.delayMs    = 12.5;
    check(mc.setCameraPoint(1, c1), "下发相机1 的拍照脉冲点");

    // 相机 9 = 吹 OK 的 IO 位（母工程 a_move_car.cpp:1489-1496 走 MCF_Sorting_Set_Blow_OK_Net）
    CameraPoint c9;
    c9.enabled  = true;
    c9.position = 2500;
    c9.actionIO = 7;
    c9.delayMs  = 5.0;
    check(mc.setCameraPoint(9, c9), "下发相机9（吹 OK 位）的点位");

    sleepMs(250);
    check(mc.queryStatus(st, 1500), "设置后 getStatus 有回执");

    check(std::fabs(st.cmdSpeed - 12000.0) < 1.0,
          "速度读回来 = " + std::to_string(st.cmdSpeed));
    check(std::fabs(st.accel - 60000.0) < 1.0,
          "加速度读回来 = " + std::to_string(st.accel));
    check(st.points[0].enabled, "相机1 点位标记为启用");
    check(st.points[0].position == 1500,
          "相机1 脉冲点位读回来 = " + std::to_string(st.points[0].position));
    check(st.points[0].actionIO == 3 && st.points[0].actionMode == 1,
          "相机1 输出位号/动作读回来正确");
    check(std::fabs(st.points[0].delayMs - 12.5) < 0.01,
          "相机1 延时读回来 = " + std::to_string(st.points[0].delayMs));
    check(st.points[8].enabled && st.points[8].position == 2500 && st.points[8].actionIO == 7,
          "相机9（吹 OK 位）点位读回来正确");
    check(st.pointCount == 2, "启用的点位数 = 2（实得 " + std::to_string(st.pointCount) + "）");

    // ============ 用例 5：编码器推进 + 到点位触发 ============
    std::printf("\n=== 用例5：编码器随速度推进，到脉冲点位触发拍照 ===\n");
    check(mc.setServoEnable(0, true), "轴使能");
    check(mc.setSpeed(20000.0), "速度 20000 脉冲/秒");
    check(mc.setAccel(200000.0), "加速度 200000 脉冲/秒²");

    sleepMs(500);
    check(mc.queryStatus(st, 1500), "跑起来后 getStatus 有回执");

    check(st.servoEnabled, "使能状态读回来 = true");
    check(st.encoder > 1500,
          "★ 编码器随速度推进（0.5s 后位置 = " + std::to_string(st.encoder) + " > 1500）");
    check(st.cameraTrig[0] >= 1,
          "★ 到脉冲点位 1500 触发了拍照计数（" + std::to_string(st.cameraTrig[0]) + " 次）");
    check(st.moving, "轴在走");

    // 停轴 + 清计数
    check(mc.sendStop(), "停机命令下发成功");
    sleepMs(200);
    check(mc.queryStatus(st, 1500), "停机后 getStatus 有回执");
    check(!st.moving, "停机后轴不再走");

    check(mc.sendClearAlarm(), "清报警");
    check(mc.sendClearCounts(), "清计数");
    sleepMs(250);
    mc.queryStatus(st, 1500);
    check(st.blowOk == 0 && st.blowNg == 0 && st.cameraTrig[0] == 0,
          "清计数后各类计数归零");

    // ============ 用例 5b：档案里那几组参数（轴/IO/安全/槽位）设完能读回来 ============
    //
    // 这几组值是**现场工程实测值**（示例产品，轴 0），
    // 不是我随手编的数：轴参数、IO 点号错了，机器动作就是错的。
    // 所以测的是"下发的 == 读回的"，一个字段都不能漏。
    std::printf("\n=== 用例5b：轴参数 / IO 点号 / 安全开关 / 槽位数 设完能读回来 ===\n");
    {
        AxisParams ax;
        ax.axisIndex    = 0;
        ax.stationIndex = 0;
        ax.stopCurve    = 1;
        ax.posMode      = 1;
        ax.initSpeed    = 1000.0;
        ax.runSpeed     = 30000.0;      // 现场运行速度
        ax.accel        = 50000.0;      // 现场加速度
        ax.jerk         = 500000.0;     // 现场加加速度
        ax.endSpeed     = 500000.0;     // 现场结束速度
        ax.motionDir    = 1;
        ax.maxSizePos   = 10000000;     // 现场物料最大尺寸
        ax.minSizePos   = 20;           // 现场物料最小尺寸
        ax.minDistPos   = 50;           // 现场物料间最小间距
        ax.minTimeGapMs = 1;            // 现场物料间最小时间间隔
        ax.inputFilter  = 1;            // 现场输入口 0 过滤
        check(mc.setAxisParams(ax), "下发 15 项轴参数（整组，带 req 回执）");

        IoMap io;
        io.danbu = 5; io.fuwei = 5; io.jiting = 4; io.lailiaoganying = 0;
        io.qidong = 1; io.tingzhi = 3;
        io.chuliao = 12; io.hongdeng = 15; io.huangdeng = 14;
        io.jinliao = 11; io.lvdeng = 13; io.zhendongpan = 10;
        check(mc.setIoMap(io), "下发 12 个 IO 点号（6 输入 + 6 输出）");

        MotionSafety sf;
        sf.idleAlarm          = true;
        sf.idleAlarmMinutes   = 3;
        sf.stopOnPcDisconnect = true;
        sf.pcDisconnectMs     = 500;
        sf.stopOnNoMaterial   = true;
        sf.noMaterialSec      = 120;
        check(mc.setSafety(sf), "下发 3 组安全开关");

        check(mc.setBoardCameraSlots(kMaxCameraSlots), "下发板卡槽位数");

        sleepMs(300);
        BoardStatus rs;
        check(mc.queryStatus(rs, 1500), "设置后 getStatus 有回执");

        // ---- 轴参数逐项对 ----
        check(rs.axis.axisIndex == 0 && rs.axis.stationIndex == 0, "轴号/站号读回一致");
        check(rs.axis.stopCurve == 1 && rs.axis.posMode == 1, "停止曲线/位置模式读回一致");
        check(std::fabs(rs.axis.runSpeed - 30000.0) < 0.5,
              "运行速度读回 = " + std::to_string(rs.axis.runSpeed) + "（现场 30000）");
        check(std::fabs(rs.axis.accel - 50000.0) < 0.5,
              "加速度读回 = " + std::to_string(rs.axis.accel) + "（现场 50000）");
        check(std::fabs(rs.axis.jerk - 500000.0) < 0.5,
              "★ 加加速度读回 = " + std::to_string(rs.axis.jerk) + "（现场 500000）");
        check(std::fabs(rs.axis.endSpeed - 500000.0) < 0.5,
              "结束速度读回 = " + std::to_string(rs.axis.endSpeed) + "（现场 500000）");
        check(std::fabs(rs.axis.initSpeed - 1000.0) < 0.5, "初始速度读回一致");
        check(rs.axis.motionDir == 1, "转动方向读回一致");
        check(rs.axis.maxSizePos == 10000000, "物料最大尺寸读回 = 10000000");
        check(rs.axis.minSizePos == 20, "物料最小尺寸读回 = 20");
        check(rs.axis.minDistPos == 50, "物料间最小间距读回 = 50");
        check(rs.axis.minTimeGapMs == 1, "物料间最小时间间隔读回 = 1ms");
        check(rs.axis.inputFilter == 1, "输入口过滤读回 = 1");

        // ---- IO 点号逐项对 ----
        check(rs.io.danbu == 5 && rs.io.fuwei == 5 && rs.io.jiting == 4,
              "输入点号 单步/复位/急停 读回一致（5/5/4）");
        check(rs.io.lailiaoganying == 0 && rs.io.qidong == 1 &&
                  rs.io.tingzhi == 3,
              "输入点号 来料/启动/停止 读回一致（0/1/3）");
        check(rs.io.chuliao == 12 && rs.io.hongdeng == 15 && rs.io.huangdeng == 14,
              "输出点号 出料/红灯/黄灯 读回一致（12/15/14）");
        check(rs.io.jinliao == 11 && rs.io.lvdeng == 13 && rs.io.zhendongpan == 10,
              "输出点号 进料/绿灯/振动盘 读回一致（11/13/10）");

        // ---- 安全开关 ----
        check(rs.safety.idleAlarm && rs.safety.idleAlarmMinutes == 3,
              "不操作报警 读回一致");
        check(rs.safety.stopOnPcDisconnect && rs.safety.pcDisconnectMs == 500,
              "断连停机 读回一致");
        check(rs.safety.stopOnNoMaterial && rs.safety.noMaterialSec == 120,
              "无物料停机 读回一致");

        check(rs.boardCameraSlots == kMaxCameraSlots,
              "板卡槽位数读回 = " + std::to_string(rs.boardCameraSlots));
    }

    // ============ 用例 7：生产路径 —— 宿主就是主程序 EXE 本身 ============
    //
    // 宿主不是"另一个专门的 exe"，而是**同一个 imgui_yj.exe** 加 --motion-host
    // （母工程 a_move_car_process_proxy.cpp:93 起的也是 applicationFilePath()）。
    // 好处：分发时只有一个文件，不担心子进程 exe 被漏拷、版本被搞混。
    // ★ 宿主**没有窗口**了（用户 2026-09-12），所以这条只验"起得来、能握手、能操作"。
    std::printf("\n=== 用例7：宿主 = 主程序 EXE 本身（生产路径）===\n");
    {
        const std::wstring exe = appExePath();
        if (exe.empty())
        {
            std::printf("  [SKIP] 同目录下没有 imgui_yj.exe（本测试大概不是从 build\\Release 跑的）\n");
        }
        else
        {
            MotionClient mc2;
            MotionClient::Config cfg;
            cfg.spawnChild = true;
            cfg.hostExe    = exe;
            mc2.setConfig(cfg);

            check(mc2.ensureConnected(), "生产宿主（imgui_yj.exe）起得来并握手");
            if (mc2.connected())
            {
                mc2.start();
                BoardStatus s2;
                check(mc2.queryStatus(s2, 2000), "生产宿主能回状态");

                mc2.sendOpen();
                sleepMs(200);
                mc2.sendEstop();
                sleepMs(400);
                BoardStatus s3;
                check(mc2.queryStatus(s3, 2000), "急停后仍能读状态");
                check(s3.alarmed, "生产路径下急停生效（报警立起）");

                mc2.disconnect();
                check(!mc2.connected(), "生产宿主已关闭");
            }
        }
    }

    const auto beforeReset = mc.stats();
    mc.resetCommStats();
    const auto afterReset = mc.stats();
    check(afterReset.childAppliedSinceClear == 0 && afterReset.childApplied == beforeReset.childApplied,
          "软件清计数只重置吹气显示，保留子进程原始累计");

    // ============ 收尾 ============
    std::printf("\n=== 收尾：关子进程 ===\n");
    mc.stop();                        // 只停发送线程，子进程还活着
    check(mc.connected(), "stop() 不停子进程（与母工程一致：子进程活到 disconnect）");
    mc.disconnect();
    check(!mc.connected(), "disconnect() 之后与子进程断开");

    std::printf("\n结果：PASS=%d FAIL=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
