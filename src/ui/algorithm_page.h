#pragma once

#include <string>
#include <vector>

#include "app/page.h"
#include "app/texture.h"
#include "core/algorithm_config.h"

namespace yj {

// 算法设置页（第 9/12 条）。
//
// 关键：**每台相机各自一套算法与模型**，不是全软件共用一套。
// 所以这一页顶部先选相机，下面的模型/阈值/过滤/ROI 全部是那台相机的配置。
class AlgorithmPage : public Page {
public:
    const char* title() const override { return "算法设置"; }
    const char* id() const override { return "algorithm"; }

    void draw() override;
    void onActivated() override;

private:
    void drawCameraTabs();
    void drawModel();
    void drawModelFile();      // 模型文件：浏览 / 打开文件夹 / 加载 / 状态
    void drawModelStatus();    // ★ 模型状态徽标（四态，一眼看出载没载上）
    void drawThresholds();
    void drawClassRules();
    void drawRois();
    void drawClassRefEditor(const char* label, std::vector<ClassRef>& sel,
                            const AlgorithmConfig& algo);

    // ★ 底部图像视图：给 ROI 一个"看得见"的落点。
    //   用户 2026-09-12：「最后有地方显示一张图，不然我 roi 都不知道放哪里」。
    //   支持：点选 / 拖动移动 / 右下角手柄改尺寸。
    void drawRoiCanvas();

    // 选模型文件夹失败的原因，**留在页面上**直到下次选对
    //   （状态栏那句话会被后面的操作顶掉，看不到）
    std::string pickHint_;
    int  cam_ = 0;      // 当前正在编辑哪台相机的算法
    int  selectedRoi_ = 0;

    // ROI 重命名弹窗的临时状态（用户 2026-09-12 要的右键菜单里的一项）
    int  renameFor_  = -1;
    bool renameOpen_ = false;
    char renameBuf_[128] = {};

    // ★ 类别名**来自检测器**（Runtime::algorithmClassNames），不再自己读文件。
    //   原来页面自己 fopen 读一遍，而它认的候选文件和检测器认的**不一样**
    //   （页面多认 obj.txt/labels.txt，检测器多认 <模型名>.txt）——
    //   于是可能"界面显示 3 类、实际跑的是 class_0/1/2"，还没人提示。
    std::vector<std::string> classNames_;
    std::string              classNamesForCam_;   // 上面那份是对哪台相机取的（换相机要重取）

    // ★ 「只看底图」：默认**关** —— 画布优先显示"算法判过的那一帧 + 框 + 结论"，
    //   因为用户要看的正是"处理后的图"。勾上则改看底图（纯粹摆 ROI 的参照）。
    bool showBaseOnly_ = false;

    // ---- 底部图像视图的状态 ----
    TextureSlot tex_;
    uint64_t    lastFrameId_ = 0;

    // 拖动状态：拖的是第几个 ROI、拖的是"整块"还是"右下角手柄"
    int   dragRoi_   = -1;
    bool  dragResize_ = false;
    ImVec2 dragStartMouse_{0, 0};
    Rect  dragStartRect_{0, 0, 0, 0};
};

} // namespace yj
