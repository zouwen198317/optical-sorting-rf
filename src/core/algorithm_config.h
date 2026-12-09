#pragma once

#include <string>
#include <vector>

#include "core/rules/inspection_rules.h"

namespace yj {

// 一台相机的算法配置。
//
// ★ 每台相机各自一套 —— 相机 1 可能跑裂纹模型、相机 3 跑尺寸模型，
//   各自有自己的模型、阈值、类别过滤表和 ROI。相机数 1~10 可变，
//   配几台就有几套，互不影响。
struct AlgorithmConfig {
    bool        enabled   = true;
    // 本工程（RF 专用）只有这一种算法。字段保留是为了配置格式一致。
    std::string algorithm = "RF-DETR";
    std::string modelPath;                // 每个相机可以指向不同模型
    // ⚠ 本工程**不参与分派**：只有 RF 一条路（它只跑 GPU）。
    //   界面上那个「推理方式」下拉已移除，字段只为配置兼容保留。
    int         backend   = 1;
    int         inputSize = 640;

    // ★★ **实际出图尺寸**（现场在算法页填）—— 0 = 没填。
    //
    //   用户 2026-09-15：「**肯定是按实际尺寸图像预热吧**，但有个问题，
    //   **你怎么知道实际尺寸的多少**，所以，**在算法那里得用户填入实际图像尺寸**」。
    //
    //   它是**预热**用的（见 `CameraPipeline::warmUpDetector`）：
    //   拿一张和产线画面同尺寸的黑图先空跑几遍，把 CUDA 上下文 / cuDNN 按形状选核 /
    //   显存分配 这些一次性的钱在**准备阶段**付掉，不留给第一颗料。
    //   ⚠ 尺寸不填（0）也能跑 —— 预热会用相机配置里的尺寸兜底，
    //     日志里会写明"预热用的是哪个尺寸"，填错了看得出来。
    //   ⚠⚠ **本工程只有 RF 一个后端** —— 预热没做，冷启那几秒没人兜，
    //      产线第一颗料正好撞上就是卡顿/丢帧。
    int         frameW    = 0;
    int         frameH    = 0;

    // ★ 「卸载模型」的意图位。
    //
    //   原来卸载的做法是**把 backend 改成 0** —— 于是"卸载"把用户的配置改掉了：
    //   之后再点「加载模型」也只会得到内置检测（因为 backend 已经不是 GPU 那条路了）。
    //   这是文档里记的 G8。现在卸载只置这个位，**不动用户的 backend**，
    //   加载时清掉它 —— 卸载/加载可以来回切。
    bool        modelUnloaded = false;

    // 后处理阈值。必须真正传进后处理 ——
    // 参考工程在这里踩过坑：界面能改能存，后处理读的却是源码里的 static 常量 0.4/0.25。
    float       confThreshold = 0.40f;
    float       nmsThreshold  = 0.45f;
    int         maxDetections = 128;

    // 判定规则（类型与语义见 core/rules/inspection_rules.h）
    std::vector<ClassFilterRule> classRules;
    std::vector<RoiRule>         rois;

    // ---- ★ ROI 底图（摆 ROI 用的那张静态图）----
    //
    // 用户 2026-09-12：「可以保存，加载的时候，图像也可以一起加载，
    //   记住 roi 和图像坐标系对应」（照参考工程编程页的做法）。
    //
    // ROI 存的就是**底图的像素坐标**，所以图必须跟着配置一起走 ——
    // 否则换台机器、或过几天再打开，ROI 就对不上任何东西了。
    // 底图本身以 PNG 存在配置文件**旁边**（见 Runtime::saveAlgorithmBaseImages）。
    std::string baseImageRef;   // 相对配置文件的文件名，如 "roi_base_cam1.png"；空 = 没有底图
    // ★ 这套 ROI 是**按哪个尺寸**画的。
    //   ★★ 这一条是**参考工程都没有做**的：它只存图不存尺寸，
    //      底图被换掉（换分辨率）之后 ROI 会**静默错位**，不报任何错。
    //      这里记下来，加载/运行时对不上就明确报警。
    int baseImageW = 0;
    int baseImageH = 0;
};

// 建一套默认配置（给新加的相机用）
inline AlgorithmConfig makeDefaultAlgorithm(int cameraIndex)
{
    AlgorithmConfig a;

    // ★★ **不设默认模型路径**（用户 2026-09-15 定）：
    //    「所有模型，都没有所谓的默认路径，**都是要设置的时候才设置**」。
    //
    //    这里原来抄的是 yj 那条测试机上的 YOLO 路径
    //    （`models/example/best.trt`）——
    //    本工程**根本不存在那个模型**（RF 的是 RF-DETR），
    //    换机器、换型号也一定不对，而界面上又"看着有值"，没人会想到要去改它。
    //    留空 = 如实表达"还没配"。
    //
    //    ⚠ 空路径的后果（是**有意的**，不是漏配）：
    //      · 到算法设置页点「浏览…」选**模型文件夹**（里面要有
    //        best.trt + predefined_classes.txt），再点「加载模型」
    //      · 在配好之前，这一路跑的是**内置桩**（桩会造演示目标 —— 别当真数据看）
    //      ⚠⚠ **已知的不符实**（2026-09-15 核过代码，**还没修**）：
    //        回退到桩之后 `recordDetectorResult` 仍按"载到了"处理，于是模型那格
    //        显示的是「**模型已加载** · CPU（…已改用内置检测）」——
    //        看着像加载成功，实际跑的是桩。`准备`也会算它"模型就绪"。
    //        → 要修就是"回退到桩不算模型就绪"，**已记进待办，本次不动**。
    //
    //    ⚠ **存过盘的老配置不受影响**：`modelPath` 是从 products/<产品>/algorithm.xml
    //      读回来的（`runtime.cpp` 的 `ini::getStr(..., "modelpath", a.modelPath)`），
    //      这里的默认值只在"没有这一项"时才用得上。
    a.modelPath.clear();
    a.backend   = 1;   // 1 = TensorRT（.trt 引擎只能走 TRT；开发机没显卡时会自动回退到桩）

    a.classRules = {
        {0, "luosi",    true, 0.40f, 1.0f, 0.0f, 1e9f, 0.0f, 1e9f, 0.0f, 1e15f, false, 1.0f, 1.0f},
        {1, "jipian_1", true, 0.40f, 1.0f, 0.0f, 1e9f, 0.0f, 1e9f, 0.0f, 1e15f, false, 1.0f, 1.0f},
        {2, "jipian_2", true, 0.40f, 1.0f, 0.0f, 1e9f, 0.0f, 1e9f, 0.0f, 1e15f, false, 1.0f, 1.0f},
    };

    // ROI 默认开在画面中心一块（640x480 的中间 320x240）。
    // 现场真正的 ROI 由用户在算法设置页里按型号画。
    RoiRule r;
    r.ruleId  = "roi-1";
    r.name    = "ROI-1 中心区";
    r.region  = Rect{160, 120, 320, 240};
    r.enabled = true;
    r.ngClasses.push_back(makeClassRef(0, "luosi"));
    r.okClasses.push_back(makeClassRef(1, "jipian_1"));
    r.okClasses.push_back(makeClassRef(2, "jipian_2"));
    a.rois.push_back(r);

    (void)cameraIndex;
    return a;
}

} // namespace yj
