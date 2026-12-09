#pragma once

#include <map>
#include <string>
#include <vector>

#include "app/page.h"

namespace yj {

// 相机设置页（第 2/3/9 条）。
//
// ★ 采集模式是这一页的重点：**连续与触发两种模式，取图走的是同一条回调**，
//   上层（流水线/算法/显示）感知不到区别。触发又分软触发（软件放行）和
//   硬触发（板卡脉冲，5 路挂同一串脉冲，轮次天然对齐）。
//   设置项的口径对齐参考工程 aoi_platform_imgui 的 src/camera_backend.h。
class CameraPage : public Page {
public:
    const char* title() const override { return "相机设置"; }
    const char* id() const override { return "camera"; }

    void draw() override;
    void onActivated() override;

private:
    void drawList();
    void drawDetail();
    void drawMode();
    void drawExposure();
    void drawTransform();     // 图像变换（旋转 / 镜像）
    void drawSyncAndDrop();
    void addCamera(bool withOutput);

    int  selected_ = 0;
    // 「触发 → 连续」要先确认一下（连续模式只处理最新帧，不能用于生产）
    bool askContinuous_ = false;
    // 每次进页面只逐段记一次（日志用）—— 平时不记，免得每帧刷屏。
    bool traceOnce_ = false;

    // ★ 设备列表缓存。
    //   `listAvailableCameras` 底下是 MV_CC_EnumDevices —— **网络广播枚举**，
    //   一次几十到几百毫秒。这里踩过两次：
    //     1) 第一版在表格里"每行每列"各调一次（4 路×2=每帧 8 次）→ 一进页面就**卡死**；
    //     2) 第二版加了缓存但设了 3 秒过期 → 变成**每隔 3 秒卡一下**（用户："很卡"）。
    //   现在**不做定时刷新**：只在第一次用、或用户点「刷新设备列表」、
    //   或**换厂商**时枚举。这跟用户心里那个模型一致：
    //     "选定了品牌相机 → 刷新 → 出来相机 → 选定相机"。
    // ★ 设备列表**不在本页缓存**，统一走 Runtime::availableCameras() ——
    //   那是**唯一**会真的枚举的入口（开机扫一次 + 用户点刷新），其余只读缓存。
    //   用户 2026-09-12：「其余都不能实时枚举」。本页因此**一次都不枚举**。
    bool inited_   = false;

    // 注入草稿（点「应用注入」才生效，避免拖动时反复重建相机）
};

} // namespace yj
