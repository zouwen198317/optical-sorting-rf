#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>

// 运控 IPC 协议 —— 一行一条，UTF-8，'\n' 结尾。
//
// 为什么自己定一套而不照抄母工程：
//   母工程 a_move_car_process_proxy.cpp:49 把 QJsonObject 压成一行 JSON 走
//   QLocalSocket，报文里**既没有协议版本号，也没有请求 ID**。这两样缺一个都会让
//   "新旧版本对不上"表现成"没反应"而不是"报错"：
//     · 没有版本号 → 字段改名/换义之后两边照样解析得动，只是行为悄悄变了；
//     · 没有请求 ID → 多条命令的回执只能按到达顺序猜，串一条就全错位。
//   所以这里每条报文都以版本号开头，需要回执的命令带 req=<id>。
//
// 格式刻意不用 JSON：链路里 result 是高频报文（每颗料一条），
// k=v 空格分隔的解析比 JSON 便宜一个数量级；值里禁止空格，解析不可能有歧义。

namespace yj {
namespace proto {

inline constexpr const char* kVersion = "v1";

struct Msg {
    std::unordered_map<std::string, std::string> kv;

    bool        has(const char* k) const { return kv.find(k) != kv.end(); }
    std::string str(const char* k, const std::string& def = std::string()) const;
    long long   num(const char* k, long long def = 0) const;
    double      real(const char* k, double def = 0.0) const;
};

// 解析一行（结尾 '\n' 可有可无）。版本号不认识 → 返回 false，调用方按"协议不匹配"计数丢弃。
bool parse(const std::string& line, Msg& out);

// 组装一行。line() 保证以 '\n' 结尾，可以直接写进管道。
class Writer {
public:
    Writer& add(const char* k, const std::string& v);
    Writer& add(const char* k, long long v);
    // 单独给 int 一个重载：否则 add("ok", 1) 在 long long 与 double 之间二义
    Writer& add(const char* k, int v) { return add(k, static_cast<long long>(v)); }
    Writer& add(const char* k, unsigned int v) { return add(k, static_cast<long long>(v)); }
    Writer& add(const char* k, unsigned long v) { return add(k, static_cast<long long>(v)); }
    Writer& add(const char* k, unsigned long long v) { return add(k, static_cast<long long>(v)); }
    Writer& add(const char* k, double v);
    std::string line() const;

private:
    std::string s_;
};

// 浮点转字符串：去掉尾随 0，免得出现 "1.000000" 这种又长又难读的写法
std::string fmt(double v);

} // namespace proto
} // namespace yj
