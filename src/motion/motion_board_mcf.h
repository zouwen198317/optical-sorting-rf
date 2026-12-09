#pragma once

#include <memory>
#include <string>

#include "motion/motion_board.h"

namespace yj {

// ============================ 真板卡（MCDLL_NET.dll）============================
// 对应母工程里那些散在 `a_move_car.cpp` 全文的直接 MCF_* 调用。
//
// ★ 设计前提（用户 2026-09-12 明确：「不要什么仿真，只能在 测试设备上真机测试」）：
//   本类是**唯一的生产板卡实现**。工厂 `createMotionBoard()` 只认它；
//   DLL 加载不到就返回 nullptr 并把原因写进 error —— **绝不静默回退仿真卡**。
//   2026-09-13 用户要求「彻底把仿真的东西去掉」，仿真板卡已整块删除。
//
// ★ 未实现的方法返回 `kNotImplemented`，而**宿主会把它转成错误回执**。
//   绝不能让它们静默返回成功：切到真卡后轴参数 / IO 映射悄悄失效、而板卡照样转，
//   那种"看起来正常"在这台带**真实转盘**的机器上是最危险的状态。
class McfMotionBoard : public IMotionBoard {
public:
        // 未实现码。取一个远离 SDK `ERR_*` 区间的负数：既不会跟 `ERR_Command_Limit`(35)
        // 之类混淆，也不会被哪个调用方拿正数当"成功"。
        static constexpr short kNotImplemented = -1000;
        // ★ 2026-09-22：板卡明确的"**没有此轴号 / 相机号**"（`MCDLL_Return.h`：
        //   `ERR_Axis_Number = -16 // 没有此轴号/相机号`）。
        //   为什么单独拎出来：我们有些入口是"逐台 1..N"下发的（比如结果延时），
        //   而现场配的相机通道数可能少于 N —— 这时板卡对"不存在的那几台"就回 -16。
        //   那是**预期内**的（那台根本没用），不能当成"整批失败"报出去吓人（2026-09-22 更正）。
        static constexpr short kNoSuchAxisOrCam = -16;

    // 加载 `MCDLL_NET.dll` 并解析全部必需入口。任何一个缺失都算失败。
    // 失败返回 nullptr，原因（含缺哪个入口）写进 *error。
    static std::unique_ptr<IMotionBoard> create(std::string* error);

    ~McfMotionBoard() override;

    McfMotionBoard(const McfMotionBoard&)            = delete;
    McfMotionBoard& operator=(const McfMotionBoard&) = delete;

    // ---- 生命周期 ----
    short open(unsigned short* stationType, unsigned short* stationNumber) override;
    short close() override;

    // ---- 使能 / 运动 ----
    short setServoEnable(unsigned short axis, unsigned short logic) override;
    short jog(unsigned short axis, double dMaxV, double dMaxA) override;
    short setAxisStopProfile(unsigned short axis, double dMaxA, double dJerk,
                             unsigned short profile) override;
    short axisStop(unsigned short axis, unsigned short mode) override;

    // ---- 编码器 ----
    short clearEncoder() override;
    short setEncoder(unsigned short axis, long value) override;
    short setPosition(unsigned short axis, long value) override;

    // ---- 拍照脉冲点 / 外部输出位 ----
    short setCameraPoint(unsigned short cam, const CameraPoint& p) override;
    short setOutputBit(unsigned short io, unsigned short logic, unsigned short bank) override;
    // ★ 急停输入位注册给板卡（硬件级急停）。母工程 a_move_car.cpp:2358。
    short setEmgBit(unsigned short io, unsigned short emgMode, unsigned short bank) override;
    short setLinkTimeout(unsigned long ms, unsigned long outMask, unsigned short bank) override;
    short setTriggerOutputBit(unsigned short io, bool enable, unsigned short bank) override;
    // 读全部输入口（一次读 64 位）。见 IMotionBoard::getInputs 的说明。
    short getInputs(unsigned long& lo, unsigned long& hi, unsigned short bank) const override;
    short setPieceKeepLength(unsigned long pulses, unsigned short bank) override;

    // ---- 结果 → 吹气 ----
    short triggerBlow(int flag, unsigned long piece) override;

    // ---- ★★ 2026-09-21 吹气模式 A/B：相机结果通道（见 motion_board.h 的说明）----
    short setCameraResultOk(unsigned short cam, unsigned short bank) override;
    short setCameraResultNg(unsigned short cam, unsigned short bank) override;
    short setCameraResultData(unsigned short cam, unsigned long result,
                              unsigned short bank) override;
    short getCameraResultUpdata(unsigned short cam, unsigned long* piece,
                                unsigned short bank) const override;
    short setTrigCameraDelayMs(unsigned short cam, double ms, unsigned short bank) override;
    short setCameraHandleTime(unsigned short cam, double minMs, double timeoutMs,
                              unsigned long timeoutNumber, unsigned short bank) override;
    short getBlowResultCounts(unsigned long* ok, unsigned long* ng, unsigned long* miss,
                              unsigned short bank) const override;
    short getCameraHandleTime(unsigned short cam, unsigned long piece,
                              unsigned long* handleTimeMs, unsigned short bank) const override;

    // ---- 报警 / 计数 / 筛选 ----
    short clearAlarm() override;
    short clearCounts() override;
    short closeSorting() override;
    short startSorting(unsigned short mode) override;
    short setPulseMode(unsigned short axis, unsigned long mode) override;

    BoardStatus status() const override;

    // 真板卡上这两项没有意义：调用耗时是实测出来的，不是造出来的。
    void setCallDelayMs(int ms) override;
    int  callDelayMs() const override;
    // 料距由板卡自己的分选参数决定，这里不下发。
    void setPiecePitch(long pulses) override;

    // ---- ★ 档案那几组参数 ----
    // 轴参数**收下并保留**：母工程这些量本来就是**分散**下发的 ——
    // 速度/加速度在 `MCF_JOG_Net` 里给（启动时）、停机曲线在
    // `MCF_Set_Axis_Stop_Profile_Net` 里给（停机时）。所以这里不下发，
    // 只是存着等那两个时机用。**收到即成功**，不假装下发过。
    // ⚠ 其中「物料尺寸/间距/时间间隔/输入过滤」四项**还没接到板卡**，需要时补。
    short setAxisParams(const AxisParams& p) override;

    // IO 点号**收下并保留**：启动/停机序列要按它去开关振动盘/直振/出料口/灯。
    // 母工程这些位号本来就只在本地用，没有一条 MCF_Set_* 是整组下发的。
    short setIoMap(const IoMap& m) override;

    // 另外两个真卡上还没接线，一律返回 kNotImplemented。
    short setSafety(const MotionSafety& s) override;
    short setBoardCameraSlots(int n) override;
    short setCameraBlowConfig(unsigned short cameraNumber, unsigned short blowNumber) override;

private:
    McfMotionBoard();

    struct Api;                     // 函数指针表 + HMODULE，藏在 .cpp 里
    std::unique_ptr<Api> api_;

    std::string dllPath_;           // 实际加载到的那一份（排查版本不一致用）

    // ★★ 卡到底开没开。
    //
    //   为什么必须有这个成员：`status()` 原来把 `opened` **写死成 true**
    //   （理由是"能走到这里说明卡开着"）—— 那个理由只在"卡一定开着"时成立，
    //   而 `refreshSnapshot()` 每 50ms 就会调一次 `status()`，**关卡之后照样调**。
    //   于是关卡后界面仍显示"已打开"、「打开卡」永远置灰，
    //   宿主的 `boardIsOpen()` 也恒真 → 回「板卡已经打开了」拒绝重开。
    //   现场现象：**关掉卡之后就再也打不开了**（用户 2026-09-13 报的）。
    //
    //   仿真板卡一直是对的（motion_board.cpp:337 `s.opened = opened_`），
    //   只有真板卡抄了这条捷径 —— 而测试跑的是仿真板卡，所以一直没暴露。
    bool opened_ = false;

    // ★ 使能状态：板卡**没有**单独的回读入口，所以这里记的是
    //   "我们成功下发过什么"（指令状态），不是回读状态。界面据此显示。
    bool servoEnabled_ = false;

    // 板卡站号：母工程用 `comboBox_3->currentIndex()`，默认 0。
    // 每条 MCF_* 调用都要带，所以存成成员而不是每次现算。
    unsigned short bank_ = 0;

    // 命令速度/加速度：板卡没有"读回设定值"的接口，只能记我们自己下发的。
    // 注意这是**记录**不是回读，界面上要跟编码器那种真回读区分开。
    AxisParams axis_;   // 启动（JOG）/停机（Stop_Profile）时用，见 setAxisParams 的说明
    IoMap      io_;     // 启动/停机序列要用的位号，见 setIoMap 的说明

    mutable double cmdSpeed_ = 0.0;
    mutable double cmdAccel_ = 0.0;
};

} // namespace yj
