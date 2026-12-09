#include "core/image_save_service.h"

#include <cstdio>

#include <windows.h>
#include <opencv2/imgcodecs.hpp>

#include "core/common.h"
#include "core/win_path.h"

namespace yj {
namespace {

std::string safeSegment(const std::string& value, const char* fallback)
{
    std::string result;
    result.reserve(value.size());
    for (const unsigned char c : value)
    {
        if (c < 32 || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
            result.push_back('_');
        else
            result.push_back(static_cast<char>(c));
    }
    while (!result.empty() && (result.back() == ' ' || result.back() == '.'))
        result.pop_back();
    return result.empty() ? std::string(fallback) : result;
}

bool ensureDirectory(const std::string& path)
{
    if (path.empty())
        return false;

    std::string current;
    for (size_t i = 0; i < path.size(); ++i)
    {
        current += path[i];
        if (path[i] != '/' && path[i] != '\\' && i + 1 != path.size())
            continue;
        if (current.size() >= 2 && current[1] == ':' && current.size() <= 3)
            continue;
        ::CreateDirectoryA(sysPath(current).c_str(), nullptr);
    }

    const DWORD attr = ::GetFileAttributesA(sysPath(path).c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::string joinPath(const std::string& left, const std::string& right)
{
    if (left.empty()) return right;
    if (right.empty()) return left;
    return left.back() == '/' || left.back() == '\\' ? left + right : left + "/" + right;
}

} // namespace

ImageSaveService::~ImageSaveService()
{
    stop();
}

void ImageSaveService::start()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (accepting_)
        return;
    accepting_ = true;
    worker_ = std::thread(&ImageSaveService::workerLoop, this);
}

void ImageSaveService::stop()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        accepting_ = false;
    }
    cv_.notify_all();
    if (worker_.joinable())
        worker_.join();

    std::lock_guard<std::mutex> lock(mutex_);
    queue_.clear();
}

bool ImageSaveService::submit(Request request)
{
    if (request.root.empty() || !request.image || request.image->mat.empty())
        return true;

    const bool wantsOk = request.saveOk && request.state == ResultState::Ok;
    const bool wantsNg = request.saveNg && request.state == ResultState::Ng;
    if (!request.saveOriginal && !wantsOk && !wantsNg)
        return true;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!accepting_)
            return false;
        if (queue_.size() >= kMaxQueueSize)
        {
            ++droppedRequests_;
            lastError_ = "图像保存队列已满，未保存当前帧";
            coreLog("★[图像保存] 队列已满，保存请求被拒绝");
            return false;
        }
        queue_.push_back(std::move(request));
    }
    cv_.notify_one();
    return true;
}

ImageSaveService::Status ImageSaveService::status() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    Status result;
    result.running = accepting_;
    result.pending = queue_.size();
    result.writtenFiles = writtenFiles_;
    result.failedWrites = failedWrites_;
    result.droppedRequests = droppedRequests_;
    result.lastError = lastError_;
    return result;
}

void ImageSaveService::workerLoop()
{
    for (;;)
    {
        Request request;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return !queue_.empty() || !accepting_; });
            if (queue_.empty() && !accepting_)
                return;
            request = std::move(queue_.front());
            queue_.pop_front();
        }
        process(request);
    }
}

void ImageSaveService::process(const Request& request)
{
    const std::string project = safeSegment(request.projectName, "未命名工程");
    const std::string camera = safeSegment(request.cameraName, "未命名相机");
    const std::string base = joinPath(joinPath(request.root, project), camera);
    SYSTEMTIME savedAt{};
    ::GetLocalTime(&savedAt);
    char stamp[40];
    std::snprintf(stamp, sizeof(stamp), "%04u%02u%02u_%02u%02u%02u_%03u",
                  savedAt.wYear, savedAt.wMonth, savedAt.wDay,
                  savedAt.wHour, savedAt.wMinute, savedAt.wSecond, savedAt.wMilliseconds);
    const std::string stem = std::string(stamp) + "_f" + std::to_string(request.frameId) +
                             "_r" + std::to_string(request.roundId);

    struct Target { bool enabled; const char* folder; };
    const Target targets[] = {
        {request.saveOriginal, "原图"},
        {request.saveOk && request.state == ResultState::Ok, "ok"},
        {request.saveNg && request.state == ResultState::Ng, "ng"},
    };

    // 编号每次开始会归零。保存 worker 内统一选一个三类目录均未占用的名称，
    // 防止同毫秒重名/系统校时/重启覆盖，也保证同一请求原图与结果图同名。
    std::string fileName;
    for (uint64_t suffix = 0;; ++suffix)
    {
        fileName = stem + (suffix == 0 ? "" : "_" + std::to_string(suffix)) + ".png";
        bool exists = false;
        for (const Target& target : targets)
        {
            const std::string path = joinPath(joinPath(base, target.folder), fileName);
            if (::GetFileAttributesA(sysPath(path).c_str()) != INVALID_FILE_ATTRIBUTES)
            {
                exists = true;
                break;
            }
        }
        if (!exists)
            break;
    }

    for (const Target& target : targets)
    {
        if (!target.enabled)
            continue;
        const std::string dir = joinPath(base, target.folder);
        const std::string path = joinPath(dir, fileName);
        bool ok = false;
        std::string error;
        try
        {
            ok = ensureDirectory(dir) && cv::imwrite(sysPath(path), request.image->mat);
            if (!ok)
                error = "保存图像失败：" + path;
        }
        catch (const cv::Exception& e)
        {
            error = "保存图像异常：" + path + "（" + e.what() + "）";
        }
        catch (const std::exception& e)
        {
            error = "保存图像异常：" + path + "（" + e.what() + "）";
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (ok)
            ++writtenFiles_;
        else
        {
            ++failedWrites_;
            lastError_ = error.empty() ? ("保存图像失败：" + path) : error;
            coreLog(("★[图像保存] " + lastError_).c_str());
        }
    }
}

} // namespace yj
