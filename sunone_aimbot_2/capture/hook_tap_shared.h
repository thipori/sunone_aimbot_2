#ifndef HOOK_TAP_SHARED_H
#define HOOK_TAP_SHARED_H

// Shared contract between sunone_hook.dll (injected into the target process)
// and HookCapture (ai.exe). Plain C header: no CRT/OpenCV/project includes.
//
// Frame channel: the DLL copies each presented swapchain frame into a D3D11
// keyed-mutex shared texture and signals a named auto-reset event. The
// receiver waits on the event, acquires the keyed mutex, copies a center-crop
// to its own staging texture and reads it back. Newest frame wins: there is no
// queue, mirroring the winrt drain-and-keep-newest semantics.

#include <stdint.h>

namespace sunone_hook
{
    // Handshake block lives in a named file mapping (wide names: Win32 APIs
    // on both sides take LPCWSTR).
    inline constexpr const wchar_t* kTapMappingName = L"Local\\SunoneHookTap";
    // Auto-reset event, set by the DLL after each completed copy.
    inline constexpr const wchar_t* kTapEventName = L"Local\\SunoneHookTapEvent";
    // Per-process double-injection guard (PID appended by the DLL).
    inline constexpr const wchar_t* kTapOnceMutexPrefix = L"Local\\SunoneHookTapOnce_";

    inline constexpr uint32_t kTapMagic = 0x534E4831u; // 'SNH1'
    inline constexpr uint32_t kTapVersion = 1u;

    inline constexpr uint32_t kMaxWindowClassLen = 64u;

    // Single writer (the DLL), single reader (HookCapture). The receiver is
    // tolerant of torn reads of the scalar fields: only the shared-texture
    // HANDLE plus dimensions matter for correctness and those are published
    // once per (re)creation, not per frame. frameCounter/skipped are advisory
    // telemetry.
    struct TapHandshake
    {
        volatile uint32_t magic;         // kTapMagic when the DLL is live
        volatile uint32_t version;       // kTapVersion
        volatile uint32_t processId;     // target process (written once at DLL load)
        volatile uint32_t padding0;

        // Published whenever the shared texture is (re)created.
        volatile uint64_t sharedHandle;  // HANDLE from GetSharedHandle(); 0 = none yet
        volatile uint32_t width;         // full window frame width
        volatile uint32_t height;        // full window frame height
        volatile uint32_t dxgiFormat;    // DXGI_FORMAT of the backbuffer

        // Telemetry.
        volatile uint64_t frameCounter;   // completed copies
        volatile uint64_t skippedAcquires; // keyed-mutex timeouts / failed copies
        volatile uint32_t activeSwapchains; // swapchains seen in this process
        volatile uint32_t hwndValue;     // output window of the tapped swapchain (low 32 bits)

        volatile char windowClass[kMaxWindowClassLen]; // observability: class of the tapped window
    };

    // Layout: 16 + 8 + 12 (+4 pad) + 16 + 8 + 64 = 128 on x64.
    static_assert(sizeof(TapHandshake) == 128,
                  "TapHandshake layout must stay stable across the process boundary");
}

#endif // HOOK_TAP_SHARED_H
