#pragma once

#include <string>
#include <vector>

#include "core/runtime.h"
#include "app/page.h"

namespace yj {

// ============================ 结果统计 ============================
//
// 用户 2026-09-14：
//   「结果统计里面好像都没有东西 —— 每颗物料的 NG 或 OK、多少物料 / 多少 NG /
//     多少 OK、良率不良率、**每种缺陷类型的统计**，这些都要完善吧，我看见都是空的。
//     **记住这个统计不能影响性能或计算。**
//     或者可以参考 implot 加入一些饼状 或什么统计图表 或者直方图等等」
//
// ★ 这一版把「按小时 / 按类别 / 最近记录」从**写死的演示数据**换成了**真统计**：
//   数据在 `Runtime::tallyPiece()` 里累加 —— **每颗料才加一次**（不是每帧），
//   逐帧热路径里一行都没加（按类别的合并是流水线里顺手做的，0~3 项）。
//   界面这边每帧从 `Runtime::statsSnapshot()` 拷一份（一把锁，量很小）。
class StatsPage : public Page {
public:
    const char* id() const override { return "stats"; }
    const char* title() const override { return "结果统计"; }
    void draw() override;

private:
    void drawSummary();
    void drawDaily();      // 按天（表 + 直方图）
    void drawHourly();     // 按小时（24 小时制 + 日期；表 + 直方图）
    void drawByClass();    // 按缺陷类别（表 + 饼图）
    void drawRecent();     // 最近记录

    // 上一帧从 Runtime 拷出来的那份（每帧刷新一次，下面几个 draw* 共用）
    Runtime::StatsSnapshot snap_;
    long dropped_ = 0;
};

} // namespace yj
