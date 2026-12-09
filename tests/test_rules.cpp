// 检测判定规则的单测（纯逻辑，无界面、无相机）。
//
// 重点是**把参考工程踩过的坑钉住** —— 那几支判断是它修 bug 修出来的，
// 自己重写很容易再踩回去，所以这里逐条验证语义。
//
// 跑法：build\Release\test_rules.exe，退出码 0 = 全过。

#include <cstdio>
#include <string>
#include <vector>

#include "core/rules/inspection_rules.h"

using namespace yj;

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& what)
{
    if (cond) { std::printf("  [PASS] %s\n", what.c_str()); ++g_pass; }
    else      { std::printf("  [FAIL] %s\n", what.c_str()); ++g_fail; }
}

static Detection det(uint64_t id, int cls, const char* name, float conf,
                     int x, int y, int w, int h)
{
    Detection d;
    d.detectionId = id;
    d.classId     = cls;
    d.className   = name;
    d.confidence  = conf;
    d.box         = Rect{x, y, w, h};
    return d;
}

static ClassFilterRule rule(int cls, const char* name, bool enabled,
                            float minConf, float maxConf,
                            float minW, float maxW, float minH, float maxH)
{
    ClassFilterRule r;
    r.classId = cls; r.className = name; r.enabled = enabled;
    r.minConfidence = minConf; r.maxConfidence = maxConf;
    r.minWidth = minW; r.maxWidth = maxW;
    r.minHeight = minH; r.maxHeight = maxH;
    return r;
}

static RoiRule roi(const char* id, Rect rect,
                   std::vector<ClassRef> ng, std::vector<ClassRef> ok,
                   NoObjectPolicy policy = NoObjectPolicy::Ok,
                   MatchMode ngMode = MatchMode::Any,
                   bool ngPriority = true)
{
    RoiRule r;
    r.ruleId = id; r.name = id; r.region = rect; r.enabled = true;
    r.ngClasses = ng; r.okClasses = ok;
    r.noObjectPolicy = policy; r.ngMatchMode = ngMode; r.ngPriority = ngPriority;
    return r;
}

int main()
{
    // ==================== 一、类别过滤 ====================
    std::printf("\n=== 一、类别过滤 filterDets ===\n");
    {
        std::vector<Detection> raw = {
            det(1, 0, "crack", 0.80f, 0, 0, 100, 100),
            det(2, 1, "blob",  0.30f, 0, 0, 100, 100),   // 置信度太低
            det(3, 2, "edge",  0.90f, 0, 0, 500, 100),   // 太宽
            det(4, 7, "other", 0.90f, 0, 0, 100, 100),   // 没规则
            det(5, 3, "off",   0.90f, 0, 0, 100, 100),   // 规则被禁用
        };
        std::vector<ClassFilterRule> rules = {
            rule(0, "crack", true,  0.40f, 1.0f, 0.0f, 200.0f, 0.0f, 200.0f),
            rule(1, "blob",  true,  0.40f, 1.0f, 0.0f, 200.0f, 0.0f, 200.0f),
            rule(2, "edge",  true,  0.40f, 1.0f, 0.0f, 200.0f, 0.0f, 200.0f),
            rule(3, "off",   false, 0.40f, 1.0f, 0.0f, 200.0f, 0.0f, 200.0f),
        };

        std::vector<Detection> accepted;
        std::vector<FilteredDetection> details;
        filterDets(raw, rules, accepted, &details);

        check(accepted.size() == 1, "只有 1 个框通过过滤");
        check(details.size() == raw.size(), "每个框都有一条明细（便于诊断）");

        auto reasonOf = [&](uint64_t id) -> std::string {
            for (const FilteredDetection& d : details)
                if (d.detection.detectionId == id) return d.rejectReason;
            return "(none)";
        };
        check(reasonOf(2) == "confidence_out_of_range", "低置信度 → confidence_out_of_range");
        check(reasonOf(3) == "width_out_of_range",      "超宽 → width_out_of_range");
        check(reasonOf(4) == "class_rule_missing",      "无匹配规则 → class_rule_missing");
        check(reasonOf(5) == "class_disabled",          "规则禁用 → class_disabled");

        // 规则表为空时全部放行
        std::vector<Detection> acc2;
        filterDets(raw, {}, acc2, nullptr);
        check(acc2.size() == raw.size(), "规则表为空 → 全部放行");
    }

    // ==================== 二、ROI 基本判定 ====================
    std::printf("\n=== 二、ROI 基本判定 evalRoi ===\n");
    {
        const Rect region{100, 100, 200, 200};   // 中心区 (100,100)-(300,300)
        const std::vector<ClassRef> ng = { makeClassRef(0, "crack") };
        const std::vector<ClassRef> ok = { makeClassRef(1, "blob") };

        // 2.1 中心点在 ROI 内 → 命中
        {
            std::vector<Detection> d = { det(1, 0, "crack", 0.9f, 150, 150, 40, 40) };
            RoiEvaluation e = evalRoi(roi("r", region, ng, ok), d);
            check(e.state == ResultState::Ng, "NG 类落在 ROI 内 → NG");
            check(e.reason == "ng_class_matched", "原因是 ng_class_matched");
            check(e.matchedNgDetectionIds.size() == 1, "记录了命中的 NG 框 id");
        }
        // 2.2 中心点在 ROI 外 → 不算命中
        {
            std::vector<Detection> d = { det(1, 0, "crack", 0.9f, 400, 400, 40, 40) };
            RoiEvaluation e = evalRoi(roi("r", region, ng, ok), d);
            check(e.state == ResultState::Ok, "目标在 ROI 外 → 按无目标策略（默认 OK）");
            check(e.insideDetectionIds.empty(), "ROI 内没有框");
        }
        // 2.3 注意是"中心点在内"，不是"有交叠"
        {
            // 框从 ROI 左外侧伸进来一半，中心点仍在外面
            std::vector<Detection> d = { det(1, 0, "crack", 0.9f, 40, 150, 80, 40) };
            RoiEvaluation e = evalRoi(roi("r", region, ng, ok), d);
            check(e.state == ResultState::Ok, "框有交叠但中心点在外 → 不算命中（用的是中心点判定）");
        }
        // 2.4 OK 类命中
        {
            std::vector<Detection> d = { det(2, 1, "blob", 0.9f, 200, 200, 40, 40) };
            RoiEvaluation e = evalRoi(roi("r", region, ng, ok), d);
            check(e.state == ResultState::Ok, "OK 类落在 ROI 内 → OK");
            check(e.reason == "ok_class_matched", "原因是 ok_class_matched");
        }
        // 2.5 NG 与 OK 都命中 → 按 ngPriority
        {
            std::vector<Detection> d = {
                det(1, 0, "crack", 0.9f, 150, 150, 40, 40),
                det(2, 1, "blob",  0.9f, 200, 200, 40, 40),
            };
            RoiEvaluation e1 = evalRoi(roi("r", region, ng, ok, NoObjectPolicy::Ok,
                                           MatchMode::Any, /*ngPriority=*/true), d);
            check(e1.state == ResultState::Ng, "两者都命中 + NG 优先 → NG");
            check(e1.reason == "ng_priority_over_ok", "原因是 ng_priority_over_ok");

            RoiEvaluation e2 = evalRoi(roi("r", region, ng, ok, NoObjectPolicy::Ok,
                                           MatchMode::Any, /*ngPriority=*/false), d);
            check(e2.state == ResultState::Ok, "两者都命中 + 关掉 NG 优先 → OK");
        }
    }

    // ==================== 三、★ 参考工程踩过的坑 ====================
    std::printf("\n=== 三、★ 未配置类别的目标进出 ROI 不得翻转判定 ===\n");
    {
        // 场景：ROI 配的是 ng=car、ok 为空，无目标策略 OK。
        // 一个 person（未配置类别）走进 ROI。
        // 旧实现在这里会判 NG（ok 列表为空 → NG），于是目标进出时判定来回跳。
        const Rect region{100, 100, 200, 200};
        const std::vector<ClassRef> ngCar  = { makeClassRef(0, "car") };
        const std::vector<ClassRef> okNone = {};

        RoiRule r = roi("r", region, ngCar, okNone, NoObjectPolicy::Ok);

        std::vector<Detection> empty;
        RoiEvaluation e0 = evalRoi(r, empty);
        check(e0.state == ResultState::Ok, "框内为空 → 按无目标策略 OK");
        check(e0.reason == "no_matching_target", "原因是 no_matching_target");

        std::vector<Detection> person = { det(9, 7, "person", 0.9f, 150, 150, 40, 40) };
        RoiEvaluation e1 = evalRoi(r, person);
        check(e1.state == e0.state,
              "★ 未配置类别(person)进 ROI —— 判定与空框时**一致**，没有翻转");
        check(e1.reason == "no_matching_target", "仍走 no_matching_target 分支");

        // 无目标策略设成 NG 时，两种情况下都应是 NG（一致地 NG）
        RoiRule rNg = roi("r", region, ngCar, okNone, NoObjectPolicy::Ng);
        RoiEvaluation e2 = evalRoi(rNg, empty);
        RoiEvaluation e3 = evalRoi(rNg, person);
        check(e2.state == ResultState::Ng && e3.state == ResultState::Ng,
              "无目标策略设为 NG 时，空框与未配置类别目标都判 NG（仍一致）");
    }

    // ==================== 四、有配置类别但未达标 ====================
    std::printf("\n=== 四、框内有配置类别但未满足全部匹配 ===\n");
    {
        const Rect region{100, 100, 200, 200};
        const std::vector<ClassRef> ng = { makeClassRef(0, "crack"), makeClassRef(1, "blob") };
        const std::vector<ClassRef> ok = {};

        // All 模式：要求 crack 与 blob 都出现，只来了 crack
        RoiRule r = roi("r", region, ng, ok, NoObjectPolicy::Ok, MatchMode::All);
        std::vector<Detection> d = { det(1, 0, "crack", 0.9f, 150, 150, 40, 40) };
        RoiEvaluation e = evalRoi(r, d);
        check(e.state == ResultState::Ng,
              "★ 有配置类别的目标存在但不合格 → NG（不能因为没匹配上就当没目标）");
        check(e.reason == "configured_class_partial", "原因是 configured_class_partial");

        // Any 模式下同一个框应命中
        RoiRule rAny = roi("r", region, ng, ok, NoObjectPolicy::Ok, MatchMode::Any);
        RoiEvaluation e2 = evalRoi(rAny, d);
        check(e2.state == ResultState::Ng && e2.reason == "ng_class_matched",
              "Any 模式下同一个框命中 ng_class_matched");
    }

    // ==================== 五、规则校验 ====================
    std::printf("\n=== 五、validRoi 规则校验 ===\n");
    {
        std::string err;
        RoiRule r;

        r = roi("", Rect{0, 0, 10, 10}, { makeClassRef(0, "a") }, {});
        check(!validRoi(r, err) && err == "rule_id_empty", "空 ruleId → rule_id_empty");

        r = roi("x", Rect{0, 0, 10, 10}, { makeClassRef(0, "a") }, {});
        r.name = "";
        check(!validRoi(r, err) && err == "rule_name_empty", "空名称 → rule_name_empty");

        r = roi("x", Rect{0, 0, 0, 10}, { makeClassRef(0, "a") }, {});
        check(!validRoi(r, err) && err == "roi_size_invalid", "尺寸为 0 → roi_size_invalid");

        // ★★ 2026-09-15 **口径变更**（用户定的）：
        //    「如果增加了 roi，如果**没有增加类别**，那就按——经过过滤后，
        //      **有目标，那就 NG**」。
        //    原来这里判 `rule_classes_empty`（非法）→ 整帧「无效」+ 算法页红字
        //    「规则无效」—— 而新建一个 ROI 时两个类别列表本来就是空的，
        //    于是"加个框看看"必然撞上它。现在**空类别是合法配置**，
        //    语义在 evalRoi 里判（见下面第七节）。
        r = roi("x", Rect{0, 0, 10, 10}, {}, {});
        check(validRoi(r, err), "★ NG/OK 都空 → **合法**（按「有目标就 NG」判，见第七节）");

        r = roi("x", Rect{0, 0, 10, 10}, {}, {});
        r.enabled = false;
        check(validRoi(r, err), "停用的空类别 ROI 也合法");

        r = roi("x", Rect{0, 0, 10, 10}, { makeClassRef(0, "a") }, { makeClassRef(0, "a") });
        check(!validRoi(r, err) && err == "class_in_ng_and_ok",
              "★ 同一类别同时在 NG 与 OK → class_in_ng_and_ok");

        r = roi("x", Rect{0, 0, 10, 10}, { makeClassRef(0, "a") }, { makeClassRef(1, "b") });
        check(validRoi(r, err), "正常规则 → 通过");
    }

    // ==================== 六、整帧汇总 ====================
    std::printf("\n=== 六、evaluateFrame 整帧汇总 ===\n");
    {
        const std::vector<ClassRef> ng = { makeClassRef(0, "crack") };
        const std::vector<ClassRef> ok = { makeClassRef(1, "blob") };

        // 6.1 一个 ROI NG → 总 NG（一票否决）
        {
            std::vector<RoiRule> rules = {
                roi("a", Rect{0, 0, 100, 100},   ng, ok),   // 里面没有目标 → OK
                roi("b", Rect{200, 200, 100, 100}, ng, ok), // 里面有个 crack → NG
            };
            std::vector<Detection> d = { det(1, 0, "crack", 0.9f, 210, 210, 40, 40) };
            FrameDecision fd = evaluateFrame(rules, {}, d);
            check(fd.state == ResultState::Ng, "一个 ROI 判 NG → 整帧 NG");
            check(fd.reason == "roi_ng", "整帧原因是 roi_ng");
            check(fd.roiEvaluations.size() == 2, "两条 ROI 都有评估记录");
        }
        // 6.2 全 OK → OK
        {
            std::vector<RoiRule> rules = { roi("a", Rect{0, 0, 100, 100}, ng, ok) };
            std::vector<Detection> d;
            FrameDecision fd = evaluateFrame(rules, {}, d);
            check(fd.state == ResultState::Ok && fd.reason == "all_roi_ok", "全部 ROI OK → 整帧 OK");
        }
        // 6.3 没有启用的规则 → **整幅判定**（按类别的「OK 类」勾选分流）
        //
        // ★ 2026-09-14 **行为变更**（用户定的口径）：
        //   ①「如果设置了 roi 启用，那就按 roi 的规则来；如果没有启用 roi
        //      （一个都没有，或者没有增加 roi），那就按整幅判定」
        //   ②「在类表格里面增加多一列打勾 —— 检出这类且没有被过滤，那就算是 OK」
        //   ③「所有类别，一张图有 NG 也有 OK，**那优先判断为 NG**」
        //   原来这里是 `Invalid / no_enabled_rule`（"配置没做完，不敢判"）。
        //   ⚠ 这条用例跟着改是**预期之内**的：测的是旧口径就该改，
        //     不要为了让用例绿而把逻辑改回去。
        {
            std::vector<RoiRule> rules = { roi("a", Rect{0, 0, 100, 100}, ng, ok) };
            rules[0].enabled = false;

            // 类别表：0 = 缺陷类（没勾 OK），1 = 良品类（勾了 OK）
            ClassFilterRule rDefect = rule(0, "liefeng", true, 0.0f, 1.0f, 0.0f, 1e9f, 0.0f, 1e9f);
            ClassFilterRule rGood   = rule(1, "luosi",   true, 0.0f, 1.0f, 0.0f, 1e9f, 0.0f, 1e9f);
            rGood.okClass = true;
            std::vector<ClassFilterRule> cr = { rDefect, rGood };

            const Detection hitDefect = det(7, 0, "liefeng", 0.9f, 10, 10, 20, 20);
            const Detection hitGood   = det(8, 1, "luosi",   0.9f, 30, 30, 20, 20);

            // 6.3a 没目标 → OK
            FrameDecision fdNone = evaluateFrame(rules, cr, {});
            check(fdNone.state == ResultState::Ok && fdNone.reason == "no_roi_no_target_ok",
                  "没有启用的规则 + 无目标 → OK / no_roi_no_target_ok");

            // 6.3b 只检出**没勾 OK 类**的类别 → NG
            FrameDecision fdNg = evaluateFrame(rules, cr, { hitDefect });
            check(fdNg.state == ResultState::Ng && fdNg.reason == "no_roi_ng_class_hit",
                  "没有启用的规则 + 检出缺陷类 → NG / no_roi_ng_class_hit");

            // 6.3c 只检出**勾了 OK 类**的类别 → OK
            FrameDecision fdOk = evaluateFrame(rules, cr, { hitGood });
            check(fdOk.state == ResultState::Ok && fdOk.reason == "no_roi_only_ok_class",
                  "没有启用的规则 + 只检出良品类 → OK / no_roi_only_ok_class");

            // 6.3d ★ NG 与 OK 同图 → **NG 优先**
            FrameDecision fdMix = evaluateFrame(rules, cr, { hitGood, hitDefect });
            check(fdMix.state == ResultState::Ng,
                  "★ 一张图里 NG 类和 OK 类都有 → 优先判 NG");
            check(fdMix.results.size() == 2, "整幅判定要把逐框结果都发出来");
            check(fdMix.results[0].state == ResultState::Ok &&
                  fdMix.results[1].state == ResultState::Ng,
                  "逐框结果各自带自己的结论（良品框 OK、缺陷框 NG），界面靠它上色");
        }
        // 6.3f ★ 有启用 ROI 时 → **ROI 说了算**，类别表的「OK 类」不参与
        //
        //   用户 2026-09-14：「但如果后面有 roi 规则，那就按照 roi ——
        //   比如某类识别出来是 OK（类别表里勾了 OK 类），但他加入了 NG 的 ROI 范围，
        //   那也按 ROI 里面判：出现这类就是 NG」
        //
        //   这条钉的是**优先级**：ROI 自己的 NG/OK 类别表 > 类别表的「OK 类」。
        //   （实现上 evalRoi 只读 rule.ngClasses / rule.okClasses，
        //     从不查 classRules —— 这条用例就是防它以后被"顺手"改成两边都看。）
        {
            ClassFilterRule rGood = rule(1, "luosi", true, 0.0f, 1.0f, 0.0f, 1e9f, 0.0f, 1e9f);
            rGood.okClass = true;                       // 类别表里它是**良品**
            std::vector<ClassFilterRule> cr = { rGood };

            const Detection d = det(1, 1, "luosi", 0.9f, 150, 150, 40, 40);

            // 良品类被塞进 ROI 的 **NG** 名单 → 按 ROI 判 NG
            std::vector<RoiRule> ngRoi = { roi("r", Rect{100, 100, 200, 200},
                                               { makeClassRef(1, "luosi") }, {}) };
            FrameDecision fdNg = evaluateFrame(ngRoi, cr, { d });
            check(fdNg.state == ResultState::Ng,
                  "★ 类别表里勾了 OK 类，但被放进 ROI 的 NG 名单 → 按 ROI 判 NG");

            // 反向也要一致：缺陷类被放进 ROI 的 **OK** 名单 → 按 ROI 判 OK
            std::vector<RoiRule> okRoi = { roi("r", Rect{100, 100, 200, 200},
                                               {}, { makeClassRef(1, "luosi") }) };
            FrameDecision fdOk = evaluateFrame(okRoi, cr, { d });
            check(fdOk.state == ResultState::Ok,
                  "★ 反向同理：放进 ROI 的 OK 名单 → 按 ROI 判 OK（两边都归 ROI 管）");
        }

        // 6.3e 表里没有这个类别 → 当缺陷类处理（安全方向）
        {
            std::vector<RoiRule> rules = { roi("a", Rect{0, 0, 100, 100}, ng, ok) };
            rules[0].enabled = false;
            FrameDecision fd = evaluateFrame(rules, {}, { det(9, 42, "unknown", 0.9f, 1, 1, 5, 5) });
            check(fd.state == ResultState::Ng,
                  "★ 类别不在表里 → 当缺陷类判 NG（不会因为漏配就放过）");
        }
        // 6.4 重复 ruleId → **NG**（★ 2026-10-19：不再有 Invalid 这种结果）
        // ★ 这两条是与移植源的有意偏离，专门钉住：
        //   源实现里"前面某条已判 OK、后面这条配置非法"会带着 state=Ok 返回，
        //   而调用方 `resultCode = (state==Ng)?2:1` 会把它当成 OK 发出去。
        //   ⇒ 配置非法一律 **NG**（判不了就不能算合格），绝不放行、也不留第三种状态。
        {
            std::vector<RoiRule> rules = {
                roi("dup", Rect{0, 0, 100, 100}, ng, ok),
                roi("dup", Rect{200, 200, 100, 100}, ng, ok),
            };
            FrameDecision fd = evaluateFrame(rules, {}, {});
            check(fd.state == ResultState::Ng && fd.reason == "duplicate_rule_id",
                  "★ 重复 ruleId → **NG**（不能被前一条的 OK 带过去；也不再有 Invalid）");
        }
        // 6.5 规则本身非法 → **NG**，且 reason 透传
        {
            std::vector<RoiRule> rules = {
                roi("a", Rect{0, 0, 100, 100}, ng, ok),      // 这条先判成 OK
                roi("b", Rect{0, 0, 0, 100}, ng, ok),        // 这条尺寸非法
            };
            FrameDecision fd = evaluateFrame(rules, {}, {});
            check(fd.state == ResultState::Ng && fd.reason == "roi_size_invalid",
                  "★ 前一条 OK + 后一条非法 → 仍须 **NG**（缺陷不能因为配置错就放行）");
        }
    }

    // ============ 七、ROI **没配类别** → 有目标就 NG（2026-09-15 新口径）============
    //
    // 用户原话：「如果**增加了 roi**，如果**没有增加类别**，那就按——**经过过滤后，
    //           有目标，那就 NG**」。
    //
    // 和「一条启用的 ROI 都没有 → 整幅判定」（6.3）是同一套安全思路的两档：
    //   那一档没有 ROI 可归属；这一档**有 ROI、只是没挑类别**。
    // 原来这一档判 `Invalid`（整帧「无效」+ 算法页「规则无效」），
    // 而**新建一个 ROI 时两个列表本来就是空的** —— 用户"加个框看看"必然撞上。
    std::printf("\n=== 七、ROI 没配类别 → 有目标就 NG ===\n");
    {
        const Rect region{100, 100, 200, 200};

        // 7.1 没配类别 + 框内**有**目标（这里传进来的 d 已经是"通过类别过滤"的）→ NG
        {
            RoiRule r = roi("noCls", region, {}, {});
            std::vector<Detection> d = { det(1, 0, "whatever", 0.9f, 150, 150, 40, 40) };
            RoiEvaluation e = evalRoi(r, d);
            check(e.state == ResultState::Ng, "★ 没配类别 + 框内有目标 → NG（安全侧）");
            check(e.reason == "class_unset_any_target", "原因是 class_unset_any_target");
            check(e.insideDetectionIds.size() == 1, "框内的目标要记下来（界面叠加要用）");
        }
        // 7.2 没配类别 + 框内**没**目标 → 按这条 ROI 自己的「无目标策略」（默认 OK）
        {
            RoiRule r = roi("noCls", region, {}, {});
            std::vector<Detection> d = { det(1, 0, "outside", 0.9f, 900, 900, 40, 40) };
            RoiEvaluation e = evalRoi(r, d);
            check(e.state == ResultState::Ok && e.reason == "no_matching_target",
                  "没配类别 + 框内没目标 → 按「无目标策略」（默认 OK）");
        }
        // 7.3 ★ 无目标策略设成 NG 的人**不能被绕过**
        {
            RoiRule r = roi("noCls", region, {}, {}, NoObjectPolicy::Ng);
            RoiEvaluation e = evalRoi(r, {});
            check(e.state == ResultState::Ng,
                  "★ 没配类别 + 无目标 + 无目标策略=NG → NG（不能绕过这条设置）");
        }
        // 7.4 停用的空类别 ROI 不参与
        {
            RoiRule r = roi("noCls", region, {}, {});
            r.enabled = false;
            RoiEvaluation e = evalRoi(r, { det(1, 0, "x", 0.9f, 150, 150, 40, 40) });
            check(e.state == ResultState::Ok && e.reason == "rule_disabled",
                  "停用的 ROI 不参与判定");
        }
        // 7.5 整帧：空类别 ROI 判 NG → 整帧 NG（**不再是 Invalid**）
        {
            std::vector<RoiRule> rules = { roi("noCls", region, {}, {}) };
            std::vector<Detection> d = { det(1, 0, "whatever", 0.9f, 150, 150, 40, 40) };
            FrameDecision fd = evaluateFrame(rules, {}, d);
            check(fd.state == ResultState::Ng,
                  "★★ 整帧：空类别 ROI + 有目标 → NG（**不再是「无效」**）");
            check(fd.reason == "roi_ng", "整帧原因是 roi_ng（不是 Invalid）");
        }
    }

    std::printf("\n================ PASS=%d FAIL=%d ================\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
