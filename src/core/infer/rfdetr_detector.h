#pragma once

// RF-DETR 检测器：用移植过来的 RFDetrInferenceEngine 实现 core/infer/detector.h 的 IDetector。
//
// 用户 2026-09-15：「算法设置部分，我要增加 rf 算法，但用**打勾**来做……切记
//   **两个算法不能互相干扰，要完全独立两个不同的类**」。
//
// ★★ 与 YOLO 那条路（trt_detector.cpp）**完全对称、互不引用**：
//      · 两个后端各自一个 .cpp、各自一个工厂钩子、各自的引擎头
//      · 两个引擎头**绝不进同一个翻译单元** → 连"同名类型撞车"的机会都没有
//        （RF 那边还可能有个全局 `DetectionBox`，所以这条纪律是硬的）
//      · 判定/过滤/ROI 在 core/rules/，两边**共用**，这里一行都不用碰
//
// ★ 编译归属同 trt_detector.h（见那边的长篇说明，很关键）：
//   本文件与 rfdetr_detector.cpp / rfdetr/rfdetr_inference_engine.cpp
//   编进 **imgui_yj 可执行文件**，不编进 yj_core —— 否则测试 exe 启动要找 nvinfer.dll。
//   钩子由 rfdetr_detector.cpp 在静态初始化时填，yj_core 里的 makeDetector 只看指针是不是空的。
//
// ★ 这个头**不许 include CUDA/TensorRT/OpenCV 的头** —— stub_detector.cpp（在 yj_core 里）
//   要 include 它，编 yj_core 的机器上可能根本没有 TRT。

#include <memory>
#include <string>

#include "core/infer/detector.h"

namespace yj {

// 造一个 RF-DETR 检测器并载入模型（cfg.modelPath）。
// 失败返回 nullptr，并把原因写进 *error —— 调用方据此回退，不抛异常。
std::unique_ptr<IDetector> makeRfDetrDetector(const AlgorithmConfig& cfg, std::string* error);

// 分派钩子。定义在 stub_detector.cpp（yj_core），由 rfdetr_detector.cpp 注册。
// 为 nullptr = 这次构建没编入 RF-DETR（CUDA/TensorRT 路径不在），分派时回退。
extern DetectorFactory g_rfDetrDetectorFactory;

// ★★ **必须由可执行文件的入口调一次**（`WinMain` 里、起 App 之前）。
//
// 为什么不靠"静态初始化自己会跑"：那条路 2026-09-15 实测**不可靠** ——
// `rfdetr_detector.cpp` 里那个注册对象是**内部链接**且**无人引用**，
// Release 的 `/OPT:REF` 会把它连初始化器一起裁掉。现象是：
//   exe 里 RF 的代码都在（二进制串查得到），可运行时工厂是 nullptr，
//   于是**永远回退到桩**，而且只在 stderr 上说一句（GUI 没人接，等于没说）。
// ⚠⚠ **本工程只有 RF 一个后端** —— 一旦这样，整条链路静默变成桩，界面照样绿。
// 显式调一次，谁都不用在链接器行为上赌。
void registerRfDetrDetector();

} // namespace yj
