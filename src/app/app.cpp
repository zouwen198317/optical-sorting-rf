#include "app/app.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>

#include <GL/gl.h>

#include "imgui_impl_win32.h"
#include "imgui_impl_opengl3.h"
#include "implot.h"

#include "app/theme.h"
#include "core/runtime.h"   // machineBusy()/drawCloseConfirm 要读 Runtime
#include "app/nav.h"

#include "core/alarm.h"
#include "core/common.h"    // coreLog（与界面层写的是同一个 ui_perf.log）
#include "core/crash_guard.h"   // setCrashPageName（闪退自证：崩溃时记住当时在哪一页）
#include "core/config_store.h"
#include "core/dongle.h"     // 加密狗（许可）检查
#include "core/runtime.h"
#include "core/win_path.h"   // sysPath / fromSysPath / looksLikeLegacyName（路径编码，见那个头文件）

#include "ui/home_page.h"
#include "ui/ui_common.h"   // ui::SlowGuard（慢帧记录）
#include "ui/product_page.h"
#include "ui/camera_page.h"
#include "ui/algorithm_page.h"
#include "ui/motion_page.h"
#include "ui/stats_page.h"
#include "ui/run_page.h"
#include "ui/test_page.h"   // 「测试」页：不接相机也能单独测算法

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg,
                                                             WPARAM wParam, LPARAM lParam);

namespace yj {

App* App::s_inst_ = nullptr;

namespace {
constexpr const char* kFontUi   = "C:/Windows/Fonts/msyh.ttc";      // 微软雅黑
constexpr const char* kFontMono = "C:/Windows/Fonts/consola.ttf";   // Consolas
constexpr float kNavWidth    = 215.0f;   // 导航字号调大后宽度也要跟上
constexpr float kStatusHeight = 30.0f;

// exe 旁 fonts/ 目录下的一个字体文件。
// ★ 用 GetModuleFileName 现算，**不依赖 exeDir_ 的赋值时机**（字体加载发生在 init 很靠前）。
std::string exeSideFont(const char* fileName)
{
    char p[MAX_PATH * 2] = {};
    ::GetModuleFileNameA(nullptr, p, static_cast<DWORD>(sizeof(p)));
    std::string s(p);
    const size_t slash = s.find_last_of("\\/");
    s = (slash == std::string::npos) ? std::string() : s.substr(0, slash + 1);
    return s + "fonts/" + fileName;
}
// 主窗口用的像素格式描述符。**主窗口与视口窗口必须用同一个**：
//   一个 HGLRC 只能在"像素格式相同"的 DC 上 make current，
//   两份描述符只要有一项不同，ChoosePixelFormat 就可能选到不同的格式号，
//   于是 wglMakeCurrent 报 **err=2000 (ERROR_INVALID_PIXEL_FORMAT)** → 整帧不画 → 黑屏。
//   所以这里必须是**唯一一份**，createDeviceGL() 与视口窗口都从这里取。
//   ⚠ 2026-09-13 晚：这个函数体曾经被写坏成 `pfd = makePixelFormat()`（自递归），
//     编译器按"永不返回"处理 → 返回**栈上的垃圾** → 视口那边选到了别的格式号
//     → `★视口 wglMakeCurrent 失败 err=2000`，弹出窗口一直黑。
//     症状与"没写这段代码"一模一样，只有日志里的 err=2000 能区分。
PIXELFORMATDESCRIPTOR makePixelFormat()
{
    PIXELFORMATDESCRIPTOR pfd = {};
    pfd.nSize        = sizeof(pfd);
    pfd.nVersion     = 1;
    pfd.dwFlags      = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType   = PFD_TYPE_RGBA;
    pfd.cColorBits   = 32;
    pfd.cDepthBits   = 24;
    pfd.cStencilBits = 8;
    pfd.iLayerType   = PFD_MAIN_PLANE;
    return pfd;
}

// ============ ★★ 视口窗口的渲染（Win32 + OpenGL3 必须自己写这一段）============
//
// **为什么必须自己写**：imgui 后端的 `ImGui_ImplOpenGL3_RenderWindow`
//   （imgui_impl_opengl3.cpp:1180）**不做 wglMakeCurrent**，直接在"当前上下文"里画。
//   可视口窗口有自己的 HWND/HDC，得先切过去 —— 不切就画了个空，只剩它那句
//   `glClear` 刷的黑底。**测试机实测「拖出来都是黑屏」就是这个。**
//   GLFW 官方示例能跑，是因为 GLFW 后端替它切上下文；**Win32 后端不碰 GL**。
//
// 所以把 `platform_io.Renderer_RenderWindow` 换成下面这个：
//   **把主窗口的像素格式原样搬到视口 DC** → wglMakeCurrent → 画 → SwapBuffers → **切回主窗口**。
//
// ⚠ 最后那句切回主窗口**不能省**：主窗口下一帧还要用同一个上下文画。
// ⚠ 像素格式只需对一个 HWND 设一次，重复 SetPixelFormat 会失败。
// ⚠★ **像素格式号必须与主窗口完全相同**（不是"描述符相同"就算数）——
//    一个 HGLRC 只在格式号一致的 DC 上能 make current；不一致就是 err=2000、
//    整帧不画、窗口全黑，而且**不报错、只是黑**。所以下面直接搬格式号。

// 已经就"这个 HWND 渲染失败"报过一次日志的集合 —— 失败是逐帧发生的，
// 不记这个会把 ui_perf.log 刷爆。
// ⚠ 只用来**抑制重复日志**，不用来做"设过没有"的判断（HWND 会被 Windows 复用）。
std::set<HWND>& vfailLogged()
{
    static std::set<HWND> s;
    return s;
}

void renderViewportWindow(ImGuiViewport* vp, void*)
{
    App* app = App::instance();
    if (app == nullptr || vp->PlatformHandle == nullptr)
        return;

    HWND hwnd = static_cast<HWND>(vp->PlatformHandle);
    HDC  dc   = ::GetDC(hwnd);
    if (dc == nullptr)
        return;

    // ★★ 像素格式：**把主窗口 DC 上已经生效的那个格式号原样搬过来**
    //    （GetPixelFormat + DescribePixelFormat），不是"按描述符再 ChoosePixelFormat 一次"。
    //    理由：格式号必须**完全相同**，HGLRC 才肯在这个 DC 上 make current；
    //    而 ChoosePixelFormat 是"挑最接近的"，同一份描述符在不同 DC 上并不保证挑回同一个号
    //    —— 一旦挑岔就是 err=2000、整帧不画、窗口全黑。
    //
    //    ⚠ 判断"设过没有"问的是 **DC 自己**（GetPixelFormat 返回 0 = 没设过），
    //      不能记"处理过的 HWND 集合"—— HWND 会被 Windows **复用**，
    //      集合里的旧值会让一个新建的同号窗口被跳过，于是又黑回去。
    //      这样写还顺带自愈：窗口被重建（子窗口↔顶层窗口）后格式会自动补上。
    HDC       mainDc = app->mainDC();
    const int mainPf = (mainDc != nullptr) ? ::GetPixelFormat(mainDc) : 0;
    const int vpPf   = ::GetPixelFormat(dc);
    if (vpPf == 0)
    {
        PIXELFORMATDESCRIPTOR pfd = {};
        if (mainPf > 0)
            ::DescribePixelFormat(mainDc, mainPf, sizeof(pfd), &pfd);

        if (mainPf <= 0 || !::SetPixelFormat(dc, mainPf, &pfd))
        {
            if (vfailLogged().insert(hwnd).second)
            {
                char buf[192];
                std::snprintf(buf, sizeof(buf),
                              "★视口 像素格式设置失败 hwnd=%p pf=%d err=%lu（这会导致该窗口全黑）",
                              static_cast<void*>(hwnd), mainPf, ::GetLastError());
                ui::perf::note(buf);
            }
        }
    }
    else if (vpPf != mainPf && vfailLogged().insert(hwnd).second)
    {
        // SetPixelFormat 对一个窗口**只能成功一次**，设错了没法改 —— 只能报出来。
        char buf[192];
        std::snprintf(buf, sizeof(buf),
                      "★视口 像素格式号对不上 hwnd=%p 视口=%d 主窗口=%d（该窗口会全黑）",
                      static_cast<void*>(hwnd), vpPf, mainPf);
        ui::perf::note(buf);
    }

    HDC   prevDC = ::wglGetCurrentDC();
    HGLRC prevRC = ::wglGetCurrentContext();

    if (::wglMakeCurrent(dc, app->glrc()))
    {
        glViewport(0, 0, static_cast<int>(vp->Size.x), static_cast<int>(vp->Size.y));
        if (!(vp->Flags & ImGuiViewportFlags_NoRendererClear))
        {
            glClearColor(0.070f, 0.082f, 0.094f, 1.0f);   // 与主窗口同一个底色
            glClear(GL_COLOR_BUFFER_BIT);
        }
        ImGui_ImplOpenGL3_RenderDrawData(vp->DrawData);
        ::SwapBuffers(dc);
        vfailLogged().erase(hwnd);
    }
    else if (vfailLogged().insert(hwnd).second)
    {
        // ★ 把两个格式号都记下来：**它们不相等 = 找到真凶**（err=2000 就是这个意思）。
        //   2026-09-13 晚那次全黑，日志里正是这一行 err=2000；
        //   而罪魁是 makePixelFormat() 被写成了自递归、返回栈上的垃圾（被编译器优化掉）。
        char buf[224];
        std::snprintf(buf, sizeof(buf),
                      "★视口 wglMakeCurrent 失败 hwnd=%p err=%lu（该窗口会全黑）"
                      " 视口格式号=%d 主窗口格式号=%d",
                      static_cast<void*>(hwnd), ::GetLastError(), ::GetPixelFormat(dc), mainPf);
        ui::perf::note(buf);
    }

    ::wglMakeCurrent(prevDC, prevRC);   // ★ 切回主窗口
    ::ReleaseDC(hwnd, dc);
}

} // namespace

App::App() { s_inst_ = this; }

App::~App()
{
    pages_.clear();
    if (s_inst_ == this)
        s_inst_ = nullptr;
}

bool App::init(HINSTANCE hInst)
{
    hInst_ = hInst;

    // ★ 日志**第一件事**就清空：下面每一步都要记时，晚清会把前面的记录抹掉。
    //   为什么要按步记：用户反馈"开软件先一片白，然后才出进度条" ——
    //   白屏意味着**第一帧都还没画**，所以 SlowGuard / 整帧计时都用不上
    //   （它们从帧开始才计时）。只能按"步"量，看那几秒花在哪一步。
    ui::perf::reset();
    ui::perf::step("init 开始");

    if (!createWindow())
        return false;
    ui::perf::step("createWindow");
    if (!createDeviceGL())
    {
        cleanupDeviceGL();
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        return false;
    }

    ShowWindow(hwnd_, SW_SHOWDEFAULT);
    UpdateWindow(hwnd_);
    // ↑ 到这一行为止，窗口已经**显示出来但是白的** —— 用户看到的"一片白"就是这里开始的
    ui::perf::step("ShowWindow（此后窗口是白的）");

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    // ★ implot（统计图表）—— 用户 2026-09-14：「结果统计……可以参考 implot 加入一些
    //   饼状 或什么统计图表 或者直方图等等」，并且自己把源码放在
    //   ImPlot 源码目录。
    //   ⚠ 必须与 imgui **同一个上下文**：implot 直接 include "imgui.h"，
    //     两边的 ImGuiContext 是同一个（我们只 CreateContext 一次）。
    //   implot 1.1 起没有 NewFrame/Render 了 —— 直接在 ImGui 帧里 BeginPlot 即可。
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    // ★★ 多视口 + 停靠（用户 2026-09-13 第 4 条）：
    //   「我要看着运控页，看着画面调试，你这个架构，我看不了」
    //
    //   ViewportsEnable —— 拖出主窗口的 ImGui 窗口变成**真正的独立 OS 窗口**
    //     （可以移到第二个显示器）。页面内容**天然同步**：同一个进程同一份数据。
    //   DockingEnable   —— 同一窗口内也能拖拽停靠/浮动/分屏。
    //
    //   ⚠ 这两个 flag 只有 **docking 分支**才有（本工程 vendored 的 1.92.9b 正是
    //     该分支，`IMGUI_HAS_DOCK` 已定义）。换成主线版会编不过 —— 见改动记录。
    //   ⚠⚠ **ViewportsEnable 暂时不开**（2026-09-13 晚，测试机实测后撤下）。
    //     开了它之后「在新窗口中打开」拖出来的窗口**全黑** —— 根因不是我们的代码：
    //       `imgui_impl_opengl3.cpp:1180` 的 `ImGui_ImplOpenGL3_RenderWindow`
    //       **没有 `wglMakeCurrent` 切到视口窗口的 GL 上下文**，直接在当前上下文里画。
    //     GLFW 官方示例能跑，是因为 GLFW 后端替它切了上下文；
    //     **Win32 + OpenGL3 没有官方示例**，`imgui_impl_win32.cpp` 不碰 GL。
    //     于是视口窗口从没被画过，只剩那句 glClear 的黑底。
    //   → 要开它得自己做每视口的一套：设像素格式 → wglMakeCurrent → 画 →
    //     SwapBuffers(视口DC) → 切回主窗口（约 60 行 Win32/GL，且没人替你测过）。
    //   → **现在只开 DockingEnable**：独立页面会变成主窗口里**可拖拽/可浮动**的窗口
    //     （见 drawDetachedPages），仍然能"一边看运控一边看画面"，
    //     只是不能拖出主窗口/第二个显示器。要真独立窗口再走上面那条路。
    io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;   // ★ 真独立 OS 窗口（每视口的 GL 见 renderViewportWindow）
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;

    theme::apply();

    // 多视口配套：附属窗口用**不透明底色 + 方角**，与主窗口一致。
    // 这是 ImGui 官方 example 里的标准配方（imgui_impl_glfw/win32 的示例同样处理）——
    // 不设的话附属窗口背景是半透明的，叠在桌面上会透出后面的东西，很难看。
    if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable)
    {
        ImGuiStyle& style = ImGui::GetStyle();
        style.WindowRounding = 0.0f;
        style.Colors[ImGuiCol_WindowBg].w = 1.0f;
    }

    // ★★ 弹窗要**系统标题栏**（最大化 / 最小化 / 关闭那三个按钮）。
    //
    //   用户 2026-09-14：「这些页为什么没有最大化这个右上角？」
    //   根因是 **imgui 1.92.9 的默认值变了** —— imgui.cpp:1726
    //     `ConfigViewportsNoDecoration = true;`
    //   它一为真，ImGui 就给每个附属视口打上 `ImGuiViewportFlags_NoDecoration`
    //   （imgui.cpp:17634），Win32 后端于是只建 `WS_POPUP` —— **一个系统按钮都没有**，
    //   只剩 ImGui 自己画的那个 ✕。
    //   ⚠ 这一条也是**升级之后才变的**（与输入框那条同源：imgui 1.91.8 → 1.92.9b）。
    //
    //   ⚠ ImGui 自己的注释提醒过：开系统边框"可能在 OS 层面带来后续问题
    //     （比如最小窗口尺寸）"。对我们这种"页面搬进弹窗"的用法，
    //     能最大化是刚需（算法页那张类别过滤表本来就要大窗口），所以打开。
    io.ConfigViewportsNoDecoration = false;

    // 中文字体。ImGui 1.92 起字形按需光栅化，这里只给范围作提示；
    // 拿不到字体则退回内置字体（会显示成方块，但不崩）。
    const ImWchar* cjk = io.Fonts->GetGlyphRangesChineseFull();
    fontUi_ = io.Fonts->AddFontFromFileTTF(kFontUi, 17.0f, nullptr, cjk);
    if (!fontUi_)
        fontUi_ = io.Fonts->AddFontDefault();

    // 导航与标题用更大字号（用户反馈原来的按钮/字太小）
    fontNav_ = io.Fonts->AddFontFromFileTTF(kFontUi, 20.0f, nullptr, cjk);
    if (!fontNav_)
        fontNav_ = fontUi_;

    fontTitle_ = io.Fonts->AddFontFromFileTTF(kFontUi, 24.0f, nullptr, cjk);
    if (!fontTitle_)
        fontTitle_ = fontNav_;

    // ★ 超大号：只给运行页的 NG/OK 结论文案（用户：「NG 红色、OK 绿色、字体大一点」）
    fontBig_ = io.Fonts->AddFontFromFileTTF(kFontUi, 46.0f, nullptr, cjk);
    if (!fontBig_)
        fontBig_ = fontTitle_;

    ImFontConfig monoCfg;
    monoCfg.MergeMode = false;
    fontMono_ = io.Fonts->AddFontFromFileTTF(kFontMono, 14.0f, &monoCfg,
                                             io.Fonts->GetGlyphRangesDefault());
    if (!fontMono_)
        fontMono_ = fontUi_;

    // ★★ 数码管字体：只给运控页实时状态那排大数字用。
    //
    //   用户 2026-09-13：「实时状态…字体类似数字 LCD 那种形态」——
    //   所以用 DSEG7 Classic（真 7 段），不是普通等宽。
    //   字体在 res/fonts/lcd.ttf，构建时由 CMake POST_BUILD 拷到 exe 旁，
    //   **deploy.bat 也要跟着推**（否则 测试机上会静默退回下面那一档）。
    //
    //   ⚠ 回退链：exe 旁 fonts/lcd.ttf → 系统 Consolas → 上一档中文字体。
    //     任何一环失败都不崩，但**现场看不出来**（只是不够"数码管"），
    //     所以下面记一行日志 —— 部署后核对这条就知道到底加载到哪一档了。
    //   ⚠ 只给数字：DSEG7 **没有汉字**，中文标签必须继续用 fontUi_。
    fontLcd_ = io.Fonts->AddFontFromFileTTF(exeSideFont("lcd.ttf").c_str(), 64.0f, nullptr,
                                            io.Fonts->GetGlyphRangesDefault());
    if (fontLcd_)
    {
        ui::perf::note("[字体] 数码管字体已加载：fonts/lcd.ttf（DSEG7）");
    }
    else
    {
        fontLcd_ = io.Fonts->AddFontFromFileTTF(kFontMono, 64.0f, nullptr,
                                                io.Fonts->GetGlyphRangesDefault());
        ui::perf::note("[字体] ★ fonts/lcd.ttf 没读到，数码管退回 Consolas —— 检查部署是否漏推 fonts/");
    }
    if (!fontLcd_)
        fontLcd_ = fontBig_;

    ui::perf::step("字体（5 个）");

    if (!ImGui_ImplWin32_Init(hwnd_))
        return false;
    if (!ImGui_ImplOpenGL3_Init("#version 130"))
        return false;
    // ★★ 把后端的视口渲染函数换成我们自己的（它不做 wglMakeCurrent，见那里的说明）。
    //   必须在 ImGui_ImplOpenGL3_Init 之后 —— 后端是在 Init 里注册自己那个的。
    ImGui::GetPlatformIO().Renderer_RenderWindow = renderViewportWindow;
    ui::perf::step("ImGui 后端初始化");

    buildPages();
    ui::perf::step("buildPages");

    // 运控走**独立子进程**（同一个 EXE + --motion-host，见 src/main.cpp 的分流）。
    // 为什么在这里打开而不是在 MotionClient 里默认打开：
    //   子进程是"再拉一份本 EXE"，只有在能识别 --motion-host 的程序里才成立。
    //   测试 exe（test_core/test_rules）的 main() 不认识这个参数，默认打开会让它们
    //   把自己再拉一份、并行跑一遍测试。所以由**应用层**显式打开，测试自己决定。
    Runtime::get().motion().setSpawnChild(true);
    // ★ 子进程握手**不在这儿做** —— 挪到后台启动线程（runStartupWork）里。
    //   `ensureConnected()` 是 CreateProcess + 三条管道握手，超时给到 3 秒；
    //   放在 init 里就是"窗口已经显示出来、但被它挡住 3 秒不画一帧" ——
    //   用户看到的就是"开软件一片白"。
    //   它本来也不是非在出帧前做完不可：视觉链路不因为运控没连上就停。

    // 只算配置路径（一条 GetModuleFileNameA，微秒级）；
    // **真正的 loadConfig 挪到后台启动线程**。
    //
    // ★ 为什么：loadConfig 结尾会 rebuild()，而真机模式下 rebuild 就是
    //   **打开全部相机** —— 实测这一步 **4578ms**。
    //   它原来排在 ShowWindow 之后，于是窗口已经显示出来了、却被它挡住 4.6 秒
    //   不画一帧，用户看到的就是"开软件一片白，然后才出进度条"。
    //   开机阶段界面本来就不画页面（只画进度浮层），推迟它没有任何影响。
    {
        char exePath[MAX_PATH * 2] = {};
        ::GetModuleFileNameA(nullptr, exePath, static_cast<DWORD>(sizeof(exePath)));
        std::string dir(exePath);
        // ★★ 必须**同时**找正反斜杠：GetModuleFileNameA 给的是反斜杠路径，
        //    只写 "/" 的话 find_last_of 返回 npos，dir 会保持**整个 exe 路径** ——
        //    于是 configPath_ 变成 "D:...\imgui_rf.exe/imgui_rf.xml"（在文件底下建目录），
        //    save/load 全失败 → **每次启动都回默认值**。
        //    2026-09-12 就是这一行（我改这段时把 "\/" 简化成了 "/"）造成
        //    "保存参数没生效" 和 "开机自动初始化打勾不记得" 两个现象。
        const size_t slash = dir.find_last_of("/\\");
        if (slash != std::string::npos)
            dir = dir.substr(0, slash);
        exeDir_     = dir;                 // 产品文件夹挂在 exe 旁边
        configPath_ = dir + "/imgui_rf.xml";   // 旧单一配置（仅迁移用，见下）
        // 把路径本身记进日志 —— 这类"路径算错了"的问题光看现象永远想不到，
        // 记一行就一眼看得出来。
        ui::perf::note(("[启动] 配置文件：" + configPath_).c_str());

        // 一次性迁移：老的 imgui_rf.ini 还在、新的 .xml 还没有 → 读一次旧格式，
        // 立刻按新格式存出来。用户明确「不能用 ini 格式」，所以只读这一次、
        // 之后不再碰它（旧文件也不删，留着当备份）。
        {
            const std::string legacy = dir + "/imgui_rf.ini";
            std::FILE* hasNew = std::fopen(sysPath(configPath_).c_str(), "rb");
            if (hasNew == nullptr)
            {
                std::FILE* hasOld = std::fopen(sysPath(legacy).c_str(), "rb");
                if (hasOld != nullptr)
                {
                    std::fclose(hasOld);
                    ini::Document d;
                    if (ini::loadLegacyIni(legacy, d))
                    {
                        ini::save(configPath_, d);
                        ui::perf::note("[启动] 已把旧 imgui_rf.ini 迁移成 imgui_rf.xml");
                    }
                }
            }
            else
            {
                std::fclose(hasNew);
            }
        }
    }

    // ★★ 一次性：把**旧写法**写坏的产品目录名改回正确中文（2026-09-15）。
    //   必须**赶在 loadAppSettings 之前** —— 它要按产品名去 `GetFileAttributesA`，
    //   目录名没改回来的话会认不出旧产品（看着像"产品没了"）。
    migrateLegacyProductNames();

    // 软件级设置（含"开机自动初始化"开关）—— 必须赶在后台线程**之前**读，
    // 因为那个线程要用这个开关决定要不要自动初始化。
    loadAppSettings();
    // ★ 开机的慢事**丢到后台线程**去做，界面立刻能出帧、画进度条。
    //   用户 2026-09-12：「打开软件，你得有个进度条，不然开机感觉卡死那样子」。
    //   实测第一帧 5284ms（枚举相机 + 自动初始化里的开相机/载 TensorRT/开板卡），
    //   而窗口此时**已经显示出来了**却几秒不响应 —— 操作员看到的就是"卡死"。
    //
    //   ⚠⚠ 这一句**曾经被我误删过**（做索引式块替换时，它正好在 return true 前面），
    //      后果是线程根本没起来 → startupDone_ 永远 false → 界面**一直停在进度浮层**。
    //      以后动 init 末尾这段要格外小心。
    startupStage_.store(1);
    startupDone_.store(false);
    startupFailed_.store(false);
    startupTh_ = std::thread(&App::runStartupWork, this);
    return true;
}

// 后台线程：开机的慢事都在这儿做。界面那边只读 startupStage_ 画进度条。
void App::runStartupWork()
{
    // ★★★ **第一步：加密狗（许可）**。没有它**什么都不做** —— 不开相机、不开板卡、
    //   不连运控：既省时间，也避免"无授权却已经动了硬件"。
    //   用户 2026-09-15：「打开软件，如果没有加密狗就提示」→ 提示框里有「重试」
    //   （插好狗点一下就能继续）和「退出」。
    {
        // ★ **让它看得见**（用户 2026-09-15：「我怎么没有看见」）——
        //   母工程那边是有这一步的（`StartupProgressStep("许可与加密狗检查")`），
        //   我们原来只在日志里记，界面上**成功时一个字都不显示** ✗。
        {
            std::lock_guard<std::mutex> lk(startupMtx_);
            startupMsg_ = "许可与加密狗检查…";
        }
        std::string why;
        if (!donglePresent(&why))
        {
            // ★★★ **没有加密狗 → 提示 + 直接退出**（用户 2026-09-15 定死）：
            //    「没有加密狗，那提示没有加密狗，**连界面什么都初始化等等都不能进入，直接退出**」
            //    → 不开相机/板卡/运控，也不进界面：**Win32 模态框提示完就退进程**。
            //    母工程同一条：QMessageBox 提示后 `exit(-1)`。
            //    ⚠ 这里用 `ExitProcess` 而**不是**走 `beginExit()`/`shutdown()`：
            //      那是"分步释放"那条路，里面有 GL 上下文/页面的拆解 —— 那些必须在
            //      **主线程**做，而这里是**启动线程**，跨线程拆 GL 会崩。直接退最干净。
            coreLog(("★[加密狗] " + why + " —— **直接退出**（不进界面、不开硬件）").c_str());
            ::MessageBoxW(hwnd_,
                          L"没有检测到加密狗！\n\n软件无法启动，请插入加密狗后重新打开。",
                          L"警告", MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
            ::ExitProcess(1);
        }
        else
        {
            coreLog("[加密狗] 已检测到，许可正常");
            setStatus("许可与加密狗检查：✓ 已检测到");
        }
        startDongleWatch();                // 运行中每 10 秒巡检（拔掉 → 只弹提示）
    }

    {
        std::lock_guard<std::mutex> lk(startupMtx_);
        startupMsg_ = "连接运控卡…";
    }
    startupStage_.store(2);
    // 运控子进程：起进程 + 三条管道握手（超时 3 秒）。放这儿不挡出帧。
    Runtime::get().motion().ensureConnected();

    {
        std::lock_guard<std::mutex> lk(startupMtx_);
        startupMsg_ = "扫描相机…";
    }
    // ① 先枚举：这样下面 loadConfig → rebuild 打开相机时，能按枚举结果认领名字
    //    （配置里可能是 SYN-1 那种合成占位名，见 runtime.cpp 的 rebuild）。
    Runtime::get().scanCamerasOnce();
    ui::perf::step("后台/扫描相机");

    // ② 读配置。**这一步会 rebuild → 打开全部相机**，实测 4.6 秒 ——
    //    正是原来"开机白屏"的真凶。现在它在后台跑，界面照常出帧画进度条。
    {
        std::lock_guard<std::mutex> lk(startupMtx_);
        startupMsg_ = "打开相机…";
    }
    startupStage_.store(3);
    // ★ 从**产品目录**读三份（相机/算法/运控各一个 xml）。
    //   用户 2026-09-12：「整体是跟着产品名称/项目名走的，独立文件夹，
    //   每一页的保存写他自己的 xml 参数」。
    {
        const std::string dir = productDir();
        Runtime::get().setImageSaveProjectName(productName_);
        const bool okCam = Runtime::get().loadConfig(dir + "/camera.xml",    Runtime::CfgCamera);
        /*                   */ Runtime::get().loadConfig(dir + "/algorithm.xml", Runtime::CfgAlgorithm);
        /*                   */ Runtime::get().loadConfig(dir + "/motion.xml",    Runtime::CfgMotion);
        // ★ 统计的持久化文件（按产品）。放在读配置之后 —— 这时 productName_ 已定。
        Runtime::get().setStatsFile(dir + "/stats.xml");
        // ★ 三份都读完再读 ROI 底图：先拿到配置里的 baseImageRef，再按它找 PNG。
        //   顺序反了会被后读的配置覆盖掉（这个工程已经吃过"三份配置互相碾压"的账）。
        Runtime::get().loadAlgorithmBaseImages(dir, nullptr);

        // ★★ 配置读完了 → **无条件把模型这一级建起来**（用户 2026-09-15：
        //    「如果没有相机，那**算法也要构建好** —— 不能因为没有相机，算法就不能用」）。
        //    以前建检测器只发生在「初始化/就绪」里，而那一整步被
        //    `autoinit` 开关控制着（默认关）—— 于是**没点初始化 = 模型根本没载**，
        //    算法页看到的一直是「未加载」/（以前是那句假的）「模型已加载」。
        //    放这儿之后：开软件 → 算法就已经就绪，跟有没有相机、有没有板卡无关。
        Runtime::get().prepareDetectorsNow();

        if (!okCam)
        {
            // 产品目录里还没有相机配置：可能是第一次跑，也可能只是从旧版升上来。
            // 先试一次**旧版单一文件**的迁移（imgui_rf.xml / imgui_rf.ini），
            // 都没有才建兜底台架。
            bool migrated = Runtime::get().loadConfig(configPath_, Runtime::CfgCamera);
            if (!migrated)
                migrated = Runtime::get().loadConfig(configPath_, Runtime::CfgAll);
            // 新产品目录下不存在旧配置也正常 —— 这条分支无所谓底图

            if (migrated)
            {
                ui::perf::note("[启动] 已把旧的单一配置迁移到产品目录");
                saveAllPages();          // 立刻按新结构落盘
            }
            else
            {
                // ★ **按实际扫到的相机数建**，不要死记 5 个。
                //   用户 2026-09-12：「我这个软件是兼容未知个相机的，
                //   为什么有些地方还死记是 5 个」。
                //   开机已经先枚举过一遍（scanCamerasOnce），这里直接用那个结果 ——
                //   现场 4 台就建 4 台，不要再凭空多出一台空相机。
                int n = 0;
                for (const char* v : {"海康", "度申"})
                {
                    const std::vector<std::string>& devs =
                        Runtime::get().availableCameras(v, false);
                    n += static_cast<int>(devs.size());
                }
                if (n <= 0)
                    n = Runtime::kDefaultCameraCount;   // 一台都没扫到才退回兜底值
                Runtime::get().buildDefaultRig(n);
                ui::perf::note(("[启动] 产品目录没有相机配置，按实扫到的台数建台架：" +
                                std::to_string(n) + " 台")
                                   .c_str());
            }
        }
    }
    ui::perf::step("后台/读配置+开相机");

    const bool autoInit = Runtime::get().autoInitOnStart();
    if (autoInit)
    {
        {
            std::lock_guard<std::mutex> lk(startupMtx_);
            startupMsg_ = "加载相机 / 模型 / 参数 / 运控卡…";
        }
        startupStage_.store(3);
        std::string note;
        const bool ok = Runtime::get().initializeAll(&note);
        std::lock_guard<std::mutex> lk(startupMtx_);
        startupResult_ = std::string(ok ? "就绪  " : "未完全就绪  ") + note;
    }
    else
    {
        std::lock_guard<std::mutex> lk(startupMtx_);
        startupMsg_ = "已扫描相机（未开启开机自动初始化）";
    }

    startupStage_.store(9);      // 9 = 完成
    startupDone_.store(true);
}

// 开机的进度浮层：拍在页面之上，直到后台那几件慢事做完。
void App::drawStartupOverlay()
{
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 center = ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f,
                                 vp->WorkPos.y + vp->WorkSize.y * 0.5f);
    ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(560, 0), ImGuiCond_Always);
    ImGui::Begin("##startup", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                 ImGuiWindowFlags_NoSavedSettings);

    ImGui::PushFont(fontTitle_);
    ImGui::TextUnformatted("元井AI光学筛选机");
    ImGui::PopFont();
    ImGui::Separator();

    const int stage = startupStage_.load();
    std::string msg;
    {
        std::lock_guard<std::mutex> lk(startupMtx_);
        msg = startupMsg_;
    }
    ImGui::TextUnformatted(stage >= 9 ? "启动完成" : "正在启动…");
    ImGui::Dummy(ImVec2(0, 4));
    // 进度条：分三段（扫描相机 / 初始化 / 完成）
    const float frac = (stage >= 9) ? 1.0f : (stage <= 1 ? 0.05f : (stage == 2 ? 0.35f : 0.7f));
    ImGui::ProgressBar(frac, ImVec2(-1, 24));

    ImGui::Dummy(ImVec2(0, 4));
    ImGui::TextDisabled("%s", msg.c_str());
    if (stage >= 9)
    {
        std::lock_guard<std::mutex> lk(startupMtx_);
        if (!startupResult_.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
            ImGui::TextWrapped("%s", startupResult_.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::TextDisabled("（正在进入主界面…）");
    }
    ImGui::End();
}

void App::buildPages()
{
    pages_.push_back(std::make_unique<HomePage>());
    pages_.push_back(std::make_unique<RunPage>());
    pages_.push_back(std::make_unique<ProductPage>());
    // 注：2026-09-12 曾把产品管理并进主页，同一天又拆回来了 —— 用户实测：
    //   并进去之后主页没有滚动条、底下那节被挤没。
    //   根因是产品那两块用的是 `BeginChild(..., ImVec2(300,0))` / `ImVec2(0,0)`，
    //   **高度 0 = 占满剩余空间**；嵌进可滚动区里会把这个"剩余"吃光，
    //   于是 ImGui 认为内容刚好装得下、不出滚动条，而上面几节已经把空间占满了。
    //   要再合并的话，得先给那两个子窗口**显式高度**。
    pages_.push_back(std::make_unique<CameraPage>());
    pages_.push_back(std::make_unique<AlgorithmPage>());
    pages_.push_back(std::make_unique<MotionPage>());
    pages_.push_back(std::make_unique<StatsPage>());
    // ★ 「测试」页（2026-09-15）—— 不接相机、不接板卡，单独把算法跑起来。
    //   ⚠ **刻意不加进 `isMainAreaPage`** → 它走**独立弹窗**：
    //     ① 内容区一次只能显示一页，而测试页天生要"一边看运行画面一边测"；
    //     ② 加进去会撞上既有的导航高亮 bug（nav 的高亮判据对不上）。
    //   导航项是从 pages_ 现推出来的（nav.cpp），所以**不用改 nav.cpp**。
    pages_.push_back(std::make_unique<TestPage>());

    // ★ 开机**先显示运行页**（用户 2026-09-12：「以后打开软件，要最先显示的是运行页」）。
    //   开软件第一眼要看到的是画面和 NG/OK，不是主页。
    //   按 id 找而不是写死下标 —— 上面这些页面的顺序以后还可能调。
    current_ = 0;
    for (int i = 0; i < static_cast<int>(pages_.size()); ++i)
    {
        if (std::strcmp(pages_[static_cast<size_t>(i)]->id(), "run") == 0)
        {
            current_ = i;
            break;
        }
    }
}

int App::run()
{
    while (!quit_)
    {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0U, 0U, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT)
                quit_ = true;
        }
        if (quit_)
            break;

        // ★ 整帧计时（含 GL 提交/交换）。这是最后一道保险：
        //   页面内的 SlowGuard 只能量到"函数正常返回"的耗时；
        //   万一某处**卡住不返回**，它的析构永远不执行，就什么都记不到。
        //   而这一行在**帧开始时**就记下了，卡死时它会是日志里最后一条。
        const double frameT0 = ImGui::GetTime();

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        // ★★★ 输入框（数字 + 文本）一律**边打边生效**。
        //   起因：2026-09-15 用户报「拍照脉冲点的设置位置那一行改了存不住」。
        //
        //   背景是 imgui 1.92.9 的一次**行为变更**（`thirdparty/.../imgui.h:1306` 原文）：
        //     「Since 1.92.9 (July 2026), ImGuiItemFlags_LiveEditOnInputScalar is OFF
        //        by default. In prior version it was ON for everything.」
        //   关掉之后，`InputScalar / InputInt / DragXxx / SliderXxx` 在**敲键盘**时
        //   **不回写绑定的变量**，只在"校验 / Tab 走 / 失去激活"的那一刻才写回
        //   （`imgui_widgets.cpp` 的 InputScalar 里那句
        //     `if (g.DeactivatedItemData.ID == g.LastItemData.ID)`）。
        //
        //   ⚠ 单看这一条还不算 bug —— 真正出事的是**同一帧里的先后顺序**：
        //     工具条上的「应用 / 保存参数」画在表格**前面**，所以同一帧里
        //     按钮先跑、控件后跑。用户敲完数字**直接点保存**时：
        //       ① 按钮 → pushDraftsToRuntime() 读到的还是**旧值** → 写进 xml；
        //       ② 同一帧稍后，输入框才因为"失去激活"把新值写进草稿 —— **太晚了**。
        //     现象就是：**屏幕上是对的，存进 xml 的是旧的，重开软件又变回去**。
        //
        //   ★ 用户 2026-09-15 报的正是这条：「拍照脉冲点的**设置位置那一行**，
        //     我修改了还是没有保存」。那张表里**只有这一行**直接调了
        //     `ImGui::InputScalar`，绕过了 `ui::inputInt / ui::inputDouble`
        //     —— 而那几个包装器**自己会 push 这个 flag**（见 ui_common.h）。
        //     所以同一张表的「延时」「触发个数」都存得住，唯独这一行存不住。
        //     **不是存盘代码的问题，是这一行的控件比别的行少了一句话。**
        //
        //   修法：整帧打开这个 flag，恢复 1.92.9 之前的语义 ——
        //   与 `ui::` 那几个包装器口径一致，也省得将来再加控件时又漏一个。
        //
        //   ★ **文本输入是同一个病**（2026-09-15 一起修）：
        //     `InputText` 的开关叫 `LiveEditOnInputText`，默认同样是关的，
        //     文本也只在"提交"那一刻才交给用户缓冲区
        //     （`imgui_widgets.cpp:4607 InputTextDeactivateHook()` →
        //       `:5443` 那句"reapplying final data on deactivation"）。
        //     **会不会中招，看"按钮和输入框谁先画"**：
        //       · 按钮画在**输入框前面** —— 本工程多数设置页就是这个版式
        //         （顶部一条「保存参数」在上、参数表格在下）→ 按钮先读，
        //         读到的**还是旧文本** ✗；
        //       · 按钮画在**输入框后面**（比如产品页的「新建」）→ 输入框自己会在
        //         同一帧发现"点到别处"并把文本交出来（`imgui_widgets.cpp:4989`
        //         "Release focus when we click outside"）→ 这一种**不中招**。
        //     ⚠ 但"哪种中招"取决于 imgui 内部的失活时机 —— 不是我们能控的东西
        //       （换个控件写法、升个版本就会变）。所以不逐处去推，统一按
        //       "边打边生效"处理，规则只有一条：**控件随时把值交出来**。
        //
        //     本工程的文本输入一共 6 处，逐一核过：两处是只读（`BeginDisabled`）、
        //     一处要求回车（`EnterReturnsTrue`）、其余三处只是把字符串拷进字段
        //     （类别名 / ROI 名 / 新产品名），**没有一处"边打边触发动作"**，
        //     所以整帧打开是安全的。
        //     ⚠ 将来若加"文本一变就触发重活"的输入（重载模型之类），
        //       要么别走这个全局开关，要么把重活挂到提交/按钮上。
        //
        //   （上一版注释写的是"文本类保持原样，它们本来就该等用户打完再算" ——
        //    那句话在**有保存按钮**的界面上站不住：等它"打完"的时机由 imgui 内部定，
        //    而按钮读值的时机由绘制顺序定，两者对不上就是**静默存旧值**。）
        ImGui::PushItemFlag(ImGuiItemFlags_LiveEditOnInput, true);

        // ---- 根布局：标题条 / 左侧导航 / 内容区 / 状态条 ----
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::Begin("##yj_root", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNavFocus);
        ImGui::PopStyleVar();

        drawNav(kNavWidth);

        ImGui::SameLine(0.0f, 0.0f);
        ImGui::BeginChild("##yj_content", ImVec2(0, -kStatusHeight), ImGuiChildFlags_None);
        // ★ 开机期间：后台线程在做慢事（扫相机/开相机/载模型/开板卡），
        //   这边照常出帧、画进度浮层 —— 窗口不再是"几秒不动"的样子。
        //   启动阶段**不画页面**，所以后台动 Runtime 与界面读 Runtime 不会撞。
        const bool starting = !startupDone_.load();
        if (exiting_)
        {
            // ★ 退出期间**不画业务页面**。运行页会去读 Runtime
            //   （pipeline()/cameraCount()/stats()），而 Runtime 正在被一步步拆掉
            //   —— 读了就是踩已经释放的内存。所以这里只画退出浮层。
            drawExitOverlay();
        }
        else if (starting)
        {
            drawStartupOverlay();
        }
        // ★★ 内容区画的是「**留在主体窗口的那几页**」——run / product / home
        //   （见 isMainAreaPage）：点导航 = 在内容区里互相切。
        //   其余各页不嵌在这里，而是走 drawDetachedPages() 变成**独立的弹出窗口**
        //   （导航项点击 = 显示/隐藏）。
        //   用户 2026-09-13 晚：「运行画面 也在主体窗口，这个不要变」；
        //   2026-09-14：「主页也不要单独弹窗，要放回主体」。
        else if (contentPageIndex() >= 0)
        {
            ImGui::PushFont(fontUi_);
            // 慢帧记录：哪个页面整帧超过 50ms 就写进 ui_perf.log（见 ui_common.h）
            {
                const int ci = contentPageIndex();
                const char* ptitle = pages_[static_cast<size_t>(ci)]->title();
                // ★ **绘制之前**先记一行"正在画哪一页"。
                //   万一这页里卡死不返回，SlowGuard 的析构永远不会跑（什么都不会记），
                //   但这一行已经在盘上了 —— 日志最后一条就是挂在哪页。
                if (ci != lastLoggedPage_)
                {
                    std::string line = "切到页面: ";
                    line += ptitle;
                    ui::perf::note(line.c_str());
                    // ★ 同时告诉崩溃处理器"现在在哪一页" —— 闪退时那一行会写进
                    //   `ui_perf_fatal.log`（用户 2026-09-23 报的正是"切到运行画面就闪退"）。
                    yj::setCrashPageName(ptitle);
                    lastLoggedPage_ = ci;
                }
                ui::SlowGuard sg(ptitle);
                pages_[static_cast<size_t>(ci)]->draw();
            }
            ImGui::PopFont();
        }
        ImGui::EndChild();

        drawStatusBar(kStatusHeight);

        // ★★ 点 X 的确认框（机器还在动时才弹）。
        //   ⚠ **必须画在某个窗口里面** —— `ImGui::OpenPopup` / `BeginPopupModal`
        //     要用当前窗口的 ID 栈算 popup 的 ID；在顶层（所有 End() 之后、
        //     没有 current window）调用的话 ID 算不出来，**弹框根本不出现**
        //     （2026-09-14 本地验证时实测：窗口没退、但也没弹框）。
        //   ⚠ 也不能放到 `drawDetachedPages()` 之后 —— 那里同样已经没有当前窗口。
        drawCloseConfirm();

        // ★★ 加密狗：运行中被拔掉 → **只弹提示，不停机、不碰任何运控**。
        //   用户 2026-09-15 定死：「提示，**不停机**，加密狗**不能影响任何运控**，只是弹出提示」。
        //   → 这里**不调 stopRun()**、不碰 motion：产线照常跑，只在画面上提醒。
        if (dongleLost() && !dongleStopDone_)
        {
            dongleStopDone_ = true;         // 这一拍只做"把提示弹出来"这件事
            dongleModalShown_ = false;
            setStatus("★ 加密狗被拔出 —— 只提示，不影响运行");
        }
        else if (!dongleLost() && dongleStopDone_)
        {
            dongleStopDone_ = false;        // 插回来了
        }
        drawDongleModal();

        ImGui::End();

        // ★★ 独立窗口的页面（多视口）—— 见 isPageDetached 的说明。
        //   放在主窗口 End() 之后：它们是**各自独立的顶层窗口**，不属于主窗口。
        //   首个画它们的帧，imgui 会把它们甩出主窗口变成一个真正的 OS 窗口。
        drawDetachedPages();

        {
            const double frameMs = (ImGui::GetTime() - frameT0) * 1000.0;
            static double lastFrameLog = -1e9;
            // 只在明显掉帧时记，且 1 秒内最多一条 —— 免得日志被刷爆
            if (frameMs >= 100.0 && (ImGui::GetTime() - lastFrameLog) > 1.0)
            {
                lastFrameLog = ImGui::GetTime();
                char buf[160];
                std::snprintf(buf, sizeof(buf), "整帧 %.0f ms（页面=%s，帧号=%llu）", frameMs,
                              (current_ >= 0 && current_ < static_cast<int>(pages_.size()))
                                  ? pages_[static_cast<size_t>(current_)]->title() : "?",
                              static_cast<unsigned long long>(frameSeq_++));
                ui::perf::note(buf);
            }
        }

        // 聚合器线程发现同步失败时只挂标志，真正的停机在这里做
        // （在聚合器线程里 join 自己会死锁）。
        if (!exiting_)
        {
            std::string reason;
            if (Runtime::get().takeStopRequest(reason))
            {
                // ★ 真停，不是只写一句话。
                //   原来这里只有 setStatus —— 状态栏写着"已停机"，实际相机还在跑、
                //   统计队列还在灌，最后整条线卡在背压上（聚合器 latch 后不再消费）。
                Runtime::get().stopRun();
                setStatus("已请求正常停机：" + reason);
            }
        }

        // 主界面帧号 +1：宿主进程的应急窗口靠它区分"主程序进程死了"（心跳断）
        // 和"主程序还在但界面卡死"（心跳在、帧号不动）。放在这一帧的末尾，
        // 表示"这一帧真的画完了" —— 放开头的话，卡在渲染里也会算成活着。
        // 退出期间不发：那会儿运控已经断开了，再戳没有意义。
        if (!exiting_)
        {
            Runtime::get().motion().pokeUi();
            // ★ 板卡计数累计：**挂在渲染循环上、不挂在运控页上** ——
            //   页面没开的时候也要攒，否则"看着别的页跑了一轮"就白丢了。
            //   见 Runtime::boardTotals() 的说明（用户 2026-09-14 要的"累计行"）。
            Runtime::get().pollBoardTotals();
            // ★ 统计的节流落盘：**脏了才写 + 距上次 ≥60 秒**（见 Runtime::serviceStatsAutosave）。
            //   产线在跑时最多一分钟一次；闲着一次都不写。
            Runtime::get().serviceStatsAutosave();
            // ★ 「停止」第二段的收尾：等板卡的延时停机真到点（轴停了），
            //   才拆视觉链路。在那之前**照常拍照/判定/吹气**（在途的料要走完）。
            //   见 Runtime::stopRun / serviceStopping 的说明。
            Runtime::get().serviceStopping();
        }

        // 对应 NewFrame 之后那次 PushItemFlag（整帧"边打边生效"）。
        // ⚠ 这一对**必须**成对：flag 栈是 per-context 的，漏 pop 会一直留在栈上。
        //   本帧从 NewFrame 到这里没有一处 break/continue，所以是配平的。
        ImGui::PopItemFlag();

        // ---- 提交 ----
        ImGui::Render();
        renderFrame();

        // ★ 分步退出：**呈现之后**才执行这一步。
        //   屏幕此刻显示的正是这一步的文案，所以哪怕它阻塞几秒，
        //   用户看到的也是"正在停相机…"而不是一片没人应答的死界面。
        if (exiting_ && runOneExitStep())
            quit_ = true;
    }
    return 0;
}

void App::drawNav(float width)
{
    nav::draw(*this, width);
}

void App::drawStatusBar(float height)
{
    ImGui::BeginChild("##yj_status", ImVec2(0, height), ImGuiChildFlags_None);
    ImGui::PushFont(fontMono_);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(status_.c_str());
    ImGui::PopFont();
    ImGui::EndChild();
}

namespace {
// 哪几页是"**留在主体窗口**"的（导航点击 = 在它们之间切换内容区）。
//   用户 2026-09-13 晚：「运行画面 也在主体窗口，这个不要变」
//                    「产品管理不用独立，也要主体窗口原来一样」
// 其余页（相机/算法/运控/统计）= 点导航开**独立窗口**。
bool isMainAreaPage(const char* id)
{
    // 用户 2026-09-13 晚：「运行画面 也在主体窗口，这个不要变」「产品管理不用独立」
    // 用户 2026-09-14：「**主页也不要单独弹窗，要放回主体**」
    // → 这三页点导航 = **在内容区里互相切**；其余各页（相机/算法/运控/统计）才开弹窗。
    return std::strcmp(id, "run")     == 0 ||
           std::strcmp(id, "product") == 0 ||
           std::strcmp(id, "home")    == 0;
}
} // namespace

int App::contentPageIndex()
{
    // 惰性求值一次：默认内容是「运行画面」（页面表建好后不会再变）。
    if (contentIdx_ < 0)
    {
        for (int i = 0; i < static_cast<int>(pages_.size()); ++i)
        {
            if (std::strcmp(pages_[static_cast<size_t>(i)]->id(), "run") == 0)
            {
                contentIdx_ = i;
                break;
            }
        }
    }
    return contentIdx_;
}

// ★★ 导航项点击的语义，2026-09-13 晚按用户要求改了：
//     「或者 相机 运控 算法 报表 的窗口 都做成独立的弹窗，不要嵌入在主体窗口，
//       导航只是点击 显示 他们而已」
//
//   旧语义：切当前页（内容区跟着换）。
//   新语义：
//     · 内容区**固定**是运行画面（见 contentPageIndex）—— 用户：「这个不要变」
//     · 点其它页 = **显示/隐藏那一页的弹窗**（可同时开多个）
//     · 点运行画面 = 什么都不用做（它一直在内容区里）
void App::switchPage(int index)
{
    if (index < 0 || index >= static_cast<int>(pages_.size()))
        return;
    // 「主体窗口的那几页」= 在内容区里互相切（不弹窗）
    if (isMainAreaPage(pages_[static_cast<size_t>(index)]->id()))
    {
        if (index == contentIdx_)
            return;
        pages_[static_cast<size_t>(contentIdx_)]->onDeactivated();
        contentIdx_ = index;
        pages_[static_cast<size_t>(index)]->onActivated();
        return;
    }

    const bool on = !isPageDetached(index);
    setPageDetached(index, on);
    // 弹窗打开时通知页面激活（进页面要拉草稿等），关掉时通知离开。
    // ⚠ 这里不能再用 current_ 那套切页逻辑 —— 内容区已经不跟着 index 走了。
    if (on)
        pages_[static_cast<size_t>(index)]->onActivated();
    else
        pages_[static_cast<size_t>(index)]->onDeactivated();
}

bool App::switchPageById(const char* id)
{
    if (id == nullptr)
        return false;
    for (int i = 0; i < static_cast<int>(pages_.size()); ++i)
    {
        if (std::strcmp(pages_[static_cast<size_t>(i)]->id(), id) == 0)
        {
            switchPage(i);
            return true;
        }
    }
    return false;
}

void App::renderFrame()
{
    ImGuiIO& io = ImGui::GetIO();
    glViewport(0, 0, static_cast<int>(io.DisplaySize.x), static_cast<int>(io.DisplaySize.y));
    glClearColor(0.070f, 0.082f, 0.094f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    ::SwapBuffers(hdc_);

    // ================= ★ 多视口（用户 2026-09-13 第 4 条）=================
    //
    //   为什么要有：用户调试时要**同时看运控页和运行画面**，一个窗口里做不到。
    //     「运控页能否有一个独立的页面快照…我要看着运控页，看着画面调试」
    //   做法：imgui 的 **docking 分支**（本工程 vendored 的正是 1.92.9b-docking）
    //     原生支持多视口 —— 凡是拖出主窗口的 ImGui 窗口，都会变成**真正的独立 OS 窗口**。
    //     ★ **内容天然同步**：同一个进程、同一份 Runtime/状态，不需要任何 IPC。
    //     相机/算法/运控/统计各页都适用，不限于运控。
    //
    //   ⚠ 这两句**必须**放在主视口 SwapBuffers 之后（顺序反了画面会闪/错位）。
    //   ⚠ `RenderPlatformWindowsDefault` 会切 GL 上下文到各个附属窗口再切回来，
    //     所以它之后**不能**再假设当前上下文还是主窗口的 —— 本函数到这里就结束了，
    //     正好安全。
    //   ⚠ 视口窗口的绘制要用各自的 DC；OpenGL3 后端会自己处理
    //     （它内部调用 ImGui_ImplOpenGL3_RenderWindow）。
    if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable)
    {
        ImGui::UpdatePlatformWindows();
        ImGui::RenderPlatformWindowsDefault();
    }
}

// ================= ★ 独立窗口的页面（多视口）=================
//
// 用户 2026-09-13 第 4 条：
//   「运控页能否有一个独立的页面快照，因为我调试的时候，我要看着运控页，看着画面调试，
//     你这个架构，我看不了。按道理相机设置/算法设置/运控设置/结果统计，
//     都应该是独立的页面，或者可以打开独立页面，但**内容是同步**」
//
// 做法：imgui **docking 分支的多视口**（app.cpp init 里开了 ViewportsEnable）。
//   一个被标记为"独立"的页面，在这里用**顶层 Begin() 窗口**画出来 ——
//   imgui 会自动把它变成一个真正的 OS 窗口，可以移到第二个显示器。
//
// ★ **内容天然同步**：同一个进程、同一个 Runtime、同一份数据，
//   不存在"两个窗口对不上"的问题（也不需要任何 IPC 或快照机制）。
// ★ 与"运控搬进子进程"那套的区别：那套要重构成子进程 + 跨进程同步，
//   这套零成本、而且**所有页都能用**，不限于运控。
bool App::isPageDetached(int i) const
{
    return i >= 0 && i < static_cast<int>(detached_.size()) && detached_[static_cast<size_t>(i)] != 0;
}

void App::setPageDetached(int i, bool on)
{
    if (i < 0 || i >= static_cast<int>(pages_.size()))
        return;
    if (static_cast<int>(detached_.size()) < static_cast<int>(pages_.size()))
        detached_.resize(pages_.size(), 0);
    detached_[static_cast<size_t>(i)] = on ? 1 : 0;
}

void App::drawDetachedPages()
{
    // ★★ 弹窗要**看得出边界**（用户 2026-09-13 晚：「都看不清哪个是窗口边界，怕点错了」）。
    //   主题里 WindowBorderSize 是 0（主界面靠 child 的分隔线，不需要窗口边框），
    //   但弹窗**必须有一圈亮边**：它浮在同样近黑的背景上，没边框就等于没有边界。
    //   ⚠ 用 Push 而不是改主题 —— 只给**弹窗**加边，主界面一点不动。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.11f, 0.52f, 0.64f, 0.90f));   // 强调色描边

    for (int i = 0; i < static_cast<int>(pages_.size()); ++i)
    {
        if (!isPageDetached(i))
            continue;

        Page* p = pages_[static_cast<size_t>(i)].get();
        // 标题里带页面名，方便在任务栏/第二个显示器上认出来。
        // ⚠ 加 "###" 后缀固定 ID：标题变了窗口位置也不会被重置。
        const std::string title = std::string(p->title()) + "（弹窗）###detached_"
                                  + std::to_string(i);

        if (static_cast<int>(maximized_.size()) < static_cast<int>(pages_.size()))
            maximized_.resize(pages_.size(), 0);

        // ★★ 最大化（用户 2026-09-14：「这些页为什么没有最大化？」）
        //
        //   为什么原来没有：这些页面**画在主体窗口里面**（ImGui 只把"跑到主窗口
        //   之外"的窗口变成真 OS 窗口），所以既没有系统标题栏、也没有最大化按钮。
        //   ⚠ 顺带说明为什么拖出去会变样：拖到主窗口外 → ImGui 给它建真 OS 窗口 →
        //     那时才有系统按钮（`io.ConfigViewportsNoDecoration = false` 那一行
        //     保证系统标题栏带最大/最小化）。
        //
        //   这里给一个**两种形态下都管用**的最大化：铺满**主体窗口的工作区**。
        //   做在菜单栏里 —— 不占页面自己的版式，也不会和页面的标题打架。
        const bool maxed = maximized_[static_cast<size_t>(i)] != 0;
        if (maxed)
        {
            const ImGuiViewport* vp = ImGui::GetMainViewport();
            ImGui::SetNextWindowPos(vp->WorkPos);
            ImGui::SetNextWindowSize(vp->WorkSize);
        }
        else
        {
            // 默认开大一点：算法页那张「类别过滤」表在 900x700 里会被顶到窗口下面，
            // 用户看到的就是"表不见了"（其实要滚动）。见改动记录。
            const ImGuiViewport* vp = ImGui::GetMainViewport();
            const float wMax = vp->WorkSize.x * 0.82f;
            const float hMax = vp->WorkSize.y * 0.88f;
            const float w = (1180.0f < wMax) ? 1180.0f : wMax;
            const float h = (900.0f < hMax) ? 900.0f : hMax;
            ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_FirstUseEver);
        }

        bool open = true;
        if (ImGui::Begin(title.c_str(), &open, ImGuiWindowFlags_MenuBar))
        {
            if (ImGui::BeginMenuBar())
            {
                // ⚠ 标签只用普通汉字 —— 「⛶」那类符号在微软雅黑里是缺字，
                //   会渲染成方框（本项目踩过一次：tooltip 里的 markdown 星号）。
                if (ImGui::MenuItem(maxed ? "还原窗口（铺满）" : "最大化窗口（铺满）"))
                    maximized_[static_cast<size_t>(i)] = maxed ? 0 : 1;
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("铺满主体窗口 —— 算法页那张「类别过滤」表要够宽才放得下。\n"
                                      "（把本页拖到主体窗口外面，还会多出系统的最大/最小化按钮。）");
                ImGui::EndMenuBar();
            }
            // 独立窗口里**不再画左侧导航**，所以页面自己要有标题；
            // 键盘/鼠标的焦点归这个窗口，与主窗口互不干扰。
            p->draw();
        }
        ImGui::End();

        if (!open)
            setPageDetached(i, false);   // 点了窗口的 X = 收回主窗口
    }

    ImGui::PopStyleColor();   // ImGuiCol_Border
    ImGui::PopStyleVar();     // WindowBorderSize
}

// ================= 窗口 / OpenGL =================

bool App::createWindow()
{
    wc_ = {};
    wc_.cbSize        = sizeof(WNDCLASSEXW);
    wc_.style         = CS_CLASSDC;
    wc_.lpfnWndProc   = wndProc;
    wc_.hInstance     = hInst_;
    wc_.lpszClassName = L"imgui_rf_wnd";
    // ★ 用 exe 自带的图标（res/imgui_yj.rc 里的 IDI_ICON1 = 资源号 1），
    //   也就是**母工程那一个** yjico.ico。用户 2026-09-12：「exe icon 用母工程那个图标」。
    //   不设的话标题栏/任务栏会是 Windows 默认的空白程序图标 ——
    //   即使 exe 文件本身已经有图标了（资源图标不会自动成为窗口图标）。
    wc_.hIcon         = LoadIconW(hInst_, MAKEINTRESOURCEW(1));
    wc_.hIconSm       = LoadIconW(hInst_, MAKEINTRESOURCEW(1));
    if (wc_.hIcon == nullptr)   // 资源没编进来时别用空图标，退到系统默认
        wc_.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(IDI_APPLICATION));
    wc_.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(IDC_ARROW));
    if (!RegisterClassExW(&wc_))
        return false;

    const int sw = GetSystemMetrics(SM_CXSCREEN);
    const int sh = GetSystemMetrics(SM_CYSCREEN);
    const int w  = static_cast<int>(sw * 0.82f);
    const int h  = static_cast<int>(sh * 0.84f);

    hwnd_ = CreateWindowExW(0, wc_.lpszClassName, L"元井AI光学筛选机",
                            WS_OVERLAPPEDWINDOW, (sw - w) / 2, (sh - h) / 2, w, h,
                            nullptr, nullptr, hInst_, this);
    if (hwnd_)
    {
        // ★ 用户 2026-09-21：「主窗口右上角的关闭 X 隐藏或取消，但最小最大这两个要保留」。
        //   X 和最小/最大化在 Windows 里同挂 WS_SYSMENU —— 整个摘掉会三个按钮一起没，
        //   所以走标准做法：把 SC_CLOSE 从系统菜单里删掉 → X 置灰、点不动，
        //   Alt+Space 菜单里也不再出现「关闭」。最小化/最大化不受影响。
        //   ⚠ Alt+F4 / 任务栏右键「关闭窗口」仍会走 WM_CLOSE → requestClose()
        //   （机器在动 → 弹确认框，见 wndProc 2026-09-14 那条）—— 这两条老路不动。
        HMENU sysMenu = GetSystemMenu(hwnd_, FALSE);
        if (sysMenu)
            RemoveMenu(sysMenu, SC_CLOSE, MF_BYCOMMAND);
    }
    return hwnd_ != nullptr;
}

bool App::createDeviceGL()
{
    hdc_ = ::GetDC(hwnd_);
    if (!hdc_)
        return false;

    // ★ 描述符只有 makePixelFormat() 那一份 —— 视口窗口要**原样搬**这里的格式号，
    //   两边写两份迟早会漂移（2026-09-13 晚就是栽在这上面，见该函数的说明）。
    PIXELFORMATDESCRIPTOR pfd = makePixelFormat();

    const int pf = ::ChoosePixelFormat(hdc_, &pfd);
    if (!pf)
        return false;
    if (!::SetPixelFormat(hdc_, pf, &pfd))
        return false;
    // 记下主窗口的格式号：视口窗口那行日志要靠它对照（两边不等就是黑屏的真凶）。
    {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "[GL] 主窗口像素格式号 = %d", pf);
        ui::perf::note(buf);
    }

    glrc_ = ::wglCreateContext(hdc_);
    if (!glrc_)
        return false;
    return ::wglMakeCurrent(hdc_, glrc_) != FALSE;
}

void App::cleanupDeviceGL()
{
    if (glrc_)
    {
        ::wglMakeCurrent(nullptr, nullptr);
        ::wglDeleteContext(glrc_);
        glrc_ = nullptr;
    }
    if (hdc_)
    {
        ::ReleaseDC(hwnd_, hdc_);
        hdc_ = nullptr;
    }
}

// ---- ★ 产品文件夹 ----
std::string App::productDirOf(const std::string& name) const
{
    return exeDir_ + "/products/" + name;
}

std::string App::productDir() const
{
    return exeDir_ + "/products/" + productName_;
}

void App::setProductName(const std::string& n)
{
    if (n.empty() || n == productName_)
        return;
    productName_ = n;
    Runtime::get().setImageSaveProjectName(productName_);
    // 换产品 = 从新文件夹重新加载三页参数
    Runtime::get().loadConfig(productDir() + "/camera.xml",    Runtime::CfgCamera);
    Runtime::get().loadConfig(productDir() + "/algorithm.xml", Runtime::CfgAlgorithm);
    Runtime::get().loadConfig(productDir() + "/motion.xml",    Runtime::CfgMotion);
    // ★ 读盘顺序反过来：**先读配置**（拿到 baseImageRef），再按它去找旁边的 PNG。
    //   上面三份都读完再读图，免得被后面那份配置覆盖掉。
    Runtime::get().loadAlgorithmBaseImages(productDir(), nullptr);
    // ★ 统计也**按产品分开**（用户 2026-09-14：「最好是按工程」）——
    //   换产品就是另一套计数，路径变了 Runtime 会立刻重载那份 stats.xml。
    Runtime::get().setStatsFile(productDir() + "/stats.xml");
    setStatus("已切换到产品：" + productName_);
}

// 建目录（多级）。已存在也算成功。
static bool ensureDir(const std::string& dir)
{
    if (dir.empty()) return false;
    // 逐级 CreateDirectory：CreateDirectoryA 不建中间层
    // ⚠ 每一级都要 `sysPath`：接口是**窄字符**的，它按系统 ANSI 代码页解释字节，
    //   本工程内部是 UTF-8 —— 不转就会在 GBK 的机器上把中文目录名写成乱码
    //   （用户 2026-09-15 报的「保存工程，文件夹显示是中文乱码」就是这个）。
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i)
    {
        cur += dir[i];
        if (dir[i] == '/' || dir[i] == '\\' || i + 1 == dir.size())
        {
            if (cur.size() >= 2 && cur[1] == ':' && cur.size() <= 3)
                continue;   // "D:" / "D:\" 这种跳过后面的 Createdirectory 会失败
            const std::string sys = sysPath(cur);
            ::CreateDirectoryA(sys.c_str(), nullptr);
        }
    }
    return ::GetFileAttributesA(sysPath(dir).c_str()) != INVALID_FILE_ATTRIBUTES;
}

// ============================ ★★ 产品（型号）管理 ============================
//
// 「产品」= `products/<名字>/` 一个文件夹（里面 camera/algorithm/motion/stats 四份 xml
// + 底图 PNG）。这一组函数就是**把产品管理页接到磁盘上** ——
// 在那之前那一页是**页内硬编码的 3 条**，新建/复制/删除只动内存（关软件就没、删了还在）。
//
// ★ 路径编码（2026-09-15 修）：内部一律 **UTF-8**，跨进 OS 的窄字符接口时用
//   `sysPath()` 转成**系统 ANSI 代码页**；`FindFirstFileA` 读回来的名字用
//   `fromSysPath()` 转回 UTF-8 再交给界面。详见 `core/win_path.h`
//   （**纯 ASCII 路径是恒等变换**，所以这些包装没有副作用）。

namespace {

// 产品名的规则（界面上的提示与所有失败原因都用这一句，别各写各的）。
const char* const kNameRuleMsg =
    "产品名不合法：不能用 \\ / : * ? \" < > | ，不能以空格或点结尾，"
    "不能用 CON / PRN / AUX / NUL / COM1-9 / LPT1-9 这类保留名，长度不超过 60 字节";

// 递归拷贝的**内部实现**：入参与返回值都是**ANSI(系统)路径**。
//   为什么另起一个"sys 版"：递归时子目录名本来就是 ANSI 字节（来自 `fd.cFileName`），
//   再去 UTF-8 ↔ ANSI 转一圈没有意义，还多一次可能丢字的转换（见文件顶上那段说明）。
int copyDirRecursiveSys(const std::string& srcSys, const std::string& dstSys)
{
    WIN32_FIND_DATAA fd;
    HANDLE h = ::FindFirstFileA((srcSys + "/*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    int n = 0;
    do {
        const std::string leaf = fd.cFileName;
        if (leaf == "." || leaf == "..")
            continue;
        // ⚠ 名字直接用 `fd.cFileName`（**ANSI 字节**）拼，不要转成 UTF-8 ——
        //   因为紧跟着就交给 `CopyFileA` / `CreateDirectoryA`（同样是 ANSI 接口）。
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            const std::string subSrc = srcSys + "/" + leaf;
            const std::string subDst = dstSys + "/" + leaf;
            ::CreateDirectoryA(subDst.c_str(), nullptr);   // 已存在也无所谓
            n += copyDirRecursiveSys(subSrc, subDst);
        }
        else if (::CopyFileA((srcSys + "/" + leaf).c_str(),
                             (dstSys + "/" + leaf).c_str(), FALSE))
        {
            ++n;
        }
    } while (::FindNextFileA(h, &fd));
    ::FindClose(h);
    return n;
}

// 把 srcDir 下的**内容**（文件 + 子目录，递归）全拷到 dstDir。返回拷成功的**文件**数。
//
// ★★ 2026-09-24 修（与 img_jiheyj 同步）：以前这里**跳过所有子目录**
//    （注释还写着"产品目录里本来就没有子目录"）。本工程的产品目录里目前确实
//    只有四份 xml + 底图 PNG，但"产品目录里只有文件"这句话本身就是**假设**：
//    只要有人（或以后的版本）往里放一层子目录，复制/新建就会把里面的东西
//    **静默丢掉** —— 复制出来那份看着好好的，用的时候才发现少了东西，还不报错。
//    ⇒ 改成递归。**不依赖**"里面一定没有子目录"这个前提，才是稳的。
int copyDirRecursiveA(const std::string& srcDir, const std::string& dstDir)
{
    return copyDirRecursiveSys(sysPath(srcDir), sysPath(dstDir));
}

// 递归删目录（含子目录），成功返回 true。**调用方负责校验这个路径确实是我们的产品目录。**
// 内部实现同样是 ANSI(系统)路径（理由与上面递归拷贝一样）。
bool removeDirRecursiveSys(const std::string& dirSys)
{
    WIN32_FIND_DATAA fd;
    HANDLE h = ::FindFirstFileA((dirSys + "/*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE)
    {
        do {
            const std::string leaf = fd.cFileName;
            if (leaf == "." || leaf == "..")
                continue;
            const std::string child = dirSys + "/" + leaf;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                removeDirRecursiveSys(child);
            else
                ::DeleteFileA(child.c_str());
        } while (::FindNextFileA(h, &fd));
        ::FindClose(h);
    }
    // RemoveDirectory 只删空目录 —— 上面已经把里头清空了。
    // ⚠ 它失败**不代表一定没删干净**（比如句柄还开着），调用方按"可能半删"处理。
    return ::RemoveDirectoryA(dirSys.c_str()) != 0;
}

// 产品名合法性。
// ★★ 2026-09-24 收紧（与 img_jiheyj 同步）：以前只挡"空 / . / .. / 路径分隔符"——
//    那时名字只能从「新建」那个输入框来，用户基本不会打出怪字符。现在**右键改名**
//    也能输入了，于是 `:` `*` `?` `"` `<` `>` `|`、结尾空格或点、`CON` 这类保留名
//    都会进来，而它们**建不出目录**（Windows 会截断、或直接失败）⇒
//    用户看到的是"改名失败"，却看不出为什么（明明什么都没做错的样子）。
bool productNameOk(const std::string& n)
{
    if (n.empty() || n == "." || n == "..")
        return false;
    if (n.size() > 60)          // 界面上的输入框是 64 字节，这里再挡一道
        return false;
    // 盘上那层名字走 ANSI（见文件顶上那段）⇒ 按**系统路径长度**再兜一次底，
    // 给后面的 "/roi_base_cam12.png"（产品目录里最长的那个文件名）留出余量。
    // （纯 ASCII 时 sysPath 是恒等变换，所以这一句对英文名零开销。）
    if (sysPath(std::string("x:/products/") + n + "/roi_base_cam12.png").size() >= (MAX_PATH - 8))
        return false;
    // 结尾不许是空格或点：Windows 建目录时会**静静把它们去掉**，
    // 于是"磁盘上的目录名"和"界面上的名字"对不上 —— 列表里点它、改名、删除
    // 都会找不到那个目录（现场"看着有、实际点不动"的来源之一）。
    if (n.back() == ' ' || n.back() == '.')
        return false;
    for (char ch : n)
    {
        // ⚠ 必须按 unsigned 判：中文的字节是负数，按 signed 比会把它们判成 < 0x20。
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x20)                                   // 控制字符
            return false;
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|')
            return false;
    }
    // Windows 保留设备名（CON / PRN / AUX / NUL / COM1-9 / LPT1-9）**建不出目录**。
    // 判据照系统的口径：比较"."之前那一段 —— "CON" 和 "CON.txt" 都算。
    {
        std::string stem = n.substr(0, n.find('.'));
        for (char& c : stem)
        {
            const unsigned char u = static_cast<unsigned char>(c);
            if (u >= 'a' && u <= 'z')
                c = static_cast<char>(u - 'a' + 'A');
        }
        static const char* const kReserved[] = {
            "CON", "PRN", "AUX", "NUL",
            "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
            "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"
        };
        for (const char* r : kReserved)
            if (stem == r)
                return false;
    }
    return true;
}

// ★★ `from` / `name` 这一侧的守门 —— 与 `productNameOk`（管**新**名字）配对使用。
//
//   为什么需要它：下面几个函数都拿名字拼路径 —— `exeDir_ + "/products/" + name`
//   —— 而**删除是递归的**（`removeDirRecursiveSys`）。名字这一侧以前**一个字都不查**：
//     · `deleteProduct(".")`     → 拼出 `products\`   ⇒ 所有产品一次删光；
//     · `deleteProduct("..")`    → 拼出 exe 目录      ⇒ 把整个软件目录删掉；
//     · `deleteProduct("../..")` → 删到盘上别的地方去。
//   界面传进来的名字今天确实总是 `listProducts()` 里的那一个，出不了事 ——
//   但那属于"靠调用方自觉"。而这个工程在"按名字删东西"上**吃过一次亏**
//   （有人拿乱码名当过滤条件误删了目录，见 `migrateLegacyProductNames` 上面那段），
//   ⇒ 这里按保守方向卡死：**名字必须原样出现在 `listProducts()` 里**才继续，
//     绝不自己去盘上拼一个"猜出来的"路径。
//
//   ★ 两条都要过：`productNameOk` 挡的是"名字本身能不能当目录名"，
//     这一条挡的是"这个目录**现在真的存在**，而且就是列表里那一个"。
bool productInList(const std::vector<std::string>& all, const std::string& n)
{
    for (const std::string& s : all)
        if (s == n)
            return true;
    return false;
}

// 只差大小写？Windows 路径**不区分**大小写 ⇒ `abc` → `ABC` 这一下会撞上自己的
// 目录，界面上那句"已经有同名产品了"会让人摸不着头脑 —— 这种情况单独给一句人话。
bool sameNameCI(const std::string& a, const std::string& b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
    {
        unsigned char x = static_cast<unsigned char>(a[i]);
        unsigned char y = static_cast<unsigned char>(b[i]);
        if (x >= 'a' && x <= 'z') x = static_cast<unsigned char>(x - 'a' + 'A');
        if (y >= 'a' && y <= 'z') y = static_cast<unsigned char>(y - 'a' + 'A');
        if (x != y)
            return false;
    }
    return true;
}

} // namespace

std::vector<std::string> App::listProducts() const
{
    std::vector<std::string> out;
    if (exeDir_.empty())
        return out;

    WIN32_FIND_DATAA fd;
    HANDLE h = ::FindFirstFileA((sysPath(exeDir_) + "/products/*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return out;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
            continue;
        const std::string name = fd.cFileName;
        if (name == "." || name == "..")
            continue;
        // ★ 磁盘上的名字是 **ANSI 字节**，界面（ImGui）要的是 UTF-8 → 转一次。
        //   ⚠ 这一条**必须**有：不转的话，中文产品名在列表里就是 `榛樿浜у搧`。
        out.push_back(fromSysPath(name));
    } while (::FindNextFileA(h, &fd));
    ::FindClose(h);

    std::sort(out.begin(), out.end());
    return out;
}

bool App::createProduct(const std::string& name, std::string* err)
{
    if (!productNameOk(name)) { if (err) *err = kNameRuleMsg; return false; }
    const std::string dst = exeDir_ + "/products/" + name;
    if (::GetFileAttributesA(sysPath(dst).c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        if (err) *err = "已经有同名产品了：" + name;
        return false;
    }
    if (!ensureDir(dst)) { if (err) *err = "建不了产品目录：" + dst; return false; }

    // ★ 拿**当前产品**当模板拷一份过去 —— 这样切过去立刻能用（不然配置文件都不存在，
    //   切过去会读到"空配置"，看着像把参数全弄丢了）。
    //   ★ 2026-09-24：改成**递归**拷贝（`copyDirRecursiveA`）—— 以前跳过子目录，
    //     产品目录里一旦有子目录就会被静静丢掉（见那个函数上面那段）。
    const int n = copyDirRecursiveA(productDir(), dst);
    char lb[320];
    std::snprintf(lb, sizeof(lb), "[产品] 新建：%s（模板取自 %s，拷了 %d 个文件）",
                  name.c_str(), productName_.c_str(), n);
    ui::perf::note(lb);
    setStatus("已新建产品：" + name);
    return true;
}

bool App::copyProduct(const std::string& from, const std::string& to, std::string* err)
{
    if (!productNameOk(to)) { if (err) *err = kNameRuleMsg; return false; }
    // ★★ 名字这一侧的守门（见 `productInList` 上面那段）：`from` 一样是拼进路径的。
    {
        const std::vector<std::string> all = listProducts();
        if (!productNameOk(from) || !productInList(all, from))
        {
            if (err) *err = "没有这个产品（列表里没有）：" + from;
            return false;
        }
    }
    const std::string src = exeDir_ + "/products/" + from;
    const std::string dst = exeDir_ + "/products/" + to;
    if (::GetFileAttributesA(sysPath(src).c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        if (err) *err = "源产品目录不存在：" + from;
        return false;
    }
    if (::GetFileAttributesA(sysPath(dst).c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        if (err)
            *err = sameNameCI(from, to)
                       ? std::string("源和目标是同一个目录（只差了大小写）—— 复制到自己身上没有意义")
                       : std::string("已经有同名产品了：") + to;
        return false;
    }
    if (!ensureDir(dst)) { if (err) *err = "建不了产品目录：" + dst; return false; }

    // ★ 2026-09-24：同上，递归拷（不再假设"产品目录里没有子目录"）。
    const int n = copyDirRecursiveA(src, dst);
    char lb[320];
    std::snprintf(lb, sizeof(lb), "[产品] 复制：%s → %s（%d 个文件）", from.c_str(), to.c_str(), n);
    ui::perf::note(lb);
    setStatus("已复制产品：" + from + " → " + to);
    return true;
}

bool App::renameProduct(const std::string& from, const std::string& to, std::string* err)
{
    if (!productNameOk(to)) { if (err) *err = kNameRuleMsg; return false; }
    if (from == to)
        return true;                        // 名字没变：不是错误，也什么都不用做
    // ★★ 跑着的时候不许改名（2026-09-24 与 img_jiheyj 同步）——
    //    改的是**正在用**的那个产品目录时，它下面的三份配置、统计落点、
    //    内存里那些绝对路径都要跟着收拾；产线正跑着的时候做这件事，
    //    与 `switchProduct` 是同一条口径：先「停止」。
    if (Runtime::get().running())
    {
        if (err) *err = "产线正在跑，不能改名（先「停止」）";
        return false;
    }
    // ★★ 名字这一侧的守门（见 `productInList` 上面那段）：`from` 也是拼进路径的
    //   （`MoveFileA` 的源），一样不能认列表外的名字。
    const std::vector<std::string> all = listProducts();
    if (!productNameOk(from) || !productInList(all, from))
    {
        if (err) *err = "没有这个产品（列表里没有）：" + from;
        return false;
    }
    const std::string src = exeDir_ + "/products/" + from;
    const std::string dst = exeDir_ + "/products/" + to;
    if (::GetFileAttributesA(sysPath(src).c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        if (err) *err = "产品目录不存在：" + from;
        return false;
    }
    if (::GetFileAttributesA(sysPath(dst).c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        // ★ 只差大小写时给一句人话：Windows 路径不区分大小写，`abc` → `ABC`
        //   会命中它**自己**的那个目录 —— 这不是"重名"，是"需要中转名"。
        if (err)
            *err = sameNameCI(from, to)
                       ? std::string("只改了大小写 —— Windows 路径不区分大小写，这一下会撞上它自己："
                                     "先改成别的名字，再改回来")
                       : std::string("已经有同名产品了：") + to;
        return false;
    }
    if (!::MoveFileA(sysPath(src).c_str(), sysPath(dst).c_str()))
    {
        if (err) *err = "改名失败（目录被占用？）：" + from;
        return false;
    }
    // ★ 目录搬完了，把**指向老目录的那几处"指针"**挨个改过来。落盘的东西全在
    //   `products/<名字>/` **里面**，跟着目录一起搬，不用管；要收拾的是这些：
    //     ① `productName_`（当前产品名）
    //     ② `stats.xml` 的落点（`Runtime::setStatsFile`）
    //     ③ 开机默认产品（存在 `app.xml` 里）
    //   本工程**没有**几何测量（那一路还有算法配置里的配方绝对路径 + 各页面缓存的
    //   绝对路径要改，见 img_jiheyj 的 renameProduct）；这边核对过：
    //   `productDir()` / `productDirOf()` 的调用点**全都是当场用完**，
    //   `src/ui/*` 里没有任何成员缓存产品目录下的绝对路径 ⇒ 页面不用通知。
    //   ⚠ RF-DETR 那一路的 `modelpath` 是**用户自己挑的共享模型目录**（不是产品内的
    //     东西），与几何配方不是一回事 —— 原样存绝对路径，这里**不动**它。
    //
    // ★ 改的是**正在用的**那个：把当前产品名跟着改掉，
    //   否则下一次保存会按新名字**再建一个空目录**，旧目录里留着旧配置 —— 越用越乱。
    if (productName_ == from)
    {
        productName_ = to;
        Runtime::get().setStatsFile(productDir() + "/stats.xml");
    }
    if (defaultProduct_ == from)
        setDefaultProduct(to);

    ui::perf::note(("[产品] 改名：" + from + " → " + to).c_str());
    setStatus("已改名：" + from + " → " + to);
    return true;
}

// ★★ 一次性迁移：**旧写法**写出来的乱码产品目录名 → 改回正确中文（2026-09-15）。
//
//   背景：2026-09-15 之前，本工程用 `CreateDirectoryA(UTF-8 字节)` 建产品目录。
//   在**系统 ANSI = GBK** 的机器上（开发机就是这样），盘上的目录名是
//   `榛樿浜у搧` 这种乱码；在 ANSI = UTF-8 的机器上（测试机）本来就是对的。
//   `win_path.h` 里的 `sysPath()` 修好了**以后**的建/读，但**已经建出来的**那些
//   目录名还是乱的 —— 软件按正确名字去找就会找不到（**看着像产品/数据没了**）。
//
//   ★ 只做一件事：**改名**（`MoveFileA`）。**绝不删除、绝不覆盖**：
//     · 目标已存在 → 跳过（MoveFileA 自己会失败，这里记一行日志）；
//     · 认不出来（不是合法 UTF-8）→ 跳过；
//     · 新旧名字一样（ANSI=UTF-8 的机器上就是这样）→ 跳过。
//   ⚠ 本工程在"乱码名"上吃过一次亏（有人拿乱码名当过滤条件**误删了目录**），
//     所以这里的每一条判断都取**保守侧**。
void App::migrateLegacyProductNames()
{
    if (exeDir_.empty())
        return;
    const std::string root    = exeDir_ + "/products";
    const std::string rootSys = sysPath(root);

    struct Rename { std::string from, to, intended; };
    std::vector<Rename> todo;   // 先扫完再改名 —— 边扫边改会让枚举乱掉

    WIN32_FIND_DATAA fd;
    HANDLE h = ::FindFirstFileA((rootSys + "/*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
            continue;
        const std::string disk = fd.cFileName;             // ANSI 字节（磁盘上的真名）
        if (disk == "." || disk == "..")
            continue;
        std::string intended;
        if (!looksLikeLegacyName(disk, &intended))
            continue;                                      // 正常名字 → 不动
        const std::string fixed = sysPath(intended);
        if (fixed == disk)
            continue;                                      // ANSI=UTF-8 的机器：本来就对
        todo.push_back(Rename{disk, fixed, intended});
    } while (::FindNextFileA(h, &fd));
    ::FindClose(h);

    for (const Rename& r : todo)
    {
        const std::string from = rootSys + "/" + r.from;
        const std::string to   = rootSys + "/" + r.to;
        if (::MoveFileA(from.c_str(), to.c_str()))
            ui::perf::note(("[产品] ★目录名改回正确中文：" + r.intended).c_str());
        else
            ui::perf::note(("[产品] ★目录名迁移跳过（改名失败/同名已存在），保持原样："
                            + r.intended).c_str());
    }
}

bool App::deleteProduct(const std::string& name, std::string* err)
{
    if (name == productName_)
    {
        // ★ 正在用的产品不许删 —— 删掉之后所有保存都会失败
        //   （而且现场正跑着的可能就是它）。
        if (err) *err = "这是**当前正在用**的产品，不能删除（先切到别的产品）";
        return false;
    }
    std::vector<std::string> all = listProducts();
    if (all.size() <= 1)
    {
        if (err) *err = "至少要留一个产品";
        return false;
    }
    // ★★ 名字这一侧的守门（见 `productInList` 上面那段）。
    //   这一条**必须**在拼路径之前 —— 删除是递归的，`"."` / `".."` 这种名字
    //   拼出来的路径落在 `products\` **外面**，删起来就是"整个软件目录"。
    if (!productNameOk(name) || !productInList(all, name))
    {
        if (err) *err = "没有这个产品（列表里没有）：" + name;
        return false;
    }
    const std::string dir = exeDir_ + "/products/" + name;
    if (::GetFileAttributesA(sysPath(dir).c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        if (err) *err = "产品目录不存在：" + name;
        return false;
    }

    // ★★ 2026-09-24 改成**递归删**（`removeDirRecursiveSys`，与 img_jiheyj 同步）。
    //
    //   以前这里是"先删**文件**、再 `RemoveDirectoryA`" —— 而 `RemoveDirectoryA`
    //   只删**空**目录。产品目录里一旦有子目录（比如以后往里放一层子目录、
    //   或者手工塞进去的东西），后果是：
    //     · 最轻：函数返回 false，界面报"删目录失败（文件被占用？）"，
    //       但此时**文件已经删掉一批了**（相机/算法/运控配置都没了，只剩个空壳目录）；
    //     · 用户手动把那个子目录删掉再点一次，目录才消失 —— 而提示一直是
    //       "文件被占用"，怎么找都找不到占用它的程序。
    //   ⇒ 现在一次删干净；返回 false 说明**确实没删掉**（句柄占用等），
    //     此时目录里的东西可能被删了一部分，提示里把这件事说清楚。
    if (!removeDirRecursiveSys(sysPath(dir)))
    {
        if (err) *err = "删目录失败（文件被占用？）：" + dir +
                        "　—— 这个目录可能已被删掉一部分，请到盘上确认后再重试";
        return false;
    }
    if (defaultProduct_ == name)
        setDefaultProduct("");   // 默认那个被删了 → 清掉，开机回落到第一个

    ui::perf::note(("[产品] 删除：" + name).c_str());
    setStatus("已删除产品：" + name);
    return true;
}

void App::setDefaultProduct(const std::string& n)
{
    defaultProduct_ = n;
    saveAppSettings();           // 软件级设置，改了立即存
    ui::perf::note(("[产品] 开机默认产品 → " +
                    (n.empty() ? std::string("（未设）") : n)).c_str());
}

// ★★ 运行画面的显示开关：改了**立即**写 app.xml（见 app.h 里 RunView 的说明）。
//
//   为什么立即存、不挂到「保存参数」上：运行页上**没有**那个按钮，而且这是
//   "看着方不方便"的显示习惯，不是产品参数 —— 用户的原话就是「要保存这个状态」，
//   他改完就该生效并记住，不该再去找哪里点保存。
//   ⚠ 与 setDefaultProduct / setTestModelDir 同一条规矩；app.xml 很小，写一次很便宜。
void App::setRunView(const RunView& v)
{
    // ⚠ **值没变就不写盘**：列数是滑条，拖的时候每变一档都会走到这里，
    //   不比较就会反复写 app.xml，而且每写一次往 ui_perf.log 记一行 → 日志被刷屏。
    if (runView_ == v)
        return;
    runView_ = v;
    saveAppSettings();
}

bool App::switchProduct(const std::string& name, std::string* err)
{
    // ★★ **跑着的时候不许切** —— 切换 = 换掉一整套相机/算法/运控配置，
    //    而 `setProductName` 会重读配置并 `rebuild()`（**相机要重开一次，约 4 秒**）。
    //    产线在跑的时候做这件事，等于把正在拍的那一批全丢掉。
    if (Runtime::get().running())
    {
        if (err) *err = "产线正在跑，不能切换产品（先「停止」）";
        return false;
    }
    if (name == productName_)
        return true;
    // ★★ 名字这一侧的守门（见 `productInList` 上面那段）：切到**不存在**的产品
    //   以前是"成功"的 —— 三份配置全读空（界面上看着像参数全丢了），
    //   而且此后再点「保存参数」还会**新建**出那个目录来。
    //   现在直接挡下来说清楚。
    if (!productNameOk(name) || !productInList(listProducts(), name))
    {
        if (err) *err = "没有这个产品（列表里没有）：" + name;
        return false;
    }
    setProductName(name);
    return true;
}

bool App::savePageConfig(int part)
{
    if (exeDir_.empty())
    {
        setStatus("保存失败：还不知道 exe 在哪个目录");
        return false;
    }
    const std::string dir = productDir();
    if (!ensureDir(dir))
    {
        setStatus("保存失败：建不了产品目录 " + dir);
        ui::perf::note((std::string("[配置] ★建目录失败 ") + dir).c_str());
        return false;
    }

    const char* file = (part == Runtime::CfgCamera)    ? "camera.xml"
                     : (part == Runtime::CfgAlgorithm) ? "algorithm.xml"
                                                       : "motion.xml";
    const std::string path = dir + "/" + file;

    // ★★ 存盘之前，先让**用页内草稿的页面**把草稿回写 Runtime。
    //
    //   不调这一步的后果是**静默的**：`saveConfig` 存的是 Runtime 里的配置，
    //   而页面上那份草稿从没进过 Runtime → xml 里写的是旧值，
    //   用户看到的是"我改了、也点了保存，重开又是默认"。
    //   2026-09-13 运控页就是这么中招的（轴参数 / IO 点号 / 拍照脉冲点，
    //   它们的 setter 原来只挂在三个「下发…」按钮里）。
    //
    //   ⚠ 刻意放在**这里**（而不是各页那个「保存参数」按钮里）：
    //     保存入口有两个 —— 各页「保存参数」和产品页「保存产品」(saveAllPages)。
    //     挂在按钮上，走产品页那条就漏，而且同样不报错。
    //     挂在这条公共路上，两条都覆盖，将来加第三个入口也自动覆盖。
    //
    //   ⚠ 保存流程**先回写、后落盘**，顺序不能反。
    for (auto& pg : pages_)
        if (pg)
            pg->onBeforeSaveConfig(part);

    // ★ 算法这一份还要把 **ROI 底图**写下去。
    //   顺序很讲究：**先写图、再写配置** —— 配置里引用的文件必须先存在，
    //   否则会出现"配置说有底图、文件却没有"。（读盘时反过来。）
    // ★★ 底图存不上**绝不能拦住参数存盘**。
    //
    //   原来这里是 `return false` —— 于是底图一旦写不进去（比如这套代码里的
    //   rename 覆盖问题），**用户改的所有参数一个都存不下去**，
    //   而界面只报一句"底图保存失败"，看着像小事。
    //   结果是：改了、点了保存、重开还是旧的，查半天查不到参数保存这条路上。
    //
    //   参数是主、底图是辅。辅的失败只记日志 + 状态栏提醒，**主的一定要写下去**。
    lastBaseImgErr_.clear();
    if (part == Runtime::CfgAlgorithm)
    {
        if (!Runtime::get().saveAlgorithmBaseImages(dir, &lastBaseImgErr_))
            ui::perf::note((std::string("[配置] ★底图保存失败（参数仍会保存）") + lastBaseImgErr_).c_str());
    }

    const bool ok = Runtime::get().saveConfig(path, part);
    ui::perf::note((std::string(ok ? "[配置] 保存成功 " : "[配置] ★保存失败 ") + path).c_str());

    // ★★ **「保存」= 保存并生效。**
    //
    //   用户 2026-09-12：「我改上面的参数，点击保存，要能保存」。
    //   原来"保存参数"只写盘、"保存并应用本相机算法"才推给流水线 ——
    //   于是改完点保存，**界面上看着存住了，判定用的却还是旧值**，
    //   非要点另一个按钮才行。同一个动作要分两步，没人猜得到。
    //   现在保存完就把配置推给每条流水线（推一次就是拷一份配置，很便宜）。
    if (ok && (part & Runtime::CfgAlgorithm))
    {
        Runtime& rt = Runtime::get();
        for (int i = 0; i < rt.cameraCount(); ++i)
            rt.applyAlgorithmConfig(i);

        // ★★ 回读校验：把刚写下去的文件读回来，逐台比对条数。
        //   "保存成功"只说明写盘没报错 —— 不代表内容真的进去了
        //   （`ini::put` 那个 char[] bug 就是写盘"成功"、内容却是 "1"）。
        //   结果写进日志，也在状态栏给一句。
        lastSaveCheck_ = rt.verifyAlgorithmFile(path);
        ui::perf::note(("[配置] " + lastSaveCheck_).c_str());
    }
    else
    {
        lastSaveCheck_.clear();
    }
    return ok;
}

bool App::savePageConfigAndReport(int part, const char* pageName)
{
    const bool ok = savePageConfig(part);
    if (ok)
    {
        // ★ 带上**回读校验**的结果 —— 光说"已保存"是不够的，
        //   要说清"存进去的是不是我以为的那些"。
        std::string msg = std::string(pageName) + " 的参数已保存到 " + productDir();
        if (!lastSaveCheck_.empty())
            msg += "　｜　" + lastSaveCheck_;
        if (!lastBaseImgErr_.empty())
            msg += "　｜　⚠ ROI 底图没存上（参数不受影响）：" + lastBaseImgErr_;
        setStatus(msg);
    }
    else
    {
        setStatus(std::string("保存 ") + pageName + " 参数失败：见 exe 旁的 ui_perf.log");
    }
    return ok;
}

bool App::saveAllPages()
{
    // 「保存产品」= 三页全存一遍（用户 2026-09-12 明确）
    const bool a = savePageConfig(Runtime::CfgCamera);
    const bool b = savePageConfig(Runtime::CfgAlgorithm);
    const bool c = savePageConfig(Runtime::CfgMotion);
    const bool ok = a && b && c;
    setStatus(ok ? ("产品已保存（相机/算法/运控 三份 xml）：" + productDir())
                  : ("产品保存有失败项，见 ui_perf.log：" + productDir()));
    ui::perf::note((std::string(ok ? "[产品] 全部保存成功 " : "[产品] ★有失败 ") + productDir()).c_str());
    return ok;
}
// 软件级设置：<exe 旁>/app.xml
bool App::saveAppSettings()
{
    if (exeDir_.empty())
        return false;
    ini::Document d;
    ini::put(d, "app", "autoinit", Runtime::get().autoInitOnStart());
    // 「测试」页选的模型文件夹（软件级设置，跟产品无关）
    ini::put(d, "app", "testmodeldir", testModelDir_);
    // 开机用哪个产品（产品管理页「设为默认」）
    ini::put(d, "app", "product", defaultProduct_);
    // ★ 运行画面的显示开关（用户 2026-09-21：「我取消十字架，要保存这个状态」）。
    //   键名与读法都在 core/run_view.h 里 —— 一处定义、三处用（App 存/读、界面用、测试钉）。
    putRunView(d, runView_);
    const std::string path = exeDir_ + "/app.xml";
    const bool ok = ini::save(path, d);
    ui::perf::note((std::string(ok ? "[软件设置] 保存成功 " : "[软件设置] ★保存失败 ") + path).c_str());
    return ok;
}

void App::loadAppSettings()
{
    if (exeDir_.empty())
        return;
    ini::Document d;
    if (!ini::load(exeDir_ + "/app.xml", d))
        return;   // 没有就用默认（关）
    Runtime::get().setAutoInitOnStart(ini::getBool(d, "app", "autoinit", false));
    // 「测试」页选的模型文件夹（默认空 = 还没选过）
    testModelDir_ = ini::getStr(d, "app", "testmodeldir", testModelDir_);

    // ★ 运行画面的显示开关（用户 2026-09-21：取消了十字架，重开就不该再有）。
    //   默认值传**当前值**：老 app.xml 里没有这几项时保持默认，不会被顶掉。
    runView_ = getRunView(d, runView_);

    // ★★ 开机用哪个产品（产品管理页的「设为默认」）。
    //    ⚠ 这里**只改名字**，不在这里读配置 —— 三份配置由启动流程
    //      （runStartupWork → loadConfig）统一读，这里早读一遍会被后面覆盖。
    defaultProduct_ = ini::getStr(d, "app", "product", defaultProduct_);
    if (!defaultProduct_.empty() &&
        ::GetFileAttributesA(sysPath(exeDir_ + "/products/" + defaultProduct_).c_str()) !=
            INVALID_FILE_ATTRIBUTES)
    {
        productName_ = defaultProduct_;
    }
    else
    {
        // 没设过 / 那个目录被删了 → 回落到磁盘上第一个产品（一个都没有就保持默认名）
        const std::vector<std::string> all = listProducts();
        if (!all.empty())
            productName_ = all.front();
    }
}
bool App::saveConfigNow()
{
    if (configPath_.empty())
    {
        setStatus("保存失败：还不知道配置文件该放哪儿（启动时没取到 exe 目录）");
        return false;
    }
    const bool ok = Runtime::get().saveConfig(configPath_);
    setStatus(ok ? ("参数已保存到 " + configPath_)
                  : ("保存失败：" + configPath_ + "（目录不存在？没写权限？）"));
    // 存盘结果也进慢帧日志 —— 用户报"保存没生效"时，翻一眼就知道到底写没写。
    ui::perf::note((std::string(ok ? "[配置] 保存成功 " : "[配置] ★保存失败 ") + configPath_).c_str());
    return ok;
}

// ================= ★ 分步退出（运行页的「退出」按钮）=================

// ==================== ★★★ 点 X 关窗口：机器还在动就先问一句 ====================
//
// 用户 2026-09-14：
//   「轴在转，我点击标题栏右上角的 X，**一点提示都没有**就关闭软件了。
//     起码提示要停止运行才行吧，弹窗」。
//
// 原来 wndProc 收到 WM_CLOSE 就 `requestQuit() + PostQuitMessage(0)` —— 直接退。
// 而机器（转盘）不会因为我们的窗口关了而停 —— 板卡是独立控制器。
bool App::machineBusy()
{
    Runtime& rt = Runtime::get();
    if (rt.running())
        return true;                 // 作业在跑
    if (!rt.motion().connected())
        return false;
    const BoardStatus st = rt.motion().lastStatus();
    if (st.stopInMs > 0)
        return true;                 // 停机倒计时还在走（轴还在转）
    if (st.moving)
        return true;                 // 轴在动
    double v = st.curSpeed;
    if (v < 0.0) v = -v;
    return v > 0.1;                  // 实测还有转速
}

void App::requestClose()
{
    // 机器不动 → 直接走正常退出流程（平时关软件不该多一步）
    if (!machineBusy())
    {
        beginExit();
        return;
    }
    askClose_ = true;   // 机器还在动：弹确认框，**不**退出
    ui::perf::note("★[关窗] 机器还在动（运行中/停机倒计时/轴还在转）—— 弹确认框，不直接退出");
}

void App::drawCloseConfirm()
{
    if (!askClose_)
        return;

    // ★★ **不用 `BeginPopupModal`** —— 它的定位在这里不可靠。
    //   实测（2026-09-14）：弹是弹出来了，但被摆到主窗口内容区的**顶部**、
    //   还被父窗口的裁剪框切掉一行，**按钮根本看不见**（那就点不了）。
    //   改成自己画：**全屏遮罩 + 自己算居中的面板**，位置 100% 可控。
    //   ⚠ 调用点必须在某个窗口**里面**（见 renderFrame 里那句注释）。
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);

    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.55f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    const bool open = ImGui::Begin("##close_dim", nullptr,
                                   ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                                   ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoBringToFrontOnFocus |
                                   ImGuiWindowFlags_NoNavFocus);
    ImGui::PopStyleVar();
    if (open)
    {
        const float w = 560.0f;
        ImGui::SetCursorPos(ImVec2((vp->Size.x - w) * 0.5f, vp->Size.y * 0.34f));
        ImGui::BeginChild("##close_panel", ImVec2(w, 0),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        ImGui::Dummy(ImVec2(0, 6));
        ImGui::PushStyleColor(ImGuiCol_Text, theme::warnColor());
        ImGui::TextUnformatted("⚠ 机器还在运行 / 转动");
        ImGui::PopStyleColor();
        ImGui::Separator();
        ImGui::TextUnformatted("· 转盘不会因为关掉软件而停 —— 板卡是独立控制器，它会继续转");
        ImGui::TextUnformatted("· 直接关掉，板卡会留在转动状态，下次开机要「打开卡」才会被停");
        ImGui::TextUnformatted("· 建议按下面【停止并退出】：先给板卡发停机命令，再释放资源退出");
        ImGui::Dummy(ImVec2(0, 10));

        ImGui::PushStyleColor(ImGuiCol_Button, theme::ngColor());
        if (ImGui::Button("停止并退出", ImVec2(190, 44)))
        {
            askClose_ = false;
            if (Runtime::get().motion().connected())
                Runtime::get().motion().sendStopAxisNow();   // 立即停轴（不带报警）
            beginExit();
        }
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("先给板卡发「立即停轴 + 断进料」（不带报警），再分步释放资源退出。");

        ImGui::SameLine();
        if (ImGui::Button("取消", ImVec2(130, 44)))
            askClose_ = false;

        ImGui::Dummy(ImVec2(0, 4));
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
        ImGui::TextUnformatted("（没有「直接退出」—— 那样会把机器留在转动状态）");
        ImGui::PopStyleColor();
        ImGui::EndChild();
    }
    ImGui::End();
    ImGui::PopStyleColor();
}

// ==================== ★★ 加密狗（许可）====================
//
// 用户 2026-09-15：「打开软件，如果没有加密狗就提示；**运行过程中拔出也不行**」。
//
// 两种情形共用这一块遮罩：
//   ① **启动被挡**（`dongleBlocked_`）—— 那时**什么硬件都没开**，等插好后点「重试」即可继续；
//   ② **运行中被拔**（`dongleLost()`）—— 已经停机了，提示一句，点「确定」收起（插回后能重新「开始」）。
//
// ⚠ 画法与 `drawCloseConfirm()` 一致（全屏遮罩 + 自己算居中面板）—— 那里写了为什么
//   不能用 `BeginPopupModal`（会被裁掉按钮）。
void App::drawDongleModal()
{
    const bool blocked = dongleBlocked_;
    const bool lost    = dongleLost() && !dongleModalShown_;
    if (!blocked && !lost)
        return;

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.72f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    const bool open = ImGui::Begin("##dongle_dim", nullptr,
                                   ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                                   ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoBringToFrontOnFocus |
                                   ImGuiWindowFlags_NoNavFocus);
    ImGui::PopStyleVar();
    if (open)
    {
        const float w = 560.0f;
        ImGui::SetCursorPos(ImVec2((vp->Size.x - w) * 0.5f, vp->Size.y * 0.34f));
        ImGui::BeginChild("##dongle_panel", ImVec2(w, 0),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        ImGui::Dummy(ImVec2(0, 6));

        ImGui::PushStyleColor(ImGuiCol_Text, theme::ngColor());
        ImGui::SetWindowFontScale(1.5f);
        ImGui::TextUnformatted(blocked ? "未检测到加密狗" : "加密狗已被拔出");
        ImGui::SetWindowFontScale(1.0f);
        ImGui::PopStyleColor();
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, 4));

        if (blocked)
        {
            std::string why;
            {
                std::lock_guard<std::mutex> lk(startupMtx_);
                why = startupMsg_;
            }
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
            ImGui::TextWrapped("%s", why.c_str());
            ImGui::PopStyleColor();
            ImGui::Dummy(ImVec2(0, 4));
            ImGui::TextUnformatted("请插入加密狗（U 盘形状那个），然后点「重试」。");
            ImGui::Dummy(ImVec2(0, 6)); 
            // ⚠ **什么硬件都还没开** —— 重试是干净的，不会重复开相机/板卡
            if (ImGui::Button("重试", ImVec2(140, 40)))
                retryDongleStartup();
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Button, theme::warnColor());
            if (ImGui::Button("退出", ImVec2(140, 40)))
                beginExit();
            ImGui::PopStyleColor();
        }
        else
        {
            ImGui::TextUnformatted("运行中检测不到加密狗 —— 请插回。不影响运行，只是提醒。");
            ImGui::Dummy(ImVec2(0, 4));
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
            ImGui::TextWrapped("插回后这条提示会自动消失，不用做别的操作。");
            ImGui::PopStyleColor();
            ImGui::Dummy(ImVec2(0, 6));
            if (ImGui::Button("确定", ImVec2(140, 40)))
                dongleModalShown_ = true;      // 只弹一次，别每帧糊在脸上
        }

        ImGui::Dummy(ImVec2(0, 6));
        ImGui::EndChild();
    }
    ImGui::End();
    ImGui::PopStyleColor();
}

// 点「重试」：还没插好就**就地更新原因**（框不关）；插好了就重跑启动流程。
void App::retryDongleStartup()
{
    std::string why;
    if (!donglePresent(&why))
    {
        std::lock_guard<std::mutex> lk(startupMtx_);
        startupMsg_ = why;                     // 还是那句人话：没插 / 组件缺失
        return;
    }

    coreLog("[加密狗] 重试：已检测到，继续启动流程");
    dongleBlocked_ = false;
    startupDone_.store(false);                 // 重新显示启动进度浮层
    if (startupTh_.joinable())
        startupTh_.join();                     // 上一轮已经 return 了，join 是安全的
    startupTh_ = std::thread(&App::runStartupWork, this);
}

void App::beginExit()
{
    if (exiting_)
        return;
    exiting_  = true;
    exitStep_ = 0;
    setStatus("正在退出…");
    coreLog("[退出] 用户点了「退出」按钮，开始分步释放资源");
}

// 每一步的文案。**必须和 Runtime::shutdownStep 一一对应**（同序、同步数）。
static const char* exitStepLabel(int i)
{
    switch (i)
    {
    case 0: return "正在停止参数下发…";
    case 1: return "正在停止作业（流水线 / 聚合器 / 运控发送）…";
    case 2: return "正在停相机…";
    case 3: return "正在断开运控子进程…";
    case 4: return "正在释放流水线与设备…";
    default: return "正在收尾…";
    }
}

bool App::runOneExitStep()
{
    // 把当前这一步的文案**再画一帧**的时间留给界面是不必要的 ——
    // 调用点是在 renderFrame()（已 SwapBuffers）之后，所以屏幕上此刻显示的
    // 正是当前步的文案，接着执行它就行：阻塞也阻塞在"已经呈现出来的那一帧"之后。
    ui::perf::step(exitStepLabel(exitStep_));

    if (exitStep_ < Runtime::kShutdownSteps)
        Runtime::get().shutdownStep(exitStep_);

    ++exitStep_;
    // 页面（带 GL 纹理）也要在 GL 上下文销毁之前拆掉，交给 shutdown() 里那句做。
    return exitStep_ > Runtime::kShutdownSteps;
}

void App::drawExitOverlay()
{
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 center = ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f,
                                 vp->WorkPos.y + vp->WorkSize.y * 0.5f);
    ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(560, 0), ImGuiCond_Always);
    ImGui::Begin("##exiting", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs);

    ImGui::PushFont(fontTitle_);
    ImGui::TextUnformatted("正在退出");
    ImGui::PopFont();
    ImGui::Separator();

    ImGui::TextUnformatted(exitStepLabel(exitStep_));
    ImGui::Dummy(ImVec2(0, 4));
    float frac = static_cast<float>(exitStep_) / static_cast<float>(Runtime::kShutdownSteps);
    if (frac > 1.0f)
        frac = 1.0f;
    ImGui::ProgressBar(frac, ImVec2(-1, 24));
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::TextDisabled("正在释放相机、板卡与流水线资源，请稍候（不要强制结束进程）");

    ImGui::End();
}

void App::shutdown()
{
    // ★ 退出也按"步"留痕，理由和开机白屏那次一样：
    //   用户报过「点 X 关软件有时候弹异常」——而 Windows 的"未响应"弹窗
    //   正是**某一步卡住不返回**（卡住的函数没法自己记日志，它的 RAII 析构不执行）。
    //   所以每一步**进去之前**先记一行：真卡住了，日志最后一条就是卡在哪一步。
    ui::perf::step("shutdown: 开始");
    // 加密狗巡检线程先停（它每 10 秒会调一次 dll；拆 Runtime 之前停干净）
    stopDongleWatch();

    // 启动线程必须 join 掉再拆 Runtime，否则它可能还在用 Runtime。
    // ⚠ 这一步可能**很久**：开机要开 4 台相机（实测 ~4.6s）。
    //   如果用户在开机途中就点 X，这里要一直等到开机跑完 ——
    //   窗口不泵消息，Windows 就会弹"程序未响应"。这是"有时候"的正常来源之一。
    if (startupTh_.joinable())
        startupTh_.join();
    ui::perf::step("shutdown: 启动线程已 join");

    // 退出前把台架与算法配置写回（台数、每台相机、每台算法、运控参数）。
    // 写失败不拦退出 —— 配置丢了是小事，退不出去是大事。
    if (!configPath_.empty())
        Runtime::get().saveConfig(configPath_);
    // ★ 统计也补落一次盘（用户 2026-09-14：「是**关软件写一次**还是**一分钟写一次**」
    //   —— 两个都要：平时一分钟一次，退出时再补一次，保证最后一次改动不丢）。
    Runtime::get().saveStats();
    ui::perf::step("shutdown: 配置已回写");

    Runtime::get().shutdown();
    ui::perf::step("shutdown: Runtime 已拆（相机/流水线/运控）");

    // ★★ 页面必须在 **GL 上下文销毁之前** 拆掉。
    //
    //   运行画面每一格画布都持有一个 `TextureSlot`，它的析构会调
    //   `glDeleteTextures` 和 `glx::ext().DeleteBuffers(...)`。
    //   而 `~App()` 里那句 `pages_.clear()` 是在 `main()` 返回之后才跑的 ——
    //   那时 `cleanupDeviceGL()` 已经把上下文 `wglDeleteContext` 掉了。
    //   于是**每一次**关闭都在"没有当前上下文"的情况下调 GL，
    //   而且 `DeleteBuffers` 还是 `wglGetProcAddress` 取回来的函数指针
    //   （对应的 ICD 上下文已经没了）。
    //
    //   多数驱动会把它当空操作糊弄过去，所以平时看不出问题；
    //   但不是所有驱动、也不是所有时候都这样 —— 这就是
    //   「点 X 关软件**有时候**弹异常、有时正常」的来源。
    //
    //   放在这里：上下文仍然 current（cleanupDeviceGL 还在下面没执行），
    //   纹理能被正常、及时地释放。
    pages_.clear();
    ui::perf::step("shutdown: 页面已拆（纹理已释放）");

    if (ImGui::GetCurrentContext())
    {
        ImGui_ImplOpenGL3_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImPlot::DestroyContext();   // 必须在 ImGui 之前拆（它挂在 ImGui 上下文上）
        ImGui::DestroyContext();
    }
    cleanupDeviceGL();
    ui::perf::step("shutdown: ImGui/GL 已拆");
    if (hwnd_)
    {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    if (wc_.lpszClassName)
        UnregisterClassW(wc_.lpszClassName, hInst_);
}

LRESULT CALLBACK App::wndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;

    App* app = s_inst_;
    if (msg == WM_NCCREATE)
    {
        const auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        app = static_cast<App*>(cs->lpCreateParams);
        s_inst_ = app;
        SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    else if (app == nullptr)
    {
        app = reinterpret_cast<App*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
    }

    switch (msg)
    {
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) // 屏蔽 Alt 菜单
            return 0;
        break;
    case WM_CLOSE:
        // ★★★ 点 X **不再直接退**（用户 2026-09-14 实测：轴在转，点 X 一点提示都没有
        //   就关了，机器还在转）。改成"机器还在动就弹确认框"。
        //   ⚠ **不能在这里 PostQuitMessage** —— 那会绕过确认框直接退。
        //     真正的退出由确认框里的按钮走 beginExit()。
        if (app)
            app->requestClose();
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

} // namespace yj
