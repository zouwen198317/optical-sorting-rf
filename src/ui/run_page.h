#pragma once

#include <memory>
#include <string>
#include <vector>

#include "app/page.h"
#include "app/texture.h"
#include "imgui.h"

namespace yj {

// 运行画面（第 6/11 条）：多相机画布网格 + 右键菜单 + 缩放平移。
// 画面来自 Runtime 的显示通道（覆盖式，允许丢），与算法通道完全分离。
class RunPage : public Page {
public:
    const char* title() const override { return "运行画面"; }
    const char* id() const override { return "run"; }

    void draw() override;
    void onActivated() override;

private:
    struct Canvas {
        std::string name;
        bool        hasOutput = false;
        bool        saveOriginal = false;
        bool        saveOk = false;
        bool        saveNg = false;
        ImVec2      pan{0, 0};
        float       zoom = 1.0f;
        TextureSlot tex;
        uint64_t    lastFrameId = 0;
    };

    void syncCanvases();
    void drawToolbar();
    void drawCanvas(int index, const ImVec2& size);
    void drawContextMenu(int index);

    std::vector<std::unique_ptr<Canvas>> canvases_;
    // ★★ 下面这五个显示开关**不在本页存着** —— 它们的家是 App 的软件级设置
    //    （`App::RunView` → `<exe 旁>/app.xml`，**改了立即存**），
    //    每帧由 `draw()` 从那里取一次、工具栏改了就写回去。
    //
    //    为什么必须这样（用户 2026-09-21）：
    //      「运行页，我取消十字架，**要保存这个状态**，下次启动就不应该有这个十字架」。
    //      原来它们是本页的普通成员，**从来没落过盘** → 每次重开回默认值
    //      （十字线默认开）→ 用户看到的就是"取消了、重开又出来了"。
    //    ⚠ 与「开机自动初始化」「测试页模型文件夹」是同一条规矩（见 app.h）：
    //      界面上的开关，用户改了就得记住，而且**不该逼他去别的页点保存**。
    int  columns_   = 3;
    // ★ 默认**关**。用户 2026-09-12：「为什么会一个个网格？要去掉吧」——
    //   网格是画在**图像之上**的半透明白线（每 64 图像像素一条），
    //   看测量结果时等于给画面加了一层干扰。
    //   工具栏那个「网格」开关保留 —— 对 ROI / 点位位置时偶尔还用得上。
    bool showGrid_  = false;
    // 图像中心十字：对准 / 看偏心用。默认**开**（用户 2026-09-12 点名要的）。
    // 与网格不同，它只是中心一个小十字，不是铺满画面的白线，不挡观察。
    bool showCross_ = true;
    // ★ 显示模式（用户 2026-09-12 提的"这幅图可能不是这次的"）：
    //   ★ **默认开** —— 用户 2026-09-12 实测反馈：「看不到 NG 或 OK，只显示本帧尚未判定」。
    //     原因是实时模式下"显示帧 == 判定帧"几乎永远不成立（显示每帧都换，
    //     判定慢一个算法周期），于是**叠加永远画不出来**。
    //     改成默认跟随判定后：显示的就是判过的那一帧 + 它的框，**永远看得到 NG/OK**，
    //     代价只是画面慢一个算法耗时（硬触发下本来就差不多）。
    //     想看纯实时画面（不要叠加）时，把这个勾去掉即可。
    bool followJudged_ = true;
    // 是否叠加检测框/判定（默认开）
    bool showOverlay_ = true;
    int  syncedCount_ = -1;
    int  selected_  = 0;

    // 双击某路 → 它占满整个画面区、其余隐藏；再双击复原（-1 = 正常网格）
    int  maximized_ = -1;
};

} // namespace yj
