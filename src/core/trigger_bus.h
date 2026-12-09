#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace yj {

// 转盘节拍源（硬触发的时间基准）。
//
// ⚠ 它不是"所有相机同时拍"的广播。现场是**每台相机在自己的工位单独触发**，
//   由运控按工位设脉冲点位（母工程 a_move_car::SetCameraFunction）。
//   这个类只提供**共用的周期**——也就是转盘的节拍，因为所有相机都挂在同一个
//   编码器上，转盘快就一起快、慢就一起慢。
//
//   每台相机在此基础上**再叠自己的相位偏移**：料先到 1 号工位、后到末工位，
//   所以 1 号相机的触发相位最靠前。结果是同一轮里前序相机的结果天然先到，
//   末相机算完时它们早在队列里了 —— 这就是"末相机不等待"的物理由来。
//
// 周期共用、相位各异的另一个好处：万一某台相机掉了一轮，
// 它的相位不会跟着漂，后面能自愈；母工程靠各算法各自 ++ 的写法做不到这点。
class TriggerBus {
public:
    TriggerBus() = default;
    ~TriggerBus() { stop(); }

    TriggerBus(const TriggerBus&)            = delete;
    TriggerBus& operator=(const TriggerBus&) = delete;

    void setPeriodUs(uint64_t us);
    uint64_t periodUs() const { return periodUs_.load(); }

    void start();
    void stop();
    bool running() const { return running_.load(); }

    // 等到一个比 lastSeen 更新的脉冲，返回它的编号（从 1 开始）。
    // 停机时返回 0。
    uint64_t waitNext(uint64_t lastSeen);

    uint64_t currentTick() const;

    // 本源的起始时刻（ns，steady_clock 基准）。
    // 各相机用它 + 自己的相位算出**自己的**触发排程：
    //   fireTime(k) = epoch + phase + k * period
    // 这样每台每周期各触发一次、相位互不相同，而相位可以很大
    // （现场是几百 ms ~ 1s+），不会因为"等节拍再睡相位"而漏掉中间的节拍。
    uint64_t epochNs() const { return epochNs_.load(); }

private:
    void loop();

    std::atomic<uint64_t> periodUs_{40000};   // 默认 40ms ≈ 25 个工位/秒
    std::atomic<uint64_t> tick_{0};
    std::atomic<uint64_t> epochNs_{0};
    std::atomic<bool>     quit_{false};
    std::atomic<bool>     running_{false};

    mutable std::mutex      mtx_;
    std::condition_variable cv_;
    std::thread             th_;
};

} // namespace yj
