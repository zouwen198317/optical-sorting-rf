// 运控页参数持久化 —— 「屏幕上改的」与「存进 xml 的」必须是同一份。
//
// ★ 背景：2026-09-13 用户报「我修改保存了运控页的任何参数并保存，
//   为什么都保存不了，打开软件又是默认了」。
//
//   真因**不在存读代码**里 —— saveConfig/loadConfig 一直是好的。
//   真因是：`saveConfig` 存的是 **Runtime 里的配置**，而运控页的控件绑的是
//   **页内草稿**（motion_page.h 里说明了为什么用草稿：拖动滑条会把子进程刷爆、
//   改到一半会被状态回包覆盖）。
//   相机页/算法页的控件**直接绑 Runtime**（cameraConfigMutable/algorithmConfigMutable），
//   所以它们天然一致；运控页唯独多了"草稿"这一层，于是
//   **不回写 = 存下去的不是屏幕上那份**。
//
//   原先轴参数 / IO 点号 / 拍照脉冲点这三组的 setter 只挂在三个「下发…」按钮里
//   （motion_page.cpp:719 / :800 / :1038），点「保存参数」一个都不经过。
//
// ★ 修法（2026-09-13）：新增页面钩子 `Page::onBeforeSaveConfig(part)`，
//   由 `App::savePageConfig` 在**落盘之前**对每个页面调一次；
//   运控页在 `MotionPage::onBeforeSaveConfig` 里把草稿回写 Runtime。
//
//   为什么挂 App 这条公共路、而不是各页那个「保存参数」按钮上：
//   保存入口有两个 —— 各页「保存参数」和产品页「保存产品」(App::saveAllPages)。
//   挂在按钮上，走产品页那条照样漏，而且同样不报错。
//
// ⚠ **本测试测的是 Runtime 层的契约，不是界面接线** ——
//   "存盘前要回写"这一步是否真挂上了，单测覆盖不到：
//   `src/ui/*.cpp` 属于 exe 目标，测试只链 yj_core（见 CMakeLists.txt:166-172），
//   拿不到 MotionPage。
//   界面那条路靠：① 钩子在 app.cpp / motion_page.cpp 里可见（改动很小）；
//   ② 真机上按下面的"怎么验"走一遍。
//
//   怎么验（真机）：运控页改「轴参数-运行速度」→ 点「保存参数」→ 关软件重开 →
//                   回运控页，值还在（不是默认的 20000）。
//
// 跑法：build\Release\test_motion_persist.exe，退出码 0 = 全过。

#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "core/runtime.h"
#include "core/config_store.h"
#include "motion/motion_watchdog.h"   // ★ 2026-09-22 第 4 条看护的判据（纯逻辑）

using namespace yj;

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& what)
{
    if (cond)
    {
        std::printf("  [PASS] %s\n", what.c_str());
        ++g_pass;
    }
    else
    {
        std::printf("  [FAIL] %s\n", what.c_str());
        ++g_fail;
    }
}

static void testStartClearSetting(Runtime& runtime, const char* path)
{
    const bool defaultValue = runtime.motionClearBeforeStart();
    check(!defaultValue, "缺省时启动前额外清板卡计数默认关闭");
    for (const bool enabled : {false, true})
    {
        runtime.setMotionClearBeforeStart(enabled);
        check(runtime.saveConfig(path, Runtime::CfgMotion), "启动前清零开关保存到运控配置");
        ini::Document document;
        check(ini::load(path, document) && document["io"]["clearbeforestart"] ==
                  (enabled ? "1" : "0"), "开关写入 io.clearbeforestart，值与勾选一致");
        runtime.setMotionClearBeforeStart(!enabled);
        check(runtime.loadConfig(path, Runtime::CfgMotion) &&
                  runtime.motionClearBeforeStart() == enabled, "重新加载对应产品恢复勾选状态");
        document["io"].erase("clearbeforestart");
        check(ini::save(path, document), "生成没有新字段的旧运控配置");
        runtime.setMotionClearBeforeStart(!defaultValue);
        check(runtime.loadConfig(path, Runtime::CfgMotion) &&
                  runtime.motionClearBeforeStart() == defaultValue,
              "切换旧产品按本工程默认，不沿用上一产品的清零开关");
    }
    runtime.setMotionClearBeforeStart(!defaultValue);
    check(runtime.loadConfig(path, Runtime::CfgAlgorithm) &&
              runtime.motionClearBeforeStart() == !defaultValue,
          "部分加载算法配置不覆盖运控开关");
    ini::Document cameraDocument;
    ini::put(cameraDocument, "rig", "cameracount", 2L);
    ini::put(cameraDocument, "rig", "userealcams", false);
    ini::put(cameraDocument, "io", "clearbeforestart", defaultValue);
    check(ini::save(path, cameraDocument), "生成带无关运控字段的相机配置");
    check(runtime.loadConfig(path, Runtime::CfgCamera) &&
              runtime.motionClearBeforeStart() == !defaultValue,
          "部分加载相机配置不覆盖运控开关");
    runtime.setMotionClearBeforeStart(false);
    check(runtime.saveConfig(path, Runtime::CfgAll), "全量工程保存清零开关");
    runtime.setMotionClearBeforeStart(true);
    check(runtime.loadConfig(path, Runtime::CfgAll) && !runtime.motionClearBeforeStart(),
          "完整工程载入也恢复保存的清零开关");
    runtime.setMotionClearBeforeStart(defaultValue);
}

static void testMissingTicketWaitSetting(Runtime& runtime, const char* path)
{
    check(runtime.aggregatorTimeoutMs() == Aggregator::kDefaultTimeoutMs,
          "缺票等待缺省为20ms");
    runtime.setAggregatorTimeoutMs(37);
    check(runtime.saveConfig(path, Runtime::CfgMotion), "运控页保存缺票等待时间");
    runtime.setAggregatorTimeoutMs(5);
    check(runtime.loadConfig(path, Runtime::CfgMotion) && runtime.aggregatorTimeoutMs() == 37,
          "从 motion.xml 恢复缺票等待时间");
    ini::Document legacy;
    ini::put(legacy, "rig", "cameracount", 2L);
    ini::put(legacy, "rig", "userealcams", false);
    ini::put(legacy, "rig", "timeoutms", 51L);
    check(ini::save(path, legacy) && runtime.loadConfig(path, Runtime::CfgCamera) &&
          runtime.aggregatorTimeoutMs() == 51, "兼容原产品 rig.timeoutms");
    check(runtime.loadConfig(path, Runtime::CfgAlgorithm) && runtime.aggregatorTimeoutMs() == 51,
          "再加载算法页不覆盖缺票等待时间");
    runtime.setAggregatorTimeoutMs(Aggregator::kDefaultTimeoutMs);
}

int main()
{
    const char* kPath = "test_motion_persist.xml";
    std::printf("=== 运控页持久化：草稿 → Runtime → xml 的契约 ===\n");

    Runtime& rt = Runtime::get();
    rt.setUseRealCameras(false);
    rt.buildDefaultRig(2);
    testStartClearSetting(rt, kPath);
    testMissingTicketWaitSetting(rt, kPath);

    // 记下默认值，用来判断"读回来的是不是默认"
    const AxisParams kDefAxis = rt.motionAxis();
    const IoMap      kDefIo   = rt.motionIo();

    // ---------------------------------------------------------------
    // ① 页面上改的那份"草稿"
    //    ⚠ 点位要用**非默认值**，否则测不出东西 —— 默认点位就是现场真实值
    //      （runtime.cpp:69 `pos[4] = {21234, 57777, ...}`），
    //      拿 21234 去断言，改没改都"通过"。
    // ---------------------------------------------------------------
    AxisParams draftAxis = rt.motionAxis();
    draftAxis.runSpeed = 30000.0;
    draftAxis.accel    = 50000.0;

    IoMap draftIo = rt.motionIo();
    draftIo.zhendongpan = 7;

    CameraPoint draftPts[kMaxCameraSlots];
    std::memcpy(draftPts, rt.motionPoints(), sizeof(draftPts));
    draftPts[0].enabled  = true;
    draftPts[0].position = 33333;   // 默认 21234
    draftPts[1].delayMs  = 9.0;     // 默认 1.0

    // ---------------------------------------------------------------
    // ② 契约一：saveConfig 是**纯序列化**，它不知道页面草稿。
    //    不回写就存盘 → xml 里是 Runtime 的旧值。
    //    这条断言存在的意义：**它是"必须先回写"的证明**，
    //    也正是当初漏掉回写时用户看到的现象。
    // ---------------------------------------------------------------
    check(rt.saveConfig(kPath, Runtime::CfgMotion), "不回写就存盘：写盘本身成功");
    rt.buildDefaultRig(2);
    check(rt.loadConfig(kPath, Runtime::CfgMotion), "不回写就存盘：读盘本身成功");
    check(rt.motionAxis().runSpeed == kDefAxis.runSpeed,
          "★ 契约：不回写草稿时 xml 里是 Runtime 的旧值（实得 " +
              std::to_string(rt.motionAxis().runSpeed) + "，草稿是 30000）");
    check(rt.motionIo().zhendongpan == kDefIo.zhendongpan,
          "★ 契约：不回写草稿时 IO 点号也是旧值（实得 " +
              std::to_string(rt.motionIo().zhendongpan) + "，草稿是 7）");

    // ---------------------------------------------------------------
    // ③ 契约二：回写之后（= 界面上点「保存参数」时 pushDraftsToRuntime 做的事）
    //    屏幕上改的必须原样进 xml、重开还在。
    // ---------------------------------------------------------------
    std::printf("--- 回写草稿（= MotionPage::onBeforeSaveConfig 做的那一步）---\n");
    rt.setMotionAxis(draftAxis);
    rt.setMotionIo(draftIo);
    rt.setMotionPoints(draftPts);

    check(rt.saveConfig(kPath, Runtime::CfgMotion), "回写后存盘成功");
    rt.buildDefaultRig(2);
    check(rt.loadConfig(kPath, Runtime::CfgMotion), "回写后读盘成功");

    check(rt.motionAxis().runSpeed == 30000.0,
          "★ 轴运行速度读回来是 30000（实得 " + std::to_string(rt.motionAxis().runSpeed) + "）");
    check(rt.motionAxis().accel == 50000.0,
          "★ 轴加速度读回来是 50000（实得 " + std::to_string(rt.motionAxis().accel) + "）");
    check(rt.motionIo().zhendongpan == 7,
          "★ IO 振动盘读回来是 7（实得 " + std::to_string(rt.motionIo().zhendongpan) + "）");
    check(rt.motionPoints()[0].position == 33333,
          "★ 拍照脉冲点1 位置读回来是 33333（实得 " +
              std::to_string(rt.motionPoints()[0].position) + "）");
    check(rt.motionPoints()[1].delayMs == 9.0,
          "★ 拍照脉冲点2 延时读回来是 9.0（实得 " +
              std::to_string(rt.motionPoints()[1].delayMs) + "）");

    // ---------------------------------------------------------------
    // ④ ★★ 2026-09-21 吹气模式 A/B + 相机结果延时计数（`io.blowmode` / `io.camresultdelayms`）
    //    用户的口径：「**改了保存，重开还在**」。这两项直接决定"板卡到底吹不吹"，
    //    存不住就等于每次开软件都被悄悄切回默认 —— 一定要钉住。
    // ---------------------------------------------------------------
    rt.setMotionBlowMode(1);
    rt.setMotionCamResultDelayMs(150.0);
    // ★ 2026-09-21：这一项是"**一键统一**"—— 写进去要同时落到**各相机点位的「结果延时」**上
    //   （点位表才是唯一真相：它才是真正发给板卡 `Set_Trig_Camera_Delay_Count` 的值）。
    check(rt.motionPoints()[0].delayMs == 150.0,
          "★ 一键设结果延时 ⇒ 相机1 点位延时跟着变成 150（实得 " +
              std::to_string(rt.motionPoints()[0].delayMs) + "）");
    check(rt.saveConfig(kPath, Runtime::CfgMotion), "吹气模式/延时计数：存盘成功");
    rt.buildDefaultRig(2);
    check(rt.loadConfig(kPath, Runtime::CfgMotion), "吹气模式/延时计数：读盘成功");
    check(rt.motionBlowMode() == 1,
          "★ 吹气模式读回来是 1（B 板卡自动综合）（实得 " +
              std::to_string(rt.motionBlowMode()) + "）");
    check(rt.motionPoints()[0].delayMs == 150.0,
          "★ 相机1「结果延时」读回来是 150.0（实得 " +
              std::to_string(rt.motionPoints()[0].delayMs) + "）");
    check(rt.motionCamResultDelayMs() == 150.0,
          "★ 一键框读回来 = 相机1 的那个值 150.0（它只是回显，权威值是点位表）（实得 " +
              std::to_string(rt.motionCamResultDelayMs()) + "）");
    // 老配置（xml 里根本没有这两项）必须退回**默认 A / 100ms**，绝不"猜"成 B ——
    //   B 会放弃我们那套"有效票"口径（缺台按 Miss），不能悄悄切过去。
    //   ★ 造一份"老配置"：把刚写出来的 xml 里那两行删掉再读（= 用户升级前存的文件）。
    {
        std::ifstream in(kPath, std::ios::binary);
        std::stringstream ss;
        ss << in.rdbuf();
        in.close();
        std::string all = ss.str();
        std::string kept;
        size_t pos = 0;
        while (pos <= all.size())
        {
            const size_t nl  = all.find('\n', pos);
            const size_t end = (nl == std::string::npos) ? all.size() : nl;
            const std::string ln = all.substr(pos, end - pos);
            if (ln.find("blowmode") == std::string::npos &&
                ln.find("camresultdelayms") == std::string::npos)
            {
                kept += ln;
                kept += '\n';
            }
            if (nl == std::string::npos)
                break;
            pos = nl + 1;
        }
        std::ofstream out(kPath, std::ios::binary | std::ios::trunc);
        out << kept;
    }
    rt.setMotionBlowMode(1);              // 先写成非默认，才能证明"读盘把它盖回默认"
    check(rt.loadConfig(kPath, Runtime::CfgMotion), "老配置（没有这两项）：读盘成功");
    check(rt.motionBlowMode() == 0,
          "★ 老配置里没有 blowmode ⇒ 默认 A（我们综合），不是 B（实得 " +
              std::to_string(rt.motionBlowMode()) + "）");
    check(rt.motionCamResultDelayMs() == rt.motionPoints()[0].delayMs,
          "★ 一键框始终**镜像相机1 的结果延时**（权威值是点位表；实得 " +
              std::to_string(rt.motionCamResultDelayMs()) + " / 点位 " +
              std::to_string(rt.motionPoints()[0].delayMs) + "）");

    // ---------------------------------------------------------------
    // ⑤ ★★ 2026-09-22 新增：安全与监控第 4 条
    //    「光纤感应数在涨、而总吹料不涨，连续 N 秒（默认 200）→ 停机」
    //
    //    ① 参数必须跟着产品存档（和那三条一样，存在 `safety` 段）；
    //    ② 判据本身（`BlowStuckDetector`）必须**只在真卡住时报**：
    //       料停了不报、吹料正常不报、真·光纤涨吹料不涨才报。
    // ---------------------------------------------------------------
    {
        MotionSafety sf = rt.motionSafety();
        sf.stopOnBlowStuck = true;
        sf.blowStuckSec    = 200;
        // ★★★ 2026-10-20：自停后自动重启也必须**跟着产品存档**。
        //   （这条是补的 —— 头一版忘了在 runtime.cpp 的 `[safety]` 段加这两个键，
        //     现场表现就是"打勾 + 保存 + 应用 + 重开软件 ⇒ 又变回没勾"。）
        sf.stopOnBlowStuckAutoRestart = true;
        sf.blowStuckAutoRestartSec    = 3;
        // ★ 2026-10-20：判据②（欠账超限）也要跟着产品存档
        sf.stopOnBlowShortfall        = true;
        sf.blowShortfallPieces        = 55;
        rt.setMotionSafety(sf);
        check(rt.saveConfig(kPath, Runtime::CfgMotion), "吹料看护：存盘成功");
        // 先拆回默认，才能证明是**读盘**把它读回来的
        MotionSafety def = rt.motionSafety();
        def.stopOnBlowStuck = false;
        def.blowStuckSec    = 1;
        def.stopOnBlowStuckAutoRestart = false;
        def.blowStuckAutoRestartSec    = 99;
        def.stopOnBlowShortfall        = false;
        def.blowShortfallPieces        = 1;
        rt.setMotionSafety(def);
        check(rt.loadConfig(kPath, Runtime::CfgMotion), "吹料看护：读盘成功");
        check(rt.motionSafety().stopOnBlowStuck,
              "★ 「光纤涨而吹料不涨就停机」勾选读回来还是勾的（不是被重置）");
        check(rt.motionSafety().blowStuckSec == 200,
              "★ 秒数读回来是 200（实得 " +
                  std::to_string(rt.motionSafety().blowStuckSec) + "）");
        check(rt.motionSafety().stopOnBlowStuckAutoRestart,
              "★★★ 「自动重启」勾选**存盘/读盘后还在**"
              "（实得 " + std::to_string(rt.motionSafety().stopOnBlowStuckAutoRestart) + "）");
        check(rt.motionSafety().blowStuckAutoRestartSec == 3,
              "★★★ 「自动重启」秒数读回来是 3（实得 " +
                  std::to_string(rt.motionSafety().blowStuckAutoRestartSec) + "）");
        check(rt.motionSafety().stopOnBlowShortfall,
              "★★★ 「欠账超限就停机」勾选**存盘/读盘后还在**（实得 " +
                  std::to_string(rt.motionSafety().stopOnBlowShortfall) + "）");
        check(rt.motionSafety().blowShortfallPieces == 55,
              "★★★ 「欠账超限」颗数读回来是 55（实得 " +
                  std::to_string(rt.motionSafety().blowShortfallPieces) + "）");

        // ---- 判据：4 种序列 ----
        const std::uint64_t S = 1000000000ULL;    // 1 秒
        BlowStuckDetector d;

        // (1) 料停了（光纤不涨）→ 永远不报（那是"无物料停机"的事）
        d.reset();
        d.feed(0, 100, 100, 200);                 // 基线
        bool fired = false;
        for (std::uint64_t t = 1; t <= 400; ++t)
            if (d.feed(t * S, 100, 100, 200))     // 光纤/吹料都不动
                fired = true;
        check(!fired, "★ 光纤不涨（料停了）⇒ 这条看护**不报**（不抢无物料停机的活）");

        // (2) 吹料跟着涨（一切正常）→ 不报
        d.reset();
        d.feed(0, 100, 100, 200);
        fired = false;
        for (std::uint64_t t = 1; t <= 400; ++t)
            if (d.feed(t * S, 100 + t, 100 + t, 200))   // 每颗都吹出去了
                fired = true;
        check(!fired, "★ 光纤涨、吹料也涨 ⇒ 不报（就算 400 秒也不报）");

        // (3) 真卡住：光纤在涨、总吹料一直不动 → 到 200 秒报
        d.reset();
        d.feed(0, 1000, 500, 200);
        int   firedAt = -1;
        for (std::uint64_t t = 1; t <= 260 && firedAt < 0; ++t)
            if (d.feed(t * S, 1000 + t, 500, 200))      // 每 1 秒过一颗，一颗都没吹
                firedAt = static_cast<int>(t);
        check(firedAt > 0 && firedAt <= 205,
              "★★ 光纤在涨、总吹料 200 秒没动 ⇒ 报警停机（实得第 " +
                  std::to_string(firedAt) + " 秒）");

        // (4) 卡了 150 秒之后吹料又动了 → 窗口重开，再过 200 秒才报
        d.reset();
        d.feed(0, 1000, 500, 200);
        fired = false;
        for (std::uint64_t t = 1; t <= 150; ++t)
            if (d.feed(t * S, 1000 + t, 500, 200))
                fired = true;
        check(!fired, "★ 卡住 150 秒（还没到 200）⇒ 先不报");
        if (d.feed(151 * S, 1151, 501, 200))          // 吹料动了
            fired = true;
        check(!fired && !d.windowOpen(), "★ 吹料一恢复 ⇒ 窗口立刻关掉（重新计时）");
        fired = false;
        for (std::uint64_t t = 152; t <= 351; ++t)
            if (d.feed(t * S, 1151 + (t - 151), 501, 200))
                fired = true;
        check(!fired, "★ 恢复之后又只过了 200 秒（从 151 起算）⇒ 恰好到点前不报");

        // (5) 超过 1 秒窗口也得按**秒数**走（上面就是 200 秒；这里用 2 秒验证 sec 参数真的在用）
        d.reset();
        d.feed(0, 0, 0, 2);
        fired = (d.feed(1 * S, 1, 0, 2));            // 第 1 秒：开窗口
        check(!fired, "★ 窗口=2 秒：第 1 秒不报");
        fired = (d.feed(3 * S, 2, 0, 2));            // 第 3 秒：超时
        check(fired, "★★ 窗口=2 秒：第 3 秒报（秒数参数真的在用，不是写死 200）");

        // (6) 计数被清零（换班/重开板卡）⇒ 重新取基线，不误开窗口
        d.reset();
        d.feed(0, 900, 400, 200);
        fired = false;
        for (std::uint64_t t = 1; t <= 100; ++t)
            if (d.feed(t * S, 900 + t, 400, 200))
                fired = true;
        check(d.windowOpen() && !fired, "★ 先造一个「卡住中」的窗口（还没到点）");
        if (d.feed(101 * S, 0, 0, 200))               // 计数清零
            fired = true;
        check(!fired && !d.windowOpen(),
              "★★ 计数清零 ⇒ 窗口关掉、重新取基线（不把清零当成「光纤涨」）");
        fired = false;
        for (std::uint64_t t = 102; t <= 400; ++t)
            if (d.feed(t * S, 0, 0, 200))             // 清零后一直没料
                fired = true;
        check(!fired, "★ 清零之后没有新料 ⇒ 不报");
    }

    // ---------------------------------------------------------------
    // ⑥ ★★ 2026-10-20 新增：吹料看护自停 → **自动重启**
    //
    //    用户要求：「停机完毕多少秒再自动启动（输入框，默认 2 秒）。
    //    **因为停机是有延时的，一定要等延时完毕了、停了，才能启动**。
    //    而且启用也是调用正常的启动按钮。」
    //
    //    ⇒ 这里钉住三件事（`AutoRestartAfterBlowStuck` 是纯逻辑）：
    //      ① 没打勾 ⇒ 永不启动；
    //      ② **停机没完毕 ⇒ 等多久都不启动**（"必须等延时停机走完"这条硬规矩）；
    //      ③ 秒数从**停机完毕那一刻**起算，不是从停机那一刻。
    // ---------------------------------------------------------------
    {
        const std::uint64_t S = 1000000000ULL;
        using AR = AutoRestartAfterBlowStuck;
        auto isStart = [](AR::Action a) { return a == AR::Action::Start; };

        // ① 没打勾（调用方从不 arm）⇒ 停了、过 60 秒也不启动
        {
            AR a;
            bool started = false;
            for (std::uint64_t i = 0; i < 120; ++i)
                if (isStart(a.feed(i * S / 2, true, i > 4, 2)))
                    started = true;
            check(!started, "★★ 自动重启：**没打勾 ⇒ 永远不自动启动**");
        }

        // ② 打勾了，但"停机没完毕"（延时停机还在走）⇒ 等 60 秒也绝不启动
        {
            AR a;
            a.arm();
            bool started = false;
            for (std::uint64_t i = 0; i < 120; ++i)
                if (isStart(a.feed(i * S / 2, true, false, 2)))
                    started = true;
            check(!started,
                  "★★★ 自动重启：**停机没完毕 ⇒ 等 60 秒也绝不启动**"
                  "（必须等延时停机 15 秒走完 + 轴速=0 + 视觉收尾完）");
            check(a.waitingStop(), "★ 自动重启：此时状态机应该还在「等待停机完毕」");
        }

        // ③ 秒数从"停机完毕那一刻"起算：1.999 秒不启，2.0 秒启
        {
            AR a;
            a.arm();
            const std::uint64_t t0 = 5 * S;                 // 任意时刻"停机完毕"
            check(!isStart(a.feed(t0, true, true, 2)),      // 完毕这一拍：还不到
                  "★★ 自动重启：停机完毕当拍不启动");
            check(!isStart(a.feed(t0 + S, true, true, 2)),
                  "★★ 自动重启：完毕后 1.0 秒还不够");
            check(!isStart(a.feed(t0 + 2 * S - 1, true, true, 2)),
                  "★★ 自动重启：完毕后 1.999 秒还不够");
            check(isStart(a.feed(t0 + 2 * S, true, true, 2)),
                  "★★★ 自动重启：**完毕后满 2.0 秒 ⇒ 启动**");
        }

        // ④ 只触发一次（要再来一轮必须重新 arm —— 与"下次再发生还得自动启用"一致）
        {
            AR a;
            a.arm();
            a.feed(0, true, true, 2);
            check(isStart(a.feed(2 * S, true, true, 2)), "★ 自动重启：第一次触发");
            check(!isStart(a.feed(3 * S, true, true, 2)),
                  "★★ 自动重启：**只触发一次**，再喂也不会第二次启动");
            a.arm();                                        // 下一次自停
            a.feed(10 * S, true, true, 2);
            check(isStart(a.feed(12 * S, true, true, 2)),
                  "★★ 自动重启：**再发生一次（重新 arm）⇒ 还会自动启动**");
        }

        // ⑤ 倒计时中被取消（操作员按了开始 / 取消了打勾）⇒ 永不启动
        {
            AR a;
            a.arm();
            a.feed(0, true, true, 2);
            a.disarm();
            check(!isStart(a.feed(5 * S, true, true, 2)),
                  "★★ 自动重启：**倒计时中取消 ⇒ 立刻作废，永不启动**");
        }

        // ⑥ 没见过"停机中"就直接"完毕" ⇒ 不许启动
        //    （防：机器本来就是停的，一 arm 就当成"已经停完"⇒ 在延时停机走完前就启动）
        {
            AR a;
            a.arm();
            check(!isStart(a.feed(0, false, true, 0)),
                  "★★★ 自动重启：**没见过「停机中」⇒ 即使 stopFinished 也不启动**"
                  "（防止在延时停机走完之前就启动）");
        }

        // ⑦ 秒数 = 0 ⇒ 停机完毕的**同一拍**就启动（参数真的在用）
        {
            AR a;
            a.arm();
            a.feed(0, true, false, 0);
            check(isStart(a.feed(1, true, true, 0)),
                  "★★ 自动重启：秒数=0 ⇒ 停机完毕当拍就启动");
        }
    }

    // ---------------------------------------------------------------
    // ⑦ ★★ 2026-10-20 新增：**欠账超限**判据（`BlowShortfallDetector`）
    //
    //    用户原话：「光纤感应增加很多，但吹气那边**偶尔一颗**，也是异常情况，怎么监控？」
    //
    //    这条按**颗数**判、不按时间：欠账 = (光纤涨了几颗) − (吹料涨了几次)。
    //    上面那条「200 秒没吹」抓不到，因为它吹一颗就把窗口重开了。
    //
    //    ★ B 方案（用户选定）：**欠账还清（≤0）就自动归零、基线前移** ——
    //      恢复正常后不背旧账。
    // ---------------------------------------------------------------
    {
        // ① 每颗都吹 ⇒ 永不报
        {
            BlowShortfallDetector d;
            bool fired = false;
            for (unsigned long i = 1; i <= 200; ++i)
                if (d.feed(true, i, i, 20))
                    fired = true;
            check(!fired, "★★ 欠账：每颗都吹 ⇒ 200 颗也不报");
        }

        // ② 「偶尔吹一颗」：每 10 颗吹 1 次、上限 20 颗 ⇒ 二十几颗就报（不是等 200 秒）
        {
            BlowShortfallDetector d;
            int   fireAt = -1;
            unsigned long blow = 0;
            for (unsigned long f = 1; f <= 100; ++f)
            {
                if (f % 10 == 0) ++blow;
                if (d.feed(true, f, blow, 20)) { fireAt = static_cast<int>(f); break; }
            }
            check(fireAt > 0 && fireAt <= 30,
                  "★★★ 欠账：**10 颗吹 1 颗**、上限 20 ⇒ 第 " +
                      std::to_string(fireAt) + " 颗就报（旧判据要 200 秒才报）");
        }

        // ③ 彻底不吹 ⇒ 更早报
        {
            BlowShortfallDetector d;
            int fireAt = -1;
            for (unsigned long f = 1; f <= 100; ++f)
                if (d.feed(true, f, 0, 20)) { fireAt = static_cast<int>(f); break; }
            check(fireAt > 0 && fireAt <= 25,
                  "★★ 欠账：完全不吹 ⇒ 第 " + std::to_string(fireAt) + " 颗就报");
        }

        // ④ 停机中（active=false）⇒ 不判，且基线作废（不背停机那段的光纤）
        {
            BlowShortfallDetector d;
            d.feed(true, 100, 100, 20);
            check(!d.feed(false, 300, 100, 20),
                  "★★★ 欠账：**停机收尾中不判**（那 15 秒光纤还在涨、已经不吹了）");
            check(!d.feed(true, 301, 100, 20),
                  "★★★ 欠账：恢复后**以新基线为准**，不把停机那段算成欠账");
        }

        // ⑤ 计数被清零（开始 / 清计数 / Close）⇒ 重取基线，不报
        {
            BlowShortfallDetector d;
            d.feed(true, 500, 490, 20);
            d.feed(true, 515, 490, 20);              // 欠 15，还没到 20
            check(!d.feed(true, 5, 3, 20),
                  "★★ 欠账：计数被清零 ⇒ 重取基线（不能当成欠账变负几千）");
            check(d.shortfall() == 0, "★ 欠账：清零后欠账归 0");
        }

        // ⑥ ★ B 方案：欠账还清 ⇒ 自动归零，之后再欠不算旧账
        {
            BlowShortfallDetector d;
            d.feed(true, 100, 100, 20);
            d.feed(true, 119, 100, 20);              // 欠 19（未到 20）
            check(d.shortfall() == 19, "★ 欠账：此时欠 19 颗");
            d.feed(true, 119, 119, 20);              // 吹气追上 ⇒ 欠账还清
            check(d.shortfall() == 0,
                  "★★★ 欠账：**还清（≤0）⇒ 自动归零**（B 方案，不背旧账）");
            check(!d.feed(true, 138, 119, 20),
                  "★★ 欠账：旧账清了之后，再欠 19 颗**不会报**（不是累计到 38）");
        }

        // ⑦ 上限 0 ⇒ 欠 1 颗就报（参数真的在用）
        {
            BlowShortfallDetector d;
            d.feed(true, 10, 10, 0);
            check(d.feed(true, 11, 10, 0), "★★ 欠账：上限 0 ⇒ 欠 1 颗就报");
        }
    }

    std::remove(kPath);
    std::printf("\n%d PASS / %d FAIL\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
