#include "core/camera/cam_mind.h"
#include "core/common.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <opencv2/imgproc.hpp>

#if YJ_MIND_HAS_SDK
#include <CameraApi.h>

namespace yj {
namespace {

#define MIND_API(X) \
    X(CameraSdkInit) X(CameraEnumerateDevice) X(CameraInit) X(CameraUnInit) \
    X(CameraSetCallbackFunction) X(CameraImageProcess) X(CameraPlay) X(CameraPause) \
    X(CameraGetCapability) X(CameraGetImageResolution) X(CameraSetTriggerMode) \
    X(CameraGetTriggerMode) X(CameraSetTriggerCount) X(CameraSoftTrigger) \
    X(CameraSetExtTrigSignalType) X(CameraGetExtTrigSignalType) X(CameraGetExtTrigCapability) \
    X(CameraSetInPutIOMode) X(CameraGetInPutIOModeCapbility) X(CameraSetAeState) \
    X(CameraGetAeState) X(CameraSetExposureTime) X(CameraGetExposureTime) \
    X(CameraGetExposureTimeRange) X(CameraSetAnalogGain) X(CameraGetAnalogGain) \
    X(CameraSetAnalogGainX) X(CameraGetAnalogGainX) X(CameraGetAnalogGainXRange) \
    X(CameraSetWbMode) X(CameraGetWbMode) X(CameraSetOnceWB) X(CameraSetFrameRate) \
    X(CameraGetFrameRate) X(CameraSetIspOutFormat) X(CameraGetIspOutFormat) \
    X(CameraGetMediaType) X(CameraSetMediaType) X(CameraGetFrameID) X(CameraSetFriendlyName)

struct MindSdk {
#define MIND_FIELD(name) decltype(&::name) name = nullptr;
    MIND_API(MIND_FIELD)
#undef MIND_FIELD
    HMODULE dll = nullptr;
    std::atomic<bool> ready{false};
    std::once_flag once;
    std::mutex enumMutex;
};

MindSdk& sdk()
{
    static MindSdk a;
    std::call_once(a.once, [&] {
        wchar_t path[32768]{};
        const DWORD n = GetModuleFileNameW(nullptr, path, 32768);
        if (!n || n >= 32768) return;
        std::wstring dll(path, n);
        dll.resize(dll.find_last_of(L"\\/") + 1);
        dll += L"MVCAMSDK_X64.dll";
        a.dll = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!a.dll) {
            char msg[160];
            std::snprintf(msg, sizeof(msg), "[MindVision] cannot load exe-local SDK, error=%lu", GetLastError());
            coreLog(msg);
            return;
        }
#define MIND_LOAD(name) a.name = reinterpret_cast<decltype(a.name)>(GetProcAddress(a.dll, #name));
        MIND_API(MIND_LOAD)
#undef MIND_LOAD
        if (!a.CameraSdkInit || !a.CameraEnumerateDevice || !a.CameraInit || !a.CameraUnInit ||
            !a.CameraSetCallbackFunction || !a.CameraImageProcess || !a.CameraPlay ||
            !a.CameraPause || !a.CameraGetCapability || !a.CameraSetTriggerMode ||
            !a.CameraSetIspOutFormat) {
            coreLog("[MindVision] SDK is missing required exports");
            return;
        }
        const int rc = a.CameraSdkInit(1);
        if (rc) {
            char msg[160];
            std::snprintf(msg, sizeof(msg), "[MindVision] CameraSdkInit failed, status=%d", rc);
            coreLog(msg);
            return;
        }
        a.ready.store(true);
        coreLog("[MindVision] SDK initialized from exe directory");
    });
    return a;
}

std::string narrow(const char* value, size_t cap)
{
    size_t len = 0;
    while (len < cap && value[len]) ++len;
    const int wn = MultiByteToWideChar(CP_ACP, 0, value, static_cast<int>(len), nullptr, 0);
    std::wstring wide(wn, L'\0');
    if (wn) MultiByteToWideChar(CP_ACP, 0, value, static_cast<int>(len), &wide[0], wn);
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide.data(), wn, nullptr, 0, nullptr, nullptr);
    std::string result(bytes, '\0');
    if (bytes) WideCharToMultiByte(CP_UTF8, 0, wide.data(), wn, &result[0], bytes, nullptr, nullptr);
    return result;
}

std::string deviceName(const tSdkCameraDevInfo& info)
{
    std::string name = narrow(info.acFriendlyName, sizeof(info.acFriendlyName));
    if (name.empty()) name = narrow(info.acProductName, sizeof(info.acProductName));
    if (name.empty()) name = "MindVision";
    const std::string serial = narrow(info.acSn, sizeof(info.acSn));
    return serial.empty() ? name : name + " [" + serial + "]";
}

std::vector<tSdkCameraDevInfo> devices()
{
    auto& a = sdk();
    if (!a.ready.load()) return {};
    std::lock_guard<std::mutex> lock(a.enumMutex);
    std::vector<tSdkCameraDevInfo> found(256);
    int count = static_cast<int>(found.size());
    const int rc = a.CameraEnumerateDevice(found.data(), &count);
    if (rc) {
        char msg[160];
        std::snprintf(msg, sizeof(msg), "[MindVision] enumeration failed, SDK status=%d", rc);
        coreLog(msg);
        return {};
    }
    found.resize(static_cast<size_t>(std::clamp(count, 0, 256)));
    return found;
}

void logSdk(const char* operation, int status)
{
    char msg[256];
    std::snprintf(msg, sizeof(msg), "[MindVision] %s failed, SDK status=%d", operation, status);
    coreLog(msg);
}

int edgeType(int value)
{
    switch (value) {
    case CAM_TRIG_NEG_EDGE: return EXT_TRIG_TRAILING_EDGE;
    case CAM_TRIG_LOW_LEVEL: return EXT_TRIG_LOW_LEVEL;
    case CAM_TRIG_HIGH_LEVEL: return EXT_TRIG_HIGH_LEVEL;
    default: return EXT_TRIG_LEADING_EDGE;
    }
}

bool isName(const char* value, const char* expected)
{
    return value && std::strcmp(value, expected) == 0;
}

} // namespace

struct CameraMind::Impl {
    CameraConfig cfg;
    RawSink sink;
    mutable std::mutex control;
    std::mutex sinkMutex;
    std::mutex callbackMutex;
    CameraHandle handle = -1;
    tSdkCameraCapbility caps{};
    std::vector<BYTE> output;
    std::atomic<bool> running{false};
    std::atomic<uint64_t> delivered{0};
    std::string error;
    bool configured = false;

    bool check(const char* what, int rc)
    {
        if (!rc) return true;
        logSdk(what, rc);
        error = std::string(what) + " failed (SDK=" + std::to_string(rc) + ")";
        return false;
    }

    bool gainRange(double& lo, double& hi) const
    {
        auto& a = sdk();
        float fLo = 0, fHi = 0, step = 0;
        if (a.CameraGetAnalogGainXRange && !a.CameraGetAnalogGainXRange(handle, &fLo, &fHi, &step) && fLo > 0 && fHi >= fLo) {
            lo = fLo; hi = fHi; return true;
        }
        const auto& desc = caps.sExposeDesc;
        if (desc.fAnalogGainStep <= 0) return false;
        lo = desc.uiAnalogGainMin * desc.fAnalogGainStep;
        hi = desc.uiAnalogGainMax * desc.fAnalogGainStep;
        return lo > 0 && hi >= lo;
    }

    bool configure()
    {
        auto& a = sdk();
        error.clear();
        bool ok = true;
        const int mode = !cfg.triggerEnabled ? CONTINUATION : cfg.softwareTrigger ? SOFT_TRIGGER : EXTERNAL_TRIGGER;
        ok &= check("CameraSetTriggerMode", a.CameraSetTriggerMode(handle, mode));
        if (cfg.triggerEnabled && a.CameraSetTriggerCount)
            ok &= check("CameraSetTriggerCount", a.CameraSetTriggerCount(handle, std::max(1, cfg.framesPerTrigger)));
        else if (cfg.triggerEnabled) ok &= check("CameraSetTriggerCount unavailable", -1);
        if (mode == SOFT_TRIGGER && !a.CameraSoftTrigger) ok &= check("CameraSoftTrigger unavailable", -1);
        if (mode == EXTERNAL_TRIGGER) {
            if (cfg.triggerLine < 0 || (caps.iInputIoCounts > 0 && cfg.triggerLine >= caps.iInputIoCounts)) {
                ok &= check("trigger input line out of range", -1);
            } else if (a.CameraSetInPutIOMode && a.CameraGetInPutIOModeCapbility) {
                UINT mask = 0;
                const int rc = a.CameraGetInPutIOModeCapbility(handle, cfg.triggerLine, &mask);
                if (!rc && (mask & (1u << IOMODE_TRIG_INPUT)))
                    ok &= check("CameraSetInPutIOMode", a.CameraSetInPutIOMode(handle, cfg.triggerLine, IOMODE_TRIG_INPUT));
                else if (!rc)
                    ok &= check("trigger input mode unsupported", -1);
                else if (rc != CAMERA_STATUS_NOT_SUPPORTED || cfg.triggerLine != 0)
                    ok &= check("trigger input mode unsupported", rc);
                // Older cameras expose a fixed Line0 and return NOT_SUPPORTED for GPIO mode queries.
            } else if (cfg.triggerLine != 0) ok &= check("programmable trigger input unavailable", -1);
            if (a.CameraSetExtTrigSignalType)
                ok &= check("CameraSetExtTrigSignalType", a.CameraSetExtTrigSignalType(handle, edgeType(cfg.triggerInputType)));
            else ok &= check("external trigger edge API unavailable", -1);
        }
        if (!a.CameraSetAeState) ok &= check("CameraSetAeState unavailable", -1);
        else ok &= check("CameraSetAeState", a.CameraSetAeState(handle, cfg.autoExposure ? TRUE : FALSE));
        if (!cfg.autoExposure) {
            double value = cfg.exposureUs, lo = 0, hi = 0, step = 0;
            if (!std::isfinite(value) || value <= 0) ok &= check("invalid exposure", -1);
            else {
                if (a.CameraGetExposureTimeRange && !a.CameraGetExposureTimeRange(handle, &lo, &hi, &step) && hi >= lo)
                    value = std::clamp(value, lo, hi);
                if (a.CameraSetExposureTime) ok &= check("CameraSetExposureTime", a.CameraSetExposureTime(handle, value));
                else ok &= check("CameraSetExposureTime unavailable", -1);
            }
        }
        double lo = 0, hi = 0;
        const double linear = std::pow(10.0, static_cast<double>(cfg.analogGain) / 20.0);
        if (!std::isfinite(linear) || !gainRange(lo, hi)) ok &= check("gain range unavailable", -1);
        else {
            const double value = std::clamp(linear, lo, hi);
            if (a.CameraSetAnalogGainX && !a.CameraSetAnalogGainX(handle, static_cast<float>(value))) {}
            else if (a.CameraSetAnalogGain && caps.sExposeDesc.fAnalogGainStep > 0) {
                const int raw = std::clamp(static_cast<int>(std::lround(value / caps.sExposeDesc.fAnalogGainStep)),
                    static_cast<int>(caps.sExposeDesc.uiAnalogGainMin), static_cast<int>(caps.sExposeDesc.uiAnalogGainMax));
                ok &= check("CameraSetAnalogGain", a.CameraSetAnalogGain(handle, raw));
            } else ok &= check("analog gain setter unavailable", -1);
        }
        if (!caps.sIspCapacity.bMonoSensor && a.CameraSetWbMode) {
            check("CameraSetWbMode", a.CameraSetWbMode(handle, cfg.awbOperation == CAM_AWB_CONTINUOUS));
            if (cfg.awbOperation == CAM_AWB_ONCE && a.CameraSetOnceWB) check("CameraSetOnceWB", a.CameraSetOnceWB(handle));
        }
        if (mode == CONTINUATION && a.CameraSetFrameRate && std::isfinite(cfg.frameRate))
            check("CameraSetFrameRate (optional)", a.CameraSetFrameRate(handle,
                static_cast<int>(std::clamp(cfg.frameRate, 1.0, 1000000.0))));
        configured = ok;
        return ok;
    }

    static void WINAPI onFrame(CameraHandle camera, BYTE* raw, tSdkFrameHead* input, PVOID context)
    {
        auto* self = static_cast<Impl*>(context);
        if (!self || !raw || !input || !self->running.load()) return;
        std::lock_guard<std::mutex> callback(self->callbackMutex);
        if (!self->running.load()) return;
        const uint64_t host = nowNs();
        try {
            tSdkFrameHead head = *input;
            const int widthInt = std::max(head.iWidth, head.iWidthZoomSw);
            const int heightInt = std::max(head.iHeight, head.iHeightZoomSw);
            if (widthInt <= 0 || heightInt <= 0) return;
            const size_t width = static_cast<size_t>(widthInt), height = static_cast<size_t>(heightInt);
            if (width > std::numeric_limits<size_t>::max() / height / 4) return;
            self->output.resize(width * height * 4);
            auto& a = sdk();
            const int rc = a.CameraImageProcess(camera, raw, self->output.data(), &head);
            if (rc) { logSdk("CameraImageProcess", rc); return; }
            const bool mono = head.uiMediaType == CAMERA_MEDIA_TYPE_MONO8;
            if (!mono && head.uiMediaType != CAMERA_MEDIA_TYPE_BGR8 && head.uiMediaType != CAMERA_MEDIA_TYPE_RGB8) {
                logSdk("unsupported ISP pixel format", static_cast<int>(head.uiMediaType)); return;
            }
            const size_t channels = mono ? 1 : 3;
            if (head.iWidth <= 0 || head.iHeight <= 0 || static_cast<size_t>(head.iWidth) * head.iHeight * channels > self->output.size()) return;
            cv::Mat src(head.iHeight, head.iWidth, mono ? CV_8UC1 : CV_8UC3, self->output.data());
            cv::Mat image;
            if (head.uiMediaType == CAMERA_MEDIA_TYPE_RGB8) cv::cvtColor(src, image, cv::COLOR_RGB2BGR);
            else image = src.clone();
            RawSink sink;
            { std::lock_guard<std::mutex> lock(self->sinkMutex); sink = self->sink; }
            if (!sink) return;
            RawFrame frame;
            frame.hostNs = host;
            frame.sdkFrameNum = 0; // This SDK callback has no per-frame identifier.
            frame.image = std::make_shared<ImageBuffer>(std::move(image));
            sink(std::move(frame));
            self->delivered.fetch_add(1, std::memory_order_relaxed);
        } catch (...) { coreLog("[MindVision] frame callback conversion failed"); }
    }
};

CameraMind::CameraMind() : p_(std::make_unique<Impl>()) {}
CameraMind::~CameraMind() { close(); }
bool CameraMind::probeSdk() { return sdk().ready.load(); }
bool CameraMind::isSdkLoaded() { return sdk().ready.load(); }
const CameraConfig& CameraMind::config() const { return p_->cfg; }
const std::string& CameraMind::lastError() const { return p_->error; }
bool CameraMind::isRunning() const { return p_->running.load(); }
uint64_t CameraMind::deliveredFrames() const { return p_->delivered.load(); }
void CameraMind::setSink(RawSink sink) { std::lock_guard<std::mutex> lock(p_->sinkMutex); p_->sink = std::move(sink); }

int CameraMind::listCameras(std::vector<std::string>& out)
{
    out.clear();
    for (const auto& item : devices()) out.push_back(deviceName(item));
    return static_cast<int>(out.size());
}

int CameraMind::open(const std::string& name)
{
    close();
    std::lock_guard<std::mutex> lock(p_->control);
    if (!sdk().ready.load()) { p_->error = "MVCAMSDK_X64.dll unavailable beside exe"; return -1; }
    auto found = devices();
    tSdkCameraDevInfo* selected = nullptr;
    int matches = 0;
    for (auto& item : found) {
        const std::string sn = narrow(item.acSn, sizeof(item.acSn));
        const std::string friendly = narrow(item.acFriendlyName, sizeof(item.acFriendlyName));
        if (name.empty() || name == deviceName(item) || name == sn || name == friendly) { selected = &item; ++matches; }
    }
    if (!selected || matches != 1) {
        p_->error = matches ? "ambiguous device name; select device [serial]" : "selected MindVision camera not found";
        coreLog(("[MindVision] " + p_->error).c_str());
        return -1;
    }
    CameraHandle handle = -1;
    const int rc = sdk().CameraInit(selected, PARAM_MODE_BY_SN, -1, &handle);
    if (!p_->check("CameraInit", rc)) return rc;
    p_->handle = handle;
    if (!p_->check("CameraGetCapability", sdk().CameraGetCapability(handle, &p_->caps))) {
        sdk().CameraUnInit(handle); p_->handle = -1; return -1;
    }
    const UINT output = p_->caps.sIspCapacity.bMonoSensor ? CAMERA_MEDIA_TYPE_MONO8 : CAMERA_MEDIA_TYPE_BGR8;
    int formatRc = sdk().CameraSetIspOutFormat(handle, output);
    if (formatRc && output == CAMERA_MEDIA_TYPE_BGR8)
        formatRc = sdk().CameraSetIspOutFormat(handle, CAMERA_MEDIA_TYPE_RGB8);
    if (!p_->check("CameraSetIspOutFormat", formatRc) ||
        !p_->check("CameraSetCallbackFunction", sdk().CameraSetCallbackFunction(handle, &Impl::onFrame, p_.get(), nullptr))) {
        sdk().CameraUnInit(handle); p_->handle = -1; return -1;
    }
    if (sdk().CameraGetImageResolution) {
        tSdkImageResolution resolution{};
        if (!sdk().CameraGetImageResolution(handle, &resolution)) {
            p_->cfg.width = resolution.iWidth; p_->cfg.height = resolution.iHeight;
        }
    }
    p_->configured = false; // Readback policy runs before applyConfig writes controls.
    p_->error.clear();
    coreLog(("[MindVision] opened " + deviceName(*selected)).c_str());
    return 0;
}

void CameraMind::close()
{
    std::lock_guard<std::mutex> lock(p_->control);
    p_->running.store(false);
    if (p_->handle < 0) return;
    auto& a = sdk();
    p_->check("CameraPause on close", a.CameraPause(p_->handle));
    // CameraUnInit joins the SDK capture thread and clears its registered callback.
    p_->check("CameraUnInit", a.CameraUnInit(p_->handle));
    p_->handle = -1;
    p_->configured = false;
}

bool CameraMind::start()
{
    std::lock_guard<std::mutex> lock(p_->control);
    if (p_->handle < 0) return false;
    if (p_->running.load()) return true;
    if (!p_->configured && !p_->configure()) return false;
    p_->running.store(true);
    if (!p_->check("CameraPlay", sdk().CameraPlay(p_->handle))) { p_->running.store(false); return false; }
    return true;
}

void CameraMind::stop()
{
    std::lock_guard<std::mutex> lock(p_->control);
    p_->running.store(false);
    if (p_->handle >= 0) p_->check("CameraPause", sdk().CameraPause(p_->handle));
}

void CameraMind::applyConfig(const CameraConfig& cfg)
{
    std::lock_guard<std::mutex> lock(p_->control);
    const bool resume = p_->running.exchange(false);
    if (resume && !p_->check("CameraPause for config", sdk().CameraPause(p_->handle))) return;
    p_->cfg = cfg;
    if (p_->handle < 0 || !p_->configure() || !resume) return;
    p_->running.store(true);
    if (!p_->check("CameraPlay after config", sdk().CameraPlay(p_->handle))) p_->running.store(false);
}

void CameraMind::softTrigger()
{
    std::lock_guard<std::mutex> lock(p_->control);
    if (p_->running.load() && p_->cfg.triggerEnabled && p_->cfg.softwareTrigger && sdk().CameraSoftTrigger)
        p_->check("CameraSoftTrigger", sdk().CameraSoftTrigger(p_->handle));
}

bool CameraMind::getFloatProp(const char* name, FloatProp& out) const
{
    std::lock_guard<std::mutex> lock(p_->control);
    if (p_->handle < 0) return false;
    auto& a = sdk(); out = FloatProp{};
    if (isName(name, "ExposureTime")) {
        if (!a.CameraGetExposureTime || a.CameraGetExposureTime(p_->handle, &out.cur)) return false;
        if (a.CameraGetExposureTimeRange && !a.CameraGetExposureTimeRange(p_->handle, &out.min, &out.max, &out.step))
            out.hasRange = out.max >= out.min;
        return true;
    }
    if (isName(name, "Gain")) {
        float value = 0;
        if (!a.CameraGetAnalogGainX || a.CameraGetAnalogGainX(p_->handle, &value)) {
            int raw = 0;
            if (!a.CameraGetAnalogGain || a.CameraGetAnalogGain(p_->handle, &raw) || p_->caps.sExposeDesc.fAnalogGainStep <= 0) return false;
            value = raw * p_->caps.sExposeDesc.fAnalogGainStep;
        }
        if (value <= 0 || !std::isfinite(value)) return false;
        out.cur = 20.0 * std::log10(value);
        double lo = 0, hi = 0;
        if (p_->gainRange(lo, hi)) { out.min = 20.0 * std::log10(lo); out.max = 20.0 * std::log10(hi); out.hasRange = true; }
        return true;
    }
    if (isName(name, "AcquisitionFrameRate") && a.CameraGetFrameRate) {
        int rate = 0; if (a.CameraGetFrameRate(p_->handle, &rate) || rate <= 0) return false;
        out.cur = rate; return true;
    }
    return false;
}

bool CameraMind::getEnumProp(const char* name, EnumProp& out) const
{
    std::lock_guard<std::mutex> lock(p_->control);
    if (p_->handle < 0) return false;
    auto& a = sdk(); out = EnumProp{};
    if (isName(name, "PixelFormat")) {
        if (!a.CameraGetMediaType || a.CameraGetMediaType(p_->handle, &out.cur)) return false;
        if (!p_->caps.pMediaTypeDesc || p_->caps.iMediaTypdeDesc <= 0) return false;
        // This is the camera's actual raw format. ISP output BGR8 is a separate setting.
        for (int i = 0; i < p_->caps.iMediaTypdeDesc; ++i) {
            const auto& format = p_->caps.pMediaTypeDesc[i];
            out.items.emplace_back(i, narrow(format.acDescription, sizeof(format.acDescription)));
#if YJ_MIND_ENUM_WRITE
            out.settable.push_back(i);
#endif
        }
#if YJ_MIND_ENUM_WRITE
        // Runtime pauses acquisition before calling setEnumProp.
        out.writable = a.CameraSetMediaType != nullptr && out.items.size() > 1;
#endif
        return true;
    }
    if (isName(name, "TriggerMode")) {
        int mode = 0; if (!a.CameraGetTriggerMode || a.CameraGetTriggerMode(p_->handle, &mode)) return false;
        out.cur = mode == CONTINUATION ? 0 : 1; out.items = {{0, "Off"}, {1, "On"}}; return true;
    }
    if (isName(name, "TriggerSource")) {
        int mode = 0; if (!a.CameraGetTriggerMode || a.CameraGetTriggerMode(p_->handle, &mode)) return false;
        out.items.emplace_back(-1, "Software");
        out.cur = mode == SOFT_TRIGGER ? -1 : p_->cfg.triggerLine;
        for (int i = 0; i < std::max(1, p_->caps.iInputIoCounts); ++i) out.items.emplace_back(i, "Line" + std::to_string(i));
        return true;
    }
    if (isName(name, "TriggerActivation")) {
        int signal = 0; if (!a.CameraGetExtTrigSignalType || a.CameraGetExtTrigSignalType(p_->handle, &signal)) return false;
        out.cur = signal == EXT_TRIG_TRAILING_EDGE ? CAM_TRIG_NEG_EDGE : signal == EXT_TRIG_LOW_LEVEL ? CAM_TRIG_LOW_LEVEL :
                  signal == EXT_TRIG_HIGH_LEVEL ? CAM_TRIG_HIGH_LEVEL : CAM_TRIG_POS_EDGE;
        out.items = {{CAM_TRIG_POS_EDGE,"RisingEdge"},{CAM_TRIG_NEG_EDGE,"FallingEdge"}};
        UINT mask = 0;
        if (a.CameraGetExtTrigCapability && !a.CameraGetExtTrigCapability(p_->handle, &mask) && (mask & EXT_TRIG_MASK_LEVEL_MODE)) {
            out.items.emplace_back(CAM_TRIG_LOW_LEVEL,"LevelLow"); out.items.emplace_back(CAM_TRIG_HIGH_LEVEL,"LevelHigh");
        }
        return true;
    }
    if (isName(name, "ExposureAuto") || isName(name, "BalanceWhiteAuto")) {
        BOOL value = FALSE;
        if (isName(name,"ExposureAuto")) { if (!a.CameraGetAeState || a.CameraGetAeState(p_->handle,&value)) return false; }
        else if (!a.CameraGetWbMode || a.CameraGetWbMode(p_->handle,&value)) return false;
        out.cur = value ? 2 : 0; out.items = {{0,"Off"},{2,"Continuous"}}; return true;
    }
    return false;
}

#if YJ_MIND_ENUM_WRITE
bool CameraMind::setEnumProp(const char* name, int value)
{
    std::lock_guard<std::mutex> lock(p_->control);
    if (!isName(name,"PixelFormat") || p_->handle < 0 || p_->running.load() || !sdk().CameraSetMediaType ||
        value < 0 || value >= p_->caps.iMediaTypdeDesc) return false;
    return p_->check("CameraSetMediaType", sdk().CameraSetMediaType(p_->handle,value));
}
#endif

bool CameraMind::getBoolProp(const char* name, bool& out) const
{
    std::lock_guard<std::mutex> lock(p_->control);
    if (p_->handle < 0 || !isName(name,"TriggerMode")) return false;
    int mode = 0; if (!sdk().CameraGetTriggerMode || sdk().CameraGetTriggerMode(p_->handle,&mode)) return false;
    out = mode != CONTINUATION; return true;
}

bool CameraMind::setUserDefinedName(const std::string& name)
{
    std::lock_guard<std::mutex> lock(p_->control);
    if (p_->handle < 0 || !sdk().CameraSetFriendlyName || name.empty()) return false;
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()), nullptr, 0);
    if (!count) return false;
    std::wstring wide(count, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()), &wide[0], count);
    char local[32]{}; BOOL substituted = FALSE;
    const int bytes = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, wide.data(), count, local, 31, nullptr, &substituted);
    return bytes > 0 && !substituted && p_->check("CameraSetFriendlyName", sdk().CameraSetFriendlyName(p_->handle, local));
}

} // namespace yj

#else
namespace yj {
struct CameraMind::Impl { CameraConfig cfg; std::string error = "MindVision SDK headers unavailable at build time"; };
CameraMind::CameraMind() : p_(std::make_unique<Impl>()) {}
CameraMind::~CameraMind() = default;
bool CameraMind::probeSdk() { return false; }
bool CameraMind::isSdkLoaded() { return false; }
const CameraConfig& CameraMind::config() const { return p_->cfg; }
const std::string& CameraMind::lastError() const { return p_->error; }
int CameraMind::listCameras(std::vector<std::string>& out) { out.clear(); return 0; }
int CameraMind::open(const std::string&) { return -1; }
void CameraMind::close() {}
void CameraMind::setSink(RawSink) {}
bool CameraMind::start() { return false; }
void CameraMind::stop() {}
bool CameraMind::isRunning() const { return false; }
void CameraMind::softTrigger() {}
void CameraMind::applyConfig(const CameraConfig& cfg) { p_->cfg = cfg; }
uint64_t CameraMind::deliveredFrames() const { return 0; }
bool CameraMind::setUserDefinedName(const std::string&) { return false; }
bool CameraMind::getFloatProp(const char*, FloatProp&) const { return false; }
bool CameraMind::getEnumProp(const char*, EnumProp&) const { return false; }
bool CameraMind::getBoolProp(const char*, bool&) const { return false; }
#if YJ_MIND_ENUM_WRITE
bool CameraMind::setEnumProp(const char*, int) { return false; }
#endif
} // namespace yj
#endif
