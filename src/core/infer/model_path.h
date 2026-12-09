#pragma once

// 模型路径的解析规则（**两个检测后端共用同一套**，所以单独放一个头，
// 不各写一份 —— 这不是算法逻辑，是"现场怎么摆模型文件"的约定）。
//
// 用户 2026-09-15：
//   「yj 和 rf 两个工程的加载模型，都有问题，**点击浏览，应该是选择文件夹而不是文件**。
//     我会做成标准的 **best.trt** 和 **predefined_classes.txt** 类别文件，
//     **没有这两个文件你就提示就可以了**」。
//
// 所以约定是：**一个模型文件夹**，里面固定放
//     best.trt（或 best.engine）   +   predefined_classes.txt
// 界面上选的是**文件夹**；这里把它解析成真正的引擎文件路径。
// ★ 兼容老的"直接给文件"的配置 —— `.trt/.engine/.onnx` 结尾就当文件用，
//   所以已经存过 `.../model/best.trt` 的配置不用改、照样能加载。

#include <fstream>
#include <string>

namespace yj {

// 路径是不是一个已存在的**普通文件**（打开的写法能跨平台，也不依赖 <filesystem>）
inline bool fileExistsAt(const std::string& p)
{
    std::ifstream f(p, std::ios::binary);
    return f.good();
}

// 路径像不像一个目录（末尾分隔符，或没有扩展名）。
// 只是个启发式 —— 真正的判据是"文件打不开、但拼上 best.trt 能打开"，见下。
inline bool looksLikeDir(const std::string& p)
{
    if (p.empty())
        return false;
    const char last = p.back();
    if (last == '/' || last == '\\')
        return true;
    const size_t slash = p.find_last_of("/\\");
    const std::string name = (slash == std::string::npos) ? p : p.substr(slash + 1);
    return name.find('.') == std::string::npos;
}

// 把配置里的"模型路径"解析成**真正的引擎文件路径**。
//   · 给的是文件夹 → 找里面的 best.trt（其次 best.engine）
//   · 给的是文件   → 原样返回（老的配置继续能用）
// 解析不出来返回空串，并把原因写进 *why（界面直接拿去提示）。
inline std::string resolveModelFile(const std::string& modelPath, std::string* why)
{
    if (modelPath.empty())
    {
        if (why) *why = "还没设模型路径";
        return {};
    }

    // ① 本身就是文件 → 直接用（兼容老配置）
    if (!looksLikeDir(modelPath) && fileExistsAt(modelPath))
        return modelPath;

    // ② 当文件夹处理：拼上末尾分隔符再找
    std::string dir = modelPath;
    if (!dir.empty() && dir.back() != '/' && dir.back() != '\\')
        dir += '/';

    const char* kEngineNames[] = {"best.trt", "best.engine"};
    for (const char* n : kEngineNames)
    {
        const std::string full = dir + n;
        if (fileExistsAt(full))
            return full;
    }

    // ③ 文件夹里没有标准引擎文件 —— 如实说清楚该放什么
    if (why)
        *why = "这个文件夹里没有 best.trt（或 best.engine）—— 模型文件夹里要放 "
               "best.trt 和 predefined_classes.txt";
    return {};
}

} // namespace yj
