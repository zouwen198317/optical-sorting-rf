#include "motion/motion_archive.h"
#include "core/win_path.h"   // 窄字符文件接口要过 sysPath()

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace yj {

namespace {

// 极简 CSV 行切分：档案是我们自己人写的，字段里没有逗号也没有引号，
// 所以不实现 RFC4180 那套转义 —— 但**要能容忍行尾 \r**（Windows 存的文件）。
std::vector<std::string> splitCsv(const std::string& line)
{
    std::vector<std::string> out;
    size_t p = 0;
    while (true)
    {
        size_t c = line.find(',', p);
        std::string one = (c == std::string::npos) ? line.substr(p) : line.substr(p, c - p);
        if (!one.empty() && one.back() == '\r')
            one.pop_back();
        out.push_back(one);
        if (c == std::string::npos)
            break;
        p = c + 1;
    }
    return out;
}

std::string trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
    while (b > a && (s[b-1] == ' ' || s[b-1] == '\t')) --b;
    return s.substr(a, b - a);
}

long toLong(const std::string& s) { return std::strtol(s.c_str(), nullptr, 10); }
double toDouble(const std::string& s) { return std::strtod(s.c_str(), nullptr); }

} // namespace

int MotionArchive::enabledCameraCount() const
{
    int n = 0;
    for (int i = 0; i < kArchiveCameraSlots && i < static_cast<int>(devices.size()); ++i)
        if (devices[static_cast<size_t>(i)].enabled)
            ++n;
    return n;
}

int MotionArchive::enabledBlowCount() const
{
    int n = 0;
    for (int i = kArchiveBlowSlotOk; i < kArchiveSlotCount && i < static_cast<int>(devices.size()); ++i)
        if (devices[static_cast<size_t>(i)].enabled)
            ++n;
    return n;
}

const ArchiveAxis* MotionArchive::axis0() const
{
    for (const ArchiveAxis& a : axes)
        if (a.axisIndex == 0)
            return &a;
    return axes.empty() ? nullptr : &axes.front();
}

bool loadMotionArchive(const std::string& csvPath, MotionArchive& out, std::string* err)
{
    std::ifstream f(sysPath(csvPath).c_str(), std::ios::binary);
    if (!f)
    {
        if (err) *err = "打不开档案文件：" + csvPath;
        return false;
    }

    out = MotionArchive{};
    out.devices.assign(kArchiveSlotCount, ArchiveDevice{});

    std::string line;
    bool headerSkipped = false;
    int  lineNo = 0;
    int  bad = 0;

    while (std::getline(f, line))
    {
        ++lineNo;
        const std::string t = trim(line);
        if (t.empty())
            continue;
        if (!headerSkipped && t.rfind("record_type", 0) == 0)
        {
            headerSkipped = true;
            continue;
        }

        const std::vector<std::string> c = splitCsv(line);
        if (c.size() < 5)
        {
            ++bad;
            continue;
        }

        const std::string& type  = trim(c[0]);
        const std::string& model = trim(c[1]);
        const std::string& scope = trim(c[2]);
        const std::string& key   = trim(c[3]);
        const std::string& value = trim(c[4]);

        if (type == "meta")
        {
            if (key == "default_model")
                out.modelName = value;
        }
        else if (type == "model")
        {
            if (!model.empty() && out.modelName.empty())
                out.modelName = model;

            if (scope == "base")
            {
                if (key == "name")         out.modelName = value;
                else if (key == "xiangjishu")
                    out.boardCameraSlots = static_cast<int>(toLong(value));
            }
            else if (scope == "io_input")
            {
                out.ioInput[key] = static_cast<int>(toLong(value));
            }
            else if (scope == "io_output")
            {
                out.ioOutput[key] = static_cast<int>(toLong(value));
            }
        }
        else if (type == "axis")
        {
            const int idx = static_cast<int>(toLong(scope));
            // 按 axis_index 找/建，不按下标 —— 档案里轴不一定从 0 连续排
            ArchiveAxis* a = nullptr;
            for (ArchiveAxis& e : out.axes)
                if (e.axisIndex == idx) { a = &e; break; }
            if (a == nullptr)
            {
                ArchiveAxis na;
                na.axisIndex = idx;
                out.axes.push_back(na);
                a = &out.axes.back();
            }

            if      (key == "zhanhao_index")      a->stationIndex = static_cast<int>(toLong(value));
            else if (key == "m_tingzhi_quxian")   a->stopCurve    = static_cast<int>(toLong(value));
            else if (key == "weizhi_mode")        a->posMode      = static_cast<int>(toLong(value));
            else if (key == "chushi_sudu")        a->initSpeed    = toDouble(value);
            else if (key == "yunxing_sud")        a->runSpeed     = toDouble(value);
            else if (key == "jia_sudu")           a->accel        = toDouble(value);
            else if (key == "jiajia_sudu")        a->jerk         = toDouble(value);
            else if (key == "jiesu_sudu")         a->endSpeed     = toDouble(value);
            else if (key == "zhuandongfangxia")   a->motionDir    = static_cast<int>(toLong(value));
            else if (key == "MaxSizePosition")    a->maxSizePos   = toLong(value);
            else if (key == "MinSizePosition")    a->minSizePos   = toLong(value);
            else if (key == "Min_DistancePosition") a->minDistPos = toLong(value);
            else if (key == "Min_Time_Interval")  a->minTimeGapMs = static_cast<int>(toLong(value));
            else if (key == "IN_IO_0_guolv")      a->inputFilter  = static_cast<int>(toLong(value));
            // 其余键忽略（以后档案加字段不该让读取失败）
        }
        else if (type == "device")
        {
            const int slot = static_cast<int>(toLong(scope));
            if (slot < 0 || slot >= kArchiveSlotCount)
                continue;
            ArchiveDevice& d = out.devices[static_cast<size_t>(slot)];

            if      (key == "if_enable")       d.enabled    = toLong(value) != 0;
            else if (key == "shebei_weizhi")   d.position   = toLong(value);
            else if (key == "yundong_fangxia") d.motionDir  = static_cast<int>(toLong(value));
            else if (key == "shuchu_weihao")   d.actionIO   = static_cast<int>(toLong(value));
            else if (key == "shuchu_dongzuo")  d.actionMode = static_cast<int>(toLong(value));
            else if (key == "yanshi")          d.delayMs    = toDouble(value);
        }
        else if (type == "ui")
        {
            out.uiState[key] = static_cast<int>(toLong(value));
        }
        else
        {
            ++bad;   // 未知 record_type：记数但不当致命错误
        }
    }

    if (out.devices.empty())
    {
        if (err) *err = "档案里一条 device 记录都没有，可能不是运控档案";
        return false;
    }

    if (err && bad > 0)
        *err = "有 " + std::to_string(bad) + " 行没认出来（已跳过）";

    return true;
}

} // namespace yj
