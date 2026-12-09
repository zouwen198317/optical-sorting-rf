#include "ui/product_page.h"

#include <cstdio>

#include "app/app.h"
#include "app/file_dialog.h"
#include "core/runtime.h"
#include "app/theme.h"
#include "ui/ui_common.h"

namespace yj {

void ProductPage::draw()
{
    ui::pageTitle("产品管理", "一个产品 = 相机配置 + 算法配置 + ROI 判定规则");
    drawEmbedded();
}

void ProductPage::refresh()
{
    products_ = App::instance()->listProducts();
    if (selected_ >= static_cast<int>(products_.size()))
        selected_ = static_cast<int>(products_.size()) - 1;
    if (selected_ < 0)
        selected_ = 0;
}

void ProductPage::drawEmbedded()
{
    refresh();   // ★ 每帧从磁盘重扫一遍（产品就那么几个目录，开销可以忽略）——
                 //   这样手工往 products/ 里放一个文件夹，界面上也能看见。

    ui::section("产品管理");
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextWrapped("一个产品 = 一套 相机配置 + 算法配置 + ROI 判定规则。"
                       "每个产品是 exe 旁 products/<名字>/ 下的一个文件夹。");
    ImGui::PopStyleColor();

    if (!lastMsg_.empty())
        ImGui::TextColored(theme::okColor(), "%s", lastMsg_.c_str());

    ImGui::Dummy(ImVec2(0, 4));
    drawList();

    ImGui::SameLine();
    ImGui::BeginChild("##product_detail", ImVec2(0, 0), ImGuiChildFlags_Borders);
    drawDetail();
    ImGui::EndChild();
}

void ProductPage::drawList()
{
    ImGui::BeginChild("##product_list", ImVec2(300.0f, 0), ImGuiChildFlags_Borders);

    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##newname", "新产品名称…", newName_, sizeof(newName_));

    App* app = App::instance();
    const bool hasSel = (selected_ >= 0 && selected_ < static_cast<int>(products_.size()));
    const std::string selName = hasSel ? products_[static_cast<size_t>(selected_)] : std::string();

    // ---- 新建 ----
    if (ImGui::Button("新建", ImVec2(88, 0)) && newName_[0] != '\0')
    {
        std::string err;
        if (app->createProduct(newName_, &err))
        {
            lastMsg_ = std::string("已新建：") + newName_;
            newName_[0] = '\0';
            refresh();
        }
        else
        {
            lastMsg_ = "★ 新建失败：" + err;
        }
    }
    ImGui::SameLine();
    // ---- 复制（拷目录）----
    if (!hasSel)
        ImGui::BeginDisabled(true);
    if (ImGui::Button("复制", ImVec2(88, 0)) && hasSel)
    {
        const std::string to = selName + " 副本";
        std::string err;
        if (app->copyProduct(selName, to, &err))
        {
            lastMsg_ = "已复制：" + selName + " → " + to;
            refresh();
        }
        else
        {
            lastMsg_ = "★ 复制失败：" + err;
        }
    }
    if (!hasSel)
        ImGui::EndDisabled();

    ImGui::SameLine();
    // ---- 删除（**二次确认**）----
    if (!hasSel || products_.size() <= 1)
        ImGui::BeginDisabled(true);
    if (ImGui::Button("删除", ImVec2(88, 0)) && hasSel)
    {
        confirmDelete_ = true;
        confirmName_   = selName;
    }
    if (!hasSel || products_.size() <= 1)
        ImGui::EndDisabled();

    ImGui::Dummy(ImVec2(0, 4));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 4));

    // ---- 列表 ----
    const std::string cur = app->productName();
    for (int i = 0; i < static_cast<int>(products_.size()); ++i)
    {
        ImGui::PushID(i);
        const std::string& name = products_[static_cast<size_t>(i)];
        const bool isCur = (name == cur);

        if (isCur)
            ImGui::PushStyleColor(ImGuiCol_Text, theme::okColor());
        // 正在用的那个后面挂个标记，一眼看得出"当前在哪"
        const std::string label = isCur ? (name + "   ← 当前") : name;
        if (ImGui::Selectable(label.c_str(), i == selected_, 0, ImVec2(0, 26)))
            selected_ = i;
        if (isCur)
            ImGui::PopStyleColor();

        // ★★ 2026-09-24 右键菜单 —— 用户要的「**所有产品都能改名**」的入口。
        //
        //   背景：以前这一页**根本没有改名的路**（`App::renameProduct` 一直在，
        //   但**一个调用点都没有**）⇒ 用户「复制出来一个产品，名字改不了」，
        //   而产品名就是目录名，于是只能接受一个叫「xxx 副本」的工程。
        //
        //   · 菜单里这几条与左边的按钮 / 右边的详情是**同一批动作**（同一批 App 调用），
        //     只是就近能点 —— 不新增任何"另一条路"，免得两条路行为不一致；
        //   · ★ 右键**哪一行**就把选中挪到哪一行：不然用户在 A 行上右键、
        //     改的却是别处选中的 B —— 而改名/删除都是**不可逆**的，这种错要不得。
        if (ImGui::BeginPopupContextItem("##product_ctx"))
        {
            selected_ = i;
            ImGui::TextDisabled("%s", name.c_str());
            ImGui::Separator();

            if (ImGui::MenuItem("重命名…"))
            {
                renameTarget_ = name;
                // 带上原名当草稿：现场多半是"改个后缀"，留着原地改比从空开始快
                std::snprintf(renameBuf_, sizeof(renameBuf_), "%s", name.c_str());
                renameFocus_   = true;    // 打开后第一帧自动聚焦并全选
                confirmRename_ = true;
            }
            if (ImGui::MenuItem("切换到它", nullptr, false, !isCur))
            {
                std::string err;
                if (app->switchProduct(name, &err))
                    lastMsg_ = "已切换到产品：" + name;
                else
                    lastMsg_ = "★ 切换失败：" + err;
            }
            if (ImGui::MenuItem("设为开机默认"))
            {
                app->setDefaultProduct(name);
                lastMsg_ = "已把「" + name + "」设为开机默认产品";
            }
            if (ImGui::MenuItem("打开这个文件夹"))
                filedlg::revealInExplorer(app->productDirOf(name));

            ImGui::Separator();
            // 「当前正在用的」不许删（删了之后所有保存都会失败，见 deleteProduct）；
            // 只剩一个时也不许删（那样软件没产品可用了）。两条都在这里置灰。
            if (ImGui::MenuItem("删除…", nullptr, false,
                                !isCur && products_.size() > 1))
            {
                confirmDelete_ = true;
                confirmName_   = name;
            }
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }
    if (products_.empty())
        ImGui::TextDisabled("（products/ 下还没有任何产品）");

    ImGui::EndChild();
}

void ProductPage::drawDetail()
{
    if (products_.empty())
    {
        ImGui::TextUnformatted("（无产品）");
        return;
    }

    App* app = App::instance();
    const std::string name = products_[static_cast<size_t>(selected_)];
    const bool isCur = (name == app->productName());

    ui::section("基本信息");
    {
        ImGui::Text("名称：%s", name.c_str());
        ImGui::SameLine();
        if (isCur)
            ImGui::TextColored(theme::okColor(), "（当前正在用）");
        else
            ImGui::TextDisabled("（当前用的是：%s）", app->productName().c_str());

        // 目录路径摆出来 —— 现场要能直接去资源管理器看
        const std::string dir = app->productDirOf(name);
        ImGui::TextDisabled("%s", dir.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("打开这个文件夹"))
            filedlg::revealInExplorer(dir);

        if (isCur)
        {
            Runtime& rt = Runtime::get();
            ImGui::Text("图像保存目录：%s", rt.imageSaveRoot().empty()
                        ? "（未设置）" : rt.imageSaveRoot().c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("选择保存目录"))
            {
                std::string root = rt.imageSaveRoot();
                if (filedlg::pickFolder("选择图像保存根目录", root))
                {
                    rt.setImageSaveRoot(root);
                    app->savePageConfig(Runtime::CfgCamera);
                }
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("打开保存目录") && !rt.imageSaveRoot().empty())
                filedlg::revealInExplorer(rt.imageSaveRoot());
        }
    }

    ui::section("挂载");
    {
        // ★ 取**实际台数**（原来结构体里硬编码 5，跟实际不联动）。
        ImGui::Text("相机数量：%d", Runtime::get().cameraCount());
        ImGui::SameLine(220);
        if (ImGui::SmallButton("去配置相机##p"))
            app->switchPageById("camera");

        // ★ 本工程的算法就是 RF-DETR 那一条路（yj 那边叫 det1 —— **别照抄**）。
        //   原来这里写的是「算法：YOLOv8」—— 那是从 yj 拷过来的残留，
        //   而本工程**根本没有 YOLO**（用户 2026-09-15：「算法他不是 yolo」）。
        ImGui::Text("算法：RF 检测模型");
        ImGui::SameLine(220);
        if (ImGui::SmallButton("去配置算法##p"))
            app->switchPageById("algorithm");
    }

    ui::section("操作");
    {
        // ---- 切换到它 ----
        if (isCur)
            ImGui::BeginDisabled(true);
        if (ImGui::Button("切换到它", ImVec2(160, 34)) && !isCur)
        {
            std::string err;
            if (app->switchProduct(name, &err))
                lastMsg_ = "已切换到产品：" + name;
            else
                lastMsg_ = "★ 切换失败：" + err;
        }
        if (isCur)
            ImGui::EndDisabled();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("换产品 = 重新读它那一套相机/算法/运控配置。\n"
                              "⚠ 相机要重开一次（约几秒），所以**跑着的时候不允许切**。");

        ImGui::SameLine();
        if (ImGui::Button("保存产品（相机+算法+运控）", ImVec2(280, 34)))
            app->saveAllPages();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("把**当前**三页的参数存到**当前正在用**的产品目录。\n"
                              "要存到别的产品：先「切换到它」，再点这个。");

        ImGui::SameLine();
        // ---- 设为默认（开机用它）----
        if (ImGui::Button("设为默认", ImVec2(120, 34)))
        {
            app->setDefaultProduct(name);
            lastMsg_ = "已把「" + name + "」设为开机默认产品";
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("存进 <exe 旁>/app.xml，下次开软件就用它。\n现在默认的是：%s",
                              app->defaultProduct().empty() ? "（没设）" : app->defaultProduct().c_str());
    }

    // ---- 删除确认（自绘遮罩式的弹窗，与工程其它确认框一致）----
    if (confirmDelete_)
    {
        ImGui::OpenPopup("删除产品##confirm");
        if (ImGui::BeginPopupModal("删除产品##confirm", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::TextColored(theme::ngColor(), "确定删除产品「%s」吗？", confirmName_.c_str());
            ImGui::TextWrapped("会把它整个目录（相机/算法/运控配置 + 底图 + 统计）一起删掉，"
                               "**不可恢复**。");
            ImGui::Dummy(ImVec2(0, 6));
            if (ImGui::Button("取消", ImVec2(120, 34)))
            {
                confirmDelete_ = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Button, theme::ngColor());
            if (ImGui::Button("删除", ImVec2(120, 34)))
            {
                std::string err;
                if (app->deleteProduct(confirmName_, &err))
                {
                    lastMsg_ = "已删除产品：" + confirmName_;
                    refresh();
                }
                else
                {
                    lastMsg_ = "★ 删除失败：" + err;
                }
                confirmDelete_ = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopStyleColor();
            ImGui::EndPopup();
        }
    }

    // ---- 重命名（右键菜单「重命名…」）----
    // ★ 「打开」是**上升沿**（见 `renamePopupLive_` 的说明）：每帧都 `OpenPopup`
    //   会让 Esc 关掉的窗口下一帧又开回来，用户以为"卡住了"。
    if (confirmRename_ && !renamePopupLive_)
    {
        ImGui::OpenPopup("重命名产品##confirm");
        renamePopupLive_ = true;
    }
    if (confirmRename_)
    {
        bool open = true;
        if (ImGui::BeginPopupModal("重命名产品##confirm", &open,
                                   ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::Text("把「%s」改名为：", renameTarget_.c_str());
            ImGui::Dummy(ImVec2(0, 4));

            ImGui::SetNextItemWidth(360.0f);
            // ★ 只在**第一帧**请求聚焦 + 全选：`SetKeyboardFocusHere` 是"下一帧聚焦一次"，
            //   每帧都调会让输入框每帧全选，用户一个字符都打不进去。
            const bool focusNow = renameFocus_;
            renameFocus_ = false;
            if (focusNow)
                ImGui::SetKeyboardFocusHere();
            ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue;
            if (focusNow)
                flags |= ImGuiInputTextFlags_AutoSelectAll;   // 打开就全选，直接打字即替换
            // ★ 回车 = 确认（现场多半是敲完就回车）
            const bool enter = ImGui::InputText("##rename_buf", renameBuf_,
                                                sizeof(renameBuf_), flags);
            const std::string newName = renameBuf_;
            const bool canOk = !newName.empty() && newName != renameTarget_;

            ImGui::TextDisabled("可以中文。不能用 \\ / : * ? \" < > | ，不能以空格或点结尾，");
            ImGui::TextDisabled("不能用 CON / PRN / AUX / NUL / COM1-9 / LPT1-9 这类保留名。");
            if (renameTarget_ == app->productName())
            {
                // 改的正是当前在用的那个：目录就地改名，内存里的指针由 renameProduct 收拾
                ImGui::TextDisabled("（这是**当前正在用**的那个，目录会就地改名；"
                                    "产线跑着时会被拒绝）");
            }
            ImGui::Dummy(ImVec2(0, 6));

            if (ImGui::Button("取消", ImVec2(120, 34)))
            {
                confirmRename_   = false;
                renamePopupLive_ = false;
                renameFocus_     = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (!canOk)
                ImGui::BeginDisabled(true);
            const bool clicked = ImGui::Button("改名", ImVec2(120, 34));
            if (!canOk)
                ImGui::EndDisabled();
            if (canOk && (clicked || enter))
            {
                std::string err;
                if (app->renameProduct(renameTarget_, newName, &err))
                {
                    lastMsg_ = "已改名：" + renameTarget_ + " → " + newName;
                    confirmRename_   = false;
                    renamePopupLive_ = false;
                    renameFocus_     = false;
                    ImGui::CloseCurrentPopup();
                    // ★ 列表重扫（目录名变了），再把选中**挪到新名字那一行** ——
                    //   不挪的话选中会落在别的产品上，用户接着点「切换到它 / 保存产品」
                    //   就操作错了对象（名单变了以后 `selected_` 只是个下标，没意义了）。
                    refresh();
                    for (int i = 0; i < static_cast<int>(products_.size()); ++i)
                        if (products_[static_cast<size_t>(i)] == newName)
                        {
                            selected_ = i;
                            break;
                        }
                }
                else
                {
                    lastMsg_ = "★ 改名失败：" + err;
                }
            }

            ImGui::EndPopup();
        }
        // ★ 弹窗被**别的路**关掉时（Esc / 标题栏的叉）把标志一起清掉 ——
        //   不清的话下一帧又会被打开，用户会觉得"这个框关不掉"。
        if (!open)
        {
            confirmRename_   = false;
            renamePopupLive_ = false;
            renameFocus_     = false;
        }
    }
}

} // namespace yj
