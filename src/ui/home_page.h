#pragma once

#include <string>
#include <vector>

#include "app/page.h"

namespace yj {

// 主页（第 1 条）：产品管理 / 选项项目 / 开始 / 停止 / 清报警 / 结果统计，
// 并可设置「开机默认打开哪个项目」。
class HomePage : public Page {
public:
    const char* title() const override { return "主页"; }
    const char* id() const override { return "home"; }

    void draw() override;

private:
    void drawProjectBar();
    void drawControlBar();
    void drawOverview();
    void drawAlarms();


    // 「初始化」上一次的结果。状态栏一闪而过，界面上留一份。
    std::string sayInitResult_;

    std::vector<std::string> projects_{"默认项目", "示例产品", "样品试制"};
    int  currentProject_ = 0;
    bool bootOpenLast_   = true;
};

} // namespace yj
