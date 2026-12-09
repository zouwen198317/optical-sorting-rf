// 海康相机封装实现（对齐母工程 haik_cam.cpp，SDK 调用逻辑原样）。
// 差异：母工程用 Qt 信号推帧 → 新工程存 latestFrame 加锁轮询；
//       DLL 缺失（母工程 release 亦无 MvCameraControl.dll）→ 包含真实 SDK 头文件
//       拿类型（头无 #pragma comment(lib)，不自动链接），函数经 LoadLibrary +
//       GetProcAddress 动态解析：有 dll 走真实 SDK；无 dll 走桩回退
//       （枚举 0 台、open 返回 -1），程序不崩溃。
#include "core/camera/cam_haik.h"

#include "core/common.h"

#include <cstdio>
#include <cstring>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <opencv2/imgproc.hpp>

// 真实 SDK 头文件（仅取类型/常量，无自动链接）
#include "MvCameraControl.h"

namespace yj {

// ==================== 动态加载海康 SDK ====================
namespace {

// 枚举设备类型（对齐母工程 open/list_camera）
constexpr unsigned int kTlType = MV_GIGE_DEVICE | MV_USB_DEVICE;

// 函数指针（LoadLibrary 解析）
typedef int(__stdcall *FnEnumDevices)(unsigned int, MV_CC_DEVICE_INFO_LIST *);
typedef int(__stdcall *FnCreateHandle)(void **, MV_CC_DEVICE_INFO *);

// ★★ MV_CC_OpenDevice 在 MVS 4.x 是**三个参数**（后两个有默认值）：
//      int __stdcall MV_CC_OpenDevice(void* handle, unsigned int nAccessMode, unsigned short nSwitchoverKey);
//    3.x 是一参。**动态加载的 typedef 必须与目标机器上那版 SDK 完全一致，
//    而且编译器抓不到这种错** —— typedef 是我们自己写的，多一个少一个参数都合法。
//
//    实测症状：按一参 typedef 去调 4.3 的 DLL，后两个参数取的是寄存器里的垃圾值，
//    nAccessMode 变成随机数 → MV_CC_OpenDevice 返回 0x80000004 (MV_E_PARAMETER)
//    "传入的参数错误"。查这个错会以为是句柄坏了或者相机被占用，其实是我们调错了。
typedef int(__stdcall *FnOpenDevice)(void *, unsigned int, unsigned short);
typedef int(__stdcall *FnCloseDevice)(void *);
typedef int(__stdcall *FnDestroyHandle)(void *);
typedef int(__stdcall *FnStartGrabbing)(void *);
typedef int(__stdcall *FnStopGrabbing)(void *);
typedef int(__stdcall *FnRegisterImageCallBackEx)(
    void *, void(__stdcall *)(unsigned char *, MV_FRAME_OUT_INFO_EX *, void *), void *);
typedef int(__stdcall *FnGetOptimalPacketSize)(void *);
typedef int(__stdcall *FnSetEnumValue)(void *, const char *, unsigned int);
typedef int(__stdcall *FnSetCommandValue)(void *, const char *);
typedef int(__stdcall *FnGetIntValue)(void *, const char *, MVCC_INTVALUE *);
typedef int(__stdcall *FnSetFloatValue)(void *, const char *, float);

// ★★ 通用属性查询用的三个（**可选**，不进下面的完整性检查）——
//   少一个导出不该把整个海康后端判成"未加载"。
typedef int(__stdcall *FnGetEnumValue)(void *, const char *, MVCC_ENUMVALUE *);
typedef int(__stdcall *FnGetEnumEntrySymbolic)(void *, const char *, MVCC_ENUMENTRY *);
typedef int(__stdcall *FnGetBoolValue)(void *, const char *, bool *);
typedef int(__stdcall *FnSetStringValue)(void *, const char *, const char *);
typedef int(__stdcall *FnSetBoolValue)(void *, const char *, bool);
typedef int(__stdcall *FnGetFloatValue)(void *, const char *, MVCC_FLOATVALUE *);

struct SdkFuncs
{
    FnEnumDevices             fnEnumDevices;
    FnCreateHandle            fnCreateHandle;
    FnOpenDevice              fnOpenDevice;
    FnCloseDevice             fnCloseDevice;
    FnDestroyHandle           fnDestroyHandle;
    FnStartGrabbing           fnStartGrabbing;
    FnStopGrabbing            fnStopGrabbing;
    FnRegisterImageCallBackEx fnRegisterImageCallBackEx;
    FnGetOptimalPacketSize    fnGetOptimalPacketSize;
    FnSetEnumValue            fnSetEnumValue;
    FnSetCommandValue         fnSetCommandValue;
    FnGetIntValue             fnGetIntValue;
    FnSetFloatValue           fnSetFloatValue;
    FnSetStringValue          fnSetStringValue;
    FnSetBoolValue            fnSetBoolValue;
    FnGetFloatValue           fnGetFloatValue;
    // 通用属性（可选）
    FnGetEnumValue            fnGetEnumValue;
    FnGetEnumEntrySymbolic    fnGetEnumEntrySymbolic;
    FnGetBoolValue            fnGetBoolValue;
};

SdkFuncs *g_sdk = nullptr;
HMODULE  g_hDll = nullptr;

// 仅用于判断像素类型（对齐母工程 PixelType.h 值）
unsigned int g_pixelTypeMono8 = 0;
unsigned int g_pixelTypeRgb8Packed = 0;
unsigned int g_pixelTypeBgr8Packed = 0;
unsigned int g_pixelTypeBayerRG8 = 0;

} // namespace

// ==================== 类实现 ====================

CameraHaik::CameraHaik()
{
    loadSdk();
}

CameraHaik::~CameraHaik()
{
    close();
}

bool CameraHaik::loadSdk()
{
    static bool attempted = false;
    if (attempted)
        return s_sdkLoaded.load();
    attempted = true;

    g_hDll = ::LoadLibraryA("MvCameraControl.dll");
    if (!g_hDll)
    {
        // ★ 必须带上 GetLastError：126 = 文件在但**依赖缺**（多半是被 exe 目录里
        //   一份版本不对的拷贝盖住了，或它的兄弟 DLL 没找到），
        //   2 = 真的没有这个文件。两种情况的处理完全不同，不报出来只能靠猜。
        std::printf("[haik] MvCameraControl.dll 加载失败（GetLastError=%lu）\n",
                    static_cast<unsigned long>(::GetLastError()));
        return false;
    }

    auto resolve = [](const char *name) -> void * {
        return reinterpret_cast<void *>(::GetProcAddress(g_hDll, name));
    };

    auto *fn = new SdkFuncs{};
    fn->fnEnumDevices             = reinterpret_cast<FnEnumDevices>(resolve("MV_CC_EnumDevices"));
    fn->fnCreateHandle            = reinterpret_cast<FnCreateHandle>(resolve("MV_CC_CreateHandle"));
    fn->fnOpenDevice              = reinterpret_cast<FnOpenDevice>(resolve("MV_CC_OpenDevice"));
    fn->fnCloseDevice             = reinterpret_cast<FnCloseDevice>(resolve("MV_CC_CloseDevice"));
    fn->fnDestroyHandle           = reinterpret_cast<FnDestroyHandle>(resolve("MV_CC_DestroyHandle"));
    fn->fnStartGrabbing           = reinterpret_cast<FnStartGrabbing>(resolve("MV_CC_StartGrabbing"));
    fn->fnStopGrabbing            = reinterpret_cast<FnStopGrabbing>(resolve("MV_CC_StopGrabbing"));
    fn->fnRegisterImageCallBackEx = reinterpret_cast<FnRegisterImageCallBackEx>(resolve("MV_CC_RegisterImageCallBackEx"));
    fn->fnGetOptimalPacketSize    = reinterpret_cast<FnGetOptimalPacketSize>(resolve("MV_CC_GetOptimalPacketSize"));
    fn->fnSetEnumValue            = reinterpret_cast<FnSetEnumValue>(resolve("MV_CC_SetEnumValue"));
    fn->fnSetCommandValue         = reinterpret_cast<FnSetCommandValue>(resolve("MV_CC_SetCommandValue"));
    fn->fnGetIntValue             = reinterpret_cast<FnGetIntValue>(resolve("MV_CC_GetIntValue"));
    fn->fnSetFloatValue           = reinterpret_cast<FnSetFloatValue>(resolve("MV_CC_SetFloatValue"));
    fn->fnSetStringValue          = reinterpret_cast<FnSetStringValue>(resolve("MV_CC_SetStringValue"));
    fn->fnSetBoolValue            = reinterpret_cast<FnSetBoolValue>(resolve("MV_CC_SetBoolValue"));
    fn->fnGetFloatValue           = reinterpret_cast<FnGetFloatValue>(resolve("MV_CC_GetFloatValue"));
    fn->fnGetEnumValue            = reinterpret_cast<FnGetEnumValue>(resolve("MV_CC_GetEnumValue"));
    fn->fnGetEnumEntrySymbolic    = reinterpret_cast<FnGetEnumEntrySymbolic>(resolve("MV_CC_GetEnumEntrySymbolic"));
    fn->fnGetBoolValue            = reinterpret_cast<FnGetBoolValue>(resolve("MV_CC_GetBoolValue"));

    if (!fn->fnEnumDevices || !fn->fnCreateHandle || !fn->fnOpenDevice ||
        !fn->fnCloseDevice || !fn->fnDestroyHandle || !fn->fnStartGrabbing ||
        !fn->fnStopGrabbing || !fn->fnRegisterImageCallBackEx ||
        !fn->fnSetEnumValue || !fn->fnSetCommandValue || !fn->fnGetIntValue)
    {
        delete fn;
        ::FreeLibrary(g_hDll);
        g_hDll = nullptr;
        std::printf("[haik] MvCameraControl.dll 函数解析不完整，走桩回退\n");
        return false;
    }

    g_sdk = fn;
    s_sdkLoaded.store(true);
    return true;
}

// 枚举相机（对齐母工程 list_camera：UserDefinedName 列表）
int CameraHaik::listCameras(std::vector<std::string> &out)
{
    out.clear();
    if (!s_sdkLoaded.load() || !g_sdk)
        return 0;

    MV_CC_DEVICE_INFO_LIST stDeviceList{};
    if (g_sdk->fnEnumDevices(kTlType, &stDeviceList) != MV_OK)
        return 0;

    for (unsigned int i = 0; i < stDeviceList.nDeviceNum; ++i)
    {
        MV_CC_DEVICE_INFO *pInfo = stDeviceList.pDeviceInfo[i];
        if (!pInfo)
            continue;

        if (pInfo->nTLayerType == MV_GIGE_DEVICE)
        {
            out.emplace_back(reinterpret_cast<char *>(pInfo->SpecialInfo.stGigEInfo.chUserDefinedName));
        }
        else if (pInfo->nTLayerType == MV_USB_DEVICE)
        {
            out.emplace_back(reinterpret_cast<char *>(pInfo->SpecialInfo.stUsb3VInfo.chUserDefinedName));
        }
    }
    return static_cast<int>(out.size());
}

int CameraHaik::open(const std::string &name)
{
    close();
    if (!s_sdkLoaded.load() || !g_sdk)
        return -1;

    // ---- 枚举设备，按 UserDefinedName 匹配（空名取 0）----
    MV_CC_DEVICE_INFO_LIST stDeviceList{};
    if (g_sdk->fnEnumDevices(kTlType, &stDeviceList) != MV_OK)
        return -1;

    if (stDeviceList.nDeviceNum <= 0)
        return -1;

    int camIndex = 0;
    bool found = false;
    for (unsigned int i = 0; i < stDeviceList.nDeviceNum; ++i)
    {
        MV_CC_DEVICE_INFO *pInfo = stDeviceList.pDeviceInfo[i];
        if (!pInfo)
            continue;

        std::string camName;
        if (pInfo->nTLayerType == MV_GIGE_DEVICE)
            camName = reinterpret_cast<char *>(pInfo->SpecialInfo.stGigEInfo.chUserDefinedName);
        else if (pInfo->nTLayerType == MV_USB_DEVICE)
            camName = reinterpret_cast<char *>(pInfo->SpecialInfo.stUsb3VInfo.chUserDefinedName);
        else
            continue;

        if (name.empty())
        {
            camIndex = static_cast<int>(i);
            found = true;
            break;
        }
        if (name == camName)
        {
            camIndex = static_cast<int>(i);
            found = true;
            break;
        }
    }
    if (!found)
    {
        std::printf("[haik] 枚举到 %u 台，但没有名字等于 \"%s\" 的（匹配 UserDefinedName）\n",
                    stDeviceList.nDeviceNum, name.c_str());
        return -1;
    }

    // ---- 创建句柄并打开 ----
    // ⚠ 这里每一步都把 SDK 的返回码打出来。理由：相机打不开时，光看"打开失败"
    //   根本分不清是"枚举没找到""句柄建不出来""设备被占用"还是"网络不通"——
    //   而这四种的处置办法完全不同。现场排查时这几行日志能省掉一次出差。
    void *hDev = nullptr;
    const int rCreate = g_sdk->fnCreateHandle(&hDev, stDeviceList.pDeviceInfo[camIndex]);
    if (rCreate != MV_OK)
    {
        std::printf("[haik] MV_CC_CreateHandle 失败 0x%08X（相机 %s）\n", rCreate, name.c_str());
        return -1;
    }

    // 独占访问（MV_ACCESS_Exclusive = 1），switchoverKey = 0
    const int rOpen = g_sdk->fnOpenDevice(hDev, 1u, 0u);
    if (rOpen != MV_OK)
    {
        std::printf("[haik] MV_CC_OpenDevice 失败 0x%08X（相机 %s）"
                    "—— 常见原因：被占用 / 网段不通 / IP 未配\n", rOpen, name.c_str());
        g_sdk->fnDestroyHandle(hDev);
        return -1;
    }
    std::printf("[haik] 相机 %s 已打开\n", name.c_str());

    // GigE 最优包长（对齐母工程）
    if (stDeviceList.pDeviceInfo[camIndex]->nTLayerType == MV_GIGE_DEVICE)
    {
        int nPacketSize = g_sdk->fnGetOptimalPacketSize(hDev);
        if (nPacketSize > 0)
            g_sdk->fnSetEnumValue(hDev, "GevSCPSPacketSize", static_cast<unsigned int>(nPacketSize));
    }

    // TriggerMode OFF（连续采集）
    if (g_sdk->fnSetEnumValue(hDev, "TriggerMode", MV_TRIGGER_MODE_OFF) != MV_OK)
    {
        g_sdk->fnCloseDevice(hDev);
        g_sdk->fnDestroyHandle(hDev);
        return -1;
    }

    // PayloadSize / Width / Height
    MVCC_INTVALUE stParam{};
    if (g_sdk->fnGetIntValue(hDev, "PayloadSize", &stParam) != MV_OK)
    {
        g_sdk->fnCloseDevice(hDev);
        g_sdk->fnDestroyHandle(hDev);
        return -1;
    }
    m_payloadSize = static_cast<int>(stParam.nCurValue);

    if (g_sdk->fnGetIntValue(hDev, "Width", &stParam) != MV_OK)
    {
        g_sdk->fnCloseDevice(hDev);
        g_sdk->fnDestroyHandle(hDev);
        return -1;
    }
    m_width = static_cast<int>(stParam.nCurValue);

    if (g_sdk->fnGetIntValue(hDev, "Height", &stParam) != MV_OK)
    {
        g_sdk->fnCloseDevice(hDev);
        g_sdk->fnDestroyHandle(hDev);
        return -1;
    }
    m_height = static_cast<int>(stParam.nCurValue);

    m_hDevHandle = hDev;
    m_camIndex = camIndex;

    // ---- 注册帧回调（pUser=this 还原实例；泛化签名与 SDK 精确类型 ABI 兼容，强转注册）----
    if (g_sdk->fnRegisterImageCallBackEx(
            m_hDevHandle,
            reinterpret_cast<void(__stdcall *)(unsigned char *, MV_FRAME_OUT_INFO_EX *, void *)>(
                &CameraHaik::imageCallBack),
            this) != MV_OK)
    {
        g_sdk->fnCloseDevice(m_hDevHandle);
        g_sdk->fnDestroyHandle(m_hDevHandle);
        m_hDevHandle = nullptr;
        return -1;
    }

    // ---- 开始取流 ----
    start();

    m_open.store(true);
    return 0;
}

void CameraHaik::close()
{
    if (!s_sdkLoaded.load() || !g_sdk)
    {
        m_open.store(false);
        return;
    }

    if (m_hDevHandle)
    {
        g_sdk->fnStopGrabbing(m_hDevHandle);
        g_sdk->fnRegisterImageCallBackEx(m_hDevHandle, nullptr, nullptr);
        g_sdk->fnCloseDevice(m_hDevHandle);
        g_sdk->fnDestroyHandle(m_hDevHandle);
        m_hDevHandle = nullptr;
    }

    m_open.store(false);
    m_running.store(false);
}

bool CameraHaik::start()
{
    if (!s_sdkLoaded.load() || !g_sdk || !m_hDevHandle || m_running.load())
        return false;
    if (g_sdk->fnStartGrabbing(m_hDevHandle) != MV_OK)
        return false;
    m_running.store(true);
    return true;
}

void CameraHaik::stop()
{
    if (!m_running.exchange(false)) return;
    if (s_sdkLoaded.load() && g_sdk && m_hDevHandle)
        g_sdk->fnStopGrabbing(m_hDevHandle);
}

int CameraHaik::setTriggerMode(int mode)
{
    if (!s_sdkLoaded.load() || !g_sdk || !m_hDevHandle)
        return -1;

    if (mode != TR_CONTINUE_MODE && mode != TR_SOFT_MODE && mode != TR_HARD_MODE)
        return -1;

    stop();

    const int nRet = applyTriggerEnum(mode);

    if (nRet != MV_OK)
    {
        // ★★ 失败也必须把相机**重新拉起来**。
        //
        //   原来这里是 `return -1;` —— 而上面刚 `stop()` 过，于是相机就停在
        //   StopGrabbing 状态，**画面从此全黑、再也回不来**；
        //   调用方 applyConfig 又没看返回值，连个错都不报。
        //   2026-09-12 用户报的"设置到连续模式画面全黑"走的就是这条路径。
        //
        //   所以：尽力恢复成上一次成功的模式，**无论如何都 start()**。
        const int prev = m_triggerMode.load();
        if (prev != mode)
            applyTriggerEnum(prev);
        start();

        // 让它可见 —— 静默失败是这次最难查的地方。
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "[相机] ★%s 切换触发模式失败（SDK 返回 %d），已回退到原模式并继续取流",
                      cfg_.serial.c_str(), nRet);
        coreLog(buf);
        return -1;
    }

    m_triggerMode.store(mode);
    start();
    return 0;
}

// 只改触发相关的枚举，**不 stop/start** —— 给 setTriggerMode 在失败回退时复用。
int CameraHaik::applyTriggerEnum(int mode) const
{
    int nRet = MV_OK;
    switch (mode)
    {
    case TR_CONTINUE_MODE:
        nRet = g_sdk->fnSetEnumValue(m_hDevHandle, "TriggerMode", MV_TRIGGER_MODE_OFF);
        break;
    case TR_SOFT_MODE:
        nRet = g_sdk->fnSetEnumValue(m_hDevHandle, "TriggerMode", MV_TRIGGER_MODE_ON);
        if (nRet == MV_OK)
            nRet = g_sdk->fnSetEnumValue(m_hDevHandle, "TriggerSource", MV_TRIGGER_SOURCE_SOFTWARE);
        break;
    case TR_HARD_MODE:
    {
        nRet = g_sdk->fnSetEnumValue(m_hDevHandle, "TriggerMode", MV_TRIGGER_MODE_ON);
        if (nRet == MV_OK)
        {
            // ★ 用配置里的**触发输入线**，不再写死 LINE0。
            //   原来写死 LINE0 → 界面上那个「触发输入线」是个**死控件**
            //   （能改、能存、下发时被忽略），换线就静默不生效。
            //   MVS 的 TriggerSource 枚举是连续的：LINE0=0, LINE1=1, …
            const int line = (cfg_.triggerLine >= 0 && cfg_.triggerLine <= 3) ? cfg_.triggerLine : 0;
            nRet = g_sdk->fnSetEnumValue(m_hDevHandle, "TriggerSource",
                                         MV_TRIGGER_SOURCE_LINE0 + static_cast<unsigned int>(line));
        }
        break;
    }
    default:
        return -1;
    }
    return nRet;
}

void CameraHaik::softTrigger()
{
    if (!s_sdkLoaded.load() || !g_sdk || !m_hDevHandle)
        return;
    g_sdk->fnSetCommandValue(m_hDevHandle, "TriggerSoftware");
}

int CameraHaik::setExposureTime(double us)
{
    if (!s_sdkLoaded.load() || !g_sdk || !m_hDevHandle)
        return -1;
    return g_sdk->fnSetFloatValue(m_hDevHandle, "ExposureTime", static_cast<float>(us));
}

double CameraHaik::exposureTime() const
{
    if (!s_sdkLoaded.load() || !g_sdk || !m_hDevHandle)
        return -1.0;
    MVCC_FLOATVALUE v{};
    if (g_sdk->fnGetFloatValue(m_hDevHandle, "ExposureTime", &v) == MV_OK)
        return v.fCurValue;
    return -1.0;
}

// 白平衡。★ 这里**必须做映射**，不能把 UI 的下标直接丢给 SDK：
//   G 的下拉是 {关闭, 一次, 连续} → 下标 0/1/2
//   而 MVS 的枚举是 MV_BALANCEWHITE_AUTO_OFF=0 / _CONTINUOUS=1 / _ONCE=2
//   —— "一次"和"连续"**正好是反的**。直接发下标的话，点"连续"实际是"一次"，
//   看着像生效了其实没有（相机不会持续跟踪白平衡）。
int CameraHaik::setAwbOperation(int op)
{
    if (!s_sdkLoaded.load() || !g_sdk || !m_hDevHandle)
        return -1;
    unsigned int v = 0;                 // MV_BALANCEWHITE_AUTO_OFF
    if (op == 1)      v = 2;            // 一次 → MV_BALANCEWHITE_AUTO_ONCE
    else if (op == 2) v = 1;            // 连续 → MV_BALANCEWHITE_AUTO_CONTINUOUS
    return g_sdk->fnSetEnumValue(m_hDevHandle, "BalanceWhiteAuto", v);
}

// 自动曝光。★ 这个枚举是自然序：OFF=0 / ONCE=1 / CONTINUOUS=2
//   —— 和 BalanceWhiteAuto（0/2/1）**不一样**，所以两个映射不能共用。
int CameraHaik::setAutoExposure(int op)
{
    if (!s_sdkLoaded.load() || !g_sdk || !m_hDevHandle)
        return -1;
    return g_sdk->fnSetEnumValue(m_hDevHandle, "ExposureAuto", op != 0 ? 2u : 0u);
}

// 帧率。只有连续模式有意义（触发模式下帧由脉冲给）。
// MVS 要先打开 AcquisitionFrameRateEnable 才认 AcquisitionFrameRate。
int CameraHaik::setFrameRate(double fps)
{
    if (!s_sdkLoaded.load() || !g_sdk || !m_hDevHandle)
        return -1;
    if (g_sdk->fnSetBoolValue)
        g_sdk->fnSetBoolValue(m_hDevHandle, "AcquisitionFrameRateEnable", true);
    return g_sdk->fnSetFloatValue(m_hDevHandle, "AcquisitionFrameRate", static_cast<float>(fps));
}

int CameraHaik::setGain(double gain)
{
    if (!s_sdkLoaded.load() || !g_sdk || !m_hDevHandle)
        return -1;
    return g_sdk->fnSetFloatValue(m_hDevHandle, "Gain", static_cast<float>(gain));
}

double CameraHaik::gain() const
{
    if (!s_sdkLoaded.load() || !g_sdk || !m_hDevHandle)
        return -1.0;
    MVCC_FLOATVALUE v{};
    if (g_sdk->fnGetFloatValue(m_hDevHandle, "Gain", &v) == MV_OK)
        return v.fCurValue;
    return -1.0;
}

// 帧回调（SDK 线程）：拷贝后构 Mat 存 latestFrame
void __stdcall CameraHaik::imageCallBack(unsigned char *pData,
                                         void *pFrameInfo, void *pUser)
{
    auto *self = static_cast<CameraHaik *>(pUser);
    if (!self || !pData || !pFrameInfo)
        return;

    auto *info = static_cast<MV_FRAME_OUT_INFO_EX *>(pFrameInfo);
    if (info->nWidth <= 10 || info->nHeight <= 10)
        return;

    try
    {
        cv::Mat img;
        switch (info->enPixelType)
        {
        case PixelType_Gvsp_Mono8:
            img = cv::Mat(info->nHeight, info->nWidth, CV_8UC1, pData).clone();
            break;
        case PixelType_Gvsp_RGB8_Packed:
        case PixelType_Gvsp_BGR8_Packed:
            img = cv::Mat(info->nHeight, info->nWidth, CV_8UC3, pData).clone();
            break;
        case PixelType_Gvsp_BayerRG8:
        {
            cv::Mat bayer(info->nHeight, info->nWidth, CV_8UC1, pData);
            cv::Mat rgb;
            cv::cvtColor(bayer, rgb, cv::COLOR_BayerRG2RGB);
            img = rgb;
            break;
        }
        // ★ BayerGR8 —— 母工程认这个（haik_huay_cam.cpp 的 BayerGR8 分支用
        //   cv::COLOR_BayerGR2RGB），而 G 原来**只认 RG8**，于是 BayerGR8 的
        //   每一帧都掉进下面的 default 被静默丢掉。
        //   现象：画面全黑、什么都没有、还不报错。2026-09-12 用户报的正是这个。
        case PixelType_Gvsp_BayerGR8:
        {
            cv::Mat bayer(info->nHeight, info->nWidth, CV_8UC1, pData);
            cv::Mat rgb;
            cv::cvtColor(bayer, rgb, cv::COLOR_BayerGR2RGB);
            img = rgb;
            break;
        }
        default:
            // ★★ 不认识的格式原来是**静默丢掉每一帧** —— 最难查的一种失败：
            //   相机开着、取流着、就是没图，而且一声不吭。
            //   现在每台相机记一次（只记一次，免得刷屏），把格式值写进日志。
            if (!self->fmtBadLogged_.exchange(true))
            {
                char buf[256];
                std::snprintf(buf, sizeof(buf),
                              "[相机] ★%s 的像素格式 0x%X 不支持 —— **每一帧都被丢弃**，"
                              "画面会全黑。对照 PixelType.h 补分支。",
                              self->cfg_.serial.c_str(),
                              static_cast<unsigned>(info->enPixelType));
                coreLog(buf);
            }
            return;
        }

        // 第一帧记一次实际格式（正常时也记）—— 以后对不上时有据可查。
        if (!self->fmtLogged_.exchange(true))
        {
            char buf[224];
            std::snprintf(buf, sizeof(buf), "[相机] %s 首帧格式 0x%X，%ux%u",
                          self->cfg_.serial.c_str(),
                          static_cast<unsigned>(info->enPixelType),
                          info->nWidth, info->nHeight);
            coreLog(buf);
        }

        self->deliverToSink(std::move(img), static_cast<uint64_t>(info->nFrameNum));
    }
    catch (...)
    {
        return;
    }
}

std::atomic<bool> CameraHaik::s_sdkLoaded{false};


// ==================== 本工程新增的接口 ====================

void CameraHaik::setSink(RawSink sink)
{{
    std::lock_guard<std::mutex> lk(sinkMtx_);
    sink_ = std::move(sink);
}}

// 把配置推给相机。运行中可改：曝光/增益/触发模式。
// 注意这里跑在**调用者线程**（界面线程），不是 SDK 回调线程，
// 所以直接调 SDK 是安全的；真实产品若要更稳，应转成"控制线程下发"。
bool CameraHaik::setUserDefinedName(const std::string& name)
{
    if (m_hDevHandle == nullptr || g_sdk == nullptr || g_sdk->fnSetStringValue == nullptr)
        return false;

    // MVS 的字段名就叫 DeviceUserID —— 对应枚举里的 chUserDefinedName。
    // 结构体里这个字段是 16 字节，名字太长会被相机侧直接拒绝；
    // 这里先截断到 15 字符，免得用户填了个长名字只看到一句"失败"。
    const std::string n = name.substr(0, 15);
    return g_sdk->fnSetStringValue(m_hDevHandle, "DeviceUserID", n.c_str()) == 0;
}

void CameraHaik::applyConfig(const CameraConfig& cfg)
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

    // ★ 自动曝光原来**根本不下发** —— "自动曝光"那个勾选框是死的。
    //   勾了之后相机仍然是手动曝光，只是我们不再下发 exposureUs 而已。
    setAutoExposure(cfg.autoExposure ? 1 : 0);
    if (!cfg.autoExposure)
        setExposureTime(cfg.exposureUs);
    setGain(cfg.analogGain);
    // ★ 帧率原来也不下发（连续模式下这才是决定出图快慢的那个数）。
    if (!cfg.triggerEnabled)
        setFrameRate(cfg.frameRate);
    // ★ 白平衡原来**根本不下发** —— 它只在配置里存着，改了永远到不了相机。
    //   2026-09-12 用户问「自动白平衡这些也是要自动生效的吧，查一下」，一查发现是死的。
    setAwbOperation(cfg.awbOperation);
}}

// SDK 回调线程调用。这里只做「包一帧 + 交出去」，重活一律不在这里做。
void CameraHaik::deliverToSink(cv::Mat img, uint64_t sdkFrameNum)
{{
    RawSink s;
    {{
        std::lock_guard<std::mutex> lk(sinkMtx_);
        s = sink_;
    }}
    if (!s || img.empty())
    {
        // ★ 这里原来**静默返回** —— 而「打开相机」到「接上流水线」之间有一小段窗口
        //   （相机在 open() 里就 StartGrabbing，而 setSink 在 rebuild 里更晚），
        //   那段窗口里的帧会走到这儿被丢掉。用户报黑屏时，必须先排除是这里。
        if (!s && !sinkNullLogged_.exchange(true))
        {
            char buf[224];
            std::snprintf(buf, sizeof(buf),
                          "[相机] ★%s 回调来了但**流水线还没接上**（sink 为空）—— 这一帧被丢",
                          cfg_.serial.c_str());
            coreLog(buf);
        }
        return;
    }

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

// ==================== ★★ 通用属性查询（只读，探针专用）====================
//
// ⚠ 这三个方法**只被 `test_hardware.exe --props` 调用**。
//   海康那条已经跑通的取帧/下发路径一行都不经过这里 —— 纯增量，不可能影响它。
//
// 用途：把"两家属性名是不是同一套 GenICam 标准名"从推测变成实测 ——
//       `--props` 在海康上打印一遍，再插一台度申打印一遍，两张表对齐看。
//       属性名在**度申**那边有头文件清单（dvpParam.h 的 V_* 宏）；
//       海康这边是运行时字符串，没有清单，只能这样问相机。

bool CameraHaik::getFloatProp(const char *name, FloatProp &out) const
{
    if (!g_sdk || !g_sdk->fnGetFloatValue || !m_hDevHandle || !name)
        return false;

    MVCC_FLOATVALUE fv{};
    if (g_sdk->fnGetFloatValue(m_hDevHandle, name, &fv) != MV_OK)
        return false;

    out.cur      = static_cast<double>(fv.fCurValue);
    out.min      = static_cast<double>(fv.fMin);
    out.max      = static_cast<double>(fv.fMax);
    out.step     = 0.0;   // MVS 的 MVCC_FLOATVALUE 不带步长
    out.hasRange = (fv.fMax > fv.fMin);
    return true;
}

bool CameraHaik::getEnumProp(const char *name, EnumProp &out) const
{
    if (!g_sdk || !g_sdk->fnGetEnumValue || !m_hDevHandle || !name)
        return false;

    MVCC_ENUMVALUE ev{};
    if (g_sdk->fnGetEnumValue(m_hDevHandle, name, &ev) != MV_OK)
        return false;

    out.cur = static_cast<int>(ev.nCurValue);
    out.items.clear();

    unsigned int n = ev.nSupportedNum;
    if (n > MV_MAX_XML_SYMBOLIC_NUM)
        n = MV_MAX_XML_SYMBOLIC_NUM;
    for (unsigned int i = 0; i < n; ++i)
    {
        const unsigned int val = ev.nSupportValue[i];
        std::string nm;
        // 名字要**逐个值**去问：MVCC_ENUMENTRY 的 nValue 是入参、chSymbolic 是出参
        if (g_sdk->fnGetEnumEntrySymbolic)
        {
            MVCC_ENUMENTRY en{};
            en.nValue = val;
            if (g_sdk->fnGetEnumEntrySymbolic(m_hDevHandle, name, &en) == MV_OK)
                nm = en.chSymbolic;
        }
        out.items.emplace_back(static_cast<int>(val), nm);
    }
    return true;
}

bool CameraHaik::getBoolProp(const char *name, bool &out) const
{
    if (!g_sdk || !g_sdk->fnGetBoolValue || !m_hDevHandle || !name)
        return false;

    bool v = false;
    if (g_sdk->fnGetBoolValue(m_hDevHandle, name, &v) != MV_OK)
        return false;
    out = v;
    return true;
}

} // namespace yj
