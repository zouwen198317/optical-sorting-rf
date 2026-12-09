#pragma once

#include <memory>
#include <string>
#include <vector>

#include "core/algorithm_config.h"
#include "core/frame.h"
#include "core/rules/inspection_rules.h"

namespace yj {

// 检测器抽象：只负责「一帧进去，一串原始检测框出来」。
// 过滤（filterDets）与 ROI 判定（evaluateFrame）不在这里，它们是纯逻辑，
// 已经独立在 core/rules/ 下，所有后端共用同一套。
//
// 第二期接真实后端（ONNX Runtime / TensorRT / CUDA）时只实现这个接口，
// 流水线、界面、判定规则一行都不用改。
class IDetector {
public:
    virtual ~IDetector() = default;

    // 载入模型。cfg.modelPath / backend / inputSize 都从这里读。
    virtual bool load(const AlgorithmConfig& cfg, std::string* error) = 0;

    // 推理。成功返回 true，把**原始**检测框（未过滤）写进 out。
    //
    // ★ 失败必须 return false，**不许用"返回空 vector"表示失败**。
    //   空 vector 的语义是"这一帧确实没有目标" —— 那在下游会一路走到
    //   「ROI 内无目标 → 按 noObjectPolicy」，默认就判成 OK。
    //   推理挂了却发 OK，是产线上最不该有的失败模式（假 OK 放走缺陷）。
    //   失败时调用方会把这一帧判成 **NG**（★ 2026-10-19 起：结果只有 OK / NG，
    //   不再有 Invalid —— "算不出来"就是不能算合格），同时报 InferError 报警。
    virtual bool infer(const ImageBuffer& img, const AlgorithmConfig& cfg,
                       std::vector<Detection>& out, std::string* error) = 0;

    // 加速方式（给界面显示的一句话）。**不要写厂商/框架名**——
    // 用户 2026-09-12：「算法不要出现什么 yolo tensorrt 这些东西，不需要」。
    virtual const char* backendName() const = 0;

    // ★ 本模型实际用的类别名。**从模型/类别文件真实读出来的那一份**。
    //
    // 为什么要有它：算法页原来**自己再读一遍类别文件**，而它认的候选文件清单
    // 和检测器认的**不一样**（页面多认 obj.txt/labels.txt，检测器多认 <模型名>.txt）——
    // 于是可能出现"界面显示 3 类、实际跑的是 class_0/1/2"，而且没人提示。
    // 走这个接口之后，界面显示的就是检测器真正在用的那一份。
    //
    // 读不到类别名（比如引擎里没带元数据）时返回空 —— 界面据此提示"类别未知"。
    virtual std::vector<std::string> classNames() const { return {}; }

    // ★★ 这是不是**内置演示（桩）** —— 也就是"**没有真模型在跑**"。
    //
    // 为什么非要有个接口问这件事（2026-09-15 现场踩到）：
    //   用户配好模型、点了「加载模型」，界面是绿徽标「**模型已加载**」，
    //   可运行画面上全是 `defect_crack 0.15` / `defect_blob 0.66` ——
    //   那些名字**他一个都没有**。真因就是**回退到桩之后界面照样报"已加载"**：
    //   桩是个**非空指针**，而 `recordDetectorResult` 只看 `det != nullptr`。
    //   → 于是就变成了"报得跟事实相反"，正是本工程最忌讳的那类失败。
    //
    // ⚠⚠ **RF 这边尤其要命**：本工程**只有 RF 一个后端**，
    //   只要 `best.trt` 序列化版本 / 显卡架构对不上，整条链路会**静默变成桩**，
    //   而界面照样绿的。有这个接口之后，那种情况会显示黄的「内置演示（不是模型）」，
    //   并且**不算模型就绪**。
    //
    // 约定：**真引擎返回 false，桩/降级演示返回 true**。
    // ⚠ 以后再加"降级用"的检测器，**必须重写它**，否则又会报成"模型已加载"。
    virtual bool isBuiltinDemo() const { return false; }
};

// 桩检测器：第一期没有模型时用来跑通「检测 → 过滤 → ROI → 判定 → 统计」整条链。
// 产生的框是确定性的（由帧序决定），所以判定结果可复现，便于测试。
std::unique_ptr<IDetector> makeStubDetector();

// 后端工厂的函数类型（**两个后端共用同一个类型**）。
//
// ★ 为什么要走"钩子"而不是直接调：这些后端会把 TensorRT/CUDA 的导入表带进来，
//   而 yj_core 也被 test_core / test_rules 链接 —— 一旦进 yj_core，测试 exe 启动时
//   就要找 nvinfer.dll，少一个 dll 连启动都起不来。
//   所以后端只编进 imgui_yj 可执行文件，靠静态初始化把工厂指针填到 yj_core 里的这个变量上。
using DetectorFactory = std::unique_ptr<IDetector> (*)(const AlgorithmConfig&, std::string*);

// 按配置造检测器。目前只有桩；第二期在这里按 cfg.backend 分派。
std::unique_ptr<IDetector> makeDetector(const AlgorithmConfig& cfg, std::string* error);

} // namespace yj
