#pragma once

namespace yj {

// 页面基类。所有页面由 App 持有并驱动，切换时触发 onDeactivated/onActivated。
class Page {
public:
    virtual ~Page() = default;

    // 导航栏上显示的名字（UTF-8）
    virtual const char* title() const = 0;
    // 稳定标识，用于 ImGui ID 与页面查找（英文，唯一）
    virtual const char* id() const = 0;

    // 每帧绘制页面内容（已在 content 区域内）
    virtual void draw() = 0;

    virtual void onActivated() {}
    virtual void onDeactivated() {}

    // ★★ 存盘**之前**的回写钩子（由 App::savePageConfig 调用，part 见 Runtime::CfgPart）。
    //
    //   存在的理由：`saveConfig` 存的是 **Runtime 里的配置**，它不知道页面上还有
    //   "草稿"这回事。控件直接绑 Runtime 的页面（相机/算法）天然一致，不用管；
    //   而**用页内草稿**的页面必须在这里把草稿推回 Runtime，
    //   否则"屏幕上改了、存下去是旧值"。
    //
    //   为什么挂在 App 这条路上、而不是各页自己那个「保存参数」按钮上：
    //   保存入口有两个 —— 各页的「保存参数」和产品页的「保存产品」（saveAllPages）。
    //   挂在按钮上的话，走产品页那条就漏了（而且**不报错**，又是一个静默失败）。
    //   挂在这里，两条路都经过，将来加第三个入口也自动覆盖。
    //
    //   运控页是第一个用户：它把 axis/io/points 三组草稿在这里回写
    //   （2026-09-13 用户报的「改了保存不了」就是漏了这一步）。
    virtual void onBeforeSaveConfig(int /*part*/) {}
};

} // namespace yj
