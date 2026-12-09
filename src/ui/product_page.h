#pragma once

#include <string>
#include <vector>

#include "app/page.h"

namespace yj {

// 产品（型号）管理页。
//
// 「产品」= `products/<名字>/` 一个文件夹（camera/algorithm/motion/stats 四份 xml + 底图）。
// 换产品 = 换一整套相机/算法/运控参数。
//
// ★★ 2026-09-15 **整页重做**：在这之前这一页是个**壳子** ——
//    列表是**页内硬编码的 3 条**（默认产品 / 示例产品 A / 样品试制），
//    **从来不读磁盘**：
//      · 新建/复制/删除只动内存 → **关软件就没了**；
//      · 删掉的只是内存那一条 → **磁盘目录一个字没动**，重开又回来了；
//      · 「保存产品」倒是真存（`products/<名字>/` 确实写出来了），
//        可列表看不见它 —— 于是用户以为"我新建的工程丢了"。
//    用户 2026-09-15 原话：「产品管理里面玩复制了一个型号…怎么关闭软件再打开，
//    都没有见到我这个工程…我删除一个之前，都没有看见删除，打开软件还在，
//    这个产品管理，你是不是还没有完善呢」—— **他说得对**。
//
//    现在：列表**从磁盘扫**，四个动作**都落到目录上**（见 `App::listProducts` 等）。
//
// ⚠ 路径走 A 接口 + UTF-8 字符串，与 `ensureDir` / `ini::save` 保持一致
//   （**不自洽会出大问题**：新建目录与写配置落到两个不同名字的目录里）。
//   代码页的细节与"别用 Git Bash 的 ls 判断"那条，见 `app.h` 里那段说明。
class ProductPage : public Page {
public:
    const char* title() const override { return "产品管理"; }
    const char* id() const override { return "product"; }

    void draw() override;

    // 只画"列表 + 详情"这两块，**不带页面大标题** —— 供主页嵌入用。
    void drawEmbedded();

private:
    void drawList();
    void drawDetail();
    void refresh();          // 从磁盘重扫一遍产品列表

    std::vector<std::string> products_;   // ★ 磁盘上真实存在的产品（不再是写死的）
    int         selected_ = 0;
    char        newName_[64] = "";
    std::string lastMsg_;                 // 上一次动作的结果（成功/失败原因）

    // ★★ 2026-09-24 「改名」：列表里**右键 → 重命名…** 弹出的小窗口。
    //   以前这一页**根本没有改名的入口**（`App::renameProduct` 一直在，
    //   但**一个调用点都没有**）⇒ 用户"复制出来一个产品，名字改不了"，
    //   而产品名就是目录名，于是只能接受一个叫「xxx 副本」的工程。
    //   ★ 用 `char[]` 而不是原来的 `std::string`：`InputText` 要一块可写的定长缓冲
    //     （原先后头那个 `renameBuf_` 是个**从没用过**的 std::string 草稿）。
    char        renameBuf_[64] = "";
    bool        confirmRename_ = false;   // 用户要求开着「重命名」小窗口
    // ★ 「**打开动作只做一次**」用的边沿标志（与上面那个不是一回事）：
    //   ImGui 里 `OpenPopup` 是**每帧都得看到**它想开才开着的，而如果每帧都调，
    //   用户按 Esc 关掉之后**下一帧又被开回来** —— 现场会觉得"这个框关不掉"。
    //   ⇒ 用它把"打开"限制成一次上升沿；关掉时（Esc / 右上角叉 / 取消）两个标志一起清。
    bool        renamePopupLive_ = false;
    std::string renameTarget_;            // 正在给**哪个**产品改名（右键点中的那个）
    bool        renameFocus_ = false;     // 打开后**第一帧**：自动聚焦并全选（省得用户先删旧的）

    // 「删除」要**二次确认** —— 删的是整个产品目录，点错就没了
    bool        confirmDelete_ = false;
    std::string confirmName_;
};

} // namespace yj
