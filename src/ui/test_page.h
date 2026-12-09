#pragma once

// 「测试」页 —— **不接相机、不接板卡、不接流水线**，单独把算法跑起来。
//
// ★ 为什么要有这一页（用户 2026-09-15）：
//     「**其实之前的可以不用改，如果没有相机，可以打开测试栏，单独测试**」
//     「**我本机也有显卡和模型，难道就不能在本机测了吗**」
//     「不然，**我不可能直接放到测试机器**」
//
//   原来要验一个模型，只能：把 exe 推到测试机 → 那台机器有相机有板卡 → 开机点开始。
//   这一页把这条链整个绕开：**自己 new 一份检测器**，喂一张图片，走完整判定链，
//   把框和 NG/OK 画出来。于是"这个模型能不能载上""这套 ROI/类别规则配得对不对"
//   在本机、没相机的情况下就能回答。
//
// ⚠ 这一页**刻意不碰**任何现有代码：`CameraPipeline` / `Runtime` 的相机路径 /
//   算法页 / 统计链路 一行都没改。它只**调用**现成的东西：
//     makeDetector / IDetector::infer / filterDets / evaluateFrame /
//     reasonText / drawJudgedOverlay / TextureSlot / filedlg
//
// ⚠ 代价（说清楚）：这一份检测器是**独立一份** → 显存里会多一份 TensorRT 引擎。
//   所以**按需载**（点了「加载模型」才建），并给了「释放」按钮。

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <opencv2/core.hpp>

#include "app/page.h"
#include "app/texture.h"
#include "core/frame.h"
#include "core/infer/detector.h"

namespace yj {

class TestPage : public Page {
public:
    TestPage() = default;
    ~TestPage() override;

    const char* title() const override { return "测试"; }
    const char* id() const override { return "test"; }

    void draw() override;

private:
    // ---- 界面分区 ----
    void drawModelRow();
    void drawImageRow();
    void drawRunRow();
    void drawCanvas();

    // ---- 动作 ----
    void startLoadModel();      // 挂一次异步载入（TRT 载一次几秒，绝不占界面线程）
    void pollLoadModel();       // 每帧收一次结果
    void releaseModel();        // 释放这份检测器（把显存还回去）
    void runTest();             // 跑完整判定链：infer → filterDets → evaluateFrame

    // 这一页判定用的那份配置：**当前选中相机**的规则/ROI/阈值（只读）。
    // ★ 那份配置读的是 products/<产品>/algorithm.xml，**跟相机开没开无关** ——
    //   所以没有相机照样拿得到，而且判定结果跟产线一致。
    const AlgorithmConfig& judgeConfig() const;

    // ---- 模型（自己 new 的那一份）----
    std::unique_ptr<IDetector> det_;
    std::string  modelDir_;            // 选的模型文件夹（存盘，下次打开还在）
    std::string  modelMsg_;            // 一行状态：载上了 / 为什么没载上
    bool         modelOk_ = false;     // 真引擎（不是"内置演示"）

    // 异步载入：工作线程写 pending_ / pendingErr_，draw() 里 join 之后才读
    std::thread                loadTh_;
    std::unique_ptr<IDetector> pending_;
    std::string                pendingErr_;
    std::atomic<bool>          loading_{false};

    // ---- 图像 ----
    std::string imgPath_;
    cv::Mat     img_;
    TextureSlot tex_;

    // ---- 判定结果 ----
    JudgedFrame result_;
    bool        hasResult_ = false;
    std::string testMsg_;              // 测试那一行状态（含失败原因）
    uint64_t    seq_ = 0;              // 自己做帧号（给叠加层配对用）
};

} // namespace yj
