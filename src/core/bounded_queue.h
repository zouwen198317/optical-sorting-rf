#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <utility>

namespace yj {

// 有界阻塞队列 —— 这是「背压」的唯一实现点。
//
// 与母工程的关键差别：母工程全链路是无界队列，看着"不丢帧"，
// 实际是延迟无限累积，最后表现为卡死/停机清队列。
// 这里满了就阻塞生产者，把压力如实传导回相机 SDK 回调 ——
// 宁可背压，不要丢帧。
template <typename T>
class BoundedQueue {
public:
    explicit BoundedQueue(size_t capacity) : cap_(capacity == 0 ? 1 : capacity) {}

    BoundedQueue(const BoundedQueue&)            = delete;
    BoundedQueue& operator=(const BoundedQueue&) = delete;

    // 满则阻塞，直到有空间或队列被关闭。返回 false 表示已关闭。
    bool push(T value)
    {
        std::unique_lock<std::mutex> lk(mtx_);
        notFull_.wait(lk, [this] { return closed_ || q_.size() < cap_; });
        if (closed_)
            return false;
        q_.push_back(std::move(value));
        notEmpty_.notify_one();
        return true;
    }

    // ★★ **只留最新**：把还没被取走的旧货清掉，只放这一条，**绝不阻塞**。
    //
    //   用途**只有一个：连续模式**（调试 / 看现场）。
    //   那里算法跟不上出图时，再回头处理 32 帧以前的旧图毫无意义 ——
    //   要的是"当前这一帧"。这是用户 2026-09-12 提的做法。
    //
    //   ⚠⚠ **触发模式（现场生产）绝对不能用它** ——
    //      那是"每颗料都要判"的链路，丢掉中间帧 = 漏检 = 放走缺陷。
    //      调用方（CameraPipeline::onRawFrame）按 `triggerMode_` 分流。
    //
    //   `discarded` 回传这一次丢掉了几条，供上层如实计数
    //   —— 静默丢帧是这个工程最忌讳的事，丢了就必须记出来。
    bool pushLatest(T value, size_t* discarded = nullptr)
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (closed_)
            return false;
        if (discarded)
            *discarded = q_.size();
        q_.clear();                       // 丢掉还没被取走的（正在算的那张不受影响）
        q_.push_back(std::move(value));
        notEmpty_.notify_one();
        return true;
    }

    // 带超时的 push。返回 false：已关闭或超时。
    bool pushFor(T value, uint64_t timeoutMs)
    {
        std::unique_lock<std::mutex> lk(mtx_);
        if (!notFull_.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                               [this] { return closed_ || q_.size() < cap_; }))
            return false;
        if (closed_)
            return false;
        q_.push_back(std::move(value));
        notEmpty_.notify_one();
        return true;
    }

    // 空则阻塞。返回 false 表示已关闭且已排空。
    bool pop(T& out)
    {
        std::unique_lock<std::mutex> lk(mtx_);
        notEmpty_.wait(lk, [this] { return closed_ || !q_.empty(); });
        if (q_.empty())
            return false;
        out = std::move(q_.front());
        q_.pop_front();
        notFull_.notify_one();
        return true;
    }

    bool popFor(T& out, uint64_t timeoutMs)
    {
        std::unique_lock<std::mutex> lk(mtx_);
        if (!notEmpty_.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                                [this] { return closed_ || !q_.empty(); }))
            return false;
        if (q_.empty())
            return false;
        out = std::move(q_.front());
        q_.pop_front();
        notFull_.notify_one();
        return true;
    }

    bool tryPop(T& out)
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (q_.empty())
            return false;
        out = std::move(q_.front());
        q_.pop_front();
        notFull_.notify_one();
        return true;
    }

    // 窥视队首（不弹出）。聚合器要先看各队列队首轮次是否对得上，再决定消不消费。
    bool front(T& out) const
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (q_.empty())
            return false;
        out = q_.front();
        return true;
    }

    // 唤醒所有等待者；之后再 push 返回 false，pop 在排空后返回 false。
    void close()
    {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            closed_ = true;
        }
        notFull_.notify_all();
        notEmpty_.notify_all();
    }

    void reopen()
    {
        std::lock_guard<std::mutex> lk(mtx_);
        closed_ = false;
    }

    void clear()
    {
        std::lock_guard<std::mutex> lk(mtx_);
        q_.clear();
        notFull_.notify_all();
    }

    bool   closed() const { std::lock_guard<std::mutex> lk(mtx_); return closed_; }
    size_t size() const   { std::lock_guard<std::mutex> lk(mtx_); return q_.size(); }
    size_t capacity() const { return cap_; }

private:
    mutable std::mutex      mtx_;   // mutable：front()/size() 是 const 也要锁
    std::condition_variable notFull_;
    std::condition_variable notEmpty_;
    std::deque<T>           q_;
    size_t                  cap_;
    bool                    closed_ = false;
};

} // namespace yj
