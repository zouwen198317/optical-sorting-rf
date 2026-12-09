#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "core/aggregator.h"
#include "core/alarm.h"
#include "motion/motion_board.h"

namespace yj {

// 观察过滤前队首及实际消费票；异常首页提示，返回原因仅申请正常停机，不锁归总。
class ResultSequenceMonitor {
public:
    struct Snapshot {
        bool cameraStopEnabled = false;
        bool boardStopEnabled = false;
        bool stopRequested = false;
        bool hasRound = false;
        uint64_t sequence = 0;
        int outputCamera = -1;
        std::vector<uint64_t> cameras;
        std::vector<uint64_t> heads;
        std::vector<ResultState> cameraStates;
        std::string lastFifoIssue;
        std::string stoppedQueueIssue;
        bool complete = false;
        bool match = false;
        uint64_t spread = 0;
        uint64_t cameraMismatches = 0;
        uint64_t boardMismatches = 0;
        std::string firstCameraIssue;
        std::string firstBoardIssue;
        std::string stopReason;
    };
    void setCameraStop(bool enabled)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.cameraStopEnabled = enabled;
    }
    void setBoardStop(bool enabled)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.boardStopEnabled = enabled;
    }
    Snapshot snapshot() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_;
    }
    void reset(uint64_t previousBoardEpoch, uint64_t previousMismatches = 0,
               uint64_t previousSamples = ~0ULL)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool cameraEnabled = state_.cameraStopEnabled;
        const bool boardEnabled = state_.boardStopEnabled;
        state_ = Snapshot{};
        state_.cameraStopEnabled = cameraEnabled;
        state_.boardStopEnabled = boardEnabled;
        ignoredBoardEpoch_ = previousBoardEpoch;
        ignoredBoardSamples_ = previousSamples;
        seenBoardEpoch_ = previousBoardEpoch;
        seenBoardMismatches_ = previousMismatches;
    }
    std::string recordRound(const Aggregator::RoundResult& round)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.hasRound = true;
        state_.sequence = round.outputSequence;
        state_.outputCamera = round.outputCameraIndex;
        state_.cameras = round.cameraSequences;
        state_.heads = round.cameraHeads;
        state_.cameraStates = round.cameraStates;
        state_.lastFifoIssue = round.fifoIssue;
        state_.complete = round.sequencesComplete;
        state_.match = round.sequencesMatch;
        state_.spread = round.sequenceSpread;
        if (!round.fifoSequenceIssue && round.sequencesComplete && round.sequencesMatch)
            return {};
        ++state_.cameraMismatches;
        const std::string reason = "相机FIFO序号不一致：归总号 " +
            std::to_string(round.outputSequence) + "；" +
            (round.fifoIssue.empty() ? round.sequenceLabels : round.fifoIssue);
        // 正常Aggregator路径已发布含实际取票的首页告警；兼容手工/旧来源也不能漏报。
        if (!round.fifoSequenceIssue)
        {
            g_alarms.raise(AlarmKind::RoundMismatch, -1, reason);
            coreLog(("[FIFO异常] " + reason).c_str());
        }
        if (state_.firstCameraIssue.empty())
            state_.firstCameraIssue = reason;
        return requestStop(state_.cameraStopEnabled, reason);
    }
    std::string recordBoard(const BoardStatus& board)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // 新开始/清零前缓存的旧状态不能触发停机；旧宿主没有代次时不猜。
        if (board.blowMode != 0 || board.aggregatePairEpoch == 0 ||
            (board.aggregatePairEpoch == ignoredBoardEpoch_ &&
             board.aggregatePairSamples <= ignoredBoardSamples_) || board.aggregatePairSamples == 0)
            return {};
        if (seenBoardEpoch_ != board.aggregatePairEpoch)
        {
            seenBoardEpoch_ = board.aggregatePairEpoch;
            seenBoardMismatches_ = 0;
        }
        const bool newMismatch = board.aggregatePairMismatches > seenBoardMismatches_;
        seenBoardMismatches_ = board.aggregatePairMismatches;
        state_.boardMismatches = board.aggregatePairMismatches;
        if (!newMismatch)
            return {};
        // 最新一组可能已恢复相等；累计数保留250ms发布间隔中的不一致。
        const std::string reason = "归总号与板卡件号不一致：本轮累计 " +
            std::to_string(board.aggregatePairMismatches) + " 次；最近归总号 " +
            std::to_string(board.aggregateSequence) + "，对应板卡号 " +
            (board.aggregatePieceValid ? std::to_string(board.aggregateBoardPiece) : "未回读");
        if (state_.firstBoardIssue.empty())
            state_.firstBoardIssue = reason;
        g_alarms.raise(AlarmKind::RoundMismatch, -1,
            reason + "；建议停机检查；清报警不能校正件号；仅首页告警，是否正常停机由勾选控制");
        coreLog(("[板卡件号异常] " + reason).c_str());
        return requestStop(state_.boardStopEnabled, reason);
    }

    // 只在停机尾料处理结束且生产线程退出后调用，不能拿运行中的正常前序积压报警。
    void recordStoppedQueues(int outputCamera, const std::vector<uint64_t>& received,
                             const std::vector<uint64_t>& frameDepths,
                             const std::vector<uint64_t>& resultDepths)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (outputCamera < 0 || static_cast<size_t>(outputCamera) >= received.size()) return;
        const uint64_t reference = received[static_cast<size_t>(outputCamera)];
        bool issue = false;
        std::string details;
        for (size_t ci = 0; ci < received.size(); ++ci)
        {
            const uint64_t frames = ci < frameDepths.size() ? frameDepths[ci] : 0;
            const uint64_t results = ci < resultDepths.size() ? resultDepths[ci] : 0;
            issue = issue || received[ci] != reference || frames != 0 || results != 0;
            if (!details.empty()) details += "；";
            details += "相机" + std::to_string(ci + 1) + "收帧=" + std::to_string(received[ci]) +
                "，差=" + (received[ci] >= reference ? "+" : "-") +
                std::to_string(received[ci] >= reference ? received[ci] - reference : reference - received[ci]) +
                "，图像待处理=" + std::to_string(frames) + "，结果FIFO剩余=" + std::to_string(results);
        }
        if (!issue) return;
        state_.stoppedQueueIssue = "停机收尾未对齐：末输出相机" + std::to_string(outputCamera + 1) +
            "收帧=" + std::to_string(reference) + "；" + details +
            "；请检查额外帧、未完成计算或尾料是否走完；清报警不修复，下一次开始将统一清零";
        g_alarms.raise(AlarmKind::RoundMismatch, -1, state_.stoppedQueueIssue);
        coreLog(("[FIFO收尾核对] " + state_.stoppedQueueIssue).c_str());
    }

private:
    // 仅防止重复申请；后续仍更新诊断、消费FIFO、发送归总结果。
    std::string requestStop(bool enabled, const std::string& reason)
    {
        if (!enabled || state_.stopRequested)
            return {};
        state_.stopRequested = true;
        state_.stopReason = reason;
        return reason;
    }
    mutable std::mutex mutex_;
    Snapshot state_;
    uint64_t ignoredBoardEpoch_ = 0;
    uint64_t ignoredBoardSamples_ = ~0ULL;
    uint64_t seenBoardEpoch_ = 0;
    uint64_t seenBoardMismatches_ = 0;
};

} // namespace yj
