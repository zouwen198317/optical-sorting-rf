#include "core/infer/detector.h"
#include "core/infer/rfdetr_detector.h"

#include <cstdio>

#include "core/common.h"   // coreLog（= ui_perf.log）

namespace yj {

// RF-DETR 的工厂钩子（声明在 core/infer/rfdetr_detector.h）。同一个机制、**另一个变量** ——
// 两个后端互不干扰：一个没编进来不影响另一个。真身由 rfdetr_detector.cpp 静态初始化时填。
DetectorFactory g_rfDetrDetectorFactory = nullptr;

namespace {

// 桩检测器。造出来的框刻意覆盖各种情况，好把过滤与 ROI 判定都走一遍：
//   · 一个会横穿 ROI 的裂纹框（classId 0）—— 有时在 ROI 内、有时在外
//   · 一个散布的斑点框（classId 1）—— OK 类
//   · 一个尺寸超限的边痕框（classId 2）—— 会被类别过滤按尺寸拒掉
//   · 一个低置信度框 —— 会被置信度阈值拒掉
class StubDetector : public IDetector {
public:
    bool load(const AlgorithmConfig& cfg, std::string* error) override
    {
        // 桩不真加载模型，但要把"没配模型"这种情况暴露出来
        if (cfg.modelPath.empty() && error)
            *error = "model_path_empty";
        return true;
    }

    bool infer(const ImageBuffer& img, const AlgorithmConfig& cfg,
               std::vector<Detection>& out, std::string* /*error*/) override
    {
        const uint64_t n = ++counter_;
        const int W = img.width > 0 ? img.width : 640;
        const int H = img.height > 0 ? img.height : 480;

        out.clear();
        uint64_t id = n * 100;

        auto add = [&](int cls, const char* name, float conf, int x, int y, int w, int h) {
            Detection d;
            d.detectionId = ++id;
            d.classId     = cls;
            d.className   = name;
            d.confidence  = conf;
            d.box         = Rect{x, y, w, h};
            out.push_back(d);
        };

        // 1) 裂纹框：横向扫过画面，每 20 帧穿过中心 ROI 一次
        {
            const int span = W + 120;
            const int x = static_cast<int>((n * 12) % static_cast<uint64_t>(span)) - 60;
            add(0, "defect_crack", 0.75f, x, H / 2 - 30, 90, 60);
        }

        // 2) 斑点框：在 ROI 内小幅游走
        {
            const int x = W / 2 - 60 + static_cast<int>((n * 7) % 120);
            const int y = H / 2 - 40 + static_cast<int>((n * 5) % 80);
            add(1, "defect_blob", 0.66f, x, y, 48, 36);
        }

        // 3) 边痕框：刻意做大，会被类别规则按尺寸拒掉
        add(2, "defect_edge", 0.58f, 10, 10, W - 20, 40);

        // 4) 低置信度框：会被置信度阈值拒掉
        add(0, "defect_crack", 0.15f, W / 4, H / 4, 60, 60);

        // 每 13 帧放一个"未配置类别"的目标进 ROI ——
        // 这正是参考工程踩过的那个坑：其他类别目标进出 ROI 不能让判定翻转
        if (n % 13 == 0)
        {
            Detection d;
            d.detectionId = ++id;
            d.classId     = 99;
            d.className   = "unknown_object";
            d.confidence  = 0.80f;
            d.box         = Rect{W / 2 - 20, H / 2 - 20, 40, 40};
            out.push_back(d);
        }

        return true;   // 桩永远成功
    }

    // 中性措辞：界面上不出现框架名（用户 2026-09-12 明确要求）
    const char* backendName() const override { return "CPU"; }

    // ★★ 桩 = **内置演示，不是模型**。界面与「就绪」判定靠它区分
    //    （见 detector.h 的说明：不报这一条，就会把桩报成"模型已加载"）。
    //    ⚠ 本工程只有 RF 一个后端 —— `best.trt` 一旦序列化版本/架构对不上，
    //      整条链路就会**静默变成桩**，全靠这条把它暴露出来。
    bool isBuiltinDemo() const override { return true; }

private:
    uint64_t counter_ = 0;
};

} // namespace

std::unique_ptr<IDetector> makeStubDetector()
{
    return std::make_unique<StubDetector>();
}

std::unique_ptr<IDetector> makeDetector(const AlgorithmConfig& cfg, std::string* error)
{
    // ★ 用户点过「卸载」→ 用内置检测，**不看 backend**。
    //   这样"卸载"就不再需要去改用户的 backend 配置了（原来是改 backend=0，
    //   结果卸载之后再也加载不回来 —— 文档里的 G8）。
    if (cfg.modelUnloaded)
    {
        if (error)
            error->clear();
        return makeStubDetector();
    }

    // ============ ★★ 本工程**就是 RF 专用**：没有“选哪个算法”这回事 ============
    //
    // 用户 2026-09-15：「如果移植过去，那就没有打勾这个说法了，
    //   **直接就是 rf 的算法**，**不要把 yolo 那套混进来了**」。
    //
    // 所以这里**没有分派**：不看 rfDetr、也不看 backend ——
    // 本工程只有一个检测后端（RF）。
    // （imgui_yj 那边才是“两个算法 + 打勾”，两份工程各自单一，不会互相影响。）
    //
    // ★ 任何一步失败都不抛异常、也不阻断链路，只写清原因后回退到桩：
    //   · 这次构建没把 TRT/CUDA 编进来（换机器、缺 CUDA/TensorRT 路径）
    //   · 模型载入失败（文件不在、跟显卡对不上、序列化版本对不上……）
    if (!g_rfDetrDetectorFactory)
    {
        // ★ 这些错误串会经「加载失败：…」**显示到界面上**，所以一律用普通话，
        //   不出现框架名与错误码（用户 2026-09-12：「算法不要出现什么 yolo
        //   tensorrt 这些东西」）。
        //
        // ⚠ **这里只写"为什么"，不写"所以回退了"** ——
        //   回退这件事由 `CameraPipeline::recordDetectorResult` 统一拼
        //   （它才知道该报「模型已加载」还是「内置演示」）。
        //   原来这里自己拼一句"（已改用内置检测）"，和上面那层拼出来是重复的。
        if (error)
            *error = "本次安装未包含 GPU 推理组件";
        coreLog("[makeDetector] 本次构建未编入 RF 后端，回退到内置");
        return makeStubDetector();
    }

    {
        std::string why;
        if (std::unique_ptr<IDetector> rf = g_rfDetrDetectorFactory(cfg, &why))
            return rf;

        if (why.empty())
            why = "原因未知";
        if (error)
            *error = why;
        {
            // ★ 走 coreLog（= ui_perf.log），**不要用 fprintf(stderr)** ——
            //   GUI 是 schtasks 拉起来的，stderr 没有任何人接，等于没打。
            //   本工程只有 RF 一个后端，这一句往往是"模型为什么没载上"的唯一线索。
            char buf[640];
            std::snprintf(buf, sizeof(buf), "[makeDetector] RF 后端载入失败，回退到内置：%s",
                          why.c_str());
            coreLog(buf);
        }
        return makeStubDetector();
    }

    // 后面接 ONNX Runtime 时在这里加一支。现在一律给桩，缺模型也只记一条。
    if (cfg.modelPath.empty() && error)
        *error = "model_path_empty";
    return makeStubDetector();
}

} // namespace yj
