#pragma once

#include <cstdint>
#include <mutex>

namespace yj {

// 只记录同一次总判定实际查到的板卡件号。显示端不能分别读两个“最新值”。
// 不参与选票、选件号或停机；没有回读时保留本次归总号并明确标为无效。
class AggregatePieceTrace {
public:
    struct Snapshot {
        uint64_t sequence = 0;
        uint64_t boardPiece = 0;
        uint64_t samples = 0;
        uint64_t mismatches = 0;
        uint64_t epoch = 0; // 复位代次，区分本轮与通道缓存中的旧样本
        bool valid = false;
    };

    void record(uint64_t sequence, uint64_t boardPiece, bool valid)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        value_.sequence = sequence;
        value_.valid = valid;
        value_.boardPiece = valid ? boardPiece : 0;
        ++value_.samples;
        if (valid && sequence != boardPiece)
            ++value_.mismatches;
    }

    Snapshot snapshot() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return value_;
    }

    void clear()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const uint64_t epoch = value_.epoch + 1;
        value_ = Snapshot{};
        value_.epoch = epoch;
    }

private:
    mutable std::mutex mutex_;
    Snapshot value_;
};

} // namespace yj
