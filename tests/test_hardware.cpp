// 真机硬件探针（无界面）。
//
// 为什么要有它：GUI 在 SSH 会话里起不来（拿不到 GL 上下文），
// 所以"相机能不能开、板卡能不能开"这两件事**没法靠界面验**。这个探针就是补这个口子。
//
// ⚠⚠ 安全：**只做"打开 + 查询"，绝不做任何会让转盘动起来的事。**
//    不使能、不 jog、不启动、不吹气。板卡部分只调 Init / Open / GetLinkState / 读类型站号。
//    这台机器带真实转盘，动了就是撞机级后果。
//
// 在开发机上跑会报"没有相机 / 没有板卡"—— 那是正常的，它本来就是给测试机用的。
//
// 跑法：build\Release\test_hardware.exe，退出码 0 = 探针本身没出错
//       （硬件不在不算失败，会明确写"未发现"）

#include <cstdarg>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>

#include <windows.h>

#include "core/camera/cam_ds.h"
#include "core/camera/cam_haik.h"
#include "core/camera/camera.h"
#include "motion/motion_board.h"

using namespace yj;

// 自己写日志文件（UTF-8），不靠 PowerShell 抓 stdout ——
// 那条路会按控制台代码页(GBK)解码，中文全成乱码，排查时白费劲。
static std::FILE* g_log = nullptr;

static void logf(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stdout, fmt, ap);
    std::fflush(stdout);
    if (g_log) { std::vfprintf(g_log, fmt, ap); std::fflush(g_log); }
    va_end(ap);
}

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& what)
{
    if (cond) { logf("  [PASS] %s\n", what.c_str()); ++g_pass; }
    else      { logf("  [FAIL] %s\n", what.c_str()); ++g_fail; }
}

static void info(const std::string& s) { logf("  [INFO] %s\n", s.c_str()); }

// ==================== ★★ 属性探针（--props）====================
//
// 用户 2026-09-15：「一个工程可能有多个相机……也可能是不一样厂家牌子的，
//   就是工位1 是海康，工位2 可能是度申 或其他」+「直接完善度申相机的了」。
//
// 起因：两家的**参数名**是同一套 GenICam 标准名（见 ICamera 里的长篇说明），
//   但有些参数的**取值含义**两家不一样 —— 最典型的是**触发源线**：
//     度申专用接口是 0=软件、1~8 = Line1~Line8（**1 起**）
//     海康是 LINE0..LINE3（**0 起**）
//   差这一格就是"接到隔壁那根线上"，而且**不报错**。
//
// ★ 所以这个探针只干一件事：**把每台相机对每个属性的合法取值问回来**，别猜。
//   插一台度申跑一遍、再跑一遍海康，两张表对齐看，映射表照着写，一次就对。
//
// ⚠ 只读：只 Get，不 Set；不改任何持久化设置；不动转盘。
static void probeProperties()
{
    logf("\n==================== 相机属性探针（只读）====================\n");
    logf("属性名用 GenICam 标准名 —— 两家的 SDK 是同一套名字，\n");
    logf("所以这张表能直接对照：同名属性，取值是不是也一样，一眼就能看出来。\n");

    struct Vendor { const char* name; std::vector<std::string> ids; };
    std::vector<Vendor> vendors;
    {
        CameraHaik hk;
        Vendor v; v.name = "海康"; hk.listCameras(v.ids); vendors.push_back(v);
    }
    {
        CameraDs ds;
        Vendor v; v.name = "度申"; ds.listCameras(v.ids); vendors.push_back(v);
    }

    // 要问的属性 = 我们界面上有的那些 + 触发相关的
    struct PropQ { const char* name; const char* what; };
    static const PropQ kQ[] = {
        {"ExposureTime",               "曝光时间(us)"},
        {"ExposureAuto",               "自动曝光 0关/1一次/2连续"},
        {"Gain",                       "增益"},
        {"GainAuto",                   "自动增益"},
        {"BalanceWhiteAuto",           "白平衡 0关/1一次/2连续"},
        {"AcquisitionFrameRate",       "帧率"},
        {"AcquisitionFrameRateEnable", "帧率使能(bool)"},
        {"TriggerMode",                "触发模式"},
        {"TriggerSource",              "★触发源（两家取值不同，重点看）"},
        {"TriggerActivation",          "★触发沿（两家取值不同，重点看）"},
        {"TriggerDelay",               "触发延时"},
        {"AcquisitionBurstFrameCount", "每触发几张"},
        {"PixelFormat",                "像素格式"},
        {"DeviceUserID",               "设备名"},
    };

    int opened = 0;
    for (const Vendor& v : vendors)
    {
        logf("\n--------- %s ---------\n", v.name);
        if (v.ids.empty())
        {
            info(std::string(v.name) + "：未发现相机（没插 / 没装驱动 / 被别处占用）");
            continue;
        }

        for (const std::string& id : v.ids)
        {
            CameraConfig cfg;
            cfg.vendor = v.name;
            cfg.serial = id;
            cfg.triggerEnabled = false;   // 连续：只查属性，不碰触发
            cfg.frameRate      = 10.0;

            std::string err;
            std::unique_ptr<ICamera> cam = makeVendorCamera(cfg, &err);
            if (!cam)
            {
                logf("  【%s】打开失败：%s\n", id.c_str(),
                     err.empty() ? "(没有错误信息)" : err.c_str());
                continue;
            }
            ++opened;

            logf("  【%s】\n", id.c_str());
            for (const PropQ& q : kQ)
            {
                // 三种类型依次试：float（带范围）→ enum（带合法取值）→ bool
                ICamera::FloatProp f;
                if (cam->getFloatProp(q.name, f))
                {
                    if (f.hasRange)
                        logf("    %-28s %-26s float  cur=%g  范围[%g, %g]%s\n",
                             q.name, q.what, f.cur, f.min, f.max,
                             f.step > 0 ? "" : "");
                    else
                        logf("    %-28s %-26s float  cur=%g  (相机没给范围)\n",
                             q.name, q.what, f.cur);
                    continue;
                }

                ICamera::EnumProp e;
                if (cam->getEnumProp(q.name, e))
                {
                    std::string items;
                    for (const auto& it : e.items)
                    {
                        if (!items.empty()) items += ", ";
                        items += std::to_string(it.first);
                        if (!it.second.empty()) { items += ":"; items += it.second; }
                    }
                    logf("    %-28s %-26s enum   cur=%d  合法: %s\n",
                         q.name, q.what, e.cur,
                         items.empty() ? "(相机没报出合法取值)" : items.c_str());
                    continue;
                }

                bool b = false;
                if (cam->getBoolProp(q.name, b))
                {
                    logf("    %-28s %-26s bool   = %s\n",
                         q.name, q.what, b ? "true" : "false");
                    continue;
                }

                logf("    %-28s %-26s —— 这台相机没有这个属性（或不是这三类）\n",
                     q.name, q.what);
            }

            // 打开只是为了查属性 —— 查完就走，不长期占着设备
            cam->stop();
            cam.reset();
        }
    }

    logf("\n属性探针：查了 %d 台相机的属性\n", opened);
    check(true, "属性探针跑完（结果见上表）");
    if (opened == 0)
        info("⚠ 一台都没打开 —— 探针等于没跑。先确认相机没被主程序占着");
}

// ==================== 相机 ====================
static void probeCameras()
{
    logf("\n==================== 相机 ====================\n");
    logf("海康 SDK 加载 = %s\n", CameraHaik::probeSdk() ? "是" : "否");
    logf("度申 SDK 加载 = %s\n", CameraDs::probeSdk() ? "是" : "否");

    struct Vendor { const char* name; std::vector<std::string> ids; };
    std::vector<Vendor> vendors;

    {
        CameraHaik hk;
        Vendor v;
        v.name = "海康";
        hk.listCameras(v.ids);
        vendors.push_back(v);
    }
    {
        CameraDs ds;
        Vendor v;
        v.name = "度申";
        ds.listCameras(v.ids);
        vendors.push_back(v);
    }

    int total = 0;
    for (const Vendor& v : vendors)
    {
        logf("\n--- %s ---\n", v.name);
        if (v.ids.empty())
        {
            info(std::string(v.name) + "：未发现相机");
            continue;
        }
        logf("  发现 %zu 台：\n", v.ids.size());
        for (const std::string& s : v.ids)
            logf("    %s\n", s.c_str());
        total += static_cast<int>(v.ids.size());
    }
    logf("\n合计发现相机 %d 台\n", total);
    check(true, "相机枚举完成（数量见上）");

    if (total == 0)
    {
        info("没有相机，跳过后续的打开/取帧验证");
        return;
    }

    // ---- 打开第一台，验证连续模式取帧 ----
    // 只开一台、只取几帧就关 —— 不长期占用，也不改任何持久化设置。
    for (Vendor& v : vendors)
    {
        if (v.ids.empty())
            continue;

        logf("\n--- 打开 %s 的第一台，验证连续模式 ---\n", v.name);

        CameraConfig cfg;
        cfg.vendor = v.name;
        cfg.serial = v.ids.front();
        cfg.triggerEnabled  = false;   // 连续
        cfg.softwareTrigger = false;
        cfg.frameRate = 10.0;

        std::string openErr;
        std::unique_ptr<ICamera> cam = makeVendorCamera(cfg, &openErr);
        if (!cam)
        {
            check(false, std::string(v.name) + " 相机打开失败");
            logf("  [原因] %s\n", openErr.empty() ? "(没有错误信息)" : openErr.c_str());
            continue;
        }
        check(true, std::string(v.name) + " 相机打开成功");

        int got = 0;
        cam->setSink([&got](RawFrame&& f) {
            (void)f;
            ++got;
        });
        cam->start();

        // 给它 1.5 秒收帧（连续模式下相机自己按帧率回调）
        for (int i = 0; i < 30 && got < 5; ++i)
            ::Sleep(50);

        logf("  1.5 秒内收到 %d 帧\n", got);
        check(got > 0, std::string(v.name) + " 连续模式**取到帧了**");

        // ---- 再验软触发模式：切模式 → 放行一次 → 应该来一帧 ----
        //
        // 触发模式现场是硬触发（板卡发脉冲），但**硬触发需要板卡真的在打脉冲**，
        // 探针不能去驱动转盘。所以这里验**软触发**那条路：
        // 它和硬触发在相机侧走的是同一条回调，能验证"触发模式下相机受控出图"。
        {
            got = 0;
            CameraConfig trigCfg = cfg;
            trigCfg.triggerEnabled  = true;
            trigCfg.softwareTrigger = true;   // 软触发
            cam->applyConfig(trigCfg);

            // 软触发模式下**不该自己出图**
            ::Sleep(400);
            const int idleFrames = got;
            logf("  切到软触发后 0.4 秒：收到 %d 帧（应为 0 —— 触发模式不主动出图）\n", idleFrames);
            check(idleFrames == 0, "★ 触发模式下相机不主动出图（说明模式真的切过去了）");

            // 放行一次 → 应该来一帧
            cam->softTrigger();
            for (int i = 0; i < 20 && got == 0; ++i)
                ::Sleep(50);
            logf("  软触发一次后：收到 %d 帧\n", got);
            check(got > 0, "★ 软触发一次**出图了**（触发链路通）");
        }

        cam->stop();   // close() 在厂商类的析构里，出了作用域自然关

        info(std::string(v.name) + " 已停止（析构时关闭设备）");
        break;   // 验一台就够，别把现场所有相机都占上
    }
}

// ==================== 板卡 ====================
// ★ 走**生产路径**：`createMotionBoard()`，也就是 McfMotionBoard（真卡）。
//
// 为什么不再自己 LoadLibrary 一套：那样验的是"我能不能调 SDK"，
// 而不是"**生产代码**能不能开卡"。两者出问题时差别很大 ——
// 生产路径还要经过工厂、接口、宿主那几层，自己直连会把这些都绕过去。
static void probeBoard()
{
    logf("\n==================== 运动控制卡 ====================\n");

    std::string err;
    std::unique_ptr<IMotionBoard> board = createMotionBoard(&err);
    if (!board)
    {
        // 用户 2026-09-12 明确「不要什么仿真」：拿不到真卡就**如实说拿不到**，
        // 而不是悄悄换一张仿真卡让探针"通过"。开发机上出现这条是预期的。
        info("拿不到真板卡 —— " + err);
        return;
    }
    check(true, "真板卡后端加载成功（McfMotionBoard，走生产工厂）");

    // ⚠ 只到"打开 + 读状态"为止：**绝不使能、绝不 jog、绝不启动、绝不打输出位**。
    //   这台机器带真实转盘，多走一步是撞机级的后果。
    //
    // ★ type 必须**预置**成现场型号（2）—— 它是 in/out 参数：
    //   你告诉它要找哪种卡，它把站号填回来。传 0 会"返回 0 但什么都没打开"，
    //   那是踩过的坑（探针第一版就是这么写的）。
    unsigned short type = 2;
    unsigned short num  = 0;
    const short rc = board->open(&type, &num);

    logf("  open() 返回 %d，板卡类型=%u 站号=%u\n",
         static_cast<int>(rc), type, num);
    check(rc == 0, "★ 运动控制卡**打开成功**（返回 0）");
    if (rc != 0)
    {
        info("开卡失败就不往下走了 —— 后面的读数在没开卡时没有意义");
        return;
    }
    check(type == 2, "板卡类型 = 2（现场是 2）");

    const BoardStatus s = board->status();
    logf("  编码器=%ld 命令位置=%ld 报警=%d\n",
         s.encoder, s.position, s.alarmed ? 1 : 0);
    // ⚠ 故意**不**断言"无报警"：MCF_Get_Servo_Alarm_Net 读的是伺服报警**输入引脚**，
    //   极性未验证，母工程也从不读它；引脚悬空同样是 1。拿它判故障会追一个不存在的问题。
    info("（伺服报警输入未采信：极性未验证，母工程也不用这个读法）");

    // 相机触发计数：板卡侧自己数的，是"真的拍了几张"的权威来源
    // （比相机侧自己报的交付数更可信 —— 那一侧丢帧时数不上）。
    for (int i = 0; i < 8; ++i)
        if (s.cameraTrig[i] != 0)
            logf("  相机%d 拍照触发计数 = %lu\n", i + 1, s.cameraTrig[i]);

    info("★ 探针到此为止：没有使能、没有 jog、没有启动、没有打输出位 —— 转盘不会被它动");
}

// ==================== ★ DOUT → 相机 对应关系 ====================
// 用户定的第一步：**只打板卡的输出位，看哪台相机出帧**。
// 「DOUT i 接的是哪台相机」读代码得不出来，只能打一发数一帧 —— 这个模式就干这个。
// ⚠ 只打输出位：不使能、不 jog、不启动筛选、不动转盘。
static void probeDoutToCamera()
{
    logf("\n==================== ★ DOUT → 相机 对应关系 ====================\n");
    logf("⚠ 只打输出位：不使能、不 jog、不启动筛选、不动转盘\n");

    std::string err;
    std::unique_ptr<IMotionBoard> board = createMotionBoard(&err);
    if (!board)
    {
        check(false, "拿不到真板卡 —— " + err);
        return;
    }

    unsigned short type = 2, num = 0;
    const short rc = board->open(&type, &num);
    check(rc == 0, "板卡已打开");
    if (rc != 0)
        return;

    // ---- 把海康相机全部打开，硬触发 + LINE0（现场就是这个接线）----
    CameraHaik probe;
    std::vector<std::string> serials;
    probe.listCameras(serials);
    if (serials.empty())
    {
        check(false, "没枚举到海康相机");
        return;
    }
    logf("  海康相机 %zu 台\n", serials.size());

    struct Cam {
        std::string              name;
        std::unique_ptr<ICamera> cam;
        std::atomic<int>         frames{0};
    };
    std::vector<std::unique_ptr<Cam>> cams;

    for (const std::string& sn : serials)
    {
        CameraConfig cfg;
        cfg.vendor          = "海康";
        cfg.serial          = sn;
        cfg.triggerEnabled  = true;    // 硬触发
        cfg.softwareTrigger = false;
        cfg.triggerLine     = 0;       // LINE0

        std::string openErr;
        std::unique_ptr<ICamera> c = makeVendorCamera(cfg, &openErr);
        if (!c)
        {
            logf("  [WARN] %s 打开失败：%s\n", sn.c_str(), openErr.c_str());
            continue;
        }
        auto item = std::make_unique<Cam>();
        item->name = sn;
        Cam* raw = item.get();
        c->setSink([raw](RawFrame&&) { raw->frames.fetch_add(1); });
        c->start();
        item->cam = std::move(c);
        cams.push_back(std::move(item));
    }
    check(!cams.empty(), "至少打开了一台相机（硬触发 + LINE0）");
    if (cams.empty())
        return;

    ::Sleep(300);   // 打开后给 SDK 一点时间稳定

    // ---- 逐个输出位打一发，数各相机出了几帧 ----
    const int kIoMax = 4;   // 现场是 DOUT0~3
    for (int io = 0; io < kIoMax; ++io)
    {
        for (auto& c : cams)
            c->frames.store(0);

        board->setOutputBit(static_cast<unsigned short>(io), kOutputAction, 0);
        ::Sleep(30);   // 脉冲宽度
        board->setOutputBit(static_cast<unsigned short>(io), kOutputIdle, 0);

        ::Sleep(400);  // 等相机回调把帧交上来

        std::string hit;
        for (auto& c : cams)
        {
            const int n = c->frames.load();
            if (n > 0)
                hit += c->name + "(" + std::to_string(n) + "帧) ";
        }
        logf("  DOUT%d → %s\n", io, hit.empty() ? "**没有任何相机出帧**" : hit.c_str());
    }

    for (auto& c : cams)
        c->cam->stop();   // 析构时关闭设备

    info("★ 到此为止：没有使能、没有 jog、没有启动、没有动转盘");
}

int main(int argc, char** argv)
{
    // ⚠ 必须关掉 stdout 缓冲。默认缓冲时，进程一崩（比如 SDK 里访问违例），
    //   缓冲区里的 printf 全丢 —— 表现就是"日志里什么都没有，只有 SDK 自己那行"，
    //   于是完全看不出崩在哪一步。关掉之后崩前那句一定落盘。
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // 自己写一份 UTF-8 日志。
    // 为什么不靠 stdout 重定向：Windows 控制台/ PowerShell 会按**控制台代码页(GBK)**
    // 解码被重定向的字节流，中文全成乱码 —— 排查时白费劲。自己写文件就没这个问题。
    g_log = std::fopen("hw_probe.log", "wb");

    logf("imgui_yj 真机硬件探针\n");
    logf("⚠ 本程序只做\"打开 + 查询\"，不会让转盘动起来\n");

    // 默认只做"打开 + 查询"。要实测 DOUT->相机 对应关系时显式带上 --dout-map ——
    // 那个模式会**真的打输出位**（不使能/不 jog/不启动/不动转盘），不该是默认行为。
    bool doutMap = false;
    bool props   = false;
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--dout-map") == 0) doutMap = true;
        if (std::strcmp(argv[i], "--props")    == 0) props   = true;
    }

    // --props：只查相机属性，**不碰板卡**（不动转盘、不开卡）。
    //   用途见 probeProperties 上面的说明：把两家的合法取值问回来，别猜。
    if (props)
    {
        probeProperties();
        logf("\n================ PASS=%d FAIL=%d ================\n", g_pass, g_fail);
        return 0;
    }

    probeCameras();
    if (doutMap)
    {
        // --dout-map：做 DOUT→相机 对应关系实测，**不再跑一遍普通板卡探针** ——
        // 同一个进程里开两次卡是多余动作，而且第一次的对象析构时卡还开着。
        probeDoutToCamera();
    }
    else
    {
        probeBoard();
    }

    logf("\n================ PASS=%d FAIL=%d ================\n", g_pass, g_fail);
    return 0;   // 硬件不在不算失败 —— 这本来就是个探针
}
