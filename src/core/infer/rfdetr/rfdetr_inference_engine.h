#pragma once

// 移植自母工程 jiasuban-rf/alg_rt/det/rfdetr/rfdetr_inference_engine.h + rfdetr_types.h
// （TensorRT 的 RF-DETR 推理引擎）。
//
// ★ 移植纪律：**算法一行没改** —— 预处理（双线性 + ImageNet 归一化）、
//   TensorRT 调用、后处理（sigmoid + 按 score 排序取前 300 + 中心点宽高反算）
//   全部逐字照抄（见 .cpp）。这里只换类型、只把结果结构体挪进 namespace yj：
//
//   · QString     → std::string（QStringLiteral("x") → "x"）
//   · QStringList → std::vector<std::string>
//   · QVector<T>  → std::vector<T>
//   · QImage      → cv::Mat（detect 的入口；只认 CV_8UC3/CV_8UC1）
//   · QSize       → cv::Size
//   · QRectF/QPointF → **不用**，结果结构体自己拿 x0/y0/x1/y1 四个 float 表达
//   · QElapsedTimer  → std::chrono::steady_clock（.cpp 里的内部 SteadyTimer）
//   · QMutex/QMutexLocker → std::mutex/std::lock_guard<std::mutex>
//   · QFile/QFileInfo → std::ifstream + <filesystem>
//   · uchar       → unsigned char
//
// ★ 类型名：母工程的 DetectionBox / RFDetrTiming 改叫 yj::RfDetection / yj::RfTiming。
//   母工程的 DetectionBox 直接摆在全局作用域，本工程 yolo_inference_engine.h 已经
//   占了这个名字（且字段不一样），所以这里**必须**放进 namespace yj，避免撞名。
//
// ★ detect() 的入口从 QImage 换成 cv::Mat，并且**顺手修掉母工程的一个真 bug**：
//   母工程 detect() 把 QImage::constBits() 当成紧凑排列用（readPixel 里按
//   y * width + x 算偏移），当 QImage::bytesPerLine() != width * 通道数
//   （例如宽度不是 4 倍数）时整个图像**逐行错位**。
//   本工程所有按行寻址一律显式走 stride（cv::Mat::step[0]），不再假设紧凑。
//   detectRaw() 的零拷贝路径仍然按「紧凑」解释裸指针（它就是紧凑的），
//   行为与母工程**逐字节一致**。
//
// ★ 结果语义：RfDetection 的 x0/y0/x1/y1 是**原图像素坐标**（左上/右下）。
//   母工程用的是 QRectF(QPointF(x0,y0), QPointF(x1,y1)).normalized()，
//   normalized() 会把负的宽高翻正 —— 本工程用 std::min/std::max 显式做出来，
//   语义完全等价（原后处理里 x1 恒 >= x0，翻正只在理论边界上起作用）。

#include <opencv2/core/mat.hpp>

#include <string>
#include <vector>

namespace yj {

// 一个检测框。对应母工程的 DetectionBox（只取 RF-DETR 真正会填的那几个字段）。
struct RfDetection
{
    float x0 = 0.0f;        // 原图像素坐标，左上
    float y0 = 0.0f;
    float x1 = 0.0f;        // 原图像素坐标，右下
    float y1 = 0.0f;
    int classId = 0;
    float score = 0.0f;     // 母工程叫 confidence（double），这里是 float
    std::string className;  // 取自 setClassNames；取不到就是 "cls_N"
};

// 一次推理的耗时拆解。对应母工程的 RFDetrTiming。
struct RfTiming
{
    double preprocessMs = 0.0;
    double inferenceMs = 0.0;
    double postprocessMs = 0.0;
    double totalMs = 0.0;
};

/**
 * @brief RF-DETR 的 TensorRT 推理引擎（DETR 系，无 NMS，端到端输出）。
 *
 * 与母工程 alg_rt/det/rfdetr/rfdetr_inference_engine.{h,cpp} 一一对应，
 * 公开方法签名只按上面那张类型映射表换过类型。
 *
 * ★ 线程模型：内部按 workerSlotCount 个「执行上下文 + stream + 显存」的槽位轮转，
 *   detect/detectRaw 会阻塞等一个空闲槽，所以**多线程可以同时调**。
 *   槽位数量必须在 loadModel() **之前**用 setWorkerSlotCount() 设好
 *   （loadModel 里按当时的数值建槽，载入后再改不会生效 —— 母工程就是这个行为）。
 */
class RFDetrInferenceEngine
{
public:
    // 裸指针数据源的像素格式。detectRaw() 用；detect() 只走 BGR/Gray。
    enum class PixelFormat {
        RGB,
        BGR,
        RGBA,
        BGRA,
        Gray
    };

    RFDetrInferenceEngine();
    ~RFDetrInferenceEngine();

    // 载入 .trt。classNames 要在载入前后都行（只是存起来给后处理查名字用）。
    bool loadModel(const std::string& enginePath, std::string* errorMessage = nullptr);

    bool setGpuDevice(int deviceId);
    int gpuDevice() const;

    void setClassNames(const std::vector<std::string>& classNames);
    std::vector<std::string> classNames() const;

    void setWorkerSlotCount(int slotCount);
    int workerSlotCount() const;

    // ★ 只接受 CV_8UC3（按 **BGR** 解释，OpenCV 默认顺序）和 CV_8UC1（灰度）；
    //   其它 cv::Type() 直接返回空 vector 并把 errorMessage 设成 "只支持 8UC3/8UC1"。
    //   行偏移走 image.step[0]，所以 ROI / 子矩阵（非连续）也能直接喂。
    //
    // ★ 失败与「这一帧确实没有目标」都表现为**空 vector**，要靠 errorMessage
    //   是否非空来区分（母工程就是这个形态，yolo_inference_engine 那份也一样）。
    std::vector<RfDetection> detect(const cv::Mat& image,
                                    float confThreshold = 0.25f,
                                    std::string* errorMessage = nullptr);

    // 零拷贝入口：直接喂一帧紧凑排列的裸像素（data 必须是**行间连续**的）。
    std::vector<RfDetection> detectRaw(const unsigned char* data,
                                       int width,
                                       int height,
                                       PixelFormat pixelFormat,
                                       float confThreshold = 0.25f,
                                       RfTiming* timing = nullptr,
                                       std::string* errorMessage = nullptr);

    bool isLoaded() const;
    cv::Size inputSize() const;
    RfTiming lastTiming() const;

private:
    struct Impl;
    Impl* d = nullptr;

    RFDetrInferenceEngine(const RFDetrInferenceEngine&) = delete;
    RFDetrInferenceEngine& operator=(const RFDetrInferenceEngine&) = delete;
};

} // namespace yj
