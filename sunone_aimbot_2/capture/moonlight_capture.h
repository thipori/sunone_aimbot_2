#ifndef MOONLIGHT_CAPTURE_H
#define MOONLIGHT_CAPTURE_H

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include "capture.h"
#include "moonlight_gpu_decoder.h"

struct MoonlightCaptureSettings
{
    std::string hostAddress;
    int appId = 0; // 0 = resume current app or choose the first advertised app
    int streamWidth = 2560;
    int streamHeight = 1440;
    int streamFps = 200;
    int bitrateKbps = 92000;
    bool forceResume = false;
    bool skipDecode = false; // Connection-isolation diagnostic only
    int videoFormat = VIDEO_FORMAT_H264;
};

class MoonlightCapture : public IScreenCapture
{
public:
    MoonlightCapture(
        MoonlightCaptureSettings settings,
        int cropWidth,
        int cropHeight);
    ~MoonlightCapture() override;

    cv::Mat GetNextFrameCpu() override;

    bool isInitialized() const;
    bool isConnected() const;
    std::string status() const;
    std::string lastError() const;
    std::uint64_t decodedFrames() const;
    std::uint64_t droppedFrames() const;

    // The owner must be passed to TrtDetector::processFrameGpu() and retained
    // until inference completes. Returns false when no newer decoded frame exists.
    bool GetNextFrameGpu(MoonlightGpuFrame& outFrame);

    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

#endif // MOONLIGHT_CAPTURE_H
