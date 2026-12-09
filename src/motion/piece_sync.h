#pragma once

// ============================================================================
// ★★ 2026-09-21 吹气模式 A（我们综合 + 用**板卡的件号**吹气）—— 件号对齐器
//
//   为什么需要它（手册 §3.6.1「模式 0」的机制）：
//     · 模式0 下我们用 `Set_Camera_Result_Data_Net(cam, 结果)` 把**每台相机**的图像结果
//       写给板卡；板卡把它记在**自己的件号**上 —— 件号随"我们写了一条结果"推进
//       （推进的快慢就是 §3.4 的「相机结果延时计数」）。
//     · 吹气必须用**板卡的件号**：`Set_Trig_Blow_OK/NG_Net(件号)`；手册原文
//       「物件**已经过吹气口**后对该物件的指令无效」—— 件号不对 ⇒ 指令被过滤
//       ⇒ **一颗都不吹**（现场"光纤在涨、吹气恒 0"的根因之一，见
//       `docs\说明_2026-09-21_运控吹气模式A_B_实施方案.md`）。
//     · 板卡还给了一个回读入口：`Get_Camera_Result_Updata_Net(cam,&件号)`＝
//       「**图像结果已更新的物料编号**」⇒ 我们每写完一条就读一次，
//       就知道"刚刚这条结果被记在第几号件上"。
//
//   本类只做**一件事**：把「我们的轮次号」和「板卡的件号」对上，并做自校验：
//     · `noteCameraPiece()`：板卡回读到的 (轮次, 件号) 登记进来；
//     · `pieceForRound()` ：取某一轮的板卡件号（**吹气就用它**）；
//     · `predictForRound()`：那一轮没登记（末相机结果没上来）时的外推；
//     · 自校验：同一轮里两台相机报的件号不一致、或同一台相机跳号 ⇒ `mismatch()` 计数。
//       现场就看这个数：**长期必须是 0**（非 0 = 我们和板卡的编号已经错开）。
//
//   ⚠ 纯逻辑、无 IO、无锁（只被宿主的 `resultLoop` 一条线程用）⇒ 可直接单元测试
//     （见 tests\test_core.cpp 的「件号对齐」用例）。
// ============================================================================

#include <cstdint>

namespace yj {

class PieceSync
{
public:
    // 槽位取 2 的幂：轮次号直接取模定位，不用查表、不用 std::map（这条路径每颗料都走）
    static constexpr int kSlots = 1024;
    static constexpr int kCams  = 8;      // 板卡的相机号 1..8

    // 板卡回读：`cam`（1 起）刚写了一条结果，板卡说它记在 `piece` 号件上，
    // 而这条结果对应我们的 `round` 轮。
    void noteCameraPiece(int cam, uint64_t round, unsigned long piece)
    {
        if (piece == 0)                   // 0 = 板卡还没认到件号（开机头几颗），不算数
            return;
        ++samples_;

        // ① 同一台相机自己有没有跳号（我们少写/多写 ⇒ 两边已经错开）
        const int ci = cam - 1;
        if (ci >= 0 && ci < kCams)
        {
            if (camSeen_[ci] && piece != camLastPiece_[ci] + 1)
                ++mismatch_;
            camSeen_[ci]      = true;
            camLastPiece_[ci] = piece;
        }

        // ② 同一轮里，别的相机是不是也报同一个件号（先到的那台为准）
        Entry& e = slots_[round % kSlots];
        if (e.used && e.round == round)
        {
            if (e.piece != piece)
                ++mismatch_;
            return;
        }
        e.round = round;
        e.piece = piece;
        e.used  = true;

        // ③ 记"最近一次已知"，给外推兜底用（只往新的走，晚到的旧轮次不许把它拉回去）
        if (!hasLast_ || round >= lastRound_)
        {
            lastRound_ = round;
            lastPiece_ = piece;
            hasLast_   = true;
        }
    }

    // 取 `round` 这一轮的板卡件号。返回 false = 没登记过（那一轮的末相机结果没上来）。
    bool pieceForRound(uint64_t round, unsigned long* piece) const
    {
        const Entry& e = slots_[round % kSlots];
        if (!e.used || e.round != round)
            return false;
        if (piece != nullptr)
            *piece = e.piece;
        return true;
    }

    // 那一轮没登记 ⇒ 按"最近一次已知"外推（件号 = 最近的件号 + 轮次差）。
    //   ⚠ 外推**不是**权威值：调用方要留痕（`fallback()` 计数），现场据此判断漏了几颗。
    bool predictForRound(uint64_t round, unsigned long* piece)
    {
        if (!hasLast_)
            return false;
        if (round >= lastRound_)
            *piece = lastPiece_ + static_cast<unsigned long>(round - lastRound_);
        else
        {
            const uint64_t back = lastRound_ - round;
            if (back > static_cast<uint64_t>(lastPiece_))
                return false;             // 会推成负数 —— 宁可不用
            *piece = lastPiece_ - static_cast<unsigned long>(back);
        }
        ++fallback_;
        return true;
    }

    void clear()
    {
        for (int i = 0; i < kSlots; ++i)
            slots_[i] = Entry{};
        for (int i = 0; i < kCams; ++i)
        {
            camSeen_[i]      = false;
            camLastPiece_[i] = 0;
        }
        lastRound_ = 0;
        lastPiece_ = 0;
        hasLast_   = false;
        samples_   = 0;
        mismatch_  = 0;
        fallback_  = 0;
    }

    unsigned long long samples()  const { return samples_; }   // 登记次数（≈ 颗数 × 相机数）
    unsigned long long mismatch() const { return mismatch_; }  // 自校验不一致次数（必须 0）
    unsigned long long fallback() const { return fallback_; }  // 走了外推的次数（越小越好）
    bool               hasLast()  const { return hasLast_; }
    unsigned long      lastPiece() const { return lastPiece_; }
    uint64_t           lastRound() const { return lastRound_; }

private:
    struct Entry
    {
        uint64_t      round = 0;
        unsigned long piece = 0;
        bool          used  = false;
    };

    Entry         slots_[kSlots] = {};
    unsigned long camLastPiece_[kCams] = {};
    bool          camSeen_[kCams]      = {};
    uint64_t      lastRound_           = 0;
    unsigned long lastPiece_           = 0;
    bool          hasLast_             = false;
    unsigned long long samples_        = 0;
    unsigned long long mismatch_       = 0;
    unsigned long long fallback_       = 0;
};

} // namespace yj
