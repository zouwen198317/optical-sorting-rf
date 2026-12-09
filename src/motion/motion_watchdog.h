#pragma once

#include <cstdint>

namespace yj {

// ============================================================================
// 「光纤在涨、而总吹料不涨」检测器（2026-09-22 用户第 4 条看护）
//
//   判据（用户原话）：「光纤感应数有增加，而吹料不管是 NG 还是 OK，
//   就是**总吹料没有增加**，一定时间内（默认 200 秒）→ 就停机」。
//
//   ★★ 为什么单独抽成一个**纯函数式**的小类，而不是写在 MotionHost 里：
//     这条看护是**安全项** —— 误停和不停都是现场事故。
//     抽出来之后可以用合成序列（人造的"光纤/吹料计数 + 时间戳"）把它钉死：
//     料停了不报、吹料正常不报、真卡住了才报。宿主那边只剩一行调用。
//
//   ★ 状态机（每一拍喂一次"当前的计数 + 当前时刻"）：
//       · 第一拍只取基线（不判）—— 否则一开机就会把历史计数当成"刚涨的"。
//       · 吹料变了（OK/NG/板卡综合/实吹，任何一个涨了）⇒ 链路是活的，重开窗口。
//       · 光纤没变 ⇒ 没有新料，**不是这一条的事**（那是"无物料停机"的场子），
//                   窗口既不推进也不报警。
//       · 光纤涨了、吹料没涨 ⇒ 第一次遇到就把窗口起点记为 now；
//                               之后每遇到一次"光纤又涨"，看窗口是否已经≥N 秒。
//     ⇒ 超时判定**只在光纤又涨的那一拍**做：光纤不再涨就永远不会报。
// ============================================================================
class BlowStuckDetector {
public:
    void reset()
    {
        seeded_    = false;
        lastFiber_ = 0;
        lastBlow_  = 0;
        winNs_     = 0;
    }

    // 喂一拍。返回 true = 该停机（调用方做停机动作并自行停喂）。
    //   nowNs —— 单调时钟（纳秒）；fiber —— 光纤感应数；blow —— 总吹料计数。
    //   sec   —— 判据窗口（秒；<=0 取默认 200）。
    bool feed(std::uint64_t nowNs, unsigned long fiber, unsigned long blow, int sec)
    {
        if (!seeded_)
        {
            seeded_    = true;
            lastFiber_ = fiber;
            lastBlow_  = blow;
            return false;
        }

        // ★★ 计数被**清零/重开**（光纤或吹料比上次小）⇒ 重新取基线。
        //   不这么写的话，"板卡计数清零"会被当成"光纤涨了一颗"（`fiber != last`），
        //   于是白白开一个窗口，200 秒后误停 —— 安全项最怕的就是误停。
        if (fiber < lastFiber_ || blow < lastBlow_)
        {
            lastFiber_ = fiber;
            lastBlow_  = blow;
            winNs_     = 0;
            return false;
        }

        if (blow > lastBlow_)
        {
            lastBlow_  = blow;
            lastFiber_ = fiber;
            winNs_     = 0;
            return false;
        }

        if (fiber == lastFiber_)
            return false;      // 没有新料 —— 交给"无物料停机"那条

        lastFiber_ = fiber;
        if (winNs_ == 0)
        {
            winNs_ = nowNs;    // 第一次"料在走、没吹出去"：开始计时
            return false;
        }

        const int      useSec = (sec > 0) ? sec : 200;
        const std::uint64_t need =
            static_cast<std::uint64_t>(useSec) * 1000000000ULL;
        return (nowNs - winNs_) >= need;
    }

    // 只给测试/日志看（0 = 窗口没开）
    std::uint64_t windowStartNs() const { return winNs_; }
    bool          windowOpen()    const { return winNs_ != 0; }

private:
    bool          seeded_    = false;
    unsigned long lastFiber_ = 0;
    unsigned long lastBlow_  = 0;
    std::uint64_t winNs_     = 0;
};

// ============================================================================
// 「吹料看护自停之后，自动重启」的**纯逻辑**（2026-10-20 用户要求）
//
//   用户原话：
//     「这种情况的停机，完毕多少秒再自动启动，旁边有输入框输入秒，默认 2 秒。
//       因为停机是有延时的，**一定要等延时完毕了、停了，才能启动**。
//       而且启用，也是调用正常的启动按钮。
//       如果后面再发生……如果这个打勾了，还得自动启用；如果不打勾，那就不自动启动。」
//
//   ⇒ 三条硬规矩，全在这个类里：
//     ① **必须先看到"停机进行中"**，再看到"停机完毕"，才允许开始计 N 秒
//        —— 否则一 arm 就发现"现在已经不转了"，会在延时停机还没走完时就启动（危险）。
//     ② N 秒从**停机完毕那一刻**起算，**不是**从停机那一刻。
//     ③ 只触发**一次**（返回 Start 后自动回 IDLE）；要再来一轮必须重新 arm
//        —— 与用户"如果后面再发生…还得自动启用"一致：每停一次重新 arm。
//
//   ★ 抽成纯逻辑的理由和 BlowStuckDetector 一样：这是**会动机器**的动作，
//     必须能用合成序列钉死（见 tests/test_core.cpp 的用例）。
// ============================================================================
class AutoRestartAfterBlowStuck {
public:
    enum class Action { None, Start };

    // 本次是「吹料看护自停」，且界面打勾了 —— 由调用方在**停机那一刻**确认后调。
    void arm()
    {
        armed_        = true;
        seenStopping_ = false;
        seenFinished_ = false;
        finishedAtNs_ = 0;
    }
    // 取消本次（操作员插手 / 打勾被取消 / 换成了别的停机原因）。
    void disarm()
    {
        armed_        = false;
        seenStopping_ = false;
        seenFinished_ = false;
        finishedAtNs_ = 0;
    }

    bool armed()        const { return armed_; }
    bool waitingStop()  const { return armed_ && !seenFinished_; }

    // 每拍喂一次。返回 Start = 现在该调 startRun() 了（返回后自己回 IDLE）。
    //   stopInProgress —— 停机进行中（`stopping_` 或板卡 `stopInMs > 0`）
    //   stopFinished   —— 停机**真的**完毕（延时倒计时=0 且轴速=0 且视觉收尾完）
    //   delaySec       —— 停机完毕后再等几秒（<=0 视为 0）
    Action feed(std::uint64_t nowNs, bool stopInProgress, bool stopFinished, int delaySec)
    {
        if (!armed_)
            return Action::None;

        // ① 先等"停机开始"。没看到它就不计时 —— 这是"必须等延时完毕"的第一道闸。
        if (!seenStopping_)
        {
            if (!stopInProgress)
                return Action::None;
            seenStopping_ = true;
        }

        // ② 再等"停机完毕"，完毕那一刻才开始计 N 秒。
        if (!seenFinished_)
        {
            if (!stopFinished)
                return Action::None;
            seenFinished_ = true;
            finishedAtNs_ = nowNs;
        }

        const std::uint64_t need =
            static_cast<std::uint64_t>(delaySec > 0 ? delaySec : 0) * 1000000000ULL;
        if (nowNs - finishedAtNs_ >= need)
        {
            armed_        = false;      // ③ 只触发一次
            seenStopping_ = false;
            seenFinished_ = false;
            finishedAtNs_ = 0;
            return Action::Start;
        }
        return Action::None;
    }

    // 给界面显示倒计时用（毫秒；0 = 没在倒计时）。
    std::uint64_t remainMs(std::uint64_t nowNs, int delaySec) const
    {
        if (!armed_ || !seenFinished_)
            return 0;
        const std::uint64_t need =
            static_cast<std::uint64_t>(delaySec > 0 ? delaySec : 0) * 1000000000ULL;
        const std::uint64_t el = nowNs - finishedAtNs_;
        return (el >= need) ? 0 : ((need - el) / 1000000ULL);
    }

private:
    bool          armed_        = false;
    bool          seenStopping_ = false;   // 见过"停机进行中"
    bool          seenFinished_ = false;   // 见过"停机完毕"（此刻起计 N 秒）
    std::uint64_t finishedAtNs_ = 0;
};

// ============================================================================
// 「欠账超限」检测器（2026-10-20 用户第 5 条看护）
//
//   用户原话：「光纤感应增加很多，但吹气那边**偶尔一颗**，也是异常情况，怎么监控？」
//
//   ⇒ `BlowStuckDetector` 抓不到这种：它按**时间**判，吹料只要涨一颗就把 200 秒窗口
//     重开了。这条改成按**颗数**判：
//
//        欠账 = (光纤涨了几颗) − (吹料涨了几次)
//
//     每颗料都该吹一次，所以"欠账只涨不落"就是异常；偶尔吹一颗只能还 1 笔。
//
//   ★★ **B 方案（用户 2026-10-20 选定）**：欠账**还清（≤0）就把基线前移、欠账归零**。
//      好处：恢复正常后自己回 0，**不背旧账**、不会"一次抖动就永久贴着阈值"。
//      代价：零额外状态（不需要环形缓冲）。
//
//   ★ 复位的 5 个时机（调用方 `reset()`）：
//       「开始」/ 板卡清计数 / 停机收尾 / 清报警 / 改阈值。
//     另外 `feed()` 内部自己处理两种"计数断了"：
//       · `active == false`（没在跑 / 已 halt / 收尾中）⇒ 不判，基线作废；
//       · 计数**变小**（Close 或清计数）⇒ 重取基线，绝不当成"欠账变负几千"。
// ============================================================================
class BlowShortfallDetector {
public:
    void reset()
    {
        seeded_    = false;
        fiber0_    = 0;
        blow0_     = 0;
        shortfall_ = 0;
    }

    // 喂一拍。返回 true = 欠账已超过 allowPieces ⇒ 该停机。
    //   active —— 是否"该判"（运行中、未 halt、未在停机收尾）
    //   fiber  —— 光纤感应数（本轮累计）
    //   blow   —— 总吹料（本轮累计，所有吹气通道之和）
    //   allowPieces —— 允许欠几颗（<=0 视为 0）
    bool feed(bool active, unsigned long fiber, unsigned long blow, int allowPieces)
    {
        // 没在跑：不判，基线作废（下次进来重新取）
        if (!active)
        {
            seeded_    = false;
            shortfall_ = 0;
            return false;
        }
        if (!seeded_)
        {
            seeded_    = true;
            fiber0_    = fiber;
            blow0_     = blow;
            shortfall_ = 0;
            return false;
        }
        // 计数被清（Close / 清计数 / 开始）⇒ 重取基线
        if (fiber < fiber0_ || blow < blow0_)
        {
            fiber0_    = fiber;
            blow0_     = blow;
            shortfall_ = 0;
            return false;
        }

        const long long df = static_cast<long long>(fiber - fiber0_);
        const long long db = static_cast<long long>(blow - blow0_);
        const long long s  = df - db;

        // ★ B 方案：还清了 ⇒ 基线前移、欠账归零（不背旧账）
        if (s <= 0)
        {
            fiber0_    = fiber;
            blow0_     = blow;
            shortfall_ = 0;
            return false;
        }

        shortfall_ = s;
        const int allow = (allowPieces > 0) ? allowPieces : 0;
        return s > static_cast<long long>(allow);
    }

    // 当前欠账（给日志/界面看；0 = 没有欠账）
    long long shortfall() const { return shortfall_; }

private:
    bool          seeded_    = false;
    unsigned long fiber0_    = 0;
    unsigned long blow0_     = 0;
    long long     shortfall_ = 0;
};

} // namespace yj
