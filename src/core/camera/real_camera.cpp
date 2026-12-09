// 真实相机工厂：按厂商造对应的后端。
//
// 目前支持海康、度申和迈德微视，均使用 SDK 回调。
// 两家的 SDK 都是**回调推帧**，与合成相机走同一条 sink 通路，
// 所以流水线/算法/显示完全感知不到自己接的是真相机还是台架。

#include <cstdio>

#include "core/camera/cam_ds.h"
#include "core/camera/cam_haik.h"
#include "core/camera/cam_mind.h"
#include "core/camera/camera.h"

namespace yj {

bool anyRealCameraSdkLoaded()
{
    return CameraHaik::isSdkLoaded() || CameraDs::isSdkLoaded() || CameraMind::isSdkLoaded();
}

// 已接入的厂商名（界面下拉用同一份，别两处各写一遍）
const char* const* supportedVendors(int* count)
{
    static const char* kVendors[] = {"海康", "度申", "迈德微视"};
    if (count)
        *count = 3;
    return kVendors;
}

std::unique_ptr<ICamera> makeVendorCamera(const CameraConfig& cfg, std::string* error)
{
    std::unique_ptr<ICamera> cam;

    if (cfg.vendor == "迈德微视")
    {
        auto mind = std::make_unique<CameraMind>();
        mind->applyConfig(cfg);
        const int rc = mind->open(cfg.serial);
        if (rc != 0)
        {
            if (error) *error = "迈德微视相机打开失败（" + cfg.serial + "）: " + mind->lastError();
            return nullptr;
        }
        cam = std::move(mind);
    }
    else if (cfg.vendor == "度申")
    {
        auto ds = std::make_unique<CameraDs>();
        ds->applyConfig(cfg);
        const int rc = ds->open(cfg.serial);
        if (rc != 0)
        {
            if (error)
                *error = "度申相机打开失败（serial=" + cfg.serial +
                         "），检查 DVPCamera64.dll 与相机连接";
            return nullptr;
        }
        cam = std::move(ds);
    }
    else
    {
        // 默认走海康
        auto hk = std::make_unique<CameraHaik>();
        hk->applyConfig(cfg);
        const int rc = hk->open(cfg.serial);
        if (rc != 0)
        {
            if (error)
                *error = "海康相机打开失败（serial=" + cfg.serial +
                         "），检查 MvCameraControl.dll 与相机连接";
            return nullptr;
        }
        cam = std::move(hk);
    }

    cam->applyConfig(cfg);
    if (cfg.vendor == "迈德微视" && !cam->start())
    {
        if (error) *error = "迈德微视相机采集参数配置或启动失败，请检查 ui_perf.log 中的 SDK 错误";
        return nullptr;
    }
    return cam;
}

} // namespace yj
