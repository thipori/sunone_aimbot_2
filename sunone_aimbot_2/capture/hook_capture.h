#ifndef HOOK_CAPTURE_H
#define HOOK_CAPTURE_H

// capture_method = hook — receiver side of sunone_hook.dll.
//
// Injects sunone_hook.dll into the configured target process (default
// Moonlight.exe), then reads the newest presented frame from the
// keyed-mutex shared texture the DLL maintains. Same GetNextFrameCpu()
// contract and center-crop geometry as winrt_capture.
// See pex/features/hook_capture.md.

#include <opencv2/opencv.hpp>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <string>
#include <cstdint>
#include <chrono>

#include "capture.h"
#include "hook_tap_shared.h"

class HookCapture : public IScreenCapture
{
public:
    struct Options
    {
        std::string processName;   // e.g. "Moonlight.exe"
        bool verbose = false;
    };

    HookCapture(int desiredWidth, int desiredHeight, const Options& options);
    ~HookCapture();

    cv::Mat GetNextFrameCpu() override;

    bool isInitialized() const { return device_ != nullptr; }

private:
    // --- injector side -------------------------------------------------
    // Returns the PID of the first process whose image name matches
    // processName (case-insensitive, ".exe" optional). 0 = not found.
    DWORD findTargetProcess() const;
    bool injectDllInto(DWORD pid);

    // Make sure we are attached to a live DLL in the target. Throttled to
    // one attempt every kAttachRetryMs.
    void ensureAttached();

    // Drop all target-side references (target died / not yet running).
    void detachFromTarget();

    // --- receiver side --------------------------------------------------
    // (Re)open the shared texture if the handshake published a new handle.
    bool refreshSharedTexture();

    cv::Mat readFrame();

    int desiredRegionWidth = 0;
    int desiredRegionHeight = 0;
    int regionWidth = 0;
    int regionHeight = 0;
    int regionX = 0;
    int regionY = 0;
    int sourceWidth = 0;
    int sourceHeight = 0;
    bool verbose_ = false;
    std::string processName_;
    std::wstring dllPath_;

    // Our own D3D11 objects (receiver process).
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;

    // Target-side channel.
    HANDLE frameEvent_ = nullptr;              // opened by name
    HANDLE tapMapping_ = nullptr;               // opened by name
    const sunone_hook::TapHandshake* handshake_ = nullptr; // mapped view (read-only)

    // Current shared texture opened from the target's handle.
    ID3D11Texture2D* sharedTexture_ = nullptr;
    uint64_t sharedHandle_ = 0;
    uint32_t sharedWidth_ = 0;
    uint32_t sharedHeight_ = 0;
    uint32_t sharedFormat_ = 0;

    ID3D11Texture2D* stagingTexture_ = nullptr; // region-sized CPU readback target
    DXGI_FORMAT stagingFormat_ = DXGI_FORMAT_UNKNOWN;
    uint32_t stagingWidth_ = 0;
    uint32_t stagingHeight_ = 0;

    // Attach bookkeeping.
    DWORD targetPid_ = 0;
    HANDLE targetProcess_ = nullptr;           // for liveness checks
    uint64_t lastSharedHandle_ = 0;
    std::chrono::steady_clock::time_point lastAttachAttempt_{};
    int failedAttachAttempts_ = 0;               // handshake never went live -> re-inject
    bool warnedFormat_ = false;
};

#endif // HOOK_CAPTURE_H
