#include "motion/motion_protocol.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace yj {
namespace proto {

namespace {

// 值里不允许出现空格/换行（换行会破坏"一行一条"的分帧）。
// 真出现了一律替换成 '_'：宁可值读出来不对，也不能让整条链路的分帧错位 ——
// 分帧一错，后面所有报文都跟着错，比单条值错严重得多。
void sanitize(const std::string& in, std::string& out)
{
    for (char c : in)
    {
        if (c == ' ' || c == '\n' || c == '\r')
            out.push_back('_');
        else
            out.push_back(c);
    }
}

} // namespace

std::string Msg::str(const char* k, const std::string& def) const
{
    auto it = kv.find(k);
    return (it == kv.end()) ? def : it->second;
}

long long Msg::num(const char* k, long long def) const
{
    auto it = kv.find(k);
    if (it == kv.end() || it->second.empty())
        return def;
    errno = 0;
    char* end = nullptr;
    const long long v = std::strtoll(it->second.c_str(), &end, 10);
    if (errno != 0 || end == it->second.c_str())
        return def;
    return v;
}

double Msg::real(const char* k, double def) const
{
    auto it = kv.find(k);
    if (it == kv.end() || it->second.empty())
        return def;
    errno = 0;
    char* end = nullptr;
    const double v = std::strtod(it->second.c_str(), &end);
    if (errno != 0 || end == it->second.c_str())
        return def;
    return v;
}

bool parse(const std::string& line, Msg& out)
{
    out.kv.clear();

    size_t b = 0;
    size_t e = line.size();
    while (b < e && (line[b] == ' ' || line[b] == '\r' || line[b] == '\n'))
        ++b;
    while (e > b && (line[e - 1] == '\r' || line[e - 1] == '\n' || line[e - 1] == ' '))
        --e;
    if (b >= e)
        return false;

    size_t p = b;
    while (p < e)
    {
        while (p < e && line[p] == ' ')
            ++p;
        size_t q = p;
        while (q < e && line[q] != ' ')
            ++q;
        if (q > p)
        {
            const std::string tok = line.substr(p, q - p);
            const size_t eq = tok.find('=');
            if (eq == std::string::npos)
            {
                // 只有第一个 token 允许没有 '='：那是版本号。
                // 后面的 token 没 '=' 就是报文畸形，整条丢（不猜）。
                if (p != b)
                    return false;
                if (tok != kVersion)
                    return false;
            }
            else
            {
                const std::string key = tok.substr(0, eq);
                const std::string val = tok.substr(eq + 1);
                if (key.empty())
                    return false;
                out.kv[key] = val;
            }
        }
        p = q;
    }

    // 版本号在第一轮已经校验过：第一个 token 必须恰好等于 kVersion。
    // 没有版本号的报文（比如母工程那种裸 JSON）会在这里被挡掉，
    // 不会被"就当它是 v1"地蒙混过关。
    return true;
}

Writer& Writer::add(const char* k, const std::string& v)
{
    if (!s_.empty())
        s_.push_back(' ');
    s_ += k;
    s_.push_back('=');
    std::string clean;
    sanitize(v, clean);
    s_ += clean;
    return *this;
}

Writer& Writer::add(const char* k, long long v)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%lld", v);
    return add(k, std::string(buf));
}

Writer& Writer::add(const char* k, double v)
{
    return add(k, fmt(v));
}

std::string Writer::line() const
{
    std::string out = kVersion;
    if (!s_.empty())
    {
        out.push_back(' ');
        out += s_;
    }
    out.push_back('\n');
    return out;
}

std::string fmt(double v)
{
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%.6f", v);
    std::string s(buf);
    if (s.find('.') != std::string::npos)
    {
        while (!s.empty() && s.back() == '0')
            s.pop_back();
        if (!s.empty() && s.back() == '.')
            s.pop_back();
    }
    if (s == "-0")
        s = "0";
    return s;
}

} // namespace proto
} // namespace yj
