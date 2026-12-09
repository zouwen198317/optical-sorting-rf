#pragma once

// 运控参数档案 `motion_control_archive.csv` 的读取。
//
// 格式是从测试机上的现场工程逐字节读出来的，完整说明见
// `docs/运控参数档案_motion_control_archive格式.md`。要点：
//
//   5 列：record_type,model_name,scope,key,value
//   record_type ∈ { meta, model, axis, device, ui }
//     model/base      —— name、xiangjishu(板卡槽位数)
//     model/io_input  —— **6 个**输入点号（单步/复位/急停/来料感应/启动/停止）
//                        ⚠ 母工程的 CSV 里还有第 7 个键 `yanshitingzhi`，但它存的
//                          不是点号、而是**「延时停机秒数」**（见 a_move_car.cpp:942）。
//                          我们原来把它当点号了，2026-09-15 已删除。
//                          ⚠ 解析是**按 CSV 的键走 map** 的，所以再遇到那个键也只是
//                            多进 map 一项，**不影响读档**（而且 `ioInput` 目前无人消费）。
//     model/io_output —— 6 个输出点号（出料/红黄绿灯/进料/振动盘）
//     axis/<n>        —— 15 个轴参数（速度/加速度/加加速度/物料尺寸间距/…）
//     device/<n>      —— ★ 20 槽位的拍照脉冲点位表
//     ui/<类别>       —— 界面控件状态（母工程"控件名当键"的产物）
//
// ⚠ 两条别踩的：
//   1. `xiangjishu` 是**板卡槽位数**（现场 20），不是"现场有几台相机"。
//      真台数 = device 段里 if_enable=1 且槽位 < 8 的个数。
//   2. `ui` 段是按控件 objectName 存的，新工程**按字段名映射，不按控件名** ——
//      不要照抄母工程那套"读回来往控件里回填"。

#include <map>
#include <string>
#include <vector>

namespace yj {

// 槽位划分（与 a_move_car.ui 的 20 列表头一致）
inline constexpr int kArchiveCameraSlots = 8;    // 槽位 0..7  = 相机位
inline constexpr int kArchiveBlowSlotOk  = 8;    // 槽位 8     = OK（吹料口1）
inline constexpr int kArchiveBlowSlotNg  = 9;    // 槽位 9     = NG（吹料口2）
inline constexpr int kArchiveBlowSlots   = 12;   // 槽位 8..19 = 吹料口 1..12
inline constexpr int kArchiveSlotCount   = 20;

// 一个槽位的拍照脉冲点（对应 device 段一行组）
struct ArchiveDevice {
    bool   enabled    = false;
    long   position   = 0;     // shebei_weizhi  脉冲点位
    int    motionDir  = 0;     // yundong_fangxia
    int    actionIO   = 0;     // shuchu_weihao  输出位号
    int    actionMode = 0;     // shuchu_dongzuo 输出动作
    double delayMs    = 0.0;   // yanshi
};

// 一个轴的参数（对应 axis 段）
struct ArchiveAxis {
    int    axisIndex     = 0;
    int    stationIndex  = 0;    // zhanhao_index 站号(板卡序号)
    int    stopCurve     = 0;    // m_tingzhi_quxian  0=T型 1=S型
    int    posMode       = 0;    // weizhi_mode  0=绝对 1=相对
    double initSpeed     = 0.0;  // chushi_sudu
    double runSpeed      = 0.0;  // yunxing_sud      (现场 30000)
    double accel         = 0.0;  // jia_sudu         (现场 50000)
    double jerk          = 0.0;  // jiajia_sudu      (现场 500000)
    double endSpeed      = 0.0;  // jiesu_sudu       (现场 500000)
    int    motionDir     = 0;    // zhuandongfangxia
    long   maxSizePos    = 0;    // MaxSizePosition  物料最大尺寸(脉冲)  (现场 10000000)
    long   minSizePos    = 0;    // MinSizePosition  物料最小尺寸(脉冲)  (现场 20)
    long   minDistPos    = 0;    // Min_DistancePosition 物料间最小间距 (现场 50)
    int    minTimeGapMs  = 0;    // Min_Time_Interval    物料间最小时间间隔 (现场 1)
    int    inputFilter   = 0;    // IN_IO_0_guolv    输入口 0 的传感器过滤
};

struct MotionArchive {
    std::string modelName;

    // model/base
    int boardCameraSlots = kArchiveSlotCount;   // xiangjishu —— 板卡槽位数，不是相机台数

    // model/io_input 与 model/io_output：键就是 CSV 里的名字，值就是点号
    std::map<std::string, int> ioInput;
    std::map<std::string, int> ioOutput;

    // axis 段（现场只有轴 0 是活的，但结构上可以有多个）
    std::vector<ArchiveAxis> axes;

    // device 段：固定 20 个槽位，下标就是槽位号
    std::vector<ArchiveDevice> devices;

    // ui 段：控件名 → 值。**只作参考**，新工程按字段名映射，别按控件名回填。
    std::map<std::string, int> uiState;

    // ---- 派生 ----
    // 真正启用的相机台数（device 里 enabled 且槽位 < 8 的个数）
    int enabledCameraCount() const;
    // 真正启用的吹料口数（槽位 8..19 里 enabled 的个数）
    int enabledBlowCount() const;
    // 轴 0 的便利访问（现场只用轴 0）
    const ArchiveAxis* axis0() const;
};

// 读一份档案。文件不存在/格式不对返回 false 并写 err。
bool loadMotionArchive(const std::string& csvPath, MotionArchive& out, std::string* err);

} // namespace yj
