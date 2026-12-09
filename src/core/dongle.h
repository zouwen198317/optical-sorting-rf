// ============ ★★ 加密狗（许可）============
//
// 用户 2026-09-15：「在开始还是哪里 加加密狗部分，就是**打开软件，如果没有加密狗就提示；
//   运行过程中拔出也不行**」。狗是**U 盘形状**的那种硬件狗。
//
// 接口来自母工程（`jiasuban_0907_PLC_danjiban/jiami/`），原样照搬：
//
//     extern "C" int jianchashifou_youjiamigou();      // -1 = 没插 / 被拔掉
//
// ⚠ 母工程里**第二次检查**（显示「软件到期」）用的是**同一个函数、同一个 -1** ——
//   那是复制粘贴写错的（同一个调用分不出"没狗"和"到期"）。这里**不照抄**。
//
// ★★ 为什么**动态加载**（LoadLibrary）而不是像母工程那样隐式链接：
//   隐式链接会把 `yuanjing_ai_yuesu.dll` 写进 exe 的**导入表** ——
//   于是 dll 不在 exe 旁时**进程根本起不来**：双击没反应，Windows 只丢一句
//   "找不到 xxx.dll"，现场毫无头绪。
//   动态加载把这种情况变成我们自己的一句「加密狗组件缺失」，能看懂、能自查。
//   （顺带：本地开发机没插狗时，也是**我们的提示框**，不是"打不开"。）
//
// ⚠ `yuanjing_ai_yuesu.dll` **依赖 `ViKey.dll`**（狗厂运行库，3.6 MB）——
//   **两个都要放在 exe 旁**，少一个都会 LoadLibrary 失败。
//   CMake 会拷进 build/Release，`deploy.bat` 也要推这两个（两边都少不得）。

#pragma once

#include <string>

namespace yj {

// 现在有没有狗。`why` 非空时带上人话原因（组件缺失 / 没检测到 / 未到期…）。
// ⚠ 组件缺失与"没插狗"要分得开 —— 一个要查部署，一个要插狗。
bool donglePresent(std::string* why = nullptr);

// 运行中巡检：**每 10 秒**查一次（照母工程的节奏）。
//   掉了 → 置 `dongleLost()` + 报警（DongleMissing）；插回来 → 自动清掉。
void startDongleWatch();
void stopDongleWatch();

// UI 读它决定要不要弹提示、要不要停机。
bool dongleLost();

} // namespace yj
