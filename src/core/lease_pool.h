#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <vector>

#include <opencv2/core.hpp>

#include "core/frame.h"

namespace yj {

// 定长缓冲池 —— 模型的正是**厂商 SDK 的采集缓冲池**。
//
// 与 FramePool 的区别：
//   FramePool  —— 缓冲不够就再分配一个，永不阻塞；只是省掉重复 malloc。
//   LeasePool  —— 缓冲**数量固定、一个不多**；池子空了 acquire() 就阻塞。
//
// 为什么要这个：真零拷贝的取图路径里，相机的帧直接躺在 SDK 自己的缓冲里，
// 我们只是"借"（lease）出来。SDK 的缓冲数就那么几个（常见 1~3），
// 借完不还，相机就没地方写下一帧 —— 于是**池深成了背压的物理上限**。
// 这不是设计缺陷，是物理事实：处理必须快于帧率，否则再好的架构也救不回来。
class LeasePool {
public:
    // count 个 w×h/type 的缓冲，一次性分配好
    LeasePool(int count, int w, int h, int type)
    {
        if (count < 1)
            count = 1;
        capacity_ = count;
        slots_.resize(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i)
        {
            Slot& s = slots_[static_cast<size_t>(i)];
            s.buf.mat.create(h, w, type);
            s.buf.width    = w;
            s.buf.height   = h;
            s.buf.channels = s.buf.mat.channels();
            s.free = true;
        }
    }

    LeasePool(const LeasePool&)            = delete;
    LeasePool& operator=(const LeasePool&) = delete;

    // 借一个空闲缓冲；没有就阻塞，直到有人还回来（或池子关闭）。
    // 返回空表示池子已关闭。
    ImageBufferPtr acquire()
    {
        std::unique_lock<std::mutex> lk(mtx_);
        if (!closed_ && !anyFree())
            starved_.fetch_add(1);   // 池子被借空 —— 处理跟不上帧率了
        cv_.wait(lk, [this] { return closed_ || anyFree(); });
        return takeLocked();
    }

    ImageBufferPtr acquireFor(uint64_t timeoutMs)
    {
        std::unique_lock<std::mutex> lk(mtx_);
        if (!cv_.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                          [this] { return closed_ || anyFree(); }))
            return nullptr;   // 超时：池子被借空且没人还
        return takeLocked();
    }

    int capacity() const { return capacity_; }

    int freeCount() const
    {
        std::lock_guard<std::mutex> lk(mtx_);
        int n = 0;
        for (const Slot& s : slots_)
            if (s.free)
                ++n;
        return n;
    }

    // 等待归还却始终等不到的次数（说明处理跟不上帧率）
    uint64_t starvedCount() const { return starved_.load(); }

    void close()
    {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            closed_ = true;
        }
        cv_.notify_all();
    }

    void reopen()
    {
        std::lock_guard<std::mutex> lk(mtx_);
        closed_ = false;
    }

private:
    struct Slot {
        ImageBuffer buf;
        bool        free = true;
    };

    bool anyFree() const
    {
        for (const Slot& s : slots_)
            if (s.free)
                return true;
        return false;
    }

    ImageBufferPtr takeLocked()
    {
        if (closed_)
            return nullptr;

        for (size_t i = 0; i < slots_.size(); ++i)
        {
            Slot& s = slots_[i];
            if (!s.free)
                continue;

            s.free = false;
            LeasePool* self = this;
            const size_t idx = i;

            // 包一层：最后一个引用释放时把槽位标回空闲。
            // 这里不复制像素 —— mat 直接复用槽位里那块内存。
            ImageBuffer* raw = new ImageBuffer();
            raw->mat        = s.buf.mat;          // 共享同一块像素内存（cv::Mat 本身是引用计数）
            raw->width      = s.buf.width;
            raw->height     = s.buf.height;
            raw->channels   = s.buf.channels;
            raw->onRelease  = [self, idx] { self->giveBack(idx); };

            return ImageBufferPtr(raw, [](const ImageBuffer* p) { delete p; });
        }
        return nullptr;
    }

    void giveBack(size_t idx)
    {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (idx < slots_.size())
                slots_[idx].free = true;
        }
        cv_.notify_one();
    }

    mutable std::mutex      mtx_;
    std::condition_variable cv_;
    std::vector<Slot>       slots_;
    int                     capacity_ = 0;
    bool                    closed_   = false;
    std::atomic<uint64_t>   starved_{0};
};

} // namespace yj
