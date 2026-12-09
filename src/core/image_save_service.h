#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "core/frame.h"

namespace yj {

class ImageSaveService
{
public:
    struct Request
    {
        std::string root;
        std::string projectName;
        std::string cameraName;
        uint64_t frameId = 0;
        uint64_t roundId = 0;
        ImageBufferPtr image;
        ResultState state = ResultState::Invalid;
        bool saveOriginal = false;
        bool saveOk = false;
        bool saveNg = false;
    };

    struct Status
    {
        bool running = false;
        size_t pending = 0;
        uint64_t writtenFiles = 0;
        uint64_t failedWrites = 0;
        uint64_t droppedRequests = 0;
        std::string lastError;
    };

    ImageSaveService() = default;
    ~ImageSaveService();

    ImageSaveService(const ImageSaveService&) = delete;
    ImageSaveService& operator=(const ImageSaveService&) = delete;

    void start();
    void stop();
    bool submit(Request request);
    Status status() const;

private:
    void workerLoop();
    void process(const Request& request);

    static constexpr size_t kMaxQueueSize = 512;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Request> queue_;
    std::thread worker_;
    bool accepting_ = false;
    uint64_t writtenFiles_ = 0;
    uint64_t failedWrites_ = 0;
    uint64_t droppedRequests_ = 0;
    std::string lastError_;
};

} // namespace yj
