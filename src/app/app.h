#pragma once

#include <windows.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "imgui.h"
#include "app/page.h"
#include "core/run_view.h"   // RunView（软件级显示开关，存 app.xml）

namespace yj {

// 全局应用壳：窗口 + OpenGL 上下文 + ImGui 生命周期 + 页面/导航。
// 业务状态（相机、流水线、统计）后续挂到 Runtime 上，这里只负责“壳”。
class App {
public:
    App();
    ~App();

    bool init(HINSTANCE hInst);
    int  run();
    void shutdown();

    // 当前实例（窗口过程需要回指）
    static App* instance() { return s_inst_; }

    ImFont* fontUi()    const { return fontUi_; }
    ImFont* fontMono()  const { return fontMono_; }
    ImFont* fontNav()   const { return fontNav_; }    // 导航项，比正文大一号
    ImFont* fontTitle() const { return fontTitle_; }  // 页面标题 / 品牌
    // ★ 超大号，只给运行页那个 NG/OK 结论徽标用（用户 2026-09-12：「字体大一点」）
    ImFont* fontBig()   const { return fontBig_; }
    // ★★ 数码管字体（DSEG7），只给运控页顶部那排实时状态的大数字用 ——
    //   用户 2026-09-13：「实时状态…字体类似数字 LCD 那种形态」。**只有数字**，
    //   中文标签仍用 fontUi_（DSEG7 没有汉字）。加载失败会退回普通等宽，不崩。
    ImFont* fontLcd()   const { return fontLcd_; }

    // 状态条文字（UTF-8）
    void setStatus(std::string s) { status_ = std::move(s); }

    // ★ 立刻把当前配置写盘（各设置页那个「保存参数」按钮走这里）。
    //   为什么要有这个按钮：原来只在**退出程序时**存一次（App::shutdown），
    //   用户设置完想确认"存住了没有"却没地方点。
    //   存到 exe 旁的 imgui_rf.ini（与退出时同一个文件）。
    bool saveConfigNow();

    // ---- ★ 产品文件夹：一个产品一个独立目录，每页各写各的 xml ----
    // 用户 2026-09-12：「整体是跟着**产品名称/项目名**走的，独立文件夹，
    //   每一页的保存写他自己的 xml 参数；点击产品保存，所有页参数都保存一下」。
    //
    //   <exe 旁>/products/<产品名>/
    //        product.xml      产品信息
    //        camera.xml       ← 相机设置页「保存参数」
    //        algorithm.xml    ← 算法设置页「保存参数」
    //        motion.xml       ← 运控页「保存参数」
    std::string productName() const { return productName_; }
    void        setProductName(const std::string& n);
    std::string productDir() const;          // **当前**产品目录（不带尾部斜杠）
    // 指定名字的产品目录 —— 产品管理页要显示/打开"选中那个"的目录用
    std::string productDirOf(const std::string& name) const;

    // ---- ★★ 产品（型号）管理 ----
    //
    // 用户 2026-09-15：「产品管理里面玩复制了一个型号…怎么关闭软件再打开，
    //   都没有见到我这个工程…而且我删除一个之前，都没有看见删除」
    //   —— 原来这一页的列表是**页内硬编码的 3 条**，**从来不读磁盘**：
    //     新建/复制/删除只动内存，关软件就没了；删了磁盘上还在。
    //   现在这些都**落到 `products/<名字>/` 目录**上，列表也从磁盘扫。
    //
    // ⚠ 路径用 **A 接口 + UTF-8 字符串**，跟 `ensureDir` / `ini::save` 那一套**保持一致**。
    //   为什么不去换 W 接口：那两处（建目录、写 xml）是**同一套 ANSI 解释**，
    //   所以是**自洽**的（建的和读的是同一个名字）；只把新代码换成 W 接口，
    //   反而会让"新建目录"和"写配置文件"落到**两个不同的目录**里 → 产品看着是空的。
    // ★ **代价（2026-09-15 实测，两台机器不一样，别想当然）**：
    //   `CreateDirectoryA` 拿到的是 **UTF-8 字节**，系统按 **ANSI 代码页**解释它：
    //     · **ANSI 代码页 = UTF-8 的机器（部分系统如此）** → 目录名**正确**，
    //       资源管理器里就是「默认产品」；
    //     · **ANSI 代码页 = GBK 的机器（开发机就是这样）** → 目录名**是乱码**，
    //       PowerShell / 资源管理器里显示成 `榛樿浜у搧`。
    //   ⚠ 但**软件自己是自洽的**：它读回来的 ANSI 字节正好还是那串 UTF-8，
    //     所以**界面上显示的中文是对的**（截图 `build/shots/P5_product.png`）。
    //   ⚠⚠ **所以"看见乱码"不能直接判定为 bug** —— 要分清楚是
    //     "磁盘上真乱码" 还是 "某个工具显示乱码"。2026-09-15 我在这上面
    //     来回判错过一次，还因此**误删了本机 products/ 下的目录**
    //     （用名字做过滤条件，而那个工具显示的就是乱码名）。
    //   → 要彻底修：全工程路径改走 **W 接口**（CreateDirectoryW / _wfopen …）。
    //     **已记进待办**（换机器部署时值得做）。
    std::vector<std::string> listProducts() const;      // 扫 products/ 下的目录
    // ★★ 一次性：把旧写法（CreateDirectoryA + UTF-8）在 GBK 机器上写坏的
    //    乱码目录名改回正确中文。**只改名、绝不删**，见 .cpp 里的说明。
    void migrateLegacyProductNames();
    bool createProduct(const std::string& name, std::string* err);
    bool copyProduct(const std::string& from, const std::string& to, std::string* err);
    bool renameProduct(const std::string& from, const std::string& to, std::string* err);
    bool deleteProduct(const std::string& name, std::string* err);
    const std::string& defaultProduct() const { return defaultProduct_; }
    void setDefaultProduct(const std::string& n);       // 存 app.xml，开机用它
    bool switchProduct(const std::string& name, std::string* err);   // 跑着的时候拒绝
    // 存某一页（part 用 Runtime::CfgCamera/CfgAlgorithm/CfgMotion）
    bool savePageConfig(int part);
    // 存这一页**并**记进状态栏与日志（供各页的「保存参数」调用）
    bool savePageConfigAndReport(int part, const char* pageName);
    bool saveAllPages();                     // 「保存产品」用：三页全存

    // ---- ★ 软件级设置（与产品无关，不跟着产品文件夹走）----
    // 「开机自动初始化」这种是**软件**的设置，不该跟产品绑定（换产品不该把它也换掉）。
    // 存在 <exe 旁>/app.xml，**改了立即存** ——
    // 用户 2026-09-12：「打勾了，重开软件又取消打勾了，不对啊」。
    // 原来的毛病：它被写进 [rig] 段，而 [rig] 属于相机那一份 camera.xml，
    // 用户在主页面打的勾，不点任何页的「保存参数」就根本没落盘。
    bool saveAppSettings();
    void loadAppSettings();
    const std::string& status() const { return status_; }

    // ★ 「测试」页选的模型文件夹 —— 也是**软件级设置**（跟产品无关），
    //   所以跟 autoinit 一起存 `<exe 旁>/app.xml` 的 `app` 段。
    //   ⚠ 为什么不放进 `products/<产品>/algorithm.xml`：那是**相机那几路**的算法配置，
    //     测试页是"另开一摊"，混在一起会互相覆盖。
    //   ⚠ 为什么不新加 `Runtime::CfgPart`：`savePageConfig` 的文件名映射是个三元表达式，
    //     **未知 part 会静默写进 motion.xml**（app.cpp 里那条注释）—— 不能踩。
    const std::string& testModelDir() const { return testModelDir_; }
    void setTestModelDir(const std::string& d) { testModelDir_ = d; }

    // ★★ 运行画面的显示开关（十字线 / 网格 / 叠加 / 跟随判定 / 列数）——
    //    同样是**软件级设置**，存 `<exe 旁>/app.xml` 的 `app` 段，**改了立即存**。
    //
    //    用户 2026-09-21：「运行页，我取消十字架，**要保存这个状态**，
    //      下次启动就不应该有这个十字架」。
    //    原来这五个是 `RunPage` 的普通成员，**从来没落过盘** —— 每次重开都回到默认值，
    //    而十字线默认是**开**的，于是表现就是"我取消了，重开又出来了"。
    //
    //    ⚠ 与「开机自动初始化」是**同一类毛病**（见上面那段）：界面上的开关，
    //      用户改了就得记住；而且**改了立即存** —— 运行页上没有「保存参数」按钮，
    //      让他为了一个显示开关去别的页点保存，本来就不对。
    //    ⚠ **不能**塞进 `products/<产品>/camera.xml`：换个产品不该把这几个
    //      显示开关也一起换掉（"看着方不方便"是这台机器上的习惯，不是产品的参数）。
    //
    //    ★ `RunView` 本身（含存/读那两个函数）在 **`core/run_view.h`** ——
    //      放 core 是为了让 test_core 能直接钉住"存了能不能读回来"。
    const RunView& runView() const { return runView_; }
    // 改了**立即**写 app.xml（与 setDefaultProduct 同一条规矩）
    void setRunView(const RunView& v);

    // ---- ★ 独立窗口（多视口）----
    //
    //   用户 2026-09-13 第 4 条：「我要看着运控页，看着画面调试，你这个架构，我看不了」。
    //   被标记为"独立"的页面会画成**自己的顶层 ImGui 窗口** ——
    //   在 docking 分支的多视口下，它就是一个**真正的 OS 窗口**，能拖到第二个显示器。
    //   ★ 内容天然同步（同进程同一份数据），相机/算法/运控/统计都适用。
    //   入口：左侧导航项上**右键**（见 nav.cpp）。
    // ★★ 内容区**固定**显示哪一页 —— 就是「运行画面」（id = "run"）。
    //   用户 2026-09-13 晚：「运行画面 也在主体窗口，这个不要变」。
    //   其余各页不再嵌在内容区，而是走 isPageDetached/drawDetachedPages 变成弹窗。
    //   找不到 run 页时返回 -1（此时内容区空着）。结果缓存，只查一次。
    int contentPageIndex();

    // ★ 多视口要用：视口窗口渲染时得切到主 GL 上下文（见 app.cpp 的 renderViewportWindow）。
    HGLRC glrc() const { return glrc_; }
    // ★ 主窗口的 DC：视口窗口要**把它的像素格式号原样搬过去**（GetPixelFormat + DescribePixelFormat）。
    //   格式号必须完全相同，HGLRC 才肯在视口 DC 上 make current —— 不同就是 err=2000、窗口全黑。
    HDC mainDC() const { return hdc_; }
    bool isPageDetached(int i) const;
    void setPageDetached(int i, bool on);
    // 每帧把独立页面画出来（renderFrame 里主窗口 End() 之后调）
    void drawDetachedPages();

    void switchPage(int index);
    bool switchPageById(const char* id);
    int  currentPage() const { return current_; }
    int  pageCount() const { return static_cast<int>(pages_.size()); }
    Page* pageAt(int i) const { return pages_[static_cast<size_t>(i)].get(); }

    void requestQuit() { quit_ = true; }

    // ★★★ 点窗口的 X 走这里（**不是** requestQuit）。
    //
    //   用户 2026-09-14：「轴在转，我点击标题栏右上角的 X，**一点提示都没有**
    //   就关闭软件了。起码提示要停止运行才行吧，弹窗」。
    //
    //   规则：**机器还在动就问一句** —— 作业在跑 / 停机倒计时还在走 / 轴还在转，
    //   三者任一成立就弹确认框；否则直接退（平时关软件不该多一步）。
    void requestClose();
    void drawCloseConfirm();

    // ---- ★★ 加密狗（许可）----
    //   开机先查：没有 → 什么都别做（不开相机/不开板卡），只弹提示等插入；
    //   运行中拔掉 → 提示 + **停机**（不允许无授权继续跑）。见 core/dongle.h。
    void drawDongleModal();
    void retryDongleStartup();     // 插好狗之后点「重试」→ 重跑启动流程
    bool dongleBlocked_ = false;   // 启动被加密狗挡住（UI 读；写的是启动线程）
    bool dongleStopDone_ = false;  // 运行中被拔 → 只停一次机
    bool dongleModalShown_ = false;// 运行中那次提示只弹一次（别每帧弹）

    bool machineBusy();   // 非 const：要读 Runtime::motion()（没有 const 版）

    // ---- ★ 退出流程（运行页那个「退出」按钮走这里）----
    //
    // 用户 2026-09-12：「能否有一个明显的退出按钮，释放资源等等，不然就卡死一样」。
    //
    // 做法：**每帧只做一步**。先把"正在关哪一步"画到屏幕上，**这一帧呈现之后**
    // 才真正执行那一步 —— 所以那一步就算阻塞几秒，屏幕上一直写着在关什么，
    // 不会是一片没人应答的死界面。顺序见 Runtime::shutdownStep。
    //
    // ⚠ 退出期间**不画业务页面**（运行页会去读 Runtime，而 Runtime 正在被拆）。
    void beginExit();
    bool exiting() const { return exiting_; }
    void drawExitOverlay();
    // 点 X 的确认框（见 requestClose 的说明）
    bool askClose_ = false;
    // 执行"当前这一步"并前进；返回 true 表示全部做完、可以真正退出了
    bool runOneExitStep();

private:
    bool createWindow();
    bool createDeviceGL();
    void cleanupDeviceGL();
    void buildPages();
    void drawNav(float width);
    void drawStatusBar(float height);
    void renderFrame();

    static LRESULT CALLBACK wndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

    HINSTANCE  hInst_ = nullptr;
    WNDCLASSEXW wc_{};
    HWND       hwnd_  = nullptr;
    HDC        hdc_   = nullptr;
    HGLRC      glrc_  = nullptr;
    bool       quit_  = false;
    // 分步退出：exiting_ 期间每帧只做一步，exitStep_ 是当前步号
    bool       exiting_  = false;
    int        exitStep_ = 0;

    ImFont* fontUi_    = nullptr;
    ImFont* fontMono_  = nullptr;
    ImFont* fontNav_   = nullptr;
    ImFont* fontTitle_ = nullptr;
    ImFont* fontBig_   = nullptr;
    ImFont* fontLcd_   = nullptr;   // 数码管（DSEG7），见 fontLcd()

    // 哪些页面当前是"独立窗口"显示的（见 isPageDetached）。
    // 用 char 而不是 bool：std::vector<bool> 是位压缩的特化，取地址/引用会踩坑。
    std::vector<char> detached_;
    // 哪些弹窗被点了「最大化」（铺满主体窗口工作区）。与 detached_ 同一套下标、
    // 同一个理由用 char。见 drawDetachedPages() 里的说明。
    std::vector<char> maximized_;
    int contentIdx_ = -1;   // 见 contentPageIndex()，惰性求值

    std::vector<std::unique_ptr<Page>> pages_;
    int         current_ = 0;
    std::string status_  = "就绪";
    std::string configPath_;   // 旧：单一配置文件（现按产品分文件夹，仅迁移用）
    std::string exeDir_;       // exe 所在目录（产品文件夹挂在它下面）
    std::string testModelDir_; // 「测试」页选的模型文件夹（软件级设置）
    RunView     runView_;      // 运行画面的显示开关（软件级设置，改了立即存 app.xml）
    std::string defaultProduct_ = "默认产品";   // 开机用哪个产品（存 app.xml）
    std::string productName_ = "默认产品";
    // 上一次保存后的**回读校验**结果（见 savePageConfig）——显示在状态栏
    std::string lastSaveCheck_;
    // 底图存盘失败的原因（底图是辅，失败不拦参数存盘，但要如实报出来）
    std::string lastBaseImgErr_;
    int lastLoggedPage_ = -1;  // 慢帧日志里"切到页面"去重用

    // ---- ★ 开机进度 ----
    // 用户 2026-09-12：「打开软件，你得有个进度条，不然开机感觉卡死那样子」。
    // 实测第一帧 5284ms（枚举相机 + 自动初始化里的开相机/载 TRT），
    // 窗口已经显示出来了却几秒不响应 —— 确实像卡死。
    // 做法：那几件慢事丢到**后台线程**，界面这边照常出帧、画进度条。
    // 启动阶段界面**不画页面**，所以后台动 Runtime 与界面读 Runtime 不会撞。
    void drawStartupOverlay();
    void runStartupWork();          // 后台线程体
    std::thread        startupTh_;
    std::atomic<int>   startupStage_{0};   // 0=没开始, 1..N=进行中, N+1=完成
    std::atomic<bool>  startupDone_{false};
    std::atomic<bool>  startupFailed_{false};
    mutable std::mutex startupMtx_;
    std::string        startupMsg_;
    std::string        startupResult_;
    unsigned long long frameSeq_ = 0;   // 整帧日志里的帧号

    static App* s_inst_;
};

} // namespace yj
