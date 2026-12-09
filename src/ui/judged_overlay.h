#pragma once

#include "app/app.h"
#include "app/theme.h"
#include "core/frame.h"
#include "imgui.h"

namespace yj {
namespace ui {

// ============ 判定依据（FrameDecision::reason）→ 中文 ============
//
// ★★ 为什么要有这个：用户 2026-09-14 盯着运行页那个大「无效」徽标，
//   只能来问「算法计算无效……是否逻辑有问题？」——
//   而原因（`no_enabled_rule` 之类）**一直传到了界面**，只是以英文 token 显示，
//   谁也读不出"原来是这个相机一条启用的 ROI 都没有"。
//   **判定链路上每一个"不是 OK/NG"的结局，都必须能一句话说清楚为什么。**
//
// ⚠ 新增 reason 时**必须在这里补一条**；漏了会退回显示原始 token
//   （那也比显示空白强，但读的人又要来问一遍）。
inline const char* reasonText(const std::string& r)
{
    // ⚠ 这些串会经 `ImDrawList::AddText` 画到画面上 —— **不能用 `**` 之类 markdown 记号**，
    //   它不认，星号会原样显示出来（本项目已经在这上面栽过一次：tooltip 里的星号）。
    //   要强调就用「」或者直接换行。
    //
    // ---- 整帧级：没配 ROI → **整幅判定**（有目标就 NG，没目标就 OK）----
    if (r == "no_roi_ng_class_hit")
        return "没配 ROI → 整幅判定：检出了没勾「OK 类」的类别 → NG（NG 优先）";
    if (r == "no_roi_only_ok_class")
        return "没配 ROI → 整幅判定：只检出勾了「OK 类」的类别 → OK";
    if (r == "no_roi_no_target_ok")
        return "没配 ROI → 整幅判定：这一帧没有目标，判 OK";
    // ---- 整帧级：为什么「无效」 ----
    if (r == "no_enabled_rule")
        return "本相机一条启用的 ROI 规则都没有";
    if (r == "infer_failed")
        return "推理失败（模型 / 显存 / 输入尺寸）—— 看报警与日志";
    if (r == "algorithm_disabled")
        return "本相机的算法没启用（算法页「启用本相机算法」没勾）";
    if (r == "duplicate_rule_id")
        return "ROI 规则 ID 重复（配置错误，不是没目标）";
    if (r == "no_model")
        return "没有可用的模型";
    // ---- 整帧级：正常结局 ----
    if (r == "all_roi_ok") return "所有 ROI 判 OK";
    if (r == "roi_ng")     return "有 ROI 判 NG";
    // ---- 单条 ROI 的依据 ----
    if (r == "ok_class_matched")         return "命中 OK 类别";
    if (r == "ng_class_matched")         return "命中 NG 类别";
    if (r == "configured_class_partial") return "框内有已配置类别的目标，但不满足全部匹配要求 → 判 NG";
    if (r == "no_matching_target")
        return "框内没有已配置类别的目标 → 按 ROI 的「无目标策略」判（不是没检测到东西）";
    // ★ 2026-09-15 新口径：ROI **没配任何类别**时，框内只要有通过过滤的目标就判 NG。
    //   用户：「如果增加了 roi，如果没有增加类别，那就按——经过过滤后，有目标，那就 NG」。
    if (r == "class_unset_any_target")
        return "这个 ROI 没配类别 → 框内有通过过滤的目标，判 NG";
    // ---- 单个检测框被拒的原因（叠加在框标签上）----
    if (r == "class_rule_missing")
        return "这个类别在类别过滤表里没有对应规则 → 被拒（不是「没目标」）";
    if (r == "class_disabled")
        return "这个类别的过滤规则被停用了 → 被拒（不是「没目标」）";
    return r.c_str();   // 不认识的：原样显示，别假装知道
}

// 把「检测框 + 整幅 NG/OK 结论 + 算法耗时」叠加到一块图像显示区上。
//
// 运行页和算法设置页共用这一份 —— 两边都要"看到判定结果"，
// 各写一遍迟早会走样（这个工程已经在"两处逻辑各写一份"上吃过好几次账）。
//
// 调用方负责两件事：
//   1. **只在帧号配对得上时调用**（显示的这张图 == 判过的那张图）。
//      把 A 帧的结论画在 B 帧上是这一行里最危险的错误，所以配对判断**留在调用方**，
//      不藏进这个函数里 —— 免得"随手一画"就画错了。
//   2. 传对图像矩形在屏幕上的位置（tl / disp）和原图尺寸（iw / ih）。
//
// `clip` 是画布的裁剪框（一般就是图像区那个矩形），框和徽标都不会画到外面去。
inline void drawJudgedOverlay(ImDrawList* dl,
                              const ImVec2& tl, const ImVec2& disp, int iw, int ih,
                              const ImVec2& clip0, const ImVec2& clip1,
                              const JudgedFrame& jf)
{
    if (dl == nullptr || iw <= 0 || ih <= 0)
        return;

    const float sx = disp.x / static_cast<float>(iw);
    const float sy = disp.y / static_cast<float>(ih);
    auto toScr = [&](float x, float y) { return ImVec2(tl.x + x * sx, tl.y + y * sy); };

    dl->PushClipRect(clip0, clip1, true);

    // ---- 逐框 ----
    for (const FilteredDetection& fd : jf.boxes)
    {
        const Detection& d = fd.detection;
        const ImVec2 a0 = toScr(static_cast<float>(d.box.x), static_cast<float>(d.box.y));
        const ImVec2 a1 = toScr(static_cast<float>(d.box.x + d.box.width),
                                static_cast<float>(d.box.y + d.box.height));

        // 参与判定的框按整幅结论上色；**被类别过滤掉的画灰并标出原因** ——
        // 调参时最想知道的就是"框出来了但为什么被丢了"
        ImU32 col;
        if (!fd.accepted)
            col = IM_COL32(128, 136, 146, 210);
        else if (jf.state == ResultState::Ng)
            col = IM_COL32(235, 72, 62, 255);
        else if (jf.state == ResultState::Ok)
            col = IM_COL32(88, 220, 138, 255);
        else
            col = IM_COL32(235, 185, 90, 255);

        dl->AddRect(a0, a1, col, 0.0f, 0, fd.accepted ? 2.0f : 1.0f);

        char lb[160];
        if (fd.accepted)
            std::snprintf(lb, sizeof(lb), "%s %.2f", d.className.c_str(), d.confidence);
        else
            std::snprintf(lb, sizeof(lb), "%s %.2f · %s", d.className.c_str(),
                          d.confidence, fd.rejectReason.c_str());

        const ImVec2 ts = ImGui::CalcTextSize(lb);
        dl->AddRectFilled(ImVec2(a0.x, a0.y - 17), ImVec2(a0.x + ts.x + 8, a0.y),
                          IM_COL32(0, 0, 0, 165));
        dl->AddText(ImVec2(a0.x + 4, a0.y - 16), col, lb);
    }

    // ---- 右上角：大号 NG / OK（用户 2026-09-12：「NG 红色、OK 绿色、字体大一点」）----
    ImVec4      vc;
    const char* vt;
    switch (jf.state)
    {
    case ResultState::Ng:  vc = theme::ngColor();   vt = "NG";   break;
    case ResultState::Ok:  vc = theme::okColor();   vt = "OK";   break;
    default:               vc = theme::warnColor(); vt = "无效"; break;
    }

    const float pad = 10.0f;
    ImFont* big = App::instance() ? App::instance()->fontBig() : nullptr;
    if (big)
        ImGui::PushFont(big);
    const ImVec2 vs = ImGui::CalcTextSize(vt);

    const ImVec2 b1(clip1.x - pad, clip0.y + pad);
    const ImVec2 b0(b1.x - vs.x - 34.0f, b1.y);
    const ImVec2 b1b(b1.x, b1.y + vs.y + 14.0f);

    dl->AddRectFilled(b0, b1b, ImGui::ColorConvertFloat4ToU32(ImVec4(vc.x, vc.y, vc.z, 0.90f)), 6.0f);
    dl->AddText(ImVec2(b0.x + 17.0f, b0.y + 7.0f), IM_COL32(14, 16, 18, 255), vt);
    if (big)
        ImGui::PopFont();

    // 下面跟一行小字：耗时 + 判定依据（右对齐）
    //
    // ★★ 「无效」必须**说清楚为什么**。
    //   用户 2026-09-14 看到大徽标写着「无效」，只能来问"是不是逻辑有问题" ——
    //   而原因其实一直传到了这里（`no_enabled_rule` / `infer_failed` …），
    //   只是**以英文 token 显示**，等于没说。现在翻成中文。
    //   改了这里的判读口径，记得同步 reasonText()。
    char tb[224];
    std::snprintf(tb, sizeof(tb), "处理 %.1f ms   %s", jf.costUs / 1000.0,
                  reasonText(jf.reason));
    const ImVec2 ts = ImGui::CalcTextSize(tb);
    dl->AddRectFilled(ImVec2(b1b.x - ts.x - 12, b1b.y), ImVec2(b1b.x, b1b.y + ts.y + 6),
                      IM_COL32(0, 0, 0, 170));
    dl->AddText(ImVec2(b1b.x - ts.x - 6, b1b.y + 3), IM_COL32(215, 225, 235, 255), tb);

    dl->PopClipRect();
}

// 在图像区左上角打一个"来源/状态"角标 —— 用来讲清楚这张图是什么
//（实时判定 / 底图未处理 / 算法已关闭 …）。
inline void drawSourceTag(ImDrawList* dl, const ImVec2& p0, const ImVec2& clip1,
                          const char* text, ImVec4 col)
{
    const ImVec2 ts = ImGui::CalcTextSize(text);
    dl->AddRectFilled(ImVec2(p0.x + 8, p0.y + 28), ImVec2(p0.x + ts.x + 20, p0.y + 28 + ts.y + 8),
                      IM_COL32(0, 0, 0, 175));
    dl->AddText(ImVec2(p0.x + 14, p0.y + 32), ImGui::ColorConvertFloat4ToU32(col), text);
    (void)clip1;
}

} // namespace ui
} // namespace yj
