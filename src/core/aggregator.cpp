#include "core/aggregator.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>

#include "core/alarm.h"
#include "core/common.h"

namespace yj {

Aggregator::Aggregator(Config cfg)
    : timeoutMs_(std::max(0, cfg.timeoutMs)), stopOnStall_(cfg.stopOnStall)
{}

Aggregator::~Aggregator()
{
    stop();
}

void Aggregator::ensureCameraQueues(size_t n)
{
    n = std::min(n, static_cast<size_t>(kMaxAggCameras));
    std::lock_guard<std::mutex> lock(queueMutex_);
    while (cameraQueues_.size() < n)
        cameraQueues_.emplace_back(new BoundedQueue<CameraTicket>(300));
}

void Aggregator::setCameraQueueCapacity(int cameraIndex, size_t capacity)
{
    if (cameraIndex < 0 || cameraIndex >= kMaxAggCameras)
        return;
    ensureCameraQueues(static_cast<size_t>(cameraIndex + 1));
    std::lock_guard<std::mutex> lock(queueMutex_);
    auto& queue = cameraQueues_[static_cast<size_t>(cameraIndex)];
    if (queue->size() == 0 && queue->capacity() != capacity)
    {
        queue.reset(new BoundedQueue<CameraTicket>(capacity));
    }
}

bool Aggregator::submitCameraResult(int cameraIndex, ProcessedResult&& result)
{
    if (cameraIndex < 0 || cameraIndex >= kMaxAggCameras)
        return false;
    ensureCameraQueues(static_cast<size_t>(cameraIndex + 1));
    BoundedQueue<CameraTicket>* queue = nullptr;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        queue = cameraQueues_[static_cast<size_t>(cameraIndex)].get();
    }
    result.cameraIndex = cameraIndex;
    CameraTicket ticket;
    // 编号在接收生产帧时已经生成，图像、判定和 FIFO 共用，不再入队另计一次。
    ticket.sequence = result.frameId;
    ticket.result = std::move(result);
    if (!queue->push(std::move(ticket)))
        return false;
    {
        std::lock_guard<std::mutex> lock(resultWaitMutex_);
        ++resultGeneration_;
    }
    resultArrived_.notify_one();
    return true;
}

size_t Aggregator::cameraQueueDepth(int cameraIndex) const
{
    std::lock_guard<std::mutex> lock(queueMutex_);
    if (cameraIndex < 0 || static_cast<size_t>(cameraIndex) >= cameraQueues_.size())
        return 0;
    return cameraQueues_[static_cast<size_t>(cameraIndex)]->size();
}

void Aggregator::start()
{
    if (running_.exchange(true))
        return;
    std::lock_guard<std::mutex> resetLock(resetMutex_);
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        for (auto& queue : cameraQueues_)
        {
            queue->clear();
            queue->reopen();
        }
        sequenceMismatchRounds_.store(0);
    }
}

void Aggregator::stop()
{
    {
        std::lock_guard<std::mutex> lock(resultWaitMutex_);
        if (!running_.exchange(false))
            return;
    }
    resultArrived_.notify_one();
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        for (auto& queue : cameraQueues_)
            queue->close();
    }
}

void Aggregator::onFrameDone(int cameraIndex, uint64_t roundId)
{
    if (!running_.load())
        return;
    aggregateNow(cameraIndex, roundId);
}

void Aggregator::setParticipation(const uint8_t* mask, int n)
{
    n = std::max(0, std::min(n, kMaxAggCameras));
    ensureCameraQueues(static_cast<size_t>(n));
    camPart_.assign(static_cast<size_t>(n), 1);
    partCount_ = 0;
    for (int i = 0; i < n; ++i)
    {
        camPart_[static_cast<size_t>(i)] = (mask == nullptr || mask[i] != 0) ? 1 : 0;
        partCount_ += camPart_[static_cast<size_t>(i)] != 0 ? 1 : 0;
    }
    camBadStreak_.assign(static_cast<size_t>(n), 0);
}

void Aggregator::aggregateNow(int cameraIndex, uint64_t roundId)
{
    std::lock_guard<std::mutex> resetLock(resetMutex_);
    if (!running_.load() || stopLatched_.load())
        return;
    const uint64_t startedNs = nowNs();
    triggersCount_.fetch_add(1);
    lastRoundId_.store(roundId);

    const size_t nCams = std::min(static_cast<size_t>(batchSize_ < 1 ? 1 : batchSize_),
                                  static_cast<size_t>(kMaxAggCameras));
    // 末相机完成时，它的业务帧号就是当前要归总的物料号。
    // 生产帧从 1 起；roundId=0 只保留给旧测试/兼容调用，此时从末相机队首取本轮号。
    uint64_t expectedSequence = roundId;
    if (expectedSequence == 0 && cameraIndex >= 0 && static_cast<size_t>(cameraIndex) < nCams)
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (static_cast<size_t>(cameraIndex) < cameraQueues_.size())
        {
            CameraTicket outputHead;
            if (cameraQueues_[static_cast<size_t>(cameraIndex)]->front(outputHead))
                expectedSequence = outputHead.sequence;
        }
    }
    std::vector<ProcessedResult> batch;
    batch.reserve(nCams);
    std::vector<uint8_t> have(nCams, 0);
    std::vector<uint64_t> labels(nCams, ~0ULL);
    std::vector<uint64_t> sequences(nCams, 0);
    std::vector<uint64_t> heads(nCams, 0);
    std::vector<ResultState> states(nCams, ResultState::Invalid);
    std::string fifoIssue;
    const auto noteIssue = [&](size_t ci, const std::string& detail) {
        if (!fifoIssue.empty()) fifoIssue += "；";
        fifoIssue += "相机" + std::to_string(ci + 1) + "：" + detail;
    };
    std::vector<uint8_t> future(nCams, 0);
    const auto scanMissing = [&]() {
        for (size_t ci = 0; ci < nCams; ++ci)
        {
            if (have[ci])
                continue;
            BoundedQueue<CameraTicket>* queue = nullptr;
            {
                std::lock_guard<std::mutex> lock(queueMutex_);
                if (ci < cameraQueues_.size())
                    queue = cameraQueues_[ci].get();
            }
            if (queue == nullptr)
                continue;
            CameraTicket originalHead;
            const bool hadHead = queue->front(originalHead);
            if (hadHead && heads[ci] == 0)
                heads[ci] = originalHead.sequence;
            // 只消费“当前轮次”的精确序号：旧票弹出丢弃，当前票消费，未来票保留。
            // 这样相机4迟到的 44762 不会被错误挂到 44763 轮。
            CameraTicket ticket;
            bool gotTicket = false;
            CameraTicket head = std::move(originalHead);
            bool hasHead = hadHead;
            while (hasHead)
            {
                if (expectedSequence != 0 && head.sequence < expectedSequence)
                {
                    CameraTicket stale;
                    if (!queue->tryPop(stale))
                        break;
                    lateDropped_.fetch_add(1);
                    if (stale.result.state != ResultState::Ok)
                        lateNgDropped_.fetch_add(1);
                    char message[320];
                    std::snprintf(message, sizeof(message),
                                  "[归总] 丢弃相机%zu迟到结果：FIFO序号=%llu，当前期望=%llu，状态=%s",
                                  ci + 1,
                                  static_cast<unsigned long long>(stale.sequence),
                                  static_cast<unsigned long long>(expectedSequence),
                                  stale.result.state == ResultState::Ok ? "OK" : "NG/Invalid");
                    coreLog(message);
                    noteIssue(ci, "丢弃旧票=" + std::to_string(stale.sequence) +
                              "，期望=" + std::to_string(expectedSequence) +
                              "，旧票判定=" + (stale.result.state == ResultState::Ok ? "OK" : "NG"));
                    hasHead = queue->front(head);
                    continue;
                }
                if (expectedSequence != 0 && head.sequence > expectedSequence)
                {
                    future[ci] = 1;
                    noteIssue(ci, "队首大号=" + std::to_string(head.sequence) +
                              "，期望=" + std::to_string(expectedSequence) + "，保留未来票，本轮缺票");
                    break;
                }
                gotTicket = queue->tryPop(ticket);
                break;
            }
            if (!gotTicket)
                continue;
            sequences[ci] = ticket.sequence;
            states[ci] = ticket.result.state;
            ProcessedResult result = std::move(ticket.result);
            result.image.reset();
            labels[ci] = result.roundId;
            have[ci] = 1;
            if (result.state == ResultState::Invalid)
            {
                neutralInvalid_.fetch_add(1);
                if (ci < camBadStreak_.size())
                {
                    ++camBadStreak_[ci];
                    if (camBadStreak_[ci] == 3 || (camBadStreak_[ci] % 50) == 0)
                    {
                        char message[288];
                        std::snprintf(message, sizeof(message),
                                       "[汇总] ★相机%u 连续 %u 颗没有判定（本该是 OK/NG，不该出现第三种）—— 已按 NG 计，请查这一台（原因：%s）",
                                       static_cast<unsigned int>(ci + 1),
                                       static_cast<unsigned int>(camBadStreak_[ci]),
                                      result.reason.empty() ? "-" : result.reason.c_str());
                        coreLog(message);
                        g_alarms.raise(AlarmKind::InferError, static_cast<int>(ci), message);
                    }
                }
            }
            else if (ci < camBadStreak_.size())
            {
                camBadStreak_[ci] = 0;
            }
            batch.push_back(std::move(result));
        }
    };

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeoutMs_.load());
    std::unique_lock<std::mutex> waitLock(resultWaitMutex_);
    uint64_t observedGeneration = resultGeneration_;
    waitLock.unlock();
    scanMissing();
    bool waited = false;
    for (;;)
    {
        bool shouldWait = false;
        for (size_t ci = 0; ci < nCams; ++ci)
        {
            const bool participating = ci >= camPart_.size() || camPart_[ci] != 0;
            if (participating && !have[ci] && !future[ci])
            {
                shouldWait = true;
                break;
            }
        }
        if (!shouldWait || !running_.load() || std::chrono::steady_clock::now() >= deadline)
            break;

        waitLock.lock();
        waited = waited || resultGeneration_ == observedGeneration;
        const bool changed = resultArrived_.wait_until(waitLock, deadline, [&]() {
            return resultGeneration_ != observedGeneration || !running_.load();
        });
        observedGeneration = resultGeneration_;
        waitLock.unlock();
        if (!changed || !running_.load())
            break;
        // 按重扫结果报告 FIFO 异常，旧票丢弃仍由日志和计数保留。
        fifoIssue.clear();
        scanMissing();
    }
    if (!running_.load())
        return;

    const uint64_t elapsedUs = (nowNs() - startedNs) / 1000ULL;
    uint64_t prev = maxWaitUs_.load();
    while (elapsedUs > prev && !maxWaitUs_.compare_exchange_weak(prev, elapsedUs)) {}
    if (!waited)
        zeroWait_.fetch_add(1);

    std::string missingCameras;
    for (size_t ci = 0; ci < nCams; ++ci)
    {
        const bool participating = ci >= camPart_.size() || camPart_[ci] != 0;
        if (participating && !have[ci])
            missingCameras += (missingCameras.empty() ? "" : ",") + std::to_string(ci + 1);
        if (!have[ci] && !future[ci])
            noteIssue(ci, "FIFO未取到当前票，期望=" + std::to_string(expectedSequence));
    }
    const bool incomplete = !missingCameras.empty();
    if (incomplete)
    {
        partials_.fetch_add(1);
        if (batch.empty())
        {
            stalls_.fetch_add(1);
            dumpStall(roundId, elapsedUs);
        }
    }

    RoundResult rr;
    rr.roundId = roundId;
    rr.waitUs = elapsedUs;
    rr.hostNs = nowNs();
    rr.consumed = static_cast<int>(batch.size());
    rr.cameraSequences = std::move(sequences);
    rr.cameraHeads = std::move(heads);
    rr.cameraStates = std::move(states);
    rr.outputCameraIndex = cameraIndex;
    rr.outputSequence = expectedSequence;
    rr.fifoIssue = std::move(fifoIssue);
    rr.fifoSequenceIssue = !rr.fifoIssue.empty() || batch.size() != nCams;
    uint64_t minSequence = ~0ULL;
    uint64_t maxSequence = 0;
    rr.sequencesComplete = batch.size() == nCams;
    for (size_t ci = 0; ci < nCams; ++ci)
    {
        const uint64_t sequence = rr.cameraSequences[ci];
        if (ci != 0)
            rr.sequenceLabels += " ";
        rr.sequenceLabels += "c" + std::to_string(ci + 1) + "=";
        if (sequence == 0)
        {
            rr.sequenceLabels += "-";
            continue;
        }
        minSequence = std::min(minSequence, sequence);
        maxSequence = std::max(maxSequence, sequence);
        rr.sequenceLabels += std::to_string(sequence) + "(差=";
        if (rr.outputSequence == 0)
            rr.sequenceLabels += "?";
        else if (sequence >= rr.outputSequence)
            rr.sequenceLabels += "+" + std::to_string(sequence - rr.outputSequence);
        else
            rr.sequenceLabels += "-" + std::to_string(rr.outputSequence - sequence);
        rr.sequenceLabels += ")";
    }
    rr.sequenceSpread = maxSequence == 0 ? 0 : maxSequence - minSequence;
    rr.sequencesMatch = rr.sequencesComplete && rr.sequenceSpread == 0;
    if (rr.fifoSequenceIssue || !rr.sequencesMatch)
        sequenceMismatchRounds_.fetch_add(1);
    // 只记录实际出队票，不用界面“最新一帧”的状态替代；未启用算法仍标明不参与。
    for (size_t ci = 0; ci < nCams; ++ci)
    {
        if (ci != 0) rr.cameraVoteLabels += " ";
        rr.cameraVoteLabels += "c" + std::to_string(ci + 1) + "=";
        if (!have[ci]) rr.cameraVoteLabels += "缺票";
        else rr.cameraVoteLabels += std::to_string(rr.cameraSequences[ci]) + ":" +
            (rr.cameraStates[ci] == ResultState::Ok ? "OK" : "NG");
        if (ci < camPart_.size() && camPart_[ci] == 0) rr.cameraVoteLabels += "(不参与)";
    }
    if (rr.fifoSequenceIssue)
    {
        const std::string message = "归总号 " + std::to_string(expectedSequence) +
            " FIFO异常：" + rr.fifoIssue + "；实际取票：" + rr.cameraVoteLabels +
            "；仅首页软件告警；勾选序号异常停机才申请正常停机；建议停机检查，清报警不能修复错位";
        g_alarms.raise(incomplete ? AlarmKind::SyncTimeout : AlarmKind::RoundMismatch, -1, message);
        coreLog(("[FIFO异常] " + message).c_str());
    }
    rr.camLabels.clear();
    for (size_t ci = 0; ci < nCams; ++ci)
    {
        if (ci != 0)
            rr.camLabels += " ";
        rr.camLabels += "c" + std::to_string(ci + 1) + "=" +
            (labels[ci] == ~0ULL ? std::string("-") : std::to_string(labels[ci]));
    }

    int okVotes = 0;
    int ngVotes = 0;
    std::string failCameras;
    for (const ProcessedResult& result : batch)
    {
        rr.rawTotal += result.rawCount;
        rr.acceptedTotal += result.acceptedCount;
        for (const auto& hit : result.classHits)
        {
            auto it = std::find_if(rr.classHits.begin(), rr.classHits.end(),
                [&](const auto& item) { return item.first == hit.first; });
            if (it == rr.classHits.end())
                rr.classHits.push_back(hit);
            else
                it->second += hit.second;
        }
        const bool participating = result.cameraIndex < 0 ||
            static_cast<size_t>(result.cameraIndex) >= camPart_.size() ||
            camPart_[static_cast<size_t>(result.cameraIndex)] != 0;
        if (!participating)
            continue;
        if (rr.reason.empty() && result.state != ResultState::Ok)
            rr.reason = "相机" + std::to_string(result.cameraIndex + 1) + " 序号" +
                std::to_string(result.frameId) + "：" +
                (result.reason.empty() ? "NG（无附加原因）" : result.reason);
        if (result.state == ResultState::Ok)
            ++okVotes;
        else
        {
            ++ngVotes;
            if (result.state == ResultState::Invalid)
                failCameras += (failCameras.empty() ? "" : ",") +
                               std::to_string(result.cameraIndex + 1);
        }
    }

    ResultState total = ResultState::Ng;
    if (ngVotes > 0)
        total = ResultState::Ng;
    else if (okVotes > 0)
        total = ResultState::Ok;
    else if (partCount_ == 0)
        total = ResultState::Ok;
    else
        noVote_.fetch_add(1);

    if (incomplete && requireComplete_.load() && !ignoreIncomplete_.load())
        total = ResultState::Ng;
    if (!failCameras.empty())
        rr.reason += (rr.reason.empty() ? "" : "；") + std::string("相机") +
                     failCameras + "结果无效，按NG处理";
    if (incomplete)
        rr.reason += (rr.reason.empty() ? "" : "；") + std::string("缺少相机") +
                     missingCameras + "结果";

    if (incomplete && rr.reason.empty())
        rr.reason = "缺少参与相机当前结果：" + missingCameras;
    rr.state = total;
    rr.ok = total == ResultState::Ok;
    consumed_.fetch_add(batch.size());
    if (sink_)
        sink_(rr);
}

void Aggregator::dumpStall(uint64_t roundId, uint64_t waitedUs)
{
    std::ofstream f("stats_stall.txt", std::ios::app);
    if (!f)
        return;
    f << "round=" << roundId << " wait_us=" << waitedUs << " queue_depth=";
    size_t total = 0;
    for (size_t ci = 0; ci < cameraQueues_.size(); ++ci)
        total += cameraQueues_[ci]->size();
    f << total << '\n';
}

Aggregator::Stats Aggregator::stats() const
{
    Stats s;
    s.triggers = triggersCount_.load();
    s.consumed = consumed_.load();
    s.zeroWaitTriggers = zeroWait_.load();
    s.stalls = stalls_.load();
    s.maxWaitUs = maxWaitUs_.load();
    s.partials = partials_.load();
    s.lateDropped = lateDropped_.load();
    s.lateNgDropped = lateNgDropped_.load();
    s.lastRoundId = lastRoundId_.load();
    s.sequenceMismatchRounds = sequenceMismatchRounds_.load();
    s.triggerDepth = 0;
    s.overflowed = overflowed_.load();
    s.partCams = partCount_;
    s.neutralInvalid = neutralInvalid_.load();
    s.noVoteRounds = noVote_.load();
    for (size_t ci = 0; ci < cameraQueues_.size() && ci < static_cast<size_t>(kMaxAggCameras); ++ci)
    {
        s.boxDepth[ci] = cameraQueues_[ci]->size();
        s.queueDepth += s.boxDepth[ci];
    }
    return s;
}

void Aggregator::resetStats()
{
    std::lock_guard<std::mutex> resetLock(resetMutex_);
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        for (auto& queue : cameraQueues_)
            queue->clear();
    }
    sequenceMismatchRounds_.store(0);
    triggersCount_.store(0);
    consumed_.store(0);
    zeroWait_.store(0);
    stalls_.store(0);
    maxWaitUs_.store(0);
    lastRoundId_.store(0);
    partials_.store(0);
    lateDropped_.store(0);
    lateNgDropped_.store(0);
    overflowed_.store(0);
    neutralInvalid_.store(0);
    noVote_.store(0);
    stopLatched_.store(false);
    std::fill(camBadStreak_.begin(), camBadStreak_.end(), 0);
}

} // namespace yj
