#pragma once

namespace yj {

class App;

namespace nav {

// 左侧导航栏（第 18 条：左边要有导航页）。
// 由 App 在根布局里调用，负责画按钮并处理页面切换。
void draw(App& app, float width);

} // namespace nav
} // namespace yj
