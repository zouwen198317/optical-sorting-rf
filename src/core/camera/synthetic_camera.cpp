#include "core/camera/camera.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>

#include <opencv2/imgproc.hpp>

#include "core/common.h"
#include "core/frame_pool.h"
#include "core/lease_pool.h"
#include "core/trigger_bus.h"

namespace yj {

namespace {
TriggerBus* g_triggerBus = nullptr;
} // namespace

void setGlobalTriggerBus(TriggerBus* bus) { g_triggerBus = bus; }

namespace {

// 合成相机。
//
// 三种模式走**同一条回调**，上层感知不到区别：
//   连续   —— 按 frameRate 自己走，帧号自增
//   硬触发 —— 挂在脉冲总线上，每来一个脉冲回调一次，带脉冲号
//   软触发 —— 只有 softTrigger() 时才回调一次
//
// 丢帧注入时**帧号照样递增、只是不交付** —— 这正是真实相机丢帧的样子：
// 下一个交上来的帧号会跳号，接收端据此报警。
class SyntheticCamera : public ICamera {
public:
    SyntheticCamera(CameraConfig cfg, SyntheticOptions opt, int index)
        : cfg_(std::move(cfg)), opt_(opt), index_(index), pool_(6) {}

    const CameraConfig& config() const override { return cfg_; }
    void setSink(RawSink sink) override { sink_ = std::move(sink); }

    bool start() override
    {
        if (running_.exchange(true))
            return true;
        quit_.store(false);
        lastTick_.store(0);
        if (leasePool_)
            leasePool_->reopen();
        th_ = std::thread(&SyntheticCamera::loop, this);
        return true;
    }

    void stop() override
    {
        if (!running_.exchange(false))
            return;
        quit_.store(true);

        // ★ 同一个坑第三次了：凡是"会阻塞等待"的地方，停机时都必须先把它唤醒，
        // 否则 join 就是死等。这里采集线程可能正卡在租缓冲上（池子被借空），
        // 所以要先关池子，把 acquire() 叫醒。
        if (leasePool_)
            leasePool_->close();

        if (th_.joinable())
            th_.join();
    }

    bool     isRunning() const override { return running_.load(); }
    uint64_t deliveredFrames() const override { return delivered_.load(); }

    int bufferFreeCount() const override
    {
        return leasePool_ ? leasePool_->freeCount() : -1;
    }
    int bufferCapacity() const override
    {
        return leasePool_ ? leasePool_->capacity() : 0;
    }
    uint64_t bufferStarved() const override
    {
        return leasePool_ ? leasePool_->starvedCount() : 0;
    }

    void softTrigger() override
    {
        // 只对软件触发模式有意义：放行一次
        softPending_.store(true);
    }

    void applyConfig(const CameraConfig& cfg) override
    {
        // 真实实现应转成"控制线程下发"，避免在 SDK 调用中改参数。
        // 这里只需要让运行中的曝光/帧率/模式改动生效。
        std::lock_guard<std::mutex> lk(cfgMtx_);
        cfg_ = cfg;
    }

private:
    CameraConfig cfgSnapshot() const
    {
        std::lock_guard<std::mutex> lk(cfgMtx_);
        return cfg_;
    }

    void loop()
    {
        // 三种模式统一在这里分派；无论是哪种，最后都走 deliver()
        for (;;)
        {
            if (quit_.load())
                break;

            const CameraConfig c = cfgSnapshot();

            if (c.triggerEnabled && !c.softwareTrigger)
            {
                // ---- 硬触发：共用脉冲源，每来一个脉冲各相机回调一次 ----
                //
                // 共用脉冲号当轮次 → 各相机天然对齐，末相机算完时前序结果已在队列里。
                //
                // ⚠ 台架**不模拟工位相位差**（现场相邻相机差几百 ms ~ 1s+）。
                //   原因：相位一旦超过一个周期，"等节拍再睡相位"必然漏掉中间的节拍
                //   （轮次序列变成 T, T+4, T+8…），队首永远对不上。
                //   而真实机器上那 300 深的积压，本质来自"同一轮各相机拍的是**不同的料**"
                //   —— 那是**料的身份**问题，台架里没有料，模拟不出来也不该硬凑。
                //   相位参数（CameraConfig::triggerPhaseUs）真实相机模式下由板卡的
                //   脉冲点位决定，见母工程 a_move_car::SetCameraFunction。
                TriggerBus* bus = g_triggerBus;
                if (bus == nullptr || !bus->running())
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    continue;
                }
                const uint64_t tick = bus->waitNext(lastTick_.load());
                if (tick == 0)
                    continue;   // 总线停了
                lastTick_.store(tick);

                for (int k = 0; k < std::max(1, c.framesPerTrigger); ++k)
                    deliver(tick, c);
            }
            else if (c.triggerEnabled && c.softwareTrigger)
            {
                // ---- 软触发：等放行 ----
                if (!softPending_.exchange(false))
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    continue;
                }
                deliver(0, c);
            }
            else
            {
                // ---- 连续：自己按帧率走 ----
                const int fps = static_cast<int>(c.frameRate > 0 ? c.frameRate : 25.0);
                std::this_thread::sleep_for(
                    std::chrono::microseconds(1000000 / std::max(1, fps)));
                deliver(0, c);
            }
        }
    }

    // 一次"相机回调"：造图 → 交给流水线
    void deliver(uint64_t trigId, const CameraConfig& c)
    {
        const uint64_t n = ++frameCounter_;

        // 丢帧注入：帧号照涨，就是不交
        if (opt_.dropAtFrame >= 0 && n == static_cast<uint64_t>(opt_.dropAtFrame))
            return;
        if (opt_.dropEveryN > 0 && (n % static_cast<uint64_t>(opt_.dropEveryN)) == 0)
            return;

        if (opt_.delayMs > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(opt_.delayMs));

        // 取缓冲。两条路径的差别就是「真零拷贝」的代价所在：
        //   FramePool —— 不够就再分配，永不阻塞（省 malloc，但内存无上限）
        //   LeasePool —— 数量固定，借完就等（模型 SDK 采集缓冲池）
        ImageBufferPtr lease;
        if (opt_.leasePoolSize > 0)
        {
            if (!leasePool_)
                leasePool_ = std::make_unique<LeasePool>(opt_.leasePoolSize,
                                                         c.width, c.height, CV_8UC3);
            lease = leasePool_->acquire();
            if (!lease)
                return;   // 池子关了
        }
        else
        {
            lease = pool_.acquire(c.width, c.height, CV_8UC3);
            if (!lease)
                return;
        }

        // 借出来的缓冲此刻只有我们持有，写是安全的
        paint(FramePool::writable(lease), n, trigId, c);

        RawFrame rf;
        rf.sdkFrameNum = n;
        rf.trigId      = trigId;
        rf.hostNs      = nowNs();
        rf.image       = lease;
        if (sink_)
            sink_(std::move(rf));

        delivered_.fetch_add(1, std::memory_order_relaxed);
    }

    // 静态背景只烘一次：渐变 + 网格。每帧只做一次 copyTo + 画动的东西。
    // 之前每帧画上百条 cv::line，5 路 25fps 下 CPU 抖动足以影响时序测量
    // （实测会把 15ms 的等待抖成 50ms 而误判超时）。
    const cv::Mat& background(int w, int h)
    {
        if (!bg_.empty() && bg_.cols == w && bg_.rows == h)
            return bg_;

        bg_.create(h, w, CV_8UC3);
        for (int y = 0; y < h; ++y)
        {
            const int v = 26 + (y * 22) / (h > 0 ? h : 1);
            bg_.row(y).setTo(cv::Scalar(v, v + 8, v + 12));
        }
        for (int x = 0; x < w; x += 40)
            cv::line(bg_, cv::Point(x, 0), cv::Point(x, h), cv::Scalar(40, 46, 54));
        for (int y = 0; y < h; y += 40)
            cv::line(bg_, cv::Point(0, y), cv::Point(w, y), cv::Scalar(40, 46, 54));
        return bg_;
    }

    void paint(cv::Mat& m, uint64_t n, uint64_t trigId, const CameraConfig& c)
    {
        const int w = m.cols;
        const int h = m.rows;

        background(w, h).copyTo(m);

        // 移动竖条
        const int barX = static_cast<int>((n * 5) % static_cast<uint64_t>(w));
        cv::rectangle(m, cv::Rect(barX, 0, 3, h), cv::Scalar(180, 140, 40), cv::FILLED);

        // 上下弹的圆
        const double phase = static_cast<double>(n % 60) / 60.0;
        const int cy = static_cast<int>((h * 0.5) * (1.0 - std::cos(phase * 6.2831853) * 0.6));
        cv::circle(m, cv::Point(w / 2, std::min(std::max(cy, 30), h - 30)), 22,
                   cv::Scalar(90, 200, 140), cv::FILLED);

        char buf[128];
        std::snprintf(buf, sizeof(buf), "CAM %d   F%llu", index_ + 1,
                      static_cast<unsigned long long>(n));
        cv::putText(m, buf, cv::Point(12, 28), cv::FONT_HERSHEY_SIMPLEX, 0.7,
                    cv::Scalar(230, 235, 240), 2, cv::LINE_AA);

        // 右下角标出采集模式与脉冲号 —— 一眼能看出是连续还是触发
        char mbuf[96];
        if (c.triggerEnabled)
            std::snprintf(mbuf, sizeof(mbuf), "%s T%llu",
                          c.softwareTrigger ? "SOFT" : "HARD",
                          static_cast<unsigned long long>(trigId));
        else
            std::snprintf(mbuf, sizeof(mbuf), "CONT");
        cv::putText(m, mbuf, cv::Point(12, h - 14), cv::FONT_HERSHEY_SIMPLEX, 0.6,
                    cv::Scalar(150, 190, 230), 2, cv::LINE_AA);

        if (c.hasOutput)
        {
            cv::putText(m, "OUTPUT", cv::Point(w - 110, h - 14), cv::FONT_HERSHEY_SIMPLEX, 0.6,
                        cv::Scalar(120, 220, 160), 2, cv::LINE_AA);
        }
    }

    mutable std::mutex  cfgMtx_;
    CameraConfig        cfg_;
    SyntheticOptions    opt_;
    int                 index_;
    cv::Mat             bg_;
    FramePool           pool_;
    std::unique_ptr<LeasePool> leasePool_;   // opt_.leasePoolSize > 0 时才建
    RawSink             sink_;
    std::thread         th_;
    std::atomic<bool>     running_{false};
    std::atomic<bool>     quit_{false};
    std::atomic<bool>     softPending_{false};
    std::atomic<uint64_t> delivered_{0};
    std::atomic<uint64_t> lastTick_{0};
    uint64_t              frameCounter_ = 0;   // 只在 loop 线程里动
};

} // namespace

std::unique_ptr<ICamera> makeSyntheticCamera(const CameraConfig& cfg,
                                             const SyntheticOptions& opt)
{
    static std::atomic<int> s_index{0};
    return std::make_unique<SyntheticCamera>(cfg, opt, s_index.fetch_add(1));
}

} // namespace yj
