#include "motion/motion_board.h"

#include <cstring>

#include "core/common.h"
#include "motion/motion_board_mcf.h"   // 工厂要调 McfMotionBoard::create

namespace yj {

namespace {

// 吹气口在相机下游的默认距离：一个料距。
// 现场"相机在自己工位拍照、下游才吹气"就是这个意思；取一个料距既够短
// （仿真里几毫秒就到点，肉眼/测试都看得见）又不会和拍照点重叠。
// 用 setPiecePitch 改料距，吹气口的距离跟着一起变 —— 两者本来就是同一个物理量。
constexpr long kDefaultPiecePitch = 2000;

} // namespace

// ============================ 工厂 ============================
std::unique_ptr<IMotionBoard> createMotionBoard(std::string* error)
{
    // ★ 用户 2026-09-12：「不要什么仿真，只能在 测试设备上真机测试」。
    //   所以这里**只认真卡**：MCDLL_NET.dll 加载不到（或入口不全）就返回 nullptr
    //   并把原因写进 *error，**绝不静默回退仿真卡**。
    //   静默回退会让"跑通了"变成假结论 —— 而那正是之前排查绕远路的根源。
    return McfMotionBoard::create(error);
}


} // namespace yj
