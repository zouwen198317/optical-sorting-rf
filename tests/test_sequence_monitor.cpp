#include <cstdio>
#include <filesystem>
#include <string>

#include "core/config_store.h"
#include "core/alarm.h"
#include "core/result_sequence_monitor.h"
#include "core/runtime.h"

using namespace yj;
static int passed = 0, failed = 0;
static void check(bool condition, const char* message)
{
    std::printf("[%s] %s\n", condition ? "PASS" : "FAIL", message);
    condition ? ++passed : ++failed;
}
static Aggregator::RoundResult group(uint64_t first, uint64_t last)
{
    Aggregator::RoundResult r;
    r.roundId = r.outputSequence = last;
    r.outputCameraIndex = 1;
    r.cameraSequences = {first, last};
    r.sequencesComplete = first != 0 && last != 0;
    r.sequenceSpread = first >= last ? first - last : last - first;
    r.sequencesMatch = r.sequencesComplete && first == last;
    r.sequenceLabels = "c1=" + std::to_string(first) + " c2=" + std::to_string(last);
    return r;
}
int main()
{
    ResultSequenceMonitor monitor;
    check(!monitor.snapshot().cameraStopEnabled && !monitor.snapshot().boardStopEnabled,
          "两个监控停机开关均默认不勾选");
    check(monitor.recordRound(group(10, 9)).empty() && monitor.snapshot().cameraMismatches == 1 &&
              monitor.snapshot().cameras == std::vector<uint64_t>({10, 9}) &&
              monitor.snapshot().sequence == 9 && !monitor.snapshot().firstCameraIssue.empty(),
          "未勾选只记录本次实际两票及差值，保留首个异常，不申请停机");
    monitor.setCameraStop(true);
    check(monitor.recordRound(group(11, 10)).find("相机FIFO") != std::string::npos &&
              monitor.snapshot().stopRequested, "勾选后新一组序号不一致申请正常停机");
    const auto firstEvidence = monitor.snapshot().firstCameraIssue;
    check(monitor.recordRound(group(12, 11)).empty() && monitor.snapshot().cameraMismatches == 3 &&
              monitor.snapshot().sequence == 11 && monitor.snapshot().firstCameraIssue == firstEvidence,
          "请求停机后仍记录后续归总、不重复请求、不覆盖首个异常证据");
    monitor.reset(4);
    check(monitor.snapshot().cameraStopEnabled && !monitor.snapshot().stopRequested &&
              !monitor.snapshot().hasRound && monitor.snapshot().cameraMismatches == 0,
          "清零重置序号监控与请求状态，但保留勾选配置");
    g_alarms.clear();
    check(!monitor.recordRound(group(0, 1)).empty() && monitor.snapshot().cameraMismatches == 1 &&
              g_alarms.active() && !g_alarms.recent(1).front().wallTime.empty(),
          "缺票同样在首页提示且勾选时申请正常停机，告警带发生时间");
    monitor.reset(4);
    monitor.setCameraStop(false);
    g_alarms.clear();
    auto recovered = group(2, 2);
    recovered.fifoSequenceIssue = true;
    recovered.fifoIssue = "相机1旧票1已丢弃，期望2，实际取票2";
    // 实际Aggregator负责发布带原始队首的首页告警；监控不能因消费后序号相等而漏停。
    check(monitor.recordRound(recovered).empty() && monitor.snapshot().cameraMismatches == 1,
          "过滤后两票相等，仍记录此前旧票异常，未勾选不停止");
    monitor.setCameraStop(true);
    check(!monitor.recordRound(recovered).empty(), "旧票清理后票齐仍能按勾选正常停机");
    monitor.reset(4);
    g_alarms.clear();
    monitor.recordStoppedQueues(1, {5444, 5444}, {0, 0}, {0, 0});
    check(!g_alarms.active(), "停机后同号且无残留不误报");
    monitor.recordStoppedQueues(1, {5445, 5444}, {0, 0}, {1, 0});
    check(g_alarms.active() && monitor.snapshot().stoppedQueueIssue.find("5445") != std::string::npos &&
              monitor.snapshot().stoppedQueueIssue.find("差=+1") != std::string::npos,
          "停机相机1多一条：首页留收帧差值及FIFO残留证据");
    monitor.reset(4);
    check(monitor.snapshot().stoppedQueueIssue.empty(), "开始或清零同时清除上轮残留诊断");
    check(monitor.recordRound(group(3000000000ULL, 3000000000ULL)).empty() &&
              monitor.snapshot().match, "两票相等，包括超过20亿，不申请停机");

    BoardStatus b;
    b.blowMode = 0;
    b.aggregatePairEpoch = 4;
    b.aggregatePairSamples = 20;
    b.aggregatePairMismatches = 8;
    b.aggregateSequence = 20;
    b.aggregateBoardPiece = 21;
    b.aggregatePieceValid = true;
    monitor.setBoardStop(true);
    check(monitor.recordBoard(b).empty(), "新开始后忽略复位前同代次缓存，不拿上轮异常误停");
    b.aggregatePairEpoch = 5;
    b.aggregatePairMismatches = 0;
    b.aggregatePieceValid = false;
    check(monitor.recordBoard(b).empty(), "未回读不当作板卡号0与归总号不一致");
    b.aggregatePieceValid = true;
    b.aggregatePairMismatches = 1;
    check(!monitor.recordBoard(b).empty() && monitor.snapshot().boardMismatches == 1,
          "A模式新的板卡件号不一致申请正常停机");
    check(monitor.recordBoard(b).empty(), "重复收到同一板卡状态不重复申请停机");
    monitor.reset(5);
    b.aggregatePairEpoch = 6;
    b.aggregatePairMismatches = 2;
    b.aggregateBoardPiece = b.aggregateSequence;
    check(!monitor.recordBoard(b).empty(), "最新已相等仍通过累计不一致数发现两次发布间隔中的异常");
    monitor.reset(6);
    b.aggregatePairEpoch = 7;
    b.blowMode = 1;
    check(monitor.recordBoard(b).empty(), "B模式不启用主机归总号与板卡件号停机比较");
    b.blowMode = 0;
    b.aggregatePairEpoch = 0;
    check(monitor.recordBoard(b).empty(), "旧宿主没有复位代次不伪造可用监控样本");
    b.aggregatePairEpoch = 8;
    b.aggregatePairSamples = 30;
    b.aggregatePairMismatches = 3;
    monitor.reset(8, 3, 30);
    check(monitor.recordBoard(b).empty(), "清零以缓存样本为基线，不重复计算历史异常");
    ++b.aggregatePairSamples;
    ++b.aggregatePairMismatches;
    check(!monitor.recordBoard(b).empty(), "板卡代次已更新后再清软件计数，后续新异常仍能监控");

    // 使用真实Runtime归总回调，确认是“请求正常停机”而非锁住Aggregator。
    Runtime& rt = Runtime::get();
    rt.setUseRealCameras(false);
    rt.buildDefaultRig(2);
    rt.setAlgorithmPreview(false);
    rt.setCameraSequenceStop(true);
    rt.setBoardSequenceStop(false);
    rt.resetCounters();
    auto& aggregator = rt.aggregator();
    aggregator.setStopOnStall(false);
    aggregator.setBatchSize(2);
    const uint8_t part[] = {1, 1};
    aggregator.setParticipation(part, 2);
    aggregator.start();
    auto submit = [&](int camera, uint64_t seq, ResultState state) {
        ProcessedResult r;
        r.cameraIndex = camera;
        r.frameId = r.roundId = seq;
        r.state = state;
        return aggregator.submitCameraResult(camera, std::move(r));
    };
    g_alarms.clear();
    rt.setCameraSequenceStop(false);
    submit(0, 2, ResultState::Ng); // 相机1只有未来票2，本轮1不能提前取
    submit(1, 1, ResultState::Ok);
    aggregator.onFrameDone(1, 1);
    std::string reason;
    check(!rt.takeStopRequest(reason) && g_alarms.active() && rt.snapshot().ng == 1 &&
              aggregator.cameraQueueDepth(0) == 1 && !aggregator.stopLatched(),
          "不勾选：缺票本轮NG、首页告警，未来票保留，不停机不锁归总");
    rt.setCameraSequenceStop(true);
    submit(1, 2, ResultState::Ok);
    aggregator.onFrameDone(1, 2);
    check(rt.snapshot().ng == 2 && !rt.takeStopRequest(reason) && aggregator.stats().queueDepth == 0 &&
              rt.sequenceMonitor().cameraStates[0] == ResultState::Ng,
          "下一轮准确取出保留序号2的NG，界面监控保留本组实际判定");
    submit(0, 2, ResultState::Ng); // 旧票随后到，不能错配到3
    submit(0, 3, ResultState::Ok);
    submit(1, 3, ResultState::Ok);
    aggregator.onFrameDone(1, 3);
    check(rt.takeStopRequest(reason) && reason.find("旧票") != std::string::npos &&
              rt.snapshot().ok == 1 && !aggregator.stopLatched(),
          "勾选：旧NG票丢弃但不隐藏异常；当前两张OK照常归总OK，再申请正常停机");
    submit(0, 4, ResultState::Ok);
    submit(1, 4, ResultState::Ok);
    aggregator.onFrameDone(1, 4);
    check(aggregator.stats().triggers == 4 && rt.snapshot().ok == 2 &&
              !rt.takeStopRequest(reason) && !aggregator.stopLatched(),
          "停机请求后尾料继续归总，不锁归总也不重复申请");
    aggregator.onFrameDone(1, 5); // 全部队列空，旧stopOnStall也不允许锁归总
    check(aggregator.stats().triggers == 5 && !aggregator.stopLatched() && rt.snapshot().ng == 3,
          "全部缺票仍有本轮NG结果，不走旧的锁归总硬停路径");
    aggregator.stop();
    rt.resetCounters();
    check(!rt.sequenceMonitor().hasRound && !rt.sequenceMonitor().stopRequested &&
              rt.sequenceMonitor().cameraStopEnabled && !rt.takeStopRequest(reason),
          "Runtime清计数清监控与待停请求，保留开关");

    rt.setCameraSequenceStop(false);
    rt.setBoardSequenceStop(false);
    rt.setAllCamerasTriggerMode(true);
    // 放入上轮遗留结果；实际startRun须先收旧线程再清空，合成相机不产生物理输出。
    aggregator.start();
    submit(0, 999999, ResultState::Ng);
    submit(1, 999999, ResultState::Ng);
    rt.startRun();
    check(aggregator.stats().lastRoundId < 999999 && !rt.sequenceMonitor().stopRequested &&
              rt.pipeline(0)->stats().lastFrameId < 999999,
          "真正开始清除上轮遗留FIFO/序号/监控，不让旧结果回灌");
    rt.stopRun();
    rt.resetCounters();
    rt.setCameraSequenceStop(true);

    const std::string path = (std::filesystem::temp_directory_path() /
        ("imgui_rf_sequence_monitor_" + std::to_string(::GetCurrentProcessId()) + ".xml")).string();
    check(!rt.sequenceMonitor().boardStopEnabled, "相机与板卡两项勾选互相独立");
    rt.setBoardSequenceStop(true);
    check(rt.saveConfig(path, Runtime::CfgMotion), "两项监控保存到产品运控配置");
    rt.setCameraSequenceStop(false);
    rt.setBoardSequenceStop(false);
    check(rt.loadConfig(path, Runtime::CfgMotion) && rt.sequenceMonitor().cameraStopEnabled &&
              rt.sequenceMonitor().boardStopEnabled, "运控配置往返恢复两项勾选");
    ini::Document d;
    ini::load(path, d);
    check(d["safety"]["stoponcamerasequence"] == "1" &&
              d["safety"]["stoponboardsequence"] == "1", "两项值写入本地safety新键");
    d["safety"].erase("stoponcamerasequence");
    d["safety"].erase("stoponboardsequence");
    check(ini::save(path, d) && rt.loadConfig(path, Runtime::CfgMotion) &&
              !rt.sequenceMonitor().cameraStopEnabled && !rt.sequenceMonitor().boardStopEnabled,
          "旧产品没有新字段默认关闭，不继承上一产品勾选");
    rt.setCameraSequenceStop(true);
    rt.setBoardSequenceStop(true);
    check(rt.loadConfig(path, Runtime::CfgAlgorithm) && rt.sequenceMonitor().cameraStopEnabled &&
              rt.sequenceMonitor().boardStopEnabled, "仅读算法配置不覆盖监控开关");
    check(rt.loadConfig(path, Runtime::CfgCamera) && rt.sequenceMonitor().cameraStopEnabled &&
              rt.sequenceMonitor().boardStopEnabled, "仅读相机配置不覆盖监控开关");
    rt.setCameraSequenceStop(false);
    rt.setBoardSequenceStop(false);
    check(rt.saveConfig(path, Runtime::CfgAll), "完整工程保存关闭状态");
    rt.setCameraSequenceStop(true);
    rt.setBoardSequenceStop(true);
    check(rt.loadConfig(path, Runtime::CfgAll) && !rt.sequenceMonitor().cameraStopEnabled &&
              !rt.sequenceMonitor().boardStopEnabled, "完整工程载入恢复关闭状态");
    std::error_code error;
    std::filesystem::remove(path, error);
    rt.shutdown();
    std::printf("%d PASS / %d FAIL\n", passed, failed);
    return failed ? 1 : 0;
}
