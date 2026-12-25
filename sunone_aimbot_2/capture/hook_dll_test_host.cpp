// hook_dll_test_host — loads sunone_hook.dll directly (in-process) so the
// DLL's load path can be observed without any injection machinery.
// Debug tool, never shipped: excluded from the ai runtime.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>

#include <cstdio>
#include <cstring>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2)
    {
        std::printf("usage: hook_dll_test_host <path-to-sunone_hook.dll>\n");
        return 1;
    }

    std::printf("[host] pid=%lu loading: %ls\n", GetCurrentProcessId(), argv[1]);

    HMODULE dll = LoadLibraryW(argv[1]);
    if (!dll)
    {
        std::printf("[host] LoadLibraryW FAILED gle=%lu\n", GetLastError());
        return 2;
    }

    std::printf("[host] LoadLibraryW OK module=%p\n", static_cast<void*>(dll));
    std::printf("[host] sleeping 8s to let the init thread run...\n");
    std::fflush(stdout);

    Sleep(8000);

    // If the DLL is live, the mapping can be opened by name.
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\SunoneHookTap");
    if (!mapping)
        std::printf("[host] mapping NOT open gle=%lu\n", GetLastError());
    else
        std::printf("[host] mapping OPEN — DLL created the channel\n");

    std::printf("[host] done, process still alive\n");

    // Independent probe: same D3D11CreateDeviceAndSwapChain parameters the
    // DLL uses, called directly on the main thread.
    {
        const wchar_t* className = L"host_dummy_cls";
        HINSTANCE instance = reinterpret_cast<HINSTANCE>(GetModuleHandleW(nullptr));
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = instance;
        wc.lpszClassName = className;
        RegisterClassW(&wc);
        HWND window = CreateWindowExW(0, className, L"host_dummy", WS_OVERLAPPED,
            0, 0, 1, 1, nullptr, nullptr, instance, nullptr);
        std::printf("[host] dummy window = %p gle=%lu\n", static_cast<void*>(window), GetLastError());

        struct Variant
        {
            const char* name;
            UINT width;
            UINT height;
            UINT bufferCount;
            DXGI_SWAP_EFFECT effect;
        };
        const Variant variants[] = {
            { "1x1 DISCARD",        1,   1,   2, DXGI_SWAP_EFFECT_DISCARD },
            { "64x64 DISCARD",      64,  64,  2, DXGI_SWAP_EFFECT_DISCARD },
            { "64x64 FLIP_SEQUENTIAL", 64, 64, 2, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL },
            { "640x480 DISCARD",    640, 480, 2, DXGI_SWAP_EFFECT_DISCARD },
        };

        for (const Variant& v : variants)
        {
            DXGI_SWAP_CHAIN_DESC scDesc{};
            scDesc.BufferDesc.Width = v.width;
            scDesc.BufferDesc.Height = v.height;
            scDesc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            scDesc.BufferCount = v.bufferCount;
            scDesc.OutputWindow = window;
            scDesc.Windowed = TRUE;
            scDesc.SwapEffect = v.effect;

            ID3D11Device* dev = nullptr;
            ID3D11DeviceContext* ctx = nullptr;
            IDXGISwapChain* sc = nullptr;
            HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                nullptr, 0, D3D11_SDK_VERSION, &scDesc, &sc, &dev, nullptr, &ctx);
            std::printf("[host] %-24s hr=0x%08lX sc=%p\n", v.name, static_cast<unsigned long>(hr), static_cast<void*>(sc));
            if (dev) dev->Release();
            if (ctx) ctx->Release();
            if (sc) sc->Release();
            if (SUCCEEDED(hr)) break;
        }

        // Modern path: device alone, then CreateSwapChainForHwnd.
        {
            ID3D11Device* dev = nullptr;
            HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, nullptr);
            std::printf("[host] D3D11CreateDevice alone hr=0x%08lX dev=%p\n",
                static_cast<unsigned long>(hr), static_cast<void*>(dev));
            if (SUCCEEDED(hr) && dev)
            {
                IDXGIDevice* dxgiDev = nullptr;
                if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev))))
                {
                    IDXGIAdapter* adapter = nullptr;
                    dxgiDev->GetAdapter(&adapter);
                    IDXGIFactory2* factory = nullptr;
                    if (SUCCEEDED(adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory))))
                    {
                        DXGI_SWAP_CHAIN_DESC1 desc{};
                        desc.Width = 64;
                        desc.Height = 64;
                        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                        desc.SampleDesc.Count = 1;
                        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                        desc.BufferCount = 2;
                        IDXGISwapChain1* sc1 = nullptr;
                        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs{};
                        hr = factory->CreateSwapChainForHwnd(dev, window, &desc, &fs, nullptr, &sc1);
                        std::printf("[host] CreateSwapChainForHwnd hr=0x%08lX sc=%p\n",
                            static_cast<unsigned long>(hr), static_cast<void*>(sc1));
                        if (sc1) sc1->Release();
                        factory->Release();
                    }
                    if (adapter) adapter->Release();
                    dxgiDev->Release();
                }
                dev->Release();
            }
        }
        if (window) DestroyWindow(window);
    }

    return 0;
}
