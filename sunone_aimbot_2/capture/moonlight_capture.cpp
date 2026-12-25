#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <Windows.h>

#include <openssl/rand.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <thread>
#include <utility>

#include "moonlight_capture.h"
#include "moonlight_host_client.h"

struct MoonlightCapture::Impl
{
    MoonlightCapture* owner;
    MoonlightCaptureSettings settings;
    int cropWidth;
    int cropHeight;

    MoonlightGpuDecoder decoder;
    std::thread worker;
    std::thread decoderWorker;
    std::atomic<bool> initialized{ false };
    std::atomic<bool> connected{ false };
    std::atomic<bool> stopRequested{ false };
    std::atomic<bool> decoderStopRequested{ false };
    std::atomic<bool> connectionTerminated{ false };
    std::atomic<bool> startSucceeded{ false };

    mutable std::mutex stateMutex;
    std::string state = "Idle";
    std::string error;

    STREAM_CONFIGURATION streamConfig{};

    static std::atomic<Impl*> active;

    Impl(MoonlightCapture* capture, MoonlightCaptureSettings captureSettings, int width, int height)
        : owner(capture), settings(std::move(captureSettings)), cropWidth(width), cropHeight(height)
    {
    }

    void setState(const std::string& text)
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        state = text;
    }

    void setError(const std::string& text)
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        error = text;
        state = "Error";
        std::cerr << "[MoonlightCapture] " << text << std::endl;
    }

    std::string getState() const
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        return state;
    }

    std::string getError() const
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        return error;
    }

    static int drSetup(int videoFormat, int width, int height, int redrawRate, void* context, int)
    {
        auto* self = static_cast<Impl*>(context);
        if (!self)
            return -1;
        self->setState(
            "Negotiated " + std::to_string(width) + "x" + std::to_string(height) +
            " @ " + std::to_string(redrawRate) + " FPS (format " + std::to_string(videoFormat) + ")");
        if (self->settings.skipDecode)
        {
            self->owner->SetSourceDimensions(width, height);
            return 0;
        }
        if (!self->decoder.initialize(
            videoFormat, width, height, redrawRate, self->cropWidth, self->cropHeight))
        {
            self->setError("Decoder initialization failed: " + self->decoder.lastError());
            return -1;
        }
        self->owner->SetSourceDimensions(width, height);
        return 0;
    }

    static void drStart()
    {
        if (Impl* self = active.load())
            self->startDecoderThread();
    }

    static void drStop()
    {
        if (Impl* self = active.load())
            self->stopDecoderThread();
    }

    static void drCleanup()
    {
        if (Impl* self = active.load())
            self->decoder.shutdown();
    }

    static void clStageStarting(int stage)
    {
        if (Impl* self = active.load())
            self->setState(std::string("Starting: ") + LiGetStageName(stage));
    }

    static void clStageFailed(int stage, int errorCode)
    {
        if (Impl* self = active.load())
            self->setError(
                std::string("Connection stage failed: ") + LiGetStageName(stage) +
                " (" + std::to_string(errorCode) + ")");
    }

    static void clConnectionStarted()
    {
        if (Impl* self = active.load())
        {
            self->connected.store(true);
            self->setState("Streaming");
        }
    }

    static void clConnectionTerminated(int errorCode)
    {
        if (Impl* self = active.load())
        {
            self->connected.store(false);
            self->connectionTerminated.store(true);
            self->setError("Connection terminated (" + std::to_string(errorCode) + ")");
        }
    }

    void startDecoderThread()
    {
        if (decoderWorker.joinable())
            return;
        decoderStopRequested.store(false);
        decoderWorker = std::thread([this] { decoderLoop(); });
    }

    void stopDecoderThread()
    {
        decoderStopRequested.store(true);
        LiWakeWaitForVideoFrame();
        if (decoderWorker.joinable())
            decoderWorker.join();
    }

    void decoderLoop()
    {
        while (!decoderStopRequested.load())
        {
            VIDEO_FRAME_HANDLE handle = nullptr;
            PDECODE_UNIT du = nullptr;
            if (!LiWaitForNextVideoFrame(&handle, &du))
                continue;
            const int result = decoder.submitDecodeUnit(du);
            LiCompleteVideoFrame(handle, result);
        }
    }

    void run()
    {
        try
        {
            if (settings.hostAddress.empty())
                throw std::runtime_error("No Moonlight host address configured");

            setState("Contacting " + settings.hostAddress);
            MoonlightHostClient client(settings.hostAddress);
            MoonlightServerInfo info = client.getServerInfo();
            if (!info.paired)
                throw std::runtime_error("Host is not paired with this client identity");

            int appId = settings.appId;
            if (appId == 0 && info.currentGameId != 0)
                appId = info.currentGameId;
            if (appId == 0)
            {
                setState("Fetching app list");
                const auto apps = client.getAppList();
                if (apps.empty())
                    throw std::runtime_error("Host returned no applications");
                appId = apps.front().id;
            }
            if (info.currentGameId != 0 && appId != info.currentGameId)
                throw std::runtime_error(
                    "A different app is already running on the host; refusing to replace it");

            LiInitializeStreamConfiguration(&streamConfig);
            streamConfig.width = settings.streamWidth;
            streamConfig.height = settings.streamHeight;
            streamConfig.fps = settings.streamFps;
            streamConfig.bitrate = settings.bitrateKbps;
            streamConfig.packetSize = 1392;
            streamConfig.streamingRemotely = STREAM_CFG_LOCAL;
            streamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
            streamConfig.supportedVideoFormats = settings.videoFormat;
            streamConfig.colorSpace = COLORSPACE_REC_709;
            streamConfig.colorRange = COLOR_RANGE_LIMITED;
            streamConfig.encryptionFlags = ENCFLG_ALL;
            if (RAND_bytes(reinterpret_cast<unsigned char*>(streamConfig.remoteInputAesKey),
                           sizeof(streamConfig.remoteInputAesKey)) != 1 ||
                RAND_bytes(reinterpret_cast<unsigned char*>(streamConfig.remoteInputAesIv), 4) != 1)
                throw std::runtime_error("Failed to generate remote-input encryption keys");

            setState("Launching app " + std::to_string(appId));
            std::string rtspUrl = client.startApp(
                appId, settings.forceResume ? appId : info.currentGameId, &streamConfig);

            SERVER_INFORMATION hostInfo;
            LiInitializeServerInformation(&hostInfo);
            hostInfo.address = client.address().c_str();
            hostInfo.serverInfoAppVersion = info.appVersion.c_str();
            hostInfo.serverCodecModeSupport = info.serverCodecModeSupport;
            if (!info.gfeVersion.empty())
                hostInfo.serverInfoGfeVersion = info.gfeVersion.c_str();
            if (!rtspUrl.empty())
                hostInfo.rtspSessionUrl = rtspUrl.c_str();

            CONNECTION_LISTENER_CALLBACKS connectionCallbacks;
            LiInitializeConnectionCallbacks(&connectionCallbacks);
            connectionCallbacks.stageStarting = clStageStarting;
            connectionCallbacks.stageFailed = clStageFailed;
            connectionCallbacks.connectionStarted = clConnectionStarted;
            connectionCallbacks.connectionTerminated = clConnectionTerminated;

            DECODER_RENDERER_CALLBACKS videoCallbacks;
            LiInitializeVideoCallbacks(&videoCallbacks);
            videoCallbacks.setup = drSetup;
            videoCallbacks.start = drStart;
            videoCallbacks.stop = drStop;
            videoCallbacks.cleanup = drCleanup;
            videoCallbacks.capabilities = CAPABILITY_PULL_RENDERER;

            AUDIO_RENDERER_CALLBACKS audioCallbacks;
            LiInitializeAudioCallbacks(&audioCallbacks);

            active.store(this);
            setState("Starting connection");
            const int result = LiStartConnection(
                &hostInfo, &streamConfig, &connectionCallbacks, &videoCallbacks,
                &audioCallbacks, this, 0, nullptr, 0);
            if (result != 0)
            {
                setError("LiStartConnection failed (" + std::to_string(result) + ")");
                active.store(nullptr);
                return;
            }

            startSucceeded.store(true);
            if (!connectionTerminated.load())
            {
                connected.store(true);
                setState("Streaming");
            }
            while (!stopRequested.load() && !connectionTerminated.load())
                std::this_thread::sleep_for(std::chrono::milliseconds(25));

            LiStopConnection();
            stopDecoderThread();
            connected.store(false);
            active.store(nullptr);
            if (getError().empty())
                setState("Disconnected");
        }
        catch (const std::exception& e)
        {
            connected.store(false);
            active.store(nullptr);
            setError(e.what());
        }
    }

    void start()
    {
        initialized.store(true);
        worker = std::thread([this] { run(); });
    }

    void stop()
    {
        stopRequested.store(true);
        decoderStopRequested.store(true);
        LiInterruptConnection();
        LiWakeWaitForVideoFrame();
        if (worker.joinable())
            worker.join();
        stopDecoderThread();
        connected.store(false);
        initialized.store(false);
    }

    ~Impl()
    {
        stop();
    }
};

std::atomic<MoonlightCapture::Impl*> MoonlightCapture::Impl::active = nullptr;

MoonlightCapture::MoonlightCapture(
    MoonlightCaptureSettings settings, int cropWidth, int cropHeight)
    : impl_(std::make_unique<Impl>(this, std::move(settings), cropWidth, cropHeight))
{
    impl_->start();
}

MoonlightCapture::~MoonlightCapture()
{
    stop();
}

cv::Mat MoonlightCapture::GetNextFrameCpu()
{
    MoonlightGpuFrame frame;
    if (!impl_->decoder.tryTakeFrame(frame))
        return cv::Mat();
    cv::Mat cpu;
    frame.bgra.download(cpu);
    return cpu;
}

bool MoonlightCapture::isInitialized() const
{
    return impl_->initialized.load();
}

bool MoonlightCapture::isConnected() const
{
    return impl_->connected.load();
}

std::string MoonlightCapture::status() const
{
    return impl_->getState();
}

std::string MoonlightCapture::lastError() const
{
    return impl_->getError();
}

std::uint64_t MoonlightCapture::decodedFrames() const
{
    return impl_->decoder.decodedFrames();
}

std::uint64_t MoonlightCapture::droppedFrames() const
{
    return impl_->decoder.droppedFrames();
}

bool MoonlightCapture::GetNextFrameGpu(MoonlightGpuFrame& outFrame)
{
    return impl_->decoder.tryTakeFrame(outFrame);
}

void MoonlightCapture::stop()
{
    if (impl_)
        impl_->stop();
}
