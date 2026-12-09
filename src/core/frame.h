#pragma once

#include <functional>
#include <memory>
#include <string>
#include <utility>

#include <opencv2/core.hpp>

#include "core/common.h"
#include "core/rules/inspection_rules.h"

namespace yj {

// 一份像素数据。用引用计数共享，下游拿指针，不重复拷贝（第 16 条）。
//
// ★ onRelease 是「取图零拷贝」的关键：
//   cv::Mat 的 data 可以直接指向**厂商 SDK 自己的缓冲**，此时不拷贝；
//   最后一个引用释放时调用 onRelease，把缓冲还给 SDK 的池子。
//   合成相机用它做演示，第二期海康/度申后端把 MV_CC_GetImageBuffer /
//   dvpGetFrame 的缓冲挂上来即可，上层一行不用改。
//
//   代价必须知道：SDK 的缓冲池深度有限（常见 1~3 个），
//   池子空了就只能等 —— **池深成了背压的物理上限**，
//   这跟"背压的极限是相机 SDK 的缓冲深度"是同一条。
struct ImageBuffer {
    cv::Mat mat;               // 像素；data 可能指向外部内存（见 onRelease）
    int width    = 0;
    int height   = 0;
    int channels = 0;

    // 归还钩子：本缓冲被销毁（最后一个引用释放）时调用。
    // 为空表示这份内存是我们自己分配的，正常释放即可。
    std::function<void()> onRelease;

    ImageBuffer() = default;
    explicit ImageBuffer(cv::Mat m) : mat(std::move(m))
    {
        width    = mat.cols;
        height   = mat.rows;
        channels = mat.channels();
    }

    ImageBuffer(const ImageBuffer&)            = delete;
    ImageBuffer& operator=(const ImageBuffer&) = delete;
    ImageBuffer(ImageBuffer&&) noexcept            = default;
    ImageBuffer& operator=(ImageBuffer&&) noexcept = default;

    ~ImageBuffer()
    {
        if (onRelease)
            onRelease();
    }
};

using ImageBufferPtr = std::shared_ptr<const ImageBuffer>;

// 厂商回调的原始元数据。sdkFrameNum仅用于底层跳帧诊断；trigId保留原始脉冲号。
// 业务帧号/FIFO序号由本相机流水线统一生成，不使用上述原始编号。
struct RawFrame {
    uint64_t       sdkFrameNum = 0;   // 相机 SDK 报的帧号（海康 nFrameNum）
    uint64_t       trigId      = 0;   // 触发脉冲号；连续模式下为 0
    uint64_t       hostNs      = 0;   // 进入主机的单调时钟
    ImageBufferPtr image;
};

// 打好号、可以往下游走的帧
struct Frame {
    uint64_t       resetEpoch = 0; // 内部复位代次，防止旧回调跨开始/清零入队，不是物料号
    uint64_t       frameId  = 0;   // 本相机业务帧号 = FIFO序号（第一张生产帧为1）
    uint64_t       roundId  = 0;   // 兼容既有接口，与frameId使用同一业务编号
    uint64_t       hostNs   = 0;
    int            cameraIndex = -1;
    bool           production = false; // 接收时属于生产；预览帧不能进入生产FIFO
    ImageBufferPtr image;
};

// ★★ 一帧"判完之后"的**自洽快照**，专供界面叠加显示。
//
// 为什么需要它（用户 2026-09-12 提的问题）：
//   「这幅图可能不是这次的 —— 连续出图时算法跟不上，触发模式下才跟得上」。
//   显示通道与算法通道是**两条独立的路**，延迟不同：
//   连续模式 25fps 出图、算法算一帧 40ms 时，显示的最新帧和最近判完的那帧
//   **不是同一帧**。此时把"最近一次判定"画在"最新一帧"上，就是
//   **把 A 帧的结论画在 B 帧上** —— 在工业视觉里这比"不画"危险得多
//   （操作员会以为缺陷在那个位置）。
//
// 所以这个快照**带上它自己的 frameId 和它自己的图像**：
//   · 实时模式：只有显示帧的 frameId == 这里的 frameId 才画框；
//   · 跟随判定模式：直接显示 image —— 永远自洽，代价是画面慢一个算法耗时。
struct JudgedFrame {
    uint64_t       frameId = 0;
    uint64_t       roundId = 0;
    ImageBufferPtr image;                      // 判的就是这一帧
    // 逐框：通过类别过滤没有、没通过是为什么（给调参用）
    std::vector<FilteredDetection> boxes;
    ResultState    state = ResultState::Invalid;
    std::string    reason;
    uint64_t       costUs = 0;                 // 这一帧算法耗时（us）
    bool           hasOutput = false;          // 是不是带输出（末）相机
};

// 单相机跑完一轮算法的产物
struct ProcessedResult {
    uint64_t roundId  = 0;
    uint64_t frameId  = 0;
    int      cameraIndex = -1;
    uint64_t costUs   = 0;      // 本帧算法耗时
    bool     hasOutput = false; // 是否带输出相机（末相机）
    ImageBufferPtr image;       // 保留一帧给显示/存图

    // ---- 本帧的检测判定（core/rules 算出来的）----
    ResultState state = ResultState::Invalid;
    std::string reason;         // 判定依据，便于追溯
    int  rawCount      = 0;     // 原始检测框数
    int  acceptedCount = 0;     // 通过类别过滤的框数
    int  roiCount      = 0;     // 参与判定的 ROI 数

    // ★★ 本帧**通过类别过滤**的框按类别的小计 —— 给「结果统计」页的
    //   「按缺陷类别」用（用户 2026-09-14：「每种缺陷类型的统计……我看见都是空的」）。
    //   以前这一项**根本没有数据源**，统计页那张表是写死的演示数据。
    //   ⚠ 只装 accepted 的框（被过滤掉的框不算"检出的缺陷"），
    //     一台相机一帧通常 0~3 个，构造代价相对同一帧里的图像 clone 可以忽略。
    std::vector<std::pair<std::string, int>> classHits;
};

} // namespace yj
