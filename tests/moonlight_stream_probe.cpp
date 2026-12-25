#include <chrono>
#include <iostream>
#include <string>
#include <thread>

#include <opencv2/opencv.hpp>
#include "capture/moonlight_capture.h"

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        std::cout << "Usage: moonlight_stream_probe <host> [appId] [seconds] [fps] [resume|nodecode|hevc]\n";
        return 1;
    }

    MoonlightCaptureSettings settings;
    settings.hostAddress = argv[1];
    if (argc >= 3)
        settings.appId = std::atoi(argv[2]);
    const int seconds = argc >= 4 ? std::max(1, std::atoi(argv[3])) : 10;
    if (argc >= 5)
        settings.streamFps = std::max(1, std::atoi(argv[4]));
    if (argc >= 6)
    {
        settings.forceResume = std::string(argv[5]) == "resume";
        settings.skipDecode = std::string(argv[5]) == "nodecode";
        if (std::string(argv[5]) == "hevc")
            settings.videoFormat = VIDEO_FORMAT_H265;
    }

    MoonlightCapture capture(settings, 320, 320);
    if (settings.skipDecode)
    {
        std::this_thread::sleep_for(std::chrono::seconds(seconds));
        std::cout << "Connection-isolation status: " << capture.status() << std::endl;
        const bool failed = capture.status() == "Error";
        capture.stop();
        return failed ? 4 : 0;
    }
    const auto start = std::chrono::steady_clock::now();
    std::string lastStatus;
    bool verifiedFrame = false;
    std::uint64_t received = 0;

    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(seconds + 30))
    {
        const std::string status = capture.status();
        if (status != lastStatus)
        {
            std::cout << "[status] " << status;
            if (!capture.lastError().empty())
                std::cout << " | " << capture.lastError();
            std::cout << std::endl;
            lastStatus = status;
        }

        MoonlightGpuFrame frame;
        if (capture.GetNextFrameGpu(frame))
        {
            ++received;
            if (!verifiedFrame)
            {
                cv::Mat cpu;
                frame.bgra.download(cpu);
                const cv::Scalar mean = cv::mean(cpu);
                std::cout << "First frame: " << frame.bgra.cols << "x" << frame.bgra.rows
                    << " source=" << frame.sourceWidth << "x" << frame.sourceHeight
                    << " mean=" << mean << std::endl;
                if (cpu.empty() || frame.sourceWidth <= 0 || frame.sourceHeight <= 0)
                {
                    std::cerr << "Invalid decoded frame" << std::endl;
                    return 2;
                }
                verifiedFrame = true;
            }
        }

        if (std::chrono::steady_clock::now() - start > std::chrono::seconds(seconds) && verifiedFrame)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    capture.stop();
    std::cout << "Received " << received << " frames; decoded=" << capture.decodedFrames()
        << " dropped=" << capture.droppedFrames() << std::endl;
    if (!verifiedFrame)
    {
        std::cerr << "No valid Moonlight frames received" << std::endl;
        return 3;
    }
    std::cout << "PASS: live Sunshine second stream -> NVIDIA CUDA frame" << std::endl;
    return 0;
}
