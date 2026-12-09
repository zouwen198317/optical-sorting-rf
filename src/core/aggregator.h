#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/bounded_queue.h"
#include "core/pipeline.h"

namespace yj {

// 统计单元。
//
// ★ 用户 2026-09-12 明确：**没有相机同步**。原话——
//   「你不要去做相机同步这个，靠帧来驱动就可以了，每个相机只负责给出图像就好了，
//     其他不要管，也不要什么同步之类。给到图像给计算单元，计算单元计算完毕给出
//     NG/OK 到统计队列就可以了，没有什么同步。」
//
// 结果按相机进入独立 FIFO；末相机完成后，每台 FIFO 只消费当前序号的一条结果归总。
// 队首旧票是迟到结果，弹出丢弃并记录；队首未来票保留，当前轮按缺票处理。
//
//   相机(帧驱动，各拍各的) → 图像 → 计算单元 → NG/OK → 【本相机 FIFO】→ 统计单元
//
// 统计单元：
//   · 带输出相机每算完一帧，触发一次；
//   · 每台 FIFO 只取队首一条，不跳过或跨队列替代；
//   · 一票否决汇总（任一条 NG → 本轮 NG）后交给运控。
//
// 每台 FIFO 保留既有结果容量配置。队列满时阻塞该相机生产端，不静默丢结果。
class Aggregator {
public:
    // 汇总最多带几台相机（诊断数组用；相机槽位本身另有上限，见 core/runtime.h）
    static constexpr int kMaxAggCameras = 16;

    static constexpr int kDefaultTimeoutMs = 20;

    struct Config {
        // 末相机触发归总后，参与相机的当前号最多等待这么久。
        int  timeoutMs      = kDefaultTimeoutMs;
        // 兼容旧产品配置；当前 exact-sequence 缺票路径不会调用 StopSink。
        bool stopOnStall    = true;
    };

    struct RoundResult {
        uint64_t    roundId  = 0;
        bool        ok       = true;
        uint64_t    waitUs   = 0;
        int         consumed = 0;     // 本次消费了几条
        uint64_t    hostNs   = 0;

        ResultState state = ResultState::Invalid;
        std::string reason;
        // ★★ 2026-10-19：本轮**每一台实际用的是哪个标签**（`c1=163 c2=163 …`）。
        //   错位时 `consumed` 依然是 5/5（数的是条数，不是"同一颗"），日志里发现不了；
        //   有了这一栏，`c1=161 … c5=163` 一眼看穿。**只诊断，不参与判定。**
        std::string camLabels;
        // FIFO 序号使用本相机业务帧号，按末相机期望序号精确取票；不替代板卡件号。
        std::vector<uint64_t> cameraSequences; // 0 表示本台缺票；实际序号从 1 起
        std::vector<uint64_t> cameraHeads;     // 本次筛选前的队首；0表示当时队列空
        std::vector<ResultState> cameraStates; // 对应实际取出票；缺票由cameraSequences=0区分
        bool fifoSequenceIssue = false;       // 旧票、大号或缺票，不能因筛选而隐藏
        std::string fifoIssue;
        std::string cameraVoteLabels;         // 实际取出的序号/OK或NG/是否参与，用于逐轮追溯
        int outputCameraIndex = -1;
        uint64_t outputSequence = 0;
        bool sequencesComplete = false;
        bool sequencesMatch = false;
        uint64_t sequenceSpread = 0;
        std::string sequenceLabels; // 每台序号及相对本次归总源的差值
        int         rawTotal      = 0;
        int         acceptedTotal = 0;

        // ★ 本**颗料**里各类别命中数（把本轮消费掉的各相机帧的 classHits 并起来）。
        //   给「结果统计」页按类别统计用。
        std::vector<std::pair<std::string, int>> classHits;
    };

    struct Stats {
        uint64_t triggers       = 0;   // 触发次数
        uint64_t consumed       = 0;   // 累计消费条数
        uint64_t zeroWaitTriggers = 0; // 其中"队列里直接有货、没等"的次数
        uint64_t stalls         = 0;   // 队列空且等超时的次数
        uint64_t maxWaitUs      = 0;
        // ★ 队首序号小于当前期望序号、被识别为迟到票并丢弃的条数。
        uint64_t lateDropped    = 0;
        // ★ 迟到票中状态为 NG/Invalid 的条数。
        uint64_t lateNgDropped  = 0;
        // ★★ 2026-10-19：**缺票**的轮数（这一轮有参与测量的相机没给结果 = 半齐）。
        //   缺票现在会判「没测到」+ 报警，但**不停机**（现场口径：先观察一批），
        //   所以要有一个数让人盯着看：**正常应为 0**。
        uint64_t partials       = 0;
        size_t   queueDepth     = 0;
        // ★ 各台"待用格子"里还压着几条（= 前序工位提前到货、还在等它那一轮）
        size_t   boxDepth[kMaxAggCameras] = {};
        // 兼容现有运行页字段；同步归总没有待处理触发队列，固定为 0。
        size_t   triggerDepth   = 0;
        // ★ 2026-09-21：`pending_` 放不下被丢掉的条数。**原来这是静默的**
        //   （只加了个原子量，从不报），现场"有些相机的结果凭空消失"就可能是它。
        uint64_t overflowed     = 0;
        int      partCams       = 0;   // 参与测量的台数（没勾算法的不算）
        uint64_t neutralInvalid = 0;   // 防御性收到 Invalid 的条数（按 NG 计）
        uint64_t noVoteRounds   = 0;   // "一台有效票都没有"的轮数（判无效那些）
        uint64_t lastRoundId    = 0;
        uint64_t sequenceMismatchRounds = 0; // 含旧票、大号、缺票或消费序号不一致的组数
    };

    using RoundSink = std::function<void(const RoundResult&)>;
    using StopSink  = std::function<void(const std::string& reason)>;

    explicit Aggregator(Config cfg);
    ~Aggregator();

    Aggregator(const Aggregator&)            = delete;
    Aggregator& operator=(const Aggregator&) = delete;

    // 每台流水线只写自己的 FIFO。容量在流水线启动前配置。
    void setCameraQueueCapacity(int cameraIndex, size_t capacity);
    bool submitCameraResult(int cameraIndex, ProcessedResult&& result);
    size_t cameraQueueDepth(int cameraIndex) const;

    // 一次触发最多取几条 —— 正常就是相机数（每台每帧各出一条）。
    void setBatchSize(int n) { batchSize_ = n < 1 ? 1 : n; }

    void start();
    void stop();

    // 未启用算法的结果照取照清，但不计票；全未启用时总结果为 OK。
    // 参与相机的 Invalid 按 NG 处理，连续发生保留原有报警。
    void setParticipation(const uint8_t* mask, int n);
    // 生产触发要求齐票；连续调试允许按已收到的票判定。
    void setIgnoreIncomplete(bool v) { ignoreIncomplete_.store(v); }
    bool ignoreIncomplete() const { return ignoreIncomplete_.load(); }

    // 末相机算完一帧时由流水线工作线程调用；本调用内同步归总并发出总结果。
    void onFrameDone(int cameraIndex, uint64_t roundId);

    void setRoundSink(RoundSink s) { sink_ = std::move(s); }
    void setStopSink(StopSink s)   { stopSink_ = std::move(s); }

    Stats  stats() const;
    Config config() const { return {timeoutMs_.load(), stopOnStall_}; }
    void   setTimeoutMs(int ms) { timeoutMs_.store(ms < 0 ? 0 : ms); }
    void   setStopOnStall(bool v) { stopOnStall_ = v; }
    // 是否要求所有参与相机都交齐当前号。
    void setRequireComplete(bool v) { requireComplete_.store(v); }
    bool requireComplete() const { return requireComplete_.load(); }
    void   resetStats();

    void resetStop() { stopLatched_.store(false); }
    bool stopLatched() const { return stopLatched_.load(); }

private:
    void aggregateNow(int cameraIndex, uint64_t roundId);
    void dumpStall(uint64_t roundId, uint64_t waitedUs);
    // 每台相机一个有界 FIFO；按当前期望序号筛选，丢弃旧票，保留未来票。
    void ensureCameraQueues(size_t n);
    struct CameraTicket {
        ProcessedResult result;
        uint64_t sequence = 0;
    };
    std::vector<std::unique_ptr<BoundedQueue<CameraTicket>>> cameraQueues_;
    std::atomic<uint64_t> sequenceMismatchRounds_{0};
    mutable std::mutex queueMutex_;
    mutable std::mutex resetMutex_;
    // ★ 参与位 / 记账（见 setParticipation 的说明）
    std::vector<uint8_t>  camPart_;       // 1 = 参与测量；0 = 没勾算法（当 OK，不计票）
    std::vector<uint32_t> camBadStreak_;  // 连续"算不出/没结果"的颗数（报警用）
    int                   partCount_ = 0; // 真正参与测量的台数
    std::atomic<bool>     ignoreIncomplete_{false};
    std::atomic<uint64_t> neutralInvalid_{0};   // 防御性收到 Invalid 的条数（诊断）
    std::atomic<uint64_t> noVote_{0};           // "一台有效票都没有"的轮数（诊断）
    std::atomic<uint64_t> overflowed_{0};   // 收不下被丢了几条（诊断，**并写日志**）

    std::atomic<int>     timeoutMs_;
    bool                 stopOnStall_;
    std::mutex           resultWaitMutex_;
    std::condition_variable resultArrived_;
    uint64_t             resultGeneration_ = 0;
    int                     batchSize_ = 1;

    std::atomic<bool> running_{false};
    std::atomic<bool> stopLatched_{false};

    RoundSink sink_;
    StopSink  stopSink_;

    std::atomic<uint64_t> triggersCount_{0};
    std::atomic<uint64_t> consumed_{0};
    std::atomic<uint64_t> zeroWait_{0};
    std::atomic<uint64_t> stalls_{0};
    std::atomic<uint64_t> maxWaitUs_{0};
    std::atomic<uint64_t> lastRoundId_{0};
    // ★ "半齐"次数（这一轮只等到一部分相机）—— 与 `stalls`（一条都没等到）分开记，
    //   因为处置不同：stalls 是"计算单元整体没产出"，半齐是"某台比这一轮慢"。
    std::atomic<uint64_t> partials_{0};
    // ★ 「已判过的旧轮次」被清掉几条（一票否决提前判 ⇒ 剩下的相机晚到的那几条，见 .cpp）。
    //   兼容旧 UI 字段；FIFO 模式不丢旧轮结果，恒为 0。
    std::atomic<uint64_t> lateDropped_{0};
    // ★★ 2026-10-19：上面那堆里**是 NG** 的条数（>0 = 放走了缺陷）。
    std::atomic<uint64_t> lateNgDropped_{0};
    std::atomic<bool>     requireComplete_{true};
};

} // namespace yj
