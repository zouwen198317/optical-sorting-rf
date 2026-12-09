#include "core/alarm.h"

#include "core/common.h"

namespace yj {

AlarmCenter g_alarms;

const char* alarmKindName(AlarmKind k)
{
    switch (k)
    {
    case AlarmKind::FrameDrop:     return "丢帧";
    case AlarmKind::RoundMismatch: return "轮次不一致";
    case AlarmKind::SyncTimeout:   return "统计取不到货";
    case AlarmKind::CameraError:   return "相机异常";
    case AlarmKind::InferError:    return "推理失败";
    case AlarmKind::EmergencyStop: return "硬件急停";
    case AlarmKind::DongleMissing: return "加密狗";
    case AlarmKind::SafetyStop:    return "安全看护停机";
    default:                       return "未知";
    }
}

const char* alarmAdvice(AlarmKind k)
{
    switch (k)
    {
    case AlarmKind::FrameDrop:
        return "检查触发、相机链路和回调是否阻塞";
    case AlarmKind::RoundMismatch:
        return "严重序号异常，建议停机：检查光纤传感器、小目标过滤时间；弹簧等多间隔目标核对“不连续物料过滤脉冲”勾选；清报警不能修复错位";
    case AlarmKind::SyncTimeout:
        return "生产缺票按NG；建议停机检查相机、光纤传感器及小目标过滤时间；弹簧等多间隔目标核对“不连续物料过滤脉冲”勾选；清报警不能补结果";
    case AlarmKind::CameraError:
        return "检查相机连接、SDK 和设备状态";
    case AlarmKind::InferError:
        return "该帧已按 NG；检查模型、图像和算法配置";
    case AlarmKind::EmergencyStop:
        return "确认急停按钮和板卡状态，排除原因后重新启动";
    case AlarmKind::DongleMissing:
        return "检查加密狗连接和许可状态";
    case AlarmKind::SafetyStop:
        return "检查运控安全看护原因，确认设备安全后重新启动";
    default:
        return "查看详细说明并检查设备状态";
    }
}

void AlarmCenter::raise(AlarmKind kind, int cameraIndex, std::string text)
{
    AlarmEvent ev;
    ev.kind        = kind;
    ev.hostNs      = nowNs();
    ev.wallTime    = wallStamp();
    ev.cameraIndex = cameraIndex;
    ev.text        = std::move(text);

    std::lock_guard<std::mutex> lk(mtx_);
    const int idx = static_cast<int>(kind);
    if (idx >= 0 && idx < static_cast<int>(AlarmKind::Count))
        ++counts_[idx];
    active_ = true;
    recent_.push_front(ev);
    while (recent_.size() > kKeepRecent)
        recent_.pop_back();
}

void AlarmCenter::clear()
{
    std::lock_guard<std::mutex> lk(mtx_);
    active_ = false;
    // 计数保留（历史累计），只清活动标志与最近列表
    recent_.clear();
}

bool AlarmCenter::active() const
{
    std::lock_guard<std::mutex> lk(mtx_);
    return active_;
}

uint64_t AlarmCenter::count(AlarmKind kind) const
{
    std::lock_guard<std::mutex> lk(mtx_);
    const int idx = static_cast<int>(kind);
    if (idx < 0 || idx >= static_cast<int>(AlarmKind::Count))
        return 0;
    return counts_[idx];
}

uint64_t AlarmCenter::totalCount() const
{
    std::lock_guard<std::mutex> lk(mtx_);
    uint64_t t = 0;
    for (int i = 0; i < static_cast<int>(AlarmKind::Count); ++i)
        t += counts_[i];
    return t;
}

std::vector<AlarmEvent> AlarmCenter::recent(size_t maxCount) const
{
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<AlarmEvent> out;
    const size_t n = (maxCount < recent_.size()) ? maxCount : recent_.size();
    out.reserve(n);
    for (size_t i = 0; i < n; ++i)
        out.push_back(recent_[i]);
    return out;
}

} // namespace yj
