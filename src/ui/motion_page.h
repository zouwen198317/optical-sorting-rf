#pragma once

#include <functional>
#include <memory>
#include <string>

#include "app/page.h"
#include "motion/motion_archive.h"
#include "motion/motion_board.h"
#include "motion/motion_facade.h"

namespace yj {

// 运控页（用户第 4/22 条）。
//
// 运控跑在**独立子进程**里（见 motion/motion_client.h 顶部的三条管道说明）。
// 宿主**没有窗口**（2026-09-12 用户要求删掉应急窗口）—— 全部操作都在这一页。
//
// ★ 这一页要覆盖现场档案 `motion_control_archive.csv` 里的**全部**参数
//   （用户：「上面有的，移植的基本都要有」）。分六块：
//     板卡信息（槽位数） / 轴参数（15 项） / IO 点号表（7 进 6 出）
//     安全开关（3 项）   / 拍照脉冲点表（20 槽位） / 实时状态与通信统计
//   格式与现场值见 docs/运控参数档案_motion_control_archive格式.md。
class MotionPage : public Page {
public:
    const char* title() const override { return "运控"; }
    const char* id() const override { return "motion"; }

    void draw() override;
    void onActivated() override;

    // ★★ 存盘前把草稿回写 Runtime。**这是本页参数能存住的关键一步。**
    //   2026-09-13 用户报「运控页任何参数都保存不了，打开软件又是默认了」——
    //   真因就是这一步原来只挂在三个「下发…」按钮里，点「保存参数」不经过。
    //   挂在 Page 的钩子上（而不是本页的保存按钮上）是为了让
    //   产品页「保存产品」那条路也一起覆盖。详见 page.h 与 pushDraftsToRuntime()。
    void onBeforeSaveConfig(int part) override;

    // ★ 让**宿主进程**也能用同一份界面。
    //
    // 用户要的是「满功能的运动控制独立窗口」，不是只有几个按钮的缩水版。
    // 所以同一套界面代码要能跑在两个地方：
    //   不绑 → 用主程序的 MotionClient（经 IPC 指挥宿主）
    //   绑上 → 用宿主自己的 BoardFacade（就在同一个进程里直达板卡）
    // 两边功能完全一致，不会出现"主程序有、应急窗口没有"的落差。
    void bindFacade(IMotionFacade* f) { facade_ = f; }   // 不接管所有权

    // 状态行往哪儿写。主程序里默认写 App 的状态条；
    // 宿主进程里没有 App，必须换成自己的（否则一点按钮就崩）。
    void setStatusSink(std::function<void(const std::string&)> s)
    {
        statusSink_ = std::move(s);
    }

private:
    // 取当前后端。没绑就懒建一个包着 Runtime 那个 client 的（主程序路径）。
    IMotionFacade& fac();
    // 报告状态：有 sink 用 sink，否则写 App 状态条。
    void say(const std::string& s);

    IMotionFacade*                 facade_ = nullptr;
    std::unique_ptr<IMotionFacade> ownedFacade_;
    std::function<void(const std::string&)> statusSink_;

    // ★★ 顶部工具条：`[应用]` `[保存参数]` + 右侧板卡/子进程状态灯。
    //
    //   为什么要有「应用」：用户 2026-09-13：「运控页那么多什么下发的按钮，
    //   直接在顶部弄一个应用就可以了」。原来页面上散着 7 个「下发…」按钮
    //   （槽位/触发配置/轴参数/IO 点号/安全项/全部点位…），改一处要记得点对应的那个，
    //   漏点就是"改了没生效"，而且**不报错**。
    void drawToolbar();

    // 「应用」按下去做的事：把页面上这一份草稿**一次性下发**给板卡。
    //   ⚠ 只下发，**不写配置文件** —— 落盘是「保存参数」的事（用户 2026-09-13 选定）。
    //   ⚠ 有几种参数**下发链路本来就没接通**（见实现里的说明），界面会如实报出来，
    //     不假装成功。
    void applyAllParams();

    // ★ 板卡开关（打开卡 / 关闭卡）+ 卡类型。**与 drawConnection 是两回事**：
    //   drawBoardCard 管板卡本身，drawConnection 管子进程 IPC。
    void drawBoardCard();
    void drawConnection();
    void drawControl();
    // 清零行（清计数 / 清编码器 / 关闭分选）—— 紧跟在「实时状态」下面，
    // 见 .cpp 里的说明（用户 2026-09-14 要求搬到这里）。
    void drawZeroRow();
    void drawBoardInfo();
    void drawAxisParams();
    void drawIoMap();
    void drawSafety();
    void drawCameraPoints();
    // 外部输出位：打一发脉冲 —— 相机的硬触发线接的就是它（现场 DOUT0~3）。
    // 参数口径照母工程 w_baobiao::trigger_external_gpio_signal。
    void drawExternalOutput();

    // ★★ 输出 / 输入测试（用户 2026-09-13 第 5 条）：
    //   左半 = 16 路输出打勾（勾上就一直输出，不是打一发）；
    //   右半 = 16 路输入状态灯（**自动刷新**，不需要按钮）。
    //   照母工程 `groupBox_set_sg_out` / `groupBox_get_sg_in`
    //   （a_move_car.cpp:1775-1782 建复选框、:1850-1870 刷输入灯）。
    void drawOutputTest();
    void drawLive();
    void drawDebug();

    // 草稿在第一次进页面时拉一次，之后由用户编辑；点各自的「下发…」才下发给板卡 ——
    // 不这么做的话，拖动滑条会把子进程刷爆，而且用户改到一半会被状态回包覆盖。
    //
    // ★★ 拉的来源是 **Runtime（产品 xml 里存的配置）**，**不是板卡** ——
    //   方向单行道：**界面 → Runtime → 板卡**。板卡是执行端，不是参数的来源。
    //   要看板卡当前值，走各处的「读回」按钮（那是用户主动点的另一条路）。
    //   （原名 syncDraftsFromBoard，2026-09-13 正名 —— 叫 Board 会误导人。）
    void syncDraftsFromConfig();

    // ★★ 「保存参数」之前把**页面草稿回写 Runtime**。
    //
    //   没有这一步就会出现「屏幕上改了、存下去是旧值」——
    //   因为 ConfigStore 存的是 Runtime 里的配置，它看不见页内草稿。
    //   2026-09-13 用户报的正是这个（见 page.h 里 onBeforeSaveConfig 的说明）。
    //
    //   为什么是"存盘前统一回写"而不是"每个控件改即写"：
    //   本页有一批控件只在「下发…」时才该动 Runtime（下发要连板卡），
    //   而"回写配置"和"下发给板卡"是两件事 —— 前者改即写、后者要点按钮。
    //   放在这里一次性做，将来加字段也不会漏。
    //   ⚠ 新加草稿字段时**必须在这里补一行**，否则又是"改了存不住"。
    void pushDraftsToRuntime();

    // ---- 草稿 ----
    bool draftsInited_ = false;
    AxisParams   axisDraft_;
    IoMap        ioDraft_;
    MotionSafety safetyDraft_;
    int          boardSlotsDraft_ = kMaxCameraSlots;
    CameraPoint  pointDraft_[kMaxCameraSlots];
    bool         pointsInited_ = false;
    int          hoveredPositionSlot_ = -1;

    // ★ 「开机自动打开卡」的状态**存在 Runtime 的 autoInitOnStart**（与主页共用），
    //   这里不再另存一份 —— 两份状态迟早会不一致。
    //   只留"本次连接是否已自动上过使能"，避免重复下发。
    bool   autoEnabledDone_  = false;

    // 外部输出位草稿（母工程是"IO 号输入框 + 一个按钮"）
    int doutIo_     = 0;    // 输出位号（现场 DOUT0~3）
    int doutHoldMs_ = 10;   // 保持毫秒；脉冲宽度就是它

    // ★ 「输出测试」那 16 个复选框的当前状态。
    //
    //   ⚠ **故意不持久化**，理由两条：
    //     ① 它是**手动测试**用的瞬态输出，不是生产配置 —— 存进产品 xml 会在
    //        换产品/重开时自动把某些输出位置成"动作"，那是会动硬件的。
    //     ② 板卡自己会在**关卡**时把全部输出位放开
    //        （`McfMotionBoard::close()` 复位 32 位，照母工程
    //         `force_all_output_bits_open()`），所以板卡侧本来就不保留这个状态。
    //   代价：本页离开再回来，勾选框会回到"全不勾"，而板卡上可能还停着某个位。
    //   所以下面配了一个「全部放开」按钮 —— 那是唯一能保证两侧一致的动作。
    bool outBit_[kOutputIoTestCount] = {};

    // ★ 「不连续物料 / 多感应」过滤脉冲 —— 母工程 checkBox_lianx + lineEdit_wuliao_bulianxwuliao
    //   → MCF_Sorting_Set_Piece_Keep_Net(zhi)（a_move_car.cpp:1371-1379 / 2288-2296）。
    //   弹簧这类一颗料被光纤连续感应多次的，按这个长度并成一颗，否则一颗会被数成好几颗。
    //   ⚠ 目前**未持久化**（与 MotionSafety 同一类缺口），关软件回默认 —— 界面上说明了。
    bool pieceKeepOn_  = false;
    int  pieceKeepLen_ = 0;

    // 延时停机秒数草稿（默认 15）。按「停止」后先等在途料走完再关筛选。
    int stopDelayDraft_ = 15;

    // ★★ 2026-09-21 吹气模式 A/B（手册 §3.6）：
    //   0 = A 我们综合所有相机结果后发吹气指令（现场口径）；1 = B 板卡自动综合后吹气。
    //   ⚠ 只在「开始」那一刻随 `Sorting_Start(Mode)` 生效 —— 运行中改下次开始才管用。
    int    blowModeDraft_        = 0;
    // 相机结果延时计数（手册 §3.4）：触发拍照后延时多少毫秒**件号 +1**。
    //   必须大于"触发→软件出结果"的时间，否则结果会挂到隔壁颗料上。
    double camResultDelayMsDraft_ = 100.0;

    // 板卡三项（母工程 lineEdit_xiangjishu / xiangjishu_paizhao / chuiqishui）
    int triggerCamsDraft_ = 8;    // 触发相机数（默认 8）
    int blowPortsDraft_   = 2;    // 触发吹料位 / 出料口数（默认 2）

    // ★ 卡型号草稿（母工程 lineEdit_banka_leixing，现场 2）。
    //   **随「打开卡」下发**，不是即时生效 —— 型号是 Open 的入参，
    //   已经开着的卡改这个值不会有效果（要关了再开）。
    int stationTypeDraft_ = 2;
    // 「关闭卡」的确认框（关卡会复位全部输出位、轴也管不了了，值得一问）
    bool wantCloseBoard_  = false;

    // ---- 从档案读取 ----
    MotionArchive archive_;
    // ⚠ `archiveLoaded_` 已删除：它**从来没有被赋过 true**，
    //   唯一读它的地方是个被 `BeginDisabled(!archiveLoaded_)` 包起来、
    //   因而**永久按不动**的按钮（档案读取入口早已按用户要求删掉）。
    //   留着只会让人以为"我漏做了一步所以点不动"。
    std::string   archivePath_;

    std::string lastReply_;
    std::string lastArchiveMsg_;
};

} // namespace yj
