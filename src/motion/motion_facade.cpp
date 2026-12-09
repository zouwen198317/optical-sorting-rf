#include "motion/motion_facade.h"

#include "motion/motion_client.h"

namespace yj {

namespace {

// ------------------------------------------------------------------
// 主程序侧：包 MotionClient。每个方法都是薄转发 —— 不在这里做任何判断，
// 免得两个实现的行为出现偏差（"界面在两边长得一样但行为不一样"最难查）。
// ------------------------------------------------------------------
class ClientFacade : public IMotionFacade {
public:
    explicit ClientFacade(MotionClient& c) : c_(c) {}

    bool        connected() const override { return c_.connected(); }
    std::string lastError() const override { return c_.lastError(); }
    std::string whereAmI()  const override { return "主程序（经 IPC 指挥宿主进程）"; }

    bool ensureConnected() override { return c_.ensureConnected(); }
    bool ping()            override { return c_.ping(); }
    void reconnect()       override { c_.stop(); c_.start(); c_.ensureConnected(); }
    bool disconnect()      override { c_.disconnect(); return !c_.connected(); }

    bool openBoard(unsigned short type, unsigned short num, std::string& err) override
    {
        return c_.openBoard(type, num, &err);
    }
    bool closeBoard(std::string& err) override { return c_.closeBoard(&err); }

    bool jog(double v, double a) override { return c_.sendJog(v, a); }

    BoardStatus status() const override { return c_.lastStatus(); }
    bool queryStatus(BoardStatus& out) override { return c_.queryStatus(out); }

    bool sendStart()        override { return c_.sendStart(); }
    bool sendStop()         override { return c_.sendStop(); }
    bool setStopDelaySec(int s) override { return c_.sendStopDelaySec(s); }
    bool sendEstop()        override { return c_.sendEstop(); }
    bool sendClearAlarm()   override { return c_.sendClearAlarm(); }
    bool sendClearCounts()  override { return c_.sendClearCounts(); }
    void resetCommStats()   override { c_.resetCommStats(); }
    bool sendClearEncoder() override { return c_.sendClearEncoder(); }
    bool setServoEnable(unsigned short axis, bool on) override
    {
        return c_.setServoEnable(axis, on);
    }

    bool setAxisParams(const AxisParams& p) override { return c_.setAxisParams(p); }
    bool setIoMap(const IoMap& m) override           { return c_.setIoMap(m); }
    bool setSafety(const MotionSafety& s) override   { return c_.setSafety(s); }
    bool setCameraBlowConfig(unsigned short cam, unsigned short blow) override
    {
        return c_.setCameraBlowConfig(cam, blow);
    }

    bool setBoardCameraSlots(int n) override         { return c_.setBoardCameraSlots(n); }
    bool setCameraPoint(unsigned short cam, const CameraPoint& p) override
    {
        return c_.setCameraPoint(cam, p);
    }

    bool sendExternalGpio(unsigned short bank, unsigned short io, int holdMs) override
    {
        return c_.sendExternalGpio(bank, io, holdMs);
    }

    bool setOutputBit(unsigned short io, bool on) override
    {
        return c_.setOutputBit(io, on);
    }

    int clearResultQueue() override { return c_.clearResultQueue(); }

    bool setPieceKeepLength(unsigned long pulses) override
    {
        return c_.setPieceKeepLength(pulses);
    }

    void setBoardDelayMs(int ms) override     { c_.setBoardDelayMs(ms); }
    void setPiecePitch(long pulses) override  { c_.setPiecePitch(pulses); }

    MotionCommStats comm() const override
    {
        const MotionClient::Stats s = c_.stats();
        MotionCommStats o;
        o.hasIpc          = true;
        o.sent            = s.sent;
        o.consumed        = s.consumed;
        o.pending         = s.pending;
        o.dropped         = s.dropped;
        o.childReceived   = s.childReceived;
        o.childApplied    = s.childAppliedSinceClear;
        o.childSkipped    = s.childSkipped;
        o.childEstopAt    = s.childEstopAt;
        o.protoErrors     = s.protoErrors;
        return o;
    }

private:
    MotionClient& c_;
};

} // namespace

IMotionFacade* makeClientFacade(MotionClient& client)
{
    return new ClientFacade(client);
}

} // namespace yj
