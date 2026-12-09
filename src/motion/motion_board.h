#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace yj {

// ============================ 板卡常量 ============================
// 抄母工程用的 MCDLL_Define.h（move_control_70800/20241211/80800/MCDLL_Define.h:119-122）。
// 数值必须一致：第二期换成真 MCF_* 调用时，输出逻辑反相就是撞机。
inline constexpr unsigned short kBitOutputClose = 0;   // 低电平（继电器闭合）
inline constexpr unsigned short kBitOutputOpen  = 1;   // 高电平（继电器断开）
inline constexpr unsigned short kStation0       = 0;

// 轴数。母工程 `io_code_index.h:52` 就是 `#define AXIS_COUNT_G 1` —— **现场只有一个轴**
// （转盘那一个）。清编码器 / 清报警要按它循环；写死成 4 会去动不存在的轴，
// 板卡会回 ERR_Axis_Number(-16)。
inline constexpr unsigned short kAxisCount = 1;

// 槽位数。**以现场档案为准 = 20**：`motion_control_archive.csv` 的 device 段
// 就是 0..19 二十条，`a_move_car.ui` 的表格也是 20 列。
// 划分（与 .ui 表头、档案槽位一一对应）：
//   0..7   = 相机位（最多 8 个相机）
//   8      = OK（吹料口1）
//   9      = NG（吹料口2）
//   10..19 = 吹料口 3..12
// （母工程 a_move_car.cpp:1505-1572 那段 11~20 在 #if 0 里是死代码，
//   但档案格式里 20 个槽位是实打实存的，所以这里按 20 来。）
inline constexpr int kMaxCameraSlots = 20;

// 输出位号个数（DO0 ~ DO(kOutputIoCount-1)）。
// 出处：母工程 `amcOutputIoCount()`（a_move_car.cpp:413）——
//     return amcUseOldMode(ui) ? 16 : 23;
// 新版**没有"旧模式"**（`checkBox_old` 是母工程的历史包袱，见
// `docs/运控页功能对照_a_move_car_ui.md` 里 ✗ 那张表），所以取 **23**。
// 用途：拍照脉冲表的「输出位号」下拉（母工程 a_move_car.cpp:618-626 就是这么铺的：
//   先 DO0..DO(n-1)，最后再 addItem("无")）—— 所以下拉里「无」的序号 == kOutputIoCount。
inline constexpr int kOutputIoCount = 23;

// 「输出 / 输入测试」那一节画几路（DO0..DO15 + Input0..Input15）。
// 出处：母工程 `kAmcSignalIoCount = 16`（a_move_car.cpp:418）—— 它决定
//   16 个输出复选框（:1775-1782）、16 个输入灯（:1750-1768）和输入刷新函数
//   `refresh_io_input_panel` 的容量。用户 2026-09-13 选定跟它一致。
// ⚠ 与 `kOutputIoCount`（=23，拍照脉冲表「输出位号」下拉用）**不是同一个数**，
//   母工程自己也是两个常量，别合并。
inline constexpr int kOutputIoTestCount = 16;

// ==================== 一台相机的拍照脉冲点 ====================
// 字段与母工程 a_move_car.cpp:1413 SetCameraFunction() 从 tableWidget 取的那几项一一对应：
//     x.shebei_weizhi    -> position    脉冲点位（用户点名的"脉冲点位"）
//     x.yundong_fangxia  -> motionDir   运动方向
//     x.shuchu_dongzuo   -> actionMode  输出动作（**表里的原始值**）。
//        ⚠ 下发给板卡时要 **+1**（母工程 a_move_car.cpp:1456 `x.shuchu_dongzuo + 1`），
//          这个变换在真板卡实现里做；读回给的仍是原始值，免得每读一次漂一次。
//     x.shuchu_weihao    -> actionIO    输出位号
//     x.yanshi           -> delayMs     延时（母工程只对 i<8 的列取延时，见 1461-1464）
struct CameraPoint {
    bool           enabled    = false;
    long           position   = 1000;
    unsigned short motionDir  = 0;
    // 输出动作：**默认 17**（用户 2026-09-13 指定「默认 18」）。
    // ⚠ 17 不是笔误：母工程那张表的下拉项是从「1:IO断路输出」开始编号的，
    //   所以**显示成「18:输出20ms脉冲」的那一项，存进去的 index 就是 17**。
    //   与下拉列表的 index 同源（见 motion_page.cpp 的 kActionModeNames）。
    unsigned short actionMode = 17;
    unsigned short actionIO   = 0;
    // 延时（ms）。**默认 1**（用户 2026-09-13 定）。
    // 母工程那张表的「延时」初值是 0（a_move_car.cpp:665），新版按用户要求取 1。
    double         delayMs    = 1.0;
    // 触发个数：在这个点位触发几次。**默认 0**（用户 2026-09-13 定，
    // 与母工程 `chufa_geshu` 的初值一致 —— 见 a_move_car.cpp:668-669）。
    // ⚠ 母工程里这个字段是**死字段**（只赋 0、没有任何地方读它），
    //   所以目前**不下发给板卡**，只作为配置存着。将来真要用得先确认板卡侧怎么支持。
    unsigned short triggerCount = 0;
};

// ==================== ★ 轴参数（对应档案 axis 段 15 项）====================
// 字段名与 `motion_control_archive.csv` 的 key 一一对应，见
// docs/运控参数档案_motion_control_archive格式.md。
// 现场实际值（示例产品 工程，轴 0）：
//   运行速度 30000 / 加速度 50000 / 加加速度 500000 / 结束速度 500000
//   物料最大 10000000 / 最小 20 / 间距 50 / 时间间隔 1ms / 输入过滤 1
struct AxisParams {
    int    axisIndex    = 0;    // axis_index
    int    stationIndex = 0;    // zhanhao_index  站号(板卡序号)
    int    stopCurve    = 0;    // m_tingzhi_quxian  0=T型 1=S型
    int    posMode      = 0;    // weizhi_mode  0=绝对 1=相对
    double initSpeed    = 0.0;  // chushi_sudu    初始化速度
    double runSpeed     = 20000.0;  // yunxing_sud  运行速度（脉冲/秒）
    double accel        = 100000.0; // jia_sudu     加速度
    double jerk         = 500000.0; // jiajia_sudu  加加速度
    double endSpeed     = 0.0;  // jiesu_sudu     结束速度
    int    motionDir    = 0;    // zhuandongfangxia 转动方向
    long   maxSizePos   = 0;    // MaxSizePosition      物料最大尺寸（脉冲）
    long   minSizePos   = 0;    // MinSizePosition      物料最小尺寸（脉冲）
    long   minDistPos   = 0;    // Min_DistancePosition 物料间最小间距（脉冲）
    int    minTimeGapMs = 0;    // Min_Time_Interval    物料间最小时间间隔（ms）
    int    inputFilter  = 0;    // IN_IO_0_guolv        输入口 0 的传感器过滤
};

// ==================== ★ IO 点号映射（对应档案 model/io_input|io_output）===
// 现场值是固定的那几个（见 test_archive 的断言），但**不同机器会不一样**，
// 所以是可设的，不是常量。
struct IoMap {
    // io_input
    int danbu           = 5;    // 单步
    int fuwei           = 5;    // 复位
    int jiting          = 4;    // 急停
    int lailiaoganying  = 0;    // 来料感应
    int qidong          = 1;    // 启动
    int tingzhi         = 3;    // 停止
    // ⚠ 这里原来还有一项 `yanshitingzhi = 15;  // 延时停止` —— **已删除**
    //   （2026-09-15）。它不是输入点号：母工程 `a_move_car.cpp:942` 里
    //   `io_input["yanshitingzhi"]` 存的是**「延时停机秒数」**（绑定
    //   `lineEdit_out_yancchangchangjimiao`）。我们移植时看成了"第 7 个输入点号"，
    //   于是界面上凭空多出一个「延时停止」，跟真正的秒数并存、名字只差一个字，
    //   把用户坑了好几轮（改了没用，而且哪边都不报错）。
    //   代码里它 0 处被引用（只经协议往返 + status 回读），删了不影响任何功能。
    //   **延时停机秒数是 `Runtime::motionStopDelaySec_`（存 `io.stopdelaysec`）。**
    // io_output
    int chuliao         = 12;   // 出料
    int hongdeng        = 15;   // 红灯
    int huangdeng       = 14;   // 黄灯
    int jinliao         = 11;   // 进料
    int lvdeng          = 13;   // 绿灯
    int zhendongpan     = 10;   // 振动盘
    // 下面两个**不在档案 CSV 里**（母工程存的是 .ui 控件，没进 motion_control_archive），
    // 母工程 .ui 的默认值都是 10 —— 也就是和振动盘同一个位。现场确认过就是 10，
    // 但**要能改**（用户 2026-09-12：「这些都是可以设置的」），所以在运控页可编辑。
    int zhizhen         = 10;   // 直振
    int chuliaokouliux  = 10;   // 流水线出料口

    // ★★ 急停触发方式（**高/低电平由设备接线决定**，不同机器不一样）。
    //   取值照官方 demo「20 IO复用」的 IDC_EMG_Mode_COMBO 五项
    //   （`DEMO_VS2010_X32_VC/20 IO复用/MotionSample/MotionSampleDlg.cpp:137-143`）：
    //       0:不使用紧急停止功能 / 1:低电平立即停 / 2:低电平减速停
    //                              / 3:高电平立即停 / 4:高电平减速停
    //   默认 **1（低电平立即停）** —— 现场接线是低有效，母工程
    //   a_move_car.cpp:2358 硬编码的也是 EMG_Trigger_Low_IMD。
    //   用户 2026-09-14：「急停要增加一个 是 高电平急停 和 是 低电平，
    //   这不同的设备接线可能不一样」。
    //   ⚠ 这一个值同时决定**两件事**，必须一起改（见 motion_host 的两处）：
    //     ① 注册给板卡的模式位（硬件级急停）
    //     ② 软件监听线程判"有信号"用的是低还是高
    int emgMode = 1;
};

// ==================== ★ 安全/监控开关（对应档案 ui 段那几条）====================
struct MotionSafety {
    bool idleAlarm          = false;  // checkBox_bucaozuobaojing   启动几分钟不操作报警
    int  idleAlarmMinutes   = 1;      // lineEdit_gaolvshijian
    bool stopOnPcDisconnect = false;  // checkBox_duoshao_ms_stop_pc 和板卡不连接就停止
    int  pcDisconnectMs     = 500;    // lineEdit_duoshao_ms_stop_pc
    bool stopOnNoMaterial   = false;  // checkBox_if_warm_no_obj     无物料停机
    int  noMaterialSec      = 120;    // lineEdit_second_warm

    // ★★★ 2026-09-22 新增（用户要的第 4 条看护）：
    //   「光纤感应数**在涨**、而**总吹料**（OK + NG）**不涨**，持续 N 秒 → 停机」。
    //   现场含义：料一颗颗过去了（光纤在数），但一个都没被吹走 ——
    //   吹气链路（气阀/DOUT/结果通道）坏了，或者工位结果没给到板卡。
    //   这时候**再转下去只是继续往下游堆废品**，必须停。
    //   ★ 只在"光纤**又**涨了一颗"的那一拍判超时（见 motion_host 的说明）：
    //     光纤不再涨 = 没有新料了，那是"无物料"那条看护的事，不该由这条报。
    bool stopOnBlowStuck    = false;
    int  blowStuckSec       = 200;    // ★ 默认 200 秒（用户指定）

    // ★★★ 2026-10-20 新增（用户要求）：
    //   「这种情况的停机，**完毕多少秒再自动启动**，旁边输入框，默认 2 秒。
    //     因为停机是有延时的，**一定要等延时完毕了、停了，才能启动**。
    //     而且启动也是**调用正常的启动按钮**。」
    //
    //   ⇒ `stopOnBlowStuckAutoRestart` 勾上才启用；**只有「吹料看护自停」这一种**
    //     停机会被自动重启，急停/硬件停止/人按停止/无物料**一律不动**。
    //   ⇒ `blowStuckAutoRestartSec` 从**停机真完毕**那一刻开始计（不是从停机那一刻），
    //     判定见 `Runtime::pollMotionEvents()` 里那三条（延时倒计时=0 + 轴速=0 + 视觉收尾完）。
    //   ★ 只显示、不报警、不停机；次数上限**故意不设**（用户 2026-10-20 明确：
    //     "又不是经常出现"，偶发故障只会重启一次）。
    bool stopOnBlowStuckAutoRestart = false;
    int  blowStuckAutoRestartSec    = 2;

    // ★★★ 2026-10-20 新增（用户第 5 条看护）：**欠账超限就停机**
    //
    //   用户原话：「光纤感应增加很多，但吹气那边**偶尔一颗**，也是异常情况，怎么监控？」
    //
    //   ⇒ 欠账 = (光纤涨了几颗) − (总吹料涨了几次)。每颗料都该吹一次，
    //     "欠账只涨不落"就是异常；`BlowStuckDetector`（按时间判）抓不到这种，
    //     因为它吹一颗就把窗口重开了。
    //   ⇒ **停机动作与「光纤涨而吹料不涨就停机」完全同一份**，红灯/自动重启也都照那一套。
    //   ⇒ 欠账还清（≤0）就自动归零（B 方案），恢复后不背旧账。
    //   ★ 计算用的是**相对基线的增量**（都要减掉开始那一刻的值），
    //     所以"光纤感应 → 吹气口 之间压着多少颗料"这个常驻偏置不会算进欠账里。
    bool stopOnBlowShortfall  = false;
    int  blowShortfallPieces  = 100;   // ★ 默认 100 颗（用户 2026-10-20 指定）
};

// ============================ 板卡状态 ============================
// 父进程 getStatus 能读回来的那份快照。
struct BoardStatus {
    bool opened       = false;
    bool servoEnabled = false;
    bool alarmed      = false;
    bool moving       = false;

    // ★★★ **硬件按钮事件计数**（子进程按一下 +1，父进程比对变化后做动作）。
    //
    //   用户 2026-09-15：「我按硬件**开始**按钮就是**要启动的**，为什么还要按一次界面上开始？
    //   这两个按钮是**同步的**，有个**状态联动**的问题吧」—— 他说得对。
    //
    //   原来硬件按钮的事件**只活在子进程里**，父进程完全不知道：
    //     · 硬件「启动」→ 只有板卡 jog（**视觉链路没起、拍照配置没重下**）
    //       → 现场表现：转盘转、**黑屏、不识别**
    //     · 硬件「停止」/ 急停 → 父进程也不知道 → **界面还显示"在跑"**
    //
    //   现在：子进程只**记账**，父进程每拍比对，变了就走**和界面按钮完全同一条路**
    //   （`Runtime::startRun()/stopRun()`）。
    //
    //   ⚠ 为什么用**计数**而不是"电平/布尔"：硬件按钮是**电平**信号，
    //     按住不放会一直是高 —— 用布尔的话会被反复触发（或者按住期间一直触发）。
    //     计数 = **边沿一次 +1**，语义最准（子进程的 `InputLatch` 已经做了按下沿判定）。
    unsigned int evStart = 0;    // 硬件「启动」按了几次
    unsigned int evStop  = 0;    // 硬件「停止」按了几次
    unsigned int evEstop = 0;    // 硬件「急停」按了几次

    // ★★ 2026-09-22：**安全看护自己停了几次**（同样是边沿计数，理由同上面那三个）。
    //
    //   为什么不能只靠 `evStop`：看护自停和"人按停止"都会让 `evStop` +1，
    //   上位机分不清两者 —— 而"看护自己停"必须让操作员看到**原因**
    //   （界面报警列表里那一条就是靠这个计数触发，见 Runtime::pollMotionEvents）。
    //   ⚠ 只给「吹料看护」用：无物料停机是**正常生产事件**（料走完了），
    //     给它也亮一条报警只会天天响红灯；那条保持"只亮板卡红灯"的老行为。
    unsigned int evSelfStopBlow = 0;   // 吹料看护（光纤涨而总吹料不涨）自停次数
    // ★ 2026-10-20：自停**原因**回带（父进程靠它挑报警文案）
    //   0 = 无 / 1 = 连续 N 秒光纤在涨而总吹料没涨 / 2 = 欠账超限
    unsigned int       selfStopReason = 0;
    // 该次自停的**欠账颗数**（判据①时恒 0）
    unsigned long long selfStopValue  = 0;

    // ★★ 「停止」已经下达、但**轴还在转**时，离真正停轴还剩多少毫秒（0 = 没有在停机）。
    //   为什么必须有这个：停机是**延时**的（断进料 → 等在途料走完 → 才关筛选/停轴，
    //   默认 15 秒）。这段时间里**机器照转、界面上却什么都不说** ——
    //   操作员会以为"停不下来"（2026-09-13 用户原话：「停止不了运作，很恐怖」）。
    //   把这个数报到界面上，倒计时看得见，就不会再有人以为按了没反应。
    long long stopInMs = 0;

    // 卡型号 / 站号。★ 这两个是**打开板卡时板卡回填的实际值**，不是界面上填的请求值 ——
    //   母工程 `MCF_Open_Net(数量, &站号, &卡型号)` 就是这么把实际型号写回来的
    //   （a_move_car.cpp:2178-2182：先把 `lineEdit_banka_leixing` 填进 Station_Type[0]
    //    当输入，Open 之后再读它）。卡没开时保持 0 = "还不知道"，不要猜成 2。
    unsigned short stationType   = 0;
    unsigned short stationNumber = 0;

    long   encoder  = 0;      // 编码器位置（脉冲）—— 用户点名的三项之一
    long   position = 0;      // 命令位置
    bool   encoderValid = false; // 编码器状态读回成功
    double cmdSpeed = 0;      // 设定速度（脉冲/秒）
    double curSpeed = 0;      // 当前速度（脉冲/秒，受加速度限制爬升）
    double accel    = 0;      // 设定加速度（脉冲/秒²）

    // 光纤感应数 —— 用户 2026-09-13：「经过件数，要改成**光纤感应数**」。
    // 对应母工程 LCD「光纤触发信号」（`a_move_car.ui:44-48` → `lcdNumber_jisuo`，
    // 数据源 `MCF_Sorting_Get_Piece_State_Net` 的 `Piece_Find`，a_move_car.cpp:2106）。
    unsigned long piecesCrossed = 0;
    // 跳过的信号数 —— 母工程 LCD「跳过的信号」（`a_move_car.ui:106-110` → `lcdNumber_tiaoguo`，
    // 数据源 `MCF_Sorting_Get_Piece_Pass_Net`，a_move_car.cpp:2119）。
    // ⚠ 与 `missed`（停机丢弃）**不是一回事**：那个是"料被丢了没吹成"，这个是板卡判"跳过"。
    unsigned long piecePass   = 0;
    unsigned long cameraTrig[kMaxCameraSlots] = {};         // 每台相机的拍照触发计数
    unsigned long blowOk     = 0;
    unsigned long blowNg     = 0;
    unsigned long blowCustom = 0;
    unsigned long blownPieces = 0;                          // 真的到了吹气口并动作的颗数
    unsigned long missed     = 0;                           // 停机丢弃、没吹成的颗数
    // ★★ 2026-09-21（吹气模式 A/B）：板卡按"每台相机结果"自动综合出来的统计（模式1 用）
    //    手册 3.6.2：Get_Blow_Result_OK/NG/**Miss**_Net。
    unsigned long blowResultOk   = 0;   // 综合为 OK 的颗数
    unsigned long blowResultNg   = 0;   // 综合为 NG 的颗数
    unsigned long blowResultMiss = 0;   // **缺结果**（某台没在设定时间内给结果）的颗数
    // ★ 2026-09-21：**"吹气未到位"**——手册 `MCF_Sorting_Get_Blow_Check_Lose_Number_Net`
    //   ＝"获取**设置检查的气阀**前**未检测到的物件**的计数"。
    //   这才是真卡上"该吹没吹成"的权威计数（`blownPieces/missed` 那两个是**仿真卡专有**，
    //   真卡上恒为 0 —— 对账行里不再拿它们当结论）。
    //   ⚠ 要让它有数，得先用 `Set_Blow_OK/NG_Net` 把对应气阀的"检查"打开（Blow_*_Check=1，
    //     见手册 §3.3 / 编程手册 32 页参数表）；没开就是 0（**不猜**）。
    unsigned long blowCheckLose  = 0;
    // ★ 2026-09-21：宿主当前生效的**吹气模式**（0=A 用户综合 / 1=B 板卡自动综合），
    //   以及"相机结果通道"的收到/应用条数 —— 这三项由**宿主**回带（不是板卡读的），
    //   对账那一行靠它们区分"我们没上报"和"板卡没综合"。
    unsigned short    blowMode           = 0;
    unsigned long long camVerdictRecv    = 0;
    unsigned long long camVerdictApplied = 0;
    // ★★ 2026-09-21 吹气模式 A 的**件号同步自校验**（都由宿主回带，板卡读不出来）：
    //   pieceSyncSamples ＝ 登记次数；pieceSyncMismatch ＝ **不一致次数（必须 0）**；
    //   pieceSyncFallback＝走外推的次数；boardPiece ＝ 板卡最近认到的件号；
    //   pieceHoldWarned  ＝ "还没回读到板卡件号就先发吹气"的次数；
    //   camHandleMaxMs   ＝ 板卡实测"图像处理时间"最大值（给「结果延时计数」定值用）。
    unsigned long long pieceSyncSamples  = 0;
    unsigned long long pieceSyncMismatch = 0;
    unsigned long long pieceSyncFallback = 0;
    unsigned long long pieceHoldWarned   = 0;
    // ★★ 2026-10-19：模式A 下**查不到板卡件号 ⇒ 这一颗没发吹气指令**的次数。
    //   与上面那个的区别：上面是"以前会猜一个号硬吹"（会吹错位置），现在是**不吹**。
    //   正常必须是 0；非 0 ⇒ 件号回读 /「相机结果延时计数」那条路有问题。
    unsigned long long blowSkipped       = 0;
    unsigned long      boardPiece        = 0;
    // 宿主处理同一次归总时记录的成对快照，不能与上面的“最新件号”混比。
    uint64_t aggregateSequence = 0;
    uint64_t aggregateBoardPiece = 0;
    uint64_t aggregatePairSamples = 0;
    uint64_t aggregatePairMismatches = 0;
    uint64_t aggregatePairEpoch = 0;
    bool aggregatePieceValid = false;
    unsigned long      camHandleMaxMs    = 0;
    // ★★ 2026-09-23：`camHandleMaxMs` 的**有效性与样本数**。
    //
    //   为什么必须分开报：现场 `[对账]` 里这个值出现了 **2147436373 ms**（≈24 天），
    //   用户问"是不是控制卡的数溢出了、而且它一直涨"。
    //   代码里它是**本次运行的最大值锁存**（只在「开始」清零），所以
    //   **一个坏样本就把这个数永久顶住**，看起来就是"一直增加/一直很大"。
    //   那个坏样本来自板卡的 `Get_Camera_Handle_Time_Net`（件号/时序不对时它回的就是无效值），
    //   而「结果延时」那个寄存器的**合法范围是 0~655 ms**（手册 104.3）——
    //   超范围的值根本不能拿去填。
    //   ⇒ 有效样本（1..655ms）进 `camHandleMaxMs`；超范围单独计数并留原始最大值，
    //     对账行里三个数一起报，一眼能看出"是坏样本顶住了"还是"真的就是这么慢"。
    // ★ 必须是 `static`：非 static 的 constexpr 数据成员 = const 成员，
    //   而 const 成员会让**隐式拷贝赋值被 delete** —— BoardStatus 到处在赋值
    //   （`snap_ = BoardStatus{}` / `BoardStatus s = board_->status()`），
    //   漏了 static 就是一片 C2280。2026-09-23 踩过。
    static constexpr unsigned long kCamHandleTimeMaxMs = 655;   // 手册 104.3 的区间上限
    unsigned long long    camHandleValid   = 0;   // 有效样本数
    unsigned long long    camHandleBad     = 0;   // 超范围（无效）样本数
    unsigned long         camHandleRawMax  = 0;   // 含无效样本的原始最大值

    // ---- 外部输出位（母工程 external_gpio / MCF_Set_Output_Bit_Net）----
    // 相机的硬触发线就接在这些输出位上（现场 DOUT0~3），所以"打了几发"必须能看见 ——
    // 点了按钮却不知道板卡到底动没动，真机排查会卡死在这一步。
    unsigned long  outputPulses    = 0;   // 累计"打一次"的发数（按 Close 拍计）
    unsigned short lastOutputIo    = 0;   // 最近一次的位号
    unsigned short lastOutputLevel = 1;   // 该位当前电平（1 = 高/不动作，0 = 低/动作）

    // ---- ★ 输入口（16 路输入状态灯）----
    // 位图：bit i = 输入口 i。**一次读回全部**（MCF_Get_Input_Net 给两个字：
    // [Input31,Input0] 和 [Input48,Input32]），不逐位轮询 —— 逐位是 16 次板卡调用。
    // ⚠ 电平语义：SDK 返回的是**引脚原始电平**（1=高、0=低）。
    //   母工程展示时把它翻成了"低电平=1"（a_move_car.cpp:1813
    //   `states[i] = (inputState == 0) ? 1 : 0;`）—— 那是它的界面口径，
    //   新版**存原始值**，怎么显示由界面决定（见 motion_page 的输入灯）。
    unsigned long  inputLo = 0;   // Input0..Input31
    unsigned long  inputHi = 0;   // Input32..Input63

    int         pointCount = 0;
    CameraPoint points[kMaxCameraSlots] = {};

    // ---- ★ 档案里那几组参数（现场工程实测值见 test_archive）----
    int        boardCameraSlots = kMaxCameraSlots;  // model/base/xiangjishu 板卡槽位数
    AxisParams axis;                                 // 轴 0（现场只用轴 0）
    IoMap      io;                                   // IO 点号映射
    MotionSafety safety;                             // 安全/监控开关

    // ---- 宿主进程的心跳（由 MotionHost 回带，不是板卡的属性）----
    // 心跳只能证明主程序**进程**还活着；帧号停住才是"界面卡死"的证据。
    // 两者分开报，是为了能一眼分清"主程序没了"和"主程序还在但界面死了"。
    unsigned long long hostUpMs = 0;   // 宿主已运行多久
    unsigned long long hbCount  = 0;
    unsigned long long uiSeq    = 0;
    // 注：原来这里还有 hasWindow / winVisible / winFailStep / winFailErr / hostPid /
    // hostWinMs / uiMode / uiModeNote 一组"宿主应急窗口"字段，随窗口一起删了
    // （用户 2026-09-12：「运控应急窗口要删除，不要这个东西」）。
};

// ---- 输出位电平：★ **以板卡 SDK 为准**，不要自己发明 ----
//
// 出处：`move_control_70800/20241211/80800/MCDLL_Define.h:119-120`
//     #define Bit_Output_Close  0   // 低电平（继电器闭合 = 硬件动作）
//     #define Bit_Output_Open   1   // 高电平（继电器断开 = 硬件不动作）
//
// 这里放一份具名常量，唯一目的是**别让上层写裸 0/1** —— 那种代码过两周就没人
// 记得哪个是动作了。真板卡实现（McfMotionBoard）里应当**直接用 SDK 的宏**
//   Bit_Output_Close / Bit_Output_Open，
// 不要再从这里转一手，免得 SDK 改了版本而这里悄悄对不上。
// ⚠ **别说成"开/关"** —— 板卡 SDK 自己的词是 Close / Open，
//   而中文的"开"既可指"断开电路"又可指"启动"，极易搞反（用户 2026-09-12 专门提醒过）。
//   SDK 原话（MCDLL_Define.h）：
//       #define Bit_Output_Close  0   // 低电平(输出闭合, 硬件动作)
//       #define Bit_Output_Open   1   // 高电平(输出断开, 硬件不动作)
inline constexpr unsigned short kOutputAction = 0;   // = Bit_Output_Close（闭合/导通/动作）
inline constexpr unsigned short kOutputIdle   = 1;   // = Bit_Output_Open （高/不动作）

// 急停触发方式（MCDLL_Define.h:200-204）。现场是**低电平触发立即停**，
// 母工程 a_move_car.cpp:2358 传的就是 EMG_Trigger_Low_IMD = 1。
// 取值与官方 demo「20 IO复用」的下拉一一对应，界面直接用它当 index。
inline constexpr int kEmgOff      = 0;   // 不使用紧急停止功能
inline constexpr int kEmgLowImd   = 1;   // 低电平触发紧急停止（立即停）
inline constexpr int kEmgLowDec   = 2;   // 低电平触发紧急停止（减速停）
inline constexpr int kEmgHighImd  = 3;   // 高电平触发紧急停止（立即停）
inline constexpr int kEmgHighDec  = 4;   // 高电平触发紧急停止（减速停）

// ============================ 板卡接口 ============================
// ★ 第二期换真板卡的落点：新写一个 McfMotionBoard 实现同一个接口，
//   函数体内直接调 MCF_Sorting_* / MCF_Set_* （签名见
//   move_control_70800/20241211/80800/MCDLL_NET_SORTING.h），
//   工厂 createMotionBoard() 里按 MCDLL_NET.dll 能不能加载来切。
//   上层（motion_host）一行都不用改。
class IMotionBoard {
public:
    virtual ~IMotionBoard() = default;

    // ---- 生命周期（母工程 on_ps_open_car_clicked:2182 / on_ps_close_car_clicked:3109）----
    virtual short open(unsigned short* stationType, unsigned short* stationNumber) = 0;
    virtual short close() = 0;

    // ---- 使能 / 运动 ----
    // 使能：母工程 on_pb_shineng_kai_clicked:3169  MCF_Set_Servo_Enable_Net(i, 0, bankahao)
    //       （0 = Close 闭合 = 使能有效；1 = Open 断开。母工程就是这么传的，照抄）
    virtual short setServoEnable(unsigned short axis, unsigned short logic) = 0;
    // 速度 + 加速度：母工程 on_pushButton_kaiqishaixuan_clicked:2664 MCF_JOG_Net(axis, dMaxV, dMaxA, station)
    virtual short jog(unsigned short axis, double dMaxV, double dMaxA) = 0;
    // 加速度（停机曲线）：母工程 on_Stop1_clicked:3211 MCF_Set_Axis_Stop_Profile_Net(axis, dMaxA, dJerk, profile, station)
    virtual short setAxisStopProfile(unsigned short axis, double dMaxA, double dJerk,
                                     unsigned short profile) = 0;
    // 急停：母工程 on_Stop1_clicked:3212 MCF_Axis_Stop_Net(i, 0, 0)，0 = Axis_Stop_IMD 立即停
    virtual short axisStop(unsigned short axis, unsigned short mode) = 0;

    // ---- 编码器 ----
    // 清编码器 / 清位置：母工程 on_ps_bianmqinglng_clicked:3124-3131
    virtual short clearEncoder() = 0;
    virtual short setEncoder(unsigned short axis, long value) = 0;
    // ★ 命令位置清零 —— 母工程开跑前和编码器一起清（a_move_car.cpp:3131）。
    //   拍照点位是**绝对****编码器**位置，但命令位置一起归零能让两者从同一起点走。
    virtual short setPosition(unsigned short axis, long value) = 0;

    // ---- 拍照脉冲点：母工程 a_move_car.cpp:1413 SetCameraFunction ----
    // cam 1..8  -> MCF_Sorting_Set_Camera_Net + MCF_Sorting_Set_Trig_Camera_Delay_Count_Net
    // cam 9     -> MCF_Sorting_Set_Blow_OK_Net   （9 = 吹 OK 的 IO 位，母工程 1489-1496）
    // cam 10    -> MCF_Sorting_Set_Blow_NG_Net   （母工程 1497-1503）
    virtual short setCameraPoint(unsigned short cam, const CameraPoint& p) = 0;

    // ---- ★ 轴参数（对应档案 axis 段的 15 项）----
    // 母工程这些是分散在下发流程里的：
    //   速度/加速度 → MCF_JOG_Net(axis, dMaxV, dMaxA, station)      (on_pushButton_kaiqishaixuan_clicked:2664)
    //   加速度/加加速度/曲线 → MCF_Set_Axis_Stop_Profile_Net(...)     (on_Stop1_clicked:3211)
    //   物料尺寸/间距/时间间隔 → MCF_Sorting_Set_*                    （分选参数）
    // 这里统一成一个 setAxisParams，让"设完了能读回来"成为可验证的事。
    virtual short setAxisParams(const AxisParams& p) = 0;

    // ---- ★ IO 点号映射（档案 model/io_input|io_output）----
    virtual short setIoMap(const IoMap& m) = 0;

    // ---- ★ 安全/监控开关（档案 ui 段）----
    virtual short setSafety(const MotionSafety& s) = 0;

    // ---- ★ 触发相机数 / 吹料口数：母工程 on_pushButton_clicked:1401 ----
    //     `MCF_Sorting_Camera_Blow_Config_Net(xjs, chuiqishu, 0);`
    //     xjs      = lineEdit_xiangjishu_paizhao（**触发相机数**）
    //     chuiqishu= lineEdit_chuiqishui（**吹料口数**，默认 12）
    // ⚠ 别和「板卡槽位数」（xiangjishu=20，见下）搞混 —— 是**两个不同的数**。
    //   槽位数是板卡上有几个槽，这两个是这一台机器实际用几个。
    virtual short setCameraBlowConfig(unsigned short cameraNumber,
                                      unsigned short blowNumber) = 0;

    // ---- ★ 板卡槽位数（档案 model/base/xiangjishu）----
    // 注意：这是**板卡侧的槽位总数**，不是"现场有几台相机"。
    // 真台数要数 device 段里 enabled 且槽位 < 8 的个数。
    virtual short setBoardCameraSlots(int n) = 0;

    // ---- ★ 外部输出位：母工程 external_gpio（a_move_car_process_host.cpp:160-187）----
    // 对应板卡 MCF_Set_Output_Bit_Net(io, logic, bank)。
    // **相机的硬触发线就接在这些输出位上**（现场是 DOUT0~3），所以这是"手动触发拍照"
    // 的那根杆子；第二步转盘转起来后，板卡按点位自动打的也是这同一批位号
    // （见 CameraPoint::actionIO）。
    //
    // ★ 极性照抄母工程，别自己发明（MCDLL_Define.h:119-120）：
    //     Bit_Output_Close = 0  低电平（继电器闭合 = 硬件动作）
    //     Bit_Output_Open  = 1  高电平（继电器断开 = 硬件不动作）
    //   所以母工程"打一次"是**两拍**：Close(拉低) → 延时 → Open(回高)，
    //   **空闲态是高电平**。相机认哪个沿由 CameraConfig::triggerInputType 决定，
    //   上真机实测再定，这里不预设。
    virtual short setOutputBit(unsigned short io, unsigned short logic, unsigned short bank) = 0;

    // ★★ 把**急停输入位**注册给板卡（硬件级急停）。
    //   出处：`MCF_Set_EMG_Bit_Net(EMG_Input_Number, EMG_Mode, StationNumber)`
    //     EMG_Mode：EMG_Trigger_Low_IMD = 1（低电平立即停）/ High_IMD = 3
    //   母工程 a_move_car.cpp:2358：
    //     `MCF_Set_EMG_Bit_Net(jiting_input_id, EMG_Trigger_Low_IMD, STATION_0)`
    //   有了它，急停是**板卡自己在盯**（不等主机轮询），比软件线程快也更可靠。
    //   ⚠ 这与软件那条监听线程是**两层**，不是二选一 —— 母工程两层都有。
    //   用户 2026-09-14：「主要是启动 和停止 和急停，是监听的」。
    virtual short setEmgBit(unsigned short io, unsigned short emgMode, unsigned short bank) = 0;

    // ★★ 「和板卡不连接就停止」—— 硬件级断链保护（母工程 apply_pc_disconnect_stop_guard）。
    //   两条命令成对使用（SDK: MCDLL_NET_SORTING.h:27-30）：
    //     MCF_Set_Trigger_Output_Bit_Net(io, 1)  —— 让这个**输出位**响应"链路超时"事件
    //     MCF_Set_Link_TimeOut_Net(ms, 1<<io)    —— 超时多少毫秒、触发时动哪些输出位
    //   断链时板卡自己把这个输出位拉掉（现场是**直振**：断料即停）。
    //   `ms`/`mask` 传 0 就是**关掉**这个保护（母工程取消时就是这么发的）。
    virtual short setLinkTimeout(unsigned long ms, unsigned long outMask, unsigned short bank) = 0;
    virtual short setTriggerOutputBit(unsigned short io, bool enable, unsigned short bank) = 0;

    // ★ 读**全部输入口**（一次调用读回 64 位，不是逐位轮询）。
    //   出处：SDK `MCF_Get_Input_Net(&lo, &hi, station)` ——
    //     lo = [Input31,Input0]，hi = [Input48,Input32]。
    //   返回 0 = 成功（lo/hi 才有意义），非 0 = 板卡错误码。
    //   实现里**必须**在失败时保持 lo/hi 不被写脏（调用方拿失败就不该用旧值猜）。
    //   `const`：它只读板卡，而且 `status()` 是 const 的、要在这里面调它。
    virtual short getInputs(unsigned long& lo, unsigned long& hi, unsigned short bank) const = 0;

    // ★ 不连续物料/多感应的保持长度（脉冲）。
    //   SDK: MCF_Sorting_Set_Piece_Keep_Net(Keep_Length, Station)（MCDLL_NET.h:77）。
    //   母工程只在 checkBox_lianx 勾选时才发（a_move_car.cpp:1371-1379 / 2288-2296）。
    virtual short setPieceKeepLength(unsigned long pulses, unsigned short bank) = 0;

    // ---- 结果 → 吹气：母工程 a_move_car.cpp:3027 chulijieguo_hanshu_vst ----
    // flag 语义（必须一模一样，父进程判定就是按这个发的）：
    //   1 = OK   -> MCF_Sorting_Set_Trig_Blow_OK_Net(piece)
    //   2 = NG   -> MCF_Sorting_Set_Trig_Blow_NG_Net(piece)
    //   3..12    -> MCF_Sorting_Set_Trig_Blow_Net(param = flag-2, piece)  自定义出料口
    //   其他     -> 母工程是空 else，什么都不做；这里同样不动
    virtual short triggerBlow(int flag, unsigned long piece) = 0;

    // ================= ★★ 2026-09-21 吹气模式 A/B：相机结果通道 =================
    //
    //   官方手册（高速自动筛选卡编程手册 §3.6）：
    //     · 模式0（A）：`Set_Camera_Result_Data_Net(相机, 结果)` —— "用户**在图像处理
    //       回调函数中调用**该函数通知图像处理结果"；件号从
    //       `Get_Camera_Result_Updata_Net(最后一台,&件号)` 取（**板卡的件号**），
    //       再由用户 `Set_Trig_Blow_OK/NG_Net(件号)` 吹气。
    //     · 模式1（B）：`Set_Camera_Result_OK/NG_Net(相机)` —— "用户只需要在相机结果
    //       回调函数里面发送拍照结果，**无需其他操作**，控制卡自动综合结果后吹气"。
    //   ⇒ 两种模式**都要**"每台相机一算出结果就上报"，这也正是我们现在**完全没做**
    //     的那一步（现场症状：相机反馈在涨、板卡吹气计数恒 0）。
    //
    //   ⚠ `cam` 都是**1 起**的相机号。
    virtual short setCameraResultOk(unsigned short cam, unsigned short bank = 0) = 0;
    virtual short setCameraResultNg(unsigned short cam, unsigned short bank = 0) = 0;
    // 模式0：Result_Data 由上位机自定义（我们约定 1=OK、2=NG，与吹气 flag 一致）
    virtual short setCameraResultData(unsigned short cam, unsigned long result,
                                      unsigned short bank = 0) = 0;
    // 模式0：读"图像结果已更新的物料编号"（**板卡件号**）
    virtual short getCameraResultUpdata(unsigned short cam, unsigned long* piece,
                                        unsigned short bank = 0) const = 0;
    // 手册 §3.4：触发拍照后**延时多少毫秒件号计数+1**，必须大于"触发→软件出结果"的时间
    virtual short setTrigCameraDelayMs(unsigned short cam, double ms,
                                       unsigned short bank = 0) = 0;
    // 手册 §3.6.0：每台相机的处理时间容错（最短/最大超时/允许连续超时个数）
    virtual short setCameraHandleTime(unsigned short cam, double minMs, double timeoutMs,
                                      unsigned long timeoutNumber,
                                      unsigned short bank = 0) = 0;
    // 模式1 的综合统计（OK/NG/缺结果）
    virtual short getBlowResultCounts(unsigned long* ok, unsigned long* ng,
                                      unsigned long* miss, unsigned short bank = 0) const = 0;
    // ★ 2026-09-21：读**板卡实测的"图像处理时间"**（手册 §3.6.1：
    //   `Get_Camera_Handle_Time_Net(cam, 件号, &图像处理时间)`）——
    //   它就是板卡眼里的「从触发拍照到收到我们的结果」的时间，**比我们自己的算法耗时准**
    //   （含曝光与传输）。用途：给「相机结果延时计数」定值（必须大于它），
    //   见 docs 里那张取值窗口表。读不到就返回 0 并保持调用方的值不变。
    virtual short getCameraHandleTime(unsigned short cam, unsigned long piece,
                                      unsigned long* handleTimeMs,
                                      unsigned short bank = 0) const = 0;

    // ---- 清报警 / 清计数 / 清序列 ----
    // 报警位置位。急停会把报警立起来；**报警不清掉轴就不许再动** ——
    // 现场就是这么要求的（急停之后必须人工确认再复位）。
    // 给默认空实现是为了不强迫每个实现都关心它（真板卡上是 MCF_Set_Alarm_*）。
    virtual void setAlarm(bool on) { (void)on; }
    // 清报警：母工程 give_warning/clear_warning（设备报警灯 + 板卡报警位）
    virtual short clearAlarm() = 0;
    // 清计数：母工程 on_pb_start_zhuandong_tingzhi_3_clicked（把各类计数清零）
    virtual short clearCounts() = 0;
    // 关筛选：母工程 on_pushButton_guanbishaixuan_clicked:3073
    // MCF_Sorting_Close_Net + Virtual_Piece_Cross_Camera 复位成 1
    virtual short closeSorting() = 0;

    // ★ 开启筛选：母工程 jiankong_qidong_ruan_anniu_thred:2652 `MCF_Sorting_Start_Net`。
    //
    // 这一步原来**整个是缺的**（缺口清单 G3）：宿主收到 `start` 只做了
    // `halted_=false + closeSorting()` —— 那是"关筛选"，等于每次"开始"都把筛选关掉。
    // 用户 2026-09-12：「开始，是整个软件开始……开始是开始转盘和其他相关的开始」。
    // ★ 2026-09-21：`mode` = 吹气模式（手册 §3.6）：**0 = 用户综合后发吹气指令**，
    //   **1 = 控制卡自动综合后吹气**，2 = 全硬件 IO 综合（不用）。
    //   ⚠ 这个参数在"开始筛选"那一刻定，**运行中不能改**（要改先 Close 再 Start）。
    virtual short startSorting(unsigned short mode = 0) = 0;

    // ★ 脉冲模式（转动方向）：母工程同处 `MCF_Set_Pulse_Mode_Net(axis, 转动方向)`。
    // 必须在 JOG **之前**设 —— 放后面的话这一次转动用的还是上一次的方向。
    virtual short setPulseMode(unsigned short axis, unsigned long mode) = 0;

    virtual BoardStatus status() const = 0;

    // 仿真专用：板卡调用本身的耗时（真板卡上是真开销，仿真里要显式造出来）。
    // 没有它，结果队列永远是空的，"急停插队"就没法验证也没法观察。
    virtual void setCallDelayMs(int ms) = 0;
    virtual int  callDelayMs() const = 0;

    // 仿真专用：料距（脉冲/颗），决定结果对应的物件什么时候走到吹气口
    virtual void setPiecePitch(long pulses) = 0;
};

// ============================ 仿真板卡 ============================
// 开发机上没有 MCDLL_NET.dll，所以第一期的板卡就是它。
// 它要能让下面四件事看得见：
//   1) 编码器位置随速度推进（用户点名的三项之一）
//   2) 到脉冲点位就触发拍照计数（用户点名的"脉冲点位"）
//   3) 吹气动作（结果 → 吹气，用户点名的"结果→吹气"）
//   4) 各类计数
// 参数都是"物理量"，不是随便编的数：速度单位脉冲/秒、加速度脉冲/秒²、点位脉冲、
// 料距脉冲/颗 —— 第二期换真板卡时这些量纲直接对得上。


// 工厂。第二期在这里按 MCDLL_NET.dll 是否可加载切到真板卡实现。
// ★ 用户 2026-09-12：「不要什么仿真，只能在 测试设备上真机测试」。
//   所以生产工厂**只认真卡**：`MCDLL_NET.dll` 加载不到就返回 nullptr 并把原因
//   写进 *error，**绝不静默回退仿真卡** —— 那会让"能跑通"变成一个假结论。
std::unique_ptr<IMotionBoard> createMotionBoard(std::string* error = nullptr);

// 只在测试里用。生产路径不碰它。

} // namespace yj
