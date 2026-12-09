#pragma once

// 配置读写（**XML 格式**）。
//
// 用户 2026-09-12：「所有保存参数都用 xml 格式吧，或者 json 格式，不能用 ini 格式」。
// 选 XML 而不是 JSON：母工程的工程文件本来就是 XML，且第三方 tinyxml2 已在工程里。
//
// ★ 为什么这次只换"文件格式"、不动调用方：
//   内存里仍是 `Document = map<段, map<键,值>>`，而这正好**1:1 映射成 XML** ——
//   段 = 元素、键 = 属性。于是 runtime.cpp 里那 152 处 ini::getXxx/put 一行都不用改，
//   只把 load/save 的**落盘格式**换掉。改动面最小，风险也最小。
//
//   落到盘上长这样：
//     <imgui_yj>
//       <rig cameracount="4" userealcams="1" ... />
//       <cam0 name="相机 1" serial="CCD1" vendor="海康" ... />
//       <algo0 modelpath="..." confthreshold="0.400" ... />
//       <io danbu="5" ... />  <axis runspeed="30000" ... />  <point1 position="21234" ... />
//     </imgui_yj>
//
// ⚠ 与现场型号文件的区别：母工程的型号 .csv 其实是 INI，且**要求逐字节保真**，
//   那个不能走这里。这里是**我们自己生成的**配置，只求能可靠往返。
//
// ⚠ 命名空间还叫 ini（历史原因）。要改名的话得动 152 处调用，不值得 ——
//   它现在只是"配置存储"的代号，与格式无关。

#include <map>
#include <string>

namespace yj {
namespace ini {

using Section  = std::map<std::string, std::string>;
using Document = std::map<std::string, Section>;

// 读（XML）。文件不存在返回 false（不是错误，是"还没有配置"）。
bool load(const std::string& path, Document& out);

// 写（XML）。先写 .tmp 再改名，避免掉电/崩溃留下半个文件。
bool save(const std::string& path, const Document& doc);

// 只读一次旧版 INI —— 仅用于**一次性迁移**（老的 imgui_yj.ini → 新的 .xml）。
// 新代码不要用它，用户已明确"不能用 ini 格式"。
bool loadLegacyIni(const std::string& path, Document& out);

// --- 取值助手：拿不到就用默认值，不抛 ---
std::string  getStr(const Document& d, const std::string& sec, const std::string& key,
                    const std::string& def = std::string());
long         getLong(const Document& d, const std::string& sec, const std::string& key, long def);
double       getDouble(const Document& d, const std::string& sec, const std::string& key, double def);
bool         getBool(const Document& d, const std::string& sec, const std::string& key, bool def);

void put(Document& d, const std::string& sec, const std::string& key, const std::string& val);

// ★★ 这个 `const char*` 重载**必须显式写出来**，不能靠 `std::string` 那个隐式转换。
//
//   没有它的时候，调用方传 `char buf[512]`（snprintf 拼出来的那种）会这样选重载：
//     · char* → std::string ：**用户自定义转换**
//     · char* → bool        ：**标准转换**
//   标准转换优先于用户自定义转换 —— 于是 `buf` 被静静地当成 `bool`，
//   **内容整个丢掉，只存下一个 "1"**。不报错、不警告。
//
//   实例（2026-09-12 查出）：类别规则 `classruleN` 与 ROI `roiN` 两条写盘路径
//   都是 `char buf[] + snprintf + ini::put`，于是**它们的持久化一直是坏的** ——
//   保存后重开就回到默认值，用户看到的是"改了保存又变回去"。
//
//   有了这个重载，char* → const char* 是"限定转换"（Exact Match 级），
//   稳赢 bool 的 Conversion 级。
void put(Document& d, const std::string& sec, const std::string& key, const char* val);
void put(Document& d, const std::string& sec, const std::string& key, long val);
void put(Document& d, const std::string& sec, const std::string& key, double val, int decimals = 3);
void put(Document& d, const std::string& sec, const std::string& key, bool val);

} // namespace ini
} // namespace yj
