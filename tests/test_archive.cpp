// 运控档案读取测试。夹具使用虚构参数，覆盖运控 CSV 的各类记录。

#include <cstdio>
#include <string>
#include <vector>

#include "motion/motion_archive.h"

using namespace yj;

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& what)
{
    if (cond) { std::printf("  [PASS] %s\n", what.c_str()); ++g_pass; }
    else      { std::printf("  [FAIL] %s\n", what.c_str()); ++g_fail; }
}

static std::string fixturePath()
{
    const char* cands[] = {"tests/data/motion_control_archive.csv", "../../tests/data/motion_control_archive.csv"};
    for (const char* c : cands)
    {
        if (std::FILE* f = std::fopen(c, "rb")) { std::fclose(f); return c; }
    }
    return std::string();
}

int main()
{
    const std::string path = fixturePath();
    std::printf("夹具：%s\n", path.empty() ? "(找不到)" : path.c_str());
    if (path.empty())
    {
        std::printf("找不到夹具文件，测试无法进行\n");
        return 1;
    }

    MotionArchive a;
    std::string warn;
    const bool ok = loadMotionArchive(path, a, &warn);
    check(ok, "档案读取成功");
    if (!ok)
    {
        std::printf("读取失败：%s\n", warn.c_str());
        return 1;
    }
    if (!warn.empty())
        std::printf("  [提示] %s\n", warn.c_str());

    // ==================== meta / model/base ====================
    std::printf("\n=== meta / model ===");
    std::printf("\n");
    std::printf("  型号=%s  板卡槽位=%d\n", a.modelName.c_str(), a.boardCameraSlots);
    check(a.modelName == "example-motion", "读到默认型号名");
    check(a.boardCameraSlots == 20, "★ xiangjishu=20（板卡槽位数，不是相机台数）");

    // ==================== io_input ====================
    std::printf("\n=== io_input（7 个输入点号）===\n");
    struct { const char* k; int v; } in[] = {
        {"danbu", 6}, {"fuwei", 7}, {"jiting", 8}, {"lailiaoganying", 9},
        {"qidong", 10}, {"tingzhi", 11}, {"yanshitingzhi", 12},
    };
    for (const auto& e : in)
    {
        auto it = a.ioInput.find(e.k);
        const int got = (it == a.ioInput.end()) ? -999 : it->second;
        std::printf("  %-16s = %d\n", e.k, got);
        check(got == e.v, std::string("io_input.") + e.k + " = " + std::to_string(e.v));
    }

    // ==================== io_output ====================
    std::printf("\n=== io_output（6 个输出点号）===\n");
    struct { const char* k; int v; } outp[] = {
        {"chuliao", 0}, {"hongdeng", 1}, {"huangdeng", 2},
        {"jinliao", 3}, {"lvdeng", 4}, {"zhendongpan", 5},
    };
    for (const auto& e : outp)
    {
        auto it = a.ioOutput.find(e.k);
        const int got = (it == a.ioOutput.end()) ? -999 : it->second;
        std::printf("  %-16s = %d\n", e.k, got);
        check(got == e.v, std::string("io_output.") + e.k + " = " + std::to_string(e.v));
    }

    // ==================== axis ====================
    std::printf("\n=== axis 0 ===\n");
    const ArchiveAxis* ax = a.axis0();
    check(ax != nullptr, "有轴 0 的参数");
    if (ax)
    {
        std::printf("  运行速度=%.0f 加速度=%.0f 加加速度=%.0f 结束速度=%.0f\n",
                    ax->runSpeed, ax->accel, ax->jerk, ax->endSpeed);
        std::printf("  物料最大=%ld 最小=%ld 间距=%ld 时间间隔=%dms 过滤=%d\n",
                    ax->maxSizePos, ax->minSizePos, ax->minDistPos,
                    ax->minTimeGapMs, ax->inputFilter);
        check(static_cast<long>(ax->runSpeed) == 10000, "运行速度 10000");
        check(static_cast<long>(ax->accel)    == 20000, "加速度 20000");
        check(static_cast<long>(ax->jerk)     == 300000, "★ 加加速度 300000（母工程有，之前我们缺）");
        check(static_cast<long>(ax->endSpeed) == 300000, "结束速度 300000");
        check(ax->maxSizePos == 5000000, "物料最大尺寸脉冲 5000000");
        check(ax->minSizePos == 20, "物料最小尺寸脉冲 20");
        check(ax->minDistPos == 50, "物料间最小间距脉冲 50");
        check(ax->minTimeGapMs == 1, "物料间最小时间间隔 1ms");
        check(ax->inputFilter == 1, "输入口 0 传感器过滤 = 1");
    }

    // ==================== device：那张脉冲点位表 ====================
    std::printf("\n=== device（20 槽位的拍照脉冲点）===\n");
    check(static_cast<int>(a.devices.size()) == kArchiveSlotCount, "恰好 20 个槽位");

    struct Exp { int slot; bool en; long pos; int io; int act; };
    const Exp exp[] = {
        {0, true,  1000,  0, 17},
        {1, true,  2000,  1, 17},
        {2, true,  3000,  2, 17},
        {3, true,  4000, 3, 18},
        {4, false, 4000, 4, 17},
        {8, true,  8000, 6, 23},   // OK（吹料口1）
        {9, true,  9000, 7, 23},   // NG（吹料口2）
    };
    for (const Exp& e : exp)
    {
        const ArchiveDevice& d = a.devices[static_cast<size_t>(e.slot)];
        std::printf("  槽位%2d  启用=%d  脉冲点=%-8ld 输出位号=%d 输出动作=%d\n",
                    e.slot, d.enabled ? 1 : 0, d.position, d.actionIO, d.actionMode);
        check(d.enabled == e.en, "槽位 " + std::to_string(e.slot) + " 启用位");
        check(d.position == e.pos, "槽位 " + std::to_string(e.slot) + " 脉冲点位 = " + std::to_string(e.pos));
        check(d.actionIO == e.io, "槽位 " + std::to_string(e.slot) + " 输出位号 = " + std::to_string(e.io));
        check(d.actionMode == e.act, "槽位 " + std::to_string(e.slot) + " 输出动作 = " + std::to_string(e.act));
    }

    // ==================== 派生：真正的相机台数 ====================
    std::printf("\n=== 派生 ===\n");
    std::printf("  启用的相机台数=%d  启用的吹料口数=%d\n",
                a.enabledCameraCount(), a.enabledBlowCount());
    check(a.enabledCameraCount() == 4,
          "★ 真正启用的相机是 4 台（槽位 0-3）—— 不是 xiangjishu 的 20");
    check(a.enabledBlowCount() == 2, "启用的吹料口 2 个（OK + NG）");

    // ==================== ui 段 ====================
    std::printf("\n=== ui 段 ===\n");
    std::printf("  读到 %zu 条控件状态\n", a.uiState.size());
    check(a.uiState.size() == 2, "ui 段读到了两条控件状态");
    auto it = a.uiState.find("checkBox_duoshao_ms_stop_pc");
    check(it != a.uiState.end(), "★ 读到「多少毫秒和板卡不连接就停止」这个安全项");
    if (it != a.uiState.end())
        std::printf("  checkBox_duoshao_ms_stop_pc = %d\n", it->second);

    std::printf("\n================ PASS=%d FAIL=%d ================\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
