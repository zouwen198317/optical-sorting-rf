#pragma once

#include <algorithm>
#include <mutex>
#include <vector>

#include "core/frame.h"

namespace yj {

// 帧缓冲池：相同尺寸/类型的缓冲反复使用，避免每帧 new/delete。
// 缓冲用引用计数共享；最后一个持有者释放时自动归还池子。
//
// 注意生命周期：池必须先于所有 ImageBufferPtr 存活。
// 本工程里池挂在 Runtime 上，Runtime 活得比流水线长，满足这个前提。
class FramePool {
public:
    explicit FramePool(size_t maxCached = 32) : maxCached_(maxCached) {}
    ~FramePool() = default;

    FramePool(const FramePool&)            = delete;
    FramePool& operator=(const FramePool&) = delete;

    // 取一个至少 w×h、类型为 type 的缓冲，内容未清零。
    ImageBufferPtr acquire(int w, int h, int type)
    {
        ImageBuffer buf;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (auto it = free_.begin(); it != free_.end(); ++it)
            {
                if (it->mat.cols == w && it->mat.rows == h && it->mat.type() == type)
                {
                    buf = std::move(*it);
                    free_.erase(it);
                    break;
                }
            }
        }
        if (buf.mat.empty())
        {
            buf.mat.create(h, w, type);
            buf.width    = w;
            buf.height   = h;
            buf.channels = buf.mat.channels();
        }

        FramePool* self = this;
        ImageBuffer* raw = new ImageBuffer(std::move(buf));
        return ImageBufferPtr(raw, [self](const ImageBuffer* p) {
            self->recycle(const_cast<ImageBuffer*>(p));
        });
    }

    // 共享同一份缓冲的只读视图（不拷贝像素）
    static ImageBufferPtr share(const ImageBufferPtr& src) { return src; }

    // 生产者侧使用：取刚 acquire 出来的缓冲并拿到可写 Mat。
    // 刚从池里取出的缓冲引用计数为 1（只有调用者持有），此时写是安全的；
    // 一旦交出去（sink 或下游），就必须当只读看待。
    static cv::Mat& writable(const ImageBufferPtr& lease)
    {
        return const_cast<cv::Mat&>(lease->mat);
    }

    size_t cached() const { std::lock_guard<std::mutex> lk(mtx_); return free_.size(); }

private:
    void recycle(ImageBuffer* p)
    {
        if (p == nullptr)
            return;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (free_.size() < maxCached_)
                free_.push_back(std::move(*p));
        }
        delete p;
    }

    mutable std::mutex       mtx_;
    std::vector<ImageBuffer> free_;
    size_t                   maxCached_;
};

} // namespace yj
