#include "core/config_store.h"
#include "core/win_path.h"   // 窄字符文件接口要过 sysPath()

#include <cstdio>
#include <cctype>
#include <cstring>

#include "tinyxml2.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace yj {
namespace ini {

namespace {

std::string trim(const std::string& s)
{
    size_t a = 0;
    size_t b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n'))
        ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n'))
        --b;
    return s.substr(a, b - a);
}

} // namespace

// ⚠ 只用于**一次性迁移**旧配置，见头文件说明。新代码不要调。
bool loadLegacyIni(const std::string& path, Document& out)
{
    out.clear();

    std::ifstream f(sysPath(path).c_str(), std::ios::binary);   // 窄接口 → 过 sysPath（见 core/win_path.h）
    if (!f)
        return false;

    std::string cur;
    std::string line;
    while (std::getline(f, line))
    {
        const std::string t = trim(line);
        if (t.empty() || t[0] == ';' || t[0] == '#')
            continue;

        if (t.front() == '[' && t.back() == ']')
        {
            cur = t.substr(1, t.size() - 2);
            out[cur];   // 建段（即使是空的）
            continue;
        }

        const size_t eq = t.find('=');
        if (eq == std::string::npos || cur.empty())
            continue;

        // 键名统一小写：INI 通常大小写不敏感，统一了省得读的时候两种都试
        std::string key = trim(t.substr(0, eq));
        for (char& c : key)
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');

        out[cur][key] = trim(t.substr(eq + 1));
    }
    return true;
}


std::string getStr(const Document& d, const std::string& sec, const std::string& key,
                   const std::string& def)
{
    const auto s = d.find(sec);
    if (s == d.end())
        return def;
    const auto k = s->second.find(key);
    return (k == s->second.end()) ? def : k->second;
}

long getLong(const Document& d, const std::string& sec, const std::string& key, long def)
{
    const std::string v = getStr(d, sec, key);
    if (v.empty())
        return def;
    char* end = nullptr;
    const long r = std::strtol(v.c_str(), &end, 10);
    return (end == v.c_str()) ? def : r;
}

double getDouble(const Document& d, const std::string& sec, const std::string& key, double def)
{
    const std::string v = getStr(d, sec, key);
    if (v.empty())
        return def;
    char* end = nullptr;
    const double r = std::strtod(v.c_str(), &end);
    return (end == v.c_str()) ? def : r;
}

bool getBool(const Document& d, const std::string& sec, const std::string& key, bool def)
{
    const std::string v = getStr(d, sec, key);
    if (v.empty())
        return def;
    return v == "1" || v == "true" || v == "True" || v == "yes";
}

void put(Document& d, const std::string& sec, const std::string& key, const std::string& val)
{
    d[sec][key] = val;
}

// 见头文件里的说明：没有这个重载，传 char[] 会静默绑到 `bool` 那个重载，
// 内容被丢掉、只存一个 "1"。
void put(Document& d, const std::string& sec, const std::string& key, const char* val)
{
    d[sec][key] = (val != nullptr) ? std::string(val) : std::string();
}

void put(Document& d, const std::string& sec, const std::string& key, long val)
{
    d[sec][key] = std::to_string(val);
}

void put(Document& d, const std::string& sec, const std::string& key, double val, int decimals)
{
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", decimals, val);
    d[sec][key] = buf;
}

void put(Document& d, const std::string& sec, const std::string& key, bool val)
{
    d[sec][key] = val ? "1" : "0";
}

// ============================ XML 读写 ============================
// 段 = 元素、键 = 属性。就这么简单，够用且能可靠往返。

bool load(const std::string& path, Document& out)
{
    out.clear();

    tinyxml2::XMLDocument doc;
    if (doc.LoadFile(sysPath(path).c_str()) != tinyxml2::XML_SUCCESS)
        return false;

    const tinyxml2::XMLElement* root = doc.RootElement();
    if (root == nullptr)
        return false;

    for (const tinyxml2::XMLElement* sec = root->FirstChildElement();
         sec != nullptr; sec = sec->NextSiblingElement())
    {
        const char* secName = sec->Name();
        if (secName == nullptr)
            continue;
        Section& dst = out[secName];
        for (const tinyxml2::XMLAttribute* a = sec->FirstAttribute();
             a != nullptr; a = a->Next())
        {
            // 键名统一小写，与旧 INI 行为一致（读的时候只认小写，省得两种都试）
            std::string key = a->Name();
            for (char& c : key)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            dst[key] = a->Value() ? a->Value() : "";
        }
    }
    return true;
}

bool save(const std::string& path, const Document& doc)
{
    tinyxml2::XMLDocument xdoc;
    xdoc.InsertEndChild(xdoc.NewDeclaration());
    tinyxml2::XMLElement* root = xdoc.NewElement("imgui_yj");
    xdoc.InsertEndChild(root);

    for (const auto& kv : doc)
    {
        tinyxml2::XMLElement* sec = xdoc.NewElement(kv.first.c_str());
        for (const auto& kk : kv.second)
            sec->SetAttribute(kk.first.c_str(), kk.second.c_str());
        root->InsertEndChild(sec);
    }

    // 先写 .tmp 再改名 —— 掉电/崩溃不会留下半个文件（与旧 INI 一样的保护）
    const std::string tmp = path + ".tmp";
    if (xdoc.SaveFile(sysPath(tmp).c_str()) != tinyxml2::XML_SUCCESS)
        return false;
    std::remove(sysPath(path).c_str());
    return std::rename(sysPath(tmp).c_str(), sysPath(path).c_str()) == 0;
}

} // namespace ini
} // namespace yj
