#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <opencv2/imgcodecs.hpp>

#include "core/aggregator.h"
#include "core/image_save_service.h"
#include "motion/aggregate_piece_trace.h"

using namespace yj;

static int passed = 0;
static int failed = 0;
static void check(bool ok, const char* message)
{
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", message);
    ok ? ++passed : ++failed;
}

static RawFrame rawFrame(uint64_t sdkNumber, uint64_t trigger, int pixel)
{
    RawFrame raw;
    raw.sdkFrameNum = sdkNumber;
    raw.trigId = trigger;
    raw.hostNs = nowNs();
    raw.image = std::make_shared<ImageBuffer>(cv::Mat(8, 8, CV_8UC1, cv::Scalar(pixel)).clone());
    return raw;
}

static void testMissingTicketWait()
{
    using namespace std::chrono;
    Aggregator agg({1000, false});
    agg.setBatchSize(2);
    agg.setParticipation(nullptr, 2);
    Aggregator::RoundResult round;
    agg.setRoundSink([&](const Aggregator::RoundResult& result) { round = result; });
    agg.start();

    const auto submit = [&](int camera, uint64_t sequence, ResultState state) {
        ProcessedResult result;
        result.frameId = sequence;
        result.state = state;
        return agg.submitCameraResult(camera, std::move(result));
    };
    check(submit(0, 1, ResultState::Ng) && submit(1, 2, ResultState::Ok),
          "相机1有旧票，相机2交当前号");
    std::thread finishRound([&]() { agg.onFrameDone(1, 2); });
    const auto consumedBy = steady_clock::now() + milliseconds(500);
    while (agg.cameraQueueDepth(1) != 0 && steady_clock::now() < consumedBy)
        std::this_thread::sleep_for(milliseconds(1));
    const bool roundStarted = agg.cameraQueueDepth(1) == 0;
    check(submit(0, 2, ResultState::Ok), "归总开始后补交当前号");
    finishRound.join();
    check(roundStarted && round.state == ResultState::Ok && round.sequencesMatch &&
          round.cameraSequences[0] == 2 && round.cameraHeads[0] == 1 &&
          !round.fifoSequenceIssue && round.fifoIssue.empty() &&
          agg.stats().lateDropped == 1 && agg.stats().lateNgDropped == 1,
          "补票后重扫清除已恢复的FIFO异常，仍显示原队首并累计迟丢NG");

    agg.setTimeoutMs(5);
    check(submit(1, 3, ResultState::Ok), "生产触发下一轮只收到末相机");
    agg.onFrameDone(1, 3);
    check(round.roundId == 3 && round.state == ResultState::Ng &&
          round.cameraSequences[0] == 0 && round.waitUs >= 1000 &&
          agg.stats().zeroWaitTriggers <= 1,
          "生产缺票等待超时后判NG，等待不计为零等待");

    agg.setTimeoutMs(1000);
    agg.setRequireComplete(false);
    agg.setIgnoreIncomplete(true);
    check(submit(0, 5, ResultState::Ng) && submit(1, 4, ResultState::Ok),
          "连续调试时相机1队首已有未来号");
    agg.onFrameDone(1, 4);
    check(round.roundId == 4 && round.state == ResultState::Ok &&
          round.cameraHeads[0] == 5 && round.cameraSequences[0] == 0 &&
          agg.cameraQueueDepth(0) == 1 && round.waitUs < 500000,
          "未来号保留且不等待，连续调试按当前已到票判定");
    agg.stop();
}

int main()
{
    testMissingTicketWait();
    // 覆盖真实流水线：不同SDK起点/回绕，不得改变业务帧号、结果和FIFO身份。
    Aggregator::Config ac;
    ac.stopOnStall = false;
    Aggregator agg(ac);
    agg.setBatchSize(1);
    const uint8_t participation[] = {1};
    agg.setParticipation(participation, 1);
    CameraConfig cc;
    cc.name = "identity-test";
    CameraPipeline::Config pc;
    pc.isOutput = true;
    CameraPipeline pipe(0, cc, pc);
    AlgorithmConfig algorithm;
    algorithm.enabled = false;
    pipe.setAlgorithmConfig(algorithm);
    std::mutex mutex;
    std::condition_variable ready;
    std::vector<ProcessedResult> saved;
    std::vector<Aggregator::RoundResult> rounds;
    std::vector<uint64_t> reported;
    pipe.setResultSink([&](const ProcessedResult& r) { saved.push_back(r); });
    pipe.setVerdictSink([&](int, uint64_t seq, ResultState) { reported.push_back(seq); });
    pipe.setResultQueue([&](ProcessedResult&& r) { return agg.submitCameraResult(0, std::move(r)); },
                        [&] { return agg.cameraQueueDepth(0); });
    pipe.setRoundDoneSink([&](int index, uint64_t seq) { agg.onFrameDone(index, seq); });
    agg.setRoundSink([&](const Aggregator::RoundResult& rr) {
        std::lock_guard<std::mutex> lock(mutex);
        rounds.push_back(rr);
        ready.notify_all();
    });
    auto waitRound = [&](size_t count) {
        std::unique_lock<std::mutex> lock(mutex);
        return ready.wait_for(lock, std::chrono::seconds(3), [&] { return rounds.size() >= count; });
    };

    pipe.resetBaseline();
    agg.start();
    pipe.setJobActive(true);
    pipe.start();
    bool delivered = true;
    const uint64_t sdk[] = {9000, 9001, 3}; // 原始SDK回绕不重置本轮业务号
    for (size_t i = 0; i < 3; ++i)
    {
        pipe.onRawFrame(rawFrame(sdk[i], 1000 + i * 19, static_cast<int>(11 + i)));
        delivered = waitRound(i + 1) && delivered;
    }
    pipe.setJobActive(false);
    pipe.stop();
    agg.stop();
    check(delivered && rounds.size() == 3 && saved.size() == 3 && reported.size() == 3,
          "每张生产帧恰好一个结果、一个单机上报、一次同步归总");
    bool sameIdentity = saved.size() == 3 && rounds.size() == 3 && reported.size() == 3;
    for (size_t i = 0; sameIdentity && i < 3; ++i)
        sameIdentity = saved[i].frameId == i + 1 && saved[i].roundId == i + 1 &&
            reported[i] == i + 1 && rounds[i].roundId == i + 1 &&
            rounds[i].cameraSequences == std::vector<uint64_t>{i + 1} &&
            rounds[i].outputSequence == i + 1 && saved[i].state == ResultState::Ok &&
            saved[i].image->mat.at<unsigned char>(0, 0) == 11 + i;
    check(sameIdentity, "图像、保存请求、单机上报、FIFO和归总共用1/2/3，独立于SDK及触发编号");
    check(pipe.stats().lastFrameId == 3 && pipe.latestFrameId() == 3 &&
              pipe.latestJudged().frameId == 3 && pipe.latestJudged().image == saved.back().image,
          "界面统计与判定槽保留同一业务帧及同一图像");

    agg.resetStats();
    pipe.resetBaseline();
    check(pipe.stats().lastFrameId == 0 && pipe.latestFrameId() == 0 &&
              !pipe.latestJudged().image && agg.stats().queueDepth == 0,
          "停机清零同时清业务号、图像判定槽和FIFO，不留旧编号");
    pipe.start();
    pipe.onRawFrame(rawFrame(40000, 80000, 21)); // 作业未开始，只预览
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (pipe.stats().processed == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    pipe.stop();
    check(pipe.stats().processed == 1 && pipe.stats().lastFrameId == 0 && rounds.size() == 3,
          "预览仍计算显示，不消耗生产FIFO序号、不生成生产归总");
    pipe.resetBaseline();
    agg.start();
    pipe.setJobActive(true);
    pipe.start();
    pipe.onRawFrame(rawFrame(80000, 99999, 22));
    const bool restarted = waitRound(4);
    pipe.setJobActive(false);
    pipe.stop();
    agg.stop();
    check(restarted && rounds.back().outputSequence == 1 && saved.back().frameId == 1,
          "重新开始第一帧再次为1，不沿用SDK号或预览计数");

    // 可控屏障：旧帧已经判完但仍停在保存请求回调，复位后不能再进新轮FIFO。
    {
        CameraPipeline::Config epochConfig;
        CameraPipeline epochPipe(0, cc, epochConfig);
        epochPipe.setAlgorithmConfig(algorithm);
        std::mutex barrierMutex;
        std::condition_variable barrier;
        bool entered = false, release = false;
        std::atomic<int> queued{0};
        std::atomic<int> queuedPixel{0};
        std::atomic<uint64_t> queuedSequence{0};
        epochPipe.setResultSink([&](const ProcessedResult& r) {
            if (r.image->mat.at<unsigned char>(0, 0) != 71) return;
            std::unique_lock<std::mutex> lock(barrierMutex);
            entered = true;
            barrier.notify_all();
            barrier.wait(lock, [&] { return release; });
        });
        epochPipe.setResultQueue([&](ProcessedResult&& r) {
            queuedPixel.store(r.image->mat.at<unsigned char>(0, 0));
            queuedSequence.store(r.frameId);
            queued.fetch_add(1);
            barrier.notify_all();
            return true;
        }, [] { return size_t(0); });
        epochPipe.resetBaseline();
        epochPipe.start();
        epochPipe.setJobActive(true);
        epochPipe.onRawFrame(rawFrame(100, 0, 71));
        bool blocked;
        {
            std::unique_lock<std::mutex> lock(barrierMutex);
            blocked = barrier.wait_for(lock, std::chrono::seconds(3), [&] { return entered; });
        }
        epochPipe.resetBaseline();
        {
            std::lock_guard<std::mutex> lock(barrierMutex);
            release = true;
        }
        barrier.notify_all();
        epochPipe.onRawFrame(rawFrame(101, 0, 72));
        {
            std::unique_lock<std::mutex> lock(barrierMutex);
            barrier.wait_for(lock, std::chrono::seconds(3), [&] { return queued.load() != 0; });
        }
        epochPipe.setJobActive(false);
        epochPipe.stop();
        check(blocked && queued.load() == 1 && queuedPixel.load() == 72 && queuedSequence.load() == 1,
              "清零跨越旧结果回调：旧NG/OK不回灌FIFO，新图仍从业务序号1开始");
    }

    AggregatePieceTrace trace;
    check(trace.snapshot().samples == 0 && !trace.snapshot().valid, "没有归总时不伪造板卡件号");
    trace.record(1, 1, true);
    check(trace.snapshot().sequence == 1 && trace.snapshot().boardPiece == 1 &&
              trace.snapshot().mismatches == 0, "同一次归总两号相等，差值为0");
    trace.record(2, 4, true);
    check(trace.snapshot().sequence == 2 && trace.snapshot().boardPiece == 4 &&
              trace.snapshot().mismatches == 1, "板卡比归总大2时保留同组证据并计数");
    trace.record(3, 0, false);
    check(trace.snapshot().sequence == 3 && trace.snapshot().boardPiece == 0 &&
              !trace.snapshot().valid && trace.snapshot().mismatches == 1,
          "本次查不到板卡件号时不复用上一颗，不当作已比较的不一致");
    trace.record(3000000000ULL, 2999999999ULL, true);
    check(trace.snapshot().sequence == 3000000000ULL && trace.snapshot().boardPiece == 2999999999ULL,
          "超过20亿的两号比较保留完整数值");
    trace.clear();
    check(trace.snapshot().samples == 0 && trace.snapshot().sequence == 0 &&
              trace.snapshot().mismatches == 0 && !trace.snapshot().valid,
          "清零移除对比记录及不一致次数");
    std::atomic<bool> done{false};
    std::thread writer([&] {
        for (uint64_t i = 1; i <= 10000; ++i)
            trace.record(i, i + 100, true);
        done.store(true);
    });
    bool coherent = true;
    do
    {
        const auto pair = trace.snapshot();
        coherent = coherent && (!pair.valid || pair.boardPiece == pair.sequence + 100);
    } while (!done.load());
    writer.join();
    check(coherent && trace.snapshot().samples == 10000,
          "发布状态并发读取时两号始终来自同一次归总");

    // 编号重新从1起时，重复提交也不覆盖；原图与结果图同名、像素严格对应。
    const auto root = std::filesystem::temp_directory_path() /
        ("rf_fifo_identity_" + std::to_string(::GetCurrentProcessId()) + "_" + std::to_string(nowNs()));
    ImageSaveService saver;
    saver.start();
    bool accepted = true;
    for (int pixel : {31, 32})
    {
        ImageSaveService::Request r;
        r.root = root.string();
        r.projectName = "project";
        r.cameraName = "camera";
        r.frameId = r.roundId = 1;
        r.state = ResultState::Ok;
        r.saveOriginal = r.saveOk = true;
        r.image = std::make_shared<ImageBuffer>(cv::Mat(8, 8, CV_8UC1, cv::Scalar(pixel)).clone());
        accepted = saver.submit(std::move(r)) && accepted;
    }
    saver.stop();
    std::vector<std::string> originalNames, okNames;
    const auto base = root / "project" / "camera";
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(base / std::filesystem::u8path("原图"), ec))
        originalNames.push_back(entry.path().filename().string());
    for (const auto& entry : std::filesystem::directory_iterator(base / "ok", ec))
        okNames.push_back(entry.path().filename().string());
    std::sort(originalNames.begin(), originalNames.end());
    std::sort(okNames.begin(), okNames.end());
    bool pixelsMatch = originalNames.size() == 2 && originalNames == okNames;
    for (const auto& name : okNames)
    {
        const auto a = cv::imread((base / std::filesystem::u8path("原图") / name).string(), cv::IMREAD_GRAYSCALE);
        const auto b = cv::imread((base / "ok" / name).string(), cv::IMREAD_GRAYSCALE);
        pixelsMatch = pixelsMatch && !a.empty() && !b.empty() && cv::countNonZero(a != b) == 0;
    }
    check(accepted && saver.status().writtenFiles == 4 && saver.status().failedWrites == 0 && pixelsMatch,
          "业务号重复仍保存四个文件不覆盖，原图/OK图同名且像素对应");
    std::filesystem::remove_all(root, ec);
    std::printf("%d PASS / %d FAIL\n", passed, failed);
    return failed ? 1 : 0;
}
