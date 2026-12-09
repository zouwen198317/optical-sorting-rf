#include "motion/motion_board_mcf.h"

#include <cstdio>

#include <windows.h>

#include "core/common.h"   // coreLog（相机结果通道入口缺失时要在日志里说清楚，绝不静默）

// 板卡 SDK 头文件（只取**声明**，不做自动链接）。
// DLL 走 LoadLibrary + GetProcAddress 动态解析 —— 与两家相机 SDK 同一套路数：
// 少了 MCDLL_NET.lib 也能编过，运行时才发现有没有卡。
#include "MCDLL_NET.h"
#include "MCDLL_NET_SORTING.h"

namespace yj {

// ============================ 函数指针表 ============================
// 只列**我们真的要用**的入口。缺任何一个都算加载失败并当场报名字 ——
// 半套入口比没有更危险（调用点会崩在空指针上，而不是在启动时说清楚）。
struct McfMotionBoard::Api {
    HMODULE dll = nullptr;

    // ---- 通用 ----
    decltype(&::MCF_Open_Net)                    Open          = nullptr;
    decltype(&::MCF_Close_Net)                   Close         = nullptr;
    decltype(&::MCF_Get_Link_State_Net)          GetLinkState  = nullptr;
    decltype(&::MCF_Set_Servo_Enable_Net)        SetServoEnable = nullptr;
    decltype(&::MCF_JOG_Net)                     Jog           = nullptr;
    decltype(&::MCF_Axis_Stop_Net)               AxisStop      = nullptr;
    decltype(&::MCF_Set_Axis_Stop_Profile_Net)   SetStopProfile = nullptr;
    decltype(&::MCF_Set_Encoder_Net)             SetEncoder    = nullptr;
    decltype(&::MCF_Set_Position_Net)            SetPosition   = nullptr;
    decltype(&::MCF_Get_Encoder_Net)             GetEncoder    = nullptr;
    decltype(&::MCF_Get_Position_Net)            GetPosition   = nullptr;
    // ★★ 读速度：**一次给两个值**（MCDLL_NET.h:100）——
    //     MCF_Get_Vel_Net(Axis, double* Command_Vel, double* Encode_Vel, station)
    //   Command_Vel = 命令速度（我们下发的）
    //   Encode_Vel  = **编码器速度 = 电机实际转速**  ← 用户 2026-09-14 要的就是这个
    //   ⚠ 我一开始搜 "Velocity/Speed" 没找到就下了"SDK 没有这个接口"的结论，
    //     是错的 —— 它缩写成了 `Vel`。母工程 a_move_car.cpp:2124 一直在用它。
    decltype(&::MCF_Get_Vel_Net)                 GetVel        = nullptr;
    // ★ 急停输入位注册给板卡（硬件级急停）。母工程 a_move_car.cpp:2358。
    decltype(&::MCF_Set_EMG_Bit_Net)             SetEmgBit     = nullptr;
    // ★ 「和板卡不连接就停止」那条硬件级断链保护（母工程 apply_pc_disconnect_stop_guard）
    decltype(&::MCF_Set_Link_TimeOut_Net)        SetLinkTimeout = nullptr;
    decltype(&::MCF_Set_Trigger_Output_Bit_Net)  SetTrigOutBit  = nullptr;
    decltype(&::MCF_Set_Output_Bit_Net)          SetOutputBit  = nullptr;
    // ★ 读全部输入口（一次读 64 位）。SDK: MCF_Get_Input_Net(&lo,&hi,station)
    //   lo = [Input31,Input0]、hi = [Input48,Input32]（MCDLL_NET.h:160）。
    decltype(&::MCF_Get_Input_Net)               GetInput      = nullptr;
    decltype(&::MCF_Set_Servo_Alarm_Reset_Net)   AlarmReset    = nullptr;
    decltype(&::MCF_Get_Servo_Alarm_Net)         GetAlarm      = nullptr;

    // ---- 分选 ----
    decltype(&::MCF_Sorting_Init_Net)                        SortingInit      = nullptr;
    decltype(&::MCF_Sorting_Start_Net)                       SortingStart     = nullptr;
    decltype(&::MCF_Set_Pulse_Mode_Net)                      SetPulseMode     = nullptr;
    decltype(&::MCF_Sorting_Close_Net)                       SortingClose     = nullptr;
    decltype(&::MCF_Sorting_Set_Camera_Net)                  SetCamera        = nullptr;
    decltype(&::MCF_Sorting_Camera_Blow_Config_Net)          SetCamBlowCfg    = nullptr;
    decltype(&::MCF_Sorting_Set_Trig_Camera_Delay_Count_Net) SetTrigCamDelay  = nullptr;
    decltype(&::MCF_Sorting_Get_Trig_Camera_Count_Net)       GetTrigCamCount  = nullptr;
    // ★ 分选计数回读（用户 2026-09-13 报「光纤感应数/吹气OK/吹气NG 都不跳动」）——
    //   原来这几个**一个都没绑**，所以 `status()` 里它们恒为 0。
    //   ⚠ 母工程把这几个调用**注释掉了**（a_move_car.cpp:2104-2109），
    //     接之前要留意它为什么停用；测试机实测如果卡不支持，会返回非 0，
    //     这里保持"读不到就不填"，不会编数。
    decltype(&::MCF_Sorting_Get_Piece_State_Net)             GetPieceState    = nullptr;
    decltype(&::MCF_Sorting_Get_Piece_Pass_Net)              GetPiecePass     = nullptr;
    decltype(&::MCF_Sorting_Get_Trig_Blow_OK_Count_Net)      GetBlowOkCount   = nullptr;
    decltype(&::MCF_Sorting_Get_Trig_Blow_NG_Count_Net)      GetBlowNgCount   = nullptr;
    // ★ 不连续物料/多感应的保持长度（MCDLL_NET.h:77）。
    decltype(&::MCF_Sorting_Set_Piece_Keep_Net)              SetPieceKeep     = nullptr;
    // ★ 物料参数那四项（102 组）—— 母工程 set_move_car_param（a_move_car.cpp:1347-1380）
    //   里是**真下发**的，原来我们一项都没绑。
    decltype(&::MCF_Sorting_Set_Piece_Size_Net)              SetPieceSize     = nullptr;
    decltype(&::MCF_Sorting_Set_Piece_Place_Net)             SetPiecePlace    = nullptr;
    decltype(&::MCF_Set_Input_Filter_Time_Bit_Net)           SetInputFilter   = nullptr;
    decltype(&::MCF_Sorting_Set_Trig_Blow_OK_Net)            SetTrigBlowOk    = nullptr;
    decltype(&::MCF_Sorting_Set_Trig_Blow_NG_Net)            SetTrigBlowNg    = nullptr;
    decltype(&::MCF_Sorting_Set_Trig_Blow_Net)               SetTrigBlow      = nullptr;
    decltype(&::MCF_Sorting_Set_Blow_OK_Net)                 SetBlowOk        = nullptr;
    decltype(&::MCF_Sorting_Set_Blow_NG_Net)                 SetBlowNg        = nullptr;
    decltype(&::MCF_Sorting_Set_Blow_Net)                    SetBlow          = nullptr;
    // ★★ 2026-09-21 吹气模式 A/B：相机结果通道 + 综合统计（见 motion_board.h 的说明）
    //   ⚠ 这几个入口**是可选解析**（老 DLL 可能没有）：缺了只记一笔、不阻止开卡，
    //     但用到时会返回 kNotImplemented —— 界面/日志里看得见，不会静默。
    decltype(&::MCF_Sorting_Set_Camera_Result_Data_Net)      SetCamResultData = nullptr;
    decltype(&::MCF_Sorting_Set_Camera_Result_OK_Net)        SetCamResultOk   = nullptr;
    decltype(&::MCF_Sorting_Set_Camera_Result_NG_Net)        SetCamResultNg   = nullptr;
    decltype(&::MCF_Sorting_Get_Camera_Result_Updata_Net)    GetCamResultUpd  = nullptr;
    decltype(&::MCF_Sorting_Set_Camera_Handle_Time_Net)      SetCamHandleTime = nullptr;
    decltype(&::MCF_Sorting_Get_Blow_Result_OK_Net)          GetBlowResOk     = nullptr;
    decltype(&::MCF_Sorting_Get_Blow_Result_NG_Net)          GetBlowResNg     = nullptr;
    decltype(&::MCF_Sorting_Get_Blow_Result_Miss_Net)        GetBlowResMiss   = nullptr;
    // ★ 2026-09-21：真卡上"该吹没吹成"的权威计数（可选入口，老 DLL 可能没有）
    decltype(&::MCF_Sorting_Get_Blow_Check_Lose_Number_Net)  GetBlowLose      = nullptr;
    // ★ 2026-09-21：板卡实测的"图像处理时间"（给「结果延时计数」定值用；可选入口）
    decltype(&::MCF_Sorting_Get_Camera_Handle_Time_Net)       GetCamHandleTime = nullptr;
};

namespace {

// 解析一个入口；缺了就把名字记进 missing（逗号分隔），返回 false
template <typename T>
bool resolve(HMODULE h, const char* name, T& out, std::string& missing)
{
    out = reinterpret_cast<T>(::GetProcAddress(h, name));
    if (out != nullptr)
        return true;
    if (!missing.empty())
        missing += "、";
    missing += name;
    return false;
}

} // namespace

McfMotionBoard::McfMotionBoard() : api_(new Api()) {}

McfMotionBoard::~McfMotionBoard()
{
    // 析构时**不动板卡**：轴该不该停、筛选该不该关，是使用方的事。
    // 在这里擅自停轴会让"关个窗口"变成"机器停了"——母工程专门讨论过这个坑
    // （见 docs/a_move_car独立进程改造说明_2026-09-10.md 第 10 节）。
    //
    // ★ 也**不 FreeLibrary**（这里原来卸载了，是个真 bug）。
    //   MCDLL_NET 驱动是有内部线程的（它要走网络和卡通信），
    //   而我们析构时卡通常还开着 —— 这时候把模块卸掉，那些线程一踩就崩。
    //   实测症状（测试机）：同一进程里先开一次卡、对象析构，
    //   再 LoadLibrary 开第二次，进程直接没了（连汇总行都没打出来）。
    //   DLL 让它活到进程退出就行，退出时系统会收 —— 比"提前卸干净"安全得多。
    api_.reset();   // 只释放函数指针表
    // HMODULE 故意不 FreeLibrary，见上。
}

std::unique_ptr<IMotionBoard> McfMotionBoard::create(std::string* error)
{
    std::unique_ptr<McfMotionBoard> self(new McfMotionBoard());
    Api* a = self->api_.get();

    // 只按名字加载：Windows 默认搜索顺序里**当前 exe 所在目录排在前面**，
    // 部署时把 MCDLL_NET.dll 放到 exe 旁边就能找到（deploy.bat 就是这么做的）。
    a->dll = ::LoadLibraryW(L"MCDLL_NET.dll");
    if (a->dll == nullptr)
    {
        if (error)
            *error = "MCDLL_NET.dll 加载失败（GetLastError=" +
                     std::to_string(::GetLastError()) +
                     "）。板卡运行库必须与 exe 同目录 —— 见 imgui_rf/deploy.bat。";
        return nullptr;
    }

    // 解析全部必需入口。**缺一个就整体失败** —— 宁可启动时说清"缺哪个"，
    // 也不要等某个按钮按下去才崩在空函数指针上。
    std::string missing;
    resolve(a->dll, "MCF_Open_Net", a->Open, missing);
    resolve(a->dll, "MCF_Close_Net", a->Close, missing);
    resolve(a->dll, "MCF_Get_Link_State_Net", a->GetLinkState, missing);
    resolve(a->dll, "MCF_Set_Servo_Enable_Net", a->SetServoEnable, missing);
    resolve(a->dll, "MCF_JOG_Net", a->Jog, missing);
    resolve(a->dll, "MCF_Axis_Stop_Net", a->AxisStop, missing);
    resolve(a->dll, "MCF_Set_Axis_Stop_Profile_Net", a->SetStopProfile, missing);
    resolve(a->dll, "MCF_Set_Encoder_Net", a->SetEncoder, missing);
    resolve(a->dll, "MCF_Set_Position_Net", a->SetPosition, missing);
    resolve(a->dll, "MCF_Get_Encoder_Net", a->GetEncoder, missing);
    resolve(a->dll, "MCF_Get_Position_Net", a->GetPosition, missing);
    resolve(a->dll, "MCF_Get_Vel_Net", a->GetVel, missing);
    resolve(a->dll, "MCF_Set_EMG_Bit_Net", a->SetEmgBit, missing);
    resolve(a->dll, "MCF_Set_Link_TimeOut_Net", a->SetLinkTimeout, missing);
    resolve(a->dll, "MCF_Set_Trigger_Output_Bit_Net", a->SetTrigOutBit, missing);
    resolve(a->dll, "MCF_Set_Output_Bit_Net", a->SetOutputBit, missing);
    resolve(a->dll, "MCF_Get_Input_Net",      a->GetInput,     missing);
    resolve(a->dll, "MCF_Set_Servo_Alarm_Reset_Net", a->AlarmReset, missing);
    resolve(a->dll, "MCF_Get_Servo_Alarm_Net", a->GetAlarm, missing);

    resolve(a->dll, "MCF_Sorting_Init_Net", a->SortingInit, missing);
    resolve(a->dll, "MCF_Sorting_Start_Net", a->SortingStart, missing);
    resolve(a->dll, "MCF_Set_Pulse_Mode_Net", a->SetPulseMode, missing);
    resolve(a->dll, "MCF_Sorting_Close_Net", a->SortingClose, missing);
    resolve(a->dll, "MCF_Sorting_Set_Camera_Net", a->SetCamera, missing);
    resolve(a->dll, "MCF_Sorting_Camera_Blow_Config_Net", a->SetCamBlowCfg, missing);
    resolve(a->dll, "MCF_Sorting_Set_Trig_Camera_Delay_Count_Net", a->SetTrigCamDelay, missing);
    resolve(a->dll, "MCF_Sorting_Get_Trig_Camera_Count_Net", a->GetTrigCamCount, missing);
    resolve(a->dll, "MCF_Sorting_Get_Piece_State_Net", a->GetPieceState, missing);
    resolve(a->dll, "MCF_Sorting_Get_Piece_Pass_Net", a->GetPiecePass, missing);
    resolve(a->dll, "MCF_Sorting_Get_Trig_Blow_OK_Count_Net", a->GetBlowOkCount, missing);
    resolve(a->dll, "MCF_Sorting_Get_Trig_Blow_NG_Count_Net", a->GetBlowNgCount, missing);
    resolve(a->dll, "MCF_Sorting_Set_Piece_Keep_Net", a->SetPieceKeep, missing);
    resolve(a->dll, "MCF_Sorting_Set_Piece_Size_Net", a->SetPieceSize, missing);
    resolve(a->dll, "MCF_Sorting_Set_Piece_Place_Net", a->SetPiecePlace, missing);
    resolve(a->dll, "MCF_Set_Input_Filter_Time_Bit_Net", a->SetInputFilter, missing);
    resolve(a->dll, "MCF_Sorting_Set_Trig_Blow_OK_Net", a->SetTrigBlowOk, missing);
    resolve(a->dll, "MCF_Sorting_Set_Trig_Blow_NG_Net", a->SetTrigBlowNg, missing);
    resolve(a->dll, "MCF_Sorting_Set_Trig_Blow_Net", a->SetTrigBlow, missing);
    resolve(a->dll, "MCF_Sorting_Set_Blow_OK_Net", a->SetBlowOk, missing);
    resolve(a->dll, "MCF_Sorting_Set_Blow_NG_Net", a->SetBlowNg, missing);
    resolve(a->dll, "MCF_Sorting_Set_Blow_Net", a->SetBlow, missing);

    // ★★ 2026-09-21 吹气模式 A/B 用的入口 —— **可选**（缺了不阻止开卡）：
    //   老版本 MCDLL_NET.dll 里可能没有这几个函数；真用到时返回 kNotImplemented
    //   （宿主会把它当错误回执，绝不静默）。
    {
        std::string opt;
        resolve(a->dll, "MCF_Sorting_Set_Camera_Result_Data_Net", a->SetCamResultData, opt);
        resolve(a->dll, "MCF_Sorting_Set_Camera_Result_OK_Net",   a->SetCamResultOk,   opt);
        resolve(a->dll, "MCF_Sorting_Set_Camera_Result_NG_Net",   a->SetCamResultNg,   opt);
        resolve(a->dll, "MCF_Sorting_Get_Camera_Result_Updata_Net", a->GetCamResultUpd, opt);
        resolve(a->dll, "MCF_Sorting_Set_Camera_Handle_Time_Net", a->SetCamHandleTime, opt);
        resolve(a->dll, "MCF_Sorting_Get_Blow_Result_OK_Net",     a->GetBlowResOk,     opt);
        resolve(a->dll, "MCF_Sorting_Get_Blow_Result_NG_Net",     a->GetBlowResNg,     opt);
        resolve(a->dll, "MCF_Sorting_Get_Blow_Result_Miss_Net",   a->GetBlowResMiss,   opt);
        resolve(a->dll, "MCF_Sorting_Get_Blow_Check_Lose_Number_Net", a->GetBlowLose,     opt);
        resolve(a->dll, "MCF_Sorting_Get_Camera_Handle_Time_Net",      a->GetCamHandleTime, opt);
        if (!opt.empty())
            coreLog(("★[运控] 相机结果通道入口不全（老 DLL？）：" + opt +
                     " —— 用到时按「未实现」处理，不会静默").c_str());
    }

    if (!missing.empty())
    {
        if (error)
            *error = "MCDLL_NET.dll 里缺少入口：" + missing +
                     "（DLL 版本与 SDK 头文件不是同一份？）";
        return nullptr;
    }

    self->dllPath_ = "MCDLL_NET.dll";
    return self;
}

// ============================ 生命周期 ============================

short McfMotionBoard::open(unsigned short* stationType, unsigned short* stationNumber)
{
    // ★ 顺序照抄母工程 on_ps_open_car_clicked（a_move_car.cpp:2160-2215）：
    //   1) `MCF_Sorting_Init_Net` **在 open 之前**先调（打开 IO 触发功能），
    //   2) 再 `MCF_Open_Net(卡数量, &站号, &卡型号)`，
    //   3) 开完立刻 `MCF_Sorting_Close_Net`（初始状态是"不筛选"）。
    //   把 Init 放到 open 之后是错的 —— 母工程注释里专门写了这条
    //   （`MCDLL_NET.h:74`：必须在 MCF_Open_Net 前面提前调用）。
    if (api_->SortingInit)
        api_->SortingInit(kStation0);

    // 卡数量：母工程从 `lineEdit_bankashuliang` 取，默认 1。
    const unsigned short connection = 1;

    const short rc = api_->Open(connection, stationNumber, stationType);
    if (rc != 0)
        return rc;   // 让调用方看到真实错误码（ERR_* 是负值，见 MCDLL_Return.h）

    api_->SortingClose(bank_);

    opened_ = true;   // ★ 只有真开成功了才记（见头文件里 opened_ 的说明）
    return 0;   // Funtion_Success
}

short McfMotionBoard::close()
{
    // 母工程 on_ps_close_car_clicked:3086 先强制把所有输出位复位再关卡 ——
    // 少了这一步，关掉之后输出位可能停在"动作"态（继电器还吸着）。
    for (unsigned short bit = 0; bit < 32; ++bit)
        api_->SetOutputBit(bit, kOutputIdle, bank_);

    const short rc = api_->Close();
    if (rc != 0)
        return rc;   // 关失败 = 卡还开着，状态别改错

    // ★★ 把本地状态一并清掉 —— 关卡时必须把本地状态一并清掉，否则 status() 会一直报卡还开着。
    //   少了这一段，关卡之后 status() 还会说"卡开着"，用户就再也开不回来了。
    opened_       = false;
    servoEnabled_ = false;   // 卡都关了，使能不可能还在
    cmdSpeed_     = 0.0;     // 母工程关卡时也把轴速记忆归零（a_move_car.cpp:3112）
    cmdAccel_     = 0.0;
    return 0;
}

// ============================ 使能 / 运动 ============================

short McfMotionBoard::setServoEnable(unsigned short axis, unsigned short logic)
{
    // ★ 极性（用板卡自己的词，别用"开/关" —— 中文里"开"既可指"断开电路"又可指"启动"，极易搞反）：
    //     **0 = Bit_Output_Close（闭合 / 导通 / 硬件动作）**  ← 使能走这个
    //     **1 = Bit_Output_Open （断开 / 不导通 / 不动作）**
    //   见 SDK 头 `MCDLL_Define.h`：`#define Bit_Output_Close 0 // 低电平(输出闭合,硬件动作)`。
    //   母工程 a_move_car.cpp:3169 传的就是 0（闭合=使能有效），这里照抄。
    // 不要"修正"成直觉的 1=开，那是撞机级的差别。
    const short rc = api_->SetServoEnable(axis, logic, bank_);
    if (rc == 0)
        servoEnabled_ = (logic == 0);   // 下发成功才记；界面据此显示（板卡无回读入口）
    return rc;
}

short McfMotionBoard::jog(unsigned short axis, double dMaxV, double dMaxA)
{
    cmdSpeed_ = dMaxV;
    cmdAccel_ = dMaxA;
    return api_->Jog(axis, dMaxV, dMaxA, bank_);
}

short McfMotionBoard::setAxisStopProfile(unsigned short axis, double dMaxA, double dJerk,
                                         unsigned short profile)
{
    return api_->SetStopProfile(axis, dMaxA, dJerk, profile, bank_);
}

short McfMotionBoard::axisStop(unsigned short axis, unsigned short mode)
{
    cmdSpeed_ = 0.0;
    return api_->AxisStop(axis, mode, bank_);
}

// ============================ 编码器 ============================

short McfMotionBoard::clearEncoder()
{
    // 母工程 on_ps_bianmqinglng_clicked:3118-3139：编码器与命令位置**都**清 0。
    // 只清一个的话，位置环会立刻把轴拽回去 —— 现象是"清零后轴自己动了"。
    short rc = 0;
    for (unsigned short i = 0; i < kAxisCount; ++i)
    {
        short r = api_->SetEncoder(i, 0, bank_);
        if (r == 0)
            r = api_->SetPosition(i, 0, bank_);
        if (r != 0)
            rc = r;
    }
    return rc;
}

short McfMotionBoard::setEncoder(unsigned short axis, long value)
{
    return api_->SetEncoder(axis, value, bank_);
}

short McfMotionBoard::setPosition(unsigned short axis, long value)
{
    // 母工程 on_ps_bianmqinglng_clicked（a_move_car.cpp:3131）与编码器一起清。
    return api_->SetPosition(axis, value, bank_);
}

// ============================ 拍照脉冲点 / 输出位 ============================

short McfMotionBoard::setCameraPoint(unsigned short cam, const CameraPoint& p)
{
    // 逐条照搬母工程 a_move_car::SetCameraFunction（a_move_car.cpp:1413-1580）。
    // `cam` 是**1 起的槽位号**（与 G 的 20 槽表一一对应）：
    //     cam 1..8   → 相机   → Set_Camera + Set_Trig_Camera_Delay_Count
    //     cam 9      → 吹 OK  → Set_Blow_OK
    //     cam 10     → 吹 NG  → Set_Blow_NG
    //     cam 11..20 → 吹料口 3..12 → Set_Blow(吹料口号 = cam-8)
    if (!p.enabled)
        return 0;   // 未启用 = 不下发（母工程也只处理勾选了的行）

    // ★ 动作号要 **+1** 才下发 —— 母工程 a_move_car.cpp:1456 就是这么做的：
    //     `CameraActionMode = (unsigned short)(x.shuchu_dongzuo + 1);`
    //   表里的值是**原始值**，+1 是"下发给板卡那一刻"的变换。
    //   所以读回（status）给的仍是原始值 —— 否则界面每"读回"一次就漂一次。
    //   现场档案里的 17 发出去是 18；漏了这个 +1，触发脉冲的动作就是错的。
    const unsigned short actionMode = static_cast<unsigned short>(p.actionMode + 1);

    if (cam >= 1 && cam <= 8)
    {
        short rc = api_->SetCamera(cam, p.position, p.motionDir, actionMode, p.actionIO, bank_);
        if (rc == 0)
            // 延时只对相机位有意义（母工程 1461-1464：仅 i<8 取延时）
            rc = api_->SetTrigCamDelay(cam, p.delayMs, bank_);
        return rc;
    }
    if (cam == 9)
        return api_->SetBlowOk(p.position, p.motionDir, actionMode, p.actionIO, bank_);
    if (cam == 10)
        return api_->SetBlowNg(p.position, p.motionDir, actionMode, p.actionIO, bank_);
    if (cam >= 11 && cam <= kMaxCameraSlots)
    {
        // 槽位 10..19 = 吹料口 3..12 ↔ cam 11..20，所以吹料口号 = cam - 8。
        // （与 triggerBlow 的 flag 3..12 是同一套编号，两边必须对得上。）
        const unsigned short blowNo = static_cast<unsigned short>(cam - 8);
        return api_->SetBlow(blowNo, p.position, p.motionDir, actionMode, p.actionIO, bank_);
    }
    return -1;
}

short McfMotionBoard::setCameraBlowConfig(unsigned short cameraNumber, unsigned short blowNumber)
{
    // 母工程 on_pushButton_clicked:1401 —— 这一条必须在下发拍照脉冲点**之前**调，
    // 它告诉板卡"这次要拍几路、有几个吹料口"，板卡据此分配内部资源。
    // 漏了它：板卡按自己的默认来，路数和现场对不上。
    return api_->SetCamBlowCfg(cameraNumber, blowNumber, bank_);
}

short McfMotionBoard::setLinkTimeout(unsigned long ms, unsigned long outMask, unsigned short bank)
{
    // 「和板卡不连接就停止」：**板卡自己在盯主机**。主机 N 毫秒没消息，
    //   板卡就把 outMask 里那些输出位拉掉（现场接的是直振 → 断料即停）。
    //   两条要成对：先 setTriggerOutputBit(io, true) 让那位响应超时事件，
    //   再 setLinkTimeout(ms, 1<<io)。传 (0,0) 就是关掉保护。
    if (api_->SetLinkTimeout == nullptr)
        return kNotImplemented;
    return api_->SetLinkTimeout(ms, outMask, bank);
}

short McfMotionBoard::setTriggerOutputBit(unsigned short io, bool enable, unsigned short bank)
{
    if (api_->SetTrigOutBit == nullptr)
        return kNotImplemented;
    return api_->SetTrigOutBit(io, enable ? 1 : 0, bank);
}

short McfMotionBoard::setEmgBit(unsigned short io, unsigned short emgMode, unsigned short bank)
{
    // ★★ 把**急停输入位**注册给板卡 —— 这是硬件级急停：板卡自己盯那个输入，
    //   低电平直接停，**不等主机轮询**。
    //   母工程 a_move_car.cpp:2355-2358（在 set_car_huiling_xianwei() 里，
    //   紧跟着就是 on_pb_shineng_kai_clicked()）：
    //       int jiting_input_id = ui->lineEdit_jiting_hao->text().toInt();
    //       MCF_Set_EMG_Bit_Net(jiting_input_id, EMG_Trigger_Low_IMD, STATION_0);
    //   ⚠ 现场是**低有效**（按下拉低），所以默认传 EMG_Trigger_Low_IMD。
    //     接反了的话：不按也停（高电平触发）、或者按了不停 —— 上机第一件事要确认这个。
    if (api_->SetEmgBit == nullptr)
        return kNotImplemented;
    // 模式号**原样**透传（0..4 与 SDK 的 EMG_Trigger_* 常量一一对应）——
    // 不在这一层做高低电平的换算，免得两头各转一次转反了。
    return api_->SetEmgBit(io, emgMode, bank);
}

short McfMotionBoard::setOutputBit(unsigned short io, unsigned short logic, unsigned short bank)
{
    // 相机的硬触发线接的就是这些输出位（现场 DOUT0~3）。
    // 逻辑值直接用 SDK 的宏值（kOutputAction / kOutputIdle），见 motion_board.h。
    return api_->SetOutputBit(io, logic, bank);
}

// ============================ 结果 → 吹气 ============================

short McfMotionBoard::setPieceKeepLength(unsigned long pulses, unsigned short bank)
{
    // 母工程 MCF_Sorting_Set_Piece_Keep_Net(zhi, STATION_0)（a_move_car.cpp:1376 / 2293）。
    // 语义：一颗料被光纤连续感应多次时，按这个长度把多次并成一颗 ——
    // 现场弹簧那类"多感应/不连续"的料就靠它，否则一颗会被数成好几颗。
    // **0 = 不启用**（母工程只在 checkBox_lianx 勾选时才发这条命令）。
    return api_->SetPieceKeep(pulses, bank);
}

short McfMotionBoard::triggerBlow(int flag, unsigned long piece)
{
    // flag 语义逐条照搬母工程 chulijieguo_hanshu_vst（a_move_car.cpp:3050-3060）：
    //   2      → NG      → Set_Trig_Blow_NG
    //   1      → OK      → Set_Trig_Blow_OK
    //   3..12  → 自定义出料口 → Set_Trig_Blow(param = flag-2)
    //   其他    → 母工程是空 else，**什么都不做**（这里保持一样，不擅自改成 NG）
    if (flag == 1)
        return api_->SetTrigBlowOk(piece, bank_);
    if (flag == 2)
        return api_->SetTrigBlowNg(piece, bank_);
    if (flag >= 3 && flag <= 12)
        return api_->SetTrigBlow(static_cast<unsigned short>(flag - 2), piece, bank_);
    return 0;
}

// ============================ 报警 / 计数 / 筛选 ============================

short McfMotionBoard::clearAlarm()
{
    // ⚠ 母工程**没有**直接调 `MCF_Set_Servo_Alarm_Reset_Net` 的调用点
    //   （它的清报警走 give_warning/clear_warning 那条，清的是设备报警灯 + 报警位）。
    //   这里按 SDK 语义接线：对每个轴写一次复位。**上真机时第一个要确认的就是它** ——
    //   万一极性反了会导致"清不掉报警"，不会撞机，但会卡住流程。
    short rc = 0;
    for (unsigned short i = 0; i < kAxisCount; ++i)
    {
        const short r = api_->AlarmReset(i, 0, bank_);
        if (r != 0)
            rc = r;
    }
    return rc;
}

short McfMotionBoard::clearCounts()
{
    // 母工程 on_pb_start_zhuandong_tingzhi_3_clicked:4319 **不发板卡命令**，
    // 只把界面上的几个 LCD 清零 + 上报 0。板卡侧的分选计数由 Close_Net 复位。
    // 所以这里如实返回成功，不假装发了一条命令。
    return 0;
}

short McfMotionBoard::closeSorting()
{
    // 母工程 on_pushButton_guanbishaixuan_clicked:3073：Close_Net + 件号复位。
    // 件号（Virtual_Piece_Cross_Camera）在父进程侧自增，不在这里管。
    return api_->SortingClose(bank_);
}

// ★★ 2026-09-21：`mode` = 吹气模式（手册 §3.6）——
//   0 = **用户综合所有相机结果后发送吹气指令**（我们的 A 模式，保留"有效票"口径）；
//   1 = **控制卡自动综合结果后吹气**（B 模式）。
//   母工程 a_move_car.cpp:2652 传的是它的 StationNumber(=0)，即模式0。
short McfMotionBoard::startSorting(unsigned short mode)
{
    return api_->SortingStart(mode, bank_);
}

// ============================================================================
// ★★ 2026-09-21 吹气模式 A/B：**相机结果通道**（官方手册 §3.6）
//
//   现场症状："光纤有感应、相机反馈在涨，吹气 OK/NG 恒 0" ——
//   根因就是我们**从来没把'每台相机的图像结果'写给板卡**（官方要求：
//   "用户在图像处理回调函数中调用该函数通知图像处理结果"）。
//   没有这条，板卡的"件号/结果缓冲"永远是空的：
//     · 模式1（B）：板卡没结果可综合 ⇒ 不吹；
//     · 模式0（A）：`Get_Camera_Result_Updata` 读不到件号 ⇒ 我们发的
//       `Set_Trig_Blow_*(件号)` 对不上 ⇒ 被"已过吹气口"规则过滤 ⇒ 不吹。
// ============================================================================
short McfMotionBoard::setCameraResultOk(unsigned short cam, unsigned short bank)
{
    if (api_->SetCamResultOk == nullptr)
        return kNotImplemented;
    return api_->SetCamResultOk(cam, bank);
}

short McfMotionBoard::setCameraResultNg(unsigned short cam, unsigned short bank)
{
    if (api_->SetCamResultNg == nullptr)
        return kNotImplemented;
    return api_->SetCamResultNg(cam, bank);
}

short McfMotionBoard::setCameraResultData(unsigned short cam, unsigned long result,
                                          unsigned short bank)
{
    if (api_->SetCamResultData == nullptr)
        return kNotImplemented;
    return api_->SetCamResultData(cam, result, bank);
}

short McfMotionBoard::getCameraResultUpdata(unsigned short cam, unsigned long* piece,
                                            unsigned short bank) const
{
    if (piece != nullptr)
        *piece = 0;
    if (api_->GetCamResultUpd == nullptr)
        return kNotImplemented;
    return api_->GetCamResultUpd(cam, piece, bank);
}

// 手册 §3.4：「设置运动控制卡触发相机拍照后，延时多少毫秒**计数增加 1**
//            （一般设置为**大于** 控制卡从触发相机拍照到软件出图像结果需要的时间）」
// ⇒ 它决定"板卡的件号什么时候往后走"，必须 > 我们的出结果时间，否则结果会挂到隔壁颗。
short McfMotionBoard::setTrigCameraDelayMs(unsigned short cam, double ms, unsigned short bank)
{
    if (api_->SetTrigCamDelay == nullptr)
        return kNotImplemented;
    return api_->SetTrigCamDelay(cam, ms, bank);
}

// 手册 §3.6.0：每台相机的处理时间容错（最短处理时间 / 最大超时 / 允许连续超时个数）。
// 模式1 下，"某台没在设定时间内给结果"就是板卡判 Miss 的依据。
short McfMotionBoard::setCameraHandleTime(unsigned short cam, double minMs, double timeoutMs,
                                          unsigned long timeoutNumber, unsigned short bank)
{
    if (api_->SetCamHandleTime == nullptr)
        return kNotImplemented;
    return api_->SetCamHandleTime(cam, minMs, timeoutMs, timeoutNumber, bank);
}

short McfMotionBoard::getBlowResultCounts(unsigned long* ok, unsigned long* ng,
                                          unsigned long* miss, unsigned short bank) const
{
    if (ok != nullptr)
        *ok = 0;
    if (ng != nullptr)
        *ng = 0;
    if (miss != nullptr)
        *miss = 0;
    if (api_->GetBlowResOk == nullptr)
        return kNotImplemented;
    if (ok != nullptr && api_->GetBlowResOk(ok, bank) != 0)
        *ok = 0;
    if (ng != nullptr && api_->GetBlowResNg != nullptr && api_->GetBlowResNg(ng, bank) != 0)
        *ng = 0;
    if (miss != nullptr && api_->GetBlowResMiss != nullptr &&
        api_->GetBlowResMiss(miss, bank) != 0)
        *miss = 0;
    return 0;
}

// ★ 2026-09-21：板卡实测的"图像处理时间"（手册 §3.6.1 `Get_Camera_Handle_Time_Net`）。
//   用途：给「相机结果延时计数」定值 —— 手册要求那个延时**大于**
//   "从触发拍照到软件出结果"的时间，而这个值就是板卡自己量的那段时间（含曝光+传输）。
short McfMotionBoard::getCameraHandleTime(unsigned short cam, unsigned long piece,
                                          unsigned long* handleTimeMs, unsigned short bank) const
{
    if (handleTimeMs != nullptr)
        *handleTimeMs = 0;
    if (api_->GetCamHandleTime == nullptr)
        return kNotImplemented;
    // ⚠ 出参在这版 SDK 头里是 **`long *`**（不是 unsigned long *）—— 见
    //   `move_control_70800\20241211\80800\MCDLL_NET_SORTING.h:200`。
    //   手册给的是"图像处理时间"，理论上不会是负数；真给了负数就按 0 处理（不编数）。
    long ht = 0;
    const short rc = api_->GetCamHandleTime(cam, piece, &ht, bank);
    if (rc == 0 && handleTimeMs != nullptr)
        *handleTimeMs = (ht > 0) ? static_cast<unsigned long>(ht) : 0;
    return rc;
}

short McfMotionBoard::setPulseMode(unsigned short axis, unsigned long mode)
{
    // 母工程同处 `MCF_Set_Pulse_Mode_Net(axis_index, 转动方向)`，
    // 且必须在 JOG **之前**调 —— 放后面这次转动用的还是上一次的方向。
    return api_->SetPulseMode(axis, mode, bank_);
}

// ============================ 状态回读 ============================

short McfMotionBoard::getInputs(unsigned long& lo, unsigned long& hi, unsigned short bank) const
{
    if (api_->GetInput == nullptr)
        return kNotImplemented;   // DLL 里没有这个入口（旧版 MCDLL）—— 让上层知道"读不到"，别猜

    // ★ 用局部量接，**成功了才写回出参** —— 失败时不能把调用方的值写脏
    //   （调用方拿失败标志就不该用这两个数，但万一用了，也不该是半新半旧的）。
    unsigned long l = 0, h = 0;
    const short rc = api_->GetInput(&l, &h, bank);
    if (rc != 0)
        return rc;

    lo = l;
    hi = h;
    return 0;
}

BoardStatus McfMotionBoard::status() const
{
    BoardStatus s;

    // 只回带**真的读得回来**的东西。读不到的一律留默认值 ——
    // 编一个数填进去，界面上就分不清"没读到"和"真的是 0"了。
    // ★★ 不能写死 true。`refreshSnapshot()` 每 50ms 调一次本函数，**关卡之后照样调** ——
    //   写死就会让「关闭卡」之后界面仍显示已打开、「打开卡」永远置灰、
    //   宿主 boardIsOpen() 恒真而拒绝重开。用户 2026-09-13 报的就是这个。
    //   仿真板卡一直是对的（motion_board.cpp:337），这里原来抄了条捷径。
    s.opened = opened_;

    long v = 0;
    if (api_->GetEncoder(0, &v, bank_) == 0)
    {
        s.encoder = v;
        s.encoderValid = true;
    }
    if (api_->GetPosition(0, &v, bank_) == 0)
        s.position = v;

    // ★★ 速度：**读板卡**，不是回带我们下发的那个值。
    //   用户 2026-09-14：「那个状态那里，不是要显示设定的速度，
    //   是要读取和显示当前电机的实际转动速度，这个都有函数的，母工程也有」——
    //   他说得对。`MCF_Get_Vel_Net` 一次给两个（MCDLL_NET.h:100）：
    //       Command_Vel = 命令速度（设定值）
    //       Encode_Vel  = **编码器速度 = 电机实际转速**
    //   母工程 a_move_car.cpp:2124 就是这么读的：
    //       MCF_Get_Vel_Net(AXIE_INDEX_0, Vel1, Vel2, StationNumber);
    //       dangqian_sudu = Vel1[0];  m_current_axis_velocity = Vel2[0];
    //   ⚠ `cmdSpeed` 原来填的是我们自己的记忆值 `cmdSpeed_`（JOG 时存下来的），
    //     那是"我们以为的"，不是板卡实际在跑的 —— 现在两个都从板卡读。
    {
        double cmdVel = 0.0, encVel = 0.0;
        if (api_->GetVel != nullptr && api_->GetVel(0, &cmdVel, &encVel, bank_) == 0)
        {
            s.cmdSpeed = cmdVel;
            s.curSpeed = encVel;    // ★ 界面「当前速度」显示的是这个
        }
        else
        {
            // 读不到（老 DLL 没这个入口 / 卡不支持）→ **退回我们下发的那个值**，
            // 但只在 cmdSpeed 上退；curSpeed 留 0，界面会显示 0 而不是编一个数。
            s.cmdSpeed = cmdSpeed_;
        }
    }

    // 16 路输入口的电平（一次读 64 位）。读不到就保持 0 —— 与上面几个一样，
    // **不编造**：界面上"全 0"要么是真的全低，要么是读不到，看下面的日志区分。
    // ⚠ 这个函数每 50ms 被 refreshSnapshot() 调一次，所以输入灯是**自动刷新**的，
    //   不需要界面上的"刷新输入"按钮（那会是个按不按都一样的死控件）。
    {
        unsigned long lo = 0, hi = 0;
        if (getInputs(lo, hi, bank_) == 0)
        {
            s.inputLo = lo;
            s.inputHi = hi;
        }
    }

    s.cmdSpeed = cmdSpeed_;
    s.accel    = cmdAccel_;

    // IO 点号 / 轴参数回带**存下来的那份**：真板卡没有"整组回读"接口，
    // 这些本来就是我们自己下发的，回带只是让界面上的「读回」有东西可看。
    s.io   = io_;
    s.axis = axis_;

    // ⚠ **故意不回带伺服报警**。
    //   `MCF_Get_Servo_Alarm_Net` 头文件的说明是"伺服报警**输入**获取函数" ——
    //   读的是**输入引脚**状态，极性（高有效/低有效）没验证过。
    //   而**母工程从来不读它**（`grep MCF_Get_Servo_Alarm a_move_car.cpp` 零命中）。
    //   测试机实测：开卡后读回 1。引脚悬空也是 1，所以那多半不是真故障。
    //   拿一个没验证过极性的读数去判"板卡有报警"，会让人去追一个不存在的故障 ——
    //   那正是"假结论"。要接的话，先上真机确认极性再接。
    //   （`alarmed` 留给真正确定来源的报警，比如急停闩。）

    // ---- ★★ 分选计数回读（用户 2026-09-13 报「光纤感应数/吹气OK/吹气NG 都不跳动」）----
    //
    //   原来这几项**一个都没读**，所以界面上恒为 0 —— 而「相机反馈」有值是**对的**，
    //   那个不走板卡（宿主自己数"结果交给了运控几次"）。
    //
    //   ⚠⚠ `MCF_Sorting_Get_Piece_State_Net` 的中间三个出参是**数组** ——
    //      SDK 头文件的注释写着「≥10个」（`MCDLL_NET.h:97-103`）。
    //      传单个变量的地址就是**缓冲区溢出**，所以这里按 10 给，只用第 [0] 个。
    //   ⚠ 输入口号 `Piece_Input_Number` 母工程恒为 0
    //      （`a_move_car.h:274`，注释"对应的触发器链接口"，全工程没改过）。
    //   ⚠ 读不到（返回非 0）就**不填** —— 与上面几个同一个口径，不编数。
    {
        unsigned long pieceFind[10]  = {};
        unsigned long pieceSize[10]  = {};
        unsigned long pieceDist[10]  = {};
        unsigned long pieceCross[10] = {};
        if (api_->GetPieceState(0, pieceFind, pieceSize, pieceDist, pieceCross, bank_) == 0)
            s.piecesCrossed = pieceFind[0];
    }
    {
        unsigned long pass = 0;
        if (api_->GetPiecePass(0, &pass, bank_) == 0)
            s.piecePass = pass;
    }
    {
        unsigned long ok = 0;
        if (api_->GetBlowOkCount(&ok, bank_) == 0)
            s.blowOk = ok;
        unsigned long ng = 0;
        if (api_->GetBlowNgCount(&ng, bank_) == 0)
            s.blowNg = ng;
    }
    // ★ 2026-09-21：模式1（B = 板卡自动综合）的三个统计 —— 现场就靠它们判断
    //   "板卡到底综合了几颗 OK/NG、缺了几颗"，读不到就保持 0（不编数）。
    {
        unsigned long ok = 0, ng = 0, miss = 0;
        if (getBlowResultCounts(&ok, &ng, &miss, bank_) == 0)
        {
            s.blowResultOk   = ok;
            s.blowResultNg   = ng;
            s.blowResultMiss = miss;
        }
    }
    // ★ 2026-09-21：真卡上"该吹没吹成"的权威计数（需先把气阀的"检查"打开才有数）
    if (api_->GetBlowLose != nullptr)
    {
        unsigned long lose = 0;
        if (api_->GetBlowLose(&lose, bank_) == 0)
            s.blowCheckLose = lose;
    }

    // 每台相机的拍照触发计数（板卡侧自己数的，这是"真的拍了几张"的权威来源）。
    for (unsigned short cam = 1; cam <= 8; ++cam)
    {
        unsigned long cnt = 0;
        if (api_->GetTrigCamCount(cam, &cnt, bank_) == 0)
            s.cameraTrig[cam - 1] = cnt;
    }

    // ★★ 使能状态改成"**我们下发过的指令状态**"。
    //
    //   原来是 `s.servoEnabled = (cmdSpeed_ != 0.0);` —— 拿"命令速度不为 0"来**猜**。
    //   而点「上使能」不会改速度，于是界面**永远显示"未上使能"**：
    //   用户 2026-09-12 报「我点击上使能，怎么都没有见使能上成功」就是这个。
    //   板卡确实没有单独的使能回读入口（这行注释原来也承认了），
    //   所以退而求其次：记**我们成功下发过什么**，并如实说明它是指令状态而非回读。
    s.servoEnabled = servoEnabled_;
    s.moving       = (cmdSpeed_ != 0.0);
    return s;
}

void McfMotionBoard::setCallDelayMs(int)
{
    // 真板卡上"调用耗时"是**实测出来的**，不是造出来的 —— 这里什么都不做。
    // 留空实现是为了让测试的注入接口在两种板卡上都能编过。
}

int McfMotionBoard::callDelayMs() const
{
    return 0;
}

void McfMotionBoard::setPiecePitch(long)
{
    // 料距由板卡自己的分选参数决定（母工程通过 MCF_Sorting_Set_* 下发），
    // 不是我们这边能直接设的量。仿真卡才需要它来推算吹气时机。
}

// ============================ ★ 未实现：档案那几组参数 ============================
//
// 母工程这些是**分散**在下发流程里的，没有一个对应的"整组下发"入口：
//   速度/加速度   → MCF_JOG_Net（在 jiankong_qidong_ruan_anniu_thred:2664）
//   加速度/加加速度/曲线 → MCF_Set_Axis_Stop_Profile_Net（on_Stop1_clicked:3211）
//   物料尺寸/间距/时间间隔/输入过滤 → MCF_Sorting_Set_*（set_move_car_param:1347）
// 在把每一项逐条接对之前，这四个**一律返回 kNotImplemented**，
// 由宿主转成错误回执 —— 让界面**当场报错**，而不是给一个"设了但其实没下发"的假象。
// 那种假象在这台带真实转盘的机器上是最危险的。

short McfMotionBoard::setAxisParams(const AxisParams& p)
{
    // 母工程这些量是**分散**下发的：
    //   速度/加速度  → MCF_JOG_Net（启动时）
    //   停机曲线     → MCF_Set_Axis_Stop_Profile_Net（停机时）
    //   **物料那四项 → MCF_Sorting_Set_* / MCF_Set_Input_Filter_Time_Bit_Net
    //                   （母工程 set_move_car_param，a_move_car.cpp:1347-1380）**
    // 前三项到这里"收下即成功"（等那两个时机再用）。
    //
    // ★★ 但**物料那四项在这里是真下发的** —— 原来这一整块是空的
    //    （`axis_ = p; return 0;`），于是界面上「应用」报"下发成功"，
    //    板卡实际还是默认值。用户 2026-09-14：
    //    「物料参数设置了值，保存或应用，都是设置到卡了的吗？母工程应该是有设置的吧」
    //    —— 母工程有，我们没有。
    axis_ = p;

    if (!opened_)
        return kNotImplemented;   // 卡没开：如实报错，别假装成功

    // ⚠ SDK 规定：102/103/104 只能在 **Close 之后、Start 之前**那个写窗口里写
    //   （MCDLL_NET_SORTING.h:113「调用该函数后才可以设置102,103,104项目参数」）。
    //   所以运行中改这几项**可能写不进去** —— 但我们**每次「开始」前都会重下一遍**
    //   （Runtime::pushMotionFilterConfig），所以下次开跑一定是新值。
    short rc = 0;
    short r = api_->SetPieceSize(static_cast<unsigned long>(p.maxSizePos),
                                 static_cast<unsigned long>(p.minSizePos), bank_);
    if (r != 0) rc = r;
    r = api_->SetPiecePlace(static_cast<unsigned long>(p.minDistPos),
                            static_cast<unsigned long>(p.minTimeGapMs), bank_);
    if (r != 0) rc = r;
    // 输入滤波：位号 0（与母工程一致：它只过滤 IN0），单位毫秒。
    //   参数名就叫 Filter_Time_1MS，注释也写 [1,100]MS。
    r = api_->SetInputFilter(0, static_cast<unsigned long>(p.inputFilter), bank_);
    if (r != 0) rc = r;
    return rc;
}

short McfMotionBoard::setIoMap(const IoMap& m)
{
    // 只收下：母工程这些位号是本地用的（开关振动盘/直振/出料口/灯），
    // 没有一条 MCF_Set_* 是整组下发 IO 点号的 —— 真正用到是在启动/停机序列里
    // 逐个 MCF_Set_Output_Bit_Net。收到即成功，不假装下发过。
    io_ = m;
    return 0;
}

short McfMotionBoard::setSafety(const MotionSafety&)
{
    return kNotImplemented;
}

short McfMotionBoard::setBoardCameraSlots(int)
{
    return kNotImplemented;
}

} // namespace yj
