#pragma once

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/frame.h"
#include "core/image_transform.h"

namespace yj {

// 触发模式。数值与母工程 set_state_tr / G 的 core/camera.h 一致，别改。
enum CameraTriggerMode {
    TR_CONTINUE_MODE = 0,   // 连续
    TR_SOFT_MODE     = 1,   // 软触发
    TR_HARD_MODE     = 2,   // 硬触发
};

// 触发输入类型。数值刻意与参考工程 aoi_platform_imgui 的
// src/camera_backend.h 保持一致，方便两边配置对齐。
enum CameraTriggerInputType {
    CAM_TRIG_NEG_EDGE   = 1,
    CAM_TRIG_LOW_LEVEL  = 2,
    CAM_TRIG_POS_EDGE   = 3,
    CAM_TRIG_HIGH_LEVEL = 4,
};

enum CameraAwbOperation {
    CAM_AWB_OFF        = 0,
    CAM_AWB_ONCE       = 1,
    CAM_AWB_CONTINUOUS = 2,
};

struct CameraConfig {
    std::string name;
    std::string vendor = "海康";
    std::string serial;
    bool hasOutput   = false;   // 带输出相机：触发统计并给运控发 OK/NG（第 3/7 条）
    int  width       = 640;
    int  height      = 480;

    // ---- 采集模式 ----
    // triggerEnabled=false → 连续采集（相机自己按 frameRate 走）
    // triggerEnabled=true  → 触发采集，帧由脉冲决定；两种模式**走的是同一条回调**
    bool triggerEnabled    = false;
    bool softwareTrigger   = false;   // 触发时：true=软触发，false=硬触发（走脉冲总线）
    int  triggerLine       = 0;       // 硬触发输入线
    int  triggerInputType  = CAM_TRIG_POS_EDGE;
    int  framesPerTrigger  = 1;

    // ★ 拍照脉冲点位（编码器位置）。
    // 现场是**每台相机在自己的工位单独触发**，不是所有相机同时拍 ——
    // 这个点位由运控按工位设定，见母工程 a_move_car::SetCameraFunction()
    // （a_move_car.cpp:1413，内部调 MCF_Sorting_Set_Camera_Net 把
    //  CameraPosition/MotionDir/ActionMode/ActionIO 下给板卡）。
    //
    // 所以同一轮里各相机拍的是**不同的料**；但每台每个转盘周期各拍一颗，
    // 计数是同步的。相位上：料先到 1 号工位、后到末工位，
    // 于是**前序相机的结果天然先到** —— 这正是"末相机不用等前面相机"的由来。
    int  testPulsePos = 0;

    // 相位偏移（us）：合成台架用它模拟"工位靠后 → 触发靠后"。
    // 真实相机模式下由板卡的脉冲点位决定，这个值不用。
    int  triggerPhaseUs = 0;

    // ---- 图像变换（用户 2026-09-12：旋转 90/180/270 + 左右/上下镜像）----
    //
    // ★ 它做在**像素层**（CameraPipeline::onRawFrame、写显示槽之前），
    //   所以显示、算法、判定、保存图像**看到的是同一张图**。
    //   只改显示（比如靠 UV 翻转）会变成"画面转了、判定没转"。
    // ★ ROI 的语义随之改变 —— 由操作员**人工调整** ROI 数值（用户明确：不需要重画）。
    ImageTransform imageXform;

    bool   autoExposure = false;
    // 默认曝光 **500 微秒**（用户 2026-09-12 指定；原来是 10000us = 10ms）。
    double exposureUs   = 500.0;
    float  analogGain   = 0.0f;
    int    awbOperation = CAM_AWB_CONTINUOUS;
    double frameRate    = 25.0;       // 仅连续模式有效

    bool saveOriginal = false;
    bool saveOk       = false;
    bool saveNg       = false;

    // 派生：当前是什么模式（给界面显示用）
    const char* modeName() const
    {
        if (!triggerEnabled)
            return "连续";
        return softwareTrigger ? "软触发" : "硬触发";
    }
};

// 相机抽象（第 7 条：回调驱动）。
//
// ★ 约定（也是与参考工程最大的差别）：
//   **连续与触发两种模式，取图都走同一个回调** —— 连续模式是相机自己按帧率回调，
//   触发模式是收到脉冲后再回调。上层（流水线、算法、显示）完全感知不到区别。
//   参考工程是 dvpGetFrame 轮询取图，触发时也只是"轮询到一帧"，那是我们要改掉的做法。
//
//   回调线程只做「转像素格式 + 拷贝进帧池 + 交给流水线」，重活一律不在这里做。
class ICamera {
public:
    using RawSink = std::function<void(RawFrame&&)>;

    virtual ~ICamera() = default;

    virtual const CameraConfig& config() const = 0;
    virtual void setSink(RawSink sink)         = 0;

    virtual bool start()                       = 0;
    virtual void stop()                        = 0;
    virtual bool isRunning() const             = 0;

    // 软触发：立即产生一帧（只对软件触发模式有意义）。
    // 语义对齐参考工程的 ICameraBackend::softwareTrigger()。
    virtual void softTrigger()                 = 0;

    // 运行中改触发模式/曝光等。真实实现里应转成"控制线程下发"，不在回调里改。
    virtual void applyConfig(const CameraConfig& cfg) = 0;

    virtual uint64_t deliveredFrames() const   = 0;

    // 把用户自定义名写回**相机本身**（MVS 里的 DeviceUserID，也就是枚举出来的
    // chUserDefinedName）。写成功后，MVS 客户端和我们两侧看到的名字就一致了。
    // 需要设备已打开；不支持/未打开返回 false。默认不支持，厂商各自覆盖。
    virtual bool setUserDefinedName(const std::string& name) { (void)name; return false; }

    // 采集缓冲池状态（真零拷贝取图时才有意义）。没启用池子时 free 返回 -1。
    virtual int      bufferFreeCount() const { return -1; }
    virtual int      bufferCapacity()  const { return 0; }
    // 借不到缓冲而等待的次数 —— 这个数一涨，说明处理已经跟不上帧率
    virtual uint64_t bufferStarved()   const { return 0; }

    // ============ ★★ 通用属性查询（GenICam 属性名，只读）============
    //
    // 起因（用户 2026-09-15）：「一个工程混厂家，工位1 海康、工位2 可能是度申」，
    // 并问「界面只是选厂商和相机名，然后选不同的函数而已吧？」
    //
    // ★★ **答案是：比那还简单 —— 两家的属性名是同一套 GenICam 标准名。**
    //   度申的 `V_*` 在 `dvpParam.h` 里就是字符串常量：
    //     V_EXPOSURE_TIME_F = "ExposureTime"   V_GAIN_F      = "Gain"
    //     V_EXPOSURE_AUTO_E = "ExposureAuto"   V_TRIGGER_MODE_B = "TriggerMode"
    //     V_AWB_E           = "BalanceWhiteAuto"   V_TRIGGER_SOURCE_E = "TriggerSource"
    //     V_TRIGGER_ACTIVATION_E = "TriggerActivation"   V_ACQ_FRAME_RATE_F = "AcquisitionFrameRate"
    //   —— 这些名字**和海康在用的完全一样**（海康那边是运行时字符串，没有头文件清单）。
    //
    //   所以"混厂家"最后只差**函数前缀**：
    //     海康 MV_CC_SetFloatValue(h, "ExposureTime", v) / MV_CC_GetFloatValue(h, …, &v)
    //     度申 dvpSetFloatValue(h, "ExposureTime", v)    / dvpGetFloatValue(h, …, &v, &descr)
    //   而且**两家都是"取当前值的同时把合法范围一起拿回来"**（海康 fMin/fMax、
    //   度申 descr.fMin/fMax）—— 所以界面上的滑块范围应该**问相机要**，不要写死。
    //
    // ⚠ 现在只做**查询**：给 `test_hardware --props` 当探针用，摸清两家真实能力。
    //   界面统一下发那一步再补 set（那时参数逻辑就只剩一份）。
    // 默认"不支持"，厂商各自覆盖 —— 加这个不会影响任何已有后端。
    struct FloatProp {
        double cur = 0;
        double min = 0;
        double max = 0;
        double step = 0;
        bool   hasRange = false;   // 有些属性只给值、不给范围
    };
    struct EnumProp {
        int cur = 0;
        // 合法取值 + 它的名字（从相机问回来的，不是我们写死的）。
        // ★ 这正是"海康 LINE0..3 / 度申 LINE1..8 差一根线"那类 bug 的解药：
        //   列出来给用户选，映射表就根本不需要存在。
        std::vector<std::pair<int, std::string>> items;
    };
    // 三个都返回"这台相机认不认这个属性名"；不认就返回 false（不是错误）。
    virtual bool getFloatProp(const char* name, FloatProp& out) const
    { (void)name; (void)out; return false; }
    virtual bool getEnumProp(const char* name, EnumProp& out) const
    { (void)name; (void)out; return false; }
    virtual bool getBoolProp(const char* name, bool& out) const
    { (void)name; (void)out; return false; }
};

// 合成相机的注入项（第一期无硬件时验证链路用）
struct SyntheticOptions {
    int dropAtFrame = -1;   // 丢掉这一个帧号的交付（模拟相机/SDK 丢帧），-1 = 不丢
    int dropEveryN  = 0;    // 每 N 帧丢一帧，0 = 不丢
    int delayMs     = 0;    // 每帧交付前的人工延迟（模拟慢相机）

    // >0 时改用**定长缓冲池**（模型厂商 SDK 的采集缓冲池）。
    // 缓冲借完不还，相机就没地方写下一帧 —— 用来演示
    // 「池深就是背压的物理上限」，以及真零拷贝取图的代价。
    int leasePoolSize = 0;
};

// 合成硬触发源。走硬触发模式的相机会挂到它上面，拿到同一串脉冲号。
void  setGlobalTriggerBus(class TriggerBus* bus);

// ---- 真实相机（海康 / 度申）----
// 两家都是回调推帧，与合成相机走同一条 sink 通路，上层感知不到区别。
// 打开失败返回 nullptr，并在 error 里写明原因（通常是 DLL 缺失或没接相机）。
std::unique_ptr<ICamera> makeVendorCamera(const CameraConfig& cfg, std::string* error);

// 已接入的厂商名（界面下拉直接用它，别在两处各写一份）
const char* const* supportedVendors(int* count);
bool anyRealCameraSdkLoaded();

std::unique_ptr<ICamera> makeSyntheticCamera(const CameraConfig& cfg,
                                             const SyntheticOptions& opt = {});

} // namespace yj
