#ifndef YJ_CORE_CAMERA_CAM_HAIK_H
#define YJ_CORE_CAMERA_CAM_HAIK_H

// 海康相机封装（MV_CC 系列 API）。
//
// 相机适配器代码不依赖 Qt，
// 再往上对齐母工程 source/haik_huay_cam.cpp（类 Haik_Huay_cam）。
// ⚠ 母工程的 haik_cam.cpp 是**死代码**（不在 .pro 编译清单里），别照它改。
//
// SDK 调用序列（母工程原样逻辑）：
//   MV_CC_EnumDevices(GigE|USB) → 按 UserDefinedName 匹配（空名取 0）
//   → MV_CC_CreateHandle → MV_CC_OpenDevice → GigE 最优包长 GevSCPSPacketSize
//   → TriggerMode OFF → PayloadSize/Width/Height → RegisterImageCallBackEx（回调推帧）
//   → MV_CC_StartGrabbing；触发切换：TriggerMode ON + TriggerSource(SW=7/HW=LINE0)
//
// ★ 本工程相对 G 那版的三处改动：
//   1) 帧不再存 latestFrame 轮询，改为**回调直接推给 sink**（第 7 条：回调驱动）
//   2) **读 nFrameNum**（MV_FRAME_OUT_INFO_EX::nFrameNum）—— G 那版没读，
//      母工程也没有（唯一提到它的地方是注释掉的），所以两边都做不到丢帧检测。
//      这里把它带上去，流水线据此查这一路有没有掉帧、并做跨相机轮次对齐。
//   3) DLL 缺失时静默走桩回退（枚举 0 台），不再打日志刷屏
//
// 硬触发线：母工程的 haik_huay_cam 有个"华用相机"开关（勾选 → LINE1）。
// 现场工程 5 台相机都没有这个 csv，取默认值 LINE0，与本实现一致。
// 将来若有接到 Line1 的相机，要补这个按相机持久化的选择开关。
//
// SDK 头文件目录通过 CMake 参数指定。
// 运行时 DLL：MvCameraControl.dll（缺失则桩回退，不崩）

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "core/camera/camera.h"

namespace yj {

class CameraHaik : public ICamera {
public:
    CameraHaik();
    ~CameraHaik() override;

    // ---- 设备操作 ----
    int  open(const std::string& name);          // name 空 → 取第 0 台
    void close();
    bool isOpen() const { return m_open.load(); }
    int  listCameras(std::vector<std::string>& out);

    static bool isSdkLoaded() { return s_sdkLoaded.load(); }
    // 主动探一次 SDK 能不能加载（界面状态灯用）。
    // 构造相机会自动调 loadSdk；只查 isSdkLoaded() 的话，
    // 在还没建过这家相机时会得到假阴性。
    static bool probeSdk() { loadSdk(); return s_sdkLoaded.load(); }

    // ---- ICamera ----
    const CameraConfig& config() const override { return cfg_; }
    void     setSink(RawSink sink) override;
    bool     start() override;
    void     stop() override;
    bool     isRunning() const override { return m_running.load(); }
    void     softTrigger() override;
    void     applyConfig(const CameraConfig& cfg) override;
    // 把用户自定义名写回相机本身（MVS 的 DeviceUserID），见 camera.h 的说明。
    bool     setUserDefinedName(const std::string& name) override;
    uint64_t deliveredFrames() const override { return delivered_.load(); }

    // ---- 采集参数（applyConfig 内部调，也可单独调）----
    int setTriggerMode(int mode);      // 0 连续 / 1 软触发 / 2 硬触发
    // 只写触发枚举，不 stop/start（setTriggerMode 失败回退时复用）
    int applyTriggerEnum(int mode) const;

    // 像素格式只在**第一帧**记一次（记的是实际收到的格式值），
    // 不认识的格式也记一次 —— 见 imageCallBack 里那段说明。
    std::atomic<bool> fmtLogged_{false};
    std::atomic<bool> fmtBadLogged_{false};
    std::atomic<bool> sinkNullLogged_{false};
    int setExposureTime(double us);
    int setGain(double gain);
    // 白平衡：UI 的 0=关 / 1=一次 / 2=连续 —— **注意与 SDK 取值不同序**，
    // MVS 是 OFF=0 / CONTINUOUS=1 / ONCE=2（见实现里的映射表）。
    int setAwbOperation(int op);
    // 自动曝光：0=关（用手动曝光值）/ 1=连续
    int setAutoExposure(int op);
    // 帧率（只在连续模式下有意义）
    int setFrameRate(double fps);
    double exposureTime() const;
    double gain() const;

    // ---- ★★ 通用属性查询（GenICam 属性名，**只读**）----
    // 见 ICamera 里的长篇说明。⚠ 这三个**只被 test_hardware --props 探针调用**，
    // 正常运行路径一行都不经过 —— 加它不影响海康已跑通的那条路。
    // 拿它当"对照组"：验证两家的属性名（ExposureTime/Gain/TriggerActivation…）果然同名。
    bool getFloatProp(const char* name, FloatProp& out) const override;
    bool getEnumProp(const char* name, EnumProp& out) const override;
    bool getBoolProp(const char* name, bool& out) const override;

private:
    // SDK 帧回调（静态 __stdcall，pUser 还原 this）
    static void __stdcall imageCallBack(unsigned char* pData,
                                        void* pFrameInfo, void* pUser);

    static bool loadSdk();

    // SDK 回调线程调用：把一帧交出去（带 SDK 帧号，供丢帧检测）
    void deliverToSink(cv::Mat img, uint64_t sdkFrameNum);

    CameraConfig cfg_;
    mutable std::mutex cfgMtx_;

    RawSink sink_;
    std::mutex sinkMtx_;
    std::atomic<uint64_t> delivered_{0};

    void* m_hDevHandle = nullptr;   // MV_CC_HANDLE
    int   m_payloadSize = 0;
    int   m_camIndex = 0;

    std::atomic<bool> m_open{false};
    std::atomic<bool> m_running{false};
    std::atomic<int>  m_triggerMode{0};

    int m_width = 0;
    int m_height = 0;

    static std::atomic<bool> s_sdkLoaded;
};

} // namespace yj

#endif // YJ_CORE_CAMERA_CAM_HAIK_H
