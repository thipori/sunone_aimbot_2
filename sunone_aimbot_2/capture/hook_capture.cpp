// capture_method = hook — receiver side of sunone_hook.dll.
//
// Finds the target process (default moonlight-qt.exe), injects the DLL,
// opens the shared frame channel, and serves GetNextFrameCpu() from the
// keyed-mutex shared texture. Newest frame wins, same as the winrt drain.
// The DLL is deployed next to ai.exe and loaded into the target with the
// classic CreateRemoteThread + LoadLibraryW injection.
//
// See pex/features/hook_capture.md for the design and rationale.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>

#include <d3d11.h>
#include <dxgi1_2.h>

#include <opencv2/opencv.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>

#include "capture.h"
#include "hook_capture.h"
#include "hook_tap_shared.h"
#include "other_tools.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

namespace
{

constexpr auto kAttachRetry = std::chrono::milliseconds(2000);

bool processNameMatches(std::string imageLower, const std::string& targetLower)
{
    imageLower = OtherTools::TrimAscii(imageLower);
    std::string target = OtherTools::TrimAscii(targetLower);
    if (target.empty() || imageLower.empty())
        return false;

    if (imageLower == target)
        return true;

    if (imageLower.size() > 4 && imageLower.compare(imageLower.size() - 4, 4, ".exe") == 0)
        imageLower.resize(imageLower.size() - 4);
    if (target.size() > 4 && target.compare(target.size() - 4, 4, ".exe") == 0)
        target.resize(target.size() - 4);

    return imageLower == target;
}

} // namespace

HookCapture::HookCapture(int desiredWidth, int desiredHeight, const Options& options)
    : desiredRegionWidth(std::max(1, desiredWidth))
    , desiredRegionHeight(std::max(1, desiredHeight))
    , regionWidth(desiredRegionWidth)
    , regionHeight(desiredRegionHeight)
    , verbose_(options.verbose)
    , processName_(options.processName)
{
    D3D_FEATURE_LEVEL featureLevels[] = { D3D_FEATURE_LEVEL_11_0 };
    UINT createDeviceFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    if (FAILED(D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            createDeviceFlags,
            featureLevels,
            ARRAYSIZE(featureLevels),
            D3D11_SDK_VERSION,
            &device,
            nullptr,
            &context)) || !device || !context)
    {
        std::cerr << "[HookCapture] Failed to create D3D11 device." << std::endl;
        return;
    }
    device_ = device;
    context_ = context;

    // sunone_hook.dll lives next to ai.exe.
    wchar_t exePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0)
    {
        std::wstring dir(exePath);
        const size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos)
            dir.resize(slash);
        std::wstring dll = dir + L"\\sunone_hook.dll";
        if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES && verbose_)
        {
            std::cout << "[HookCapture] sunone_hook.dll not found next to ai.exe; "
                "it will be looked up again when the target appears." << std::endl;
        }
        dllPath_ = dll;
    }

    if (verbose_)
        std::cout << "[HookCapture] Target process: " << processName_ << std::endl;
}

HookCapture::~HookCapture()
{
    detachFromTarget();

    if (stagingTexture_)
        stagingTexture_->Release();
    if (context_)
        context_->Release();
    if (device_)
        device_->Release();
}

DWORD HookCapture::findTargetProcess() const
{
    const std::string targetLower = OtherTools::ToLowerAscii(processName_);

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return 0;

    DWORD pid = 0;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry))
    {
        do
        {
            std::wstring wide(entry.szExeFile);
            std::string image;
            image.reserve(wide.size());
            for (wchar_t c : wide)
                image.push_back(static_cast<char>(c < 128 ? c : '?'));
            if (processNameMatches(OtherTools::ToLowerAscii(image), targetLower))
            {
                pid = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return pid;
}

bool HookCapture::injectDllInto(DWORD pid)
{
    if (dllPath_.empty())
        return false;

    HANDLE process = OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
        FALSE, pid);
    if (!process)
    {
        if (verbose_)
            std::cout << "[HookCapture] OpenProcess(" << pid << ") failed: " << GetLastError() << std::endl;
        return false;
    }

    const SIZE_T pathBytes = (dllPath_.size() + 1) * sizeof(wchar_t);
    void* remotePath = VirtualAllocEx(process, nullptr, pathBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remotePath)
    {
        CloseHandle(process);
        if (verbose_)
            std::cout << "[HookCapture] VirtualAllocEx failed: " << GetLastError() << std::endl;
        return false;
    }

    bool ok = false;
    if (WriteProcessMemory(process, remotePath, dllPath_.c_str(), pathBytes, nullptr))
    {
        const auto loadLibraryW = reinterpret_cast<LPTHREAD_START_ROUTINE>(
            reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW")));
        if (loadLibraryW)
        {
            HANDLE thread = CreateRemoteThread(process, nullptr, 0, loadLibraryW, remotePath, 0, nullptr);
            if (thread)
            {
                WaitForSingleObject(thread, 10000);
                CloseHandle(thread);
                ok = true;
            }
        }
    }

    VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
    CloseHandle(process);

    if (!ok && verbose_)
        std::cout << "[HookCapture] CreateRemoteThread injection failed: " << GetLastError() << std::endl;
    return ok;
}

void HookCapture::detachFromTarget()
{
    if (handshake_)
    {
        UnmapViewOfFile(handshake_);
        handshake_ = nullptr;
    }
    if (tapMapping_)
    {
        CloseHandle(tapMapping_);
        tapMapping_ = nullptr;
    }
    if (frameEvent_)
    {
        CloseHandle(frameEvent_);
        frameEvent_ = nullptr;
    }
    if (sharedTexture_)
    {
        sharedTexture_->Release();
        sharedTexture_ = nullptr;
    }
    sharedHandle_ = 0;
    sharedWidth_ = 0;
    sharedHeight_ = 0;
    sharedFormat_ = 0;
    lastSharedHandle_ = 0;
    if (targetProcess_)
    {
        CloseHandle(targetProcess_);
        targetProcess_ = nullptr;
    }
    targetPid_ = 0;
}

void HookCapture::ensureAttached()
{
    const auto now = std::chrono::steady_clock::now();
    if (lastAttachAttempt_ != std::chrono::steady_clock::time_point{} &&
        now - lastAttachAttempt_ < kAttachRetry)
        return;
    lastAttachAttempt_ = now;

    // Liveness check for the currently attached instance.
    if (targetPid_ != 0 && targetProcess_)
    {
        if (WaitForSingleObject(targetProcess_, 0) == WAIT_OBJECT_0)
        {
            if (verbose_)
                std::cout << "[HookCapture] Target process " << targetPid_ << " exited; re-attaching." << std::endl;
            detachFromTarget();
        }
    }

    if (targetPid_ == 0)
    {
        const DWORD pid = findTargetProcess();
        if (pid == 0)
            return; // target not running yet; retry on the next call

        if (frameEvent_ == nullptr)
            frameEvent_ = OpenEventW(EVENT_ALL_ACCESS, FALSE, sunone_hook::kTapEventName);

        if (tapMapping_ == nullptr)
        {
            tapMapping_ = OpenFileMappingW(FILE_MAP_READ, FALSE, sunone_hook::kTapMappingName);
            if (tapMapping_)
                handshake_ = reinterpret_cast<const sunone_hook::TapHandshake*>(
                    MapViewOfFile(tapMapping_, FILE_MAP_READ, 0, 0, sizeof(sunone_hook::TapHandshake)));
        }

        if (handshake_ && handshake_->magic == sunone_hook::kTapMagic &&
            handshake_->processId == pid)
        {
            // A live DLL is already serving this process (aimbot restarted
            // while the target kept running).
            targetProcess_ = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
            if (targetProcess_)
                targetPid_ = pid;
            if (verbose_)
                std::cout << "[HookCapture] Attached to already-hooked target " << pid << "." << std::endl;
            return;
        }

        // No live DLL for this instance: inject.
        if (!injectDllInto(pid))
            return;

        targetProcess_ = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
        if (targetProcess_)
            targetPid_ = pid;
        failedAttachAttempts_ = 0;
        if (verbose_)
            std::cout << "[HookCapture] Injected sunone_hook.dll into " << pid << "." << std::endl;
        return;
    }

    // Attached but the handshake never went live: the DLL may have failed to
    // patch (or died). After a few retries give up on this instance and
    // start over on the next call.
    if (targetPid_ != 0)
    {
        const bool live = handshake_ && handshake_->magic == sunone_hook::kTapMagic;
        if (!live)
        {
            ++failedAttachAttempts_;
            if (failedAttachAttempts_ >= 5)
            {
                if (verbose_)
                    std::cout << "[HookCapture] Handshake never went live; detaching to retry." << std::endl;
                detachFromTarget();
            }
        }
        else
        {
            failedAttachAttempts_ = 0;
        }
    }
}

bool HookCapture::refreshSharedTexture()
{
    if (!handshake_ || handshake_->magic != sunone_hook::kTapMagic)
        return false;

    const uint64_t handle = handshake_->sharedHandle;
    const uint32_t width = handshake_->width;
    const uint32_t height = handshake_->height;
    const uint32_t format = handshake_->dxgiFormat;
    if (handle == 0 || width == 0 || height == 0)
        return false;

    if (sharedTexture_ && handle == sharedHandle_ && width == sharedWidth_ && height == sharedHeight_ && format == sharedFormat_)
        return true; // unchanged

    if (sharedTexture_)
    {
        sharedTexture_->Release();
        sharedTexture_ = nullptr;
    }

    ID3D11Texture2D* opened = nullptr;
    if (FAILED(device_->OpenSharedResource(
            reinterpret_cast<HANDLE>(handle),
            __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&opened))) || !opened)
    {
        if (verbose_)
            std::cout << "[HookCapture] OpenSharedResource failed." << std::endl;
        return false;
    }

    sharedTexture_ = opened;
    sharedHandle_ = handle;
    sharedWidth_ = width;
    sharedHeight_ = height;
    sharedFormat_ = format;

    if (sharedWidth_ != static_cast<uint32_t>(sourceWidth) ||
        sharedHeight_ != static_cast<uint32_t>(sourceHeight))
    {
        sourceWidth = static_cast<int>(sharedWidth_);
        sourceHeight = static_cast<int>(sharedHeight_);
        SetSourceDimensions(sourceWidth, sourceHeight);

        regionWidth = std::clamp(desiredRegionWidth, 1, std::max(1, sourceWidth));
        regionHeight = std::clamp(desiredRegionHeight, 1, std::max(1, sourceHeight));
        regionX = (sourceWidth - regionWidth) / 2;
        regionY = (sourceHeight - regionHeight) / 2;

        if (stagingTexture_)
        {
            stagingTexture_->Release();
            stagingTexture_ = nullptr;
            stagingFormat_ = DXGI_FORMAT_UNKNOWN;
        }
    }

    return true;
}

cv::Mat HookCapture::readFrame()
{
    const DXGI_FORMAT sourceFormat = static_cast<DXGI_FORMAT>(sharedFormat_);
    if (sourceFormat != DXGI_FORMAT_B8G8R8A8_UNORM && sourceFormat != DXGI_FORMAT_R10G10B10A2_UNORM)
    {
        if (!warnedFormat_)
        {
            warnedFormat_ = true;
            std::cerr << "[HookCapture] Unsupported backbuffer format "
                << sharedFormat_ << "; not B8G8R8A8/R10G10B10A2. No frames served." << std::endl;
        }
        return cv::Mat();
    }

    if (stagingTexture_ == nullptr || stagingFormat_ != sourceFormat ||
        stagingWidth_ != regionWidth || stagingHeight_ != regionHeight)
    {
        if (stagingTexture_)
            stagingTexture_->Release();
        stagingTexture_ = nullptr;
        stagingFormat_ = DXGI_FORMAT_UNKNOWN;

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = regionWidth;
        desc.Height = regionHeight;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = sourceFormat;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

        ID3D11Texture2D* staging = nullptr;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &staging)) || !staging)
            return cv::Mat();

        stagingTexture_ = staging;
        stagingFormat_ = sourceFormat;
        stagingWidth_ = regionWidth;
        stagingHeight_ = regionHeight;
    }

    IDXGIKeyedMutex* mutex = nullptr;
    if (FAILED(sharedTexture_->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&mutex))) || !mutex)
        return cv::Mat();

    cv::Mat frame;
    if (SUCCEEDED(mutex->AcquireSync(1, 5)))
    {
        D3D11_BOX box{};
        box.left = static_cast<UINT>(regionX);
        box.top = static_cast<UINT>(regionY);
        box.front = 0;
        box.right = static_cast<UINT>(regionX + regionWidth);
        box.bottom = static_cast<UINT>(regionY + regionHeight);
        box.back = 1;

        context_->CopySubresourceRegion(stagingTexture_, 0, 0, 0, 0, sharedTexture_, 0, &box);
        mutex->ReleaseSync(0);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context_->Map(stagingTexture_, 0, D3D11_MAP_READ, 0, &mapped)))
        {
            frame.create(regionHeight, regionWidth, CV_8UC4);
            if (sourceFormat == DXGI_FORMAT_B8G8R8A8_UNORM)
            {
                for (int y = 0; y < regionHeight; ++y)
                {
                    const unsigned char* srcRow = static_cast<const unsigned char*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
                    unsigned char* dstRow = frame.ptr<unsigned char>(y);
                    std::memcpy(dstRow, srcRow, static_cast<size_t>(regionWidth) * 4);
                }
            }
            else
            {
                // R10G10B10A2 -> 8-bit BGRA (top 10 bits of each channel).
                for (int y = 0; y < regionHeight; ++y)
                {
                    const uint32_t* srcRow = reinterpret_cast<const uint32_t*>(
                        static_cast<const unsigned char*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch);
                    unsigned char* dstRow = frame.ptr<unsigned char>(y);
                    for (int x = 0; x < regionWidth; ++x)
                    {
                        const uint32_t px = srcRow[x];
                        dstRow[x * 4 + 0] = static_cast<unsigned char>(((px >> 20) & 0x3FF) >> 2); // B
                        dstRow[x * 4 + 1] = static_cast<unsigned char>(((px >> 10) & 0x3FF) >> 2); // G
                        dstRow[x * 4 + 2] = static_cast<unsigned char>(((px >> 0) & 0x3FF) >> 2);  // R
                        dstRow[x * 4 + 3] = 255;
                    }
                }
            }
            context_->Unmap(stagingTexture_, 0);
        }
    }
    mutex->Release();

    return frame;
}

cv::Mat HookCapture::GetNextFrameCpu()
{
    if (!device_ || !context_)
        return cv::Mat();

    ensureAttached();
    if (targetPid_ == 0 || frameEvent_ == nullptr || handshake_ == nullptr)
        return cv::Mat();

    // One signal = one new completed copy in the shared texture. A 1 ms
    // timeout keeps the capture loop's no-frame pacing identical to winrt.
    if (WaitForSingleObject(frameEvent_, 1) != WAIT_OBJECT_0)
        return cv::Mat();

    if (!refreshSharedTexture())
        return cv::Mat();

    return readFrame();
}
