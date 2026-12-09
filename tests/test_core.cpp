// 核心语义测试（无界面）。
//
// ★ 架构前提（用户 2026-09-12 明确）：**没有相机同步**。
//   相机(帧驱动，各拍各的) → 图像 → 计算单元 → NG/OK → 统计队列 → 统计单元。
//   所以这里**不测**跨相机的轮次对齐 / 屏障 —— 那玩意儿不存在。
//
// 验证的是：
//   1) 各相机算完就把判定丢进统计队列，统计单元每次按最旧优先取一批，基本不等
//   2) 相机掉一帧 → **回调当帧**就报警，不用等整轮对账
//   3) 一路稍慢 → 统计照常推进
//   4) 一路慢很多 → **不影响其他相机**（互不干扰），也不报什么"同步失败"
//   5) 算法跟不上 → 背压如实传导，绝不丢帧
//   6) 连续/触发两种模式走同一条回调
//   7) 采集缓冲池借空 → 等（背压的物理上限）
//   8) 相机数 1~10 可变
//   9) 真实相机开不起来 → 逐台回退 + 报警点名
//
// 跑法：build\Release\test_core.exe，退出码 0 = 全过。

#include <chrono>
#include <cmath>     // std::fabs（用例0d 比小数用）
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <thread>

#include "core/alarm.h"
#include "core/common.h"
#include "motion/piece_sync.h"   // ★ 吹气模式A：轮次号 ↔ 板卡件号（可单独测的纯逻辑）
#include "core/config_store.h"
#include "core/win_path.h"   // sysPath（用例0a2 的中文路径）
#include "core/image_transform.h"
#include "core/infer/model_path.h"
// 运行画面的显示开关（十字/网格/…）—— 软件级设置，存 <exe 旁>/app.xml。
// 用户 2026-09-21：「运行页，我取消十字架，**要保存这个状态**，下次启动就不应该有这个十字架」。
#include "core/run_view.h"
// 检测器工厂钩子（`g_rfDetrDetectorFactory`）——测试里要装一个**假的**：
// 开发机上没有真引擎，而"载了 7 类的模型、表里只有 6 行"这条必须能离线复现。
// 这个头**不含 CUDA/TensorRT 的头**（见它自己的说明），在 test_core 里 include 是安全的。
#include "core/infer/rfdetr_detector.h"
#include "core/runtime.h"
#include "core/algorithm_config.h"
#include "core/camera/cam_ds.h"
#include "core/camera/cam_haik.h"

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

// 模拟界面线程：把聚合器挂起的停机请求收掉
// 用例0a2 用：建目录（逐级），与 App::ensureDir 同一套 sysPath 规矩。
static void ensureDirForTest(const std::string& dir)
{
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i)
    {
        cur += dir[i];
        if (dir[i] == '/' || i + 1 == dir.size())
            ::CreateDirectoryA(yj::sysPath(cur).c_str(), nullptr);
    }
}

static void pumpStop(Runtime& rt, std::string* reason = nullptr)
{
    std::string r;
    if (rt.takeStopRequest(r) && reason)
        *reason = r;
}

static void runFor(Runtime& rt, int ms)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until)
    {
        pumpStop(rt);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

int main()
{
    {
        int count = 0;
        const char* const* vendors = supportedVendors(&count);
        check(count == 3 && std::string(vendors[0]) == "海康" &&
              std::string(vendors[1]) == "度申" && std::string(vendors[2]) == "迈德微视",
              "相机厂商注册保留海康度申并新增迈德微视");
    }
    // ★ **输出不缓冲**：万一中途段错误/断言挂了，前面已经跑过的用例不会连同行一起丢掉。
    //   （stdout 重定向到文件时是块缓冲，崩溃会把缓冲区里的东西全吞掉 —— 2026-09-15 踩到过。）
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    Runtime& rt = Runtime::get();

    // ================= 用例 0a：★ 日志时间戳（2026-10-20 用户要求）=================
    //
    // 背景：日志每行开头原来就是**写死的** `[  ----  ]`（`fprintf(f, "[  ----  ] %s\n", ...)`），
    //   一点时间信息都没有。于是现场问「吹料看护几点停的」只能靠"第几轮 + 光纤涨到多少"
    //   推算，误差几小时，**甚至分不清是昨天还是今天**（2026-10-20 真栽过一次）。
    // 用户原话：「**要有时间戳，不然都不知道什么时候的**」。
    //
    // 这条把格式钉死：`2026-10-20 14:23:37.123` = 23 个字符 + 固定分隔符位置。
    std::printf("\n=== 用例0a：日志时间戳格式 ===\n");
    {
        const std::string ts = yj::wallStamp();
        check(ts.size() == 23, "wallStamp() 长度 = 23（实得 " +
                                   std::to_string(ts.size()) + "：\"" + ts + "\"）");
        check(ts.size() == 23 && ts[4] == '-' && ts[7] == '-' && ts[10] == ' ' &&
                  ts[13] == ':' && ts[16] == ':' && ts[19] == '.',
              "wallStamp() 分隔符位置 = YYYY-MM-DD HH:MM:SS.mmm");
        bool digits = (ts.size() == 23);
        for (size_t i = 0; digits && i < ts.size(); ++i)
        {
            if (i == 4 || i == 7 || i == 10 || i == 13 || i == 16 || i == 19)
                continue;
            if (ts[i] < '0' || ts[i] > '9')
                digits = false;
        }
        check(digits, "wallStamp() 其余位置全是数字");
        // 年份必须是 20xx —— 防止 time_point 换算错成 1970 默认值而"看着像有时间"
        check(ts.size() == 23 && ts[0] == '2' && ts[1] == '0',
              "wallStamp() 年份以 20 开头（不是 1970 那种默认值）");
        std::printf("  当前时间戳：%s\n", ts.c_str());
    }

    // ================= 用例 0：★ 时间换算的单位（2026-09-14 栽过）=================
    //
    // 背景：`motion_host.cpp` 里「延时停机（秒）」被乘了【毫秒→纳秒】的系数（1e6），
    // 于是"延时 15 秒"实际只有 **15 毫秒** —— 现场表现是"按了停止几乎立刻就停"，
    // 用户报「延时这个逻辑你是不是没接上」。这类错**编译不报、跑起来也不报**，
    // 只能靠把换算关系钉死。
    std::printf("\n=== 用例0：时间换算单位 ===\n");
    {
        check(secToNs(1) == 1000000000ULL, "secToNs(1) == 1e9（秒→纳秒）");
        check(secToNs(15) == 15000000000ULL, "secToNs(15) == 15e9 —— 不是 15e6");
        check(msToNs(1) == 1000000ULL, "msToNs(1) == 1e6（毫秒→纳秒）");
        check(msToNs(2500) == 2500000000ULL, "msToNs(2500) == 2.5e9（母工程那 2.5 秒进料延时）");
        // ★ 最容易写混的那一条：秒和毫秒**差 1000 倍**，别把 sec 喂给 msToNs。
        check(secToNs(15) / msToNs(15) == 1000ULL, "秒与毫秒的换算差 1000 倍");
        check(nowMs() == nowNs() / 1000000ULL, "nowMs() 与 nowNs() 的关系一致");
    }

    // ================= 用例 0a2：**中文路径**（产品目录名那条链）=================
    //
    // 用户 2026-09-15：「我保存工程，如果工程名是中文，保存的路径的文件夹显示是中文乱码」。
    // 真因：内部是 UTF-8，而 `CreateDirectoryA` / `fopen` / tinyxml2 这些**窄字符**接口
    //   按**系统 ANSI 代码页**解释字节 —— ANSI 是 GBK 的机器上目录名就成乱码了。
    // 修法见 `core/win_path.h`（`sysPath` / `fromSysPath`）。
    //
    // ⚠ 本用例**必须真的建目录、真的存盘再读回来** —— 只测两个转换函数是测不到
    //   "有没有在调用点上用上"的（那种漏一处的情况，编译一样过）。
    std::printf("\n=== 用例0a2：中文路径（建目录 / 存配置 / 读回来）===\n");
    {
        const std::string u8dir = "test_u8_默认产品";

        // ① 转换本身：往返一致（UTF-8 → 系统码页 → UTF-8）
        check(yj::fromSysPath(yj::sysPath(u8dir)) == u8dir,
              "★ sysPath / fromSysPath 往返一致（中文）");
        check(yj::sysPath("abc") == "abc", "纯 ASCII 是恒等变换（不折腾 exe 旁那些路径）");

        // ② 建目录：磁盘上落的名字必须是**正确中文**（不是乱码）
        ensureDirForTest(u8dir);
        check(::GetFileAttributesA(yj::sysPath(u8dir).c_str()) != INVALID_FILE_ATTRIBUTES,
              "★ 中文目录按正确名字建出来了（GBK 机器上这里能验出乱码）");
        // 反证：**乱码名字**那次不该存在（旧写法会建出 `test_u8_榛樿浜у搧` 这种）
        check(::GetFileAttributesA(u8dir.c_str()) == INVALID_FILE_ATTRIBUTES ||
                  yj::sysPath(u8dir) == u8dir,
              "★ 没在磁盘上留下乱码名（ANSI=UTF-8 的机器上两者本来就相同）");

        // ③ 存配置 → 读回来（这就是「保存工程」那条路的最小复现）
        ini::Document d;
        ini::put(d, "sec", "k", std::string("中文值"));
        ini::put(d, "sec", "n", static_cast<long>(123));
        check(ini::save(u8dir + "/t.xml", d), "★ 往**中文目录**里存配置成功");

        ini::Document back;
        check(ini::load(u8dir + "/t.xml", back), "★ 从**中文目录**里读配置成功");
        check(ini::getStr(back, "sec", "k", "") == "中文值", "★ 中文内容原样读回");
        check(ini::getLong(back, "sec", "n", 0) == 123, "★ 数值也原样读回");

        // 清场（测试自己建的东西自己删）
        ::DeleteFileA(yj::sysPath(u8dir + "/t.xml").c_str());
        ::RemoveDirectoryA(yj::sysPath(u8dir).c_str());
    }

    // ================= 用例 0b：统计汇总（结果统计页的数据源）=================
    //
    // 2026-09-14 把「按小时 / 按类别 / 最近记录」从**写死的演示数据**换成真统计，
    // 数据在 `Runtime::tallyPiece()` 里**每颗料累加一次**。这里把那条路钉住 ——
    // 不然只有上真机跑产线才验得了，而"演示数据看着也像真的"正是上一版的毛病。
    std::printf("\n=== 用例0b：统计汇总 tallyPiece / statsSnapshot ===\n");
    {
        Runtime& rt2 = Runtime::get();
        rt2.resetCounters();

        Aggregator::RoundResult rr;
        rr.state  = ResultState::Ng;
        rr.reason = "roi_ng";
        rr.classHits.push_back({"defect_crack", 2});
        rr.classHits.push_back({"defect_blob", 1});
        rt2.tallyPiece(rr);

        Aggregator::RoundResult ok2;
        ok2.state  = ResultState::Ok;
        ok2.reason = "all_roi_ok";
        ok2.classHits.push_back({"defect_crack", 1});
        rt2.tallyPiece(ok2);

        const Runtime::StatsSnapshot st = rt2.statsSnapshot();
        check(st.pieces == 2, "累计颗数 = 2");
        check(st.recent.size() == 2, "最近记录 2 条");
        // ⚠ 顺序别搞反：上面先 tally 了那颗 NG，**后** tally 那颗 OK ——
        //   「新的在前」意味着 front() 是**后**加进去的 OK。
        check(st.recent.size() == 2 &&
              st.recent.front().ok && !st.recent.back().ok,
              "最近记录**新的在前**（front = 后加的 OK，back = 先加的 NG）");

        unsigned long crack = 0, blob = 0;
        for (const auto& c : st.classes)
        {
            if (c.name == "defect_crack") crack = c.count;
            if (c.name == "defect_blob")  blob  = c.count;
        }
        check(crack == 3, "类别 defect_crack 累计 3（2 + 1，跨颗累加）");
        check(blob  == 1, "类别 defect_blob 累计 1");

        check(st.hours.size() == 1, "按小时只有 1 个桶（同一个小时）");
        check(!st.hours.empty() && st.hours[0].total == 2 && st.hours[0].ng == 1,
              "小时桶：产能 2 / NG 1");
        // ★ 小时桶**必须带日期**（用户 2026-09-14：「隔天 或隔小时，这个就不能继承」）——
        //   不带日期的话，昨天的 08:00 会和今天的 08:00 并成一行。
        check(!st.hours.empty() && st.hours[0].year >= 2020 && st.hours[0].hour >= 0 &&
              st.hours[0].hour <= 23,
              "★ 小时桶带日期 + 24 小时制（0..23）");
        check(st.days.size() == 1, "按天只有 1 个桶（同一天）");
        check(!st.days.empty() && st.days[0].total == 2 &&
              st.days[0].ok == 1 && st.days[0].ng == 1,
              "★ 天桶：产能 2 / OK 1 / NG 1");

        // 清零要清干净 —— 不然会出现"上面归零了、下面还留着上一批"的怪画面
        rt2.resetCounters();
        const Runtime::StatsSnapshot cleared = rt2.statsSnapshot();
        check(cleared.pieces == 0 && cleared.classes.empty() &&
              cleared.hours.empty() && cleared.days.empty() && cleared.recent.empty(),
              "计数清零把统计汇总一起清干净");
    }

    // ================= 用例 0c：统计的持久化（重开软件能接上）=================
    //
    // 用户 2026-09-14：「重新打开软件，**之前的记录还在，而且能接上**，除非手动清 0。
    //   这些记录要**轻量**，不然硬盘频繁写那就麻烦」。
    //   这里验的就是"存→清→读回来"这条路（节流策略另说，那是运行时行为）。
    std::printf("\n=== 用例0c：统计持久化（存盘 -> 清空 -> 读回）===\n");
    {
        Runtime& rt3 = Runtime::get();
        // 放在 exe 旁的临时文件里，测完删掉
        const std::string statsFile = std::string("test_stats_tmp.xml");

        rt3.setStatsFile(statsFile);       // 先切到它（会清空并尝试读，文件不存在=从零开始）
        rt3.resetCounters();

        Aggregator::RoundResult a1;
        a1.state = ResultState::Ng;
        a1.reason = "roi_ng";
        a1.classHits.push_back({"defect_crack", 2});
        rt3.tallyPiece(a1);
        Aggregator::RoundResult a2;
        a2.state = ResultState::Ok;
        a2.reason = "all_roi_ok";
        rt3.tallyPiece(a2);

        check(rt3.saveStats(), "统计落盘成功");

        // 换到另一个文件 → 内存被清空（这就是"重开软件"的效果）
        rt3.setStatsFile("test_stats_tmp2.xml");
        {
            const Runtime::StatsSnapshot empty = rt3.statsSnapshot();
            check(empty.pieces == 0 && empty.classes.empty() && empty.recent.empty(),
                  "换文件后内存已清空（模拟重开软件）");
        }

        // 换回来 → 应该把刚才那份读回来，而且**接着数**
        rt3.setStatsFile(statsFile);
        {
            const Runtime::StatsSnapshot back = rt3.statsSnapshot();
            check(back.pieces == 2, "★ 重开后累计颗数接上了（2）");
            check(back.totalOk == 1 && back.totalNg == 1,
                  "★ 总 OK / 总 NG 也接上了（各 1）—— 用户要的「总产能/总OK/总NG」就是这三个");
            check(back.recent.size() == 2, "★ 最近记录也接上了（2 条）");
            unsigned long crack = 0;
            for (const auto& c : back.classes)
                if (c.name == "defect_crack") crack = c.count;
            check(crack == 2, "★ 按类别计数接上了（defect_crack = 2）");
            check(back.hours.size() == 1, "按小时桶接上了");

            // 接着数：再加一颗 → 变 3，而不是从 0 重来
            Aggregator::RoundResult a3;
            a3.state = ResultState::Ok;
            rt3.tallyPiece(a3);
            check(rt3.statsSnapshot().pieces == 3, "★ 在接上的基础上继续累加（2 → 3）");
        }

        // 清零 → 立刻落盘 → 再读回来应该是空的（"除非手动清 0"）
        rt3.resetCounters();
        rt3.setStatsFile("test_stats_tmp2.xml");   // 切走再切回，强制重新读盘
        rt3.setStatsFile(statsFile);
        {
            const Runtime::StatsSnapshot cleared = rt3.statsSnapshot();
            check(cleared.pieces == 0 && cleared.recent.empty(),
                  "★ 手动清 0 之后重开也是空的（清 0 落了盘）");
        }

        std::remove(statsFile.c_str());
        std::remove("test_stats_tmp2.xml");
        std::remove((statsFile + ".tmp").c_str());
        rt3.setStatsFile(std::string());   // 测完断开，免得后面误写
    }

    // ================= 用例 0d：来料速度（颗/秒 · 颗/分 · 颗/时）=================
    //
    // 用户 2026-09-14：「统计那里、本次运行，增加三个显示：进来的物料、速度、
    //   一秒钟几颗，然后乘以 60 就一分钟，然后是小时」，随后**当场纠正**：
    //   「记住，这个秒 分 时，这个**不是平均值，是即时的**，就是看看来料有多快」。
    //
    // → 这里钉的就是那句话：**数的是"刚过去的那一秒真进来几颗"**，
    //   分/时是它 ×60 / ×3600。⚠ **不是"最近 60 秒的总和"**（那是平均值）——
    //   这正是最容易又写回去的地方，所以单独立用例。
    std::printf("\n=== 用例0d：来料平均速度 / 产能（母工程 getAverageCount 的口径）===\n");
    {
        Runtime& rt4 = Runtime::get();

        auto tallyOk = [&rt4](int n) {
            for (int i = 0; i < n; ++i)
            {
                Aggregator::RoundResult r;
                r.state = ResultState::Ok;
                rt4.tallyPiece(r);
            }
        };
        // 把 n 颗料**压在同一个 wall-clock 秒里**数完，s0 回传那一秒。
        // ⚠ 必须这样：跨秒的话这 n 颗会被分进两个桶，而"瞬时速度"只看刚过去的
        //   一秒，断言就会莫名其妙地少 —— 那是**测试自己的抖动**，不是产品的问题。
        //   （同一秒内几次自增是微秒级的，跨秒概率极低；真碰上了重来一次。）
        auto tallyInOneSecond = [&](int n, std::time_t& s0) -> bool {
            for (int attempt = 0; attempt < 5; ++attempt)
            {
                s0 = std::time(nullptr);
                tallyOk(n);
                if (std::time(nullptr) == s0)
                    return true;          // n 颗都落在 s0 这一秒里
            }
            return false;
        };
        // 等到跨过 s0 这一秒（速度只在**完整的一秒**上算：半秒去数只能数到一半，
        // 显示出来就是每秒钟头往上涨的计数器，不像速度）
        auto waitPast = [](std::time_t s0) {
            for (int i = 0; i < 700 && std::time(nullptr) == s0; ++i)   // 最多 ~1.4s
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        };

        rt4.resetCounters();   // 清零 = 本轮计数从头开始
        {
            const Runtime::RateInfo r0 = rt4.rates();
            check(r0.avgPerSec == 0.0 && r0.avgPerMin == 0 && r0.avgPerHour == 0 &&
                      r0.runSec == 0 && r0.runCount == 0,
                  "刚清零：平均三个数全 0、runSec=runCount=0（还没开始数）");
        }

        // ---- 第 1 秒：数 7 颗 ----
        const int kSec1 = 7;
        std::time_t s1 = 0;
        check(tallyInOneSecond(kSec1, s1), "测试前置：7 颗都落在同一秒里");
        {
            // ★ 这一秒还没走完 → **已跑秒数还是 0** → 平均先给 0。
            //   ⚠ 不能拿"7 颗 ÷ 0 秒"去编一个数出来（母工程的 elapsed()/1000
            //     同样是整秒截断，第一秒内它也是 0）。
            const Runtime::RateInfo rMid = rt4.rates();
            check(rMid.runCount == (unsigned long)kSec1, "★ 累计颗数当场就 +1（7 颗）");
            check(rMid.runSec == 0 ? rMid.avgPerSec == 0.0
                                   : std::fabs(rMid.avgPerSec -
                                               double(kSec1) / double(rMid.runSec)) < 1e-9,
                  "★ 不满一秒（runSec=0）就先给 0 —— 不拿「7 颗 ÷ 0 秒」编数");
        }
        waitPast(s1);
        {
            const Runtime::RateInfo r1 = rt4.rates();
            check(r1.runCount == (unsigned long)kSec1, "★ 累计颗数 = 7");
            check(r1.runSec >= 1, "★ 已跑秒数 ≥ 1（分母就是它）");
            check(std::fabs(r1.avgPerSec - double(kSec1) / double(r1.runSec)) < 1e-9,
                  "★ 平均颗/秒 = 累计颗数 ÷ 已跑秒数（母工程 getAverageCount 的式子）");
            check(r1.avgPerMin == (unsigned long)(r1.avgPerSec * 60.0 + 0.5),
                  "★ 颗/分 = 平均秒值 × 60（就是用户说的「乘以 60 就一分钟」）");
            check(r1.avgPerHour == (unsigned long)(r1.avgPerSec * 3600.0 + 0.5),
                  "★ 颗/时 = 平均秒值 × 3600");
        }

        // ---- 第 2 秒：只数 3 颗 → **平均不能被这一秒带跑** ----
        // ★★ 这一条是本用例的重点：
        //   全程 10 颗 ÷ 2 秒 = 5.0（或 ÷3 秒 = 3.33）；
        //   写成"刚过去那一秒的瞬时值"会得到 3 —— 编译一样通过，只能靠这里分辨。
        const int kSec2 = 3;
        std::time_t s2 = 0;
        check(tallyInOneSecond(kSec2, s2), "测试前置：3 颗都落在同一秒里");
        waitPast(s2);
        {
            const Runtime::RateInfo r2 = rt4.rates();
            check(r2.runCount == (unsigned long)(kSec1 + kSec2),
                  "★ 累计颗数 = 7 + 3 = 10（累计不随任何窗口裁剪丢掉）");
            check(r2.runSec >= 2, "★ 已跑秒数 ≥ 2");
            check(std::fabs(r2.avgPerSec -
                            double(kSec1 + kSec2) / double(r2.runSec)) < 1e-9,
                  "★★ 平均颗/秒 = 10 ÷ 已跑秒数 —— 是「平均」，不是「这一秒 3 颗」");
            // ★★ 这条是关键分辨：瞬时值只会是 3，而平均值是 5.0 / 3.33 / 2.5…
            //    写成"平均就是这一秒"会在这里挂掉。
            check(std::fabs(r2.avgPerSec - double(kSec2)) > 1e-9,
                  "★★ 平均 ≠ 刚过去那一秒的瞬时值 3（否则就是同一栏数了）");
        }

        // ---- 第 3 秒：一颗都不来 → **平均不掉到 0**（被摊薄，这正是"产能"该有的样子）----
        waitPast(std::time(nullptr));
        {
            const Runtime::RateInfo r3 = rt4.rates();
            check(r3.runCount == (unsigned long)(kSec1 + kSec2), "★ 没来料：累计颗数不变");
            check(r3.avgPerSec > 0.0,
                  "★ 没来料的那一秒平均**不掉到 0** —— 分母含空转，是被摊薄（母工程口径）");
            check(std::fabs(r3.avgPerSec -
                            double(kSec1 + kSec2) / double(r3.runSec)) < 1e-9,
                  "★ 摊薄后仍然是「累计 ÷ 已跑秒数」");
        }

        // ---- ★★「重新统计」**只清这一栏**（秒/分/时），别的统计一个都不动 ----
        //   用户 2026-09-15：「平均那一行…单独一个按钮「重新统计」，
        //     意思是**单独这个 秒 分 时**重新统计」。
        //   ⚠ 这条最容易悄悄改坏：把 `resetRateStats()` 写成 `resetCounters()`
        //     编译一样通过 —— 但那样一点就把总产能/按小时/按天全清了。
        {
            const Runtime::StatsSnapshot before = rt4.statsSnapshot();
            check(before.pieces > 0, "测试前置：总产能 > 0（下面要验它**没被动过**）");
            check(!before.recent.empty() && !before.hours.empty(),
                  "测试前置：最近记录 / 按小时 都有数");

            rt4.resetRateStats();
            const Runtime::RateInfo r5 = rt4.rates();
            check(r5.avgPerSec == 0.0 && r5.avgPerMin == 0 && r5.avgPerHour == 0 &&
                      r5.runSec == 0 && r5.runCount == 0,
                  "★★「重新统计」把这一栏（颗/秒 · 颗/分 · 颗/时）清零");

            const Runtime::StatsSnapshot after = rt4.statsSnapshot();
            check(after.pieces == before.pieces && after.totalOk == before.totalOk &&
                      after.totalNg == before.totalNg,
                  "★★「重新统计」**不动总产能 / 总 OK / 总 NG**（那是「计数清零」的活）");
            check(after.recent.size() == before.recent.size() &&
                      after.hours.size() == before.hours.size() &&
                      after.days.size() == before.days.size() &&
                      after.classes.size() == before.classes.size(),
                  "★★ 最近记录 / 按小时 / 按天 / 类别 —— 一个都没动");
        }

        // ---- 「计数清零」= 本轮从头开始（累计颗数与起点一起清）----
        //   不清的话，点完清零数字全归零、唯独产能还挂着上一轮的值，像没清干净。
        rt4.resetCounters();
        {
            const Runtime::RateInfo r4 = rt4.rates();
            check(r4.avgPerSec == 0.0 && r4.avgPerMin == 0 && r4.avgPerHour == 0 &&
                      r4.runSec == 0 && r4.runCount == 0,
                  "★ 计数清零把平均那一栏（累计颗数 / 已跑秒数）一起清掉");
        }
    }

    // ★ 这个测试**显式**要合成台架。
    //   生产路径已经**没有仿真**了（Runtime::useRealCameras_ 默认 true，
    //   真机开不起来的那一路就是 nullptr，不再回退合成 —— 见 runtime.cpp 的 rebuild）。
    //   这里验的是流水线语义（不丢帧/背压/汇总），跟硬件无关，所以显式要合成。
    rt.setUseRealCameras(false);


    // ================= 用例 0d2：**开始之后不该再载一次模型**（2026-09-15 现场坑）=================
    //
    // 用户 2026-09-15：「**加载模型后就预热**，包括重新换模型加载模型也预热；
    //   **点击开始命令就不能预热**」。
    //
    // 现场那个坑：`setAlgorithmConfig()` 在配置推下来时会挂一次 reloadPending_，
    // 而**准备阶段同步建完**（`prepareDetector`）之后**没人清它** → 那个重载一直挂着，
    // 因为工作线程卡在"等第一帧"上（硬触发模式下板卡不动就没帧）→
    // **点「开始」之后的第一帧**才执行：4 台又各载一次引擎 + 各预热 5 遍
    //（实测 148/187/387/276 ms，还抢同一张 GPU）→ 头几帧全被占掉（没框），
    //  预热完攒下的判定一次性涌出 → 用户看到的「**前几张没框 → 第 4、5 帧一下子框很多**」。
    //
    // ⚠ 这条断言必须**真的让它跑起来**：只测"标志被清了"是测不到"loop 会不会消费它"的。
    std::printf("\n=== 用例0d2：准备阶段建好之后，开始不会再载一次模型 ===\n");
    {
        Runtime& rtx = Runtime::get();

        // ⚠ 前置：**先把台架建起来**。`rebuild()` 在 `inject_` 为空时是直接 return 的，
        //   而前面那些用例还没建过相机（新 Runtime 是 0 台）→ `pipeline(0)` 会是 nullptr。
        if (rtx.cameraCount() < 1)
            rtx.setCameraCount(1);
        runFor(rtx, 150);
        check(rtx.cameraCount() >= 1, "测试前置：台架至少 1 台相机");

        CameraPipeline* p0 = rtx.pipeline(0);
        check(p0 != nullptr, "测试前置：有第 1 路流水线");
        if (p0 != nullptr)     // ★ 判空再解引用 —— 前置挂了就直接停，别段错误把后面的用例也带走
        {
            // ★ **把工作线程停下来** —— 真机上"准备阶段"就是这个状态：
            //   线程在跑时 `prepareDetector` 只能**延迟**重载，只有线程没跑才会**同步**建。
            p0->prepareDetector(nullptr);
            p0->stop();
            runFor(rtx, 80);

            // ① 换模型（换个 key）→ `setAlgorithmConfig` 会挂上"待重载"
            AlgorithmConfig a = p0->algorithmConfig();
            a.modelUnloaded = !a.modelUnloaded;   // 桩也编得过，不用真模型
            p0->setAlgorithmConfig(a);
            check(p0->reloadPending(), "★ 换了模型 → 挂上「待重载」");

            // ② ★★★ **准备阶段（同步建）之后，待重载必须被清掉** —— 这就是现场那个坑的修法：
            //    不清的话它一直挂着（工作线程卡在"等第一帧"上），
            //    直到**点「开始」之后的第一帧**才执行 → 那时又载一次模型 + 预热一遍。
            p0->prepareDetector(nullptr);
            check(!p0->reloadPending(),
                  "★★ 准备阶段建完就把「待重载」清掉（否则它会在开始的第一帧才执行）");

            // ③ 真跑起来：**不该再多建一次**
            const int n1 = p0->detectorBuildCount();
            rtx.startRun();
            runFor(rtx, 400);                     // 合成相机会出帧 → 工作线程会消费重载（如果还挂着）
            check(p0->detectorBuildCount() == n1,
                  "★★ **开始之后第一帧不会再载一次模型** —— 多一次就是「开始才预热」那个坑");
            rtx.stopRun();
            runFor(rtx, 100);
        }
    }

    // ================= 用例 0e：模型路径解析（选文件夹 vs 选文件）=================
    //
    // 用户 2026-09-15：「yj 和 rf 两个工程的加载模型，都有问题，**点击浏览，应该是
    //   选择文件夹而不是文件**。我会做成标准的 **best.trt** 和 **predefined_classes.txt**
    //   类别文件，**没有这两个文件你就提示就可以了**」。
    //
    // 所以约定是"**一个模型文件夹**"，界面上选文件夹、引擎自己去找里面的 best.trt。
    // 这里把那条解析规则钉住 —— 它错了就是"选了文件夹却说加载失败"，
    // 而且只有上真机才看得出来（编译、测试全绿）。
    std::printf("\n=== 用例0e：模型路径解析（文件夹 vs 文件）===\n");
    {
        const std::string dir = "test_model_dir_tmp";
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);

        // ① 空文件夹：解析不出来，而且**原因要点名 best.trt**（现场照着提示就知道该放什么）
        {
            std::string why;
            const std::string r = resolveModelFile(dir, &why);
            check(r.empty(), "空文件夹：解析不出模型文件");
            check(why.find("best.trt") != std::string::npos,
                  "★ 原因里点名 best.trt（用户要的「没有这两个文件就提示」）");
        }

        // ② 放上标准文件 → 解析到 best.trt
        { std::ofstream f(dir + "/best.trt", std::ios::binary); f.put('x'); }
        { std::ofstream f(dir + "/predefined_classes.txt"); f << "luosi\n"; }
        {
            std::string why;
            const std::string r = resolveModelFile(dir, &why);
            check(r == dir + "/best.trt", "★ 文件夹里有 best.trt → 解析到它");
        }

        // ③ 只有 best.engine 也认
        std::filesystem::remove(dir + "/best.trt", ec);
        { std::ofstream f(dir + "/best.engine", std::ios::binary); f.put('x'); }
        {
            std::string why;
            const std::string r = resolveModelFile(dir, &why);
            check(r == dir + "/best.engine", "只有 best.engine 也认");
        }

        // ④ ★ 兼容老配置：直接给**文件**路径 → 原样返回
        //    （现有配置里存的是 .../model/best.trt 这种文件路径，不能因为界面上改成
        //      选文件夹就把老配置读废了）
        {
            std::string why;
            const std::string file = dir + "/best.engine";
            check(resolveModelFile(file, &why) == file,
                  "★ 老配置里存的「文件路径」照样能用（原样返回）");
        }

        // ⑤ 空路径
        {
            std::string why;
            check(resolveModelFile("", &why).empty(), "空路径 → 解析不出");
            check(!why.empty(), "空路径也给原因（界面要显示）");
        }

        // ⑥ ★★ **文件夹交给 fopen 一定失败** —— 这条钉住的是
        //    `Runtime::loadAlgorithmModel` 里那个"模型文件打不开"的**假报错**。
        //
        //    用户 2026-09-15 起「浏览」存的是**文件夹**，而 Windows 上
        //    `fopen(目录)` 失败（errno=EACCES）。所以那道校验**必须先用
        //    resolveModelFile 解析**；直接 fopen 配置里那个值，就会在
        //    "文件夹完全正常"的情况下弹出「模型文件打不开」，而引擎其实载得上。
        {
            std::FILE* fp = std::fopen(dir.c_str(), "rb");
            if (fp) std::fclose(fp);
            check(fp == nullptr,
                  "★ fopen(文件夹) 在 Windows 上失败 —— 所以校验必须先 resolveModelFile");
        }

        std::filesystem::remove_all(dir, ec);
    }

    // ================= 用例 1：正常路径 — 零等待汇总 =================
    std::printf("\n=== 用例1：5 相机正常运行，轮次应零等待汇总 ===\n");
    rt.buildDefaultRig(5);
    rt.clearInjections();
    g_alarms.clear();
    rt.startRun();
    runFor(rt, 1200);

    {
        const Runtime::Snap s = rt.snapshot();
        std::printf("  轮次=%llu 零等待=%llu 超时=%llu 最大等待=%lluus OK=%ld NG=%ld\n",
                    static_cast<unsigned long long>(s.rounds),
                    static_cast<unsigned long long>(s.zeroWait),
                    static_cast<unsigned long long>(s.timeouts),
                    static_cast<unsigned long long>(s.maxWaitUs),
                    s.ok, s.ng);

        check(s.rounds > 0, "有轮次被汇总");
        check(s.timeouts == 0, "正常路径没有超时");

        // 各相机算完就把判定丢进统计队列，带输出相机一触发，队列里**必然已有货**
        // —— 所以统计单元几乎从不等待。这就是第 21 条"最后一个相机不会等前面相机"：
        // 不是靠"假设前序算得快"，而是根本没有"等"这一步。
        check(s.zeroWait * 2 >= s.rounds, "★ 零等待完成占多数（队列里直接有货，不用等）");
        // ★ 2026-09-21（与 img_jiheyj 同一口径，见 pipeline.h::setTriggerBase）：
        //   ① 现在「一条都没到」的那一轮**也要等满汇总窗口再出判决**（生产口径：
        //      跳过 = 运控收不到结果，那块料既不吹也不报）⇒ 这种轮会等满 50ms 窗口；
        //   ② 全机共用脉冲基准之后，**开始那几轮**天然可能缺台 —— 设备刚起流时
        //      有的相机还没接上脉冲总线，它那几轮就是"真的没拍"，属于正常现象。
        //   所以门槛放到"窗口 + 处理余量"。
        check(s.maxWaitUs < 70000, "即便有等待也在窗口量级（≤ 50ms 窗口 + 余量）");
        check(g_alarms.count(AlarmKind::FrameDrop) == 0, "正常路径没有丢帧报警");
    }
    rt.stopRun();

    // ================= 用例 2：丢帧 → 当场报警 =================
    std::printf("\n=== 用例2：3 号相机每 10 帧丢 1 帧，应立刻报警 ===\n");
    rt.buildDefaultRig(5);
    g_alarms.clear();
    rt.injectDrop(2, 10);   // 3 号相机，每 10 帧丢 1 帧
    rt.startRun();
    runFor(rt, 1500);
    rt.stopRun();

    {
        const uint64_t drops = g_alarms.count(AlarmKind::FrameDrop);
        std::printf("  丢帧报警次数=%llu\n", static_cast<unsigned long long>(drops));
        check(drops > 0, "掉帧被抓到并报警");

        const auto recent = g_alarms.recent(50);
        bool sawCam3 = false;
        std::string sample;
        for (const AlarmEvent& e : recent)
        {
            if (e.kind == AlarmKind::FrameDrop && e.cameraIndex == 2)
            {
                sawCam3 = true;
                if (sample.empty())
                    sample = e.text;
            }
        }
        check(sawCam3, "丢帧报警能指明是哪台相机（不是只给一个计数）");
        if (!sample.empty())
            std::printf("  丢帧样本：%s\n", sample.c_str());

        CameraPipeline* p3 = rt.pipeline(2);
        check(p3 != nullptr && p3->stats().dropped > 0, "该相机的丢帧计数在涨");
    }

    // ================= 用例 3：一路稍慢但仍跟得上 → 窗口内补齐 =================
    // 注意这里用「算法耗时」而不是「采集延迟」来制造"稍慢"：
    // 采集延迟会让这一路每帧都晚固定时间，累计下来必然掉队一整轮（那是用例 5 的情形）；
    // 算法耗时只要小于帧周期，就只是每轮晚一点收工，仍然跟得上 —— 这才是
    // 现场说的"前面相机算得慢一点，末相机等一下下"。
    std::printf("\n=== 用例3：3 号相机算法多耗 15ms（< 帧周期 40ms），应在窗口内补齐 ===\n");
    rt.buildDefaultRig(5);
    rt.clearInjections();
    g_alarms.clear();
    rt.setAlgoDelay(2, 15000);
    rt.aggregator().setTimeoutMs(50);
    rt.startRun();
    runFor(rt, 1500);
    rt.stopRun();

    {
        const Runtime::Snap s = rt.snapshot();
        std::printf("  轮次=%llu 零等待=%llu 超时=%llu 最大等待=%lluus\n",
                    static_cast<unsigned long long>(s.rounds),
                    static_cast<unsigned long long>(s.zeroWait),
                    static_cast<unsigned long long>(s.timeouts),
                    static_cast<unsigned long long>(s.maxWaitUs));
        check(s.rounds > 0, "稍慢的一路仍能汇总出轮次");
        check(s.timeouts == 0, "窗口内没有触发超时");
        check(s.maxWaitUs > 0, "确实产生过等待（说明窗口真的在起作用）");
        // ★ 同上：现在"没货的那一轮"也要等满窗口再出判决，所以允许窗口 + 少量处理余量。
        check(s.maxWaitUs < 70000, "等待没有超出 50ms 窗口太多（窗口 + 余量）");
    }

    // ================= 用例 4：一路慢下来 → 不影响其他相机 =================
    // ★ 用户 2026-09-12 明确「没有相机同步」。所以一路相机慢下来**不会**导致
    //   什么"同步失败"——它只是自己那一份判定到得晚（统计队列按最旧优先取，
    //   自然会先取到早到的那些）。这正是第 14 条要的「多相机并行、互不干扰」。
    std::printf("\n=== 用例4：3 号相机每帧晚 200ms → 统计照常，其他相机不受影响 ===\n");
    rt.buildDefaultRig(5);
    rt.clearInjections();
    g_alarms.clear();
    rt.injectDelay(2, 200);
    rt.startRun();
    runFor(rt, 2000);
    rt.stopRun();

    {
        const Runtime::Snap s = rt.snapshot();
        CameraPipeline::Stats st0{}, st2{};
        if (CameraPipeline* p = rt.pipeline(0)) st0 = p->stats();
        if (CameraPipeline* p = rt.pipeline(2)) st2 = p->stats();

        std::printf("  轮次=%llu 超时=%llu   相机1交付=%llu  相机3交付=%llu\n",
                    static_cast<unsigned long long>(s.rounds),
                    static_cast<unsigned long long>(s.timeouts),
                    static_cast<unsigned long long>(st0.delivered),
                    static_cast<unsigned long long>(st2.delivered));

        check(s.rounds > 0, "一路慢下来，统计照常推进（没有同步，不会被它卡住）");
        check(s.timeouts == 0, "不会因为一路慢就报统计取不到货");
        check(st0.delivered > st2.delivered * 2,
              "★ 其他相机的交付数远多于慢的那一路（互不干扰）");
        check(st2.dropped == 0, "慢的那一路也没有丢帧（慢了就是慢了，不丢）");
    }

    // ================= 用例 5：背压 —— 算法慢于帧率 =================
    std::printf("\n=== 用例5：3 号相机算法耗时 80ms（帧率 40ms），应出现背压 ===\n");
    rt.buildDefaultRig(5);
    rt.clearInjections();
    g_alarms.clear();
    rt.setAlgoDelay(2, 80000);
    rt.setQueueCapacity(-1, 8, 8);   // 同上：调小队列才测得到背压
    rt.startRun();
    runFor(rt, 1500);
    rt.stopRun();

    {
        CameraPipeline* p3 = rt.pipeline(2);
        const CameraPipeline::Stats st = p3 ? p3->stats() : CameraPipeline::Stats{};
        std::printf("  3号：已处理=%llu 背压次数=%llu 队列深度=%zu\n",
                    static_cast<unsigned long long>(st.processed),
                    static_cast<unsigned long long>(st.backpressure),
                    st.queueDepth);
        check(st.backpressure > 0, "算法跟不上时出现了背压（压力如实传导，而不是无界堆积）");
    }

    // ================= 用例 6：连续模式也要能跑 =================
    // 前面几例都是硬触发（现场拓扑）。这里把 5 路全切回连续模式，
    // 验证"两种模式走同一条回调"——链路代码一行都不用改。
    std::printf("\n=== 用例6：全部切连续模式，链路应照常工作 ===\n");
    rt.buildDefaultRig(5);
    rt.clearInjections();
    g_alarms.clear();
    for (int i = 0; i < rt.cameraCount(); ++i)
    {
        rt.cameraConfigMutable(i).triggerEnabled = false;   // 连续
        rt.cameraConfigMutable(i).frameRate = 25.0;
    }
    rt.startRun();
    runFor(rt, 1500);
    rt.stopRun();

    {
        const Runtime::Snap s = rt.snapshot();
        std::printf("  轮次=%llu 超时=%llu 最大等待=%lluus OK=%ld NG=%ld\n",
                    static_cast<unsigned long long>(s.rounds),
                    static_cast<unsigned long long>(s.timeouts),
                    static_cast<unsigned long long>(s.maxWaitUs), s.ok, s.ng);
        check(s.rounds > 0, "连续模式下轮次照常汇总（链路不区分模式）");
        check(s.timeouts == 0, "连续模式下没有同步超时");
    }

    // ================= 用例 7：硬触发下各相机轮次同步推进 =================
    // 用户明确「没有相机同步」——这里查的不是"对齐"，而是**各相机的轮次都在往前走**，
    // 且共享统计队列里能取到各相机的判定。
    std::printf("\n=== 用例7：硬触发，各相机轮次同步推进 ===\n");
    rt.buildDefaultRig(5);
    rt.clearInjections();
    g_alarms.clear();
    rt.startRun();
    runFor(rt, 1200);
    {
        const Runtime::Snap s = rt.snapshot();
        const Aggregator::Stats ag = rt.aggregator().stats();
        std::printf("  触发=%llu 消费=%llu 零等待触发=%llu 队列深度=%zu\n",
                    static_cast<unsigned long long>(ag.triggers),
                    static_cast<unsigned long long>(ag.consumed),
                    static_cast<unsigned long long>(ag.zeroWaitTriggers),
                    ag.queueDepth);
        rt.stopRun();
        check(s.rounds > 0, "硬触发下统计正常推进");
        check(s.timeouts == 0, "硬触发下没有取不到货的情况");
        check(ag.zeroWaitTriggers * 2 >= ag.triggers,
              "★ 绝大多数触发都是队列里直接有货（各相机算完就丢进统计队列）");
    }

    // ================= 用例 8：真零拷贝取图的代价 =================
    // 采集缓冲池只有 3 个 —— 模型厂商 SDK 的小缓冲池。
    // 帧直接躺在池子里不拷贝（零拷贝），但处理一慢，池子借空，相机就没地方写下一帧。
    // 这条用例说明的是：**池深就是背压的物理上限**，架构再好也绕不过去。
    std::printf("\n=== 用例8：采集缓冲池 3 个 + 算法 60ms（帧周期 40ms）→ 池会被借空 ===\n");
    rt.buildDefaultRig(5);
    rt.clearInjections();
    g_alarms.clear();
    rt.setLeasePool(2, 3);      // 3 号相机：池深 3
    rt.setAlgoDelay(2, 60000);  // 3 号相机：算法比帧率慢
    rt.startRun();
    runFor(rt, 1500);
    rt.stopRun();

    {
        ICamera* cam = rt.camera(2);
        const int cap = cam ? cam->bufferCapacity() : 0;
        const int freeN = cam ? cam->bufferFreeCount() : -1;
        const uint64_t starved = cam ? cam->bufferStarved() : 0;
        std::printf("  池容量=%d 空闲=%d 借空等待=%llu 次\n", cap, freeN,
                    static_cast<unsigned long long>(starved));
        check(cap == 3, "缓冲池按设定建成了 3 个");
        check(starved > 0, "处理跟不上时，池子被借空并产生等待（背压的物理上限）");

        // 其他相机没开池子，应仍是 -1
        ICamera* other = rt.camera(0);
        check(other && other->bufferCapacity() == 0, "未开池子的相机不受影响");
    }

    // ================= 用例 9：相机数可变（1~10）=================
    // 现场不一定是 5 台，1、2、3…10 都可能。每种数量都要能跑通，
    // 且**每台都有自己的算法配置**（不是共用一套）。
    std::printf("\n=== 用例9：相机数 1 / 3 / 10 都要能跑 ===\n");
    const int counts[] = {1, 3, 10};
    for (int c : counts)
    {
        rt.buildDefaultRig(c);
        rt.clearInjections();
        g_alarms.clear();

        // 给每台配不同的 ROI 位置，验证"每台各自一套"确实生效
        for (int i = 0; i < rt.cameraCount(); ++i)
        {
            AlgorithmConfig& a = rt.algorithmConfigMutable(i);
            a.rois.clear();
            RoiRule r;
            r.ruleId = "roi-" + std::to_string(i);
            r.name   = "ROI-" + std::to_string(i);
            r.region = Rect{60 + i * 20, 60 + i * 20, 240, 180};
            r.ngClasses.push_back(makeClassRef(0, "defect_crack"));
            r.okClasses.push_back(makeClassRef(1, "defect_blob"));
            a.rois.push_back(r);
            rt.applyAlgorithmConfig(i);
        }

        rt.startRun();
        runFor(rt, 300);
        rt.stopRun();

        const Runtime::Snap s = rt.snapshot();
        std::printf("  相机数=%2d  轮次=%llu 超时=%llu OK=%ld NG=%ld\n", c,
                    static_cast<unsigned long long>(s.rounds),
                    static_cast<unsigned long long>(s.timeouts), s.ok, s.ng);
        check(rt.cameraCount() == c, "相机数按设定建成 " + std::to_string(c) + " 台");
        check(s.rounds > 0, std::to_string(c) + " 台相机能汇总出轮次");
        check(s.timeouts == 0, std::to_string(c) + " 台相机没有同步超时");
        check(s.ok + s.ng > 0, std::to_string(c) + " 台相机都有真实判定产出");
    }

    // 超过上限要夹住
    rt.setCameraCount(99);
    check(rt.cameraCount() == Runtime::kMaxCameras, "相机数超过上限被夹到 10");
    rt.setCameraCount(0);
    check(rt.cameraCount() == 1, "相机数低于下限被夹到 1");

    // ================= 关于「工位相位」与 300 深队列 =================
    // 现场每台相机在自己的工位单独触发（运控 SetCameraFunction 设脉冲点位），
    // 相邻相机差**几百 ms ~ 1s+**，相机 1 与末相机之间隔着很多个节拍 ——
    // 这就是结果队列默认给 300 的来由。
    //
    // ⚠ 但**台架不模拟这个相位差**，所以这里没有对应用例：
    //   相位一旦超过一个周期，"等节拍再睡相位"必然漏掉中间的节拍
    //   （轮次序列变成 T, T+4, T+8…），队首永远对不上；
    //   而真实机器上那 300 深的积压，本质来自"同一轮各相机拍的是**不同的料**"
    //   —— 那是**料的身份**问题，台架里没有料，硬凑出来的只是一个假象。
    //   队列深度本身的可配性与"满了就阻塞（不丢帧）"由用例 4/5 覆盖。

    // ================= 用例 10：真实相机开不起来要优雅回退 =================
    // 这个台架上装着海康/度申的 SDK dll，但**没接相机**（或没插网线），
    // 所以 open 必然失败。要验证的是：不崩、逐台回退合成台架、
    // 并且**在报警里写清楚是哪几台、为什么** —— 不能静默假装没事。
    std::printf("\n=== 用例10：切真实相机（无硬件），应逐台回退且报警写明原因 ===\n");
    rt.buildDefaultRig(3);
    rt.clearInjections();
    g_alarms.clear();
    rt.setUseRealCameras(true);

    {
        std::printf("  海康SDK加载=%s  度申SDK加载=%s\n",
                    CameraHaik::probeSdk() ? "是" : "否",
                    CameraDs::probeSdk() ? "是" : "否");
        std::printf("  相机错误：%s\n",
                    rt.lastCameraError().empty() ? "(无)" : rt.lastCameraError().c_str());

        check(rt.cameraCount() == 3, "真实相机模式下相机数仍然正确");

        // 没有硬件时应当全部回退，并留下报警
        const bool anyReal = (rt.lastCameraError().empty());
        if (!anyReal)
        {
            check(g_alarms.count(AlarmKind::CameraError) > 0,
                  "开不起来的相机有报警（不静默）");
            check(rt.lastCameraError().find("相机") != std::string::npos,
                  "错误信息里点了是哪几台相机");
        }
        else
        {
            std::printf("  （本机接上了真实相机，跳过回退断言）\n");
        }
    }

    // 回退之后链路还得能跑
    rt.setUseRealCameras(false);
    rt.startRun();
    runFor(rt, 800);
    rt.stopRun();
    {
        const Runtime::Snap s = rt.snapshot();
        std::printf("  切回合成后：轮次=%llu 超时=%llu\n",
                    static_cast<unsigned long long>(s.rounds),
                    static_cast<unsigned long long>(s.timeouts));
        check(s.rounds > 0, "真实→合成切回来之后链路照常出轮次");
    }

    // ===== ★★ 换了模型配置 → 检测器**必须重建**（2026-09-15 现场回归）=====
    //
    // 用户 2026-09-15：「**我选择了新的模型文件夹，也要能正常变更，随时变模型的**」。
    //
    // 现场踩到的真 bug：`rebuild()` 一建完流水线末尾就 `applyAlgorithmPreview()`
    // → `p->start()` → `start()` 里兜底 `prepareDetector()` ——
    // **而这一步发生在 `algorithm.xml` 被读进来之前**。
    // 之后 `prepareDetector()` 见 `detector_` 已经存在就 `return true`，
    // 于是那个"拿默认值建的"检测器**再也换不掉了**：
    // 换个新模型文件夹、点「加载模型」，全都没用。
    // （以前没暴露，只因为 `makeDefaultAlgorithm()` 里写死的默认路径
    //   **正好就是 测试机上那个模型** —— 拿默认值建反而能载上。）
    //
    // 这条用例钉的就是"换了配置必须重建"：不用显卡、不用真相机也能验 ——
    // 两次的**失败原因**应当不同（第一次是空路径，第二次是"文件夹里没有 best.trt"）。
    std::printf("\n=== 用例：换模型配置 → 检测器必须重建 ===\n");
    {
        rt.setUseRealCameras(false);
        rt.buildDefaultRig(2);
        rt.setAlgorithmPreview(false);   // 让流水线**别在跑**，否则重建会走延迟重载

        CameraPipeline* p = rt.pipeline(0);
        check(p != nullptr, "拿到流水线 0");

        // ⚠⚠ **本工程和 imgui_yj 在这里不一样**（别照抄那边的写法）：
        //   yj 那边用 `backend = 0` 造一个"只按 modelPath 写原因"的分支；
        //   而**本工程只有 RF 一条路、根本没有 backend 分派**（见 stub_detector.cpp），
        //   所以那条分支在这里不存在。
        //   改用 **`modelUnloaded`** 造可观察量 —— 它在 `DetectorKey` 里，
        //   两边都有效，而且同样不需要显卡：
        //     · modelUnloaded=false → 走 RF 那条路 → 测试目标没链 TRT，报"未包含 GPU 推理组件"
        //     · modelUnloaded=true  → 直接给桩、原因清空 → 报"没有指定模型（或已点「卸载」）"
        AlgorithmConfig a = rt.algorithmConfigMutable(0);
        a.modelUnloaded = false;
        a.modelPath.clear();
        rt.algorithmConfigMutable(0) = a;
        rt.applyAlgorithmConfig(0);
        p->prepareDetector(nullptr);
        const std::string first = p->detectorStatus();
        std::printf("  未卸载      → %s\n", first.c_str());

        a.modelUnloaded = true;                    // 第二次：换一种模型状态
        rt.algorithmConfigMutable(0) = a;
        rt.applyAlgorithmConfig(0);
        p->prepareDetector(nullptr);
        const std::string second = p->detectorStatus();
        std::printf("  卸载位翻转  → %s\n", second.c_str());

        check(first != second,
              "★★ 模型配置变了之后状态**跟着变**（不能永远钉在第一次那个检测器上）");
        check(second.find("卸载") != std::string::npos ||
                  second.find("没有指定模型") != std::string::npos,
              "★ 卸载位翻转后走的是桩那条路（说明真拿新配置重建过）");

        // 再钉一条：**只改阈值/ROI 不该重载引擎**（载一次要几秒）——
        // 判据是模型状态那一行不变（阈值不在 DetectorKey 里）。
        const std::string before = p->detectorStatus();
        a = rt.algorithmConfigMutable(0);
        a.confThreshold += 0.05f;
        rt.algorithmConfigMutable(0) = a;
        rt.applyAlgorithmConfig(0);
        p->prepareDetector(nullptr);
        check(p->detectorStatus() == before,
              "★ 只改置信度阈值 **不重载**引擎（模型状态那一行不变）");
    }

    // ===== ★★★ start() 之后检测器**必须已经建好**（2026-09-15 现场回归，我自己栽的）=====
    //
    // 现场现象：**点「开始」之后卡顿一下，然后"一下子又不堵了"**。
    // 日志里的铁证是顺序反了：
    //     [链路] 第1路流水线**收到第一帧**   ← 先有帧
    //     [模型] 相机1 模型已加载 · GPU 加速  ← 后载模型（TRT 载一次几秒）
    // 那几秒正好把相机回调堵住 → SDK 缓冲溢出 → 卡顿/丢帧。
    //
    // 真因是我在 `prepareDetector` 里加的"运行中 → 退回延迟重载"：
    //   `start()` 是**先** `running_.exchange(true)`、**再**调
    //   `if (!detector_) prepareDetector(nullptr)`、最后才起线程 ——
    //   只看 `running_` 就会把这一句判成"运行中"→ 退回延迟重载 → **空操作**；
    //   而延迟重载要靠 `loop()` 消费，`loop()` 又卡在"等第一帧"上。
    // → 判据必须连 `th_.joinable()` 一起看（"工作线程真的在跑"）。
    //
    // 这条用例不依赖显卡：用 backend=0 那条"只按 modelPath 写原因"的分支，
    // 只要 `start()` 之后状态**已经是新配置的**，就说明是**同步建好**的。
    std::printf("\n=== 用例：start() 之后检测器必须已经建好（不许拖到第一帧）===\n");
    {
        rt.setUseRealCameras(false);
        rt.buildDefaultRig(1);
        rt.setAlgorithmPreview(false);   // 先让流水线停下来（预览默认是开的）

        CameraPipeline* p = rt.pipeline(0);
        check(p != nullptr, "拿到流水线 0");

        // ⚠ 本工程只有 RF 一条路（没有 backend 分派），所以这里也**不用 backend=0**，
        //   改用"卸载位"造一个**确定会走桩**的配置 —— 判据同样是"start() 之后状态已是新的"。
        AlgorithmConfig a = rt.algorithmConfigMutable(0);
        a.modelUnloaded = true;
        rt.algorithmConfigMutable(0) = a;
        rt.applyAlgorithmConfig(0);

        p->start();     // ★ 这一步之后检测器就必须是好的
        const std::string st = p->detectorStatus();
        std::printf("  start() 之后的模型状态：%s\n", st.c_str());
        check(st.find("没有指定模型") != std::string::npos ||
                  st.find("卸载") != std::string::npos,
              "★★ start() 之后检测器**已经建好**（不是拖到第一帧才去载引擎 —— 那会堵住相机回调）");
        p->stop();
        rt.setAlgorithmPreview(false);
    }

    // ===== ★★ 点「加载模型」→ 后台**必须真的去载**（2026-09-15 现场回归）=====
    //
    // 用户：「我打开了文件夹，点击加载，**没有一点反应**，
    //        而且**类别过滤表的类别都没有更新**」。
    //
    // 这条钉的是**整条异步链**：
    //     loadAlgorithmModel（挂 `algoReloadPending_`）
    //   → camApplyLoop（每 200ms 醒一次，取走它）
    //   → reloadDetectorNow → 检测器状态变 → 类别规则跟着模型走
    // 这条链断在**任何**一环，界面上的表现都是**一模一样的一句话都没有** ——
    // 所以必须逐环钉住。
    std::printf("\n=== 用例：点了「加载模型」→ 后台必须真的去载 ===\n");
    {
        rt.setUseRealCameras(false);
        rt.buildDefaultRig(2);
        rt.setAlgorithmPreview(false);   // 关键：流水线**不跑** → 只有 camApplyLoop 能消费标志
                                         //       （这样才隔离出"后台线程到底有没有取走"）

        // 造一个"看着像模型文件夹"的临时目录：只要 best.trt / predefined_classes.txt 在，
        // 「加载模型」的预校验就会放行 —— 它的职责正是"这两个文件在不在"，
        // 不是"引擎到底能不能载"（那是后台的事，失败也不影响这里要验的东西）。
        const std::filesystem::path dir = "test_model_dir";
        std::filesystem::create_directories(dir);
        { std::ofstream f(dir / "best.trt", std::ios::binary); f << "x"; }
        { std::ofstream f(dir / "predefined_classes.txt"); f << "a\nb\n"; }

        CameraPipeline* p = rt.pipeline(0);
        AlgorithmConfig a = rt.algorithmConfigMutable(0);
        // ⚠ 本工程只有 RF 一条路（没有 backend 分派），所以这里也**不用 backend=0**：
        //   先把"卸载位"打开 → 检测器状态与"点加载之后"必然不同。
        a.modelUnloaded = true;
        a.modelPath.clear();
        rt.algorithmConfigMutable(0) = a;
        rt.applyAlgorithmConfig(0);
        p->prepareDetector(nullptr);
        const std::string before = p->detectorStatus();

        a.modelUnloaded = false;          // 「加载模型」会把它清掉（见 Runtime::loadAlgorithmModel）
        a.modelPath = dir.string();
        rt.algorithmConfigMutable(0) = a;

        std::string err;
        const bool ok = rt.loadAlgorithmModel(0, &err);
        std::printf("  loadAlgorithmModel → %s%s\n", ok ? "预校验通过" : "拦下：",
                    ok ? "" : err.c_str());
        check(ok, "「加载模型」预校验通过（文件夹里那两个文件都在）");

        runFor(rt, 1000);    // 后台那条线程每 200ms 醒一次，等它取走标志
        const std::string after = p->detectorStatus();
        std::printf("  点之前：%s\n  点之后：%s\n", before.c_str(), after.c_str());
        check(after != before,
              "★★ 点了「加载模型」之后状态**必须变** —— 后台真的去载了（不是「没有任何反应」）");

        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    // ===== ★★ 点一次「加载模型」= 真的重载一次，类别表跟着新模型走 =====
    //
    // 用户 2026-09-21 的要求（原话）：
    //   「我点击加载模型，**无论有没有换新的模型**，都要更新和预热一次，
    //     更新类别或者什么，就是我手动点击加载模型，都要重新加载」
    // 以及上一轮报的现象：「我载的 predefined_classes.txt 明明 **7 类**，表里只有 **6 行**」。
    //
    // 病根是**时序**（不是读文件，读文件那条链上一轮已验透）：
    //   流水线工作线程在跑的时候，`reloadDetectorNow()` **不建检测器** ——
    //   它只挂"延迟重载"标志就返回，真正的换在 `CameraPipeline::loop()` 开头，
    //   原来是**要等下一帧**才走到。而 `camApplyLoop` 紧接着就调
    //   `syncClassRulesToModel()` → 读到的还是**旧检测器**的类别名 →
    //   重建出来的表和原来一模一样 → `changed == false` → **静默跳过、一句提示都没有**
    //   （用户"没看到那句提示"正是这个原因）→ 表永远跟不上新模型。
    //
    // 这条用例**直接复现那个现象**：相机先有 6 条类别规则 → 载一个 7 类的模型文件夹
    // → 点「加载模型」→ 表必须变成 7 行。**而且全程一帧都没有**（不点开始、相机不出帧）
    // —— 硬触发现场就是"板卡不动 = 没有帧"，"点了加载模型没反应"正是那么来的。
    //
    // 怎么在开发机上造出"7 类的模型"：装一个**假的检测器工厂**
    // （`g_rfDetrDetectorFactory`，它报 7 个类别名）。这个钩子在 test_core 里
    // 本来就是空的（rfdetr_detector.cpp 不编进 yj_core，见 rfdetr_detector.h 的说明），
    // 装上之后 `backend=1` 那条路就会走到我们的假检测器。
    std::printf("\n=== 用例：点「加载模型」→ 类别表必须跟着新模型变成 7 行 ===\n");
    {
        // 假的"7 类模型"：真引擎要显卡和引擎文件，开发机上没有，所以自己造一个。
        // 局部类就够 —— 只在下面这一段里用。
        struct FakeSevenClassDetector : IDetector
        {
            bool load(const AlgorithmConfig&, std::string*) override { return true; }
            // 预热会空跑 5 遍，这里必须**成功返回**（否则预热报失败）
            bool infer(const ImageBuffer&, const AlgorithmConfig&,
                       std::vector<Detection>& out, std::string*) override
            {
                out.clear();
                return true;
            }
            const char* backendName() const override { return "测试用（7 类）"; }
            // ★ 不重写 isBuiltinDemo() → 它是**真模型**（界面会报"模型已加载"）
            std::vector<std::string> classNames() const override
            {
                return {"a", "b", "c", "d", "e", "f", "g"};
            }
        };

        rt.setUseRealCameras(false);
        rt.buildDefaultRig(2);
        // ★ 关键前置：**试算开着** → 工作线程在跑 → 换模型走的是"延迟重载"那条路。
        //   这正是现场出问题的状态（试算默认就是开的）。
        rt.setAlgorithmPreview(true);
        runFor(rt, 200);

        const std::filesystem::path dir = "test_model_dir7";
        std::filesystem::create_directories(dir);
        { std::ofstream f(dir / "best.trt", std::ios::binary); f << "x"; }
        { std::ofstream f(dir / "predefined_classes.txt"); f << "a\nb\nc\nd\ne\nf\ng\n"; }

        CameraPipeline* p = rt.pipeline(0);
        check(p != nullptr, "测试前置：有第 1 路流水线");
        if (p != nullptr)
        {
            // ① 相机 0：设为"GPU 那条路 + 指向这个文件夹"，表里先放 **6 条旧规则**
            {
                AlgorithmConfig a = rt.algorithmConfigMutable(0);
                a.backend   = 1;
                a.modelPath = dir.string();
                a.classRules.clear();
                for (int i = 0; i < 6; ++i)
                {
                    ClassFilterRule r;
                    r.classId   = i;
                    r.className = "old_" + std::to_string(i);
                    a.classRules.push_back(r);
                }
                rt.algorithmConfigMutable(0) = a;
                rt.applyAlgorithmConfig(0);
            }
            // 这一步**还没装假工厂** → 载到的是桩、报不出类别名
            runFor(rt, 700);
            check(rt.algorithmConfig(0).classRules.size() == 6,
                  "前置：表里是 6 条旧规则，且**读不到类别名时没被清空**（实得 " +
                      std::to_string(rt.algorithmConfig(0).classRules.size()) + " 条）");

            // ② 装上假工厂 —— 从此"这个文件夹里是一个 7 类的模型"
            g_rfDetrDetectorFactory = [](const AlgorithmConfig&,
                                         std::string*) -> std::unique_ptr<IDetector> {
                return std::unique_ptr<IDetector>(new FakeSevenClassDetector());
            };

            const int n0 = p->detectorBuildCount();

            // ③ 点「加载模型」（= 用户那个动作），然后**一帧都不给它**
            std::string err;
            const bool loadOk = rt.loadAlgorithmModel(0, &err);
            check(loadOk, "「加载模型」预校验通过（文件夹里那两个文件都在）");
            runFor(rt, 1500);

            std::printf("  检测器建次数 %d → %d；表里现在 %zu 行；挂起同步=%s\n", n0,
                        p->detectorBuildCount(), rt.algorithmConfig(0).classRules.size(),
                        rt.algoSyncPending(0) ? "是" : "否");

            check(p->detectorBuildCount() > n0,
                  "★★ 点一次「加载模型」**真的重载了一次**（没有帧也照样载 —— 用户的要求）");
            check(p->detectorClassNames().size() == 7,
                  "检测器报回的就是 7 类（假模型=那份 7 行的类别文件）");
            check(rt.algorithmConfig(0).classRules.size() == 7,
                  "★★★ 类别表跟着新模型变成 **7 行** —— 用户报的「7 类却只有 6 行」就是这个");
            if (rt.algorithmConfig(0).classRules.size() == 7)
            {
                check(rt.algorithmConfig(0).classRules[6].className == "g",
                      "第 7 行就是模型里最后那一类（实得「" +
                          rt.algorithmConfig(0).classRules[6].className + "」）");
            }
            check(!rt.algoSyncPending(0), "同步不是挂着的（检测器建出来之后已经做完了）");
        }

        g_rfDetrDetectorFactory = nullptr;   // ★ 复原，别影响后面的用例
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    // ================= ★ 运行页的显示开关要能存下来 =================
    //
    // 用户 2026-09-21：「运行页，我取消十字架，**要保存这个状态**，
    //   下次启动就不应该有这个十字架」。
    //
    // 原来这五个开关（十字/网格/叠加/跟随判定/列数）是 `RunPage` 的普通成员，
    // **从来没落过盘** —— 每次重开都回默认值，而十字线默认是**开**的，
    // 于是表现就是"我取消了，重开又出来了"。
    //
    // 现在它们进了**软件级设置**（`<exe 旁>/app.xml` 的 `app` 段，改了立即存）。
    // 这条用例把"存了能不能读回来"钉死 —— 键名哪天被改瘸了（只改一边）当场就红。
    std::printf("\n=== 用例：运行页显示开关（十字架等）存盘往返 ===\n");
    {
        const char* kPath = "test_runview.xml";

        // ① 用户在界面上：取消十字架、开网格、关叠加、关跟随、列数改 2
        RunView v;
        v.cross = false; v.grid = true; v.overlay = false; v.followJudged = false; v.columns = 2;
        {
            ini::Document d;
            putRunView(d, v);
            check(ini::save(kPath, d), "写盘成功（app.xml 那一套写法）");
        }

        // ② 下次启动：读回来
        {
            ini::Document d;
            check(ini::load(kPath, d), "读回来成功");
            const RunView back = getRunView(d, RunView{});
            std::printf("  读回：十字=%d 网格=%d 叠加=%d 跟随=%d 列数=%d\n",
                        back.cross ? 1 : 0, back.grid ? 1 : 0, back.overlay ? 1 : 0,
                        back.followJudged ? 1 : 0, back.columns);
            check(!back.cross,
                  "★★★ 十字架**关了** → 读回来还是关的（下次启动就不该有十字架 —— 用户报的就是这条）");
            check(back.grid && !back.overlay && !back.followJudged,
                  "网格/叠加/跟随判定 三项也各自读回来了");
            check(back.columns == 2, "列数读回来是 2（实得 " + std::to_string(back.columns) + "）");
        }

        // ③ 老机器：app.xml 里**没有**这几项 → 必须保持默认（十字开、网格关…），
        //    不能被顶成某个写死的值（本工程在 hasoutput 那处吃过这个亏）
        {
            ini::Document empty;
            const RunView def = getRunView(empty, RunView{});
            check(def.cross && !def.grid && def.overlay && def.followJudged && def.columns == 3,
                  "app.xml 里没有这几项时**保持默认**（十字开、网格关、叠加开、跟随开、列数 3）");
        }

        // ④ 配置被手改坏了（列数写成 99）→ 夹回 1~4，别让网格画乱
        {
            ini::Document d;
            RunView bad;
            bad.columns = 99;
            putRunView(d, bad);
            const RunView fixed = getRunView(d, RunView{});
            check(fixed.columns == 4, "列数越界（99）被夹回 4（实得 " +
                                          std::to_string(fixed.columns) + "）");
        }

        std::error_code ec;
        std::filesystem::remove(kPath, ec);
    }

    // ================= ★ 配置往返：存 → 读回 → 逐项比对 =================
    // 用户 2026-09-12：「为什么我删了一个相机、选了相机名、点保存参数，
    //   关掉再打开还是什么都没有变？每个页的参数保存是不是都有问题？」
    // 不猜 —— 直接把"存了能不能读回来"钉成测试。
    std::printf("=== 用例：配置往返（saveConfig → loadConfig 逐项比对）===");
    std::printf("");
    {
        const char* kPath = "test_roundtrip.xml";   // 配置格式已改 XML
        rt.setUseRealCameras(false);
        rt.buildDefaultRig(4);

        rt.setCameraCount(3);                          // 删一台相机
        rt.cameraConfigMutable(1).serial = "CCD2-2";   // 选相机名
        rt.cameraConfigMutable(1).exposureUs = 500.0;
        rt.cameraConfigMutable(2).hasOutput = true;   // 最后一台带输出
        {
            IoMap m;
            m.zhendongpan = 7;
            m.zhizhen     = 8;
            rt.setMotionIo(m);
        }
        rt.setMotionStopDelaySec(0);
        rt.setMotionBoardSlots(12);
        rt.setMotionTriggerCameras(8);
        rt.setMotionBlowPorts(2);
        {
            AxisParams ax = rt.motionAxis();
            ax.runSpeed = 30000.0;
            ax.accel    = 50000.0;
            rt.setMotionAxis(ax);
        }
        {
            CameraPoint pts[kMaxCameraSlots] = {};
            pts[0].enabled = true; pts[0].position = 21234; pts[0].actionIO = 0;
            pts[0].actionMode = 17; pts[0].delayMs = 1.0;
            pts[1].enabled = true; pts[1].position = 57777; pts[1].actionIO = 1;
            rt.setMotionPoints(pts);
        }

        check(rt.saveConfig(kPath), "saveConfig 返回成功");

        // 把内存里的值搅乱，确保下面读到的是**文件里的**而不是残留
        rt.buildDefaultRig(5);
        rt.setMotionIo(IoMap{});
        rt.setMotionBoardSlots(99);

        check(rt.loadConfig(kPath), "loadConfig 返回成功");
        check(rt.cameraCount() == 3,
              "★ 相机台数读回来是 3（删掉一台后存的；实得 " + std::to_string(rt.cameraCount()) + "）");
        check(rt.cameraConfig(1).serial == "CCD2-2",
              "★ 相机2 设备名读回来是 CCD2-2（实得 " + rt.cameraConfig(1).serial + "）");
        // ★ 「带输出」勾选要能存住（用户 2026-09-12：「我打勾最后一个相机就是带输出，
        //   保存参数，打开软件又不打勾了」）
        check(rt.cameraConfig(2).hasOutput == true,
              "★ 带输出标记读回来了（相机3；实得 " +
                  std::string(rt.cameraConfig(2).hasOutput ? "true" : "false") + "）");
        check(rt.cameraConfig(0).hasOutput == false, "★ 相机1 不是带输出");
        check(rt.cameraConfig(1).exposureUs == 500.0,
              "★ 曝光读回来是 500us（实得 " + std::to_string(rt.cameraConfig(1).exposureUs) + "）");
        check(rt.motionIo().zhendongpan == 7, "★ IO 振动盘读回来是 7");
        check(rt.motionIo().zhizhen == 8,     "★ IO 直振读回来是 8");
        check(rt.motionStopDelaySec() == 0,   "★ 延时停机读回来是 0");
        check(rt.motionBoardSlots() == 12,    "★ 板卡槽位读回来是 12");
        check(rt.motionTriggerCameras() == 8, "★ 触发相机数读回来是 8");
        check(rt.motionBlowPorts() == 2,      "★ 触发吹料位读回来是 2");
        check(rt.motionAxis().runSpeed == 30000.0, "★ 轴运行速度读回来是 30000");
        check(rt.motionPoints()[0].enabled,   "★ 点位1 启用读回来了");
        check(rt.motionPoints()[0].position == 21234, "★ 点位1 脉冲位置读回来是 21234");
        check(rt.motionPoints()[1].position == 57777, "★ 点位2 脉冲位置读回来是 57777");

        std::remove(kPath);
    }

    // ★ 路径形状也要测：实际配置路径是 "D:\dir/sub/imgui_yj.xml" 这种**混用分隔符**的，
    //   而上面那个往返用的是简单相对路径 —— 两者可能一个通一个不通。
    {
        ini::Document d;
        d["rig"]["cameracount"] = "7";
        d["cam1"]["serial"] = "带中文的值";
        // 用**存在的目录**，只测"分隔符混用"这一点（原来写了个不存在的 sub\ 目录，
        // 那本来就该失败，是我测试写错了）
        const char* kMixed = ".\mixed_slash.xml";   // 反斜杠 + 正斜杠混用
        check(ini::save(kMixed, d), "★ 混用分隔符的路径也能存（save 返回 true）");
        ini::Document d2;
        check(ini::load(kMixed, d2), "★ 混用分隔符的路径也能读（load 返回 true）");
        check(d2["rig"]["cameracount"] == "7", "★ 值读回来正确");
        check(d2["cam1"]["serial"] == "带中文的值", "★ 中文值也往返正确");
        std::remove(kMixed);
    }

    // 旧 INI 的一次性迁移要靠它，必须先能用
    {
        std::FILE* f = std::fopen("legacy_test.ini", "wb");
        std::fputs("[rig]\ncameracount=3\nuserealcams=1\n[cam1]\nserial=CCD2-2\n", f);
        std::fclose(f);
        ini::Document d;
        const bool ok = ini::loadLegacyIni("legacy_test.ini", d);
        check(ok, "loadLegacyIni 能读旧 INI");
        check(d["rig"]["cameracount"] == "3", "旧 INI 的 rig/cameracount 读到了 3");
        check(d["cam1"]["serial"] == "CCD2-2", "旧 INI 的 cam1/serial 读到了 CCD2-2");
        std::remove("legacy_test.ini");
    }
    // ★★ 三份配置文件**连读**：后读的不能把先读的冲掉
    //   2026-09-12 实测踩到：启动时读 camera.xml → algorithm.xml → motion.xml，
    //   而 algorithm.xml 不含 [rig]，loadConfig 按默认台数重建数组 →
    //   把刚读进来的相机配置整个冲掉。现象是"刚才能保存，现在又保存不了"。
    {
        rt.setUseRealCameras(false);
        rt.buildDefaultRig(5);
        rt.setCameraCount(3);
        rt.cameraConfigMutable(0).serial = "AAA-0";
        rt.cameraConfigMutable(1).serial = "BBB-1";
        rt.cameraConfigMutable(1).exposureUs = 123.0;
        rt.cameraConfigMutable(2).hasOutput = true;   // 最后一台带输出
        rt.setMotionBoardSlots(12);

        check(rt.saveConfig("t_cam.xml",    Runtime::CfgCamera),    "存 camera.xml");
        check(rt.saveConfig("t_algo.xml",   Runtime::CfgAlgorithm), "存 algorithm.xml");
        check(rt.saveConfig("t_motion.xml", Runtime::CfgMotion),    "存 motion.xml");

        // 先把内存彻底搅乱，再按启动时的顺序读回来
        rt.buildDefaultRig(5);
        rt.setMotionBoardSlots(99);

        check(rt.loadConfig("t_cam.xml",    Runtime::CfgCamera),    "读 camera.xml");
        check(rt.loadConfig("t_algo.xml",   Runtime::CfgAlgorithm), "读 algorithm.xml");
        check(rt.loadConfig("t_motion.xml", Runtime::CfgMotion),    "读 motion.xml");

        check(rt.cameraCount() == 3,
              "★★ 连读三份之后相机台数仍是 3（实得 " + std::to_string(rt.cameraCount()) + "）");
        check(rt.cameraConfig(0).serial == "AAA-0",
              "★★ 相机1 名字没被后两份冲掉（实得 " + rt.cameraConfig(0).serial + "）");
        check(rt.cameraConfig(1).exposureUs == 123.0, "★★ 相机2 曝光也没被冲掉");
        // ★★ 这一条是用户报的：「打勾最后一个相机是带输出，保存后重开又不打勾了」。
        //    根因是 hasOutput 读的时候默认值写死 false，叠加读 algorithm.xml 时把它清掉。
        check(rt.cameraConfig(2).hasOutput == true,
              "★★ 带输出标记也没被后两份冲掉（实得 " +
                  std::string(rt.cameraConfig(2).hasOutput ? "true" : "false") + "）");
        check(rt.motionBoardSlots() == 12,
              "★ 运控那两份正常叠加（板卡槽位 12，实得 " + std::to_string(rt.motionBoardSlots()) + "）");

        std::remove("t_cam.xml"); std::remove("t_algo.xml"); std::remove("t_motion.xml");
    }
    // ★★ 空台架时加载"只有算法/运控"的配置**不能崩**
    //   2026-09-12 实测的崩溃：产品目录里只有 algorithm.xml 没有 camera.xml
    //   （用户在算法页单独点过「保存参数」就会这样），叠加路径会把 n 当成 1
    //   去 camCfgs_[0] / outputs_[0] —— 空 vector 越界写。
    {
        rt.shutdown();                       // 把 rig 清空（camCfgs_ 变空）
        check(rt.cameraCount() == 0, "清空后台数为 0");

        ini::Document d;
        ini::put(d, "algo0", "backend", static_cast<long>(0));
        check(ini::save("t_algo_only.xml", d), "造一个只有算法段的配置");

        // 这一句原来会崩（越界写），现在应当安静地返回 true
        const bool ok = rt.loadConfig("t_algo_only.xml", Runtime::CfgAlgorithm);
        check(ok, "★★ 空台架下加载纯算法配置不崩、返回 true");
        check(rt.cameraCount() == 0, "★★ 台数仍是 0（没有被凭空造出相机）");

        std::remove("t_algo_only.xml");
        rt.buildDefaultRig(3);   // 给后面的用例留个能用的 rig
    }
    rt.shutdown();

    // ================= 图像变换（旋转 / 镜像）=================
    //
    // 这是"相机设置"里新加的一项，也是唯一会让**算法看到的坐标系**
    // 跟着变的东西，所以必须钉死：尺寸、方向、以及"点跑到哪去了"。
    {
        // 4x3 的图，每个像素的值 = y*10 + x，这样一眼能看出转没转对
        cv::Mat src(3, 4, CV_8UC1);
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 4; ++x)
                src.at<uchar>(y, x) = static_cast<uchar>(y * 10 + x);

        auto at = [](const cv::Mat& m, int y, int x) { return static_cast<int>(m.at<uchar>(y, x)); };

        // --- 恒等：必须**零拷贝**（共享像素，不做任何分配）---
        {
            ImageTransform xf;
            check(xf.isIdentity(), "默认变换是恒等");
            cv::Mat out;
            xf.apply(src, out);
            check(out.data == src.data, "★ 恒等变换是零拷贝（dst 与 src 共享同一块像素）");
        }

        // --- 尺寸：90/270 宽高互换 ---
        {
            ImageTransform xf; xf.rotation = 90;
            int ow = 0, oh = 0;
            xf.outputSize(4, 3, &ow, &oh);
            check(ow == 3 && oh == 4, "★ 90° 输出尺寸宽高互换（期望 3x4）");

            xf.rotation = 180;
            xf.outputSize(4, 3, &ow, &oh);
            check(ow == 4 && oh == 3, "180° 输出尺寸不变");

            xf.rotation = 270;
            xf.outputSize(4, 3, &ow, &oh);
            check(ow == 3 && oh == 4, "★ 270° 输出尺寸宽高互换");
        }

        // --- 像素落点：这是最关键的一条 —— 转错了方向肉眼很难发现 ---
        //
        // 原图 (x,y)，值 = y*10+x，尺寸 4x3（宽4 高3）。
        // 90° 顺时针后尺寸 3x4：原来的**左下角**(0,2) 应当跑到**左上角**(0,0)。
        //   顺时针：左上(0,0)→右上；左下(0,2)→左上。✓
        {
            ImageTransform xf; xf.rotation = 90;
            cv::Mat out; xf.apply(src, out);
            check(out.cols == 3 && out.rows == 4, "★ 90° 实际输出是 3 列 x 4 行");
            check(at(out, 0, 0) == at(src, 2, 0),
                  "★ 90° 顺时针：原左下角(0,2) 落到左上角(0,0)（实得值 " +
                      std::to_string(at(out, 0, 0)) + "，期望 " + std::to_string(at(src, 2, 0)) + "）");
            // 原左上角(0,0) 应当跑到右上角(2,0)
            check(at(out, 0, 2) == at(src, 0, 0),
                  "★ 90° 顺时针：原左上角(0,0) 落到右上角(2,0)");
        }
        {
            ImageTransform xf; xf.rotation = 270;
            cv::Mat out; xf.apply(src, out);
            check(out.cols == 3 && out.rows == 4, "270° 实际输出是 3 列 x 4 行");
            // 逆时针（= 顺时针 270）：原右上角(3,0) 应当落到左上角(0,0)
            check(at(out, 0, 0) == at(src, 0, 3),
                  "★ 270°（顺时针）：原右上角(3,0) 落到左上角(0,0)");
        }
        {
            ImageTransform xf; xf.rotation = 180;
            cv::Mat out; xf.apply(src, out);
            check(out.cols == 4 && out.rows == 3, "180° 输出尺寸不变");
            check(at(out, 0, 0) == at(src, 2, 3), "★ 180°：原右下角(3,2) 落到左上角(0,0)");
        }

        // --- 镜像 ---
        {
            ImageTransform xf; xf.mirrorH = true;   // 左右镜像
            cv::Mat out; xf.apply(src, out);
            check(out.cols == 4 && out.rows == 3, "左右镜像不改尺寸");
            check(at(out, 0, 0) == at(src, 0, 3), "★ 左右镜像：原右上角(3,0) 落到左上角(0,0)");
        }
        {
            ImageTransform xf; xf.mirrorV = true;   // 上下镜像
            cv::Mat out; xf.apply(src, out);
            check(at(out, 0, 0) == at(src, 2, 0), "★ 上下镜像：原左下角(0,2) 落到左上角(0,0)");
        }
        {
            ImageTransform xf; xf.mirrorH = true; xf.mirrorV = true;  // 等价 180°
            cv::Mat out; xf.apply(src, out);
            check(at(out, 0, 0) == at(src, 2, 3), "★ 左右+上下镜像 = 180° 的效果");
        }

        // --- 顺序：先镜像后旋转（工程里唯一的约定，不许两侧理解不一致）---
        //
        // 用"原左上角(0,0) 最后落在哪儿"来判别，两种顺序的答案**不同**：
        //   先镜像后旋转： (0,0) → 镜像到 m(0,3) → 转 90° 到 out(3,2)   ← 本工程
        //   先旋转后镜像： (0,0) → 仍留在 out(0,0)
        // 所以这一条断言同时钉住了"顺序"和"整条链路的朝向"。
        {
            ImageTransform xf; xf.mirrorH = true; xf.rotation = 90;
            cv::Mat out; xf.apply(src, out);
            check(out.cols == 3 && out.rows == 4, "镜像+90° 尺寸按旋转算（3x4）");
            check(at(out, 3, 2) == at(src, 0, 0),
                  "★ 顺序是先镜像后旋转：原左上角(0,0) 落到 out(3,2)（实得值 " +
                      std::to_string(at(out, 3, 2)) + "，期望 " + std::to_string(at(src, 0, 0)) + "）");
            check(at(out, 0, 0) != at(src, 0, 0),
                  "★ 不是「先旋转后镜像」那个顺序（那种顺序下 out(0,0) 会等于原(0,0)）");
        }

        // --- 非法角度必须被 normalize 成 0，不能悄悄转一个别的角度 ---
        {
            ImageTransform xf; xf.rotation = 45;
            xf.normalize();
            check(xf.rotation == 0, "★ 非法角度 45° 被归零（不静默乱转）");
            ImageTransform yf; yf.rotation = -90;
            yf.normalize();
            check(yf.rotation == 270, "负角度 -90° 归一成 270°");
            ImageTransform zf; zf.rotation = 450;
            zf.normalize();
            check(zf.rotation == 90, "450° 归一成 90°");
        }

        // --- ★ 变换后 ImageBuffer 的宽高必须与 mat 一致 ---
        //   ImageBuffer::width/height 只在构造时算一次，而显示端读的正是这两个字段。
        //   只换 mat 不重建 buffer 会让宽高**静默不同步**（画面拉伸、且不报错）。
        {
            auto in = std::make_shared<ImageBuffer>(src.clone());
            check(in->width == 4 && in->height == 3, "ImageBuffer 构造时宽高取自 mat");

            ImageTransform xf; xf.rotation = 90;
            cv::Mat out; xf.apply(in->mat, out);
            auto rebuilt = std::make_shared<ImageBuffer>(std::move(out));
            check(rebuilt->width == rebuilt->mat.cols && rebuilt->height == rebuilt->mat.rows,
                  "★ 重建后 ImageBuffer 宽高与 mat 一致");
            check(rebuilt->width == 3 && rebuilt->height == 4, "★ 90° 重建后是 3x4");
        }
    }

    // 配置往返：变换要能存住（★ 固定键表，漏一个键就是重启后静默丢失）
    {
        Runtime& rt = Runtime::get();
        rt.buildDefaultRig(2);
        {
            CameraConfig& c = rt.cameraConfigMutable(1);
            c.imageXform.rotation = 270;
            c.imageXform.mirrorH  = true;
            c.imageXform.mirrorV  = false;
        }
        const char* kPath2 = "t_xform.xml";
        check(rt.saveConfig(kPath2), "变换配置存盘成功");

        // 搅乱内存，确保读的是文件里的
        rt.cameraConfigMutable(1).imageXform = ImageTransform{};
        check(rt.loadConfig(kPath2), "变换配置读盘成功");
        const ImageTransform& got = rt.cameraConfig(1).imageXform;
        check(got.rotation == 270,
              "★ 旋转读回来是 270（实得 " + std::to_string(got.rotation) + "）");
        check(got.mirrorH == true,  "★ 左右镜像读回来了");
        check(got.mirrorV == false, "★ 上下镜像没被误置 true");
        // 没配过的那台应当是默认恒等（不能互相串）
        check(rt.cameraConfig(0).imageXform.isIdentity(), "★ 相机1 仍是恒等（配置没串台）");
        std::remove(kPath2);
    }
    // ================= ★ ROI 底图：图与配置一起存/读 =================
    //
    // 用户 2026-09-12：「可以保存，加载的时候，图像也可以一起加载，
    //   记住 roi 和图像坐标系对应」。
    // 这一条钉的就是"对应"：ROI 是按底图的像素坐标画的，所以底图必须能原样回来，
    // 而且**尺寸要一起记下来**（参考工程没记，底图一换 ROI 就静默错位）。
    {
        Runtime& rt = Runtime::get();
        rt.buildDefaultRig(2);

        // 造一张 40x30 的底图（值有规律，便于确认是"同一张"）
        cv::Mat base(30, 40, CV_8UC1);
        for (int y = 0; y < 30; ++y)
            for (int x = 0; x < 40; ++x)
                base.at<uchar>(y, x) = static_cast<uchar>((x * 7 + y * 3) & 0xFF);

        rt.setAlgorithmBaseImage(0, base);
        check(rt.algorithmConfig(0).baseImageW == 40 && rt.algorithmConfig(0).baseImageH == 30,
              "★ 设底图后配置里记下了尺寸 40x30");
        check(rt.algorithmBaseImage(0).cols == 40, "底图能取回来（内存里）");
        check(rt.algorithmConfig(1).baseImageRef.empty(), "★ 另一台相机没有被串上底图");

        // 存：先写图、再写配置
        check(rt.saveAlgorithmBaseImages(".", nullptr), "底图写盘成功");
        check(!rt.algorithmConfig(0).baseImageRef.empty(),
              "★ 写盘后配置里记下了底图文件名（实得 \"" +
                  rt.algorithmConfig(0).baseImageRef + "\"）");
        const std::string png = "./" + rt.algorithmConfig(0).baseImageRef;
        const char* kBase = "t_base.xml";
        check(rt.saveConfig(kBase, Runtime::CfgAlgorithm), "算法配置（含底图引用）存盘成功");

        // 把内存里的全部搅乱，确保下面读到的是**文件里的**
        rt.setAlgorithmBaseImage(0, cv::Mat{});
        check(rt.algorithmBaseImage(0).empty(), "清空内存里的底图");

        check(rt.loadConfig(kBase, Runtime::CfgAlgorithm), "算法配置读盘成功");
        check(rt.algorithmConfig(0).baseImageRef == "roi_base_cam1.png",
              "★ 底图文件名读回来了（实得 \"" + rt.algorithmConfig(0).baseImageRef + "\"）");
        check(rt.algorithmConfig(0).baseImageW == 40 && rt.algorithmConfig(0).baseImageH == 30,
              "★ 底图尺寸读回来了（这是「坐标系对应」的凭据）");
        check(rt.loadAlgorithmBaseImages(".", nullptr), "底图读盘成功");
        {
            const cv::Mat back = rt.algorithmBaseImage(0);
            check(!back.empty() && back.cols == 40 && back.rows == 30,
                  "★ 底图原样回来了（40x30）");
            // 抽查几个像素，确认不是"读回来一张别的图"
            const bool same = !back.empty() &&
                              back.at<uchar>(0, 0) == base.at<uchar>(0, 0) &&
                              back.at<uchar>(17, 23) == base.at<uchar>(17, 23) &&
                              back.at<uchar>(29, 39) == base.at<uchar>(29, 39);
            check(same, "★ 底图像素内容一致（抽查 3 个点）");
        }

        std::remove(kBase);
        std::remove(png.c_str());
        rt.setAlgorithmBaseImage(0, cv::Mat{});
    }
    // ================= ★ 类别规则的**面积阈值**要能存住 =================
    //
    // 这一条是全局审计查出来的：`minArea`/`maxArea` **确实参与判定**
    // （inspection_rules 里按面积筛框），但 INI 的格式串只有 9 段、没有它俩 ——
    // 于是用户设的面积阈值**重启就静默回到默认**，判定跟着悄悄变了。
    {
        Runtime& rt = Runtime::get();
        rt.buildDefaultRig(2);
        {
            AlgorithmConfig& a = rt.algorithmConfigMutable(0);
            a.classRules.clear();
            ClassFilterRule r;
            r.classId       = 7;
            r.className     = "mianji";
            r.enabled       = true;
            r.minConfidence = 0.33f;
            r.maxArea       = 12345.0f;
            r.minArea       = 678.0f;
            a.classRules.push_back(r);

            // 顺带钉住 ROI —— 它和类别规则走的是**同一条** char[]+snprintf 写盘路径，
            // 所以当年一起坏（都被 `ini::put` 当 bool 存成 "1"）。
            a.rois.clear();
            RoiRule rr;
            rr.ruleId = "roi-9";
            rr.name   = "外圈";
            rr.region = Rect{11, 22, 33, 44};
            rr.enabled = true;
            rr.ngClasses.push_back(makeClassRef(7, "mianji"));
            rr.noObjectPolicy = NoObjectPolicy::Ng;
            rr.ngPriority     = false;
            a.rois.push_back(rr);
        }
        const char* kArea = "t_area.xml";
        check(rt.saveConfig(kArea, Runtime::CfgAlgorithm), "带面积阈值的算法配置存盘成功");

        // 先分清"没写进去"还是"没读出来"
        {
            ini::Document chk;
            check(ini::load(kArea, chk), "回读配置文件本身成功");
            const auto it0 = chk.find("algo0");
            check(it0 != chk.end(), "★ 文件里有 algo0 段");
            if (it0 != chk.end())
            {
                const auto kc = it0->second.find("classrulecount");
                check(kc != it0->second.end(),
                      "★★ 文件里写了 classrulecount（没有=写侧的问题）");
                if (kc != it0->second.end())
                    check(kc->second == "1", "★★ classrulecount 的值是 1（实得 \"" + kc->second + "\"）");
                const auto k0 = it0->second.find("classrule0");
                check(k0 != it0->second.end(), "★★ 文件里写了 classrule0");
            }
            // 用**和 loadConfig 完全同一个访问器**再读一次 ——
            // 若这里读到 1 而下面 loadConfig 读不到，那就说明问题在 loadConfig 内部
            // （段过滤 / 循环），而不在 ini 层。
            const long crc = ini::getLong(chk, "algo0", "classrulecount", -1);
            check(crc == 1,
                  "★★★ 同一个 ini::getLong 读得到 classrulecount（实得 " +
                      std::to_string(crc) + "）");
        }

        rt.algorithmConfigMutable(0).classRules.clear();   // 搅乱
        check(rt.loadConfig(kArea, Runtime::CfgAlgorithm), "读盘成功");
        const AlgorithmConfig& a2 = rt.algorithmConfig(0);
        check(a2.classRules.size() == 1,
              "类别规则读回来了（期望 1 条，实得 " + std::to_string(a2.classRules.size()) + "）");
        if (!a2.classRules.empty())
        {
            const ClassFilterRule& g = a2.classRules[0];
            check(g.className == "mianji", "类别名读回来正确");
            check(g.minArea > 677.0f && g.minArea < 679.0f,
                  "★ 最小面积读回来了（实得 " + std::to_string(g.minArea) + "，期望 678）");
            check(g.maxArea > 12344.0f && g.maxArea < 12346.0f,
                  "★ 最大面积读回来了（实得 " + std::to_string(g.maxArea) + "，期望 12345）");
        }

        // ★★ ROI 也必须往返 —— 它和类别规则走同一条写盘路径，
        //    当年是被同一个 `ini::put(char[])` 静默存成 "1" 的。
        check(a2.rois.size() == 1,
              "★★ ROI 读回来了（期望 1 条，实得 " + std::to_string(a2.rois.size()) + "）");
        if (!a2.rois.empty())
        {
            const RoiRule& g = a2.rois[0];
            check(g.ruleId == "roi-9" && g.name == "外圈", "★★ ROI 的名字/ID 读回来正确");
            check(g.region.x == 11 && g.region.y == 22 &&
                      g.region.width == 33 && g.region.height == 44,
                  "★★ ROI 的矩形读回来正确（实得 " + std::to_string(g.region.x) + "," +
                      std::to_string(g.region.y) + "," + std::to_string(g.region.width) +
                      "," + std::to_string(g.region.height) + "）");
            check(g.noObjectPolicy == NoObjectPolicy::Ng, "★★ 无目标策略读回来是 NG");
            check(g.ngClasses.size() == 1 && g.ngClasses[0].className == "mianji",
                  "★★ ROI 的 NG 类别读回来了");
        }
        std::remove(kArea);

        // ★ 老格式（9 段，没有面积）必须**照样能读** —— 现场已经有这样的配置文件了，
        //   读不出来就是升级即坏。面积取默认值即可，但别的字段不能丢。
        {
            ini::Document d;
            d["algo0"]["classrulecount"] = "1";
            d["algo0"]["classrule0"] = "3|laoshi|1|0.2500|0.9000|10.00|20.00|30.00|40.00";
            check(ini::save("t_old.xml", d), "造一份**老格式**（9 段）的配置");
            check(rt.loadConfig("t_old.xml", Runtime::CfgAlgorithm), "★ 老格式也能读（不报错）");
            const AlgorithmConfig& a3 = rt.algorithmConfig(0);
            check(a3.classRules.size() == 1, "★ 老格式的规则读出来了");
            if (!a3.classRules.empty())
            {
                check(a3.classRules[0].className == "laoshi", "★ 老格式的类别名没丢");
                check(a3.classRules[0].maxHeight > 39.0f && a3.classRules[0].maxHeight < 41.0f,
                      "★ 老格式的其它字段没丢（最大高 40）");
            }
            std::remove("t_old.xml");
        }
    }
    // ================= ★ 类别过滤「自动跟着模型走」的安全边界 =================
    //
    // 用户 2026-09-12：「按类别表重建过滤规则这个按钮去掉，搞不懂为什么要有这个东西」
    //                「换了模型而且模型类别变化，也要一起更新」。
    // 于是改成换模型时**自动同步**（Runtime::syncClassRulesToModel）。
    //
    // 自动改用户的配置，**最危险的就是读不到类别名时把规则清空** ——
    // 这里把那条底线钉死。
    {
        Runtime& rt = Runtime::get();
        rt.buildDefaultRig(2);
        const size_t before = rt.algorithmConfig(0).classRules.size();
        check(before > 0, "默认算法配置里本来就有类别规则（" + std::to_string(before) + " 条）");

        // 测试环境里没有真模型、检测器读不到类别名 → 同步必须**什么都不做**
        std::string changed;
        const bool did = rt.syncClassRulesToModel(0, &changed);
        check(!did, "★ 读不到类别名时**不同步**（返回 false）");
        check(rt.algorithmConfig(0).classRules.size() == before,
              "★★ 读不到类别名时**规则一条都不能少**（实得 " +
                  std::to_string(rt.algorithmConfig(0).classRules.size()) + "，原 " +
                  std::to_string(before) + "）—— 这是自动同步的底线");
        check(changed.empty(), "没同步就不该报「已更新」");
    }
    // ================= ★ 连续模式「只留最新帧」 =================
    //
    // 用户 2026-09-12：「连续模式下能否一直拿最新的图来处理 —— 没处理完新来的都丢掉，
    // 处理完才去拿最新那张」。
    //
    // ★★ 这是一条**只许用在连续模式**的策略：触发模式是现场生产链路，
    //    每颗料都要判，丢掉中间帧 = 漏检。所以这里既钉住它**有效**，
    //    也钉住它**绝不碰触发模式**。
    {
        // ---- 1) 队列层：pushLatest 只留最新，且把丢掉的条数报出来 ----
        {
            BoundedQueue<int> q(8);
            size_t disc = 0;
            for (int i = 1; i <= 5; ++i)
            {
                size_t d = 0;
                check(q.pushLatest(i, &d), "pushLatest 成功");
                disc += d;
            }
            check(disc == 4,
                  "★ 连推 5 条，前 4 条被丢掉（实得 " + std::to_string(disc) + "）");
            check(q.size() == 1, "★ 队列里只剩 1 条（只留最新）");

            int got = 0;
            check(q.pop(got) && got == 5,
                  "★ 取出来的是**最后那条**（期望 5，实得 " + std::to_string(got) + "）");
        }

        // ---- 2) 有界阻塞那条路必须原样还在（生产红线）----
        {
            BoundedQueue<int> q(2);
            check(q.push(1) && q.push(2), "普通 push 照常");
            check(q.size() == 2, "满了就是 2 条，**不会被顶掉**（与 pushLatest 不同）");
        }

        // ---- 3) 流水线的取帧策略必须跟着相机配置走 ----
        Runtime& rt2 = Runtime::get();
        rt2.buildDefaultRig(2);

        for (int i = 0; i < 2; ++i)
        {
            rt2.cameraConfigMutable(i).triggerEnabled = true;
            rt2.applyCameraConfig(i);
        }
        check(rt2.pipeline(0) && rt2.pipeline(0)->triggerMode() == true,
              "★ 触发模式：取帧策略 = 一帧不丢");

        rt2.cameraConfigMutable(1).triggerEnabled = false;   // 只把第 2 台切成连续
        rt2.applyCameraConfig(1);
        check(rt2.pipeline(1) && rt2.pipeline(1)->triggerMode() == false,
              "★★ 切到连续后，第 2 台的取帧策略变成「只留最新」"
              "（少下发这一句的话界面显示连续、流水线还在按触发走）");
        check(rt2.pipeline(0) && rt2.pipeline(0)->triggerMode() == true,
              "★★ 第 1 台**不受影响**，仍是「一帧不丢」—— 策略是按路走的，不是全局开关");
    }
    // ================= ★ 新建 ROI 的「无目标策略」默认 = OK =================
    //
    // 用户 2026-09-12 当天先要求改成 NG、随即改回 OK：「算了，ROI 内无目标默认是 OK 吧」。
    // 这条**钉住当前口径**，免得以后被无意改回去 ——
    // 它直接决定"框里没目标时吹不吹"，是产线上的行为，不是随手一个默认值。
    {
        const RoiRule def;   // 全默认值 —— 新建 ROI、出厂默认 ROI 都走这里
        check(def.noObjectPolicy == NoObjectPolicy::Ok,
              "★ 默认「无目标策略」是 OK（用户 2026-09-12 定的口径）");

        // 再走一遍**实际判定**：配好类别的 ROI，框内一个目标都没有 → 应判 NG。
        // （不给类别的话规则本身就是 invalid，那是另一条路，测在这里没意义。）
        RoiRule r;
        r.ruleId = "roi-t";
        r.name   = "测试";
        r.region = Rect{0, 0, 100, 100};
        r.ngClasses.push_back(makeClassRef(0, "luosi"));
        std::string verr;
        check(validRoi(r, verr), "测试用的 ROI 规则本身有效（否则下面测的是 Invalid 那条路）");

        std::vector<Detection> none;          // 空 = 框内没有任何目标
        const RoiEvaluation ev = evalRoi(r, none, nullptr);
        check(ev.state == ResultState::Ok,
              "★ 「ROI 内无目标」按默认策略判出来是 OK"
              "（实得 " + std::to_string(static_cast<int>(ev.state)) + "，Invalid=0 Ok=1 Ng=2）");

        // 反过来：把这一条 ROI 单独改成 NG → 同样输入应当判 NG。
        // （说明"默认 OK"不是把这条路堵死了，个别 ROI 仍可严判。）
        r.noObjectPolicy = NoObjectPolicy::Ng;
        const RoiEvaluation ev2 = evalRoi(r, none, nullptr);
        check(ev2.state == ResultState::Ng,
              "★ 单独把该 ROI 的「无目标策略」改成 NG 后，同样输入判 NG（个别可严判）");
    }
    rt.shutdown();

    // ============ FIFO 归总：末相机完成时同步消费各队列队首 ============
    //
    //   现场实测：前序工位**比末工位早十几颗**就算完了 —— 物理必然，
    //   那颗料本来就先过前面几个工位。老口径是"按最旧取 N 条"（不看轮次、不看哪台），
    //   取到的**不是同一颗料**（跨颗拼轮）⇒ 画面上几台都 OK，汇总却乱判/全判 NG。
    //   当前口径：每台独立 FIFO；末相机回调同步取各 FIFO 队首一条。
    //   这条用例把当时的时序钉住：一台提前 4 颗到货、一台是末工位（触发源），
    //   两台都 OK ⇒ **每一轮都必须 OK 且收到 2/2**（一条都不许丢）。
    {
        Aggregator::Config act;
        act.timeoutMs   = 20;
        act.stopOnStall = false;
        Aggregator agt(act);
        agt.setBatchSize(2);          // 相机0 = 末工位（触发源）；相机1 = 前序工位
        std::vector<Aggregator::RoundResult> hist;
        std::mutex mtx;
        agt.setRoundSink([&](const Aggregator::RoundResult& rr)
        {
            std::lock_guard<std::mutex> lk(mtx);
            hist.push_back(rr);
        });
        agt.start();

        auto pushT = [&](int cam, uint64_t rid, ResultState st)
        {
            ProcessedResult pr;
            pr.cameraIndex = cam;
            pr.roundId     = rid;
            pr.frameId     = rid;
            pr.state       = st;
            pr.reason      = "测试";
            agt.submitCameraResult(cam, std::move(pr));
        };

        const int kEarly = 4;         // 前序工位比末工位早几颗（现场是 15 颗）
        for (int n = 0; n <= 20; ++n)
        {
            if (n == 0)
            {
                // 开跑那一刻它已经攒了几颗：0..kEarly（按轮次号递增到货）
                for (int k = 0; k <= kEarly; ++k)
                    pushT(1, static_cast<uint64_t>(k), ResultState::Ok);
            }
            else
            {
                pushT(1, static_cast<uint64_t>(n + kEarly), ResultState::Ok);   // 提前到货
            }
            pushT(0, static_cast<uint64_t>(n), ResultState::Ok);                // 末工位这一轮
            const size_t before = [&] { std::lock_guard<std::mutex> lk(mtx); return hist.size(); }();
            agt.onFrameDone(0, static_cast<uint64_t>(n));
            {
                std::lock_guard<std::mutex> lk(mtx);
                check(hist.size() == before + 1,
                      "末相机 onFrameDone 返回前已同步完成本轮归总回调");
            }
            for (int i = 0; i < 60; ++i)      // ⚠ 等的时候不能抱着锁睡
            {
                bool done = false;
                {
                    std::lock_guard<std::mutex> lk(mtx);
                    done = (static_cast<int>(hist.size()) > n);
                }
                if (done)
                    break;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        for (int i = 0; i < 300; ++i)
        {
            bool done = false;
            {
                std::lock_guard<std::mutex> lk(mtx);
                done = (hist.size() >= 21);
            }
            if (done)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        int okRounds = 0, fullRounds = 0;
        for (const Aggregator::RoundResult& rr : hist)
        {
            if (rr.state == ResultState::Ok)
                ++okRounds;
            if (rr.consumed >= 2)
                ++fullRounds;
        }
        std::printf("  提前到货用例：共 %zu 轮判决（OK %d，收到 2/2 的 %d 轮）\n",
                    hist.size(), okRounds, fullRounds);
        check(hist.size() >= 21, "提前到货：每一轮都出判决（一条都不许吞）");
        check(fullRounds >= 18,
              "★★ 提前到货的判定**留着等它那一轮**：绝大多数轮次都该收到 2/2（实得 " +
                  std::to_string(fullRounds) + "/" + std::to_string(hist.size()) + "）");
        check(okRounds >= 18,
              "★★ 两台都 OK ⇒ 汇总必须给 OK（实得 OK " + std::to_string(okRounds) + " 轮）");
        agt.stop();
    }

    // ============ FIFO 语义：只消费当前序号，迟到票丢弃，未来票保留 ============
    //
    //   现场（img_jiheyj 的 `ui_perf-1019.log` 第 162 / 231 轮，同一个根因）：
    //   某台的判定只是**晚到**，旧代码用"累计到货条数 vs 轮次号"猜出"它漏了一颗触发"，
    //   给它打上偏移 ⇒ 从那一轮起同一轮拼的是**不同颗料**的票
    //   ⇒ 判 NG 的料被吹成 OK、好料被吹成 NG（总账守恒，对账全绿）。
    //   更糟的是：那一颗**真正的 NG 稍后才到**，只能当"已判过的旧轮"丢掉，而旧代码不写日志。
    //
    //   这条用例验证：归总按末相机当前序号取各 FIFO 队首；迟到结果不会错挂到下一轮，
    //   未来结果不会提前消费；缺票只首页软件告警 + NG，不触发停机。
    {
        Aggregator::Config al;
        al.timeoutMs   = 10;
        al.stopOnStall = false;
        Aggregator agl(al);
        agl.setBatchSize(2);
        const uint8_t part2[2] = {1, 1};
        agl.setParticipation(part2, 2);
        agl.setRequireComplete(true);
        agl.setIgnoreIncomplete(false);      // 硬触发口径：缺票 ⇒ 不许判 OK
        std::vector<Aggregator::RoundResult> hl;
        std::mutex ml;
        int stopCalls = 0;
        agl.setRoundSink([&](const Aggregator::RoundResult& rr)
        {
            std::lock_guard<std::mutex> lk(ml);
            hl.push_back(rr);
        });
        agl.setStopSink([&](const std::string&) { ++stopCalls; });
        agl.start();
        auto pushL = [&](int cam, uint64_t rid, ResultState st)
        {
            ProcessedResult pr;
            pr.cameraIndex = cam;
            pr.roundId     = rid;
            pr.frameId     = rid;
            pr.state       = st;
            pr.reason      = "测试";
            agl.submitCameraResult(cam, std::move(pr));
        };
        auto waitRounds = [&](size_t n)
        {
            for (int i = 0; i < 200; ++i)
            {
                {
                    std::lock_guard<std::mutex> lk(ml);
                    if (hl.size() >= n)
                        return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        };

        // 第 1 轮：两台都到、都 OK ⇒ 正常一轮 OK（基准）
        pushL(0, 1, ResultState::Ok);
        pushL(1, 1, ResultState::Ok);
        agl.onFrameDone(0, 1);
        waitRounds(1);

        // 第 2 轮：只有末工位的 OK 到，另一台**这一颗还没出来** ⇒ 缺票 ⇒ NG
        pushL(0, 2, ResultState::Ok);
        agl.onFrameDone(0, 2);
        waitRounds(2);

        // 第 2 轮缺少的相机结果随后到达；它已经迟到，下一轮不能再使用。
        pushL(1, 2, ResultState::Ng);

        // 第 3 轮：相机2队首先是迟到 NG，丢弃后取当前序号 3 的 OK。
        pushL(0, 3, ResultState::Ok);
        pushL(1, 3, ResultState::Ok);
        agl.onFrameDone(0, 3);
        waitRounds(3);

        // 第 4 轮：相机2提前给出未来序号 5，不能提前拿来顶序号 4；未来票留在队首。
        pushL(0, 4, ResultState::Ok);
        pushL(1, 5, ResultState::Ok);
        agl.onFrameDone(0, 4);
        waitRounds(4);

        // 第 5 轮：消费此前保留的相机2序号 5。
        pushL(0, 5, ResultState::Ok);
        agl.onFrameDone(0, 5);
        waitRounds(5);
        agl.stop();

        const Aggregator::Stats al2 = agl.stats();
        std::lock_guard<std::mutex> lk(ml);
        check(hl.size() >= 5, "错位/迟到用例：五轮都出判决（实得 " +
                                  std::to_string(hl.size()) + "）");
        if (hl.size() >= 5)
        {
            check(hl[0].state == ResultState::Ok,
                  "★ 基准：两台都到、都 OK ⇒ 第 1 轮是 OK");
            check(hl[1].state != ResultState::Ok,
                  "★★★ **缺票不许判 OK**：第 2 轮只到了一台 ⇒ 必须是 NG");
            check(hl[1].camLabels.find("c2=-") != std::string::npos,
                  "★★ 日志里要如实写出缺哪一台（`c2=-`）：实得「" + hl[1].camLabels + "」");
            check(hl[2].state == ResultState::Ok && hl[2].camLabels == "c1=3 c2=3",
                  "★ 迟到 NG 不挂到下一轮，当前序号 3 的两张 OK 才组成第 3 轮：" + hl[2].camLabels);
            check(!hl[1].sequencesComplete && !hl[1].sequencesMatch &&
                      hl[1].sequenceLabels.find("c2=-") != std::string::npos,
                  "缺票序号显示为 -，不会把未取齐误记为序号一致");
            check(hl[2].cameraSequences == std::vector<uint64_t>({3, 3}) &&
                       hl[2].sequenceSpread == 0 && hl[2].sequencesMatch &&
                       hl[2].sequenceLabels == "c1=3(差=+0) c2=3(差=+0)",
                   "独立 FIFO 最终使用同一当前序号，不用迟到票纠偏");
            check(hl[3].state == ResultState::Ng && hl[3].cameraSequences == std::vector<uint64_t>({4, 0}) &&
                       hl[3].sequenceLabels == "c1=4(差=+0) c2=-",
                   "未来序号 5 不提前消费，序号 4 缺票按 NG");
            check(!hl[0].fifoSequenceIssue && hl[0].cameraVoteLabels == "c1=1:OK c2=1:OK",
                  "完整全OK组留逐相机序号及判定证据");
            check(hl[2].fifoSequenceIssue && hl[2].cameraHeads == std::vector<uint64_t>({3, 2}) &&
                      hl[2].fifoIssue.find("旧票=2") != std::string::npos &&
                      hl[2].cameraVoteLabels == "c1=3:OK c2=3:OK",
                  "旧票丢弃后仍保留原队首及异常证据，即使最终取票序号全相等");
            check(hl[3].fifoSequenceIssue && hl[3].cameraHeads == std::vector<uint64_t>({4, 5}) &&
                      hl[3].fifoIssue.find("大号=5") != std::string::npos,
                  "未来大号按缺票处理仍保留原队首，停机监控可发现");
            check(hl[4].state == ResultState::Ok && hl[4].cameraSequences == std::vector<uint64_t>({5, 5}) &&
                       hl[4].sequencesMatch,
                   "下一轮消费之前保留的未来序号 5");
        }
        check(al2.lateDropped == 1 && al2.lateNgDropped == 1,
              "★★ 迟到票被丢弃并计数，其中迟到 NG 也单独计数");
        check(agl.cameraQueueDepth(1) == 0,
              "★★ 未来票在后续准确轮次被消费，FIFO 最终清空");
        check(al2.partials >= 1,
              "★★ 缺票颗数要能观测（`[对账]`/界面「缺票」那一格；正常应为 0）实得 " +
                  std::to_string(al2.partials));
        check(al2.sequenceMismatchRounds == 3, "缺票、旧票恢复、大号保留三轮均计入异常，不能被精确筛选隐藏");
        check(stopCalls == 0 && !agl.stopLatched(),
              "★★ 缺票只首页软件告警、不停机、不调用停机回调");
    }

    // ========== ★★★ 用例：**全不勾算法 ⇒ 整颗算 OK**（用户 2026-10-19 口径）==========
    //   用户原话：「**全不勾算法，那就是算 OK**」。
    //   ⇒ 没有任何一台参与测量 = 这条线上没有要判的东西 ⇒ 每一颗都判 **Ok**。
    {
        Aggregator::Config an;
        an.timeoutMs   = 10;
        an.stopOnStall = false;
        Aggregator agn(an);
        agn.setBatchSize(2);
        const uint8_t none[2] = {0, 0};        // ★ 一台都不参与（全都没勾算法）
        agn.setParticipation(none, 2);
        agn.setRequireComplete(true);
        agn.setIgnoreIncomplete(false);        // 硬触发口径（最严）也不能把它改判成 NG
        std::vector<Aggregator::RoundResult> hn;
        std::mutex mn;
        agn.setRoundSink([&](const Aggregator::RoundResult& rr)
        {
            std::lock_guard<std::mutex> lk(mn);
            hn.push_back(rr);
        });
        agn.start();
        for (uint64_t n = 1; n <= 3; ++n)
        {
            // 流水线对"没勾算法"的台现在给的就是 Ok（见 pipeline.cpp），照真实产出造数据
            ProcessedResult pr;
            pr.cameraIndex = 0;
            pr.roundId     = n;
            pr.frameId     = n;
            pr.state       = ResultState::Ok;
            pr.reason      = "algorithm_disabled";
            agn.submitCameraResult(0, std::move(pr));
            agn.onFrameDone(0, n);
        }
        for (int i = 0; i < 300; ++i)
        {
            bool done = false;
            {
                std::lock_guard<std::mutex> lk(mn);
                done = (hn.size() >= 3);
            }
            if (done)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        {
            std::lock_guard<std::mutex> lk(mn);
            check(hn.size() >= 3, "全不勾算法：三轮都出判决（实得 " +
                                      std::to_string(hn.size()) + "）");
            int okCnt = 0;
            for (const auto& rr : hn)
                if (rr.state == ResultState::Ok)
                    ++okCnt;
            check(okCnt >= 3,
                  "★★★ **全不勾算法 ⇒ 整颗算 OK**（不是「没测到」）实得 OK " +
                      std::to_string(okCnt) + " 轮");
        }
        agn.stop();
    }

    // ========== ★★★ 用例：**不勾算法的台不该被"等"**（2026-10-20 gotAll 修复）==========
    //   现场：相机槽位没用满（后面几台没配算法）⇒ `have[i]` **永远不 set**
    //   （harvest 的 `!part` 分支直接 `continue`）。旧 `gotAll()` 遍历全部槽位
    //   ⇒ **永远返回 false** ⇒ 每一轮白等满 `timeoutMs`（默认 50 ms），
    //   吞吐被卡在 20 轮/秒，`[汇总]` 里的 `等待 … us` 也全是假的。
    //   这条用例钉住：参与位 {1,0} 时，一轮的 `waitUs` 必须 **远小于** timeout。
    {
        Aggregator::Config agp;
        agp.timeoutMs   = 50;                 // 故意给足 50 ms
        agp.stopOnStall = false;
        Aggregator agpp(agp);
        agpp.setBatchSize(2);
        const uint8_t partP[2] = {1, 0};      // ★ 第 2 台没勾算法（不参与测量）
        agpp.setParticipation(partP, 2);
        std::vector<Aggregator::RoundResult> hp;
        std::mutex mp;
        agpp.setRoundSink([&](const Aggregator::RoundResult& rr)
        {
            std::lock_guard<std::mutex> lk(mp);
            hp.push_back(rr);
        });
        agpp.start();
        for (uint64_t n = 1; n <= 3; ++n)
        {
            ProcessedResult pr;               // 只给"参与测量"的那台造结果
            pr.cameraIndex = 0;
            pr.roundId     = n;
            pr.frameId     = n;
            pr.state       = ResultState::Ok;
            pr.reason      = "ok";
            agpp.submitCameraResult(0, std::move(pr));
            agpp.onFrameDone(0, n);
        }
        for (int i = 0; i < 300; ++i)
        {
            bool done = false;
            {
                std::lock_guard<std::mutex> lk(mp);
                done = (hp.size() >= 3);
            }
            if (done)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        {
            std::lock_guard<std::mutex> lk(mp);
            check(hp.size() >= 3, "不勾算法不被等：三轮都出判决（实得 " +
                                      std::to_string(hp.size()) + "）");
            unsigned long long maxWait = 0;
            int okCntP = 0;
            for (const auto& rr : hp)
            {
                if (rr.waitUs > maxWait) maxWait = rr.waitUs;
                if (rr.state == ResultState::Ok) ++okCntP;
            }
            std::printf("  不勾算法用例：%zu 轮判决，最大 waitUs=%llu\n",
                        hp.size(), maxWait);
            check(maxWait < 5000,
                  "★★★ **不勾算法的台不该被等**：waitUs 必须远小于 timeoutMs(50ms)，实得 " +
                      std::to_string(maxWait) + " us（旧代码这里必然 ≈50000）");
            check(okCntP >= 3, "★★ 参与的那台 OK ⇒ 每轮都判 OK（实得 " +
                                   std::to_string(okCntP) + "）");
        }
        agpp.stop();
    }

    // ========== ★★★ 用例：**只有 OK / NG 两种结果**（用户 2026-10-19 定的口径）==========
    //   · 任一台 NG ⇒ 整颗 NG（一票否决，立刻判）；
    //   · **没有 Invalid 这种结果** —— 一个相机触发就产出一个结果，要么 OK 要么 NG；
    //   · 万一上游还塞了第三种（防御分支）⇒ **按 NG 算**，绝不当"弃权/不计票"；
    //   · 一台有效票都没有 ⇒ 判 **NG**（照样吹），**不是"无效"**。
    {
        Aggregator::Config av;
        av.timeoutMs   = 10;
        av.stopOnStall = false;
        Aggregator agv(av);
        agv.setBatchSize(2);
        const uint8_t part[2] = {1, 1};
        agv.setParticipation(part, 2);
        std::vector<Aggregator::RoundResult> hv;
        std::mutex mv;
        agv.setRoundSink([&](const Aggregator::RoundResult& rr)
        {
            std::lock_guard<std::mutex> lk(mv);
            hv.push_back(rr);
        });
        agv.start();
        auto pushV = [&](int cam, uint64_t rid, ResultState st)
        {
            ProcessedResult pr;
            pr.cameraIndex = cam;
            pr.roundId     = rid;
            pr.frameId     = rid;
            pr.state       = st;
            pr.reason      = "测试";
            agv.submitCameraResult(cam, std::move(pr));
        };
        pushV(0, 1, ResultState::Ng);        // 一台"判不了"（旧的 Invalid）+ 一台 OK ⇒ **NG**
        pushV(1, 1, ResultState::Ok);
        agv.onFrameDone(1, 1);
        pushV(0, 2, ResultState::Ng);        // 两台都是"判不了" ⇒ 没有 OK 票 ⇒ **NG**
        pushV(1, 2, ResultState::Ng);
        agv.onFrameDone(1, 2);
        pushV(0, 3, ResultState::Ng);        // 一台 NG ⇒ 一票否决
        pushV(1, 3, ResultState::Ok);
        agv.onFrameDone(1, 3);
        pushV(0, 4, ResultState::Ok);        // 两台都 OK ⇒ OK（基准）
        pushV(1, 4, ResultState::Ok);
        agv.onFrameDone(1, 4);
        for (int i = 0; i < 300; ++i)
        {
            bool done = false;
            {
                std::lock_guard<std::mutex> lk(mv);
                done = (hv.size() >= 4);
            }
            if (done)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        {
            std::lock_guard<std::mutex> lk(mv);
            check(hv.size() >= 4, "只有 OK/NG：四轮都出判决（实得 " +
                                      std::to_string(hv.size()) + "）");
            if (hv.size() >= 4)
            {
                check(hv[0].camLabels == "c1=1 c2=1" &&
                           hv[1].camLabels == "c1=2 c2=2" &&
                           hv[2].camLabels == "c1=3 c2=3" &&
                           hv[3].camLabels == "c1=4 c2=4",
                       "末相机每次触发只消费各相机当前 FIFO 序号，且顺序一一对应");
                check(hv[0].state == ResultState::Ng,
                      "★★★ **算不出来就是 NG**：一台判不了 + 另一台 OK ⇒ 不许判 OK");
                check(hv[1].state == ResultState::Ng,
                      "★★★ 两台都判不了 ⇒ **NG**（不是「无效」，也不再有第三种状态）");
                check(hv[2].state == ResultState::Ng, "★★ 一台 NG ⇒ 一票否决 ⇒ NG");
                check(hv[3].state == ResultState::Ok, "★ 两台都 OK ⇒ OK（基准）");
            }
            // ★ 全流程**一次都不该出现** Invalid 作为最终结论
            bool anyInvalid = false;
            for (const Aggregator::RoundResult& rr : hv)
                if (rr.state == ResultState::Invalid)
                    anyInvalid = true;
            check(!anyInvalid, "★★★ 一轮的最终结论**只有 OK / NG**，绝不出现 Invalid");
        }
        agv.stop();
    }

    // ========== ★★★ 用例：**没勾算法**那台直接算 OK（参与位 = 0）==========
    {
        Aggregator::Config aw;
        aw.timeoutMs   = 10;
        aw.stopOnStall = false;
        Aggregator agw(aw);
        agw.setBatchSize(2);
        const uint8_t part[2] = {1, 0};       // 相机0 参与；相机1 = 没勾算法
        agw.setParticipation(part, 2);
        std::vector<Aggregator::RoundResult> hw;
        std::mutex mw;
        agw.setRoundSink([&](const Aggregator::RoundResult& rr)
        {
            std::lock_guard<std::mutex> lk(mw);
            hw.push_back(rr);
        });
        agw.start();
        auto pushW = [&](int cam, uint64_t rid, ResultState st)
        {
            ProcessedResult pr;
            pr.cameraIndex = cam;
            pr.roundId     = rid;
            pr.frameId     = rid;
            pr.state       = st;
            pr.reason      = "测试";
            agw.submitCameraResult(cam, std::move(pr));
        };
        for (uint64_t n = 1; n <= 3; ++n)
        {
            // ★ 2026-10-19：没勾算法那台现在由流水线直接给 **Ok**（不再出 Invalid），
            //   而且它**不参与测量**（参与位 = 0）⇒ 结果照读照清但不算票。
            pushW(1, n, ResultState::Ok);
            pushW(0, n, ResultState::Ok);
            agw.onFrameDone(0, n);
        }
        for (int i = 0; i < 300; ++i)
        {
            bool done = false;
            {
                std::lock_guard<std::mutex> lk(mw);
                done = (hw.size() >= 3);
            }
            if (done)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        int okRounds = 0;
        for (const auto& rr : hw)
            if (rr.state == ResultState::Ok)
                ++okRounds;
        std::printf("  没勾算法用例：%zu 轮判决，其中 OK %d 轮\n", hw.size(), okRounds);
        check(hw.size() >= 3, "没勾算法那台不影响出判决");
        check(okRounds >= 3,
              "★★ **没勾算法那台直接算 OK**：只剩一台参与测量的 OK ⇒ 每轮都判 OK");
        ProcessedResult pending;
        pending.frameId = 4;
        pending.state = ResultState::Ng;
        agw.submitCameraResult(0, std::move(pending));
        agw.resetStats();
        check(agw.cameraQueueDepth(0) == 0 && agw.cameraQueueDepth(1) == 0,
              "清零会清空各相机独立结果 FIFO");
        agw.stop();
    }

    // 相机数量及带输出位置均可配置；FIFO 序号复用业务帧号，仍不按旧 roundId 标签挑票。
    for (int n : {1, 2, 3, 6, 10})
    {
        Aggregator::Config cfg;
        cfg.stopOnStall = false;
        Aggregator fifo(cfg);
        fifo.setBatchSize(n);
        std::vector<uint8_t> part(static_cast<size_t>(n), 1);
        fifo.setParticipation(part.data(), n);
        const int output = n / 2; // 刻意不总选最后槽位，更不固定第六台
        std::vector<Aggregator::RoundResult> rounds;
        fifo.setRoundSink([&](const Aggregator::RoundResult& rr) { rounds.push_back(rr); });
        auto put = [&](int cam, int r) {
            ProcessedResult pr;
            pr.roundId = static_cast<uint64_t>(r + 1);
            pr.frameId = static_cast<uint64_t>(r + 1);
            pr.state = cam == 0 && r == 1 ? ResultState::Ng : ResultState::Ok;
            return fifo.submitCameraResult(cam, std::move(pr));
        };
        fifo.start();
        for (int cam = 0; cam < n; ++cam)
            if (cam != output)
                for (int r = 0; r < 3; ++r)
                    put(cam, r);
        bool valid = true;
        for (int r = 0; r < 3; ++r)
        {
            put(output, r);
            fifo.onFrameDone(output, static_cast<uint64_t>(r + 1));
            valid = valid && rounds.size() == static_cast<size_t>(r + 1);
            if (rounds.empty())
                continue;
            const auto& rr = rounds.back();
            valid = valid && rr.outputCameraIndex == output &&
                rr.outputSequence == static_cast<uint64_t>(r + 1) &&
                rr.cameraSequences == std::vector<uint64_t>(static_cast<size_t>(n), r + 1) &&
                rr.sequencesComplete && rr.sequencesMatch && rr.sequenceSpread == 0 &&
                rr.state == (r == 1 ? ResultState::Ng : ResultState::Ok);
        }
        check(valid, std::to_string(n) + "台、c" + std::to_string(output + 1) +
              "归总：独立序号1/2/3、前序积压不影响本组序号，不使用roundId配对");
        fifo.stop();
        fifo.resetStats();
        fifo.start();
        for (int cam = 0; cam < n; ++cam)
            put(cam, 0);
        fifo.onFrameDone(output, 1);
        check(rounds.back().cameraSequences == std::vector<uint64_t>(static_cast<size_t>(n), 1) &&
                  fifo.stats().sequenceMismatchRounds == 0,
              std::to_string(n) + "台开始/清零后，各台计数重新从0起，第一张序号1");
        for (int cam = 0; cam < n; ++cam)
            put(cam, 1);
        fifo.stop();
        fifo.start();
        for (int cam = 0; cam < n; ++cam)
            put(cam, 0);
        fifo.onFrameDone(output, 1);
        check(rounds.back().cameraSequences == std::vector<uint64_t>(static_cast<size_t>(n), 1),
              std::to_string(n) + "台直接重新开始也清空旧票并重置独立序号");
        fifo.stop();
    }

    // 六相机：只各取最老一票、末相机同步归总，停机清零/重新开始无旧票。
    {
        Aggregator::Config cfg;
        cfg.stopOnStall = false;
        Aggregator fifo(cfg);
        fifo.setBatchSize(6);
        const uint8_t part[6] = {1, 1, 1, 1, 1, 1};
        fifo.setParticipation(part, 6);
        fifo.setIgnoreIncomplete(false);
        std::vector<Aggregator::RoundResult> rounds;
        const auto caller = std::this_thread::get_id();
        bool sameThread = true;
        fifo.setRoundSink([&](const Aggregator::RoundResult& rr) {
            sameThread = sameThread && std::this_thread::get_id() == caller;
            rounds.push_back(rr);
        });
        auto put = [&](int cam, uint64_t label, ResultState state) {
            ProcessedResult pr;
            pr.roundId = label;
            pr.frameId = label;
            pr.state = state;
            return fifo.submitCameraResult(cam, std::move(pr));
        };
        fifo.start();
        for (int cam = 0; cam < 5; ++cam)
        {
            put(cam, 1, cam == 0 ? ResultState::Ng : ResultState::Ok);
            put(cam, 2, ResultState::Ok);
        }
        check(rounds.empty(), "前五台入 FIFO 不自行触发归总");
        put(5, 1, ResultState::Ok);
        fifo.onFrameDone(5, 1);
        check(rounds.size() == 1 && sameThread,
              "末相机在调用线程内完成归总，没有归总线程或触发积压队列");
        if (!rounds.empty())
        {
            check(rounds[0].state == ResultState::Ng && rounds[0].consumed == 6,
                  "第一台 NG 也要取齐六台各一票，包括末相机自己的票");
            check(rounds[0].camLabels == "c1=1 c2=1 c3=1 c4=1 c5=1 c6=1",
                  "各台只取当前 FIFO 序号，六台结果严格一料一组");
        }
        bool retained = fifo.cameraQueueDepth(5) == 0;
        for (int cam = 0; cam < 5; ++cam)
            retained = retained && fifo.cameraQueueDepth(cam) == 1;
        check(retained, "归总一次只消费一组，前五台下一票保留，末相机无缺票");
        put(5, 2, ResultState::Ok);
        fifo.onFrameDone(5, 2);
        check(rounds.size() == 2 && rounds.back().state == ResultState::Ok &&
                  rounds.back().consumed == 6 && fifo.stats().consumed == 12,
              "第二次立即取下一组，上一颗 NG 不串到下一颗 OK");
        check(fifo.stats().triggerDepth == 0 && fifo.stats().queueDepth == 0,
              "两次归总后所有 FIFO 清空，归总没有额外积压");

        for (int cam = 0; cam < 6; ++cam)
            put(cam, 999, ResultState::Ng);
        fifo.stop();
        fifo.resetStats();
        const auto cleared = fifo.stats();
        check(cleared.queueDepth == 0 && cleared.triggers == 0 &&
                  cleared.consumed == 0 && cleared.partials == 0 && !fifo.stopLatched(),
              "停机清零无条件清空六台 FIFO、归总计数及停机闩");
        check(rounds.size() == 2, "清零本身不产生归总、不发额外结果");
        fifo.start();
        for (int cam = 0; cam < 6; ++cam)
            put(cam, 1, ResultState::Ok);
        fifo.onFrameDone(5, 1);
        check(rounds.size() == 3 && rounds.back().state == ResultState::Ok &&
                  rounds.back().consumed == 6 && fifo.stats().triggers == 1,
              "清零再开始从新一组计数，旧 NG 票全部移除");

        for (int cam = 0; cam < 6; ++cam)
            put(cam, 1, ResultState::Ng);
        fifo.stop();
        fifo.start();
        check(fifo.stats().queueDepth == 0,
              "即使没有手动清零，重新启动也清空全部相机 FIFO");
        fifo.stop();
    }

    // ========== ★★★ 用例：**吹气模式 A 的件号对齐**（2026-09-21，见 motion/piece_sync.h）==========
    //
    //   为什么要有这条：模式 A（手册 §3.6.1 模式 0）里，吹气指令 `Set_Trig_Blow_*(件号)`
    //   必须用**板卡的件号** —— 用我们自己的号，手册原文「物件已经过吹气口后对该物件的
    //   指令无效」⇒ 一颗都不吹（现场就是这个症状）。而"我们的第 N 轮 = 板卡的第几号件"
    //   只能靠 `Get_Camera_Result_Updata` 回读登记。这条用例把这段逻辑钉住：
    //     ① 登记过 ⇒ **拿到的是板卡的号**（不是我们推算的号）；
    //     ② 没登记（末相机结果没上来）⇒ 按最近一次外推，并且**计数**（现场要看得见）；
    //     ③ 同一轮两台相机报的件号不一致 ⇒ **算一次不自洽**（长期必须是 0）；
    //     ④ 同一台相机跳号 ⇒ 也算不自洽（说明我们少写/多写了结果）；
    //     ⑤ 新一轮「开始」要 `clear()` 清干净 —— 板卡 Close 会把件号复位，
    //        留着上一轮的旧号去吹，正好是"吹错颗"最典型的复现路径。
    {
        std::printf("--- 吹气模式A：轮次号 ↔ 板卡件号 的对齐 ---\n");
        yj::PieceSync ps;

        // 板卡从 100 号开始（故意不跟我们的轮次号一样 —— 这才测得出"用的是板卡的号"）
        ps.noteCameraPiece(1, 0, 100);
        ps.noteCameraPiece(2, 0, 100);
        ps.noteCameraPiece(3, 0, 100);
        ps.noteCameraPiece(4, 0, 100);
        check(ps.mismatch() == 0, "① 同一轮四台相机报同一个件号 ⇒ 不算不一致");

        unsigned long p = 0;
        check(ps.pieceForRound(0, &p) && p == 100,
              "① 第 0 轮的吹气件号 = **板卡的 100**（不是我们的 0）：实得 " + std::to_string(p));

        // 每颗料四台，板卡件号逐颗 +1
        for (uint64_t r = 1; r <= 3; ++r)
            for (int c = 1; c <= 4; ++c)
                ps.noteCameraPiece(c, r, 100 + static_cast<unsigned long>(r));
        const bool got3 = ps.pieceForRound(3, &p);
        check(got3 && p == 103, "① 第 3 轮的吹气件号 = 103（实得 " + std::to_string(p) + "）");
        check(ps.mismatch() == 0,
              "① 一路顺下来不该出现不一致（实得 " + std::to_string(ps.mismatch()) + "）");

        // ② 第 4 轮**没登记**（末相机结果没上来）⇒ 外推 104，并且 fallback 计数 +1
        //   ⚠ 先取值再拼字符串：实参求值顺序是未定义的，`std::to_string(p)` 可能先于
        //     被测函数求值 —— 那样打印出来的会是**旧值**（这条用例一开始就踩了）。
        const unsigned long long fb0 = ps.fallback();
        check(ps.pieceForRound(4, &p) == false, "② 没登记的那一轮取不到权威件号");
        const bool predOk = ps.predictForRound(4, &p);
        const unsigned long predPiece = p;
        check(predOk && predPiece == 104,
              "② 外推得到 104（实得 " + std::to_string(predPiece) + "）");
        check(ps.fallback() == fb0 + 1, "② 外推要**计数**（现场看得见漏了几颗）");

        // 先把四台相机重新拉回同一号（第 4 轮补登记），下一段才测得出"同轮不一致"
        for (int c = 1; c <= 4; ++c)
            ps.noteCameraPiece(c, 4, 104);
        check(ps.mismatch() == 0, "③ 补登记第 4 轮后又回到完全一致");

        // ③ 同一轮里两台相机报的件号不一样 ⇒ 算不自洽
        const unsigned long long mm0 = ps.mismatch();
        ps.noteCameraPiece(1, 5, 105);
        ps.noteCameraPiece(2, 5, 105);          // 同一轮、同一个件号 ⇒ 不该计数
        check(ps.mismatch() == mm0, "③ 同一轮两台相机报同一个件号 ⇒ 不算不一致");
        ps.noteCameraPiece(3, 5, 106);          // 串号了：跳号(+1) + 与同轮的 105 不一致(+1)
        const unsigned long long mmAfter = ps.mismatch();
        check(mmAfter == mm0 + 2,
              "③ 件号串号要抓得住：跳号 +1、与同轮不一致 +1（实得 " +
                  std::to_string(mmAfter - mm0) + "）");
        const bool got5 = ps.pieceForRound(5, &p);
        check(got5 && p == 105, "③ 先到的那个件号为准（保留 105，实得 " + std::to_string(p) + "）");

        // ④ 同一台相机跳号（少了/多了一条结果）
        const unsigned long long mm1 = ps.mismatch();
        ps.noteCameraPiece(1, 6, 108);          // 105 → 108：中间少了两条
        const unsigned long long mm2 = ps.mismatch();
        check(mm2 == mm1 + 1,
              "④ 同一台相机跳号 ⇒ 也算不自洽（实得 " + std::to_string(mm2 - mm1) + "）");

        // ⑤ 「开始」清干净：上一轮的（轮次, 件号）一条都不许留
        ps.clear();
        check(ps.samples() == 0 && ps.mismatch() == 0 && ps.fallback() == 0,
              "⑤ clear() 后自校验计数归零");
        check(ps.pieceForRound(3, &p) == false && ps.predictForRound(3, &p) == false,
              "⑤ clear() 后旧轮次既不命中也不外推（板卡 Close 已把件号复位）");
    }

    std::printf("\n================ PASS=%d FAIL=%d ================\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
