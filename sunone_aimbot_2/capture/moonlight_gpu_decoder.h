#ifndef MOONLIGHT_GPU_DECODER_H
#define MOONLIGHT_GPU_DECODER_H

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include <opencv2/core/cuda.hpp>
#include "Limelight.h"

// A decoded, center-cropped BGRA frame. The owner token keeps the underlying
// D3D11/CUDA resources alive until the detector releases its shallow GpuMat.
struct MoonlightGpuFrame
{
    MoonlightGpuFrame() {}

    cv::cuda::GpuMat bgra;
    std::shared_ptr<void> owner;
    std::uint64_t sequence = 0;
    int sourceWidth = 0;
    int sourceHeight = 0;
};

class MoonlightGpuDecoder
{
public:
    MoonlightGpuDecoder();
    ~MoonlightGpuDecoder();

    MoonlightGpuDecoder(const MoonlightGpuDecoder&) = delete;
    MoonlightGpuDecoder& operator=(const MoonlightGpuDecoder&) = delete;

    bool initialize(
        int videoFormat,
        int sourceWidth,
        int sourceHeight,
        int frameRate,
        int cropWidth,
        int cropHeight);

    // Synchronous with respect to the caller's decoder thread. Returns DR_OK,
    // DR_NEED_IDR, or DR_ERROR. Compressed DU memory is consumed before return.
    int submitDecodeUnit(PDECODE_UNIT du);

    // Takes the newest unpublished frame. Older unpublished frames are replaced
    // by newer decoded frames rather than allowed to form a latency queue.
    bool tryTakeFrame(
        MoonlightGpuFrame& outFrame,
        std::chrono::milliseconds timeout = std::chrono::milliseconds(2));

    void shutdown();
    bool isInitialized() const;
    std::string lastError() const;

    std::uint64_t decodedFrames() const;
    std::uint64_t droppedFrames() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

#endif // MOONLIGHT_GPU_DECODER_H
