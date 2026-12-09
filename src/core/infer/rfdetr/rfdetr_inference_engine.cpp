#include "core/infer/rfdetr/rfdetr_inference_engine.h"

#include <NvInfer.h>
#include <NvInferPlugin.h>
#include <cuda_runtime_api.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

class TrtLogger final : public nvinfer1::ILogger
{
public:
    void log(Severity severity, const char* msg) noexcept override
    {
        if (severity > Severity::kWARNING) {
            return;
        }
        std::fprintf(stderr, "[TRT] %s\n", msg);
    }
};

// QElapsedTimer 的替身：steady_clock，start/restart/nsecsElapsed 语义照搬。
// 移植新增，只为让下面计时代码与母工程逐字对齐。
class SteadyTimer
{
public:
    void start() { startTime_ = std::chrono::steady_clock::now(); }
    void restart() { start(); }

    double nsecsElapsed() const
    {
        return static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now() - startTime_)
                                       .count());
    }

private:
    std::chrono::steady_clock::time_point startTime_{};
};

// detectRaw() 的裸指针路径按「行间紧凑」解释，这里把像素格式换成每像素字节数。
// 纯类型适配，母工程里这个乘法是内联在 readPixel 的 (y * width + x) * N 里的。
inline std::size_t bytesPerPixel(yj::RFDetrInferenceEngine::PixelFormat pixelFormat)
{
    switch (pixelFormat) {
    case yj::RFDetrInferenceEngine::PixelFormat::RGB:
    case yj::RFDetrInferenceEngine::PixelFormat::BGR:
        return 3;
    case yj::RFDetrInferenceEngine::PixelFormat::RGBA:
    case yj::RFDetrInferenceEngine::PixelFormat::BGRA:
        return 4;
    case yj::RFDetrInferenceEngine::PixelFormat::Gray:
    default:
        return 1;
    }
}

inline void destroyTrtObject(nvinfer1::IRuntime* obj)
{
    if (obj) {
        obj->destroy();
    }
}

inline void destroyTrtObject(nvinfer1::ICudaEngine* obj)
{
    if (obj) {
        obj->destroy();
    }
}

inline void destroyTrtObject(nvinfer1::IExecutionContext* obj)
{
    if (obj) {
        obj->destroy();
    }
}

inline bool checkCuda(cudaError_t status, std::string* errorMessage, const std::string& prefix)
{
    if (status == cudaSuccess) {
        return true;
    }

    if (errorMessage) {
        *errorMessage = prefix + ": " + std::string(cudaGetErrorString(status));
    }
    return false;
}

inline float sigmoid(float value)
{
    if (value >= 0.0f) {
        const float z = std::exp(-value);
        return 1.0f / (1.0f + z);
    }

    const float z = std::exp(value);
    return z / (1.0f + z);
}

inline float clampf(float value, float minValue, float maxValue)
{
    return std::max(minValue, std::min(value, maxValue));
}

inline size_t elementSize(nvinfer1::DataType type)
{
    switch (type) {
    case nvinfer1::DataType::kFLOAT:
        return sizeof(float);
    case nvinfer1::DataType::kHALF:
        return sizeof(std::uint16_t);
    case nvinfer1::DataType::kINT32:
        return sizeof(std::int32_t);
    case nvinfer1::DataType::kINT8:
        return sizeof(std::int8_t);
    case nvinfer1::DataType::kBOOL:
        return sizeof(std::uint8_t);
    default:
        return sizeof(float);
    }
}

inline size_t volume(const nvinfer1::Dims& dims)
{
    size_t count = 1;
    for (int i = 0; i < dims.nbDims; ++i) {
        count *= static_cast<size_t>(dims.d[i]);
    }
    return count;
}

struct BindingMeta
{
    std::string name;
    bool isInput = false;
    nvinfer1::DataType type = nvinfer1::DataType::kFLOAT;
    nvinfer1::Dims dims{};
    size_t elementCount = 0;
    size_t byteCount = 0;
};

struct ContextSlot
{
    nvinfer1::IExecutionContext* context = nullptr;
    cudaStream_t stream = nullptr;
    std::vector<void*> deviceBindings;
    float* inputHostBuffer = nullptr;
    std::vector<float*> outputHostBuffers;
    bool busy = false;

    void cleanup()
    {
        for (void* ptr : deviceBindings) {
            if (ptr) {
                cudaFree(ptr);
            }
        }
        deviceBindings.clear();

        if (inputHostBuffer) {
            cudaFreeHost(inputHostBuffer);
            inputHostBuffer = nullptr;
        }

        for (float* ptr : outputHostBuffers) {
            if (ptr) {
                cudaFreeHost(ptr);
            }
        }
        outputHostBuffers.clear();

        if (stream) {
            cudaStreamDestroy(stream);
            stream = nullptr;
        }

        destroyTrtObject(context);
        context = nullptr;
        busy = false;
    }
};

} // namespace

namespace yj {

struct RFDetrInferenceEngine::Impl
{
    TrtLogger logger;
    nvinfer1::IRuntime* runtime = nullptr;
    nvinfer1::ICudaEngine* engine = nullptr;
    int gpuDeviceId = 0;
    int inputWidth = 0;
    int inputHeight = 0;
    int configuredWorkerSlotCount = 1;
    bool loaded = false;
    std::vector<std::string> classNames;
    std::vector<BindingMeta> bindingMetas;
    std::vector<ContextSlot> contextSlots;
    int inputBindingIndex = -1;
    int boxesBindingIndex = -1;
    int labelsBindingIndex = -1;
    mutable std::mutex timingMutex;
    RfTiming lastTiming;
    mutable std::mutex slotMutex;
    std::condition_variable slotCv;
    bool shuttingDown = false;

    static constexpr float kMean[3] = {0.485f, 0.456f, 0.406f};
    static constexpr float kStd[3] = {0.229f, 0.224f, 0.225f};

    void cleanup()
    {
        {
            std::unique_lock<std::mutex> lock(slotMutex);
            shuttingDown = true;
            for (ContextSlot& slot : contextSlots) {
                slot.cleanup();
            }
            contextSlots.clear();
        }
        slotCv.notify_all();

        bindingMetas.clear();
        inputBindingIndex = -1;
        boxesBindingIndex = -1;
        labelsBindingIndex = -1;
        inputWidth = 0;
        inputHeight = 0;
        loaded = false;

        destroyTrtObject(engine);
        engine = nullptr;
        destroyTrtObject(runtime);
        runtime = nullptr;
    }

    ContextSlot* acquireSlot()
    {
        std::unique_lock<std::mutex> lock(slotMutex);
        slotCv.wait(lock, [this]() {
            if (shuttingDown) {
                return true;
            }
            for (const ContextSlot& slot : contextSlots) {
                if (!slot.busy) {
                    return true;
                }
            }
            return false;
        });

        if (shuttingDown) {
            return nullptr;
        }

        for (ContextSlot& slot : contextSlots) {
            if (!slot.busy) {
                slot.busy = true;
                return &slot;
            }
        }

        return nullptr;
    }

    void releaseSlot(ContextSlot* slot)
    {
        if (!slot) {
            return;
        }

        {
            std::lock_guard<std::mutex> lock(slotMutex);
            slot->busy = false;
        }
        slotCv.notify_one();
    }

    void storeLastTiming(const RfTiming& timing)
    {
        std::lock_guard<std::mutex> locker(timingMutex);
        lastTiming = timing;
    }

    RfTiming readLastTiming() const
    {
        std::lock_guard<std::mutex> locker(timingMutex);
        return lastTiming;
    }

    // ★ 修 bug 的地方：多了一个 strideBytes 参数。
    //   母工程这里是 data + (y * width + x) * N，等于假定 stride == width * N；
    //   本工程把行偏移显式写成 y * strideBytes，紧凑数据（strideBytes == width * N）
    //   下与母工程**完全等价**，非紧凑数据（cv::Mat 的 ROI / step[0] > cols * N）不再错行。
    static void readPixel(const unsigned char* data,
                          std::size_t strideBytes,
                          int width,
                          int height,
                          int x,
                          int y,
                          PixelFormat pixelFormat,
                          float& r,
                          float& g,
                          float& b)
    {
        x = std::max(0, std::min(x, width - 1));
        y = std::max(0, std::min(y, height - 1));

        switch (pixelFormat) {
        case PixelFormat::RGB: {
            const unsigned char* p = data + static_cast<size_t>(y) * strideBytes + static_cast<size_t>(x) * 3;
            r = p[0] / 255.0f;
            g = p[1] / 255.0f;
            b = p[2] / 255.0f;
            break;
        }
        case PixelFormat::BGR: {
            const unsigned char* p = data + static_cast<size_t>(y) * strideBytes + static_cast<size_t>(x) * 3;
            r = p[2] / 255.0f;
            g = p[1] / 255.0f;
            b = p[0] / 255.0f;
            break;
        }
        case PixelFormat::RGBA: {
            const unsigned char* p = data + static_cast<size_t>(y) * strideBytes + static_cast<size_t>(x) * 4;
            r = p[0] / 255.0f;
            g = p[1] / 255.0f;
            b = p[2] / 255.0f;
            break;
        }
        case PixelFormat::BGRA: {
            const unsigned char* p = data + static_cast<size_t>(y) * strideBytes + static_cast<size_t>(x) * 4;
            r = p[2] / 255.0f;
            g = p[1] / 255.0f;
            b = p[0] / 255.0f;
            break;
        }
        case PixelFormat::Gray:
        default: {
            const unsigned char value = data[static_cast<size_t>(y) * strideBytes + static_cast<size_t>(x)];
            r = value / 255.0f;
            g = r;
            b = r;
            break;
        }
        }
    }

    void preprocessToBuffer(const unsigned char* data,
                            std::size_t strideBytes,
                            int width,
                            int height,
                            PixelFormat pixelFormat,
                            float* outTensor) const
    {
        const float scaleX = static_cast<float>(width) / static_cast<float>(inputWidth);
        const float scaleY = static_cast<float>(height) / static_cast<float>(inputHeight);
        const size_t planeSize = static_cast<size_t>(inputWidth * inputHeight);

        for (int dy = 0; dy < inputHeight; ++dy) {
            const float srcY = (static_cast<float>(dy) + 0.5f) * scaleY - 0.5f;
            const int y0 = static_cast<int>(std::floor(srcY));
            const int y1 = std::min(y0 + 1, height - 1);
            const float wy = srcY - std::floor(srcY);

            for (int dx = 0; dx < inputWidth; ++dx) {
                const float srcX = (static_cast<float>(dx) + 0.5f) * scaleX - 0.5f;
                const int x0 = static_cast<int>(std::floor(srcX));
                const int x1 = std::min(x0 + 1, width - 1);
                const float wx = srcX - std::floor(srcX);

                float r00 = 0.0f, g00 = 0.0f, b00 = 0.0f;
                float r01 = 0.0f, g01 = 0.0f, b01 = 0.0f;
                float r10 = 0.0f, g10 = 0.0f, b10 = 0.0f;
                float r11 = 0.0f, g11 = 0.0f, b11 = 0.0f;
                readPixel(data, strideBytes, width, height, x0, y0, pixelFormat, r00, g00, b00);
                readPixel(data, strideBytes, width, height, x1, y0, pixelFormat, r01, g01, b01);
                readPixel(data, strideBytes, width, height, x0, y1, pixelFormat, r10, g10, b10);
                readPixel(data, strideBytes, width, height, x1, y1, pixelFormat, r11, g11, b11);

                const float topR = r00 + (r01 - r00) * wx;
                const float topG = g00 + (g01 - g00) * wx;
                const float topB = b00 + (b01 - b00) * wx;
                const float bottomR = r10 + (r11 - r10) * wx;
                const float bottomG = g10 + (g11 - g10) * wx;
                const float bottomB = b10 + (b11 - b10) * wx;

                const float r = topR + (bottomR - topR) * wy;
                const float g = topG + (bottomG - topG) * wy;
                const float b = topB + (bottomB - topB) * wy;

                const size_t index = static_cast<size_t>(dy * inputWidth + dx);
                outTensor[index] = (r - kMean[0]) / kStd[0];
                outTensor[planeSize + index] = (g - kMean[1]) / kStd[1];
                outTensor[planeSize * 2 + index] = (b - kMean[2]) / kStd[2];
            }
        }
    }

    bool buildBindingMetas(nvinfer1::IExecutionContext* probeContext, std::string* errorMessage)
    {
        const int numBindings = engine->getNbBindings();
        bindingMetas.resize(static_cast<size_t>(numBindings));

        for (int i = 0; i < numBindings; ++i) {
            BindingMeta& meta = bindingMetas[static_cast<size_t>(i)];
            meta.name = std::string(engine->getBindingName(i));
            meta.isInput = engine->bindingIsInput(i);
            meta.type = engine->getBindingDataType(i);
            meta.dims = engine->getBindingDimensions(i);

            bool hasDynamicDim = false;
            for (int dimIndex = 0; dimIndex < meta.dims.nbDims; ++dimIndex) {
                if (meta.dims.d[dimIndex] < 0) {
                    hasDynamicDim = true;
                    break;
                }
            }

            if (hasDynamicDim) {
                meta.dims = engine->getProfileDimensions(i, 0, nvinfer1::OptProfileSelector::kOPT);
                if (meta.isInput && !probeContext->setBindingDimensions(i, meta.dims)) {
                    if (errorMessage) {
                        *errorMessage = "Failed to set binding dims for " + meta.name;
                    }
                    return false;
                }
            }
        }

        if (!probeContext->allInputDimensionsSpecified()) {
            if (errorMessage) {
                *errorMessage = "Not all TensorRT input dimensions were specified";
            }
            return false;
        }

        inputBindingIndex = -1;
        boxesBindingIndex = -1;
        labelsBindingIndex = -1;

        for (int i = 0; i < numBindings; ++i) {
            BindingMeta& meta = bindingMetas[static_cast<size_t>(i)];
            meta.dims = probeContext->getBindingDimensions(i);
            meta.elementCount = volume(meta.dims);
            meta.byteCount = meta.elementCount * elementSize(meta.type);

            if (meta.isInput) {
                inputBindingIndex = i;
                if (meta.dims.nbDims == 4) {
                    inputHeight = meta.dims.d[2];
                    inputWidth = meta.dims.d[3];
                }
                continue;
            }

            if (meta.dims.nbDims >= 3 && meta.dims.d[meta.dims.nbDims - 1] == 4) {
                boxesBindingIndex = i;
            } else {
                labelsBindingIndex = i;
            }
        }

        if (inputBindingIndex < 0 || boxesBindingIndex < 0 || labelsBindingIndex < 0) {
            if (errorMessage) {
                *errorMessage = "Failed to resolve RF-DETR input/output bindings";
            }
            return false;
        }

        return true;
    }

    bool initSlot(ContextSlot& slot, std::string* errorMessage)
    {
        slot.context = engine->createExecutionContext();
        if (!slot.context) {
            if (errorMessage) {
                *errorMessage = "Failed to create TensorRT execution context";
            }
            return false;
        }

        if (!checkCuda(cudaStreamCreate(&slot.stream), errorMessage, "cudaStreamCreate failed")) {
            slot.cleanup();
            return false;
        }

        const size_t bindingCount = bindingMetas.size();
        slot.deviceBindings.resize(bindingCount, nullptr);

        for (size_t i = 0; i < bindingCount; ++i) {
            const BindingMeta& meta = bindingMetas[i];
            if (meta.isInput && !slot.context->setBindingDimensions(static_cast<int>(i), meta.dims)) {
                if (errorMessage) {
                    *errorMessage = "Failed to set slot binding dims for " + meta.name;
                }
                slot.cleanup();
                return false;
            }
        }

        if (!slot.context->allInputDimensionsSpecified()) {
            if (errorMessage) {
                *errorMessage = "Slot input dimensions were not fully specified";
            }
            slot.cleanup();
            return false;
        }

        for (size_t i = 0; i < bindingCount; ++i) {
            const BindingMeta& meta = bindingMetas[i];
            void* devicePtr = nullptr;
            if (!checkCuda(cudaMalloc(&devicePtr, meta.byteCount), errorMessage, "cudaMalloc failed")) {
                slot.cleanup();
                return false;
            }
            slot.deviceBindings[i] = devicePtr;
        }

        const BindingMeta& inputMeta = bindingMetas[static_cast<size_t>(inputBindingIndex)];
        if (!checkCuda(cudaMallocHost(reinterpret_cast<void**>(&slot.inputHostBuffer), inputMeta.byteCount),
                       errorMessage,
                       "cudaMallocHost input failed")) {
            slot.cleanup();
            return false;
        }

        slot.outputHostBuffers.resize(bindingCount, nullptr);
        for (size_t i = 0; i < bindingCount; ++i) {
            const BindingMeta& meta = bindingMetas[i];
            if (meta.isInput || meta.type != nvinfer1::DataType::kFLOAT) {
                continue;
            }
            float* hostPtr = nullptr;
            if (!checkCuda(cudaMallocHost(reinterpret_cast<void**>(&hostPtr), meta.byteCount),
                           errorMessage,
                           "cudaMallocHost output failed")) {
                slot.cleanup();
                return false;
            }
            std::memset(hostPtr, 0, meta.byteCount);
            slot.outputHostBuffers[i] = hostPtr;
        }

        std::memset(slot.inputHostBuffer, 0, inputMeta.byteCount);
        if (!checkCuda(cudaMemcpyAsync(slot.deviceBindings[static_cast<size_t>(inputBindingIndex)],
                                       slot.inputHostBuffer,
                                       inputMeta.byteCount,
                                       cudaMemcpyHostToDevice,
                                       slot.stream),
                       errorMessage,
                       "Warmup input memcpy failed")) {
            slot.cleanup();
            return false;
        }
        for (int i = 0; i < 2; ++i) {
            if (!slot.context->enqueueV2(slot.deviceBindings.data(), slot.stream, nullptr)) {
                if (errorMessage) {
                    *errorMessage = "Warmup enqueueV2 failed";
                }
                slot.cleanup();
                return false;
            }
        }
        if (!checkCuda(cudaStreamSynchronize(slot.stream), errorMessage, "Warmup stream sync failed")) {
            slot.cleanup();
            return false;
        }

        return true;
    }

    // detect()/detectRaw() 共用的唯一一条推理路径 —— 就是母工程 detectRaw() 的函数体，
    // 逐字照抄，只把「QImage 那条路没法传 stride」这个缺口补成显式参数：
    //   · detectRaw() 传 width * bytesPerPixel(pixelFormat)（= 母工程的内联算法，逐字节一致）
    //   · detect()   传 image.step[0]（修掉母工程把 constBits() 当紧凑用的 bug）
    // 参数全部按值/裸指针，调用方在调用前已保证 data / width / height 合法。
    std::vector<RfDetection> runDetect(const unsigned char* data,
                                       std::size_t strideBytes,
                                       int width,
                                       int height,
                                       PixelFormat pixelFormat,
                                       float confThreshold,
                                       RfTiming* timing,
                                       std::string* errorMessage)
    {
        RfTiming localTiming{};

        if (!loaded) {
            if (errorMessage) {
                *errorMessage = "Engine is not initialized";
            }
            return {};
        }

        if (!data || width <= 0 || height <= 0) {
            if (errorMessage) {
                *errorMessage = "Input image data is invalid";
            }
            return {};
        }

        ContextSlot* slot = acquireSlot();
        if (!slot) {
            if (errorMessage) {
                *errorMessage = "No available TensorRT worker slot";
            }
            return {};
        }

        struct SlotGuard
        {
            Impl* impl = nullptr;
            ContextSlot* slot = nullptr;
            ~SlotGuard()
            {
                if (impl && slot) {
                    impl->releaseSlot(slot);
                }
            }
        } guard{this, slot};

        SteadyTimer totalTimer;
        totalTimer.start();

        SteadyTimer timer;
        timer.start();
        preprocessToBuffer(data, strideBytes, width, height, pixelFormat, slot->inputHostBuffer);
        localTiming.preprocessMs = timer.nsecsElapsed() / 1000000.0;

        const BindingMeta& inputMeta = bindingMetas[static_cast<size_t>(inputBindingIndex)];
        if (!checkCuda(cudaMemcpyAsync(slot->deviceBindings[static_cast<size_t>(inputBindingIndex)],
                                       slot->inputHostBuffer,
                                       inputMeta.byteCount,
                                       cudaMemcpyHostToDevice,
                                       slot->stream),
                       errorMessage,
                       "cudaMemcpyAsync input failed")) {
            return {};
        }

        timer.restart();
        if (!slot->context->enqueueV2(slot->deviceBindings.data(), slot->stream, nullptr)) {
            if (errorMessage) {
                *errorMessage = "TensorRT enqueueV2 failed";
            }
            return {};
        }

        const BindingMeta& boxesMeta = bindingMetas[static_cast<size_t>(boxesBindingIndex)];
        const BindingMeta& labelsMeta = bindingMetas[static_cast<size_t>(labelsBindingIndex)];

        if (!checkCuda(cudaMemcpyAsync(slot->outputHostBuffers[static_cast<size_t>(boxesBindingIndex)],
                                       slot->deviceBindings[static_cast<size_t>(boxesBindingIndex)],
                                       boxesMeta.byteCount,
                                       cudaMemcpyDeviceToHost,
                                       slot->stream),
                       errorMessage,
                       "cudaMemcpyAsync boxes failed")) {
            return {};
        }

        if (!checkCuda(cudaMemcpyAsync(slot->outputHostBuffers[static_cast<size_t>(labelsBindingIndex)],
                                       slot->deviceBindings[static_cast<size_t>(labelsBindingIndex)],
                                       labelsMeta.byteCount,
                                       cudaMemcpyDeviceToHost,
                                       slot->stream),
                       errorMessage,
                       "cudaMemcpyAsync labels failed")) {
            return {};
        }

        if (!checkCuda(cudaStreamSynchronize(slot->stream), errorMessage, "cudaStreamSynchronize failed")) {
            return {};
        }
        localTiming.inferenceMs = timer.nsecsElapsed() / 1000000.0;

        timer.restart();
        const float* boxes = slot->outputHostBuffers[static_cast<size_t>(boxesBindingIndex)];
        const float* labels = slot->outputHostBuffers[static_cast<size_t>(labelsBindingIndex)];
        const int queryCount = boxesMeta.dims.d[1];
        const int classCount = labelsMeta.dims.d[2];

        struct Candidate
        {
            int queryIndex = 0;
            int classIndex = 0;
            float score = 0.0f;
        };

        std::vector<Candidate> topCandidates;
        topCandidates.reserve(static_cast<size_t>(queryCount * classCount));

        for (int q = 0; q < queryCount; ++q) {
            for (int c = 0; c < classCount; ++c) {
                const float score = sigmoid(labels[static_cast<size_t>(q * classCount + c)]);
                if (score >= confThreshold) {
                    topCandidates.push_back({q, c, score});
                }
            }
        }

        std::sort(topCandidates.begin(), topCandidates.end(), [](const Candidate& a, const Candidate& b) {
            return a.score > b.score;
        });

        const size_t keepCount = std::min<std::size_t>(300, topCandidates.size());
        std::vector<RfDetection> results;
        results.reserve(keepCount);

        for (size_t i = 0; i < keepCount; ++i) {
            const Candidate& candidate = topCandidates[i];
            const size_t boxBase = static_cast<size_t>(candidate.queryIndex * 4);

            const float cx = boxes[boxBase + 0];
            const float cy = boxes[boxBase + 1];
            const float w = std::max(0.0f, boxes[boxBase + 2]);
            const float h = std::max(0.0f, boxes[boxBase + 3]);

            const float x0 = clampf((cx - 0.5f * w) * width, 0.0f, static_cast<float>(width - 1));
            const float y0 = clampf((cy - 0.5f * h) * height, 0.0f, static_cast<float>(height - 1));
            const float x1 = clampf((cx + 0.5f * w) * width, 0.0f, static_cast<float>(width - 1));
            const float y1 = clampf((cy + 0.5f * h) * height, 0.0f, static_cast<float>(height - 1));

            RfDetection box;
            // 母工程：QRectF(QPointF(x0, y0), QPointF(x1, y1)).normalized()
            // normalized() 把负宽高翻正，等价于取 min/max。
            box.x0 = std::min(x0, x1);
            box.y0 = std::min(y0, y1);
            box.x1 = std::max(x0, x1);
            box.y1 = std::max(y0, y1);
            box.classId = candidate.classIndex;
            box.score = candidate.score;
            if (candidate.classIndex >= 0 &&
                static_cast<size_t>(candidate.classIndex) < classNames.size()) {
                box.className = classNames[static_cast<size_t>(candidate.classIndex)];
            } else {
                box.className = "cls_" + std::to_string(candidate.classIndex);
            }
            results.push_back(box);
        }

        localTiming.postprocessMs = timer.nsecsElapsed() / 1000000.0;
        localTiming.totalMs = totalTimer.nsecsElapsed() / 1000000.0;
        storeLastTiming(localTiming);
        if (timing) {
            *timing = localTiming;
        }

        return results;
    }
};

constexpr float RFDetrInferenceEngine::Impl::kMean[3];
constexpr float RFDetrInferenceEngine::Impl::kStd[3];

RFDetrInferenceEngine::RFDetrInferenceEngine()
    : d(new Impl)
{
}

RFDetrInferenceEngine::~RFDetrInferenceEngine()
{
    d->cleanup();
    delete d;
}

bool RFDetrInferenceEngine::loadModel(const std::string& enginePath, std::string* errorMessage)
{
    if (!std::filesystem::exists(enginePath)) {
        if (errorMessage) {
            *errorMessage = "Engine file not found: " + enginePath;
        }
        return false;
    }

    d->cleanup();
    {
        std::lock_guard<std::mutex> lock(d->slotMutex);
        d->shuttingDown = false;
    }

    if (!setGpuDevice(d->gpuDeviceId)) {
        if (errorMessage) {
            *errorMessage = "Failed to set CUDA device: " + std::to_string(d->gpuDeviceId);
        }
        return false;
    }

    std::ifstream file(enginePath, std::ios::binary);
    if (!file.is_open()) {
        if (errorMessage) {
            *errorMessage = "Failed to open engine: " + enginePath;
        }
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    file.seekg(0, std::ios::beg);
    std::vector<char> engineBytes(static_cast<size_t>(fileSize > 0 ? fileSize : 0));
    if (fileSize > 0) {
        file.read(engineBytes.data(), fileSize);
    }
    // 用实际读到的字节数，不用文件大小 —— 读短了也不至于把未初始化的尾巴喂给 TRT。
    const size_t engineByteCount = static_cast<size_t>(file.gcount());
    file.close();

    initLibNvInferPlugins(&d->logger, "");

    d->runtime = nvinfer1::createInferRuntime(d->logger);
    if (!d->runtime) {
        if (errorMessage) {
            *errorMessage = "Failed to create TensorRT runtime";
        }
        return false;
    }

    d->engine = d->runtime->deserializeCudaEngine(engineBytes.data(), engineByteCount);
    if (!d->engine) {
        if (errorMessage) {
            *errorMessage = "Failed to deserialize TensorRT engine";
        }
        d->cleanup();
        return false;
    }

    nvinfer1::IExecutionContext* probeContext = d->engine->createExecutionContext();
    if (!probeContext) {
        if (errorMessage) {
            *errorMessage = "Failed to create probe execution context";
        }
        d->cleanup();
        return false;
    }

    const bool metaOk = d->buildBindingMetas(probeContext, errorMessage);
    destroyTrtObject(probeContext);
    probeContext = nullptr;
    if (!metaOk) {
        d->cleanup();
        return false;
    }

    const int slotCount = std::max(1, d->configuredWorkerSlotCount);
    d->contextSlots.resize(static_cast<size_t>(slotCount));
    for (ContextSlot& slot : d->contextSlots) {
        if (!d->initSlot(slot, errorMessage)) {
            d->cleanup();
            return false;
        }
    }

    d->loaded = true;
    return true;
}

bool RFDetrInferenceEngine::setGpuDevice(int deviceId)
{
    if (deviceId < 0) {
        return false;
    }

    if (cudaSetDevice(deviceId) != cudaSuccess) {
        return false;
    }

    d->gpuDeviceId = deviceId;
    return true;
}

int RFDetrInferenceEngine::gpuDevice() const
{
    return d->gpuDeviceId;
}

void RFDetrInferenceEngine::setClassNames(const std::vector<std::string>& classNames)
{
    d->classNames = classNames;
}

std::vector<std::string> RFDetrInferenceEngine::classNames() const
{
    return d->classNames;
}

void RFDetrInferenceEngine::setWorkerSlotCount(int slotCount)
{
    d->configuredWorkerSlotCount = std::max(1, slotCount);
}

int RFDetrInferenceEngine::workerSlotCount() const
{
    return d->configuredWorkerSlotCount;
}

std::vector<RfDetection> RFDetrInferenceEngine::detect(const cv::Mat& image,
                                                       float confThreshold,
                                                       std::string* errorMessage)
{
    if (image.empty()) {
        if (errorMessage) {
            *errorMessage = "Input image is empty";
        }
        return {};
    }

    // 母工程这里认 QImage::Format_RGB888 / Format_Grayscale8，其余 convertToFormat。
    // 本工程只认两种 cv 类型，别的直接报错 —— 不替调用方猜通道顺序（CV_8UC3 是 BGR）。
    if (image.type() == CV_8UC3) {
        return d->runDetect(image.data,
                            static_cast<size_t>(image.step[0]),
                            image.cols,
                            image.rows,
                            PixelFormat::BGR,
                            confThreshold,
                            nullptr,
                            errorMessage);
    }

    if (image.type() == CV_8UC1) {
        return d->runDetect(image.data,
                            static_cast<size_t>(image.step[0]),
                            image.cols,
                            image.rows,
                            PixelFormat::Gray,
                            confThreshold,
                            nullptr,
                            errorMessage);
    }

    if (errorMessage) {
        *errorMessage = "只支持 8UC3/8UC1";
    }
    return {};
}

std::vector<RfDetection> RFDetrInferenceEngine::detectRaw(const unsigned char* data,
                                                          int width,
                                                          int height,
                                                          PixelFormat pixelFormat,
                                                          float confThreshold,
                                                          RfTiming* timing,
                                                          std::string* errorMessage)
{
    // 零拷贝：裸指针按行间紧凑解释，stride 还原成母工程内联的那个 (y * width + x) * N。
    // width <= 0 时这里会算出一个无意义的 stride，但 runDetect() 的第一道校验就会返回，
    // 不会拿它去寻址。
    const size_t packedStride = static_cast<size_t>(width) * bytesPerPixel(pixelFormat);

    return d->runDetect(data,
                        packedStride,
                        width,
                        height,
                        pixelFormat,
                        confThreshold,
                        timing,
                        errorMessage);
}

bool RFDetrInferenceEngine::isLoaded() const
{
    return d->loaded;
}

cv::Size RFDetrInferenceEngine::inputSize() const
{
    return cv::Size(d->inputWidth, d->inputHeight);
}

RfTiming RFDetrInferenceEngine::lastTiming() const
{
    return d->readLastTiming();
}

} // namespace yj
