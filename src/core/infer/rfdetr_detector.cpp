// RF-DETR 检测器：IDetector 的 RF-DETR 实现，内部用移植过来的 RFDetrInferenceEngine。
//
// 用户 2026-09-15：「算法设置部分，我要增加 rf 算法，但用**打勾**来做……
//   切记**两个算法不能互相干扰，要完全独立两个不同的类**」。
//
// 分工对应关系跟 YOLO 那条路（trt_detector.cpp）**完全对称**：
//   两份引擎源码各自独立（yolo_inference_engine / rfdetr_inference_engine），
//   两个 IDetector 实现各自独立（TensorRtDetector / RfDetrDetector），
//   两个工厂钩子各自独立（g_tensorRtDetectorFactory / g_rfDetrDetectorFactory）。
//   ★ 两个引擎头**绝不进同一个翻译单元** —— 连"同名类型撞车"的机会都没有。
//   （RF 的类型放在 namespace yj 里，本来也不会跟全局那个 DetectionBox 撞。）
//   判定/过滤/ROI 在 core/rules/，两边**共用**，这里一行都没碰。
//
// ★ 类别文件查找顺序照抄 RF 那份参考实现（与 YOLO 那份不同！见 findClassFile）。

#include "core/infer/rfdetr_detector.h"

#include "core/common.h"   // coreLog（= ui_perf.log）
#include "core/infer/model_path.h"
#include "core/infer/rfdetr/rfdetr_inference_engine.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

namespace yj {

namespace {

std::string trimCopy(const std::string& s)
{
    const char* ws = " \t\r\n\f\v";
    const size_t b = s.find_first_not_of(ws);
    if (b == std::string::npos) {
        return {};
    }
    const size_t e = s.find_last_not_of(ws);
    return s.substr(b, e - b + 1);
}

// 取模型文件所在目录（末尾带分隔符）。找不到分隔符就是当前目录。
std::string dirOf(const std::string& path)
{
    const size_t p = path.find_last_of("/\\");
    return (p == std::string::npos) ? std::string() : path.substr(0, p + 1);
}

bool fileExists(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    return f.good();
}

// ★ 类别文件查找 —— **顺序和 YOLO 那份不一样**，照抄 RF 参考实现的
//   `resolveLabelsFilePath`（det_rfdetr_backend_compat.cpp:93-115）：
//     ① **模型/engine 同目录**优先（engine 被挑到 sm/model/ 下时也能命中）
//     ② 再退回模型目录的那几个候选名
//   ⚠ 两个后端各写一份、**刻意不共用** —— 两份参考实现的顺序本来就不同，
//     合并成一份迟早会把某一边的现场布局弄坏（这个工程吃过"两份实现看着一样"的亏）。
std::string findClassFile(const std::string& modelPath)
{
    const std::string dir = dirOf(modelPath);

    // ① 同目录优先
    const std::string sameDir = dir + "predefined_classes.txt";
    if (fileExists(sameDir)) {
        return sameDir;
    }

    // ② 候选名（与 YOLO 那份保持一致的三项）
    const std::string candidates[] = {
        "predefined_classes.txt",
        "classes.txt",
        "names.txt",
    };
    for (const std::string& name : candidates) {
        const std::string full = dir + name;
        if (fileExists(full)) {
            return full;
        }
    }
    return {};
}

// 一行一个类别名，去空白、跳过空行（跟参考实现的 readClassNames 一样）。
std::vector<std::string> readClassNames(const std::string& path)
{
    std::vector<std::string> names;
    std::ifstream file(path);
    if (!file.good()) {
        return names;
    }

    std::string line;
    while (std::getline(file, line)) {
        const std::string t = trimCopy(line);
        if (!t.empty()) {
            names.push_back(t);
        }
    }
    return names;
}

// ★★ 把引擎抛上来的错误串**翻成普通话**再往界面上送。
//
//   为什么必须翻（2026-09-15）：**本工程的引擎错误串全是英文的**，而且好几条带框架名 ——
//     例如 "Failed to create TensorRT execution context"、
//          "Not all TensorRT input dimensions were specified"、
//          "Failed to resolve RF-DETR input/output bindings"。
//   而这一串会经「**模型加载失败：…**」/「**推理失败：…**」**直接显示到界面上** ——
//   用户 2026-09-12 明确要求过：「算法**不要出现什么 yolo tensorrt 这些东西**，不需要」；
//   2026-09-15 又强调「**在软件界面不能出现**」。
//   → 这里翻成人话再抛；**原文进 `ui_perf.log`**（排查时看细节，那是给工程师看的）。
//
//   ⚠ 认不出来的**不要把英文原文甩到界面上** —— 统一说"原因见日志"。
//   ⚠ 本工程与 yj 的引擎不同（那边是 YOLO 那套），**翻译表要按本工程的引擎串写**，
//     两条路各翻各的，别互相抄。
std::string plainEngineReason(const std::string& raw)
{
    auto has = [&](const char* k) { return raw.find(k) != std::string::npos; };
    if (has("not found"))            return "引擎文件打不开（路径不对，或文件被占用）";
    if (has("deserialize"))          return "引擎文件与这台机器不匹配（推理库版本或显卡架构不对）";
    if (has("execution context"))    return "推理上下文建不起来（显存不够？）";
    if (has("input dimensions"))     return "模型的输入尺寸信息不全（这个模型可能不是检测模型）";
    if (has("binding dims"))         return "模型的输入尺寸信息不全（这个模型可能不是检测模型）";
    if (has("bindings"))             return "模型的输入输出对不上（这个模型可能不是检测模型）";
    if (has("cudaMalloc") || has("cudaMallocHost"))
                                     return "显存（或固定内存）分配失败 —— 看是不是显存被占满了";
    if (has("cudaStreamCreate"))     return "推理流建不起来";
    if (has("Warmup"))               return "预热失败（引擎没跑起来）";
    if (has("setClassNames") || has("class count"))
                                     return "模型里读不到类别数（模型文件夹里放 predefined_classes.txt）";
    if (has("Exception"))            return "推理库抛异常（细节见日志）";
    return "原因见日志";
}

class RfDetrDetector : public IDetector {
public:
    bool load(const AlgorithmConfig& cfg, std::string* error) override
    {
        if (cfg.modelPath.empty()) {
            if (error) {
                *error = "model_path_empty";
            }
            return false;
        }

        // 0) ★ 模型路径**可能是文件夹**（界面上现在选的就是文件夹），
        //    也可能是文件（老配置）—— 统一在这里解析成真正的引擎文件。
        //    用户 2026-09-15：「点击浏览，**应该是选择文件夹**」。
        std::string why;
        const std::string enginePath = resolveModelFile(cfg.modelPath, &why);
        if (enginePath.empty()) {
            if (error) {
                *error = why.empty() ? "找不到模型文件" : why;
            }
            return false;
        }

        // 1) 类别名：读不到**不算失败** —— 引擎会退回 cls_0/cls_1/...（只警告）。
        //    ★ 用**解析后**的路径去找 —— 类别文件就在引擎同目录。
        const std::string classFile = findClassFile(enginePath);
        if (!classFile.empty()) {
            classNames_ = readClassNames(classFile);
        }
        if (!classNames_.empty()) {
            std::printf("[RFDETR_DETECTOR] 类别文件: %s（%zu 类）\n",
                        classFile.c_str(), classNames_.size());
            // ★★ 这句**必须也进 ui_perf.log**（2026-09-21）。
            //    GUI 没有控制台 —— `printf` 没人接，等于没写。
            //    而"**到底读了哪个文件、读出来几类、叫什么**"正是
            //    「载 7 类、表里只有 6 行」这类问题**唯一能定性**的证据：
            //    路径一贴出来，是"读错文件"还是"表没跟上"当场就分开了。
            {
                std::string nm;
                for (size_t k = 0; k < classNames_.size(); ++k) {
                    if (k) nm += ",";
                    nm += classNames_[k];
                }
                coreLog(("[模型] 类别文件 " + classFile + " → " +
                         std::to_string(classNames_.size()) + " 类：" + nm).c_str());
            }
            engine_.setClassNames(classNames_);
        }

        // 2) ★ 槽位数**必须在 loadModel 之前**设 —— 槽位是 loadModel 里按当时数值建的，
        //    载入之后再改不生效（参考实现就是这个行为）。一个相机一个检测器实例，
        //    所以 1 个槽就够（并发靠"一个相机一个实例"，不是靠多槽）。
        engine_.setWorkerSlotCount(1);

        // 3) 载入引擎。GPU 固定 0 —— AlgorithmConfig 里还没有"选哪块卡"的字段。
        std::string err;
        if (!engine_.loadModel(enginePath, &err)) {
            // 原文进日志（工程师看细节），**普通话进界面** —— 见 plainEngineReason 的说明
            coreLog(("[模型] 引擎载入失败（原文）：" + err).c_str());
            if (error) {
                *error = err.empty() ? "模型载入失败" : plainEngineReason(err);
            }
            return false;
        }

        const cv::Size in = engine_.inputSize();
        std::printf("[RFDETR_DETECTOR] 载入完成 model=%s input=%dx%d classes=%zu\n",
                    enginePath.c_str(), in.width, in.height, classNames_.size());
        if (error) {
            error->clear();
        }
        return true;
    }

    bool infer(const ImageBuffer& img, const AlgorithmConfig& cfg,
               std::vector<Detection>& out, std::string* error) override
    {
        out.clear();

        // ★ 这两种情况都必须**报失败**，不能返回空 vector 了事。
        //   返回空 = "这帧没有目标" = 下游按无目标策略判 OK = 假 OK 放走缺陷。
        if (!engine_.isLoaded()) {
            if (error) *error = "infer_failed: 引擎未载入";
            return false;
        }
        if (img.mat.empty()) {
            if (error) *error = "infer_failed: 输入图像为空";
            return false;
        }

        std::string err;
        const std::vector<RfDetection> dets =
            engine_.detect(img.mat, cfg.confThreshold, &err);

        // ★★★ 这一条是这个引擎最容易踩的坑，务必保留：
        //   它的 `detect()` 返回的是 vector（**没有 bool**），而且
        //   **失败和"这帧确实没目标"都是空 vector**，只能靠 errorMessage 是否非空区分
        //   （参考实现的签名如此，我们不擅改它的接口）。
        //   ⚠ 所以这里**必须先看 err** —— 只看 out.empty() 就会把"推理挂了"当成
        //     "ROI 内无目标"，一路走到默认判 OK —— 正是 detector.h 里最忌讳的那种失败。
        if (!err.empty()) {
            // 每帧都可能失败，只在第一次打一条，免得刷屏拖慢推理线程。
            if (!inferErrorLogged_) {
                inferErrorLogged_ = true;
                std::printf("[RFDETR_DETECTOR] 警告：推理失败（只报一次）: %s\n", err.c_str());
            }
            // 同样：**原文进日志、普通话进界面**（这一串会显示成「推理失败：…」）
            coreLog(("[模型] 推理失败（原文）：" + err).c_str());
            if (error) *error = plainEngineReason(err);
            return false;
        }

        out.reserve(dets.size());
        for (const RfDetection& b : dets) {
            Detection d;
            // detectionId 从 1 起递增，跨帧不重置 —— 判定结果靠它回溯是哪一框。
            d.detectionId = nextId_++;
            d.classId     = b.classId;
            d.className   = b.className;
            d.confidence  = b.score;
            // 引擎给的是**原图像素坐标**的左上/右下（不是归一化、也没 letterbox 要还原
            // —— RF-DETR 那条路是各向异性拉伸，decode 时已经乘回原图尺寸）。
            // 这里转成 Detection 的「左上 + 宽高」。
            const int x0 = static_cast<int>(std::lround(b.x0));
            const int y0 = static_cast<int>(std::lround(b.y0));
            const int x1 = static_cast<int>(std::lround(b.x1));
            const int y1 = static_cast<int>(std::lround(b.y1));
            d.box = Rect{x0, y0, x1 - x0, y1 - y0};
            out.push_back(d);
        }

        // 上限截断（与 YOLO 那条路一致：maxDetections 是界面能改的字段，后处理必须读它，
        // 否则就是"界面能改、后处理不看"的死控件）。
        if (cfg.maxDetections > 0 && out.size() > static_cast<size_t>(cfg.maxDetections)) {
            if (!truncateLogged_) {
                truncateLogged_ = true;
                std::printf("[RFDETR_DETECTOR] 警告：本帧检测框 %zu 个超过 maxDetections=%d，已截断\n",
                            out.size(), cfg.maxDetections);
            }
            out.resize(static_cast<size_t>(cfg.maxDetections));
        }

        return true;
    }

    // 中性措辞：界面上不出现框架名（用户 2026-09-12 明确要求）。
    const char* backendName() const override { return "GPU 加速"; }

    // 界面显示类别用的**唯一来源**——就是检测器真正在读的那一份。
    std::vector<std::string> classNames() const override { return classNames_; }

private:
    RFDetrInferenceEngine      engine_;
    std::vector<std::string>   classNames_;
    uint64_t                   nextId_ = 1;   // detectionId 从 1 起
    bool                       inferErrorLogged_ = false;
    bool                       truncateLogged_ = false;
};

// 注册分派钩子。
//
// ★★ 2026-09-15 **实测推翻**了原来那句"本文件编进可执行文件，所以这段一定会跑"：
//    `const RfDetrRegistration g_rfDetrRegistration;` 是**内部链接**、
//    而且**没有任何人引用**它 —— Release 的 `/OPT:REF` 把这种"没人引用的动态
//    初始化器"优化掉是常见行为。后果非常隐蔽：
//      · exe 里 RF 的代码**都在**（二进制串一查就以为"编进去了"）
//      · 可运行时 `g_rfDetrDetectorFactory` 是 **nullptr** → `makeDetector`
//        走"本次安装未包含 GPU 推理组件"直接回退到桩
//      · 而那句话说到底只是 `fprintf(stderr, …)` —— **GUI 是 schtasks 拉起的，
//        没人接，等于没打**
//
//    ⚠⚠ **本工程比 yj 那边更要命**：这里**只有 RF 一个后端**，
//       一旦回退就是**整条链路静默变成桩**，界面上看不出任何异常。
//
//    → 改成**显式注册**：由 `WinMain` 在起 App 之前调一次
//      `registerRfDetrDetector()`。谁都不用在启动顺序上赌运气，
//      也不怕链接器裁剪。
void registerRfDetrDetectorFactory()
{
    yj::g_rfDetrDetectorFactory = &yj::makeRfDetrDetector;
}

// 仍然保留静态注册（双保险：万一将来有人忘了调显式那个，能启动的场景下还能工作）。
// ⚠ 它已经被证过**有可能被优化掉**，所以**不能**只靠它。
struct RfDetrRegistration {
    RfDetrRegistration()
    {
        registerRfDetrDetectorFactory();
    }
};
const RfDetrRegistration g_rfDetrRegistration;

} // namespace

void registerRfDetrDetector()
{
    registerRfDetrDetectorFactory();
}

std::unique_ptr<IDetector> makeRfDetrDetector(const AlgorithmConfig& cfg, std::string* error)
{
    std::unique_ptr<RfDetrDetector> det(new RfDetrDetector);
    if (!det->load(cfg, error)) {
        return nullptr;   // 载入失败：把原因留给调用方，由它回退
    }
    return det;
}

} // namespace yj
