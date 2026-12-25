// sunone_hook.dll — in-process frame tap for capture_method = hook.
//
// Injected into the target process (moonlight-qt.exe) by HookCapture
// (capture/hook_capture.cpp). Patches the IDXGISwapChain vtable slots for
// Present/Present1, copies each presented frame into a keyed-mutex shared
// D3D11 texture, and signals a named event. The aimbot opens the shared
// texture and reads the newest frame. No code pages are modified (vtable
// slot patch only), no CRT dependencies beyond the static runtime, no
// exports — LoadLibraryW of this DLL does all the work from DllMain.
//
// See pex/features/hook_capture.md for the full design.

// Debug bisect for hook_dll_test_host: 0 = log-only DllMain, 1 = stop before
// the vtable patch, 2 = full functionality. Must be defined before first use
// below. Set to 2 for production builds.
#ifndef SUNONE_HOOK_BISECT_STAGE
#define SUNONE_HOOK_BISECT_STAGE 2
#endif

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#include <Windows.h>

#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>

#include <cstdint>
#include <cstring>
#include <cstdio>

#include "hook_tap_shared.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

namespace
{

struct SwapchainState
{
    IDXGISwapChain* swapchain = nullptr;   // key (refcounted)
    ID3D11Device* device = nullptr;        // target process device (refcounted)
    ID3D11DeviceContext* context = nullptr;
    ID3D11Texture2D* sharedTexture = nullptr;
    HANDLE sharedHandle = nullptr;
    UINT width = 0;
    UINT height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    bool windowClassLogged = false;
};

constexpr int kMaxSwapchains = 4;

struct TapState
{
    CRITICAL_SECTION lock;
    bool lockReady = false;
    bool initialized = false;

    // Vtable patch.
    void** swapchainVtable = nullptr;      // vtable of d3d11.dll's swapchain class
    void* originalPresent = nullptr;       // slot 8
    void* originalPresent1 = nullptr;      // slot 20 (0 if interface lacks it)
    DWORD originalProtect = 0;

    // Frame channel.
    HANDLE tapMapping = nullptr;            // named file mapping
    sunone_hook::TapHandshake* handshake = nullptr; // mapped view
    HANDLE frameEvent = nullptr;

    SwapchainState swapchains[kMaxSwapchains];
    uint64_t frameCounter = 0;
    uint64_t skippedAcquires = 0;
};

TapState g_state;

void TapLogF(const char* message, unsigned long err)
{
    OutputDebugStringA("[sunone_hook] ");
    OutputDebugStringA(message);
    if (err)
    {
        char buf[32];
        _snprintf(buf, sizeof(buf), " (gle=%lu)", err);
        OutputDebugStringA(buf);
    }
    OutputDebugStringA("\n");

    // Debug file: written only from kernel32 calls so it is safe in DllMain.
    if (wchar_t tempDir[MAX_PATH]; GetTempPathW(MAX_PATH, tempDir) > 0)
    {
        const wchar_t* suffix = L"sunone_hook_debug.log";
        wchar_t path[MAX_PATH];
        if (swprintf(path, MAX_PATH, L"%s%s", tempDir, suffix) > 0)
        {
            if (HANDLE log = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr); log != INVALID_HANDLE_VALUE)
            {
                char line[256];
                const int len = _snprintf(line, sizeof(line),
                    "[%lu] %s (gle=%lu)\r\n", GetCurrentProcessId(), message, err);
                if (len > 0)
                {
                    DWORD written = 0;
                    WriteFile(log, line, static_cast<DWORD>(len), &written, nullptr);
                }
                CloseHandle(log);
            }
        }
    }
}

void TapLog(const char* message)
{
    TapLogF(message, GetLastError());
}

// Publish the shared-texture parameters so the receiver can (re)open it. The
// receiver re-opens whenever the handle or dimensions change; publishing the
// handle last keeps the (handle, dims) pair self-consistent.
void PublishSharedTexture(const SwapchainState& state)
{
    sunone_hook::TapHandshake* hs = g_state.handshake;
    if (!hs)
        return;

    hs->width = state.width;
    hs->height = state.height;
    hs->dxgiFormat = static_cast<uint32_t>(state.format);
    hs->sharedHandle = reinterpret_cast<uint64_t>(state.sharedHandle);
}

bool CreateSharedTexture(SwapchainState& state)
{
    if (state.sharedTexture)
    {
        state.sharedTexture->Release();
        state.sharedTexture = nullptr;
    }
    state.sharedHandle = nullptr;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = state.width;
    desc.Height = state.height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = state.format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

    ID3D11Texture2D* texture = nullptr;
    if (FAILED(state.device->CreateTexture2D(&desc, nullptr, &texture)) || !texture)
        return false;

    HANDLE handle = nullptr;
    HRESULT hr = E_FAIL;
    if (IDXGIResource* resource = nullptr; SUCCEEDED(texture->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&resource))))
    {
        hr = resource->GetSharedHandle(&handle);
        resource->Release();
    }

    if (FAILED(hr) || !handle)
    {
        texture->Release();
        return false;
    }

    state.sharedTexture = texture;
    state.sharedHandle = handle;
    return true;
}

SwapchainState* FindOrCreateSwapchainState(IDXGISwapChain* swapchain)
{
    for (int i = 0; i < kMaxSwapchains; ++i)
    {
        if (g_state.swapchains[i].swapchain == swapchain)
            return &g_state.swapchains[i];
    }

    for (int i = 0; i < kMaxSwapchains; ++i)
    {
        if (g_state.swapchains[i].swapchain != nullptr)
            continue;

        ID3D11Device* device = nullptr;
        if (FAILED(swapchain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device))) || !device)
            return nullptr;

        ID3D11DeviceContext* context = nullptr;
        device->GetImmediateContext(&context);

        SwapchainState& state = g_state.swapchains[i];
        state.swapchain = swapchain;
        swapchain->AddRef();
        state.device = device;
        state.context = context;

        if (sunone_hook::TapHandshake* hs = g_state.handshake)
        {
            uint32_t active = 0;
            for (int j = 0; j < kMaxSwapchains; ++j)
                if (g_state.swapchains[j].swapchain)
                    ++active;
            hs->activeSwapchains = active;
        }
        return &state;
    }

    return nullptr; // more presenters than slots; ignore the rest
}

void SetWindowInfo(SwapchainState& state, IDXGISwapChain* swapchain)
{
    if (state.windowClassLogged || !g_state.handshake)
        return;

    if (DXGI_SWAP_CHAIN_DESC desc{}; SUCCEEDED(swapchain->GetDesc(&desc)) && desc.OutputWindow)
    {
        char cls[sunone_hook::kMaxWindowClassLen];
        const int len = GetClassNameA(desc.OutputWindow, cls, sunone_hook::kMaxWindowClassLen);
        if (len > 0)
        {
            std::memcpy(const_cast<char*>(g_state.handshake->windowClass), cls, len);
            const_cast<char*>(g_state.handshake->windowClass)[len] = '\0';
        }
        g_state.handshake->hwndValue = static_cast<uint32_t>(
            reinterpret_cast<uintptr_t>(desc.OutputWindow) & 0xFFFFFFFFull);
    }
    state.windowClassLogged = true;
}

// Pre-Present step shared by both hooks: copy this frame into the shared
// texture and signal the receiver. Never blocks the render loop longer than
// the keyed-mutex timeout; on contention the frame is dropped (the receiver
// keeps the previous one — newest-wins semantics preserved).
void TapFrame(IDXGISwapChain* swapchain)
{
    if (!g_state.initialized || !swapchain)
        return;

    EnterCriticalSection(&g_state.lock);

    SwapchainState* state = FindOrCreateSwapchainState(swapchain);
    if (!state)
    {
        LeaveCriticalSection(&g_state.lock);
        return;
    }

    ID3D11Texture2D* backbuffer = nullptr;
    if (FAILED(swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuffer))) || !backbuffer)
    {
        LeaveCriticalSection(&g_state.lock);
        return;
    }

    bool ok = true;
    D3D11_TEXTURE2D_DESC desc{};
    backbuffer->GetDesc(&desc);
    if (desc.Width != state->width || desc.Height != state->height || desc.Format != state->format)
    {
        state->width = desc.Width;
        state->height = desc.Height;
        state->format = desc.Format;
        ok = CreateSharedTexture(*state);
        if (ok)
            PublishSharedTexture(*state);
        else
            TapLog("CreateSharedTexture failed");
    }

    if (ok && state->sharedTexture && state->context)
    {
        IDXGIKeyedMutex* mutex = nullptr;
        if (SUCCEEDED(state->sharedTexture->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&mutex))) && mutex)
        {
            if (SUCCEEDED(mutex->AcquireSync(0, 2)))
            {
                state->context->CopyResource(state->sharedTexture, backbuffer);
                mutex->ReleaseSync(1);
                ++g_state.frameCounter;
                SetWindowInfo(*state, swapchain);
                if (g_state.handshake)
                    g_state.handshake->frameCounter = g_state.frameCounter;
                if (g_state.frameEvent)
                    SetEvent(g_state.frameEvent);
            }
            else
            {
                ++g_state.skippedAcquires;
                if (g_state.handshake)
                    g_state.handshake->skippedAcquires = g_state.skippedAcquires;
            }
            mutex->Release();
        }
    }

    backbuffer->Release();
    LeaveCriticalSection(&g_state.lock);
}

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);

HRESULT STDMETHODCALLTYPE HookedPresent(IDXGISwapChain* swapchain, UINT syncInterval, UINT flags)
{
    TapFrame(swapchain);
    PresentFn original = reinterpret_cast<PresentFn>(g_state.originalPresent);
    return original ? original(swapchain, syncInterval, flags) : S_OK;
}

HRESULT STDMETHODCALLTYPE HookedPresent1(IDXGISwapChain1* swapchain, UINT syncInterval, UINT flags, const DXGI_PRESENT_PARAMETERS* params)
{
    TapFrame(swapchain);
    Present1Fn original = reinterpret_cast<Present1Fn>(g_state.originalPresent1);
    return original ? original(swapchain, syncInterval, flags, params) : S_OK;
}

// Build a dummy device + swapchain in this process to obtain the shared
// vtable of d3d11.dll's swapchain implementation, then patch the
// Present/Present1 slots. The vtable is per-class in the shared d3d11.dll,
// so every swapchain in the process — existing or created later — goes
// through the patched slots.
// NOTE: the legacy D3D11CreateDeviceAndSwapChain fails with E_INVALIDARG on
// this machine (Win11 26100, verified via hook_dll_test_host); the modern
// split path (D3D11CreateDevice + CreateSwapChainForHwnd) works.
bool InstallVtablePatch()
{
    const wchar_t* className = L"sunone_hook_dummy_cls";
    HINSTANCE instance = reinterpret_cast<HINSTANCE>(GetModuleHandleW(nullptr));
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = instance;
    wc.lpszClassName = className;
    RegisterClassW(&wc);

    HWND window = CreateWindowExW(0, className, L"sunone_hook_dummy", WS_OVERLAPPED,
        0, 0, 64, 64, nullptr, nullptr, instance, nullptr);
    if (!window)
    {
        TapLog("dummy window creation failed");
        return false;
    }

    ID3D11Device* device = nullptr;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr);
    if (FAILED(hr) || !device)
    {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
            nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr);
    }
    if (FAILED(hr) || !device)
    {
        char msg[96];
        _snprintf(msg, sizeof(msg), "dummy device failed hr=0x%08lX", static_cast<unsigned long>(hr));
        TapLog(msg);
        DestroyWindow(window);
        return false;
    }

    IDXGIFactory2* factory = nullptr;
    hr = CreateDXGIFactory1(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
    if (FAILED(hr) || !factory)
    {
        char msg[96];
        _snprintf(msg, sizeof(msg), "CreateDXGIFactory1 failed hr=0x%08lX", static_cast<unsigned long>(hr));
        TapLog(msg);
        device->Release();
        DestroyWindow(window);
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = 64;
    scDesc.Height = 64;
    scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsDesc{};
    fsDesc.Windowed = TRUE;

    IDXGISwapChain1* swapchain = nullptr;
    hr = factory->CreateSwapChainForHwnd(device, window, &scDesc, &fsDesc, nullptr, &swapchain);
    factory->Release();

    if (FAILED(hr) || !swapchain)
    {
        // DXGI_STATUS_OCCLUDED is a success code for hidden windows.
        char msg[96];
        _snprintf(msg, sizeof(msg), "dummy swapchain failed hr=0x%08lX", static_cast<unsigned long>(hr));
        TapLog(msg);
        device->Release();
        DestroyWindow(window);
        return false;
    }

    void** vtable = *reinterpret_cast<void***>(swapchain);
    void* slotPresent = vtable[8];   // IDXGISwapChain::Present
    void* slotPresent1 = vtable[20]; // IDXGISwapChain1::Present1 (0 on pre-dxgi1.2)

    bool patched = false;
    if (slotPresent)
    {
        DWORD protect = 0;
        if (VirtualProtect(&vtable[8], 2 * sizeof(void*), PAGE_READWRITE, &protect))
        {
            g_state.swapchainVtable = vtable;
            g_state.originalProtect = protect;
            g_state.originalPresent = slotPresent;
            g_state.originalPresent1 = slotPresent1;
            vtable[8] = reinterpret_cast<void*>(&HookedPresent);
            if (slotPresent1)
                vtable[20] = reinterpret_cast<void*>(&HookedPresent1);
            DWORD restore = 0;
            VirtualProtect(&vtable[8], 2 * sizeof(void*), protect, &restore);
            patched = true;
        }
        else
        {
            TapLog("VirtualProtect(vtable) failed");
        }
    }

    swapchain->Release();
    device->Release();
    DestroyWindow(window);

    if (!patched)
        TapLog("vtable patch failed");
    else
        TapLog("vtable patched (live)");
    return patched;
}

DWORD WINAPI Initialize(LPVOID)
{
    TapLogF("init: thread start", 0);
    InitializeCriticalSection(&g_state.lock);
    g_state.lockReady = true;

    g_state.tapMapping = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        0, sizeof(sunone_hook::TapHandshake),
        sunone_hook::kTapMappingName);
    if (!g_state.tapMapping)
    {
        TapLog("init: CreateFileMapping failed");
        return 0;
    }
    TapLog("init: mapping created");
    g_state.handshake = reinterpret_cast<sunone_hook::TapHandshake*>(
        MapViewOfFile(g_state.tapMapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(sunone_hook::TapHandshake)));
    if (!g_state.handshake)
    {
        TapLog("MapViewOfFile failed");
        return 0;
    }
    std::memset(const_cast<char*>(g_state.handshake->windowClass), 0, sunone_hook::kMaxWindowClassLen);
    g_state.handshake->magic = 0;
    g_state.handshake->version = sunone_hook::kTapVersion;
    g_state.handshake->processId = static_cast<uint32_t>(GetCurrentProcessId());
    g_state.handshake->sharedHandle = 0;
    g_state.handshake->width = 0;
    g_state.handshake->height = 0;
    g_state.handshake->dxgiFormat = 0;
    g_state.handshake->frameCounter = 0;
    g_state.handshake->skippedAcquires = 0;
    g_state.handshake->activeSwapchains = 0;
    g_state.handshake->hwndValue = 0;

    g_state.frameEvent = CreateEventW(nullptr, FALSE, FALSE, sunone_hook::kTapEventName);
    if (!g_state.frameEvent)
    {
        TapLog("CreateEvent failed");
        return 0;
    }

#if SUNONE_HOOK_BISECT_STAGE < 2
    TapLog("init: bisect stage 1 -- stopping before vtable patch");
    return 0;
#endif

    if (!InstallVtablePatch())
        return 0;

    g_state.initialized = true;
    g_state.handshake->magic = sunone_hook::kTapMagic; // DLL goes live
    TapLog("init: initialized (live)");
    return 0;
}

void Uninitialize()
{
    if (g_state.lockReady)
    {
        EnterCriticalSection(&g_state.lock);

        // Restore the vtable so a stale present after our cleanup cannot
        // reach unloaded code.
        if (g_state.swapchainVtable && g_state.originalPresent)
        {
            DWORD protect = 0;
            if (VirtualProtect(&g_state.swapchainVtable[8], 2 * sizeof(void*), PAGE_READWRITE, &protect))
            {
                g_state.swapchainVtable[8] = g_state.originalPresent;
                if (g_state.originalPresent1)
                    g_state.swapchainVtable[20] = g_state.originalPresent1;
                DWORD restore = 0;
                VirtualProtect(&g_state.swapchainVtable[8], 2 * sizeof(void*), g_state.originalProtect, &restore);
            }
        }
        g_state.swapchainVtable = nullptr;

        for (int i = 0; i < kMaxSwapchains; ++i)
        {
            SwapchainState& state = g_state.swapchains[i];
            if (state.sharedTexture)
            {
                state.sharedTexture->Release();
                state.sharedTexture = nullptr;
            }
            if (state.context)
            {
                state.context->Release();
                state.context = nullptr;
            }
            if (state.device)
            {
                state.device->Release();
                state.device = nullptr;
            }
            if (state.swapchain)
            {
                state.swapchain->Release();
                state.swapchain = nullptr;
            }
        }

        if (g_state.handshake)
            g_state.handshake->magic = 0;
        g_state.initialized = false;

        LeaveCriticalSection(&g_state.lock);
    }
}

} // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(module);
        TapLogF("DllMain: attach", 0);

#if SUNONE_HOOK_BISECT_STAGE == 0
        return TRUE;
#else
        // Per-process double-injection guard. The loader already deduplicates
        // LoadLibrary of the same path; this covers a second DLL copy and
        // (more importantly) tells us whether another instance already hooked.
        wchar_t onceName[96];
        swprintf(onceName, 96, L"%s%lu",
            sunone_hook::kTapOnceMutexPrefix, static_cast<unsigned long>(GetCurrentProcessId()));

        HANDLE probe = OpenMutexW(SYNCHRONIZE, FALSE, onceName);
        if (probe)
        {
            CloseHandle(probe);
            TapLog("DllMain: already hooked, bailing");
            return TRUE;
        }

        HANDLE once = CreateMutexW(nullptr, TRUE, onceName);
        if (!once || GetLastError() == ERROR_ALREADY_EXISTS)
        {
            TapLog("DllMain: once-mutex says already exists");
            if (once)
                CloseHandle(once);
            return TRUE;
        }
        TapLog("DllMain: once-mutex created");
        // 'once' is intentionally leaked: it must live as long as the process.

        if (HANDLE thread = CreateThread(nullptr, 0, &Initialize, nullptr, 0, nullptr))
        {
            TapLog("DllMain: init thread created");
            CloseHandle(thread);
            return TRUE;
        }

        TapLog("DllMain: CreateThread failed");
        ReleaseMutex(once);
        CloseHandle(once);
        return FALSE;
#endif
    }
    if (reason == DLL_PROCESS_DETACH)
        Uninitialize();
    return TRUE;
}
