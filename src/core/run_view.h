#pragma once

#include <string>

#include "core/config_store.h"   // ini::（软件级设置存的是 XML）

namespace yj {

// ★★ 运行画面的显示开关（十字线 / 网格 / 叠加 / 跟随判定 / 列数）。
//
//   用户 2026-09-21：「运行页，我取消十字架，**要保存这个状态**，
//     下次启动就不应该有这个十字架」。
//   原来这五个是 `RunPage` 的普通成员，**从来没落过盘** → 每次重开都回到默认值
//   （而十字线默认是**开**的），用户看到的就是"取消了、重开又出来了"。
//
//   位置：**软件级设置** —— 存 `<exe 旁>/app.xml` 的 `app` 段，
//   **改了立即存**，和「开机自动初始化」「测试页模型文件夹」同一条规矩。
//   ⚠ **不跟产品走**：换个产品不该把这几个显示开关也换掉
//     （"看着方不方便"是这台机器上的习惯，不是产品的参数）。
//
//   ★ 为什么这个小东西放在 `core/` 而不是 UI 里：存/读**必须只有一份实现** ——
//     App 写盘、界面读值、测试验证，三处都走这里，键名就不可能走岔
//     （本工程已经吃过"两边各写一遍、候选清单不一致"的账，见 detector 的类别文件）。
struct RunView {
    bool cross        = true;   // 图像中心十字线（默认开 —— 用户 2026-09-12 点名要的）
    bool grid         = false;  // 网格（默认关）
    bool overlay      = true;   // 叠加检测框 / 判定（默认开）
    bool followJudged = true;   // 跟随判定（默认开，理由见 ui/run_page.h）
    int  columns      = 3;      // 网格列数 1~4

    // ★ 用来判断"到底改没改" —— `App::setRunView` 靠它**避免白写盘**：
    //   列数是个滑条，拖动时每变一档都会通知一次，不比较就会反复写 app.xml
    //   （每写一次还往 ui_perf.log 记一行 → 日志被刷屏）。
    //   ⚠ C++17 **不会**由 `==` 自动生成 `!=`，要写就写全（本工程已经踩过一次）。
    bool operator==(const RunView& o) const
    {
        return cross == o.cross && grid == o.grid && overlay == o.overlay &&
               followJudged == o.followJudged && columns == o.columns;
    }
    bool operator!=(const RunView& o) const { return !(*this == o); }
};

// 段名（与其它软件级设置同一个 `app` 段）
inline constexpr char kRunViewSection[] = "app";

// 写进 doc。⚠ 键名与 `getRunView` **成对**，改一处就要改另一处
//   （test_core 里有往返用例钉着：只改一边会当场红）。
inline void putRunView(ini::Document& d, const RunView& v)
{
    ini::put(d, kRunViewSection, "runcross",   v.cross);
    ini::put(d, kRunViewSection, "rungrid",    v.grid);
    ini::put(d, kRunViewSection, "runoverlay", v.overlay);
    ini::put(d, kRunViewSection, "runfollow",  v.followJudged);
    ini::put(d, kRunViewSection, "runcols",    static_cast<long>(v.columns));
}

// 从 doc 读回来。
// ★ 每一项的默认值都传 `def` 里的那一项 —— "app.xml 里没有这一项"时保持默认，
//   而不是被写死成某个值（本工程在 hasoutput 那处吃过"叠加读盘把值清掉"的亏）。
inline RunView getRunView(const ini::Document& d, const RunView& def)
{
    RunView v = def;
    v.cross        = ini::getBool(d, kRunViewSection, "runcross",   def.cross);
    v.grid         = ini::getBool(d, kRunViewSection, "rungrid",    def.grid);
    v.overlay      = ini::getBool(d, kRunViewSection, "runoverlay", def.overlay);
    v.followJudged = ini::getBool(d, kRunViewSection, "runfollow",  def.followJudged);
    v.columns      = static_cast<int>(
        ini::getLong(d, kRunViewSection, "runcols", static_cast<long>(def.columns)));
    // 列数在界面上是个 1~4 的滑条 —— 配置被手改坏了也得夹回来，否则网格会画乱
    if (v.columns < 1) v.columns = 1;
    if (v.columns > 4) v.columns = 4;
    return v;
}

} // namespace yj
