#pragma once

// 运控界面的**后端抽象**。
//
// 为什么要有这一层：用户要的是「**满功能的运动控制独立窗口**」，不是只有几个按钮。
// 那就要求**同一套界面代码能跑在两个地方**：
//
//   主程序里的运控页  → 绑 MotionClient（隔着 IPC 指挥宿主进程）
//   宿主进程的窗口    → 绑 IMotionBoard（就在同一个进程里，直接调板卡）
//
// 界面代码只认这个接口，于是宿主窗口能拿到**和主程序一模一样**的功能，
// 而不是另外写一套缩水版 —— 那种"两边各写一遍"迟早会走偏。
//
// 顺带说明为什么独立窗口放在宿主进程而不是主程序里开第二个窗口：
//   用户的原话是「不然卡死就停不了机器」。主程序里再开一个窗口，
//   主界面**渲染**卡住时那个窗口还能动，但整个进程一旦死锁/崩溃就一起完蛋。
//   放在另一个进程里，主程序整个没了它照样在。

#include <functional>
#include <string>

#include "motion/motion_board.h"

namespace yj {

// 通信统计。宿主侧没有 IPC，字段全 0（它不是"没数据"，是"这一侧不存在这个概念"）。
struct MotionCommStats {
    bool     hasIpc          = false;   // 这一侧走不走 IPC（主程序 true / 宿主 false）
    uint64_t sent            = 0;
    uint64_t consumed        = 0;
    uint64_t pending         = 0;
    uint64_t dropped         = 0;
    uint64_t childReceived   = 0;
    uint64_t childApplied    = 0;
    uint64_t childSkipped    = 0;
    uint64_t childEstopAt    = 0;
    uint64_t protoErrors     = 0;
};

// 界面需要的一切。**方法名与 MotionClient / IMotionBoard 对齐**，
// 这样两个实现都是薄薄一层转发，不会有"翻译"带来的偏差。
class IMotionFacade {
public:
    virtual ~IMotionFacade() = default;

    // ---- 连接（宿主侧恒为"已连接"：我自己就是那一头）----
    virtual bool        connected() const = 0;
    virtual std::string lastError() const = 0;
    virtual std::string whereAmI() const = 0;   // "主程序（经 IPC）" / "宿主进程（直达板卡）"

    // 这三个只有主程序侧有意义。宿主侧给"恒成功"的空实现，
    // 界面上靠 comm().hasIpc 决定要不要显示这一块 —— 而不是显示一排假按钮。
    virtual bool ensureConnected() = 0;
    virtual bool ping()            = 0;
    virtual void reconnect()       = 0;
    // 断开与运控子进程的连接（子进程会被关掉，下次 ensureConnected 重新拉起）。
    virtual bool disconnect()      = 0;

    // ---- 打开板卡 / 关闭板卡（★ 与上面的「连/断子进程」完全是两回事）----
    //
    // 用户 2026-09-12 原话：「**打开卡 / 关闭卡**这两个按钮怎么没有？
    //   你这个**连接和断开连接**是什么意思？」—— 上面那组管的是**子进程 IPC**，
    //   这一组才是板卡本身。母工程里它们是两个独立按钮：
    //   `on_ps_open_car_clicked`（a_move_car.cpp:2160，
    //   卡型号取自 `lineEdit_banka_leixing`）与 `on_ps_close_car_clicked`（:3086，
    //   先 `force_all_output_bits_open()` 复位全部输出位再 `MCF_Close_Net()`）。
    //
    // ★ 为什么带 `err` 出参：这两条**同步等回执**，失败原因必须能显示出来。
    //   只发不等的话，"卡型号填错 → Open 失败"会表现成"点了没反应、界面却写已打开"——
    //   正是本工程反复吃亏的那类假成功。
    //   `err` 在返回 false 时一定有内容（管道没写出去 / 板卡回了错误 / 超时）。
    virtual bool openBoard(unsigned short stationType, unsigned short stationNumber,
                           std::string& err) = 0;
    virtual bool closeBoard(std::string& err) = 0;

    // ---- 点动（母工程 on_pb_start_zxyd_clicked:3383 / ..._fxyd_clicked:3400）----
    // 两个方向都是"脉冲模式设 0 → JOG"，**方向靠速度的符号**（负号 = 反方向）。
    virtual bool jog(double signedSpeed, double accel) = 0;

    // ---- 状态 ----
    virtual BoardStatus status() const = 0;
    virtual bool        queryStatus(BoardStatus& out) = 0;

    // ---- 控制 ----
    virtual bool sendStart()        = 0;
    virtual bool sendStop()         = 0;
    // 延时停机秒数（按「停止」后等在途料走完再关筛选）。默认 15。
    virtual bool setStopDelaySec(int sec) = 0;
    virtual bool sendEstop()        = 0;
    virtual bool sendClearAlarm()   = 0;
    virtual bool sendClearCounts()  = 0;
    // ★ 把**父进程侧**的通信统计清零（界面上「相机反馈」= comm().consumed）。
    //   板卡侧的计数归「关闭分选」复位 —— 这是两条不同的路，别混。
    virtual void resetCommStats()   = 0;
    virtual bool sendClearEncoder() = 0;
    virtual bool setServoEnable(unsigned short axis, bool on) = 0;

    // ---- 参数（现场档案里那几组）----
    virtual bool setAxisParams(const AxisParams& p)             = 0;
    virtual bool setIoMap(const IoMap& m)                       = 0;
    virtual bool setSafety(const MotionSafety& s)               = 0;
    virtual bool setBoardCameraSlots(int n)                     = 0;
    virtual bool setCameraBlowConfig(unsigned short cam, unsigned short blow) = 0;
    virtual bool setCameraPoint(unsigned short cam, const CameraPoint& p) = 0;

    // ---- 外部输出位：打一发脉冲（母工程 chufa_waishe / external_gpio）----
    // **相机的硬触发线接的就是这些输出位**（现场 DOUT0~3），所以这是"手动打一发
    // 触发一次拍照"的入口。参数口径照母工程 trigger_external_gpio_signal：
    //   io = 输出位号、bank = 站号、holdMs = 保持毫秒（负数归零）。
    // 语义：立刻 Close(低/动作) → 延时 → Open(高/不动作)，**空闲态是高电平**。
    virtual bool sendExternalGpio(unsigned short bank, unsigned short io, int holdMs) = 0;

    // ---- ★ 外部输出位：**持续电平**置位（不是脉冲）----
    //
    //   与上面 sendExternalGpio 的区别：
    //     sendExternalGpio —— 打一发（Close → 延时 → Open），用于**触发相机**
    //     setOutputBit     —— 直接把这一位**停在**某个电平，**不自动复位**，
    //                         用于「输出测试」那种"勾上就一直输出"的手动测试
    //
    //   出处：母工程 16 个复选框的槽函数 on_io_output_checkbox_toggled
    //   （a_move_car.cpp:1967-1975）→ set_io_output_bit（:1872-1887），
    //   里面就是一句 `MCF_Set_Output_Bit_Net(index, checked ? Close : Open, STATION_0)`。
    //
    //   ⚠ 极性用板卡 SDK 的原词，**别说成"开/关"**（见 motion_board.h 的专门警告）：
    //     on = true  → kOutputAction（= Bit_Output_Close，低电平，继电器闭合，硬件动作）
    //     on = false → kOutputIdle  （= Bit_Output_Open， 高电平，断开，不动作）
    virtual bool setOutputBit(unsigned short io, bool on) = 0;

    // ---- ★ 分选参数（第 5 条要求补的两项）----
    // 「清队列」：丢掉还没发给运控的结果，返回丢了几条（界面必须报给操作员）。
    virtual int  clearResultQueue() = 0;
    // 「不连续物料 / 多感应」的保持长度（脉冲）。
    //   母工程 `checkBox_lianx` + `lineEdit_wuliao_bulianxwuliao` → `MCF_Sorting_Set_Piece_Keep_Net(zhi)`。
    //   弹簧这类一颗料被光纤感应多次，板卡按这个长度把多次感应并成一颗；
    //   **0 = 不启用**（母工程只在勾选时才发这个命令）。
    virtual bool setPieceKeepLength(unsigned long pulses) = 0;

    // ---- 仿真专用 ----
    virtual void setBoardDelayMs(int ms) = 0;
    virtual void setPiecePitch(long pulses) = 0;

    virtual MotionCommStats comm() const = 0;
};

// 主程序侧：包一个 MotionClient（走 IPC）。
class MotionClient;
IMotionFacade* makeClientFacade(MotionClient& client);

} // namespace yj
