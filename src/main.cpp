#include <cstdlib>

#include "app/app.h"
#include "core/crash_guard.h"              // installCrashGuard()（闪退自证）
#include "core/infer/rfdetr_detector.h"   // registerRfDetrDetector()
#include "motion/motion_host.h"

// imgui_yj —— 转盘机视觉检测系统（新架构）
// 技术栈：VS2019 + C++17 + Dear ImGui(docking) + OpenGL(WGL) + OpenCV 3.4.12
//
// ★ 命令行分流：同一个 EXE 既是主程序，也是运控子进程的宿主。
//   带 --motion-host 就是后者 —— 照母工程 main.cpp:255-267 的做法
//   （a_move_car_process_proxy.cpp:93 起的也是 applicationFilePath()，
//    分发时只有一个 exe，不担心子进程程序漏拷或版本搞混）。
//   分流必须放在**最前面**：宿主进程不能建窗口、不能起相机、不能碰 Runtime，
//   否则一个运控从属进程会顺带把整条视觉链路也拉起来。
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/,
                   LPSTR /*lpCmdLine*/, int /*nCmdShow*/)
{
    // ★★ **第一件事**就是装崩溃自证（2026-09-23）—— 比建窗口、比注册后端都早：
    //   现场「闪退」在 `ui_perf.log` 里查不到原因（正常退出会写 `[退出] 1/5..5/5`，
    //   而现场两份日志都是**跑到一半戛然而止**、一行都没有）。
    //   装上之后，任何未处理异常都会在 exe 旁留下 `ui_perf_fatal.log`
    //   （异常码 + 模块偏移 + **当时在哪一页** + 日志末尾）和一个 `crash_*.dmp`。
    //   ⚠ 放在子进程分流**之前**：运控宿主崩了同样要留证据。
    yj::installCrashGuard();

    // 这是 WIN32 子系统的程序，没有 main(argc, argv)；
    // MSVC 提供的 __argc/__argv 在 WinMain 里照样可用。
    if (yj::motionHostRequested(__argc, __argv))
    {
        // ★ 运控子进程**没有窗口**（用户 2026-09-12：「运控应急窗口要删除，
        //   不要这个东西」）。它就是一个纯后台进程：跑三条管道、执行控制命令、
        //   推状态给主程序。原来那两档宿主窗口（ImGui 满功能 / 纯 Win32 降级）
        //   连代码一起删掉了 —— 所以这里不再注册任何窗口工厂。
        return yj::runMotionHostFromCommandLine(__argc, __argv);
    }

    // ★★ **必须显式注册 RF 后端的分派钩子**，不能指望"静态初始化自己会跑"。
    //   原来 `rfdetr_detector.cpp` 里那个静态注册对象是**内部链接 + 无人引用**，
    //   Release 的 `/OPT:REF` 把它连同初始化器一起裁掉了 —— 现象是
    //   **exe 里 RF 的代码都在，可运行时工厂是 nullptr，永远回退到桩**，
    //   而且只在 stderr 上说一句（GUI 没人接，等于没说）。
    //   ⚠⚠ **本工程只有 RF 一个后端** —— 那样整条链路会**静默变成桩**，界面照样绿。
    //   2026-09-15 定位；详见 `core/infer/rfdetr_detector.h` 的说明。
#if YJ_ENABLE_RF
    yj::registerRfDetrDetector();
#endif

    yj::App app;
    if (!app.init(hInstance))
        return 1;

    const int rc = app.run();
    app.shutdown();
    return rc;
}
