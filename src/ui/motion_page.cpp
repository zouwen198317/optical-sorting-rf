#include <cfloat>
#include <cmath>

#include "ui/motion_page.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "app/app.h"
#include "app/file_dialog.h"
#include "app/theme.h"
#include "core/runtime.h"
#include "core/alarm.h"    // g_alarms（清报警按钮）
#include "ui/ui_common.h"

namespace yj {

namespace {

// ============ 拍照脉冲表那几个下拉的取值（照抄母工程 tableWidget）============
//
// 母工程那张表的第 2/3/4 行是三个 QComboBox，见 a_move_car.cpp:609-644。
// **存进表里的就是 combo 的 index**（`qstr_dev_unit_infor[...].yundong_fangxia` 等
// 直接取 currentIndex），所以新版也把 index 直接存进 CameraPoint 的对应字段 ——
// 这样与母工程、与已有配置文件都对得上，不需要换算。

// 运动方向（a_move_car.cpp:611-612）
inline const char* const kMotionDirNames[] = { "正方向", "逆方向" };
inline constexpr int kMotionDirCount = 2;

// 输出动作（a_move_car.cpp:633-663，共 30 项）
// ⚠ 下发时要 **+1**（母工程 a_move_car.cpp:1456 `x.shuchu_dongzuo + 1`）——
//   那个变换在真板卡实现里做，这里存的仍是表里的原始 index。
// ⚠ 7、8 两项母工程原文就是"保留"，照抄，别自作主张改名。
inline const char* const kActionModeNames[] = {
    "1:IO断路输出",   "2:IO开漏输出电平", "3:取反IO",        "4:不用",
    "5:输出500us低脉冲", "6:输出1ms脉冲",  "7:保留",          "8:保留",
    "9:输出2ms脉冲",   "10:输出3ms脉冲",  "11:输出4ms脉冲",  "12:输出5ms脉冲",
    "13:输出6ms脉冲",  "14:输出7ms脉冲",  "15:输出8ms脉冲",  "16:输出9ms脉冲",
    "17:输出10ms脉冲", "18:输出20ms脉冲", "19:输出30ms脉冲", "20:输出40ms脉冲",
    "21:输出50ms脉冲", "22:输出60ms脉冲", "23:输出70ms脉冲", "24:输出80ms脉冲",
    "25:输出90ms脉冲", "26:输出100ms脉冲","27:输出200ms脉冲","28:输出300ms脉冲",
    "29:输出400ms脉冲","30:输出500ms脉冲",
};
inline constexpr int kActionModeCount = 30;

// 输出位号：DO0..DO22（kOutputIoCount 个）+「无」。
// 母工程是运行时 addItem（a_move_car.cpp:618-626），这里一次建好。
// 「无」的 index == kOutputIoCount，与母工程一致。
inline const std::vector<std::string>& outputIoItems()
{
    static const std::vector<std::string> items = [] {
        std::vector<std::string> v;
        v.reserve(static_cast<size_t>(kOutputIoCount) + 1);
        for (int k = 0; k < kOutputIoCount; ++k)
            v.push_back("DO" + std::to_string(k));
        v.push_back("无");
        return v;
    }();
    return items;
}

// 画一格「字符串表」下拉，值**直接就是 index**（与母工程 combo 的 currentIndex 同一口径）。
// 越界（老配置/脏数据）时退回第 0 项，不要显示成空白 —— 空白会让人以为"这项坏了"。
inline void slotComboPtr(const char* id, unsigned short* dst,
                         const char* const* items, int count, int fallback = 0)
{
    int v = static_cast<int>(*dst);
    if (v < 0 || v >= count)
        v = (fallback < 0 || fallback >= count) ? 0 : fallback;
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::Combo(id, &v, items, count))
        *dst = static_cast<unsigned short>(v);
}

// 输出位号那一格（项目是运行时生成的 vector<string>，得用 getter 版 Combo）
inline const char* outputIoGetter(void* data, int idx)
{
    const std::vector<std::string>* v = static_cast<const std::vector<std::string>*>(data);
    if (idx < 0 || idx >= static_cast<int>(v->size()))
        return "";
    return (*v)[static_cast<size_t>(idx)].c_str();
}

inline void slotComboOutputIo(const char* id, unsigned short* dst)
{
    const std::vector<std::string>& items = outputIoItems();
    const int count = static_cast<int>(items.size());
    int v = static_cast<int>(*dst);
    // 越界当「无」——「无」是最后一项（index == kOutputIoCount），比退回 DO0 更安全：
    // DO0 是个**真会动的输出位**，脏数据不该让它去动一个真实的位。
    if (v < 0 || v >= count)
        v = kOutputIoCount;
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::Combo(id, &v, outputIoGetter, const_cast<void*>(static_cast<const void*>(&items)), count))
        *dst = static_cast<unsigned short>(v);
}

// 槽位标签。划分以现场档案为准（device 段 0..19）：
//   0..7 = 相机位 / 8 = OK / 9 = NG / 10..19 = 吹料口3..12
const char* slotLabel(int i, char* buf, size_t n)
{
    if (i < kArchiveCameraSlots)
        std::snprintf(buf, n, "相机 %d", i + 1);
    else if (i == kArchiveBlowSlotOk)
        std::snprintf(buf, n, "OK (吹料口1)");
    else if (i == kArchiveBlowSlotNg)
        std::snprintf(buf, n, "NG (吹料口2)");
    else
        std::snprintf(buf, n, "吹料口 %d", i - kArchiveBlowSlotOk + 1);
    return buf;
}

// 一行参数：标签 + 输入框 + 单位提示。字段多，统一一下排版省得东一块西一块。
void paramRow(const char* label, double* v, double step, double fast, const char* fmt)
{
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::TextUnformatted(label);
    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(140);
    // ★ 直接输入、无加减号、边打边生效 —— 见 ui::inputDouble 的说明。
    //   `step`/`fast` 两个参数留着只是为了不动调用点，值本身不再使用。
    (void)step; (void)fast;
    ui::inputDouble((std::string("##") + label).c_str(), v, fmt, 140.0f);
}

void paramRowI(const char* label, int* v)
{
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::TextUnformatted(label);
    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(140);
    ui::inputInt((std::string("##") + label).c_str(), v, 140.0f);
}

void paramRowL(const char* label, long* v)
{
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::TextUnformatted(label);
    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(160);
    ui::inputLong((std::string("##") + label).c_str(), v, 160.0f);
}

} // namespace

IMotionFacade& MotionPage::fac()
{
    if (facade_)
        return *facade_;
    if (!ownedFacade_)
        ownedFacade_ = std::unique_ptr<IMotionFacade>(
            makeClientFacade(Runtime::get().motion()));
    return *ownedFacade_;
}

void MotionPage::say(const std::string& msg)
{
    // ⚠ 这里**不能**再走 say() —— 会无限递归。
    if (statusSink_)
        statusSink_(msg);
    else if (App::instance())
        App::instance()->setStatus(msg);
}

void MotionPage::onActivated()
{
    draftsInited_ = false;
    pointsInited_ = false;
    hoveredPositionSlot_ = -1;
}

// ★★ 进页面时，草稿一律从 **Runtime（= 产品 xml 里存的那份配置）** 拉。
//
//   方向是 **界面 → Runtime → 板卡**，单行道：
//     参数由操作员在界面上定，存进配置，运行时再下发给板卡执行。
//   板卡是**执行端**，不是参数的来源 —— 所以进页面**不能**拿板卡的值当草稿。
//
//   2026-09-13 用户纠正的就是这条：「轴参数怎么可以从板卡读，要运控轴、速度、
//   加速度等等，肯定是要从界面读取然后运行吧」。
//
//   原来 axisDraft_ / pointDraft_ 是 `= st.xxx`（板卡），只有 ioDraft_ 走 Runtime。
//   后果：开机还没点「初始化」时板卡侧还是主机默认值，
//   于是**页面上显示的是默认值**（看着像"配置没读进来"），
//   而修复后「保存参数」= 存屏幕上那份 → **一保存就把好配置覆盖成默认**。
//   IO 点号当年就是照这个理由写的（见下面那条注释），轴与点位照同一口径统一。
//
//   ⚠ 「读回」按钮不受影响 —— 那是用户**主动**要看板卡当前值时走的另一条路
//     （各按钮里直接 `= s.xxx`），与"进页面的初始值"是两件事。
void MotionPage::syncDraftsFromConfig()
{
    const BoardStatus st = fac().status();
    Runtime& rt = Runtime::get();

    axisDraft_       = rt.motionAxis();
    // ★ 运控 IO 点号用 **Runtime 里那份（来自 ini）**，**不要**在这覆盖成 st.io：
    //   真板卡上 IO 点号不是板卡的属性（母工程也是本地用的），
    //   st.io 在没下发过时是默认值 —— 拿它覆盖会把 ini 里存的用户设置冲掉。
    //   要看板卡当前值时走「读回」按钮（那是用户主动点的）。
    ioDraft_         = rt.motionIo();
    // ★ 安全项：**2026-09-14 起从 Runtime 拉**（原来拿板卡当前值 —— 因为那时
    //   MotionSafety 还不是 Runtime 成员、没得可读，是个已记在案的缺口）。
    //   现在它进了 Runtime 也存进了 xml，口径与上面其它参数一致：
    //   进页面的初始值一律来自**配置**，板卡只是执行端。
    safetyDraft_     = rt.motionSafety();
    // 不连续物料过滤脉冲（原来只在页面草稿里，存不住）—— 现在从 Runtime 拉
    pieceKeepOn_     = rt.motionPieceKeepOn();
    pieceKeepLen_    = static_cast<int>(rt.motionPieceKeepLen());
    stopDelayDraft_  = rt.motionStopDelaySec();
    blowModeDraft_       = rt.motionBlowMode();
    camResultDelayMsDraft_ = rt.motionCamResultDelayMs();
    boardSlotsDraft_ = rt.motionBoardSlots();
    triggerCamsDraft_= rt.motionTriggerCameras();
    blowPortsDraft_  = rt.motionBlowPorts();
    stationTypeDraft_= rt.motionStationType();

    const CameraPoint* pts = rt.motionPoints();
    for (int i = 0; i < kMaxCameraSlots; ++i)
        pointDraft_[i] = pts[i];

    draftsInited_ = true;
    pointsInited_ = true;
}

// ★★ 存盘前回写草稿（App::savePageConfig 调的）。
//   只管运控那一份 —— 相机/算法两份由各自的页面自己负责（它们的控件直接绑 Runtime，
//   本来就没有草稿这一层）。
void MotionPage::onBeforeSaveConfig(int part)
{
    if ((part & Runtime::CfgMotion) == 0)
        return;
    pushDraftsToRuntime();
}

// ★★ 把页面上这一份草稿回写 Runtime —— 存盘之前调一次。
//   见 motion_page.h 里的说明：不加这一步，xml 里存的是 Runtime 的旧值。
void MotionPage::pushDraftsToRuntime()
{
    Runtime& rt = Runtime::get();
    rt.setMotionAxis(axisDraft_);
    rt.setMotionIo(ioDraft_);
    rt.setMotionPoints(pointDraft_);
    rt.setMotionStopDelaySec(stopDelayDraft_);
    // ★★ 2026-09-21 吹气模式 A/B + 相机结果延时计数（回写 Runtime 才存得住、开跑前才发得出去）
    rt.setMotionBlowMode(blowModeDraft_);
    rt.setMotionCamResultDelayMs(camResultDelayMsDraft_);
    rt.setMotionBoardSlots(boardSlotsDraft_);
    rt.setMotionTriggerCameras(triggerCamsDraft_);
    rt.setMotionBlowPorts(blowPortsDraft_);
    rt.setMotionStationType(stationTypeDraft_);
    // ★ 安全与监控三条（2026-09-14 接上）—— 回写 Runtime 才存得住、才发得出去。
    rt.setMotionSafety(safetyDraft_);
    // 不连续物料过滤脉冲也要落盘，否则重开就回默认（原来就是这个毛病）
    rt.setMotionPieceKeepOn(pieceKeepOn_);
    rt.setMotionPieceKeepLen(pieceKeepLen_);
}

void MotionPage::draw()
{
    // ★★ 版式（2026-09-13 重做，用户第 6 条：「布局很乱，空间很浪费，
    //     实时显示的和参数信息都混一起」）。
    //
    //   原则：**从上往下 = 从"看"到"改"再到"接"**
    //     ① 工具条        —— 两个动作 + 两盏状态灯，永远在最上面
    //     ② 实时状态      —— **只读**的板卡遥测，大号数码管。提到最前，一眼看到机器在干什么
    //     ③ 板卡 / 轴参数 —— 参数（可改）
    //     ④ 控制          —— 动作按钮
    //     ⑤ 拍照脉冲表    —— 关键表，占满整行
    //     ⑥ IO 点号 / 板卡信息 + 外部输出
    //     ⑦ 安全 / 通信统计
    //     ⑧ 子进程 IPC    —— **最底部**（用户第 1 条：「连子进程/断子进程/ping/重连放到最底部」）
    //
    //   ⅰ 只读的实时值**统一收在 ②**，不再和参数交替出现；
    //   ⅱ 两栏宽度一律走 `ui::halfWidth()`（原来同一页里三种算法，两栏对不齐）；
    //   ⅲ 版式是**固定**的，不随内容跳（用户已选定"固定网格分区"）。
    //
    // ★ 存盘前的草稿回写挂在 onBeforeSaveConfig() 里，**不在这里** ——
    //   因为保存入口有两个（本页「保存参数」+ 产品页「保存产品」），
    //   挂在 App 那条公共路上才能一次覆盖、将来也漏不掉。
    IMotionFacade& mc = fac();
    (void)mc;

    if (!draftsInited_)
        syncDraftsFromConfig();

    ui::pageTitle("运控");

    // ① 工具条
    drawToolbar();

    // ② 实时状态（大号数码管）—— 只读，用户第 3 条要求"在最顶部、要大一点"
    ImGui::Dummy(ImVec2(0, 8));
    drawLive();

    // ③ 板卡（打开/关闭 + 板卡信息） | 轴参数
    //
    //   ★ 2026-09-13 本地截图复看时改的：原来「板卡（打开/关闭）」单占左栏，
    //     而它只有三行内容、右边「轴参数」有二十来行 —— 左栏底下空一大片。
    //     把「板卡信息」（槽位/触发相机数/触发吹料位）并进来，两栏高度就配平了，
    //     而且这三项本来就跟板卡是一回事，并过来也更顺。
    //   左栏 = **要按的**（板卡开关 + 板卡信息 + 控制按钮）
    //   右栏 = **要设的**（轴参数 + 物料参数）
    //   这样两栏高度接近，语义也分得开。
    // ②b 清零 / 编码器 —— **紧跟在「实时状态」下面**。
    //   用户 2026-09-14：「把运控页的清 0 和清编码器按钮，放到实时状态框下面的位置，
    //   不然都不好看」。
    //   ★ 放这儿是对的：它们是**针对上面那几个数字**的动作（清的就是那块屏上的读数），
    //     原来压在"控制"那一节里，跟使能/启动/急停挤在一起，既看不出跟谁有关，
    //     又把动作区撑得很长。
    ImGui::Dummy(ImVec2(0, 6));
    drawZeroRow();

    // ③ 控制（**提到板卡前面**） | 轴参数
    //
    //   用户 2026-09-14：「启动和停止，应该也要往上移动」「打开和关闭卡模块往下移，
    //   这个不经常用」。
    //   原来是 板卡开关 → 板卡信息 → 控制 挤在同一张卡里 —— 天天按的启动/停止
    //   被压在"打开卡"底下，而不常动的板卡开关反倒占了最显眼的位置。
    ImGui::Dummy(ImVec2(0, 8));
    ui::beginCard("##mt_ctrl", ImVec2(ui::halfWidth(), 0));
    drawControl();          // ④ 控制（使能/启动/停止/急停/清报警/点动）
    ui::endCard();

    ImGui::SameLine();
    ui::beginCard("##mt_axis", ImVec2(0, 0));
    drawAxisParams();
    ui::endCard();

    // ⑤ 拍照脉冲表（**关键表**，单独占满一行）
    ImGui::Dummy(ImVec2(0, 8));
    drawCameraPoints();

    // ⑤b 板卡（打开/关闭 + 板卡信息）—— **往下挪**（用户 2026-09-14：
    //   「打开和关闭卡模块往下移，这个不经常用」）。
    //   它是一次性的开机准备动作，不是产线运行中要碰的东西，
    //   放在启动/停止和拍照脉冲表之后才合手。
    ImGui::Dummy(ImVec2(0, 8));
    ui::beginCard("##mt_board", ImVec2(ui::halfWidth(), 0));
    drawBoardCard();
    ImGui::Dummy(ImVec2(0, 6));
    ImGui::Separator();
    drawBoardInfo();
    ui::endCard();

    // （IO 点号已并进「控制」卡片 —— 见 drawControl 末尾的说明，这里不再单独占位。）
    ImGui::SameLine();
    ui::beginCard("##mt_safety", ImVec2(0, 0));
    drawSafety();
    ui::endCard();

    // ⑥ 外部输出位 | 调试 / 通信统计
    ImGui::Dummy(ImVec2(0, 8));
    ui::beginCard("##mt_extout", ImVec2(ui::halfWidth(), 0));
    drawExternalOutput();
    ui::endCard();

    ImGui::SameLine();
    ui::beginCard("##mt_debug", ImVec2(0, 0));
    drawDebug();
    ui::endCard();

    // ⑧ 输出 / 输入测试 —— 用户说"可以放到最后"，所以挨着底部
    ImGui::Dummy(ImVec2(0, 6));
    drawOutputTest();

    // ⑨ 运控子进程（IPC）—— **最底部**（用户第 1 条）
    ImGui::Dummy(ImVec2(0, 6));
    drawConnection();
}
// ============ 大号数码管指标卡（运控页顶部"实时状态"专用）============
//
// 用户 2026-09-13：「实时状态，你应该在最顶部，要大一点，字体类似数字 LCD 那种形态」。
//
// ⚠ **数字用 `fontLcd_`（DSEG7 数码管），标签仍用普通中文字体** ——
//   DSEG7 只有数字和拉丁字母，**没有汉字**，拿它写中文会全是空白。
// ⚠ ImGui 1.92 的字体是**按需光栅化**的，所以同一个字体可以按不同字号推
//   （`PushFont(f, 34.0f)`），不需要为"小一号"再加载一次。
void lcdTile(const char* label, const std::string& value, ImVec4 color,
             ImFont* lcdFont, float lcdSize, float width)
{
    // ★ 高度**按内容自适应**（AutoResizeY），宽度由调用方给 ——
    //   ⚠ 这里踩过一次：原来高度写死（大格 88 / 小格 52），而格子里是
    //     "标签行(≈22px) + 数码管数字(60/26px) + 子窗口内边距(上下各 10px)"，
    //     大格要 ≈102px、小格要 ≈68px —— **装不下就把数字裁掉了**，
    //     用户 2026-09-13 报的「编码器值不全」就是这个。
    //   写死高度还有个更坏的地方：换了字体或改了字号，裁剪会**静默**发生，看不出来。
    ImGui::BeginChild(label, ImVec2(width, 0),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);

    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextUnformatted(label);
    ImGui::PopStyleColor();

    ImGui::PushStyleColor(ImGuiCol_Text, color);
    if (lcdFont != nullptr)
        ImGui::PushFont(lcdFont, lcdSize);
    ImGui::TextUnformatted(value.c_str());
    if (lcdFont != nullptr)
        ImGui::PopFont();
    ImGui::PopStyleColor();

    ImGui::EndChild();
}

// 数码管的颜色：亮绿 = 正常读数（暗底亮字，就是 LCD 的意思）。
inline ImVec4 lcdGreen() { return ImVec4(0.42f, 0.94f, 0.58f, 1.0f); }
inline ImVec4 lcdDim()   { return ImVec4(0.52f, 0.58f, 0.64f, 1.0f); }

// ============================ 顶部工具条 ============================
// 用户 2026-09-13：
//   「运控页那么多什么下发的按钮，直接在顶部弄一个应用就可以了」
//   「连子进程 / 断子进程 / ping / 重连这些放到最底部」
//
// 所以这一条只留**两个动作**：
//   [应用]     —— 把页面上全部参数一次性下发给板卡（**不写配置文件**）
//   [保存参数] —— 只写 products/<产品>/motion.xml（**不下发板卡**）
// 两件事分开是用户 2026-09-13 明确选的：「应用 = 下发到板卡，保存参数另留」。
void MotionPage::drawToolbar()
{
    IMotionFacade& mc  = fac();
    const BoardStatus st = mc.status();
    App* app = App::instance();

    const float avail = ImGui::GetContentRegionAvail().x;

    // ---- [应用] ----
    // 蓝色（与绿色的「保存参数」区分开：一个连板卡、一个写文件）
    ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.16f, 0.45f, 0.72f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.56f, 0.86f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.13f, 0.38f, 0.62f, 1.0f));
    if (ImGui::Button("应 用", ImVec2(120, 38)))
        applyAllParams();
    ImGui::PopStyleColor(3);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(
            "把这一页的全部参数**一次性下发**给板卡：\n"
            "  IO 点号 / 轴参数 / 拍照脉冲点 / 板卡槽位 /\n"
            "  触发相机数 / 触发吹料位 / 延时停机\n\n"
            "✅ **同时保存到产品配置**（用户 2026-09-15：「保存应用，都保存一次」）——\n"
            "   所以点「应用」就够了，不必再点「保存参数」。\n"
            "⚠ 卡类型不在这里下发：它是开卡的入参，**必须关了卡重开**才生效。");

    // ---- [保存参数] ----
    // 宿主进程里没有 App（同一份界面也跑在运控宿主里），那就只画「应用」
    if (app != nullptr)
    {
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button,        theme::okColor());
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.28f, 0.80f, 0.50f, 1.0f));
        if (ImGui::Button("保存参数", ImVec2(120, 38)))
            app->savePageConfigAndReport(Runtime::CfgMotion, "运控参数");
        ImGui::PopStyleColor(2);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("只写产品目录下的 motion.xml（**不下发板卡**）。\n"
                              "要下发给板卡请点左边的「应用」。");
    }

    // ---- 右侧两盏状态灯 ----
    // 放在工具条上是为了"这两个东西到底通没通"永远可见 ——
    // 它们决定了下面所有按钮按下去有没有用。
    {
        const float w = 330.0f;
        if (avail > w + 280.0f)
            ImGui::SameLine(avail - w);

        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(st.opened ? theme::okColor() : theme::warnColor(),
                           st.opened ? "板卡 ● 已开" : "板卡 ○ 未开");
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        const bool conn = mc.connected();
        ImGui::TextColored(conn ? theme::okColor() : theme::warnColor(),
                           conn ? "子进程 ● 已连" : "子进程 ○ 未连");
    }
}

// ============================ 「应用」============================
// 一次把页面上全部参数下发给板卡。
//
// ⚠ 这里要**如实**：有些参数的板卡链路本来就没接通（不是这次改坏的），
//   报"全部成功"等于骗人。所以逐项收集成败，最后把没接通的那几项明说出来。
//   已核实的（`motion_board_mcf.cpp`）：
//     · setAxisParams  —— **只存不发**（速度/加速度在 MCF_JOG_Net 里给、
//                          停机曲线在 MCF_Set_Axis_Stop_Profile_Net 里给，
//                          所以这里"收到即成功"，真正的下发在「启动」和停机那一刻）
//     · setSafety      —— **2026-09-14 已接**：三条安全看护由宿主实现
//                          （`motion_host.cpp` 的 applyLinkTimeoutGuard /
//                            serviceIdleWarning / serviceNoMaterial），
//                          这里发下去是真的生效，不再是空命令。
void MotionPage::applyAllParams()
{
    // ★ 先回写 Runtime：保证"下发的"和"屏幕上显示的"、"保存参数写盘的"是**同一份**。
    //   少了这一句，改完直接点「应用」会下发旧值（与 2026-09-13 那个
    //   "保存存不住"是同一个病根，见 pushDraftsToRuntime 的说明）。
    pushDraftsToRuntime();

    IMotionFacade& mc = fac();

    int ok = 0, fail = 0;
    auto tally = [&](bool r) { if (r) ++ok; else ++fail; };

    tally(mc.setIoMap(ioDraft_));
    // 轴参数：真板卡实现里是"收下等启动时再用"，返回 true 不代表已经打进板卡
    tally(mc.setAxisParams(axisDraft_));
    tally(mc.setBoardCameraSlots(boardSlotsDraft_));
    tally(mc.setCameraBlowConfig(static_cast<unsigned short>(triggerCamsDraft_),
                                 static_cast<unsigned short>(blowPortsDraft_)));
    tally(mc.setStopDelaySec(stopDelayDraft_));
    // ★★ 安全与监控三条（2026-09-14 接上）—— 原来这一项**根本没进「应用」**，
    //   因为它在板卡侧是 kNotImplemented。现在三条由**宿主**实现
    //   （不操作报警=纯计时 / 断链就停=下发两条板卡配置 / 无物料停机=复用输入轮询），
    //   这个命令已经能真正生效了。
    tally(mc.setSafety(safetyDraft_));

    // 拍照脉冲点：20 个槽位逐个下发（与原来「下发全部点位」同一个口径：
    // 不管 enabled 与否都发，未启用的槽位由板卡自己忽略）。
    for (int i = 0; i < kMaxCameraSlots; ++i)
        tally(mc.setCameraPoint(static_cast<unsigned short>(i + 1), pointDraft_[i]));

    // 不连续物料过滤脉冲：**勾了才发**（与母工程一致 —— 它只在 checkBox_lianx 勾选时发）
    if (pieceKeepOn_)
        tally(mc.setPieceKeepLength(static_cast<unsigned long>(pieceKeepLen_)));

    // 安全项：链路没接通，**明说**，不算进失败数里避免把别的项也带成"失败"
    const bool safetyWired = false;

    // ★★★ 「应用」**也落盘**（用户 2026-09-15）：
    //    「这个表格，**保存应用，都保存一次**，不管有没有启用」
    //
    //    原来这里的口径是 09-13 定的「应用 = 只下发到板卡，落盘另点「保存参数」」。
    //    可现场就是这么丢数据的：**改完点「应用」以为存住了，重开又是旧的** ——
    //    两个按钮长得都像"确认"，凭什么一个存一个不存？
    //    → 现在**两个都落盘**：多写一次盘的成本可以忽略，省掉的是整类误会。
    const bool saved = (App::instance() != nullptr)
                           ? App::instance()->savePageConfigAndReport(Runtime::CfgMotion, "运控")
                           : false;

    std::string msg = "已应用：" + std::to_string(ok) + " 项下发成功";
    if (fail > 0)
        msg += "，" + std::to_string(fail) + " 项失败（看下面「最近错误」）";
    msg += "　｜　⚠ 轴参数的真下发在「启动」那一瞬（速度/加速度走 JOG），"
           "停机曲线在停机时给 —— 这里只是收下";
    if (!safetyWired)
        msg += "；安全项还没接板卡（改了无效）";
    msg += saved ? "　｜　✅ 已同时保存到产品配置"
                 : "　｜　★ 配置没保存成功（见 ui_perf.log）";
    say(msg);
}

// ============================ 板卡开关 ============================
// ★★ 这一节与下面「运控子进程（IPC）」**完全是两回事**，用户 2026-09-12 专门问过：
//     「**打开卡 / 关闭卡**这两个按钮怎么没有？你这个**连接和断开连接**是什么意思？」
//        这一节  → **板卡本身**（母工程 on_ps_open_car_clicked:2160 / on_ps_close_car_clicked:3086）
//        下面那节 → 主程序与运控宿主进程之间的 **IPC 连接**
//     原来界面上只有后者，而且就叫「连接/断开连接」，被当成开关板卡太正常了。
//
// 为什么这一节必须能报错：开卡是所有动作的前提，而**卡型号填错时 Open 会直接失败**。
//   宿主那边原来把 Open 的返回值丢掉了、无论成败都回"ok + opened 事件"，
//   于是"型号填错"和"开卡成功"在界面上长得一模一样。现在这条链是同步的、带原因的。
void MotionPage::drawBoardCard()
{
    IMotionFacade& mc = fac();
    // 用 lastStatus（随状态推送刷新）而不是现查：界面线程上不能做会阻塞的板卡调用。
    const BoardStatus st  = mc.status();
    const bool        conn = mc.connected();

    // 标题刻意叫「板卡（打开/关闭）」而不是「板卡」—— 下面还有一节「板卡信息」（槽位/触发相机数），
    // 两节都叫"板卡"的话，用户找"打开卡在哪"又要多点一次。
    ui::section("板卡（打开 / 关闭）");

    // ---- 状态 ----
    ImGui::PushStyleColor(ImGuiCol_Text, st.opened ? theme::okColor() : theme::warnColor());
    if (st.opened)
        // 类型/站号取的是**板卡回读值**（SDK 在 Open 时回填），不是上面那个输入框的值 ——
        // 输入框是"我要开哪种卡"，这里是"板卡说自己是什么卡"。
        ImGui::Text("● 板卡已打开（类型 %u · 站号 %u）",
                    static_cast<unsigned>(st.stationType),
                    static_cast<unsigned>(st.stationNumber));
    else
        ImGui::TextUnformatted("○ 板卡未打开");
    ImGui::PopStyleColor();

    ImGui::SameLine();
    ImGui::Dummy(ImVec2(16, 0));
    ImGui::SameLine();

    // ---- 打开卡 ----
    // 已经开着就按不动：对着已开的卡重复 Open，返回值在 SDK 里没有明确语义
    //（母工程也是"开了就直接 return"，a_move_car.cpp:2162）。
    ImGui::BeginDisabled(st.opened || !conn);
    ImGui::PushStyleColor(ImGuiCol_Button, theme::okColor());
    if (ImGui::Button("打 开 卡", ImVec2(140, 34)))
    {
        std::string err;
        const bool ok = mc.openBoard(static_cast<unsigned short>(stationTypeDraft_), 0, err);
        say(ok ? "板卡已打开" : ("打开板卡失败：" + err));
    }
    ImGui::PopStyleColor();
    ImGui::EndDisabled();
    // ⚠ 必须带 AllowWhenDisabled：按钮在"已经开着"时是禁用的，
    //   而 IsItemHovered() 对禁用项**默认返回 false** —— 结果恰恰是
    //   "最需要知道为什么按不动"的时候看不到提示。
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("母工程 on_ps_open_car_clicked：先开 IO 触发功能，再 MCF_Open_Net(卡数量, 站号, 卡型号)。\n"
                          "卡型号取自右边那个输入框（现场是 2）。\n"
                          "★ 与下面的「连子进程」无关 —— 那个连的是运控「子进程」，这个是开「板卡」。");

    ImGui::SameLine();

    // ---- 关闭卡 ----
    // 关卡会**复位全部输出位**（母工程 force_all_output_bits_open），
    // 相机硬触发线就挂在那些输出位上 —— 生产中关卡等于整条线停摆，所以要确认一次。
    ImGui::BeginDisabled(!st.opened || !conn);
    ImGui::PushStyleColor(ImGuiCol_Button, theme::ngColor());
    if (ImGui::Button("关 闭 卡", ImVec2(140, 34)))
        wantCloseBoard_ = true;
    ImGui::PopStyleColor();
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("母工程 on_ps_close_car_clicked：先复位「全部 32 个输出位」，再 MCF_Close_Net()。\n"
                          "⚠ 相机的硬触发线接的就是这些输出位（现场 DOUT0~3），关卡之后不会再出图。");

    // ---- 卡型号（母工程 lineEdit_banka_leixing）----
    ImGui::SameLine();
    ImGui::Dummy(ImVec2(20, 0));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80);
    if (ui::inputInt("卡类型", &stationTypeDraft_))
        Runtime::get().setMotionStationType(stationTypeDraft_);   // 点「保存参数」落盘
    if (ImGui::IsItemHovered())
        // ⚠ 提示文字里**不要写 markdown 的 `**`** —— SetTooltip/TextUnformatted 是原样打印的，
        //   星号会跟着显示出来（本工程别处已有 20 处这种串，见 docs 待办）。
        ImGui::SetTooltip("母工程 lineEdit_banka_leixing，现场测试机是 2。\n"
                          "★ 它是「打开卡」时的入参：已经开着的卡改这个值不会有效果 —— 要「关闭卡」再「打开卡」。\n"
                          "板卡实际认成什么型号，看上面状态行括号里的数字（那是回读值）。");

    // ★ 卡类型是**唯一**需要"关了卡重开"才生效的参数，必须**写在脸上**。
    //   用户 2026-09-13 专门要求把这类标出来。
    //   为什么不能只放 tooltip：tooltip 要悬停才看得到，而"改了没生效"
    //   恰恰是按下按钮当场就要知道的事 —— 现场只会以为"这软件坏了"。
    //   其余参数（IO 点号/轴参数/脉冲点位/槽位/触发配置）走顶部「应用」即时生效，不需要关卡。
    if (st.opened)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
        ImGui::TextUnformatted("⚠ 改了卡类型要「关闭卡」再「打开卡」才生效（它是开卡的入参）。");
        ImGui::PopStyleColor();
    }

    // ★ 「开机自动打开卡」—— 与主页那个「开机自动初始化」是**同一个设置**，
    //   两处都能改、显示永远一致。用户 2026-09-13 要求放到前面来：
    //   它本来就是板卡的事，原来压在页面最底部的 IPC 那一节里不好找。
    {
        bool on = Runtime::get().autoInitOnStart();
        if (ImGui::Checkbox("开机自动打开卡", &on))
        {
            Runtime::get().setAutoInitOnStart(on);
            if (App::instance())
                App::instance()->saveAppSettings();   // 软件级设置，打勾即存
            say(on ? "已设置：开机自动打开板卡并准备好"
                   : "已设置：开机不自动打开板卡");
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("打开软件时自动打开板卡并准备好（连上子进程 + 自动上使能）；\n"
                              "与主页「开机自动初始化」是同一个开关。");
    }

    if (!conn)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
        ImGui::TextUnformatted("⚠ 运控子进程没连上，板卡命令发不出去 —— 到页面最下面「运控子进程（IPC）」点「连子进程」。");
        ImGui::PopStyleColor();
    }

    // ---- 关闭卡确认 ----
    if (wantCloseBoard_)
    {
        ImGui::OpenPopup("##ask_close_board");
        wantCloseBoard_ = false;
    }
    if (ImGui::BeginPopupModal("##ask_close_board", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::ngColor());
        ImGui::TextUnformatted("关闭板卡吗？");
        ImGui::PopStyleColor();
        ImGui::Separator();
        ImGui::TextUnformatted(
            "· 关卡会「复位全部 32 个输出位」（母工程 force_all_output_bits_open）：相机的硬触发线\n"
            "  就挂在这些位上，关掉之后不会再出图，转盘也管不了了（轴停不下来也转不起来）。\n"
            "· 所有判定结果都不再能触发吹料 —— 在途的料会被丢。\n"
            "· 要恢复必须重新「打开卡」。");
        if (st.moving)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::ngColor());
            ImGui::TextUnformatted("★ 现在轴还在走 —— 关卡会把它直接甩掉。");
            ImGui::PopStyleColor();
        }
        ImGui::Dummy(ImVec2(0, 6));
        ImGui::PushStyleColor(ImGuiCol_Button, theme::ngColor());
        if (ImGui::Button("确认关闭卡", ImVec2(150, 36)))
        {
            std::string err;
            const bool ok = mc.closeBoard(err);
            if (ok)
            {
                // ★ 卡关了，之前那次「就绪」就不成立了 —— 不清的话主页还写着
                //   「● 已就绪」、「开始」照样点得动，而机器根本不会动。
                //   （`Runtime::get()` 这一处与页面里其它那些同源 —— 全页共 28 处，
                //     见 docs 的「运控页搬进独立窗口 · 前置条件」，那一步会收进 facade。）
                Runtime::get().invalidateReady();
                say("板卡已关闭（全部输出位已复位）—— 已作废「就绪」，要恢复请重走一次「默认加载工程」");
            }
            else
            {
                say("关闭板卡失败：" + err);
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (ImGui::Button("取消", ImVec2(120, 36)))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

// ============================ 连接 ============================
void MotionPage::drawConnection()
{
    IMotionFacade& mc = fac();

    // ⚠ **这一节管的是「运控子进程」的连接，不是板卡本身。**
    //   用户 2026-09-12 问过：「你这个连接和断开连接是什么意思？」
    //   —— 原来就叫「连接 / 断开连接」，很容易被当成"打开板卡/关闭板卡"。
    //   板卡开关在**上一节**（drawBoardCard：打开卡 / 关闭卡 + 卡类型）；
    //   这里连的是运控**宿主进程**，连上之后板卡命令才有路可走。
    ui::section("运控子进程（IPC）");

    // 宿主侧没有 IPC（它自己就是那一头），连接/Ping/重连这一整块对它没有意义 ——
    // 藏掉，而不是显示三个按了没反应的按钮。
    const bool hasIpc = mc.comm().hasIpc;
    if (!hasIpc)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
        ImGui::TextUnformatted("● 直达板卡（本窗口就在宿主进程里，不经 IPC）");
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
        ImGui::TextWrapped("这个窗口运行在运控宿主进程内 —— 主程序卡死或退出都不影响它。");
        ImGui::PopStyleColor();
        return;
    }

    const bool conn = mc.connected();
    ImGui::PushStyleColor(ImGuiCol_Text, conn ? theme::okColor() : theme::warnColor());
    ImGui::TextUnformatted(conn ? "● 运控子进程已连接" : "○ 运控子进程未连接");
    ImGui::PopStyleColor();

    ImGui::SameLine();
    if (ImGui::Button("连子进程", ImVec2(120, 34)))
    {
        const bool ok = mc.ensureConnected();
        say(ok ? "运控子进程已连接"
                                      : ("运控子进程连接失败：" + mc.lastError()));
    }
    ImGui::SameLine();
    if (ImGui::Button("断子进程", ImVec2(120, 34)))
    {
        const bool ok = mc.disconnect();
        say(ok ? "已断开运控子进程（下次「连接」会重新拉起）"
               : "断开失败，仍连着");
    }
    ImGui::SameLine();
    if (ImGui::Button("Ping", ImVec2(90, 34)))
    {
        const bool ok = mc.ping();
        say(ok ? "运控子进程响应正常" : "运控子进程无响应");
    }
    ImGui::SameLine();
    if (ImGui::Button("重连", ImVec2(90, 34)))
    {
        mc.reconnect();
        const bool ok = mc.ensureConnected();
        say(ok ? "已重连" : ("重连失败：" + mc.lastError()));
    }

    // ---- ★★ 「开机自动打开卡」+ 自动上使能 ----
    //
    //   用户 2026-09-12 纠正过我一次：「**自动连接改名字**，我意思是
    //   **打开软件自动打开卡并准备好**，而不是断了自动连接，你搞错了」。
    //
    //   所以它不是"断了就重连"（那个已删掉），而是**开机那一次**：
    //   把板卡打开、连上、并（勾了的话）自动上使能。
    //   实现上直接读写 Runtime 里那个 **`autoInitOnStart`** ——
    //   与主页的「开机自动初始化」**是同一个设置**，两处都能改、不会打架。
    const bool autoOpen = Runtime::get().autoInitOnStart();

    if (!conn)
        autoEnabledDone_ = false;          // 断了就重置，下次连上再来一遍

    const BoardStatus stc = mc.status();
    if (autoOpen && conn && !stc.servoEnabled && !autoEnabledDone_)
    {
        // 开机自动打开卡 → 连上后**自动上使能**（每次连接只做一次）
        mc.setServoEnable(0, true);
        autoEnabledDone_ = true;
        say("开机自动打开卡：已连上板卡并自动上使能");
    }

    // ---- 第二行：只剩「开机自动打开卡」----
    //
    // ★ 2026-09-13 版式重做时**搬走**了两样东西，别以为丢了：
    //   · 「轴位置 / 编码器 / 当前速度」→ 搬到**页面顶部的「实时状态」大屏**
    //     （用户第 3 条要求实时值集中在最上面，不要和参数混在一起）。
    //     那三个值出自同一个 `BoardStatus`，是同一份数据，不是两处各读各的。
    //   · 「清编码器」按钮 + 「使能状态」灯 → 搬到**「控制」那一节**
    //     （它们都是"动作/状态"，和上使能、启动、急停是一类）。
    // ★ 「开机自动打开卡」已搬到「板卡（打开/关闭）」那一节（2026-09-13）。
    //   用户：「开机自动打开卡这个要放前面一点吧」—— 它本来就是个**板卡**的设置，
    //   却压在页面最底部的 IPC 那一节里，找都不好找。
    //   现在它紧挨着「打开卡/关闭卡」，语义上就在一起（见 drawBoardCard）。

    // ★ 宿主**没有窗口**了（用户 2026-09-12：「运控应急窗口要删除，不要这个东西」）。
    //   原来这里有一个「打开运控窗口」按钮和一段窗口状态显示，随窗口一起删了。
    //   宿主现在就是个纯后台进程；运控全部从这个页面操作（经 IPC）。
    if (!conn && !mc.lastError().empty())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::ngColor());
        ImGui::TextWrapped("最近错误：%s", mc.lastError().c_str());
        ImGui::PopStyleColor();
    }
}

// ==================== 清零行（紧跟在「实时状态」下面）====================
//
// 用户 2026-09-14：
//   「把运控页的清 0 和清编码器按钮，放到实时状态框下面的位置，不然都不好看」
//   「相机反馈这个数字能清 0 吗」
//
// ★ 放这儿是对的：这三个按钮**清的就是上面那块屏上的读数**，
//   贴着它才看得出跟谁有关。原来藏在「控制」里，跟使能/启动/急停挤成一排。
//
// ★★ 「相机反馈」原来**根本清不掉** —— 它是父进程侧的
//   `MotionCommStats::consumed`（已交给运控的结果数），从进程启动起只增不减；
//   而老的「清计数」只发了一条板卡命令，那条命令在真板卡实现里还是**空实现**
//   （母工程不发板卡命令）—— 也就是说那个按钮**按了什么都不会变**。
//   现在：
//     · 「清计数」→ 父进程侧的 OK/NG/无效/丢帧 + 聚合器统计 + 运控通信统计
//       （相机反馈就在这里面）+ 照旧发那条板卡命令（保持与母工程对称）
//     · 「清编码器」→ 板卡编码器归零（这个本来就好使）
//     · 「关闭分选」→ **板卡侧**的筛选计数靠它复位（母工程 Close_Net 就是这么做的），
//       所以它留在动作区没跟着搬
void MotionPage::drawZeroRow()
{
    IMotionFacade& mc = fac();

    if (ImGui::Button("清计数", ImVec2(120, 0)))
    {
        // 1) 父进程侧的统计（运行页/统计页那几个数）
        Runtime::get().resetCounters();
        // 2) 运控通信统计 —— 「相机反馈」就是 comm().consumed
        mc.resetCommStats();
        // 3) 板卡那条命令照发（与母工程对称；真板卡实现里它是空操作）
        mc.sendClearCounts();
        say("已清计数（含「相机反馈」）");
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("清**本软件侧**的计数：\n"
                          "  · 相机反馈（已交给运控的件数）\n"
                          "  · OK / NG / 无效 / 丢帧 与聚合器统计\n"
                          "★ 它**不碰板卡** —— 关不关筛选跟它没关系。\n"
                          "板卡自己数的那几个（光纤感应数 / 吹气 OK·NG / 拍照触发）\n"
                          "用旁边那个「清板卡计数」。");

    ImGui::SameLine();
    // ★★ 「清板卡计数」—— 用户 2026-09-14：
    //   「光纤感应、吹气 NG、触发拍照数，demo 是怎么清 0 的？你在清计数旁边增加一个按钮吧」
    //
    //   答案（官方 SDK 头 MCDLL_NET_SORTING.h:113 原文）：
    //     101 关闭自动筛选功能**并清除来料,相机,吹气计数**
    //     MCF_Sorting_Close_Net
    //   —— **没有单独的清计数函数**，只有 Close 这一条路。
    //   所以这个按钮实际发的是 Close → 重下配置 → 只开筛选 三步
    //   （见 Runtime::clearBoardCounts 的说明；**不动轴**，运行中按也安全）。
    if (ImGui::Button("清板卡计数", ImVec2(130, 0)))
    {
        Runtime::get().clearBoardCounts();
        say("已清板卡计数（光纤感应数 / 吹气 OK·NG / 拍照触发数）");
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("清**板卡侧**的计数：光纤感应数 / 吹气 OK·NG / 拍照触发数。\n"
                          "★ 官方 SDK 里**没有**单独的清计数命令 —— 清这几个数\n"
                          "唯一的手段就是「关闭筛选」（Close_Net 的文档原话：\n"
                          "「关闭自动筛选功能并清除来料,相机,吹气计数」）。\n"
                          "所以本按钮实际发的是：关闭筛选 → 重新下发筛选配置 → 再开筛选。\n"
                          "**不会动轴、不会打灯、不会改进料** —— 运行中按也安全。\n"
                          "（「相机反馈」是软件侧的，用旁边那个「清计数」就行。）");

    ImGui::SameLine();
    if (ImGui::Button("清编码器", ImVec2(120, 0)))
    {
        mc.sendClearEncoder();
        say("已清编码器");
    }

    // ★★ 这里原来还有第三颗「关闭分选」—— **2026-09-14 去掉了**。
    //   用户：「关闭分选按钮不要放上面…或者去掉这个按钮，因为**不可能关闭分选**」。
    //   他说得对，而且比"位置不好"更要紧的是**它本来就是多余的**：
    //     「停止」的延时收尾 `servicePendingStop()` 到点就会 `closeSorting()`
    //     （关筛选 + 停轴，母工程 jiankong_tingzhi_ruan_anniu_thred 那一段），
    //     所以运行链路自己会关筛选，不需要手动来一下。
    //   ⚠ 更关键的是**手动按它是危险的**：只关筛选、**不停轴** ——
    //     转盘照转、料照走，但筛选关了不再计数/不再判定，
    //     操作员会以为"还在正常分选"。这种"看着在跑其实没在分选"的状态，
    //     正是这一页最不该提供的一个按钮。
    //   → 板卡自己数的那些（光纤感应数 / 吹气 OK·NG / 拍照触发）**随「停止」的
    //     收尾自动归零**，所以也不缺"清零"的手段。
}

// ============================ 控制 ============================
void MotionPage::drawControl()
{
    IMotionFacade& mc = fac();
    const BoardStatus st = mc.status();

    ui::section("控制");

    Runtime& runtime = Runtime::get();
    bool clearBeforeStart = runtime.motionClearBeforeStart();
    if (ImGui::Checkbox("启动前清板卡计数、编码器及命令位置", &clearBeforeStart))
    {
        runtime.setMotionClearBeforeStart(clearBeforeStart);
        say("启动前清零设置已修改，下次启动生效；点「保存参数」记住");
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("勾选：先关闭筛选清板卡计数，再重下配置，并在启动请求前清编码器和命令位置。\n"
                          "不勾选：跳过额外清板卡计数；运控子进程启动时仍清当前轴的编码器和命令位置。\n"
                          "修改不会立即清零，下次启动生效；点「保存参数」保存到当前产品。");
    ImGui::Dummy(ImVec2(0, 4));

    const ImVec2 big(140, 52);

    if (ImGui::Button(st.servoEnabled ? "下使能" : "上使能", big))
    {
        const bool ok = mc.setServoEnable(0, !st.servoEnabled);
        say(ok ? (st.servoEnabled ? "已下使能" : "已上使能")
                                      : "使能命令发送失败");
    }
    // ★★★ 「启动 / 停止」必须与**运行页的「开始 / 停止」是同一件事**。
    //
    //   用户 2026-09-13：「运行画面的开始 和停止，怎么不是和运控那个是一个语义，
    //   按道理，这两个都是一个意思」—— 他说得对。
    //
    //   原来这里只发运控命令（`mc.sendStart()`）：转盘转了、板卡照打脉冲、
    //   相机也真的被触发，**但视觉链路没起** → 没有流水线消费帧 → 没有判定结果
    //   → 没有结果交给运控 → 界面上「相机反馈」一直不动、吹气 OK/NG 也不跳。
    //   现象就是"看起来在跑，其实什么都没算"。
    //   （「相机反馈」= MotionCommStats::consumed = 已交给运控的**结果**数。）
    //
    //   母工程也是这个语义：它的「启动」一按，转盘转、视觉结果一路走到吹气 ——
    //   中间没有"只转盘不跑视觉"这一档。
    //
    //   → 改成 `Runtime::startRun()/stopRun()`，与运行页**完全同一条路**：
    //     流水线 + 聚合器 + 相机 + 触发源 + 运控，一起起、一起停。
    //   ⚠ 下面点动那一组（正/负方向运动 + 停 止）**保持只动运控** ——
    //     那是调机用的手动动作，不该把整条视觉链路带起来。
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, theme::okColor());
    if (ImGui::Button("启 动", big))
    {
        Runtime::get().startRun();
        say("已启动（与运行页「开始」同一条路：视觉链路 + 运控）");
    }
    ImGui::PopStyleColor();

    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, theme::warnColor());
    if (ImGui::Button("停 止", big))
    {
        ui::perf::note("[操作事件][用户停止] 来源=运控页");
        Runtime::get().stopRun();
        say("停机中：已断进料，在途料走完才停轴（要立刻停请用「急停」）");
    }
    ImGui::PopStyleColor();

    // ★ 急停刻意做**小一号**、而且和"停止"之间留出一段空白。
    //   用户反馈：「急停也不用那么大，不然容易误按到的」——
    //   它挨着一排常用键、又比谁都显眼的话，手一滑就按下去了，
    //   而急停是立即停 + 报警，误触的代价远大于"想按的时候不好找"。
    //   真要急停时它就在固定位置，找得到。
    ImGui::SameLine();
    ImGui::Dummy(ImVec2(28, 0));   // 隔开，别贴着"停止"
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.36f, 0.16f, 0.15f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.62f, 0.22f, 0.20f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.72f, 0.70f, 1.0f));
    if (ImGui::Button("急停", ImVec2(76, 34)))
    {
        mc.sendEstop();
        say("已发急停");
    }
    ImGui::PopStyleColor(3);

    ImGui::SameLine();
    ImGui::Dummy(ImVec2(20, 0));
    ImGui::SameLine();
    if (ImGui::Button("清报警", big))
    {
        // ★ 与主页那个按钮**做成一样的**（用户 2026-09-15：「两个都清一样的」）：
        //   软件报警列表 + 板卡报警闩（含红灯/蜂鸣器，见 motion_host 的 clearAlarm）。
        //   ⚠ 原来这里**只发板卡**、不清 `g_alarms` —— 于是主页那个按钮仍亮着、
        //     报警提示也还在，看着像"点了没用"。
        g_alarms.clear();
        mc.sendClearAlarm();
        say("已清报警（板卡 + 软件报警列表）");
    }

    // ★ 使能状态灯：**没上=红，上了=绿**（用户点名要的颜色语义）。
    //   与「上使能/下使能」按钮放在一起，按完立刻能看结果。
    //   原来它在 IPC 那一节里，跟"子进程连没连"摆在一块，容易误读成 IPC 的状态。
    ImGui::SameLine();
    ImGui::Dummy(ImVec2(12, 0));
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text,
                          st.servoEnabled ? theme::okColor() : theme::ngColor());
    ImGui::TextUnformatted(st.servoEnabled ? "● 使能已上" : "● 未上使能");
    ImGui::PopStyleColor();

    // ---- 延时停机秒数（母工程 lineEdit_out_yancchangchangjimiao，默认 15）----
    // 按「停止」后**不马上关筛选**，先让在途这批发完再停 —— 立刻关会把在途的料丢掉。
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::SetNextItemWidth(100);
    if (ui::inputInt("延时停机 (秒)", &stopDelayDraft_))
    {
        if (stopDelayDraft_ < 0) stopDelayDraft_ = 0;
        Runtime::get().setMotionStopDelaySec(stopDelayDraft_);
        const bool sent = mc.setStopDelaySec(stopDelayDraft_);
        say("延时停机已设为 " + std::to_string(stopDelayDraft_) + " 秒");
        {
            // ★ 界面这一侧也留一行（2026-09-15：用户报"改成 5 秒还是 15 秒"）。
            //   连"送给子进程成没成"一起记 —— 子进程没起来时这一步会静默失败。
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "[运控页] 延时停机输入框改了：%d 秒（已写 Runtime；送给子进程=%s）",
                          stopDelayDraft_, sent ? "成功" : "★失败（运控没连上？）");
            coreLog(buf);
        }
    }
    ImGui::SameLine();
    // ★ 把"按了停止不会马上停"写在标签旁边 —— 用户 2026-09-13 就是因为这个
    //   以为"停止不了运作"（机器还在转，界面上却什么都不说）。
    ImGui::TextDisabled("（按「停止」后轴**继续转**这么久，等在途料走完才停轴；"
                        "**0 = 立刻停**；默认 15）");

    // ---- ★★ 吹气模式 A / B（SDK 手册 §3.6）----
    //
    //   现场症状：「光纤有感应、相机反馈在涨，**吹气 OK/NG 一直 0**」
    //   ⇒ 根因是我们**从来没走官方的"相机结果通道"**（手册要求"在图像处理回调里发结果"），
    //     板卡的件号/结果缓冲永远是空的，于是它一颗都不吹。
    //   两种走法（方案见 docs\说明_2026-09-21_运控吹气模式A_B_实施方案.md）：
    //     A：每台相机结果发给板卡（把**板卡的件号**推起来）→ **我们**综合后发吹气指令；
    //     B：每台相机结果发给板卡 → **板卡自己综合后吹气**（我们不再发指令）。
    ImGui::Dummy(ImVec2(0, 6));
    {
        int mode = blowModeDraft_;
        const char* tip = (blowModeDraft_ == 1)
                              ? "板卡按每台相机结果自己综合：任一 NG ⇒ NG；**缺结果按 Miss**"
                              : "我们综合后发 Set_Trig_Blow：无效票不计票、没勾算法那台算 OK";
        if (ImGui::RadioButton("吹气模式 A：我们自己综合", &mode, 0))
        {
            blowModeDraft_ = 0;
            Runtime::get().setMotionBlowMode(0);
            say(Runtime::get().running()
                    ? "吹气模式 = A —— **运行中改要「停止」再「开始」才生效（不用重启软件）**；"
                      "在那之前仍是按上一次「开始」时选的那个模式跑"
                    : "吹气模式 = A（我们自己综合后发吹气指令）—— **下次「开始」生效**");
            coreLog("[运控页] 吹气模式选 A（我们综合后发 Set_Trig_Blow）");
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("吹气模式 B：板卡自动综合", &mode, 1))
        {
            blowModeDraft_ = 1;
            Runtime::get().setMotionBlowMode(1);
            say(Runtime::get().running()
                    ? "吹气模式 = B —— **运行中改要「停止」再「开始」才生效（不用重启软件）**；"
                      "在那之前仍是按上一次「开始」时选的那个模式跑"
                    : "吹气模式 = B（板卡按每台相机结果自动综合后吹气）—— **下次「开始」生效**");
            coreLog("[运控页] 吹气模式选 B（板卡自动综合，缺结果按 Miss）");
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", tip);
        // 板卡/宿主**当前真正生效**的模式（来自状态回带）—— 改完一眼能看出"生效了没有"。
        ImGui::SameLine();
        ImGui::TextDisabled("｜ 当前生效：%s",
                            (st.blowMode == 1) ? "B（板卡自动综合）" : "A（我们综合）");
        // ★ 模式是 `Sorting_Start` 的参数：**不用重启软件**，但运行中改要「停止」再「开始」。
        ImGui::SameLine();
        ImGui::TextDisabled("（改了**不用重启软件**：停止→开始即生效）");
    }
    // ★★ 模式A 的**件号同步自校验**（见 motion/piece_sync.h）——
    //   A 模式吹气用的是**板卡的件号**，所以这几项就是"到底吹不吹得中"的直接证据：
    //     · 不一致 > 0 ⇒ 我们和板卡的编号已经错开（会吹错颗）；
    //     · 未回读先吹 > 0 ⇒ 有几颗我们没拿到板卡件号（退回了自己的号）；
    //     · 板卡实测处理 = 板卡量的"触发→收到我们结果"的时间 ⇒ **「结果延时」必须大于它**。
    //   （都由宿主回带；模式 B 下不产生这些数，显示 0 是正常的。）
    ImGui::TextDisabled("件号同步：登记 %llu ｜ 不一致 %llu ｜ 外推 %llu ｜ 未回读先吹 %llu ｜ "
                        "板卡件号 %lu ｜ 板卡实测处理 %lu ms（「结果延时」要大于它）",
                        static_cast<unsigned long long>(st.pieceSyncSamples),
                        static_cast<unsigned long long>(st.pieceSyncMismatch),
                        static_cast<unsigned long long>(st.pieceSyncFallback),
                        static_cast<unsigned long long>(st.pieceHoldWarned),
                        st.boardPiece, st.camHandleMaxMs);
    // 两个号来自宿主处理同一条总结果时保存的快照，界面仅显示，不干预归总/吹气。
    if (st.blowMode == 1)
        ImGui::TextDisabled("归总号对比：B模式由板卡归总，无主机总吹气件号对比");
    else if (st.aggregatePairSamples == 0)
        ImGui::TextDisabled("归总号对比：等待本轮归总及板卡件号回读（旧宿主不提供此项）");
    else if (!st.aggregatePieceValid)
        ImGui::Text("归总序号 %llu ｜ 对应板卡件号：未回读 ｜ 差值：— ｜ 不一致累计 %llu",
                    static_cast<unsigned long long>(st.aggregateSequence),
                    static_cast<unsigned long long>(st.aggregatePairMismatches));
    else
    {
        const bool boardAhead = st.aggregateBoardPiece >= st.aggregateSequence;
        const uint64_t delta = boardAhead ? st.aggregateBoardPiece - st.aggregateSequence
                                         : st.aggregateSequence - st.aggregateBoardPiece;
        ImGui::Text("归总序号 %llu ｜ 对应板卡件号 %llu ｜ 差值（板卡-归总）%s%llu ｜ 不一致累计 %llu",
                    static_cast<unsigned long long>(st.aggregateSequence),
                    static_cast<unsigned long long>(st.aggregateBoardPiece),
                    boardAhead ? "+" : "-", static_cast<unsigned long long>(delta),
                    static_cast<unsigned long long>(st.aggregatePairMismatches));
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("最近一次由运控宿主处理的A模式归总：\n"
                          "归总序号 = 带输出相机该帧/FIFO序号；\n"
                          "板卡件号 = 该次吹气实际查询到的板卡回读映射号。\n"
                          "两个值成对记录；每250ms刷新界面，不在这里等待板卡。\n"
                          "此处只显示；可在下方“安全与监控”勾选不一致时正常停机。\n"
                          "不锁归总，不用软件序号代替板卡件号。");
    // ★★ 2026-09-23：把上面那个 ms 值的**有效性**摊开（用户问过"这个数怎么一直涨")。
    //   它是"本次运行的有效样本最大值"（只在「开始」清零）⇒ 一个坏样本就把它永久顶住；
    //   板卡的合法区间只有 0~655ms（手册 104.3），超范围的都是无效值。
    if (st.camHandleBad > 0)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
        ImGui::TextWrapped("★ 板卡回的「图像处理时间」有 %llu 次超范围（合法 1~655ms，"
                           "原始最大 %lu ms）—— 那些当无效样本丢了；"
                           "这个数只涨不降是因为取的是**本次运行的最大值**。",
                           static_cast<unsigned long long>(st.camHandleBad), st.camHandleRawMax);
        ImGui::PopStyleColor();
    }
    else if (st.camHandleValid > 0)
    {
        ImGui::TextDisabled("（有效样本 %llu 个；这个数是**本次运行的最大值**，只在点「开始」时清零）",
                            static_cast<unsigned long long>(st.camHandleValid));
    }
    int missingWaitMs = runtime.aggregatorTimeoutMs();
    ImGui::SetNextItemWidth(120);
    if (ui::inputInt("缺票等待时间 (ms)", &missingWaitMs))
        runtime.setAggregatorTimeoutMs(missingWaitMs);
    ImGui::SameLine();
    ImGui::TextDisabled("软件归总等当前号结果，与板卡结果延时独立。");

    // ---- ★★ 相机结果延时计数（手册 §3.4）----
    //
    //   "触发相机拍照后，延时多少毫秒**件号计数 +1**"，手册要求**大于**
    //   "控制卡从触发相机拍照到软件出图像结果需要的时间"。
    //   ⚠ 它和下面「拍照点位」表里每台相机那格「结果延时 (ms)」**是同一个板卡寄存器**
    //     （`Set_Trig_Camera_Delay_Count`，母工程也是这么发的）—— 所以这里做成
    //     **一键统一**：改一个值 = 八台相机一起改（想一台一个值，直接在表格里改）。
    //   ⚠ 取值规则：**必须 > 触发→出结果 的时间**，并且**要 < 相邻两颗的间隔**。
    ImGui::SetNextItemWidth(120);
    if (ui::inputDouble("一键：相机结果延时 (ms)", &camResultDelayMsDraft_, "%.1f", 120))
    {
        if (camResultDelayMsDraft_ < 0.0) camResultDelayMsDraft_ = 0.0;
        // ★ 手册 104.3 的合法区间 [0, 655] ms —— 一键也守住这个上限，
        //   否则"界面上填了、板卡收不到"，比不填更难查。
        if (camResultDelayMsDraft_ > 655.0)
        {
            camResultDelayMsDraft_ = 655.0;
            say("★ 「相机结果延时」上限是 655ms（手册 104.3 的区间），已按 655 处理");
        }
        Runtime::get().setMotionCamResultDelayMs(camResultDelayMsDraft_);
        // ★ 点位表草稿也要跟着改 —— 否则表格显示旧值、用户以为没生效，而下发时表格还会
        //   （按唯一真相）把旧值发下去：这正是 2026-09-21 实测踩到的那个坑。
        for (int i = 0; i < 8 && i < kMaxCameraSlots; ++i)
            pointDraft_[i].delayMs = camResultDelayMsDraft_;
        say("各相机「结果延时」已统一设为 " + std::to_string(camResultDelayMsDraft_) +
            " ms —— **下次「开始」随筛选配置下发**");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("（= 下面表格里每台相机的「结果延时」；区间 **[0,655]**；"
                        "须 **>「触发→出结果」**、且 < 料间隔；当前 相机1=%.1f ms）",
                        pointDraft_[0].delayMs);

    // ★★★ 2026-09-23：**这里是"有时候不踢料"的直接原因，必须当面警告。**
    //
    //   手册 104.3 原文：「设置触发相机拍照后，延时多少毫秒**计数增加 1**，
    //   **一般设置为大于控制卡从触发相机拍照到软件出图像结果需要的时间**」。
    //   ⇒ 这个值**小于**实际"触发→出结果"的时间时：
    //     · 板卡的件号比我们的结果**先推进** ⇒ 我们写回去的结果被挂到**隔壁颗**上；
    //     · `[对账]` 的「件号同步 不一致」每轮 +1，而「吹气 OK/NG」照样在涨 ——
    //       数字看着完美，**现场就是不吹/吹错颗**（用户 2026-09-22~23 报的"有时候不踢料"）。
    //   ★ 现场实测：这个值被填成了 **5 ms**，而单张推理就要 ~27ms（日志里预热首遍 26~29ms）。
    {
        const double dly = pointDraft_[0].delayMs;
        // 实测值（已经过有效性过滤：只认 1~655ms 的样本）
        const unsigned long meas = st.camHandleMaxMs;
        const bool haveMeas = (meas >= 1 && meas <= 655);
        // 建议值：实测 + 15ms 余量，夹到 [30, 655] 里（30 是没有实测数据时的经验下限）
        unsigned long suggest = haveMeas ? (meas + 15) : 30;
        if (suggest < 30)   suggest = 30;
        if (suggest > 655)  suggest = 655;

        if (dly < 30.0)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
            ImGui::TextWrapped("★★ 现在 %.1f ms **太小** —— 板卡会在我们出结果之前就把件号 +1，"
                               "结果是挂到**隔壁颗**上的：现场表现就是「有时候不踢料」，"
                               "而且 [对账] 里「件号同步 不一致」每轮都会 +1。",
                               dly);
            ImGui::PopStyleColor();
        }
        else if (haveMeas && static_cast<double>(meas) >= dly)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
            ImGui::TextWrapped("★ 现在 %.1f ms 仍然**小于板卡实测的处理时间 %lu ms** ——"
                               "手册要求这个延时必须大于它，否则结果会挂到隔壁颗上。",
                               dly, meas);
            ImGui::PopStyleColor();
        }

        if (ImGui::Button(haveMeas ? ("按实测填入建议值 " + std::to_string(suggest) + " ms").c_str()
                                   : "填入经验值 30 ms",
                          ImVec2(240, 30)))
        {
            camResultDelayMsDraft_ = static_cast<double>(suggest);
            Runtime::get().setMotionCamResultDelayMs(camResultDelayMsDraft_);
            for (int i = 0; i < 8 && i < kMaxCameraSlots; ++i)
                pointDraft_[i].delayMs = camResultDelayMsDraft_;
            say("各相机「结果延时」已设为 " + std::to_string(suggest) +
                " ms —— 点「应用」或「开始」后生效");
        }
        ImGui::SameLine();
        ImGui::TextDisabled("（建议值 = 板卡实测处理时间 %s + 15ms；上限 655ms，"
                            "且要小于相邻两颗的间隔）",
                            haveMeas ? (std::to_string(meas) + "ms").c_str() : "（还没测到）");
    }

    // ---- 点动（母工程 on_pb_start_zxyd_clicked / ..._fxyd_clicked）----
    // 两个方向都是"脉冲模式设 0 → JOG"，**方向靠速度的符号**。
    // 与「启动」的区别：点动不动筛选，纯粹让轴动起来（调试 / 手动上料）。
    ImGui::Dummy(ImVec2(0, 4));
    if (ImGui::Button("正方向运动", ImVec2(130, 34)))
    {
        const bool ok = mc.jog(std::fabs(axisDraft_.runSpeed), axisDraft_.accel);
        say(ok ? "点名正方向" : "点动命令没发出去（运控未连接？）");
    }
    ImGui::SameLine();
    if (ImGui::Button("负方向运动", ImVec2(130, 34)))
    {
        // 负速度 = 反方向 —— 母工程传的就是 0-Vmax
        const bool ok = mc.jog(-std::fabs(axisDraft_.runSpeed), axisDraft_.accel);
        say(ok ? "点名负方向" : "点动命令没发出去（运控未连接？）");
    }
    ImGui::SameLine();
    // ⚠ 标签刻意**不叫「停止」** —— 上面那个大「停 止」是"停整条产线"
    //   （Runtime::stopRun：视觉链路 + 运控一起停）。这一个属于点动那一组、
    //   只发运控的停机命令，两个都叫「停止」正是用户说的"语义不一致"。
    if (ImGui::Button("停 点 动", ImVec2(110, 34)))
    {
        mc.sendStop();
        // ★ 不能说"已停止" —— 停机是**延时**的（先断进料、等在途料走完才停轴，
        //   见上面那个「延时停机」秒数）。文案与事实不符正是"以为没停掉"的来源。
        say("停机中：已断进料，等 " + std::to_string(stopDelayDraft_) + " 秒后在途料走完才停轴");
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("点动那一组的停机。发的是运控的「停止」命令：\n"
                          "先断进料 → 等「延时停机」秒数（默认 15）→ 才停轴。\n"
                          "**要立刻停轴用上面的「急停」。**\n"
                          "（它不走 Runtime，所以点动时也能停 —— 视觉链路没跑时\n"
                          "  Runtime::stopRun() 会直接返回、根本发不出停机命令。）");
    // 停机倒计时（数据来自宿主，运行页按的停止这里也看得见）
    if (st.stopInMs > 0)
    {
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
        ImGui::AlignTextToFramePadding();
        ImGui::Text("⏱ 还剩 %.1f 秒停轴", static_cast<double>(st.stopInMs) / 1000.0);
        ImGui::PopStyleColor();
    }

    ImGui::SameLine();
    ImGui::Dummy(ImVec2(20, 0));
    ImGui::SameLine();
    if (st.alarmed)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::ngColor());
        ImGui::TextUnformatted("⚠ 板卡报警");
        ImGui::PopStyleColor();
    }
    else if (st.moving)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
        ImGui::TextUnformatted("● 运行中");
        ImGui::PopStyleColor();
    }
    else
    {
        ImGui::TextDisabled("○ 停止");
    }

    // ★★ IO 点号并进「控制」卡片（用户 2026-09-14：「io点号可以放到控制那模块，
    //   因为这那儿还很空，这个也很关键」）。
    //   ★ 它确实该在这儿：控制这一栏全是"机器会怎么动"的东西，而
    //     **启动/停止/急停这三个输入位直接决定"按硬件按钮会不会动"** ——
    //     和其它控制项是一回事，不该藏在页面下面单独占一张卡。
    ImGui::Dummy(ImVec2(0, 8));
    ImGui::Separator();
    drawIoMap();
}

// ==================== 板卡信息 + 轴参数（档案 axis 段 15 项）====================
void MotionPage::drawBoardInfo()
{
    ui::section("板卡信息");

    ImGui::SetNextItemWidth(140);
    if (ui::inputInt("板卡槽位数", &boardSlotsDraft_))
        Runtime::get().setMotionBoardSlots(boardSlotsDraft_);
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("档案 model/base/xiangjishu（母工程 lineEdit_xiangjishu）。\n"
                          "**默认 12**（用户 2026-09-12 指定）。\n"
                          "★ 它是**板卡槽位总数**，不是\"现场有几台相机\"。\n"
                          "真正启用的相机数 = 下面点位表里 相机位 打勾的个数。");

    // ---- ★ 触发相机数 / 触发吹料位（母工程 MCF_Sorting_Camera_Blow_Config_Net）----
    // 用户 2026-09-12：「还应该有触发相机数、触发吹料位，这两个也要填写的」。
    // 母工程 on_pushButton_clicked:1401 `MCF_Sorting_Camera_Blow_Config_Net(xjs, chuiqishui, 0)`，
    // 在**逐路下发拍照脉冲点之前**调 —— 先告诉板卡要拍几路、有几个吹料口。
    {
        ImGui::SetNextItemWidth(130);
        if (ui::inputInt("触发相机数", &triggerCamsDraft_))
            Runtime::get().setMotionTriggerCameras(triggerCamsDraft_);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(130);
        if (ui::inputInt("触发吹料位", &blowPortsDraft_))
            Runtime::get().setMotionBlowPorts(blowPortsDraft_);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("母工程 MCF_Sorting_Camera_Blow_Config_Net(相机数, 吹料口数)。\n"
                              "默认 相机数 8 / 出料口数 2（用户 2026-09-12 指定）。\n"
                              "必须在**下发拍照脉冲点之前**调 —— 板卡按它分配内部资源。\n"
                              "新版由顶部「应用」按正确顺序一起下发，这里改完点「应用」即可。");
    }
    const int enabled = [&] {
        int n = 0;
        for (int i = 0; i < kArchiveCameraSlots; ++i)
            if (pointDraft_[i].enabled) ++n;
        return n;
    }();
    ImGui::Text("当前启用的相机：%d 台", enabled);
    ImGui::SameLine();
    ImGui::TextDisabled("（相机位打勾的个数）");

    // ★ 原来这里还有一个「下发槽位数」按钮 —— 与上面那个「下发槽位」**完全重复**，
    //   而且它**漏了回写 Runtime**（下发成功但存不住，重启就没）。
    //   2026-09-13 版式重做时两个一起删掉：现在统一走顶部「应用」。
}

void MotionPage::drawAxisParams()
{
    ui::section("轴参数（轴 0）");

    if (ImGui::BeginTable("##axis", 2, ImGuiTableFlags_SizingFixedFit))
    {
        // 母工程 a_move_car.ui 里那几栏，一项不多一项不少
        paramRowI("轴号", &axisDraft_.axisIndex);
        paramRowI("站号(板卡序号)", &axisDraft_.stationIndex);

        const char* curves[] = {"T 型", "S 型"};
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted("停止曲线");
        ImGui::TableSetColumnIndex(1);
        ImGui::SetNextItemWidth(140);
        ImGui::Combo("##stopcurve", &axisDraft_.stopCurve, curves, 2);

        const char* modes[] = {"绝对位置", "相对位置"};
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted("位置模式");
        ImGui::TableSetColumnIndex(1);
        ImGui::SetNextItemWidth(140);
        ImGui::Combo("##posmode", &axisDraft_.posMode, modes, 2);

        paramRow("运行速度 (脉冲/秒)", &axisDraft_.runSpeed, 500, 5000, "%.0f");
        paramRow("加速度 (脉冲/秒²)", &axisDraft_.accel, 1000, 10000, "%.0f");
        paramRow("加加速度 (脉冲/秒³)", &axisDraft_.jerk, 1000, 10000, "%.0f");
        paramRow("初始化速度 (脉冲/秒)", &axisDraft_.initSpeed, 100, 1000, "%.0f");
        paramRow("回原点速度 (脉冲/秒)", &axisDraft_.initSpeed, 100, 1000, "%.0f");   // 与初速同一字段（档案里只有 chushi_sudu）
        paramRow("结束速度 (脉冲/秒)", &axisDraft_.endSpeed, 1000, 10000, "%.0f");
        paramRowI("转动方向", &axisDraft_.motionDir);

        ImGui::EndTable();
    }

    ImGui::Dummy(ImVec2(0, 2));
    ImGui::TextDisabled("物料参数（脉冲）");

    // ★★ 「不连续物料过滤脉冲」**并进物料参数这一节**（用户 2026-09-14：
    //   「不连续物料过滤那个放到物料参数那模块吧」）。
    //   它本来就属于这一类 —— 母工程 `set_move_car_param()`（a_move_car.cpp:1347-1380）
    //   里，它和物件尺寸/间距/输入过滤是**同一个函数里连着发的四条**：
    //       Piece_Size → Piece_Place → Input_Filter → **Piece_Keep**（勾选时才发）
    //   原来它单独摆在拍照脉冲表下面，跟这一组拆开了。
    ImGui::Dummy(ImVec2(0, 6));
    ImGui::Checkbox("不连续物料过滤脉冲", &pieceKeepOn_);
    ImGui::SameLine();
    ImGui::BeginDisabled(!pieceKeepOn_);
    ImGui::SetNextItemWidth(120);
    ui::inputInt("保持长度 (脉冲)", &pieceKeepLen_);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("弹簧这类一颗料被光纤连续感应多次的，按这个长度把多次并成一颗。\n"
                          "母工程只在勾选时才下发这条命令（checkBox_lianx）。");

    if (ImGui::BeginTable("##axis2", 2, ImGuiTableFlags_SizingFixedFit))
    {
        paramRowL("物料最大尺寸", &axisDraft_.maxSizePos);
        paramRowL("物料最小尺寸", &axisDraft_.minSizePos);
        paramRowL("物料间最小间距", &axisDraft_.minDistPos);
        paramRowI("物料间最小时间间隔 (ms)", &axisDraft_.minTimeGapMs);
        // ★ 单位是**毫秒**：SDK 形参名就是 `Filter_Time_1MS`（MCDLL_NET.h:61），
    //   同行注释写的区间是 [1,100]MS。原来标签上没写单位（2026-09-14 单位审计查出）。
    //   ⚠ 下限是 **1** 不是 0（0 在声明区间之外；母工程默认也是 1，见 a_move_car.h:142）。
    paramRowI("传感器过滤 (ms)", &axisDraft_.inputFilter);
        ImGui::EndTable();
    }

    ImGui::Dummy(ImVec2(0, 4));
    // ★ 「下发轴参数」按钮已删（2026-09-13）—— 统一走顶部「应用」。
    //   ⚠ 这一项的下发链路**本来就没接通**：真板卡 `setAxisParams` 只存不发
    //     （速度/加速度在 MCF_JOG_Net 里给、停机曲线在 MCF_Set_Axis_Stop_Profile_Net 里给），
    //     所以"点了应用"也不代表轴参数已经进板卡 —— 真正的下发在「启动」那一瞬。
    //     「应用」的状态栏提示里会如实说这一条。
    // ⚠ 三个「读回」按钮的**标签必须各不相同** —— ImGui 的控件 ID 是按标签算的，
    //   同名会被当成同一个控件（后画的覆盖前画的，点了没反应）。
    if (ImGui::Button("从板卡读回轴参数", ImVec2(150, 34)))
    {
        BoardStatus s;
        if (fac().queryStatus(s))
        {
            axisDraft_ = s.axis;
            say("已从板卡读回轴参数");
        }
        else
        {
            say("读回失败：运控子进程无响应");
        }
    }
}

// ==================== IO 点号表（档案 model/io_input|io_output）====================
void MotionPage::drawIoMap()
{
    ui::section("IO 点号（现场不同机器会不一样，所以是可设的）");

    if (ImGui::BeginTable("##iomap", 4,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_SizingFixedFit))
    {
        ImGui::TableSetupColumn("输入");
        ImGui::TableSetupColumn("点号");
        ImGui::TableSetupColumn("输出");
        ImGui::TableSetupColumn("点号");
        ImGui::TableHeadersRow();

        struct Row { const char* inLabel; int* inV; const char* outLabel; int* outV; };
        const Row rows[] = {
            {"单步",     &ioDraft_.danbu,          "出料",   &ioDraft_.chuliao},
            {"复位",     &ioDraft_.fuwei,          "红灯",   &ioDraft_.hongdeng},
            {"急停",     &ioDraft_.jiting,         "黄灯",   &ioDraft_.huangdeng},
            {"来料感应", &ioDraft_.lailiaoganying, "进料",   &ioDraft_.jinliao},
            {"启动",     &ioDraft_.qidong,         "绿灯",   &ioDraft_.lvdeng},
            {"停止",     &ioDraft_.tingzhi,        "振动盘", &ioDraft_.zhendongpan},
            {"",         nullptr,                  "直振",   &ioDraft_.zhizhen},
            {"",         nullptr,                  "流水线出料口", &ioDraft_.chuliaokouliux},
            // ★★★ 这一行原来是 `{"延时停止", &ioDraft_.yanshitingzhi, nullptr, nullptr}`
            //   —— **已整行删除**（2026-09-15，移植错误纠正）。
            //
            //   母工程 `a_move_car.cpp:942`：
            //       io_input["yanshitingzhi"] = ui->lineEdit_out_yancchangchangjimiao->...
            //                                   ↑ 那个控件就是「延时停机秒数」
            //   也就是说母工程里这个键**存的是秒数，不是点号**。
            //   我们把它当成了第 7 个输入点号 → 界面上凭空多出一个「延时停止」，
            //   跟真正的秒数并存、名字只差一个字，用户按母工程语义去改它 →
            //   改的是个没人用的东西，而真正管用的 `stopdelaysec` 一直是默认 15，
            //   表现就是"界面显示改了、实际还是 15 秒"，**而且哪边都不报错**。
            //
            //   现在**字段和界面都删干净了**（用户 2026-09-15：「母工程也没有这个说法，
            //   没有用处就删除」）。**延时停机秒数只有一处：「延时停机 (秒)」。**
        };
        for (const Row& r : rows)
        {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(r.inLabel);
            ImGui::TableSetColumnIndex(1);
            // ⚠⚠ **必须判空**。有几行本来就是"只有输出没有输入"（直振 / 流水线出料口），
            //    它们的 inV 是 nullptr；把 nullptr 交给 InputInt，会一路走到
            //    ImGui::DataTypeFormatString 里 `*(const ImU32*)p_data` —— **空指针解引用**。
            //    2026-09-12 在 测试机上点「运动控制」就闪退，异常码 0xc0000005、
            //    出错函数正是 DataTypeFormatString，就是这个原因。
            //    下面输出那半边一直有 `if (r.outV)` 守着，输入这半边当时漏了。
            if (r.inV)
            {
                ImGui::SetNextItemWidth(90);
                ui::inputInt((std::string("##i") + r.inLabel).c_str(), r.inV);
            }
            ImGui::TableSetColumnIndex(2);
            if (r.outLabel) ImGui::TextUnformatted(r.outLabel);
            ImGui::TableSetColumnIndex(3);
            if (r.outV)
            {
                ImGui::SetNextItemWidth(90);
                // 标签也判一下空：下面有行是"只有输入没有输出"（延时停止），outLabel 是 nullptr，
                // 直接拼进 std::string 同样是未定义行为。
                ui::inputInt((std::string("##o") + (r.outLabel ? r.outLabel : "")).c_str(), r.outV);
            }
        }
        ImGui::EndTable();
    }

    // ---- ★★ 急停触发方式（高/低电平）----
    //
    //   ★ 位置：**紧跟在 IO 点号表下面**。
    //     用户 2026-09-14：「急停号设置**下面**增加下拉菜单……我没有看见这个下拉菜单」
    //     —— 原来放在这一节的**最底部**（「从板卡读回」按钮之后），确实不好找。
    //     它讲的就是上面表里那个「急停」点号，贴着放才对得上。
    //
    //   用户 2026-09-14：「急停要增加一个 是 高电平急停 和 是 低电平，
    //   这不同的设备接线可能不一样」。
    //   下拉项**逐条照抄官方 demo**「20 IO复用」的 IDC_EMG_Mode_COMBO
    //   （DEMO_VS2010_X32_VC/20 IO复用/MotionSample/MotionSampleDlg.cpp:137-143）。
    //   ⚠ 这个选择同时决定**两件事**：① 注册给板卡的硬件级急停模式
    //     （MCF_Set_EMG_Bit_Net 第二参）② 软件监听判"有信号"用低还是高。
    //   所以改完要点顶部「应用」重下一次 IO 点号。
    ImGui::Dummy(ImVec2(0, 6));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 4));
    {
        static const char* const kEmgItems[] = {
            "0:不使用紧急停止功能",
            "1:低电平触发紧急停止（立即停）",
            "2:低电平触发紧急停止（减速停）",
            "3:高电平触发紧急停止（立即停）",
            "4:高电平触发紧急停止（减速停）",
        };
        int m = ioDraft_.emgMode;
        if (m < 0 || m > 4)
            m = 1;   // 脏数据退回现场默认（低电平立即停）

        // ★ 标签放在下拉**前面**（ImGui 默认把 label 画在控件右边，
        //   看起来像"值在前、名字在后"，读着别扭）。
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("急停触发方式");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(300);
        if (ImGui::Combo("##emgmode", &m, kEmgItems, 5))
            ioDraft_.emgMode = m;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("上面表里那个「急停」输入位的触发方式 ——\n"
                              "由设备接线决定，不同机器不一样。\n"
                              "下拉项照抄官方 demo「20 IO 复用」的急停下拉。\n"
                              "现场默认「1:低电平触发（立即停）」。\n"
                              "⚠ 改完点顶部「应用」重下一次 IO 点号 ——\n"
                              "它会同时改 ①板卡里的硬件级急停模式 ②软件监听判有信号的高低位。");
        ImGui::SameLine();
        ImGui::TextDisabled("（现场低有效，默认 1）");
    }

    ImGui::Dummy(ImVec2(0, 4));
    // ★ 「下发 IO 点号」按钮已删（2026-09-13）—— 统一走顶部「应用」。
    if (ImGui::Button("从板卡读回 IO 点号", ImVec2(150, 34)))
    {
        BoardStatus s;
        if (fac().queryStatus(s))
        {
            ioDraft_ = s.io;
            say("已从板卡读回 IO 点号");
        }
    }
}

// ==================== 安全/监控（档案 ui 段那几条）====================
void MotionPage::drawSafety()
{
    ui::section("安全与监控");

    Runtime& rt = Runtime::get();
    auto monitor = rt.sequenceMonitor();
    bool cameraStop = monitor.cameraStopEnabled;
    if (ImGui::Checkbox("相机FIFO序号异常（含缺票/旧票/大号）时正常停机", &cameraStop))
        rt.setCameraSequenceStop(cameraStop);
    bool boardStop = monitor.boardStopEnabled;
    if (ImGui::Checkbox("归总号与板卡件号不一致时正常停机（A模式）", &boardStop))
        rt.setBoardSequenceStop(boardStop);
    ImGui::TextDisabled("默认不勾选；勾选立即生效，点顶部“保存参数”保存到当前产品。");
    ImGui::TextWrapped("异常始终在首页提示并记录日志；不勾选不停机。勾选后发现缺票、旧票或大号，"
                       "走正常停止：先断料、按延时停轴；在途图像继续计算归总，不锁归总，不发报警灯信号。");

    if (!monitor.hasRound)
        ImGui::TextDisabled("相机FIFO序号：等待本轮首次归总（开始/清计数后重新统计）");
    else
    {
        ImGui::Text("归总号 %llu（带输出相机%d）｜ 本组%s ｜ 最大差 %llu ｜ 不一致累计 %llu",
                    static_cast<unsigned long long>(monitor.sequence), monitor.outputCamera + 1,
                    !monitor.lastFifoIssue.empty() ? "FIFO异常" : (!monitor.complete ? "缺票" : (monitor.match ? "序号一致" : "序号不一致")),
                    static_cast<unsigned long long>(monitor.spread),
                    static_cast<unsigned long long>(monitor.cameraMismatches));
        if (ImGui::BeginTable("##fifo_sequence_monitor", 6,
                             ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                             ImGuiTableFlags_SizingStretchProp))
        {
            ImGui::TableSetupColumn("相机（归总源带*）");
            ImGui::TableSetupColumn("本次归总取出的FIFO序号");
            ImGui::TableSetupColumn("差值（本台-归总号）");
            ImGui::TableSetupColumn("FIFO剩余条数");
            ImGui::TableSetupColumn("本组实际判定");
            ImGui::TableSetupColumn("筛选前队首");
            ImGui::TableHeadersRow();
            for (size_t i = 0; i < monitor.cameras.size(); ++i)
            {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::Text("%s%d %s", static_cast<int>(i) == monitor.outputCamera ? "*" : "",
                            static_cast<int>(i + 1), rt.cameraConfig(static_cast<int>(i)).name.c_str());
                ImGui::TableSetColumnIndex(1);
                const uint64_t sequence = monitor.cameras[i];
                if (sequence == 0)
                    ImGui::TextDisabled("缺票");
                else
                    ImGui::Text("%llu", static_cast<unsigned long long>(sequence));
                ImGui::TableSetColumnIndex(2);
                if (sequence == 0 || monitor.sequence == 0)
                    ImGui::TextDisabled("—");
                else
                {
                    const bool ahead = sequence >= monitor.sequence;
                    const uint64_t difference = ahead ? sequence - monitor.sequence : monitor.sequence - sequence;
                    ImGui::Text("%s%llu", ahead ? "+" : "-", static_cast<unsigned long long>(difference));
                }
                ImGui::TableSetColumnIndex(3);
                ImGui::Text("%llu", static_cast<unsigned long long>(
                    rt.aggregator().cameraQueueDepth(static_cast<int>(i))));
                ImGui::TableSetColumnIndex(4);
                if (sequence == 0 || i >= monitor.cameraStates.size()) ImGui::TextDisabled("缺票");
                else ImGui::TextUnformatted(monitor.cameraStates[i] == ResultState::Ok ? "OK" : "NG");
                ImGui::TableSetColumnIndex(5);
                if (i >= monitor.heads.size() || monitor.heads[i] == 0) ImGui::TextDisabled("空");
                else
                {
                    const uint64_t head = monitor.heads[i];
                    const uint64_t difference = head >= monitor.sequence ? head - monitor.sequence : monitor.sequence - head;
                    ImGui::Text("%llu(差=%s%llu)", static_cast<unsigned long long>(head),
                        head >= monitor.sequence ? "+" : "-", static_cast<unsigned long long>(difference));
                }
            }
            ImGui::EndTable();
        }
        ImGui::TextDisabled("表中序号比较本次实际取出的各票；FIFO剩余为当前值，前序相机积压可正常存在。");
    }
    if (!monitor.lastFifoIssue.empty())
        ImGui::TextWrapped("本次FIFO异常（筛选前证据）：%s", monitor.lastFifoIssue.c_str());
    if (!monitor.stoppedQueueIssue.empty())
        ImGui::TextWrapped("%s", monitor.stoppedQueueIssue.c_str());
    const BoardStatus board = fac().status();
    if (board.blowMode == 1)
        ImGui::TextDisabled("板卡号对比：B模式由板卡综合，此项不适用。");
    else if (board.aggregatePairSamples == 0)
        ImGui::TextDisabled("板卡号对比：等待本轮A模式归总回读。");
    else if (!board.aggregatePieceValid)
        ImGui::Text("归总号 %llu ｜ 对应板卡件号：未回读 ｜ 差值 — ｜ 不一致累计 %llu",
                    static_cast<unsigned long long>(board.aggregateSequence),
                    static_cast<unsigned long long>(board.aggregatePairMismatches));
    else
    {
        const bool ahead = board.aggregateBoardPiece >= board.aggregateSequence;
        const uint64_t difference = ahead ? board.aggregateBoardPiece - board.aggregateSequence
                                          : board.aggregateSequence - board.aggregateBoardPiece;
        ImGui::Text("归总号 %llu ｜ 对应板卡件号 %llu ｜ 差值（板卡-归总）%s%llu ｜ 不一致累计 %llu",
                    static_cast<unsigned long long>(board.aggregateSequence),
                    static_cast<unsigned long long>(board.aggregateBoardPiece), ahead ? "+" : "-",
                    static_cast<unsigned long long>(difference),
                    static_cast<unsigned long long>(board.aggregatePairMismatches));
    }
    if (!monitor.firstCameraIssue.empty())
        ImGui::TextWrapped("本轮首次相机序号异常：%s", monitor.firstCameraIssue.c_str());
    if (!monitor.firstBoardIssue.empty())
        ImGui::TextWrapped("首次观察到板卡号异常：%s", monitor.firstBoardIssue.c_str());
    if (monitor.stopRequested)
        ImGui::TextWrapped("已请求正常停机（在途料继续归总）：%s", monitor.stopReason.c_str());
    ImGui::Separator();

    ImGui::Checkbox("启动几分钟不操作报警", &safetyDraft_.idleAlarm);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100);
    ui::inputInt("分钟", &safetyDraft_.idleAlarmMinutes);

    ImGui::Checkbox("和板卡不连接就停止", &safetyDraft_.stopOnPcDisconnect);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100);
    ui::inputInt("毫秒", &safetyDraft_.pcDisconnectMs);
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("现场是 500ms。★ 这是**安全项** ——\n"
                          "断连后不停机就等于失控，别默认关掉。");

    ImGui::Checkbox("无物料停机", &safetyDraft_.stopOnNoMaterial);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100);
    ui::inputInt("秒", &safetyDraft_.noMaterialSec);

    // ★★ 2026-09-22 新增（用户第 4 条看护）：
    //   「光纤感应数有增加，而吹料不管是 NG 还是 OK，就是**总吹料没有增加**，
    //     一定时间内（默认 200 秒）→ 就停机」。
    //   与上面那条**不冲突**：上面看的是"料没了"，这条看的是"料在走但没吹出去"。
    ImGui::Checkbox("光纤涨而吹料不涨就停机", &safetyDraft_.stopOnBlowStuck);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(70);
    ui::inputInt("秒", &safetyDraft_.blowStuckSec);
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(
            "判据：光纤感应数**又涨了一颗**，而「总吹料」（吹气 OK + NG + 板卡综合 + 实吹）\n"
            "一颗都没涨，这种状态连续 N 秒（默认 200）→ 立即停机。\n"
            "现场含义：料一颗颗过去了、一个都没被吹走 —— 吹气链路（气阀/DOUT/结果通道）坏了，\n"
            "再转只会往下游堆废品。\n"
            "★ 光纤不再涨（没有新料）**不算**这一条 —— 那是上面「无物料停机」的场子。\n"
            "★ 停机动作与「无物料停机」逐行相同：停轴 + 关筛选 + 断料 + 红灯，并通知上位机。");

    // ★★★ 2026-10-20（用户要求）：**自停后自动重启**（同一行，紧跟在上面那条后面）
    //
    //   用户原话：
    //     「这种情况的停机，完毕多少秒再自动启动，旁边有输入框输入秒，默认 2 秒。
    //       因为停机是有延时的，**一定要等延时完毕了、停了，才能启动**。
    //       而且启用，也是调用正常的启动按钮。
    //       如果后面再发生……如果这个打勾了，还得自动启用；不打勾就不自动启动。」
    //
    //   ⇒ 勾默认**关**（安全默认）；秒默认 **2**。
    //   ⇒ 秒数从「**停机真完毕**」那一刻开始计（延时停机 15 秒走完、轴速=0、视觉收尾完），
    //     不是从停机那一刻 —— 判定在 `Runtime::pollMotionEvents()`。
    //   ⇒ 启动走的是 `Runtime::startRun()`，与界面这个「开始」**同一个函数**。
    //   ⚠ 下面那行状态文字**只是显示**：不报警、不停机、不响铃。
    ImGui::SameLine();
    ImGui::Checkbox("自动重启", &safetyDraft_.stopOnBlowStuckAutoRestart);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(70);
    ui::inputInt("秒后", &safetyDraft_.blowStuckAutoRestartSec);
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(
            "勾上之后：**只有「光纤涨而吹料不涨」这一种自停**会被自动重启。\n"
            "急停 / 硬件停止 / 人工按停止 / 无物料停机 —— **一律不会**自动重启。\n\n"
            "那个秒数是从「**停机真完毕**」开始算的，不是从停机那一刻：\n"
            "  ① 板卡延时停机（在途料走完）到点；\n"
            "  ② 转盘轴速 = 0；\n"
            "  ③ 视觉链路收尾完成。\n"
            "三条都满足之后，再等 N 秒（默认 2）→ 调 `startRun()`。\n\n"
            "启动走的是**界面那个「开始」按钮同一个函数**，参数、下发、jog 全都一样。\n"
            "★ 取消勾选会**立刻作废**正在等待的那一次。\n"
            "★ 次数**不设上限**（偶发故障只会重启一次；真坏了会一直循环，人得去查）。");

    // ★★★ 2026-10-20（用户第 5 条看护）：**欠账超限就停机**
    //
    //   用户原话：「光纤感应增加很多，但吹气那边**偶尔一颗**，也是异常情况，怎么监控？」
    //
    //   ⇒ 欠账 = (光纤涨了几颗) − (总吹料涨了几次)。每颗料都该吹一次，
    //     "欠账只涨不落"就是异常。上面那条「200 秒没吹」抓不到这种 ——
    //     它吹一颗就把 200 秒窗口重开了。
    //   ⇒ **停机动作和上面「光纤涨而吹料不涨就停机」完全同一份**
    //     （`MotionHost::stopForBlowProblem`），红灯 / 自动重启也都照那一套。
    //   ⇒ 欠账还清（≤0）就自动归零（B 方案），恢复后不背旧账。
    ImGui::Checkbox("欠账超限就停机", &safetyDraft_.stopOnBlowShortfall);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(70);
    ui::inputInt("颗", &safetyDraft_.blowShortfallPieces);
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(
            "**欠账** = 光纤涨了几颗 − 总吹料涨了几次。一颗料该吹一次，所以"
            "\"欠账只涨不落\"就是异常。\n"
            "例：过 100 颗只吹了 10 次 ⇒ 欠 90 颗 ⇒ 立刻停机。\n"
            "（上面那条「200 秒没吹」抓不到这种：它只要吹一颗就把计时重开了。）\n\n"
            "★ 停机动作与「光纤涨而吹料不涨就停机」**完全一样**：\n"
            "   停轴 + 关筛选 + 断料 + 绿灯灭；红灯和「自动重启」也走上一条那套。\n"
            "★ 只在**运行中**统计；停机收尾那 15 秒（光纤还在涨、已经不吹）不参与。\n"
            "★ 欠账**还清（≤0）就自动归零**，恢复正常后不背旧账。\n"
            "★ 「开始」/ 清计数 / 清报警 / 改阈值 都会把欠账清零。\n\n"
            "★ 默认 **100 颗**：一颗料该吹一次，欠账超过 100 颗就说明"
            "「过去的料里有一百多颗没吹上」。\n"
            "★ 算的是**相对开始那一刻的增量**，所以光纤到吹气口之间压着多少颗料"
            "（常驻偏置）不会算进来。");

    // ★ 2026-10-20：自动重启的**实时状态**（只显示，不报警、不停机）
    //   用户 2026-10-20 的口径：「不能报警、不能停机，先只是显示」。
    {
        const Runtime::AutoRestartInfo ar = Runtime::get().autoRestartInfo();
        if (ar.armed)
        {
            if (ar.waitingStop)
                ImGui::TextDisabled("　自动重启：**等待停机完毕**（延时停机还没走完）…");
            else
                ImGui::TextDisabled("　自动重启：%.1f 秒后启动（停机已完毕）",
                                    static_cast<double>(ar.remainMs) / 1000.0);
        }
        else if (ar.count > 0)
        {
            ImGui::TextDisabled("　自动重启：已自动重启 %d 次", ar.count);
        }
    }

    // ★★ 这三条**已经在跑**了（2026-09-14 接上）—— 各由上面那个复选框把关：
    //     勾上才启用，不勾整条不生效（母工程也是这么门控的）。
    //   三条的落点：
    //     · 启动几分钟不操作报警 → 宿主计时，到点**只点灯**（红亮/绿灭/黄灭），不停机
    //     · 和板卡不连接就停止   → 下发两条配置给板卡，之后由**板卡硬件**在断链时
    //                              拉掉「直振」输出位（不再进料）
    //     · 无物料停机           → 宿主盯「来料感应」那个输入位的**电平翻转**，
    //                              连续 N 秒没翻转且轴在转 → 立即停轴 + 关筛选 + 断料
    //   ⚠ 三条都挂在**已有的**轮询/帧钩子上：不新增线程、稳态不新增 SDK 调用。
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextWrapped("四条各由上面的复选框把关（勾上才启用）。改完点顶部「应用」生效；"
                       "「和板卡不连接就停止」用的是**直振**输出位（断链即断料）。"
                       "「光纤涨而吹料不涨就停机」与「无物料停机」判据不同、可同时勾。");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 4));
    if (ImGui::Button("读回##safe", ImVec2(120, 34)))
    {
        BoardStatus s;
        if (fac().queryStatus(s))
        {
            safetyDraft_ = s.safety;
            say("已从板卡读回安全项");
        }
    }
}

// ==================== 拍照脉冲点表（20 槽位）====================
void MotionPage::drawCameraPoints()
{
    IMotionFacade& mc = fac();
    const BoardStatus st = mc.status();

    if (!pointsInited_)
    {
        // 进页面的初始值走 **Runtime（产品 xml）**，不走板卡 ——
        // 方向是 界面 → Runtime → 板卡，板卡是执行端不是来源。
        // 详见 syncDraftsFromConfig() 顶上的说明。
        const CameraPoint* pts = Runtime::get().motionPoints();
        for (int i = 0; i < kMaxCameraSlots; ++i)
            pointDraft_[i] = pts[i];
        pointsInited_ = true;
    }

    ui::section("拍照脉冲点（每台相机一个工位，不是共用一个脉冲）");

    const int targetSlot = hoveredPositionSlot_;
    if (targetSlot >= 0)
        ImGui::TextDisabled("目标槽位：%d", targetSlot + 1);
    else
        ImGui::TextDisabled("目标槽位：请先把鼠标移到一个「设置位置」输入框");
    ImGui::SameLine();
    const bool canFillEncoder = targetSlot >= 0 && mc.connected() && st.opened && st.encoderValid;
    if (!canFillEncoder)
        ImGui::BeginDisabled();
    if (ImGui::Button("填入当前编码器脉冲"))
    {
        pointDraft_[targetSlot].position = st.encoder;
        say("已填入当前编码器脉冲；点应用或保存后生效");
    }
    if (!canFillEncoder)
        ImGui::EndDisabled();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("写入最近一次有效的编码器位置快照，不会在界面线程直接调用板卡。");

    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextWrapped("这张表就是母工程 a_move_car 里那个 tableWidget："
                       "槽位 0-7 是相机位（最多 8 个相机），8=OK、9=NG，10-19 是吹料口 3-12。"
                       "下给板卡的入口是 SetCameraFunction(CameraNumber, StationNumber)。");
    ImGui::PopStyleColor();

    // ★ 「从工程档案读取」按钮**已删除**（用户 2026-09-12：
    //   「去掉按档案填入拍照点，我意思是就按照我之前给的设置为默认」）。
    //   现在点位默认值直接写在 Runtime::fillDefaultMotionPoints()（现场真实值），
    //   新工程不用一个个手填；用户改了会被产品 xml 覆盖。
    //   档案读取那套代码（MotionArchive）仍留着给别处用，只是这个入口不放了。
    // ★ 原来这里还有一段「把档案里的参数下发到板卡」，被 `BeginDisabled(!archiveLoaded_)`
    //   包着 —— 而 `archiveLoaded_` **全工程没有一处赋 true**，所以它是个
    //   **永久禁用、也说不清为什么按不动**的按钮。它的入口（从工程档案读取）
    //   早已按用户要求删掉了（见上面那段注释），这块只是**没清干净的残留**。
    //   一并删掉 —— 留着只会让人以为"我少做了一步所以点不动"。
    //
    //   ⚠ 它内部那句 `Runtime::get().setMotionPoints(pointDraft_)` 曾经是**唯一**
    //     的回写点；删掉它之前，已经把回写补进上面那个真正在用的「下发全部点位」。

    if (!lastArchiveMsg_.empty())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
        ImGui::TextWrapped("%s", lastArchiveMsg_.c_str());
        ImGui::PopStyleColor();
    }

    // ---- 点位表：**横着放**（槽位是列、字段是行）----
    // 用户 2026-09-12：「重点的那个表格要横着放才行，不然右边都空了浪费，
    //   而且鼠标要往下拉，麻烦的很」。
    // 原来是 8 列 × 20 行 —— 又窄又高：窗口右边一大片空白，还得一直往下滚。
    // 转置之后是 20 列 × 6 行。
    // ★ 加 ScrollY + 给一个固定外高：**行也看得全**。
    //   用户 2026-09-12：「拍照脉冲点，怎么那个表高度方向都看不全」——
    //   原来只给了 ScrollX，表格被父容器的剩余高度截断，最后几行露不出来。
    ImGui::Dummy(ImVec2(0, 4));
    if (ImGui::BeginTable("##points", kMaxCameraSlots + 1,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                          ImGuiTableFlags_SizingFixedFit |
                          ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY,
                          ImVec2(0, 260)))
    {
        ImGui::TableSetupColumn("字段", ImGuiTableColumnFlags_WidthFixed, 78.0f);
        for (int i = 0; i < kMaxCameraSlots; ++i)
        {
            char lab[48];
            ImGui::TableSetupColumn(slotLabel(i, lab, sizeof(lab)),
                                    ImGuiTableColumnFlags_WidthFixed, 88.0f);
        }
        ImGui::TableHeadersRow();

        // 每一行是一个字段，横向铺开 20 个槽位
        struct FieldRow { const char* name; };
        // ① 启用
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted("启用");
        for (int i = 0; i < kMaxCameraSlots; ++i)
        {
            ImGui::TableSetColumnIndex(i + 1);
            ImGui::PushID(i);
            ImGui::Checkbox("##en", &pointDraft_[i].enabled);
            ImGui::PopID();
        }

        // ② 设置位置（用户 2026-09-13：「有个脉冲点位，改成**设置位置**」；
        //    母工程那张表这一行就叫「位置」，a_move_car.cpp:605）
        //
        //  ★★★ 这里**必须**走 `ui::inputLong`，不能直接调 `ImGui::InputScalar`
        //    —— 2026-09-15 用户报「这一行改了存不住」的真因就在这一个字上。
        //
        //    直接调 `ImGui::InputScalar` 时，imgui 1.92.9 起
        //    `LiveEditOnInputScalar` 默认是**关**的 → 敲键盘**不回写** `position`，
        //    要等这个框失去激活才写。而工具条上的「应用 / 保存参数」在同一帧里
        //    **画在这张表前面**：用户敲完数字直接点保存 → 保存读到的是**旧值**，
        //    新值在同一帧稍后才进草稿 → **屏幕上对、存进 xml 是旧的、重开又变回去**。
        //
        //    同表的「延时 (ms)」用 `ui::inputDouble`、「触发个数」用 `ui::inputInt`，
        //    那两个包装器**内部 push 了这个 flag**（见 ui_common.h），所以只有这一行中招。
        //    → 换成 `ui::inputLong`（`CameraPoint::position` 就是 `long`），与本表其它行同口径。
        //    ⚠ 另外 App::draw 里还整帧兜底开了同一个 flag，两层都有意留着：
        //      这里是"这一行必须对"，那里是"将来谁再直接调 ImGui::* 也别再踩"。
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted("设置位置");
        for (int i = 0; i < kMaxCameraSlots; ++i)
        {
            ImGui::TableSetColumnIndex(i + 1);
            ImGui::PushID(1000 + i);
            ImGui::SetNextItemWidth(-FLT_MIN);
            ui::inputLong("##pos", &pointDraft_[i].position);
            if (ImGui::IsItemHovered())
                hoveredPositionSlot_ = i;
            ImGui::PopID();
        }

        // ③④⑤ 运动方向 / 输出位号 / 输出动作 —— **三个都是下拉**，照母工程那张表。
        //
        //   用户 2026-09-13：「运动方向是下拉选择的，运动方向下来到**输出位号**，
        //   也是下拉选择，下来到**输出动作**，也是下拉选择」。
        //   ★ 顺序是「位号 → 动作」，与母工程表一致（a_move_car.cpp:618 位号、:644 动作）；
        //     新版原来把这两行写反了（动作在位号上面）。
        //   ★ 存进 CameraPoint 的就是**下拉的 index**，与母工程 combo 的 currentIndex 同源，
        //     所以已有配置文件不用迁移。

        // ③ 运动方向（正方向 / 逆方向）
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted("运动方向");
        for (int i = 0; i < kMaxCameraSlots; ++i)
        {
            ImGui::TableSetColumnIndex(i + 1);
            ImGui::PushID(2000 + i);
            slotComboPtr("##dir", &pointDraft_[i].motionDir, kMotionDirNames, kMotionDirCount);
            ImGui::PopID();
        }

        // ④ 输出位号（DO0..DO22 / 无）
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted("输出位号");
        for (int i = 0; i < kMaxCameraSlots; ++i)
        {
            ImGui::TableSetColumnIndex(i + 1);
            ImGui::PushID(3000 + i);
            slotComboOutputIo("##io", &pointDraft_[i].actionIO);
            ImGui::PopID();
        }

        // ⑤ 输出动作（30 项；**输出毫秒也是在这一点选的** ——
        //    母工程把 500us / 1ms … 500ms 这些脉冲宽度直接做成了动作项）
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted("输出动作");
        for (int i = 0; i < kMaxCameraSlots; ++i)
        {
            ImGui::TableSetColumnIndex(i + 1);
            ImGui::PushID(2500 + i);
            slotComboPtr("##act", &pointDraft_[i].actionMode, kActionModeNames, kActionModeCount);
            ImGui::PopID();
        }

        // ⑥ 延时 (ms) —— 默认 **1**（用户 2026-09-13）
        //
        //   ★★ 2026-09-21 更正这格的**真实身份**：相机槽位（1..8）的这格就是板卡的
        //      `MCF_Sorting_Set_Trig_Camera_Delay_Count_Net` —— 手册：「触发相机拍照后，
        //      延时多少毫秒件号计数 +1（**一般设置为大于** 控制卡从触发拍照到软件出图像结果
        //      需要的时间）」。也就是说它**不是**"曝光延时"，而是**结果延时**：
        //        · 太小 ⇒ 板卡的件号比我们的结果先推进 ⇒ **结果是挂到隔壁颗料上的**；
        //        · 只能改相机槽位（1..8）；OK/NG/吹料口那几格板卡不用这个量。
        //      ⚠ 它和上面那个「一键：相机结果延时 (ms)」是**同一个寄存器** ——
        //        上面改是"八台一起改"，这里改是"一台一台改"（一台一个值，这才是权威值）。
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted("结果延时 (ms)");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("相机 1..8 专用：板卡的「触发拍照后延时多少毫秒件号 +1」\n"
                              "手册要求：**大于**「触发→软件出结果」的时间；\n"
                              "并且要小于**相邻两颗料的间隔**（否则两颗的结果会挤进同一件号）\n"
                              "合法区间 [0, 655] ms（寄存器就这么大）。\n"
                              "太小 → 结果是挂到隔壁颗料上的（错吹/漏吹）\n"
                              "★ 料间隔(ms) ≈ 料距(脉冲) ÷ 当前速度(脉冲/秒) × 1000\n"
                              "★ 它只决定「板卡什么时候把件号 +1」，**不影响何时拍照** ——\n"
                              "  要让慢相机的结果更早到手，改的是「设置位置」（拍照点位），不是这一格。");
        for (int i = 0; i < kMaxCameraSlots; ++i)
        {
            ImGui::TableSetColumnIndex(i + 1);
            ImGui::PushID(4000 + i);
            ImGui::SetNextItemWidth(-FLT_MIN);
            ui::inputDouble("##dly", &pointDraft_[i].delayMs, "%.1f");
            ImGui::PopID();
        }

        // ★★ 2026-09-23：手册 104.3 的合法区间是 **[0, 655] ms**（寄存器就这么大）——
        //   填大了板卡会拒/截断，而界面上看着"填进去了"，比不填更坑。
        //   这里只**提示**（不偷偷改用户的值）：一旦有相机超范围就红字点出来。
        {
            int over = 0;
            double worst = 0.0;
            for (int i = 0; i < kMaxCameraSlots; ++i)
            {
                if (!pointDraft_[i].enabled)
                    continue;
                if (pointDraft_[i].delayMs > 655.0)
                {
                    ++over;
                    if (pointDraft_[i].delayMs > worst)
                        worst = pointDraft_[i].delayMs;
                }
            }
            if (over > 0)
            {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
                ImGui::TextWrapped("★ 有 %d 台相机的「结果延时」超过 655ms（最大 %.0f）——"
                                   "手册 104.3 的区间就是 [0,655]ms，超了板卡会拒掉/截断。",
                                   over, worst);
                ImGui::PopStyleColor();
            }
        }

        // ⑦ 触发个数 —— 默认 **0**（用户 2026-09-13，与母工程 chufa_geshu 初值一致）。
        //   ⚠ 原来是"默认 1、且最小也只能是 1"（`tc < 1 ? 1 : tc`）—— 用户当天改口为 0，
        //     那个下限一并去掉：0 = 不触发，是个合法值，不该被界面悄悄改成 1。
        //   ⚠ 母工程里 chufa_geshu 是**死字段**（只赋 0、没人读），所以这个值目前
        //     只存配置、不下发给板卡。
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted("触发个数");
        for (int i = 0; i < kMaxCameraSlots; ++i)
        {
            ImGui::TableSetColumnIndex(i + 1);
            ImGui::PushID(5000 + i);
            int tc = static_cast<int>(pointDraft_[i].triggerCount);
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ui::inputInt("##tc", &tc))
                pointDraft_[i].triggerCount = static_cast<unsigned short>(tc < 0 ? 0 : tc);
            ImGui::PopID();
        }

        // ⑧ 板卡回读的拍照计数（只读，跟上面那个配置项不是一回事）
        //    ⚠ 名字就叫"板卡拍照计数"，别和"触发次数"混 —— 一个是配置、一个是板卡数出来的。
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted("板卡拍照计数");
        for (int i = 0; i < kMaxCameraSlots; ++i)
        {
            ImGui::TableSetColumnIndex(i + 1);
            const unsigned long trig = st.cameraTrig[i];
            if (trig > 0) ImGui::Text("%lu", trig);
            else          ImGui::TextDisabled("-");
        }

        ImGui::EndTable();
    }
    // ★ 「下发全部点位」按钮已删（2026-09-13）—— 统一走顶部「应用」。
    //
    //   ⚠ 原来那个按钮里有一句 `Runtime::get().setMotionPoints(pointDraft_)`，
    //     被注释标为"点位填了会丢的真凶"（只发板卡、不回写 Runtime →
    //     保存参数写的是默认值 → 重启全没）。**那句话没有丢** ——
    //     它现在在 `pushDraftsToRuntime()` 里，而「应用」和「保存参数」都会经过它
    //     （「保存参数」走 `onBeforeSaveConfig` 钩子）。所以这个坑是**修好了**的，
    //     不是被删掉的。
    ImGui::Dummy(ImVec2(0, 4));
    if (ImGui::Button("从板卡读回点位", ImVec2(150, 34)))
    {
        // ★ 只有**用户主动点这个按钮**才从板卡读 —— 这是"看看板卡现在是什么"，
        //   与"进页面的初始值"（走 Runtime 的配置）是两条路，别混。
        BoardStatus s;
        if (mc.queryStatus(s))
        {
            for (int i = 0; i < kMaxCameraSlots; ++i)
                pointDraft_[i] = s.points[i];
            say("已从板卡读回点位");
        }
        else
        {
            say("读回失败：运控子进程无响应");
        }
    }
}

// ==================== 外部输出位：打一发脉冲 ====================
void MotionPage::drawExternalOutput()
{
    IMotionFacade& mc = fac();
    const BoardStatus st = mc.status();

    ui::section("外部输出位（相机的硬触发线接的就是它）");

    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextWrapped(
        "现场把相机的触发线接在板卡的 DOUT0~3 上，所以「打一发」= 手动触发一次拍照 —— "
        "单独验相机时不用等转盘转起来。脉冲是两拍：拉低(动作) → 保持下面这个毫秒数 → 回高(不动作)；"
        "空闲态是高电平。参数口径与母工程 trigger_external_gpio_signal 一致。");
    ImGui::PopStyleColor();

    ImGui::SetNextItemWidth(140);
    if (ui::inputInt("输出位号 (DOUT)", &doutIo_))
        if (doutIo_ < 0) doutIo_ = 0;
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140);
    if (ui::inputInt("保持 (ms)", &doutHoldMs_))
        if (doutHoldMs_ < 0) doutHoldMs_ = 0;

    if (ImGui::Button("打一发", ImVec2(160, 46)))
    {
        const bool ok = mc.sendExternalGpio(0, static_cast<unsigned short>(doutIo_), doutHoldMs_);
        say(ok ? ("已打一发：DOUT" + std::to_string(doutIo_) + "，保持 " +
                  std::to_string(doutHoldMs_) + " ms")
               : "打脉冲的命令没发出去（运控未连接？）");
    }

    ImGui::SameLine();
    ImGui::Text("已打 %lu 发 · 最近位号 %u · 当前电平 %s",
                static_cast<unsigned long>(st.outputPulses),
                static_cast<unsigned>(st.lastOutputIo),
                (st.lastOutputLevel == 0) ? "低(动作)" : "高(不动作)");
}

// ============ 输出 / 输入测试（用户 2026-09-13 第 5 条）============
//
// 用户原话：
//   「a_move_car.cpp 母工程有刷新输入，和 UI 上有 16 个点击打勾就可以输出不同
//     OUT 信号的，你这个好像没有，可以放到最后」
//
// 母工程那一对是 .ui 里两个 GroupBox（`groupBox_set_sg_out` / `groupBox_get_sg_in`），
// 里面的控件是**运行期动态建**的（a_move_car.cpp:1750-1782）：
//   输出 16 个 QCheckBox，文本 "DO0".."DO15"，4×4 网格；
//   输入 16 个 QLabel 灯。
//
// ★ 关于「刷新输入」：母工程**没有这个按钮** —— 它是后台线程
//   `start_io_signal_monitor()`（:1795-1840，100ms 一轮）在刷；
//   而且那条线程**已经被注释掉了**（:538-539「2026-09-07 暂时屏蔽 IO 信号监控」），
//   所以那个页面上的输入灯**现在根本不会动**。
//   新版的做法更直接：宿主每 50ms 读一次板卡时**顺手把 16 路输入一起读回来**
//   （`McfMotionBoard::status()` 里调 `getInputs`，一次 SDL 调用读 64 位），
//   随状态报文送到界面 —— 所以输入灯**一直是最新的**，
//   再加一个「刷新」按钮就是"按不按都一样的死控件"，那个本工程明确不留。
void MotionPage::drawOutputTest()
{
    IMotionFacade& mc = fac();
    const BoardStatus st = mc.status();

    ui::beginCard("##mt_outtest", ImVec2(0, 0));
    ui::section("输出 / 输入测试（母工程 groupBox_set_sg_out / get_sg_in）");

    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextWrapped(
        "左边 16 路是**手动输出**：勾上就把该位停在「动作」态（低电平、继电器闭合），"
        "取消勾选就放开 —— 不是打一发，是持续输出。\n"
        "右边 16 路是**输入口实时状态**，随板卡回读自动刷新，不需要点刷新。");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 4));

    const float avail = ImGui::GetContentRegionAvail().x;
    const float half  = ui::halfWidth();

    // ---------------- 左：16 路输出（打勾 = 持续输出）----------------
    ImGui::BeginChild("##outbits", ImVec2(half, 0), ImGuiChildFlags_Borders |
                                                       ImGuiChildFlags_AutoResizeY);
    ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
    ImGui::TextUnformatted("输出位（勾 = 动作）");
    ImGui::PopStyleColor();
    ImGui::Separator();
    for (int i = 0; i < kOutputIoTestCount; ++i)
    {
        if (i % 4 != 0)
            ImGui::SameLine();
        ImGui::PushID(9000 + i);
        char lab[16];
        std::snprintf(lab, sizeof(lab), "DO%d", i);
        if (ImGui::Checkbox(lab, &outBit_[i]))
        {
            // ★ 极性照 SDK 原词（见 motion_board.h:177-193 的专门警告）：
            //   勾上 = 动作 = 低电平 = Bit_Output_Close，别写成"开/关"。
            const bool ok = mc.setOutputBit(static_cast<unsigned short>(i), outBit_[i]);
            if (!ok)
            {
                outBit_[i] = !outBit_[i];   // 发不出去就回滚界面，别让它显示成"已动作"
                say("置位 DO" + std::to_string(i) + " 失败（运控未连接或卡没开？）");
            }
            else
            {
                say("DO" + std::to_string(i) + (outBit_[i] ? " 已置为动作（闭合）"
                                                           : " 已放开（断开）"));
            }
        }
        ImGui::PopID();
    }

    ImGui::Dummy(ImVec2(0, 4));
    if (ImGui::Button("全部放开", ImVec2(120, 0)))
    {
        int n = 0;
        for (int i = 0; i < kOutputIoTestCount; ++i)
        {
            if (outBit_[i])
                ++n;
            outBit_[i] = false;
            mc.setOutputBit(static_cast<unsigned short>(i), false);
        }
        say("已放开全部输出位（本次放开了 " + std::to_string(n) + " 路）");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("关卡时板卡会自己全部放开");
    ImGui::EndChild();

    // ---------------- 右：16 路输入（只读，自动刷新）----------------
    ImGui::SameLine();
    ImGui::BeginChild("##inbits", ImVec2(0, 0), ImGuiChildFlags_Borders |
                                                   ImGuiChildFlags_AutoResizeY);
    ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
    ImGui::TextUnformatted("输入口状态（实时，只读）");
    ImGui::PopStyleColor();
    ImGui::Separator();

    // ⚠ 显示口径照母工程：**低电平显示为红**。
    //   出处 a_move_car.cpp:1813 `states[i] = (inputState == 0) ? 1 : 0;`
    //   + amcIoLampStyle（绿=0 / 红=1）—— 也就是"输入被拉低"= 亮红。
    //   现场输入是低有效（急停、来料感应那些按下就是拉低），所以红 = 有信号。
    for (int i = 0; i < kOutputIoTestCount; ++i)
    {
        if (i % 4 != 0)
            ImGui::SameLine();
        const unsigned long word = (i < 32) ? st.inputLo : st.inputHi;
        const int           bit  = (i < 32) ? i : (i - 32);
        const bool          low  = ((word >> bit) & 1UL) == 0;

        ImGui::PushStyleColor(ImGuiCol_Text, low ? theme::ngColor() : theme::idleColor());
        ImGui::Text("● IN%d", i);
        ImGui::PopStyleColor();
    }

    ImGui::Dummy(ImVec2(0, 2));
    ImGui::TextDisabled("红 = 低电平（有信号） · 灰 = 高电平 · 数据随板卡回读自动刷新");
    ImGui::EndChild();

    ui::endCard();
}

// ============================ 实时状态（大号数码管）============================
//
// 用户 2026-09-13：「实时状态，你应该在最顶部，要大一点，字体类似数字 LCD 那种形态，
//   另外最后一个总结相机给板卡的总结信号有几个，也要显示」。
//
// ★ **这里全部是只读的板卡遥测**，一个可改的参数都不放 —— 这正是用户第 6 条
//   「实时显示的和参数信息都混一起」要拆开的那一半。
// ★ 数据来源**只能是板卡**（`mc.status()` / `mc.comm()`），不是配置 ——
//   方向见 syncDraftsFromConfig() 顶上的说明。
void MotionPage::drawLive()
{
    IMotionFacade& mc = fac();
    const BoardStatus     st = mc.status();
    const MotionCommStats cs = mc.comm();

    App* app = App::instance();
    ImFont* lcd = (app != nullptr) ? app->fontLcd() : nullptr;

    ui::beginCard("##mt_live", ImVec2(0, 0));
    ui::section("实时状态（板卡回读 · 只读）");

    // 「相机反馈」——母工程 lcdNumber_xiangji_num，标签「相机反馈」（a_move_car.ui:86-93），
    // 数是**视觉/相机把结果回传给板卡的件数**（母工程里是 Virtual_Piece_Cross_Camera，
    // 在视觉结果回调 chulijieguo_hanshu_vst:3064 里递增）。
    // 新版对应 `MotionCommStats::consumed`（已交运控）。
    // ⚠ 不是"各相机触发次数之和"—— 那是另一回事，在拍照脉冲表最后一行。
    const unsigned long camFeedback = static_cast<unsigned long>(cs.consumed);

    const float avail = ImGui::GetContentRegionAvail().x;
    const float gap   = ImGui::GetStyle().ItemSpacing.x;

    // ---- 第一行（**最大号**）：生产上真正盯的那四个数 ----
    //
    //   用户 2026-09-13：「关键是**光纤感应数**、相机反馈、吹气 OK、吹气 NG」。
    //   ★ 这个名字用户改过一次：「经过件数，要改成**光纤感应数**」——
    //     它对应的就是母工程那个标签「光纤触发信号」的 LCD
    //     （`a_move_car.ui:44-48` → `lcdNumber_jisuo`，
    //      数据源 `a_move_car.cpp:2116` `emit send_num(m_lastPieceFind + Piece_Find, 0)`）。
    //   这四项是"这批料分选得怎么样"的直接答案，操作员一眼就要看到，
    //   所以给最大字号；编码器/位置/速度是**调机**时才看的诊断量，挪到第二行缩小。
    {
        // ★★ 2026-10-20（用户要求）：这一行**再加一格「触发吹气」**——就是我们调
        //    `triggerBlow`（`Set_Trig_Blow_OK/NG_Net`）的次数，用来和右边
        //    「吹气 OK / 吹气 NG」**直接对照**：
        //        触发吹气 21684  vs  吹气OK+NG 10903  ⇒ 板卡丢了 10781 条指令
        //   ⚠⚠ **只是显示** —— 不报警、不停机、不参与任何判据（用户明确要求）。
        //   ⚠ 这一行原来只有 4 格、已经很挤，所以把「吹气 OK / NG」两格**收窄**，
        //     整行字号 60 → 52（五格同高，不会参差不齐）。
        //   ★ 数据源是 `MotionCommStats::childApplied`（宿主回报的"真的调了板卡吹气"
        //     的次数），**不额外查板卡**，所以对性能没有任何影响。
        const int   n = 5;
        // 五格权重和正好 5.0 ⇒ 总宽仍然等于 avail，不会溢出
        const float unit   = (avail - gap * (n - 1)) / 5.0f;
        const float wMain  = unit * 1.15f;   // 光纤感应数（最常盯，留宽一点）
        const float wCam   = unit * 1.00f;   // 相机反馈
        const float wBlow  = unit * 0.95f;   // 吹气 OK / 吹气 NG / 触发吹气（收窄）
        const float fsz    = 52.0f;          // 原来是 60；五格必须一起降，否则参差不齐

        lcdTile("光纤感应数", std::to_string(static_cast<unsigned long>(st.piecesCrossed)),
                lcdGreen(), lcd, fsz, wMain);
        ImGui::SameLine();
        lcdTile("相机反馈", std::to_string(camFeedback), lcdGreen(), lcd, fsz, wCam);
        ImGui::SameLine();
        lcdTile("吹气 OK",  std::to_string(static_cast<unsigned long>(st.blowOk)),
                lcdGreen(), lcd, fsz, wBlow);
        ImGui::SameLine();
        // NG 用红色：与运行页的 NG 徽标同一套颜色语义（主题里 theme::ngColor）
        lcdTile("吹气 NG",  std::to_string(static_cast<unsigned long>(st.blowNg)),
                theme::ngColor(), lcd, fsz, wBlow);
        ImGui::SameLine();
        lcdTile("触发吹气",
                std::to_string(static_cast<unsigned long long>(cs.childApplied)),
                lcdDim(), lcd, fsz, wBlow);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "运控子进程调用 Set_Trig_Blow_OK/NG_Net(件号) 的次数。\n"
                "点「清计数」后按软件清零后的次数显示。\n"
                "和板卡「吹气 OK + 吹气 NG」对账时，请使用同一个统计区间。");
    }

    ImGui::Dummy(ImVec2(0, 4));

    // ---- 第二行（**小一号**）：诊断量 + 细项计数 ----
    {
        const int   n = 7;   // 加了一格「跳过信号」，见下面
        const float w = (avail - gap * (n - 1)) / n;
        const float tileW = w;

        // ★★ 用户 2026-09-14：「注意，编码器脉冲位置 和 命令位置 和 电机转速
        //   都不是一个概念」—— 对，SDK 里就是三个不同的函数，别混：
        //     MCF_Get_Encoder_Net  → 编码器脉冲位置（AB相/Z 计数，硬件实际位置）
        //     MCF_Get_Position_Net → 命令位置（我们下发的目标值）
        //     MCF_Get_Vel_Net      → 速度（Encode_Vel = 电机实际转速）
        //   三个都各绑各的，工具提示里把区别写明，免得看的人把它们当成一回事。
        lcdTile("编码器位置", std::to_string(st.encoder), lcdDim(), lcd, 26.0f, tileW);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("编码器脉冲位置（MCF_Get_Encoder_Net）。\n"
                              "硬件实际走到哪 —— 由编码器 AB 相 / Z 脉冲计出来的。\n"
                              "与右边「命令位置」不是一回事：那个是我们下发的目标。");
        ImGui::SameLine();
        lcdTile("命令位置",   std::to_string(st.position), lcdDim(), lcd, 26.0f, tileW);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("命令位置（MCF_Get_Position_Net）——**我们下发的目标值**。\n"
                              "与左边「编码器位置」不是一回事：那个是硬件实际走到的位置。\n"
                              "正常运行时两者会一起走；差得多说明电机没跟上或丢步。");
        ImGui::SameLine();
        // ★★ 「当前速度」= **板卡读回来的电机实际转速**（`MCF_Get_Vel_Net` 的 Encode_Vel）。
        //
        //   用户 2026-09-14：「那个状态那里，不是要显示设定的速度，是要读取和显示
        //   当前电机的**实际**转动速度，这个都有函数的，母工程也有」。
        //   —— 他是对的，我前一条说"SDK 没有取速度的函数"是**错的**：
        //     `MCF_Get_Vel_Net(Axis, double* Command_Vel, double* Encode_Vel, station)`
        //     一次给两个，母工程 a_move_car.cpp:2124 一直在用。
        //     （我当时按 "Velocity/Speed" 搜，而它缩写成 `Vel`，加上列表被 head 截断 —— 两头都错。）
        //   现在 `curSpeed` 由板卡读回填（见 McfMotionBoard::status）。
        lcdTile("当前速度",   std::to_string(static_cast<long>(st.curSpeed)), lcdDim(), lcd, 26.0f, tileW);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("电机**实际**转速（板卡编码器速度，MCF_Get_Vel_Net 的 Encode_Vel）。\n"
                              "★ 这是读回来的，不是我们下发的。\n"
                              "命令速度（设定值）= %ld —— 加减速爬坡期间两者不相等。",
                              static_cast<long>(st.cmdSpeed));
        ImGui::SameLine();
        lcdTile("自定义出料", std::to_string(static_cast<unsigned long>(st.blowCustom)),
                lcdDim(), lcd, 26.0f, tileW);
        ImGui::SameLine();
        lcdTile("实吹颗数",   std::to_string(static_cast<unsigned long>(st.blownPieces)),
                lcdDim(), lcd, 26.0f, tileW);
        ImGui::SameLine();
        // 停机丢弃 > 0 = 有料被丢掉了，必须刺眼（其余计数都是"好的"，这个是故障）
        lcdTile("停机丢弃",   std::to_string(static_cast<unsigned long>(st.missed)),
                (st.missed > 0) ? theme::ngColor() : lcdDim(), lcd, 26.0f, tileW);
        ImGui::SameLine();
        // 跳过的信号数 —— 母工程 LCD「跳过的信号」。
        // ⚠ 与左边「停机丢弃」不是一回事：那是"料被丢了没吹成"（故障），
        //   这个是板卡判定"跳过"（正常分选行为），所以不给红色。
        lcdTile("跳过信号", std::to_string(static_cast<unsigned long>(st.piecePass)),
                lcdDim(), lcd, 26.0f, tileW);
    }

    // ---- ★★ 第三行：**累计值**（跨轮不清，只有「清计数」归零）----
    //
    //   用户 2026-09-14：
    //     「在实时状态增加一行，记录光纤感应和吹气总数（含 NG 和 OK），
    //       不然**停止运行这几个实时数据就消失了**。……清 0 放到清计数，
    //       因为我想知道**某一轮**光纤感应数和相机反馈是否相等、
    //       或者相机反馈是否和吹气总和相等」
    //
    //   为什么上面那两行会"消失"：板卡自己数的那几个，在「停止」的收尾
    //   关筛选时被**板卡清零**（Close_Net 的文档原话就是"并清除…计数"）。
    //   上面两行是**本轮**的实时值；这一行是**攒下来的**。
    //
    //   ⚠ 上面两行**一个字都没动**（用户：「不能影响目前的」）。
    ImGui::Dummy(ImVec2(0, 8));
    {
        const Runtime::BoardTotals bt = Runtime::get().boardTotals();

        ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
        ImGui::TextUnformatted("累计（跨轮不清 · 由「清计数」归零）");
        ImGui::PopStyleColor();

        // ⚠ **4 格**，和上面第一行同宽 —— `avail` 是按 4 格量出来的；
        //   多摆一格会溢出换行（第一版摆了 5 格，第 5 格被挤到下一行去了）。
        //   「相机反馈」不在这儿再摆一遍：它本来就是**软件侧累计**（只有「清计数」
        //   能让它归零），上面第一行那个就是累计值，两个数永远一样。
        const int   n = 4;
        const float w = (avail - gap * (n - 1)) / n;
        const float tileW = w;

        lcdTile("累计光纤感应", std::to_string(bt.pieces), lcdDim(), lcd, 30.0f, tileW);
        ImGui::SameLine();
        lcdTile("累计吹气 OK", std::to_string(bt.blowOk), lcdDim(), lcd, 30.0f, tileW);
        ImGui::SameLine();
        lcdTile("累计吹气 NG", std::to_string(bt.blowNg), theme::ngColor(), lcd, 30.0f, tileW);
        ImGui::SameLine();
        lcdTile("累计吹气总", std::to_string(bt.blowAll()), lcdDim(), lcd, 30.0f, tileW);

        // 用户要的是"**对得上吗**"，所以直接把两个差摆出来，不用他自己心算。
        // ⚠ 正常情况下这三个数**不该相等**：
        //   光纤感应是"过了几颗料"，相机反馈是"几颗料判完并交给了运控"，
        //   吹气总和是"几颗料真吹了"。差在哪，就是丢在哪。
        const long long dPiecesFeed =
            static_cast<long long>(bt.pieces) - static_cast<long long>(camFeedback);
        const long long dFeedBlow =
            static_cast<long long>(camFeedback) - static_cast<long long>(bt.blowAll());

        ImGui::Dummy(ImVec2(0, 2));
        ImGui::Text("光纤感应 − 相机反馈 = ");   // 相机反馈 = 上面第一行那个格子
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, (dPiecesFeed == 0) ? theme::okColor() : theme::warnColor());
        ImGui::Text("%lld", dPiecesFeed);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::TextDisabled("（≠0 = 有料感应到了但没走到判定/运控）");

        ImGui::SameLine();
        ImGui::Dummy(ImVec2(20, 0));
        ImGui::SameLine();
        ImGui::Text("相机反馈 − 吹气总 = ");
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, (dFeedBlow == 0) ? theme::okColor() : theme::warnColor());
        ImGui::Text("%lld", dFeedBlow);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::TextDisabled("（≠0 = 判完了但没吹成，看「停机丢弃」）");
    }

    ui::endCard();
}

// ============================ 通信统计 ============================
void MotionPage::drawDebug()
{
    IMotionFacade& mc = fac();
    const MotionCommStats s = mc.comm();

    ui::section("通信统计");
    ImGui::Text("已发结果 %llu   已交运控 %llu   队列积压 %llu   发不出去丢弃 %llu",
                static_cast<unsigned long long>(s.sent),
                static_cast<unsigned long long>(s.consumed),
                static_cast<unsigned long long>(s.pending),
                static_cast<unsigned long long>(s.dropped));
    ImGui::SameLine();
    if (s.dropped > 0)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::ngColor());
        ImGui::TextUnformatted("  ⚠ 有丢弃");
        ImGui::PopStyleColor();
    }

    // ★ 「清队列」（母工程 pushButton_qingduilie）。
    //   新版没有"宿主的积压队列"可清（宿主是流式消费的），要清的是
    //   **主程序侧还没发出去的结果**（视觉比运控快时堆在这里的那批）。
    //   ⚠ 丢掉的是"还没告诉运控的判定结果" → 那些料**不会被吹**，
    //     所以条数必须报出来，不能静默丢。
    ImGui::Dummy(ImVec2(0, 4));
    if (ImGui::Button("清队列", ImVec2(110, 0)))
    {
        const int n = mc.clearResultQueue();
        say(n > 0 ? ("已清队列，丢掉 " + std::to_string(n) +
                     " 条还没发出去的结果 —— 这些料不会被吹，请留意")
                  : "队列本来就是空的，没有可清的");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("丢掉还没发给运控的结果（这些料不会被吹）");

    ImGui::Text("子进程收到 %llu   已吹气 %llu   停机丢弃 %llu   协议错误 %llu",
                static_cast<unsigned long long>(s.childReceived),
                static_cast<unsigned long long>(s.childApplied),
                static_cast<unsigned long long>(s.childSkipped),
                static_cast<unsigned long long>(s.protoErrors));

    if (s.childEstopAt > 0)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
        ImGui::Text("上次急停生效时，已执行结果数 = %llu（越小说明急停插队越干脆）",
                    static_cast<unsigned long long>(s.childEstopAt));
        ImGui::PopStyleColor();
    }

    // ★ 「板卡调用耗时 / 料距」两个输入框**已删除**（2026-09-13）。
    //   它们是**仿真板卡专用**的：调用耗时是仿真里造出来复现结果积压的，
    //   料距是仿真里推料用的 —— 真板卡上两项都没有意义（耗时是实测的、
    //   料距由板卡自己的分选参数决定）。
    //   用户要求「彻底把仿真的东西去掉」，仿真板卡已整块删除，这两个入口一并撤掉。
    //   下面的 setBoardDelayMs / setPiecePitch 在真板卡实现里是空操作，
    //   属于「仿真参数收下即可」，留着不会误导 —— 但界面上不再暴露。
}

} // namespace yj
