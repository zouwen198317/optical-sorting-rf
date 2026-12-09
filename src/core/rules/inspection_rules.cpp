#include "core/rules/inspection_rules.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

namespace yj {

namespace {

bool containsCenter(const Rect& region, const Rect& box)
{
    if (region.width <= 0 || region.height <= 0 || box.width <= 0 || box.height <= 0)
        return false;
    const double cx = box.x + box.width / 2.0;
    const double cy = box.y + box.height / 2.0;
    return cx >= region.x && cx <= region.x + region.width &&
           cy >= region.y && cy <= region.y + region.height;
}

const ClassFilterRule* findFilterRule(const Detection& detection,
                                      const std::vector<ClassFilterRule>& rules)
{
    // 先按 classId 精确匹配，再按 className 兜底
    for (size_t i = 0; i < rules.size(); ++i)
        if (rules[i].classId >= 0 && rules[i].classId == detection.classId)
            return &rules[i];
    for (size_t i = 0; i < rules.size(); ++i)
        if (rules[i].classId < 0 && !rules[i].className.empty() &&
            rules[i].className == detection.className)
            return &rules[i];
    return nullptr;
}

bool inClassList(const Detection& detection, const std::vector<ClassRef>& classes)
{
    for (size_t i = 0; i < classes.size(); ++i)
    {
        if (classes[i].classId >= 0 && classes[i].classId == detection.classId)
            return true;
        if (classes[i].classId < 0 && !classes[i].className.empty() &&
            classes[i].className == detection.className)
            return true;
    }
    return false;
}

// 框内是否出现"已配置类别"（NG 或 OK 列表中的任一类别）的目标。
// 用于区分「目标存在但不合格」（有配置类别 → NG）与「无目标」（只有未配置
// 类别或为空 → 按无目标策略），避免其他类别目标进出 ROI 导致判定来回翻转。
// 类别 id 在类别过滤表里有没有被勾成「OK 类」（良品类别）。
//   · 表里**没有**这个类别 → 当缺陷类处理（false）—— 安全方向：不会因为漏配表
//     就把一个来路不明的类别当成良品放过。这与 filterDets 的 `class_rule_missing`
//     是同一个立场。
//   · 表里有但没勾 → 缺陷类（默认 false）。
bool isOkClassMarked(const std::vector<ClassFilterRule>& classRules, int classId)
{
    for (size_t i = 0; i < classRules.size(); ++i)
        if (classRules[i].classId == classId)
            return classRules[i].okClass;
    return false;
}

bool anyConfiguredClass(const RoiRule& rule, const std::vector<Detection>& inside)
{
    for (size_t i = 0; i < inside.size(); ++i)
    {
        if (inClassList(inside[i], rule.ngClasses)) return true;
        if (inClassList(inside[i], rule.okClasses)) return true;
    }
    return false;
}

bool matchClassList(const std::vector<ClassRef>& classes,
                    MatchMode mode,
                    const std::vector<Detection>& inside)
{
    if (classes.empty()) return false;

    if (mode == MatchMode::Any)
    {
        for (size_t i = 0; i < inside.size(); ++i)
            if (inClassList(inside[i], classes)) return true;
        return false;
    }

    for (size_t c = 0; c < classes.size(); ++c)
    {
        bool found = false;
        for (size_t i = 0; i < inside.size(); ++i)
        {
            if ((classes[c].classId >= 0 && classes[c].classId == inside[i].classId) ||
                (classes[c].classId < 0 && !classes[c].className.empty() &&
                 classes[c].className == inside[i].className))
            {
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    return true;
}

void appendResults(const RoiRule& rule,
                   ResultState state,
                   const std::vector<Detection>& inside,
                   std::vector<InspectionResult>& results)
{
    for (size_t i = 0; i < inside.size(); ++i)
    {
        InspectionResult result;
        result.kind        = ResultKind::Detection;
        result.state       = state;
        result.ruleId      = rule.ruleId;
        result.detectionId = inside[i].detectionId;
        result.classId     = inside[i].classId;
        result.className   = inside[i].className;
        results.push_back(result);
    }
}

} // namespace

const char* resultStateName(ResultState s)
{
    switch (s)
    {
    case ResultState::Ok:      return "OK";
    case ResultState::Ng:      return "NG";
    default:                   return "Invalid";
    }
}

bool filterDets(const std::vector<Detection>& raw,
                const std::vector<ClassFilterRule>& rules,
                std::vector<Detection>& accepted,
                std::vector<FilteredDetection>* details)
{
    accepted.clear();
    if (details) details->clear();

    for (size_t i = 0; i < raw.size(); ++i)
    {
        const Detection& detection = raw[i];
        FilteredDetection detail;
        detail.detection = detection;

        const ClassFilterRule* rule = rules.empty() ? nullptr : findFilterRule(detection, rules);
        bool pass = true;

        if (rules.empty())
        {
            detail.rejectReason.clear();
        }
        else if (!rule)
        {
            pass = false;
            detail.rejectReason = "class_rule_missing";
        }
        else if (!rule->enabled)
        {
            pass = false;
            detail.rejectReason = "class_disabled";
        }
        else
        {
            const float width = rule->usePhysicalScale
                                    ? detection.box.width * rule->scaleWidth
                                    : static_cast<float>(detection.box.width);
            const float height = rule->usePhysicalScale
                                     ? detection.box.height * rule->scaleHeight
                                     : static_cast<float>(detection.box.height);
            const float area = width * height;

            if (detection.confidence < rule->minConfidence ||
                detection.confidence > rule->maxConfidence)
                detail.rejectReason = "confidence_out_of_range";
            else if (width < rule->minWidth || width > rule->maxWidth)
                detail.rejectReason = "width_out_of_range";
            else if (height < rule->minHeight || height > rule->maxHeight)
                detail.rejectReason = "height_out_of_range";
            else if (area < rule->minArea || area > rule->maxArea)
                detail.rejectReason = "area_out_of_range";
            else
                detail.rejectReason.clear();

            pass = detail.rejectReason.empty();
        }

        detail.accepted = pass;
        if (pass) accepted.push_back(detection);
        if (details) details->push_back(detail);
    }
    return true;
}

bool validRoi(const RoiRule& rule, std::string& error)
{
    if (rule.ruleId.empty()) { error = "rule_id_empty"; return false; }
    if (rule.name.empty())   { error = "rule_name_empty"; return false; }
    if (rule.region.width <= 0 || rule.region.height <= 0)
    {
        error = "roi_size_invalid";
        return false;
    }
    if (!rule.enabled) return true;

    // ★★ 「NG/OK 类别都空」**不再算配置非法**（2026-09-15 改）。
    //
    //   用户口径（原话）：
    //     「如果**增加了 roi**，如果**没有增加类别**，那就按——**经过过滤后，
    //       有目标，那就 NG**」。
    //
    //   而新建一个 ROI 时这两个列表本来就是空的（algorithm_page.cpp 的「新增 ROI」
    //   只填 id/名字/矩形）。原来这里判 `rule_classes_empty` →
    //   `evalRoi` 直接返回 `Invalid` → **整帧「无效」**，
    //   算法页红字「规则无效：rule_classes_empty」—— 用户看到的就是这两处。
    //
    //   现在：**空类别 = "这个 ROI 里不管是什么类别，只要通过过滤就算缺陷"**，
    //   语义落到 `evalRoi` 里判（见那里 `noClassConfigured` 那一支）。
    //   ⚠ 方向仍然是**安全的**：判 NG，不是判 OK。

    for (size_t i = 0; i < rule.ngClasses.size(); ++i)
        if (rule.ngClasses[i].classId < 0 && rule.ngClasses[i].className.empty())
        {
            error = "ng_class_invalid";
            return false;
        }
    for (size_t i = 0; i < rule.okClasses.size(); ++i)
        if (rule.okClasses[i].classId < 0 && rule.okClasses[i].className.empty())
        {
            error = "ok_class_invalid";
            return false;
        }

    // 同一类别不能同时出现在 NG 与 OK 列表
    std::set<std::string> ngKeys;
    for (size_t i = 0; i < rule.ngClasses.size(); ++i)
    {
        const std::string key = rule.ngClasses[i].classId >= 0
            ? std::string("id:") + std::to_string(rule.ngClasses[i].classId)
            : std::string("name:") + rule.ngClasses[i].className;
        ngKeys.insert(key);
    }
    for (size_t i = 0; i < rule.okClasses.size(); ++i)
    {
        const std::string key = rule.okClasses[i].classId >= 0
            ? std::string("id:") + std::to_string(rule.okClasses[i].classId)
            : std::string("name:") + rule.okClasses[i].className;
        if (ngKeys.find(key) != ngKeys.end())
        {
            error = "class_in_ng_and_ok";
            return false;
        }
    }
    return true;
}

RoiEvaluation evalRoi(const RoiRule& rule,
                      const std::vector<Detection>& filtered,
                      std::vector<InspectionResult>* results)
{
    RoiEvaluation evaluation;
    evaluation.ruleId = rule.ruleId;

    std::string validationError;
    if (!validRoi(rule, validationError))
    {
        // ★★★ 2026-10-19（用户口径）：**没有 Invalid 这种结果**，一个触发只产出 OK 或 NG。
        //   配置非法 = "判不了" = 参与测量却给不出合格判定 ⇒ **NG**（绝不放行）。
        //   reason 原样透传（`roi_size_invalid` / `class_in_ng_and_ok` …），
        //   操作员据此去改配置；但结果本身必须是 NG。
        evaluation.state  = ResultState::Ng;
        evaluation.reason = validationError;
        evaluation.configError = true;      // ★ 让调用方能区分"配置错"和"真超差"
        return evaluation;
    }
    if (!rule.enabled)
    {
        evaluation.state  = ResultState::Ok;
        evaluation.reason = "rule_disabled";
        return evaluation;
    }

    std::vector<Detection> inside;
    for (size_t i = 0; i < filtered.size(); ++i)
    {
        if (containsCenter(rule.region, filtered[i].box))
        {
            inside.push_back(filtered[i]);
            evaluation.insideDetectionIds.push_back(filtered[i].detectionId);
            if (inClassList(filtered[i], rule.ngClasses))
                evaluation.matchedNgDetectionIds.push_back(filtered[i].detectionId);
            if (inClassList(filtered[i], rule.okClasses))
                evaluation.matchedOkDetectionIds.push_back(filtered[i].detectionId);
        }
    }

    const bool ngMatched = matchClassList(rule.ngClasses, rule.ngMatchMode, inside);
    const bool okMatched = matchClassList(rule.okClasses, rule.okMatchMode, inside);

    // ★★ 这条 ROI **一个类别都没配** —— 用户 2026-09-15 定的口径：
    //    「如果增加了 roi，如果没有增加类别，那就按——**经过过滤后，有目标，那就 NG**」。
    //
    //    和「一条启用的 ROI 都没有 → 整幅判定」（见 evaluateFrame 末尾）是**同一套
    //    安全思路的两档**：那一档没有 ROI 可归属，这一档有 ROI、只是没挑类别。
    //    ⚠ 落在**安全侧**：判 NG，不是判 OK。
    //    ⚠ 框内**没有**目标时仍按这条 ROI 自己的「无目标策略」判 ——
    //      这样把 noObjectPolicy 设成"无目标 → NG"的人不会被绕过。
    const bool noClassConfigured = rule.ngClasses.empty() && rule.okClasses.empty();

    if (noClassConfigured)
    {
        if (!inside.empty())
        {
            evaluation.state  = ResultState::Ng;
            evaluation.reason = "class_unset_any_target";
        }
        else
        {
            evaluation.state  = (rule.noObjectPolicy == NoObjectPolicy::Ng) ? ResultState::Ng
                                                                           : ResultState::Ok;
            evaluation.reason = "no_matching_target";
        }
    }
    else if (ngMatched && okMatched)
    {
        // OK 类与 NG 类都满足：按 priority 决定
        if (rule.ngPriority)
        {
            evaluation.state  = ResultState::Ng;
            evaluation.reason = "ng_priority_over_ok";
        }
        else
        {
            evaluation.state  = ResultState::Ok;
            evaluation.reason = "ok_priority_over_ng";
        }
    }
    else if (ngMatched)
    {
        evaluation.state  = ResultState::Ng;
        evaluation.reason = "ng_class_matched";
    }
    else if (okMatched)
    {
        evaluation.state  = ResultState::Ok;
        evaluation.reason = "ok_class_matched";
    }
    else if (anyConfiguredClass(rule, inside))
    {
        // 框内有已配置类别的目标，但未满足全部匹配要求 —— 目标存在但不合格，判 NG。
        evaluation.state  = ResultState::Ng;
        evaluation.reason = "configured_class_partial";
    }
    else
    {
        // 框内没有任何已配置类别的目标（只有未配置类别，或框内为空）：
        // 统一按"无目标策略"判定，避免"其他类别目标进出 ROI"导致总效果来回翻转。
        // 例：ng=car 的 ROI 里进来一个 person（非 car）——不判 OK，而按无目标策略。
        evaluation.state  = (rule.noObjectPolicy == NoObjectPolicy::Ng) ? ResultState::Ng
                                                                        : ResultState::Ok;
        evaluation.reason = "no_matching_target";
    }

    if (results)
    {
        InspectionResult virtualResult;
        virtualResult.kind      = ResultKind::VirtualRoi;
        virtualResult.state     = evaluation.state;
        virtualResult.ruleId    = rule.ruleId;
        virtualResult.className = rule.name;
        results->push_back(virtualResult);
        appendResults(rule, evaluation.state, inside, *results);
    }
    return evaluation;
}

FrameDecision evaluateFrame(const std::vector<RoiRule>& rules,
                            const std::vector<ClassFilterRule>& classRules,
                            const std::vector<Detection>& filtered)
{
    FrameDecision decision;
    std::set<std::string> ruleIds;
    bool hasEnabledRule = false;
    std::map<uint64_t, ResultState> detectionStates;
    std::map<uint64_t, InspectionResult> detectionResults;

    for (size_t i = 0; i < rules.size(); ++i)
    {
        if (!rules[i].enabled) continue;
        hasEnabledRule = true;

        // ⚠ 与移植源的一处**有意偏离**（参考工程 inspection_rules.cpp 对应两处）：
        // 源里这两条 return 之前不改 decision.state，于是"前面某条 ROI 已判 OK、
        // 后面这条配置非法"时，函数会带着 state=Ok 返回，只把原因写在 reason 里。
        // 而调用方是 `resultCode = (state == Ng) ? 2 : 1` —— 直接当成 OK 发出去。
        // 配置错误却发 OK，方向是危险的，所以这里显式置 **Ng**。
        // ★★★ 2026-10-19（用户口径）：原来是 `Invalid`，现在**不保留第三种状态** ——
        //   配置非法就是"判不了"⇒ NG（照样带 reason，让人去改配置）。
        if (!ruleIds.insert(rules[i].ruleId).second)
        {
            decision.state  = ResultState::Ng;
            decision.reason = "duplicate_rule_id";
            return decision;
        }

        RoiEvaluation evaluation = evalRoi(rules[i], filtered, nullptr);
        decision.roiEvaluations.push_back(evaluation);

        // ★★★ 2026-10-19（用户口径）：结果只有 OK / NG —— 配置非法给 **Ng**，
        //   但**要立刻定性并保留原因**（`roi_size_invalid` 之类），别让后面的规则
        //   把原因覆盖成 `roi_ng`：那样现场会去查"工艺超差"，而真凶是"配置没配好"。
        if (evaluation.configError)
        {
            decision.state  = ResultState::Ng;
            decision.reason = evaluation.reason;
            return decision;
        }
        // 兜底：`evalRoi` 现在只会给 Ok / Ng；万一哪天又冒出第三种，按 NG 处理
        //（**绝不当弃权** —— 弃权等于把缺陷放过去）。
        if (evaluation.state == ResultState::Invalid)
        {
            decision.state  = ResultState::Ng;
            decision.reason = evaluation.reason;
            return decision;
        }

        if (evaluation.state == ResultState::Ng)
            decision.state = ResultState::Ng;
        else if (decision.state != ResultState::Ng)
            decision.state = ResultState::Ok;

        InspectionResult virtualResult;
        virtualResult.kind      = ResultKind::VirtualRoi;
        virtualResult.state     = evaluation.state;
        virtualResult.ruleId    = rules[i].ruleId;
        virtualResult.className = rules[i].name;
        decision.results.push_back(virtualResult);

        for (size_t d = 0; d < evaluation.insideDetectionIds.size(); ++d)
        {
            const uint64_t id = evaluation.insideDetectionIds[d];
            const ResultState state = evaluation.state;

            std::map<uint64_t, ResultState>::iterator stateIt = detectionStates.find(id);
            if (stateIt == detectionStates.end() ||
                (state == ResultState::Ng && stateIt->second != ResultState::Ng))
            {
                detectionStates[id] = state;
                for (size_t k = 0; k < filtered.size(); ++k)
                {
                    if (filtered[k].detectionId == id)
                    {
                        InspectionResult result;
                        result.kind        = ResultKind::Detection;
                        result.state       = state;
                        result.ruleId      = rules[i].ruleId;
                        result.detectionId = id;
                        result.classId     = filtered[k].classId;
                        result.className   = filtered[k].className;
                        detectionResults[id] = result;
                        break;
                    }
                }
            }
        }
    }

    if (!hasEnabledRule)
    {
        // ★★ 没有启用任何 ROI 规则时：**退化成"整幅判定"**，不是"无效"。
        //
        //   用户 2026-09-14 定的口径：
        //     「如果没有 roi，那就识别出有目标、而且目标类别启用了、
        //       没有被过滤表过滤掉的目标 —— **有目标，那就是 NG**」
        //
        //   也就是：这一帧里只要有一个"活下来"的目标（= 通过了类别过滤表的框，
        //   就是上面传进来的 `filtered`）就判 **NG**；一个都没有就判 OK。
        //
        //   ⚠ 这里原来是 `Invalid / "no_enabled_rule"`（"配置没做完，不敢判"）。
        //     改成按这个口径之后，**默认仍然落在安全的那一侧**：
        //     没配 ROI 而图像里又有目标 → 判 NG（不会把缺陷放过去）。
        //   ⚠ 但它必须**说得出来**：reason 要写清"这是没配 ROI 的整幅判定"，
        //     否则操作员看到满屏 NG 会以为算法坏了。
        //     （界面侧对应 `ui::reasonText()` 里的两条。）
        //   ★ 用户 2026-09-14 补的第二句：「所有类别，一张图有 NG 也有 OK，
        //     **那优先判断为 NG**」—— 就是下面这条：只要有**一个没勾「OK 类」**的
        //     框被检出来，整幅就判 NG（NG 优先），不管同时还检出了多少良品类。
        //
        //   每个类别算不算良品，看 `ClassFilterRule::okClass`（类表格里那一列勾）。
        int ngBoxes = 0;
        int okBoxes = 0;
        for (size_t k = 0; k < filtered.size(); ++k)
        {
            const bool isOkClass = isOkClassMarked(classRules, filtered[k].classId);
            if (isOkClass) ++okBoxes; else ++ngBoxes;

            // 逐框结果照发：界面叠加要能看出"是哪个框把它判成 NG 的"。
            // （没有 ROI 时不产生 VirtualRoi 结果 —— 没有规则，就没有可归属的虚拟 ROI。）
            InspectionResult result;
            result.kind        = ResultKind::Detection;
            result.state       = isOkClass ? ResultState::Ok : ResultState::Ng;
            result.ruleId      = "";                      // 整幅判定，不属于任何 ROI 规则
            result.detectionId = filtered[k].detectionId;
            result.classId     = filtered[k].classId;
            result.className   = filtered[k].className;
            decision.results.push_back(result);
        }

        if (ngBoxes > 0)
        {
            decision.state  = ResultState::Ng;
            decision.reason = "no_roi_ng_class_hit";        // NG 优先
        }
        else if (okBoxes > 0)
        {
            decision.state  = ResultState::Ok;
            decision.reason = "no_roi_only_ok_class";
        }
        else
        {
            decision.state  = ResultState::Ok;
            decision.reason = "no_roi_no_target_ok";
        }
        return decision;
    }

    for (std::map<uint64_t, InspectionResult>::const_iterator it = detectionResults.begin();
         it != detectionResults.end(); ++it)
        decision.results.push_back(it->second);

    decision.reason = (decision.state == ResultState::Ng) ? "roi_ng" : "all_roi_ok";
    return decision;
}

} // namespace yj
