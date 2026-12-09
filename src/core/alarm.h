#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace yj {

enum class AlarmKind {
    FrameDrop = 0,     // 相机掉帧（帧号不连续）—— 第 21 条：掉一帧就报
    RoundMismatch,     // 各相机轮次对不上
    SyncTimeout,       // 统计队列取不到货
    CameraError,       // 相机异常
    InferError,        // ★ 推理失败 —— 这一帧判 Invalid，**绝不能当成"没有目标"而放行**
    // ★★ 硬件急停被按下（2026-09-15）。急停本身由**板卡内部**执行（硬件级、最可靠），
    //    这里只是**让软件状态跟上**：界面不能还显示"在跑"。见 Runtime::pollMotionEvents。
    EmergencyStop,
    // ★★ 加密狗（许可）被拔出/未插（2026-09-15）。它是一个**许可**问题不是故障，
    //    但对产线的影响和急停同级：不允许无授权继续跑 → 界面提示 + 停机。
    DongleMissing,
    // ★★ 2026-09-22：**运控安全看护自己把机器停了**（目前只有「吹料看护」这条）。
    //
    //   为什么必须有它：看护自停时宿主只把 `evStop` +1，上位机看到的和"人按了停止"
    //   一模一样 —— 机器停了、红灯响了，**界面上一个字都不说为什么**，
    //   现场只能去翻 `ui_perf.log`。
    //   ⚠ 它**不挡「开始」**：`g_alarms` 只是"亮着"，`startRun()` 里会
    //     `g_alarms.clear()` —— 与"加完料直接开始"那条老口径不冲突。
    SafetyStop,
    Count
};

const char* alarmKindName(AlarmKind k);
const char* alarmAdvice(AlarmKind k);

struct AlarmEvent {
    AlarmKind   kind        = AlarmKind::FrameDrop;
    uint64_t    hostNs      = 0;
    std::string wallTime;       // 本地墙上时间，仅用于首页显示
    int         cameraIndex = -1;
    std::string text;
};

// 报警中心：线程安全。相机回调线程会直接往里写，界面线程读。
class AlarmCenter {
public:
    void raise(AlarmKind kind, int cameraIndex, std::string text);

    // 清报警（第 1 条主页的「清报警」按钮）
    void clear();
    bool active() const;

    uint64_t count(AlarmKind kind) const;
    uint64_t totalCount() const;

    // 最近若干条，倒序（最新的在前）
    std::vector<AlarmEvent> recent(size_t maxCount) const;

private:
    mutable std::mutex     mtx_;
    std::deque<AlarmEvent> recent_;
    uint64_t               counts_[static_cast<int>(AlarmKind::Count)] = {};
    bool                   active_ = false;

    static constexpr size_t kKeepRecent = 200;
};

extern AlarmCenter g_alarms;

} // namespace yj
