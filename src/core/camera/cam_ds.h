#ifndef YJ_CORE_CAMERA_CAM_DS_H
#define YJ_CORE_CAMERA_CAM_DS_H

// 度申相机封装（DVPCamera 系列 API）。
//
// 相机适配器代码不依赖 Qt，
// 再往上对齐母工程 source/ds_cam.cpp。
//
// SDK 调用序列（母工程原样逻辑）：
//   dvpRefresh 枚举 → dvpEnum 收集 UserID（UserID 空则跳过）
//   → dvpOpenByUserId(OPEN_NORMAL) → dvpGetSensorInfo 判断单色 → dvpGetRoi 取宽高
//   → dvpRegisterStreamCallback(OnGetFrame, STREAM_EVENT_PROCESSED, this) 回调推帧
//   → 触发：dvpSetTriggerState(true/false) + dvpTriggerFire + dvpStart
// 帧回调：FORMAT_MONO → CV_8UC1；其他 3 字节 → CV_8UC3。
//
// ★ 与 G 那版的两处改动，和海康那边一致：
//   1) 帧不再存 latestFrame 轮询，改为**回调直接推给 sink**
//   2) 把 SDK 的**帧号**带上去供丢帧检测。
//      注意：dvpFrame 的帧号字段名与是否有该字段，以本机 SDK 头为准 ——
//      拿不到时传 0，流水线会自动退回到"按交付顺序计数"的兜底方式。
//
// SDK 头文件目录通过 CMake 参数指定。
// 运行时 DLL：DVPCamera64.dll（缺失则桩回退，不崩）

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "DVPCamera.h"   // dvpHandle = dvpUint32（整数句柄，非指针）

#include "core/camera/camera.h"

namespace yj {

class CameraDs : public ICamera {
public:
    CameraDs();
    ~CameraDs() override;

    int  open(const std::string& name);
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
    uint64_t deliveredFrames() const override { return delivered_.load(); }

    int setTriggerMode(int mode);
    int setExposureTime(double us);
    int setGain(double gain);
    double exposureTime() const;
    double gain() const;

    // ---- ★★ 通用属性查询（GenICam 属性名，只读）见 ICamera 里的长篇说明 ----
    // 度申：dvpGetFloatValue / dvpGetEnumValue + dvpGetEnumDescr / dvpGetBoolValue
    bool getFloatProp(const char* name, FloatProp& out) const override;
    bool getEnumProp(const char* name, EnumProp& out) const override;
    bool getBoolProp(const char* name, bool& out) const override;

    // ---- ★★ 属性下发（带校验，失败必记日志）----
    // 与上面三个 Getter 配套。要点三条（都是母工程缺的）：
    //   ① 范围/合法取值**问相机**，不写死；float 越界就 clamp，enum 非法就**不下发**
    //   ② 返回值一定要看 —— 母工程是 ASSERT（Release 下等于没有），看着像发了其实没有
    //   ③ 失败写进 ui_perf.log（含状态码中文名）—— 原来这条路上失败全是静默的
    bool setFloatPropChecked(const char* name, double v, const char* what);
    bool setEnumPropChecked(const char* name, int v, const char* what);
    bool setBoolPropChecked(const char* name, bool v, const char* what);
    // 把某个属性的**合法取值**拼成一行（失败提示里用，现场看一眼就知道该填几）
    std::string enumChoices(const char* name) const;

private:
    static bool loadSdk();

    // SDK 帧回调（静态，pContext 还原 this；签名与 SDK dvpStreamCallback 精确一致）
    static int onGetFrame(dvpHandle handle, dvpStreamEvent event, void* pContext,
                          dvpFrame* pFrame, void* pBuffer);

    void deliverToSink(cv::Mat img, uint64_t sdkFrameNum);

    CameraConfig cfg_;
    mutable std::mutex cfgMtx_;

    RawSink sink_;
    std::mutex sinkMtx_;
    std::atomic<uint64_t> delivered_{0};

    dvpHandle m_handle = 0;   // SDK 句柄（整数，非指针）
    int       m_camIndex = 0;

    std::atomic<bool> m_open{false};
    std::atomic<bool> m_running{false};
    std::atomic<int>  m_triggerMode{0};

    int m_width = 0;
    int m_height = 0;

    static std::atomic<bool> s_sdkLoaded;
    static bool s_sdkInitAttempted;
};

} // namespace yj

#endif // YJ_CORE_CAMERA_CAM_DS_H
