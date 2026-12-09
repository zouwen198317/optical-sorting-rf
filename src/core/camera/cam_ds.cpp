// 度申相机封装实现（对齐母工程 ds_cam.cpp，SDK 调用逻辑原样）。
// 差异：母工程用 Qt 信号推帧 → 新工程存 latestFrame 加锁轮询；
//       gamma 的 ini 持久化（QSettings）属设置页功能 → 不移植（默认行为）；
//       dvpSetExposure/dvpSetAnalogGain 曝光增益封装到基类接口。
//       DLL 缺失 → 包含真实 SDK 头文件拿类型，函数经 LoadLibrary 动态解析，
//       无 dll 走桩回退（枚举 0 台 → open -1），程序不崩溃。
#include "core/camera/cam_ds.h"

#include "core/common.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <opencv2/imgproc.hpp>

// 真实 SDK 头文件（仅取类型/常量，无自动链接）
#include "DVPCamera.h"

namespace yj {

// ==================== 动态加载度申 SDK ====================
namespace {

typedef dvpStatus(__stdcall *FnDvpRefresh)(dvpUint32 *);
typedef dvpStatus(__stdcall *FnDvpEnum)(dvpUint32, dvpCameraInfo *);
typedef dvpStatus(__stdcall *FnDvpOpenByUserId)(dvpStr, dvpOpenMode, dvpHandle *);
typedef dvpStatus(__stdcall *FnDvpClose)(dvpHandle);
typedef dvpStatus(__stdcall *FnDvpGetSensorInfo)(dvpHandle, dvpSensorInfo *);
typedef dvpStatus(__stdcall *FnDvpGetRoi)(dvpHandle, dvpRegion *);
typedef dvpStatus(__stdcall *FnDvpGetStreamState)(dvpHandle, dvpStreamState *);
typedef dvpStatus(__stdcall *FnDvpGetTriggerState)(dvpHandle, bool *);
typedef dvpStatus(__stdcall *FnDvpSetTriggerState)(dvpHandle, bool);
typedef dvpStatus(__stdcall *FnDvpTriggerFire)(dvpHandle);
typedef dvpStatus(__stdcall *FnDvpRegisterStreamCallback)(
    dvpHandle, dvpStreamCallback, dvpStreamEvent, void *);
typedef dvpStatus(__stdcall *FnDvpUnregisterStreamCallback)(
    dvpHandle, dvpStreamCallback, dvpStreamEvent, void *);
typedef dvpStatus(__stdcall *FnDvpStart)(dvpHandle);
typedef dvpStatus(__stdcall *FnDvpStop)(dvpHandle);
typedef dvpStatus(__stdcall *FnDvpSetExposure)(dvpHandle, double);
typedef dvpStatus(__stdcall *FnDvpGetExposure)(dvpHandle, double *);
typedef dvpStatus(__stdcall *FnDvpSetAnalogGain)(dvpHandle, float);
typedef dvpStatus(__stdcall *FnDvpGetAnalogGain)(dvpHandle, float *);

// ★★ 通用属性接口（GenICam 属性名）。**不属于必需函数** ——
//   只做只读查询用，解析不到就让探针如实说"这个 SDK 没有"，
//   绝不能因为它缺一个导出就把整个度申后端判成"未加载"（那会让相机凭空消失）。
// ⚠ **老版本 SDK 头文件里没有 `dvpEnumDescr`** —— 通用属性这套是后来加的
//   （母工程那份 2021 的 2.24.42 里 `dvpGetEnumDescr`/`dvpEnumDescr` 都没有，
//    而 2025 那份有）。类型自己补一个，布局照官方头文件抄。
//
//   ★ 能不能**用**不取决于这里 —— 取决于 `LoadLibrary` 时那个导出在不在：
//     老 DLL 没有 `dvpGetEnumDescr` → 解析成 nullptr → 相关功能如实报"不支持"，不崩。
//     这正是"编得过"和"能用"要分开的地方。
#if !DS_HAS_PROP_API
struct dvpEnumDescr
{
    dvpInt32    iEnumValue;
    dvpString64 szEnumName;
};
#endif

typedef dvpStatus(__stdcall *FnDvpGetFloatValue)(dvpHandle, dvpStr, float *,
                                                 dvpFloatDescr *);
typedef dvpStatus(__stdcall *FnDvpGetEnumValue)(dvpHandle, dvpStr, dvpInt32 *,
                                                dvpInt32 *, dvpUint32 *);
typedef dvpStatus(__stdcall *FnDvpGetEnumDescr)(dvpHandle, dvpStr, dvpUint32,
                                                dvpEnumDescr *);
typedef dvpStatus(__stdcall *FnDvpGetBoolValue)(dvpHandle, dvpStr, bool *);
typedef dvpStatus(__stdcall *FnDvpSetFloatValue)(dvpHandle, dvpStr, float);
typedef dvpStatus(__stdcall *FnDvpSetEnumValue)(dvpHandle, dvpStr, dvpInt32);
typedef dvpStatus(__stdcall *FnDvpSetBoolValue)(dvpHandle, dvpStr, bool);

struct SdkFuncs
{
    FnDvpRefresh              fnDvpRefresh;
    FnDvpEnum                 fnDvpEnum;
    FnDvpOpenByUserId         fnDvpOpenByUserId;
    FnDvpClose                fnDvpClose;
    FnDvpGetSensorInfo        fnDvpGetSensorInfo;
    FnDvpGetRoi               fnDvpGetRoi;
    FnDvpGetStreamState       fnDvpGetStreamState;
    FnDvpGetTriggerState      fnDvpGetTriggerState;
    FnDvpSetTriggerState      fnDvpSetTriggerState;
    FnDvpTriggerFire          fnDvpTriggerFire;
    FnDvpRegisterStreamCallback fnDvpRegisterStreamCallback;
    FnDvpUnregisterStreamCallback fnDvpUnregisterStreamCallback;
    FnDvpStart                fnDvpStart;
    FnDvpStop                 fnDvpStop;
    FnDvpSetExposure          fnDvpSetExposure;
    FnDvpGetExposure          fnDvpGetExposure;
    FnDvpSetAnalogGain        fnDvpSetAnalogGain;
    FnDvpGetAnalogGain        fnDvpGetAnalogGain;
    // 通用属性（可选，不进上面的完整性检查）
    FnDvpGetFloatValue        fnDvpGetFloatValue;
    FnDvpGetEnumValue         fnDvpGetEnumValue;
    FnDvpGetEnumDescr         fnDvpGetEnumDescr;
    FnDvpGetBoolValue         fnDvpGetBoolValue;
    FnDvpSetFloatValue        fnDvpSetFloatValue;
    FnDvpSetEnumValue         fnDvpSetEnumValue;
    FnDvpSetBoolValue         fnDvpSetBoolValue;
};

SdkFuncs *g_sdk = nullptr;
HMODULE   g_hDll = nullptr;

constexpr int kOpenCamOk = 0;   // G_RE_INFOR_OPEN_CAM_SUCESS
constexpr int kOpenCamNg = 1;   // G_RE_INFOR_OPEN_CAM_NG

// ★★ 度申这条路的日志**必须走 coreLog**（进 ui_perf.log）。
//   ⚠ 原来全是 `std::printf` —— 而本程序是 `add_executable(imgui_yj WIN32 ...)`
//     （GUI 子系统、**没有控制台**），printf 一个字都到不了任何人眼前。
//     后果：度申打不开 / DLL 找不到 → 界面只显示"0 台"，日志里一片空白。
//     这正是教训 7 说的"最贵的失败"。施工时顺带把它整条换掉。
void dsLogf(const char *fmt, ...)
{
    char buf[320];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    coreLog(buf);
}

// 常见 dvpStatus 的中文名（报错时别只丢一个数字，现场看不懂）
const char *dsStatusName(int st)
{
    switch (st)
    {
    case 1:   return "DVP_STATUS_OK";
    case 0:   return "FAILED(操作失败)";
    case -2:  return "NOT_SUPPORTED(不支持该功能)";
    case -4:  return "PARAMETER_INVALID(参数无效)";
    case -5:  return "PARAMETER_OUT_OF_BOUND(参数越界)";
    case -13: return "INVALID_HANDLE(无效句柄/相机没打开)";
    case -29: return "FUNCTION_INVALID(功能无效)";
    case -30: return "IN_AUTO(正在自动中，手动方式无效)";
    case -1001: return "IO_ERROR(硬件IO错误)";
    case -1002: return "COMM_ERROR(通讯错误)";
    case -1600: return "GRAB_FAILED(采集失败)";
    default:  return "见 DVP2 API 手册";
    }
}

} // namespace

// ==================== 类实现 ====================

CameraDs::CameraDs()
{
    loadSdk();
}

CameraDs::~CameraDs()
{
    close();
}

bool CameraDs::loadSdk()
{
    if (s_sdkInitAttempted)
        return s_sdkLoaded.load();
    s_sdkInitAttempted = true;

    g_hDll = ::LoadLibraryA("DVPCamera64.dll");
    if (!g_hDll)
    {
        dsLogf("[度申] ★DVPCamera64.dll 未找到，度申相机走桩回退（枚举 0 台）");
        return false;
    }

    auto resolve = [](HMODULE h, const char *name) -> void * {
        return reinterpret_cast<void *>(::GetProcAddress(h, name));
    };

    auto *fn = new SdkFuncs{};
    fn->fnDvpRefresh               = reinterpret_cast<FnDvpRefresh>(resolve(g_hDll, "dvpRefresh"));
    fn->fnDvpEnum                  = reinterpret_cast<FnDvpEnum>(resolve(g_hDll, "dvpEnum"));
    fn->fnDvpOpenByUserId          = reinterpret_cast<FnDvpOpenByUserId>(resolve(g_hDll, "dvpOpenByUserId"));
    fn->fnDvpClose                 = reinterpret_cast<FnDvpClose>(resolve(g_hDll, "dvpClose"));
    fn->fnDvpGetSensorInfo         = reinterpret_cast<FnDvpGetSensorInfo>(resolve(g_hDll, "dvpGetSensorInfo"));
    fn->fnDvpGetRoi                = reinterpret_cast<FnDvpGetRoi>(resolve(g_hDll, "dvpGetRoi"));
    fn->fnDvpGetStreamState        = reinterpret_cast<FnDvpGetStreamState>(resolve(g_hDll, "dvpGetStreamState"));
    fn->fnDvpGetTriggerState       = reinterpret_cast<FnDvpGetTriggerState>(resolve(g_hDll, "dvpGetTriggerState"));
    fn->fnDvpSetTriggerState       = reinterpret_cast<FnDvpSetTriggerState>(resolve(g_hDll, "dvpSetTriggerState"));
    fn->fnDvpTriggerFire           = reinterpret_cast<FnDvpTriggerFire>(resolve(g_hDll, "dvpTriggerFire"));
    fn->fnDvpRegisterStreamCallback   = reinterpret_cast<FnDvpRegisterStreamCallback>(resolve(g_hDll, "dvpRegisterStreamCallback"));
    fn->fnDvpUnregisterStreamCallback = reinterpret_cast<FnDvpUnregisterStreamCallback>(resolve(g_hDll, "dvpUnregisterStreamCallback"));
    fn->fnDvpStart                 = reinterpret_cast<FnDvpStart>(resolve(g_hDll, "dvpStart"));
    fn->fnDvpStop                  = reinterpret_cast<FnDvpStop>(resolve(g_hDll, "dvpStop"));
    fn->fnDvpSetExposure           = reinterpret_cast<FnDvpSetExposure>(resolve(g_hDll, "dvpSetExposure"));
    fn->fnDvpGetExposure           = reinterpret_cast<FnDvpGetExposure>(resolve(g_hDll, "dvpGetExposure"));
    fn->fnDvpSetAnalogGain         = reinterpret_cast<FnDvpSetAnalogGain>(resolve(g_hDll, "dvpSetAnalogGain"));
    fn->fnDvpGetAnalogGain         = reinterpret_cast<FnDvpGetAnalogGain>(resolve(g_hDll, "dvpGetAnalogGain"));
    // 通用属性（可选）
    fn->fnDvpGetFloatValue         = reinterpret_cast<FnDvpGetFloatValue>(resolve(g_hDll, "dvpGetFloatValue"));
    fn->fnDvpGetEnumValue          = reinterpret_cast<FnDvpGetEnumValue>(resolve(g_hDll, "dvpGetEnumValue"));
    fn->fnDvpGetEnumDescr          = reinterpret_cast<FnDvpGetEnumDescr>(resolve(g_hDll, "dvpGetEnumDescr"));
    fn->fnDvpGetBoolValue          = reinterpret_cast<FnDvpGetBoolValue>(resolve(g_hDll, "dvpGetBoolValue"));
    fn->fnDvpSetFloatValue         = reinterpret_cast<FnDvpSetFloatValue>(resolve(g_hDll, "dvpSetFloatValue"));
    fn->fnDvpSetEnumValue          = reinterpret_cast<FnDvpSetEnumValue>(resolve(g_hDll, "dvpSetEnumValue"));
    fn->fnDvpSetBoolValue          = reinterpret_cast<FnDvpSetBoolValue>(resolve(g_hDll, "dvpSetBoolValue"));

    if (!fn->fnDvpRefresh || !fn->fnDvpEnum || !fn->fnDvpOpenByUserId ||
        !fn->fnDvpClose || !fn->fnDvpGetSensorInfo || !fn->fnDvpGetRoi ||
        !fn->fnDvpGetStreamState || !fn->fnDvpGetTriggerState ||
        !fn->fnDvpSetTriggerState || !fn->fnDvpTriggerFire ||
        !fn->fnDvpRegisterStreamCallback || !fn->fnDvpUnregisterStreamCallback ||
        !fn->fnDvpStart || !fn->fnDvpStop ||
        !fn->fnDvpSetExposure || !fn->fnDvpGetExposure ||
        !fn->fnDvpSetAnalogGain || !fn->fnDvpGetAnalogGain)
    {
        delete fn;
        ::FreeLibrary(g_hDll);
        g_hDll = nullptr;
        dsLogf("[度申] ★DVPCamera64.dll 函数解析不完整，走桩回退");
        return false;
    }

    g_sdk = fn;
    s_sdkLoaded.store(true);
    return true;
}

// 枚举相机（对齐母工程 list_camera：UserID 列表，UserID 空跳过）
int CameraDs::listCameras(std::vector<std::string> &out)
{
    out.clear();
    if (!s_sdkLoaded.load() || !g_sdk)
        return 0;

    dvpUint32 n = 0;
    dvpStatus status = g_sdk->fnDvpRefresh(&n);
    if (status != DVP_STATUS_OK)
        return 0;

    if (n > 32)
        n = 32;

    dvpCameraInfo info[32] = {};
    int count = 0;
    for (dvpUint32 i = 0; i < n; ++i)
    {
        status = g_sdk->fnDvpEnum(i, &info[count]);
        if (status != DVP_STATUS_OK)
            continue;

        // UserID 为空则跳过（对齐母工程 m_bUserDefinedName=true 分支）
        if (std::strlen(info[count].UserID) == 0)
            continue;

        out.emplace_back(info[count].UserID);
        ++count;
    }
    return static_cast<int>(out.size());
}

int CameraDs::open(const std::string &name)
{
    close();
    if (!s_sdkLoaded.load() || !g_sdk)
        return -1;

    dvpStatus status = DVP_STATUS_OK;

    // 枚举（对齐母工程 open 内 list_camera 调用，取 m_list_cam）
    std::vector<std::string> camList;
    listCameras(camList);
    const int camCount = static_cast<int>(camList.size());

    if (name.empty())
    {
        // 空名：母工程仍走 dvpOpenByUserId(name) 打开（UserID 空串），此处直接失败
        // 对齐"无硬件/无匹配 → open 失败"语义
        return -1;
    }

    // 按 UserID 匹配索引（对齐母工程 cam_index 循环）
    int camIndex = 0;
    for (int i = 0; i < camCount; ++i)
    {
        if (name == camList[i])
        {
            camIndex = i;
            break;
        }
    }
    (void)camIndex;   // 度申按 UserID 打开，无需索引

    // dvpOpenByUserId 打开（对齐母工程）
    status = g_sdk->fnDvpOpenByUserId(name.c_str(), OPEN_NORMAL, &m_handle);
    if (status != DVP_STATUS_OK)
    {
        dsLogf("[度申] ★打开相机失败 name=\"%s\"：%s(%d)", name.c_str(),
               dsStatusName(static_cast<int>(status)), static_cast<int>(status));
        return -1;
    }

    // 判断单色（对齐母工程 IsMonoCamera）
    dvpSensorInfo sensorInfo;
    status = g_sdk->fnDvpGetSensorInfo(m_handle, &sensorInfo);
    const bool bMono = (status == DVP_STATUS_OK && sensorInfo.pixel == SENSOR_PIXEL_MONO);

    // 取 ROI 宽高（对齐母工程 dvpGetRoi）
    dvpRegion roi{};
    status = g_sdk->fnDvpGetRoi(m_handle, &roi);
    if (status != DVP_STATUS_OK)
    {
        g_sdk->fnDvpClose(m_handle);
        m_handle = 0;
        return -1;
    }
    m_width = roi.W;
    m_height = roi.H;

    // 若已采集则停止（对齐母工程 open 内 state 检查）
    dvpStreamState state;
    status = g_sdk->fnDvpGetStreamState(m_handle, &state);
    if (status == DVP_STATUS_OK && state == STATE_STARTED)
        g_sdk->fnDvpStop(m_handle);

    // 注册流回调（对齐母工程 dvpRegisterStreamCallback；签名与 SDK dvpStreamCallback 精确一致）
    status = g_sdk->fnDvpRegisterStreamCallback(m_handle, &CameraDs::onGetFrame,
                                                STREAM_EVENT_FRAME_THREAD, this);
    if (status != DVP_STATUS_OK)
    {
        g_sdk->fnDvpClose(m_handle);
        m_handle = 0;
        return -1;
    }

    // 默认触发开（对齐母工程 dvpSetTriggerState(true)）
    g_sdk->fnDvpSetTriggerState(m_handle, true);

    // ★ 这里**故意偏离母工程**：母工程的 ds_cam 是死代码 —— open() 到 return 都没有
    //   dvpStart，ds_cam::start() 全工程无人调用，camera_commen::open_camera 也不碰它。
    //   结果是"触发开 + 流从未启动"，SDK 回调永远不触发、一帧都出不来。
    //   G 照常 start()（下面这行），落到"触发开 + 流已启动"，反而能出帧。
    //   现场 5 台全是海康相机，这条路径不会被走到；保持 G 的行为（能出帧 > 照抄坏掉）。
    m_open.store(true);
    start();
    return 0;
}

void CameraDs::close()
{
    if (m_handle)
    {
        dvpStreamState state;
        if (g_sdk->fnDvpGetStreamState(m_handle, &state) == DVP_STATUS_OK && state == STATE_STARTED)
        {
            g_sdk->fnDvpUnregisterStreamCallback(m_handle, &CameraDs::onGetFrame,
                                                 STREAM_EVENT_FRAME_THREAD, this);
            g_sdk->fnDvpStop(m_handle);
        }
        g_sdk->fnDvpClose(m_handle);
        m_handle = 0;
    }

    m_open.store(false);
    m_running.store(false);
}

bool CameraDs::start()
{
    if (!m_handle || m_running.load())
        return false;

    dvpStreamState state;
    dvpStatus status = g_sdk->fnDvpGetStreamState(m_handle, &state);
    if (status == DVP_STATUS_OK && state == STATE_STARTED)
    {
        g_sdk->fnDvpStop(m_handle);
        ::Sleep(50);
    }

    // 触发状态（对齐母工程 start：SoftTriggerFlag 默认 false → 连续）
    bool bTrigStatus = false;
    status = g_sdk->fnDvpGetTriggerState(m_handle, &bTrigStatus);
    if (status != DVP_STATUS_FUNCTION_INVALID)
    {
        g_sdk->fnDvpSetTriggerState(m_handle, m_triggerMode.load() != TR_CONTINUE_MODE);
    }

    status = g_sdk->fnDvpStart(m_handle);
    if (status != DVP_STATUS_OK)
        return false;

    m_running.store(true);
    return true;
}

void CameraDs::stop()
{
    if (!m_handle)
        return;
    if (!m_running.exchange(false))
        return;

    dvpStreamState state;
    if (g_sdk->fnDvpGetStreamState(m_handle, &state) == DVP_STATUS_OK && state == STATE_STARTED)
        g_sdk->fnDvpStop(m_handle);
}

int CameraDs::setTriggerMode(int mode)
{
    if (!m_handle)
        return -1;

    dvpStreamState state;
    if (g_sdk->fnDvpGetStreamState(m_handle, &state) == DVP_STATUS_OK && state == STATE_STARTED)
        g_sdk->fnDvpStop(m_handle);

    dvpStatus status = DVP_STATUS_OK;
    if (mode == TR_CONTINUE_MODE)
    {
        status = g_sdk->fnDvpSetTriggerState(m_handle, false);
        if (status == DVP_STATUS_OK)
            status = g_sdk->fnDvpStart(m_handle);
    }
    else
    {
        // 软/硬触发（对齐母工程 SoftTriggerFlag 分支）
        bool bTrigStatus = false;
        status = g_sdk->fnDvpGetTriggerState(m_handle, &bTrigStatus);
        if (status != DVP_STATUS_FUNCTION_INVALID)
            status = g_sdk->fnDvpSetTriggerState(m_handle, true);
        if (status == DVP_STATUS_OK)
            status = g_sdk->fnDvpStart(m_handle);
    }

    if (status != DVP_STATUS_OK)
        return -1;

    m_triggerMode.store(mode);
    m_running.store(true);
    return 0;
}

void CameraDs::softTrigger()
{
    if (!m_handle)
        return;

    dvpStatus status;
    bool triggerState = false;
    status = g_sdk->fnDvpGetTriggerState(m_handle, &triggerState);
    if (status != DVP_STATUS_FUNCTION_INVALID)
        g_sdk->fnDvpTriggerFire(m_handle);
}

int CameraDs::setExposureTime(double us)
{
    if (!m_handle) return -1;
    dvpStatus status = g_sdk->fnDvpSetExposure(m_handle, us);
    return status == DVP_STATUS_OK ? 0 : -1;
}

double CameraDs::exposureTime() const
{
    if (!m_handle) return -1.0;
    double v = 0.0;
    if (g_sdk->fnDvpGetExposure(m_handle, &v) == DVP_STATUS_OK)
        return v;
    return -1.0;
}

int CameraDs::setGain(double gain)
{
    if (!m_handle) return -1;
    dvpStatus status = g_sdk->fnDvpSetAnalogGain(m_handle, static_cast<float>(gain));
    return status == DVP_STATUS_OK ? 0 : -1;
}

double CameraDs::gain() const
{
    if (!m_handle) return -1.0;
    float v = 0.0f;
    if (g_sdk->fnDvpGetAnalogGain(m_handle, &v) == DVP_STATUS_OK)
        return v;
    return -1.0;
}

// 帧回调（SDK 线程）：拷贝到栈缓冲后构 Mat 存 latestFrame
int CameraDs::onGetFrame(dvpHandle handle, dvpStreamEvent event, void *pContext,
                         dvpFrame *pFrame, void *pBuffer)
{
    (void)handle;
    (void)event;
    auto *self = static_cast<CameraDs *>(pContext);
    if (!self || !pBuffer || !pFrame)
        return -1;

    dvpFrame *frame = pFrame;

    // ★★ 字节数用 **SDK 自己给的 `uBytes`**，不要猜。
    //   原来（和母工程一样）是 `非 MONO 一律 w*h*3` —— 但度申的格式枚举里
    //   `FORMAT_BAYER_*` 是**1 字节/像素**、`FORMAT_YUV422` 是 2 字节，
    //   按 3 算就会**读出缓冲区之外**（读到的长度是真实长度的 3 倍）。
    //   官方 OpenCV 例程只认 MONO 和 BGR24，其余明确拒绝 —— 我们也照这个来。
    unsigned int bytes = frame->uBytes;
    int channels = 1;
    if (frame->format == FORMAT_MONO)
    {
        channels = 1;
    }
    else if (frame->format == FORMAT_BGR24)
    {
        channels = 3;
    }
    else
    {
        // 不认识就**如实记一笔并丢掉这一帧**，绝不"猜成 3 通道"往下走。
        //   （只记一次，别把日志刷爆）
        static std::atomic<bool> onceLogged{false};
        if (!onceLogged.exchange(true))
        {
            // ⚠ 这里**不去读 cfg_**（回调线程读、界面线程写，会打架）——
            //   要认是哪台，看日志里紧挨着的"[相机] 第N路 …"那几行即可。
            dsLogf("[度申] ★像素格式 %d 不认识（只认 MONO=0 / BGR24=10）—— 这种帧全部丢弃",
                   static_cast<int>(frame->format));
        }
        return 0;   // 返回 0：这一帧丢掉，不当作错误
    }
    if (bytes == 0)   // 老 DLL 万一没填 uBytes → 按格式自己算（有格式兜底就不慌了）
        bytes = static_cast<unsigned int>(frame->iWidth) *
                static_cast<unsigned int>(frame->iHeight) *
                static_cast<unsigned int>(channels);

    try
    {
        std::vector<unsigned char> buf(static_cast<size_t>(bytes));
        std::memcpy(buf.data(), pBuffer, static_cast<size_t>(bytes));

        cv::Mat img(frame->iHeight, frame->iWidth,
                    channels == 1 ? CV_8UC1 : CV_8UC3, buf.data());
        cv::Mat copy = img.clone();
        self->deliverToSink(std::move(copy), static_cast<uint64_t>(frame->uFrameID));
    }
    catch (...)
    {
        return -1;
    }
    return 0;
}

std::atomic<bool> CameraDs::s_sdkLoaded{false};
bool CameraDs::s_sdkInitAttempted = false;

// ==================== ★★ 通用属性查询（只读，探针用）====================
//
// 属性名就用 GenICam 的标准名（"ExposureTime" / "Gain" / "ExposureAuto" /
// "TriggerMode" / "TriggerSource" / "TriggerActivation" / "AcquisitionFrameRate" …）。
// ★ 这些名字和海康那边**完全一样** —— 度申把它们定义在 dvpParam.h 的 V_* 宏里，
//   而那宏展开就是字符串常量。所以"混厂家"最后只差函数前缀。
//
// ⚠ 一律**如实返回"认不认"**：认不出来（不是这个类型 / 相机没这个属性）返回 false，
//   不能猜、不能给个默认值糊过去 —— 探针的价值就在于如实。

bool CameraDs::getFloatProp(const char *name, FloatProp &out) const
{
    if (!g_sdk || !g_sdk->fnDvpGetFloatValue || !m_handle || !name)
        return false;

    float         v = 0.0f;
    dvpFloatDescr d{};
    if (g_sdk->fnDvpGetFloatValue(m_handle, name, &v, &d) != DVP_STATUS_OK)
        return false;

    out.cur      = static_cast<double>(v);
    out.min      = static_cast<double>(d.fMin);
    out.max      = static_cast<double>(d.fMax);
    out.step     = static_cast<double>(d.fStep);
    // 有些属性只给值不给范围（min==max==0）—— 那时如实说"没有范围"
    out.hasRange = (d.fMax > d.fMin);
    return true;
}

bool CameraDs::getEnumProp(const char *name, EnumProp &out) const
{
    if (!g_sdk || !g_sdk->fnDvpGetEnumValue || !m_handle || !name)
        return false;

    dvpInt32  cur = 0;
    dvpInt32  support[64] = {};
    dvpUint32 n = 0;
    if (g_sdk->fnDvpGetEnumValue(m_handle, name, &cur, support, &n) != DVP_STATUS_OK)
        return false;

    out.cur = static_cast<int>(cur);
    out.items.clear();

    // ★ 合法取值一律**问相机**，不写死（这就是官方 Trigger 例程的做法）。
    //   两种拿法都用得上：
    //     · dvpGetEnumValue 回的 support[] 是**合法取值本身**
    //     · dvpGetEnumDescr(下标 i) 回 iEnumValue + szEnumName，逐个给"值 + 名字"
    //   以 Descr 为主（名字只有它有），列到问不出来为止（上限 64，防死循环）。
    const bool canDescr = (g_sdk->fnDvpGetEnumDescr != nullptr);
    if (canDescr)
    {
        for (dvpUint32 i = 0; i < 64; ++i)
        {
            dvpEnumDescr ed{};
            if (g_sdk->fnDvpGetEnumDescr(m_handle, name, i, &ed) != DVP_STATUS_OK)
                break;
            out.items.emplace_back(static_cast<int>(ed.iEnumValue), std::string(ed.szEnumName));
        }
    }
    // Descr 不可用（老 DLL）时退回 support[]
    if (out.items.empty())
    {
        const dvpUint32 m = (n > 64) ? 64 : n;
        for (dvpUint32 i = 0; i < m; ++i)
            out.items.emplace_back(static_cast<int>(support[i]), std::string());
    }
    return true;
}

bool CameraDs::getBoolProp(const char *name, bool &out) const
{
    if (!g_sdk || !g_sdk->fnDvpGetBoolValue || !m_handle || !name)
        return false;

    bool v = false;
    if (g_sdk->fnDvpGetBoolValue(m_handle, name, &v) != DVP_STATUS_OK)
        return false;
    out = v;
    return true;
}

// ==================== ★★ 属性下发（带校验 + 失败必记）====================
//
// 这三条是"**设置曝光时间老是不成功**"的正解（用户 2026-09-15 提的那件事）：
//
//   母工程 ds_cam.cpp 里那行 `// 初始化曝光模式，曝光时间，模拟增益，消频闪，分辨率`
//   **是被注释掉的** —— 它从来就没设过；就算设，也是"猜一个值写进去、不看结果"。
//
//   官方 `Sample/VC++/BasicFunction` 的做法是：
//     ① `dvpGetFloatValue(h, "ExposureTime", &v, &descr)` —— **取当前值的同时把
//        合法范围（descr.fMin/fMax/step）一起拿回来**，滑块范围就用这个
//     ② 先读 `ExposureAuto`：**AE 开着的时候手动曝光控件直接置灰**，
//        因为 AE 开着时写手动曝光会被拒（DVP_STATUS_IN_AUTO = -30）
//     ③ 逐句判返回值
//
//   我们照这个来。⚠ 每一步的失败都写 ui_perf.log —— 这条路上原来一个字都没有。

// 把"合法取值"拼成一行，失败时直接告诉现场该填几
std::string CameraDs::enumChoices(const char *name) const
{
    std::string s;
    if (!g_sdk || !g_sdk->fnDvpGetEnumDescr)
        return "(这个 DLL 没有 dvpGetEnumDescr，问不到合法取值)";
    for (dvpUint32 i = 0; i < 64; ++i)
    {
        dvpEnumDescr ed{};
        if (g_sdk->fnDvpGetEnumDescr(m_handle, name, i, &ed) != DVP_STATUS_OK)
            break;
        if (!s.empty())
            s += ", ";
        s += std::to_string(static_cast<int>(ed.iEnumValue));
        if (ed.szEnumName[0])
        {
            s += ":";
            s += ed.szEnumName;
        }
    }
    return s.empty() ? "(相机没报出任何合法取值)" : s;
}

bool CameraDs::setFloatPropChecked(const char *name, double v, const char *what)
{
    if (!m_handle || !g_sdk || !g_sdk->fnDvpSetFloatValue)
        return false;

    // ① 范围问相机
    double lo = 0, hi = 0;
    bool haveRange = false;
    if (g_sdk->fnDvpGetFloatValue)
    {
        float cur = 0.0f;
        dvpFloatDescr d{};
        if (g_sdk->fnDvpGetFloatValue(m_handle, name, &cur, &d) == DVP_STATUS_OK &&
            d.fMax > d.fMin)
        {
            lo = d.fMin;
            hi = d.fMax;
            haveRange = true;
        }
    }

    // ② 越界就 clamp（不 clamp 会被 SDK 拒：PARAMETER_OUT_OF_BOUND）
    double use = v;
    if (haveRange)
    {
        if (use < lo) use = lo;
        if (use > hi) use = hi;
    }

    // ③ 下发 + 看返回值
    const dvpStatus st = g_sdk->fnDvpSetFloatValue(m_handle, name,
                                                   static_cast<float>(use));
    if (st != DVP_STATUS_OK)
    {
        dsLogf("[度申] ★%s 下发失败：%s = %.3f → %s(%d)", what, name, use,
               dsStatusName(static_cast<int>(st)), static_cast<int>(st));
        return false;
    }
    if (haveRange && use != v)
    {
        dsLogf("[度申] %s 请求 %.3f 超出相机给的 [%.3f, %.3f]，已收到 %.3f",
               what, v, lo, hi, use);
    }
    return true;
}

bool CameraDs::setEnumPropChecked(const char *name, int v, const char *what)
{
    if (!m_handle || !g_sdk || !g_sdk->fnDvpSetEnumValue)
        return false;

    // ★ 合法取值**问相机**（官方 Trigger 例程就是拿 dvpGetEnumDescr 一个个列的），
    //   不在里面就**不下发**，并把合法取值打出来 —— 现场看一眼就知道该填几。
    //   这一条正是"海康 LINE0..3 / 度申 LINE1..8 差一根线"那类坑的解药：
    //   别写映射表，问相机。
    bool known = false, legal = false;
    if (g_sdk->fnDvpGetEnumDescr)
    {
        for (dvpUint32 i = 0; i < 64; ++i)
        {
            dvpEnumDescr ed{};
            if (g_sdk->fnDvpGetEnumDescr(m_handle, name, i, &ed) != DVP_STATUS_OK)
                break;
            known = true;
            if (static_cast<int>(ed.iEnumValue) == v)
            {
                legal = true;
                break;
            }
        }
    }
    if (known && !legal)
    {
        dsLogf("[度申] ★%s = %d 不在相机的合法取值里，**没有下发**。合法取值：%s",
               what, v, enumChoices(name).c_str());
        return false;
    }

    const dvpStatus st = g_sdk->fnDvpSetEnumValue(m_handle, name,
                                                  static_cast<dvpInt32>(v));
    if (st != DVP_STATUS_OK)
    {
        dsLogf("[度申] ★%s 下发失败：%s = %d → %s(%d)", what, name, v,
               dsStatusName(static_cast<int>(st)), static_cast<int>(st));
        return false;
    }
    return true;
}

bool CameraDs::setBoolPropChecked(const char *name, bool v, const char *what)
{
    if (!m_handle || !g_sdk || !g_sdk->fnDvpSetBoolValue)
        return false;

    const dvpStatus st = g_sdk->fnDvpSetBoolValue(m_handle, name, v);
    if (st != DVP_STATUS_OK)
    {
        dsLogf("[度申] ★%s 下发失败：%s = %d → %s(%d)", what, name, v ? 1 : 0,
               dsStatusName(static_cast<int>(st)), static_cast<int>(st));
        return false;
    }
    return true;
}


// ==================== 本工程新增的接口 ====================

void CameraDs::setSink(RawSink sink)
{{
    std::lock_guard<std::mutex> lk(sinkMtx_);
    sink_ = std::move(sink);
}}

// 把配置推给相机。运行中可改：曝光/增益/触发模式。
// 注意这里跑在**调用者线程**（界面线程），不是 SDK 回调线程，
// 所以直接调 SDK 是安全的；真实产品若要更稳，应转成"控制线程下发"。
void CameraDs::applyConfig(const CameraConfig& cfg)
{{
    {{
        std::lock_guard<std::mutex> lk(cfgMtx_);
        cfg_ = cfg;
    }}

    if (!isOpen())
        return;

    // 连续=0 / 软触发=1 / 硬触发=2（与母工程 set_state_tr 的取值一致）
    const int mode = !cfg.triggerEnabled ? 0 : (cfg.softwareTrigger ? 1 : 2);
    setTriggerMode(mode);

    // ============ ★★ 曝光 / 增益 / 帧率 / 白平衡（按官方 BasicFunction 例程重写）============
    //
    // 用户 2026-09-15：「直接完善度申相机的了，但不能影响海康之前已经可以用的」。
    //
    // ★ 为什么不能照抄母工程：母工程 ds_cam.cpp 里那行
    //     `//  初始化曝光模式，曝光时间，模拟增益，消频闪，分辨率`  **是被注释掉的** ——
    //   它从来没设过度申的曝光。这正是用户说的「之前老是设置曝光时间不成功」。
    //
    // ★ 官方例程的三条做法，一条都不能少：
    //   ① 范围**问相机**（Get 时把 descr 一起拿回来），不写死 → 见 setFloatPropChecked
    //   ② **先关自动曝光**再写手动曝光 —— AE 开着时手动曝光会被拒
    //      （DVP_STATUS_IN_AUTO = -30），这是"设置了没反应"最典型的成因
    //   ③ 每一步都判返回值并记日志 —— 原来丢返回值 = 静默失败

    // ① 自动曝光先表态（0=关 / 1=一次 / 2=连续，两家的语义一致）
    setEnumPropChecked("ExposureAuto", cfg.autoExposure ? 1 : 0, "自动曝光");

    // ② 手动曝光：只在 AE 关着的时候写（AE 开着写会被拒）
    if (!cfg.autoExposure)
        setFloatPropChecked("ExposureTime", cfg.exposureUs, "曝光时间");

    // ③ 增益
    setFloatPropChecked("Gain", cfg.analogGain, "模拟增益");

    // ④ 帧率：只在**连续模式**下有意义（触发时出图快慢由脉冲决定）
    if (!cfg.triggerEnabled)
    {
        setBoolPropChecked("AcquisitionFrameRateEnable", true, "帧率使能");
        setFloatPropChecked("AcquisitionFrameRate", cfg.frameRate, "帧率");
    }

    // ⑤ 白平衡（0=关 / 1=一次 / 2=连续）
    setEnumPropChecked("BalanceWhiteAuto", cfg.awbOperation, "白平衡");

    // ============ ⚠ 触发源线 / 触发沿 / 每触发几张：**先不下发** ============
    //
    // 原因：这三项的"取值含义"两家**确实不一样**，而且不能用猜的 ——
    //   · 触发源线：度申专用接口是 0=软件、**1~8 = Line1~Line8**（1 起）；
    //     海康是 LINE0..LINE3（0 起）。差这一格就是"接错一根线"。
    //   · 触发沿：我们内部的枚举（1/2/3/4）与度申专用接口的
    //     dvpTriggerInputType **数值完全一致**，但 GenICam 的 `TriggerActivation`
    //     标准取值是另一套（通常是 RisingEdge=0/FallingEdge=1/LevelHigh=2/LevelLow=3）
    //     —— 到底哪一套，**必须问相机**，不能推。
    //
    // ★ 所以留到探针上机之后：`test_hardware.exe --props` 会把每台相机对这几个属性的
    //   **合法取值 + 名字**列出来（`enumChoices()` / `getEnumProp()`），
    //   照那张表写映射，一次就对。**先别把猜的映射写进产品。**
    //   （这条按的是本工程的教训 24：讲得通 ≠ 就是它，别拿"推测"当"验证"。）
}}

// SDK 回调线程调用。这里只做「包一帧 + 交出去」，重活一律不在这里做。
void CameraDs::deliverToSink(cv::Mat img, uint64_t sdkFrameNum)
{{
    RawSink s;
    {{
        std::lock_guard<std::mutex> lk(sinkMtx_);
        s = sink_;
    }}
    if (!s || img.empty())
        return;

    auto buf = std::make_shared<ImageBuffer>(std::move(img));

    RawFrame rf;
    rf.sdkFrameNum = sdkFrameNum;   // ★ 供丢帧检测：这一路自己的帧号
    // trigId 留 0：相机自己不知道"第几个触发脉冲"，硬触发的轮次对齐由脉冲源或
    // 帧号基线负责。流水线在 trigId==0 时会退回到 frameId - 基线 的方式。
    rf.trigId = 0;
    rf.hostNs = nowNs();
    rf.image  = buf;

    s(std::move(rf));
    delivered_.fetch_add(1, std::memory_order_relaxed);
}}

} // namespace yj
