#pragma once

#include <memory>
#include "core/camera/camera.h"

namespace yj {

class CameraMind final : public ICamera {
public:
    CameraMind();
    ~CameraMind() override;
    static bool probeSdk();
    static bool isSdkLoaded();
    int listCameras(std::vector<std::string>& out);
    int open(const std::string& device);
    void close();
    const std::string& lastError() const;
    const CameraConfig& config() const override;
    void setSink(RawSink sink) override;
    bool start() override;
    void stop() override;
    bool isRunning() const override;
    void softTrigger() override;
    void applyConfig(const CameraConfig& cfg) override;
    uint64_t deliveredFrames() const override;
    bool setUserDefinedName(const std::string& name) override;
    bool getFloatProp(const char* name, FloatProp& out) const override;
    bool getEnumProp(const char* name, EnumProp& out) const override;
    bool getBoolProp(const char* name, bool& out) const override;
#if YJ_MIND_ENUM_WRITE
    bool setEnumProp(const char* name, int value) override;
#endif

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

} // namespace yj
