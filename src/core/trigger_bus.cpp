#include "core/trigger_bus.h"

#include <chrono>

#include "core/common.h"

namespace yj {

void TriggerBus::setPeriodUs(uint64_t us)
{
    periodUs_.store(us == 0 ? 1 : us);
}

void TriggerBus::start()
{
    if (running_.exchange(true))
        return;
    quit_.store(false);
    tick_.store(0);
    epochNs_.store(nowNs());   // 各相机据此算自己的排程（见 epochNs 的说明）
    th_ = std::thread(&TriggerBus::loop, this);
}

void TriggerBus::stop()
{
    if (!running_.exchange(false))
        return;
    quit_.store(true);
    cv_.notify_all();
    if (th_.joinable())
        th_.join();
}

void TriggerBus::loop()
{
    auto next = std::chrono::steady_clock::now();
    while (!quit_.load())
    {
        next += std::chrono::microseconds(periodUs_.load());
        std::this_thread::sleep_until(next);
        if (quit_.load())
            break;

        {
            std::lock_guard<std::mutex> lk(mtx_);
            tick_.fetch_add(1);
        }
        cv_.notify_all();   // 广播：所有在等的相机**同一时刻**拿到同一个脉冲号
    }
}

uint64_t TriggerBus::waitNext(uint64_t lastSeen)
{
    std::unique_lock<std::mutex> lk(mtx_);
    cv_.wait(lk, [this, lastSeen] {
        return quit_.load() || tick_.load() > lastSeen;
    });
    if (quit_.load())
        return 0;
    return tick_.load();
}

uint64_t TriggerBus::currentTick() const
{
    std::lock_guard<std::mutex> lk(mtx_);
    return tick_.load();
}

} // namespace yj
