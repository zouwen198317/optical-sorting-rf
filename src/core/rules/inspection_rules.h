#pragma once

// 检测判定规则：类别过滤 + ROI 判定。
//
// 判定逻辑移植自同系列视觉工程。
// （纯逻辑、连 OpenCV 都不依赖，可原样搬）。**判定语义一行没改** ——
// 里面几处分支是那边踩坑修出来的（尤其 anyConfiguredClass 那一支），
// 自己重写很容易再踩回去。
//
// 本工程只做了一处结构改动：让这里成为**唯一的类型来源**。
// 参考工程是 filterDets 与 filterDisplayDets 两份实现手工保持同步，
// 那种重复迟早会走偏，这里不重复。

#include <cstdint>
#include <string>
#include <vector>

namespace yj {

struct Rect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

struct Detection {
    uint64_t    detectionId = 0;
    int         classId = -1;
    std::string className;
    float       confidence = 0.0f;
    Rect        box;
};

struct ClassFilterRule {
    int         classId = -1;
    std::string className;
    bool        enabled = true;
    float       minConfidence = 0.0f;
    float       maxConfidence = 1.0f;
    float       minWidth  = 0.0f;
    float       maxWidth  = 1000000000.0f;
    float       minHeight = 0.0f;
    float       maxHeight = 1000000000.0f;
    float       minArea   = 0.0f;
    float       maxArea   = 1000000000000000.0f;
    bool        usePhysicalScale = false;
    float       scaleWidth  = 1.0f;
    float       scaleHeight = 1.0f;

    // ★★ 「OK 类」——勾上 = **这类检出来算 OK**（良品类别）。
    //
    //   用户 2026-09-14：
    //     「在类表格里面增加多一列，打勾 —— 检出这类且没有被过滤，那就算是 OK，
    //       但所有类别一张图有 NG（就判 NG）」
    //
    //   只用在**没有启用 ROI 时的整幅判定**上（见 evaluateFrame）：
    //     · 检出框的类别勾了 OK 类 → 它贡献 OK
    //     · 没勾                        → 它贡献 NG（= 缺陷类）
    //     · 一张图里只要有一个"没勾的类"被检出 → 整幅 NG
    //   有启用 ROI 时**不参与**判定 —— 那种情况由 ROI 自己的 NG/OK 类别表说了算。
    //
    //   ⚠ 默认 `false` = 缺陷类：**没勾的类别一定会判 NG**，方向是安全的
    //     （新类别自动补进来时也不会被悄悄当成良品放过）。
    bool        okClass = false;
};

struct ClassRef {
    int         classId = -1;
    std::string className;
};

inline ClassRef makeClassRef(int id, const std::string& name)
{
    ClassRef r;
    r.classId   = id;
    r.className = name;
    return r;
}

enum class MatchMode { Any, All };
enum class NoObjectPolicy { Ok, Ng };
enum class ResultState { Invalid, Ok, Ng };
enum class ResultKind { Detection, VirtualRoi };

struct RoiRule {
    std::string ruleId;
    std::string name;
    Rect        region;
    bool        enabled = true;
    std::vector<ClassRef> ngClasses;
    std::vector<ClassRef> okClasses;
    MatchMode   ngMatchMode = MatchMode::Any;
    MatchMode   okMatchMode = MatchMode::Any;
    // ★ 默认 **OK**（用户 2026-09-12 当天先改成 NG、随即改回 OK：
    //   「算了，ROI 内无目标默认是 OK 吧」）。
    //
    //   两种取值的代价不对称，记在这儿免得以后再翻来覆去：
    //     判 NG → 框里没目标就吹掉。**算法该看见却没看见时会被拦住**（这是它的好处），
    //             但 ROI 画在"有时候有料、有时候没料"的工位上时会**误吹好料**。
    //     判 OK → 没目标就放过。**误吹少**，但"该看见没看见"会被静默放行。
    //   用户按自己产线的实际情况选了 OK。**新建的 ROI 默认走这个值**；
    //   个别需要严判的 ROI，在算法页把它的「无目标策略」单独改成 NG 即可。
    //   （已存过盘的 ROI 各自带着自己的值，不受这里影响。）
    NoObjectPolicy noObjectPolicy = NoObjectPolicy::Ok;
    // 框内 OK 类与 NG 类都满足时优先判谁：true=优先 NG（缺陷一票否决，默认）
    bool        ngPriority = true;
};

struct FilteredDetection {
    Detection   detection;
    bool        accepted = false;
    std::string rejectReason;
};

struct InspectionResult {
    ResultKind  kind = ResultKind::Detection;
    ResultState state = ResultState::Invalid;
    uint64_t    frameId = 0;
    std::string ruleId;
    uint64_t    detectionId = 0;
    int         classId = -1;
    std::string className;
};

struct RoiEvaluation {
    std::string ruleId;
    ResultState state = ResultState::Invalid;
    std::string reason;
    // ★★★ 2026-10-19（用户口径：**结果只有 OK / NG**）：
    //   规则本身非法时 `state` 给的是 **Ng**（判不了 = 不能算合格），
    //   但**必须能和"真的检出缺陷"区分开** —— 否则调用方会把原因覆盖成 `roi_ng`，
    //   现场看到"超差"却其实是"配置没配好"，查错方向就全歪了。
    //   `true` = 这个 Ng 是"配置/规则非法"造成的（不是缺陷）。
    bool        configError = false;
    std::vector<uint64_t> insideDetectionIds;
    std::vector<uint64_t> matchedNgDetectionIds;
    std::vector<uint64_t> matchedOkDetectionIds;
};

struct FrameDecision {
    ResultState state = ResultState::Invalid;
    uint64_t    frameId = 0;
    uint64_t    configRevision = 0;
    int         productIndex = -1;
    std::string projectId;
    std::string reason;
    std::vector<RoiEvaluation>    roiEvaluations;
    std::vector<InspectionResult> results;
};

// 类别过滤。rejectReason 逐条记录被拒原因，便于诊断"为什么这个目标没了"。
bool filterDets(const std::vector<Detection>& raw,
                const std::vector<ClassFilterRule>& rules,
                std::vector<Detection>& accepted,
                std::vector<FilteredDetection>* details = nullptr);

bool validRoi(const RoiRule& rule, std::string& error);

RoiEvaluation evalRoi(const RoiRule& rule,
                      const std::vector<Detection>& filtered,
                      std::vector<InspectionResult>* results = nullptr);

// `classRules` 只被**整幅判定**那一档用（没有启用 ROI 时）——
// 靠它查每个检出框的类别有没有被勾成「OK 类」，见 ClassFilterRule::okClass。
// 有启用 ROI 时这份表用不上（ROI 自己带 NG/OK 类别表）。
FrameDecision evaluateFrame(const std::vector<RoiRule>& rules,
                            const std::vector<ClassFilterRule>& classRules,
                            const std::vector<Detection>& filtered);

const char* resultStateName(ResultState s);

} // namespace yj
