#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <utility>
#include <vector>

#include <cuda_d3d11_interop.h>
#include <cuda_runtime_api.h>

#include "moonlight_gpu_decoder.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
}

#pragma comment(lib, "d3dcompiler.lib")

using Microsoft::WRL::ComPtr;

namespace
{
constexpr std::size_t kOutputSlotCount = 4;

std::string HresultString(HRESULT hr)
{
    std::ostringstream out;
    out << "0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0')
        << static_cast<unsigned long>(hr);
    return out.str();
}

std::string FfmpegString(int error)
{
    char text[AV_ERROR_MAX_STRING_SIZE]{};
    if (av_strerror(error, text, sizeof(text)) == 0)
        return text;
    return "FFmpeg error " + std::to_string(error);
}

const char* kVertexShader = R"(
struct VSOut
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};
VSOut mainVS(uint id : SV_VertexID)
{
    float2 uv = float2((id << 1) & 2, id & 2);
    VSOut output;
    output.position = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    output.uv = uv;
    return output;
}
)";

const char* kPixelShader = R"(
Texture2DArray<float> lumaTexture : register(t0);
Texture2DArray<float2> chromaTexture : register(t1);
SamplerState pointSampler : register(s0);
cbuffer ConversionParameters : register(b0)
{
    float4 cropScaleOffset;
    float4 sliceIndex;
};
float4 mainPS(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float2 sourceUv = uv * cropScaleOffset.xy + cropScaleOffset.zw;
    float3 arrayUv = float3(sourceUv, sliceIndex.x);
    float y = lumaTexture.Sample(pointSampler, arrayUv).r;
    float2 chroma = chromaTexture.Sample(pointSampler, arrayUv).rg - 0.5f;

    // BT.709 limited range, the normal Sunshine SDR stream format.
    float yy = 1.16438356f * (y - 0.0625f);
    float r = yy + 1.79274107f * chroma.y;
    float g = yy - 0.21324861f * chroma.x - 0.53290933f * chroma.y;
    float b = yy + 2.11240179f * chroma.x;
    return float4(saturate(float3(r, g, b)), 1.0f);
}
)";
}

struct MoonlightGpuDecoder::Impl
{
    struct OutputSlot : std::enable_shared_from_this<OutputSlot>
    {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11RenderTargetView> rtv;
        cudaGraphicsResource* cudaResource = nullptr;
        cv::cuda::GpuMat gpuFrame;
        bool writing = false;

        ~OutputSlot()
        {
            gpuFrame.release();
            if (cudaResource)
            {
                cudaGraphicsUnregisterResource(cudaResource);
                cudaResource = nullptr;
            }
        }
    };

    std::atomic<bool> initialized{ false };
    mutable std::mutex errorMutex;
    std::string error;

    std::mutex apiMutex;
    std::mutex publishMutex;
    std::condition_variable framePublishedCv;
    std::mutex d3dMutex;

    int videoFormat = 0;
    int sourceWidth = 0;
    int sourceHeight = 0;
    int frameRate = 0;
    int cropWidth = 0;
    int cropHeight = 0;
    int cudaOrdinal = 0;
    int textureWidth = 0;
    int textureHeight = 0;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VertexShader> vertexShader;
    ComPtr<ID3D11PixelShader> pixelShader;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Buffer> conversionConstants;
    ComPtr<ID3D11Texture2D> decodeTexture;
    std::vector<std::array<ComPtr<ID3D11ShaderResourceView>, 2>> poolViews;

    AVBufferRef* hwDevice = nullptr;
    AVCodecContext* codec = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;

    std::array<std::shared_ptr<OutputSlot>, kOutputSlotCount> slots;
    MoonlightGpuFrame latest;
    std::uint64_t framesSubmitted = 0;
    int lastFrameNumber = 0;
    std::atomic<std::uint64_t> decoded{ 0 };
    std::atomic<std::uint64_t> dropped{ 0 };

    ~Impl()
    {
        shutdown();
    }

    void setError(const std::string& message)
    {
        std::lock_guard<std::mutex> lock(errorMutex);
        error = message;
        std::cerr << "[MoonlightDecode] " << message << std::endl;
    }

    bool createDevice()
    {
        int currentCuda = 0;
        cudaError_t cudaResult = cudaGetDevice(&currentCuda);
        if (cudaResult != cudaSuccess)
        {
            setError(std::string("cudaGetDevice failed: ") + cudaGetErrorString(cudaResult));
            return false;
        }
        cudaOrdinal = currentCuda;

        ComPtr<IDXGIFactory1> factory;
        HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.GetAddressOf()));
        if (FAILED(hr))
        {
            setError("CreateDXGIFactory1 failed: " + HresultString(hr));
            return false;
        }

        for (UINT index = 0;; ++index)
        {
            ComPtr<IDXGIAdapter1> adapter;
            hr = factory->EnumAdapters1(index, adapter.GetAddressOf());
            if (hr == DXGI_ERROR_NOT_FOUND)
                break;
            if (FAILED(hr))
                continue;

            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
                continue;

            int adapterCuda = -1;
            if (cudaD3D11GetDevice(&adapterCuda, adapter.Get()) != cudaSuccess || adapterCuda != currentCuda)
                continue;

            const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
            D3D_FEATURE_LEVEL selectedLevel = D3D_FEATURE_LEVEL_11_0;
            ComPtr<ID3D11Device> candidateDevice;
            ComPtr<ID3D11DeviceContext> candidateContext;
            hr = D3D11CreateDevice(
                adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                candidateDevice.GetAddressOf(), &selectedLevel, candidateContext.GetAddressOf());
            if (FAILED(hr))
            {
                setError("D3D11CreateDevice on CUDA adapter failed: " + HresultString(hr));
                return false;
            }

            UINT formatSupport = 0;
            hr = candidateDevice->CheckFormatSupport(DXGI_FORMAT_B8G8R8A8_UNORM, &formatSupport);
            const UINT required = D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE;
            if (FAILED(hr) || (formatSupport & required) != required)
            {
                setError("CUDA adapter lacks required BGRA render/shader support");
                return false;
            }

            device = candidateDevice;
            context = candidateContext;
            std::wcerr << L"[MoonlightDecode] NVIDIA D3D11VA adapter: " << desc.Description
                       << L"; CUDA ordinal " << currentCuda << std::endl;
            return true;
        }

        setError("No DXGI adapter matches the active CUDA device " + std::to_string(currentCuda));
        return false;
    }

    static void lockContext(void* opaque)
    {
        static_cast<Impl*>(opaque)->d3dMutex.lock();
    }

    static void unlockContext(void* opaque)
    {
        static_cast<Impl*>(opaque)->d3dMutex.unlock();
    }

    bool createHardwareDeviceContext()
    {
        hwDevice = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
        if (!hwDevice)
        {
            setError("av_hwdevice_ctx_alloc failed");
            return false;
        }

        auto* deviceContext = reinterpret_cast<AVHWDeviceContext*>(hwDevice->data);
        auto* d3dContext = reinterpret_cast<AVD3D11VADeviceContext*>(deviceContext->hwctx);
        device.CopyTo(&d3dContext->device);
        context.CopyTo(&d3dContext->device_context);
        d3dContext->lock = lockContext;
        d3dContext->unlock = unlockContext;
        d3dContext->lock_ctx = this;

        const int result = av_hwdevice_ctx_init(hwDevice);
        if (result < 0)
        {
            setError("av_hwdevice_ctx_init failed: " + FfmpegString(result));
            return false;
        }
        return true;
    }

    bool compileShaders()
    {
        ComPtr<ID3DBlob> vsBlob;
        ComPtr<ID3DBlob> psBlob;
        ComPtr<ID3DBlob> errors;
        HRESULT hr = D3DCompile(
            kVertexShader, std::strlen(kVertexShader), "MoonlightVS", nullptr, nullptr,
            "mainVS", "vs_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
            vsBlob.GetAddressOf(), errors.GetAddressOf());
        if (FAILED(hr))
        {
            setError("Vertex shader compilation failed: " + HresultString(hr));
            return false;
        }
        hr = D3DCompile(
            kPixelShader, std::strlen(kPixelShader), "MoonlightPS", nullptr, nullptr,
            "mainPS", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
            psBlob.GetAddressOf(), errors.GetAddressOf());
        if (FAILED(hr))
        {
            setError("Pixel shader compilation failed: " + HresultString(hr));
            return false;
        }

        hr = device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, vertexShader.GetAddressOf());
        if (FAILED(hr))
            return false;
        hr = device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, pixelShader.GetAddressOf());
        if (FAILED(hr))
            return false;

        D3D11_SAMPLER_DESC samplerDesc{};
        samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
        hr = device->CreateSamplerState(&samplerDesc, sampler.GetAddressOf());
        if (FAILED(hr))
            return false;

        D3D11_BUFFER_DESC bufferDesc{};
        bufferDesc.ByteWidth = 32;
        bufferDesc.Usage = D3D11_USAGE_DYNAMIC;
        bufferDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bufferDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        hr = device->CreateBuffer(&bufferDesc, nullptr, conversionConstants.GetAddressOf());
        if (FAILED(hr))
            return false;
        return true;
    }

    bool createOutputSlots()
    {
        for (auto& slot : slots)
        {
            slot = std::make_shared<OutputSlot>();
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = static_cast<UINT>(cropWidth);
            desc.Height = static_cast<UINT>(cropHeight);
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

            HRESULT hr = device->CreateTexture2D(&desc, nullptr, slot->texture.GetAddressOf());
            if (FAILED(hr))
            {
                setError("Creating BGRA output texture failed: " + HresultString(hr));
                return false;
            }
            hr = device->CreateRenderTargetView(slot->texture.Get(), nullptr, slot->rtv.GetAddressOf());
            if (FAILED(hr))
            {
                setError("Creating BGRA output RTV failed: " + HresultString(hr));
                return false;
            }

            cudaError_t cudaResult = cudaGraphicsD3D11RegisterResource(
                &slot->cudaResource, slot->texture.Get(), cudaGraphicsRegisterFlagsNone);
            if (cudaResult != cudaSuccess)
            {
                setError(std::string("CUDA registration of BGRA texture failed: ") + cudaGetErrorString(cudaResult));
                return false;
            }
        }
        return true;
    }

    bool openCodec()
    {
        AVCodecID codecId = AV_CODEC_ID_NONE;
        switch (videoFormat)
        {
        case VIDEO_FORMAT_H264: codecId = AV_CODEC_ID_H264; break;
        case VIDEO_FORMAT_H265: codecId = AV_CODEC_ID_HEVC; break;
        case VIDEO_FORMAT_AV1_MAIN8: codecId = AV_CODEC_ID_AV1; break;
        default:
            setError("Only 8-bit H.264, HEVC, and AV1/NV12 are enabled initially");
            return false;
        }

        const AVCodec* decoder = avcodec_find_decoder(codecId);
        if (!decoder)
        {
            setError("FFmpeg decoder is unavailable for codec " + std::to_string(codecId));
            return false;
        }
        codec = avcodec_alloc_context3(decoder);
        if (!codec)
        {
            setError("avcodec_alloc_context3 failed");
            return false;
        }

        codec->flags |= AV_CODEC_FLAG_LOW_DELAY | AV_CODEC_FLAG_OUTPUT_CORRUPT;
        codec->flags2 |= AV_CODEC_FLAG2_SHOW_ALL;
        codec->err_recognition = AV_EF_EXPLODE;
        codec->thread_count = 1;
        codec->width = sourceWidth;
        codec->height = sourceHeight;
        codec->pkt_timebase = AVRational{ 1, 90000 };
        codec->extra_hw_frames = 8;
        codec->opaque = this;
        codec->get_format = getFormat;
        codec->hw_device_ctx = av_buffer_ref(hwDevice);

        const int result = avcodec_open2(codec, decoder, nullptr);
        if (result < 0)
        {
            setError("avcodec_open2 failed: " + FfmpegString(result));
            return false;
        }
        return true;
    }

    static AVPixelFormat getFormat(AVCodecContext* context, const AVPixelFormat* formats)
    {
        auto* self = static_cast<Impl*>(context->opaque);
        for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format)
        {
            if (*format == AV_PIX_FMT_D3D11 && self->prepareHardwareFrames(context, *format))
                return *format;
        }
        self->setError("FFmpeg could not provide D3D11VA output; software decode is forbidden");
        return AV_PIX_FMT_NONE;
    }

    bool prepareHardwareFrames(AVCodecContext* codecContext, AVPixelFormat pixelFormat)
    {
        av_buffer_unref(&codecContext->hw_frames_ctx);
        int result = avcodec_get_hw_frames_parameters(codecContext, hwDevice, pixelFormat, &codecContext->hw_frames_ctx);
        if (result < 0)
        {
            setError("avcodec_get_hw_frames_parameters failed: " + FfmpegString(result));
            return false;
        }

        auto* frames = reinterpret_cast<AVHWFramesContext*>(codecContext->hw_frames_ctx->data);
        auto* d3dFrames = reinterpret_cast<AVD3D11VAFramesContext*>(frames->hwctx);
        d3dFrames->BindFlags |= D3D11_BIND_SHADER_RESOURCE;
        if (frames->initial_pool_size)
            frames->initial_pool_size += 3;

        result = av_hwframe_ctx_init(codecContext->hw_frames_ctx);
        if (result < 0)
        {
            setError("av_hwframe_ctx_init failed: " + FfmpegString(result));
            return false;
        }

        poolViews.clear();
        decodeTexture.Reset();
        if (!d3dFrames->texture_infos || !d3dFrames->texture_infos->texture)
        {
            setError("D3D11VA frame pool has no texture array");
            return false;
        }

        decodeTexture = d3dFrames->texture_infos->texture;
        D3D11_TEXTURE2D_DESC textureDesc{};
        decodeTexture->GetDesc(&textureDesc);
        if (textureDesc.Format != DXGI_FORMAT_NV12)
        {
            setError("D3D11VA output is not NV12");
            return false;
        }
        textureWidth = static_cast<int>(textureDesc.Width);
        textureHeight = static_cast<int>(textureDesc.Height);

        poolViews.resize(static_cast<std::size_t>(frames->initial_pool_size));
        for (int index = 0; index < frames->initial_pool_size; ++index)
        {
            D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            srvDesc.Texture2DArray.MostDetailedMip = 0;
            srvDesc.Texture2DArray.MipLevels = 1;
            srvDesc.Texture2DArray.FirstArraySlice = static_cast<UINT>(d3dFrames->texture_infos[index].index);
            srvDesc.Texture2DArray.ArraySize = 1;

            const DXGI_FORMAT formats[] = { DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8G8_UNORM };
            for (int plane = 0; plane < 2; ++plane)
            {
                srvDesc.Format = formats[plane];
                const HRESULT hr = device->CreateShaderResourceView(
                    decodeTexture.Get(), &srvDesc, poolViews[index][plane].GetAddressOf());
                if (FAILED(hr))
                {
                    setError("Creating NV12 decoder SRV failed: " + HresultString(hr));
                    return false;
                }
            }
        }
        return true;
    }

    OutputSlot* acquireOutputSlot()
    {
        for (auto& slot : slots)
        {
            if (slot && slot.use_count() == 1 && !slot->writing)
            {
                slot->writing = true;
                return slot.get();
            }
        }
        return nullptr;
    }

    bool processDecodedFrame()
    {
        if (!frame->hw_frames_ctx || frame->format != AV_PIX_FMT_D3D11 ||
            reinterpret_cast<ID3D11Texture2D*>(frame->data[0]) != decodeTexture.Get())
        {
            ++dropped;
            return true;
        }

        const std::size_t slice = static_cast<std::size_t>(reinterpret_cast<std::uintptr_t>(frame->data[1]));
        if (slice >= poolViews.size())
        {
            ++dropped;
            return true;
        }

        std::lock_guard<std::mutex> publishLock(publishMutex);
        OutputSlot* slot = acquireOutputSlot();
        if (!slot)
        {
            ++dropped;
            return true;
        }

        bool success = false;
        bool mapped = false;
        do
        {
            const int effectiveCropWidth = std::min(cropWidth, sourceWidth);
            const int effectiveCropHeight = std::min(cropHeight, sourceHeight);
            const int cropLeft = std::max(0, (sourceWidth - effectiveCropWidth) / 2);
            const int cropTop = std::max(0, (sourceHeight - effectiveCropHeight) / 2);

            struct
            {
                float scale[2];
                float offset[2];
                float slice[4];
            } parameters{
                { static_cast<float>(effectiveCropWidth) / textureWidth,
                  static_cast<float>(effectiveCropHeight) / textureHeight },
                { static_cast<float>(cropLeft) / textureWidth,
                  static_cast<float>(cropTop) / textureHeight },
                { static_cast<float>(slice), 0.0f, 0.0f, 0.0f }
            };

            D3D11_MAPPED_SUBRESOURCE constants{};
            HRESULT hr = context->Map(conversionConstants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &constants);
            if (FAILED(hr))
                break;
            std::memcpy(constants.pData, &parameters, sizeof(parameters));
            context->Unmap(conversionConstants.Get(), 0);

            D3D11_VIEWPORT viewport{};
            viewport.Width = static_cast<float>(cropWidth);
            viewport.Height = static_cast<float>(cropHeight);
            viewport.MaxDepth = 1.0f;
            context->RSSetViewports(1, &viewport);
            context->OMSetRenderTargets(1, slot->rtv.GetAddressOf(), nullptr);
            context->IASetInputLayout(nullptr);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->VSSetShader(vertexShader.Get(), nullptr, 0);
            context->PSSetShader(pixelShader.Get(), nullptr, 0);
            ID3D11SamplerState* samplerState = sampler.Get();
            context->PSSetSamplers(0, 1, &samplerState);
            ID3D11Buffer* constantBuffer = conversionConstants.Get();
            context->PSSetConstantBuffers(0, 1, &constantBuffer);
            ID3D11ShaderResourceView* views[] = { poolViews[slice][0].Get(), poolViews[slice][1].Get() };
            context->PSSetShaderResources(0, 2, views);
            context->Draw(3, 0);

            ID3D11ShaderResourceView* nullViews[] = { nullptr, nullptr };
            context->PSSetShaderResources(0, 2, nullViews);
            ID3D11RenderTargetView* nullRtv = nullptr;
            context->OMSetRenderTargets(1, &nullRtv, nullptr);
            context->Flush();

            if (cudaSetDevice(cudaOrdinal) != cudaSuccess)
                break;
            cudaError_t cudaResult = cudaGraphicsMapResources(1, &slot->cudaResource, nullptr);
            if (cudaResult != cudaSuccess)
                break;
            mapped = true;

            cudaArray_t array = nullptr;
            cudaResult = cudaGraphicsSubResourceGetMappedArray(&array, slot->cudaResource, 0, 0);
            if (cudaResult != cudaSuccess)
                break;
            slot->gpuFrame.create(cropHeight, cropWidth, CV_8UC4);
            cudaResult = cudaMemcpy2DFromArray(
                slot->gpuFrame.ptr<unsigned char>(), slot->gpuFrame.step,
                array, 0, 0, static_cast<std::size_t>(cropWidth) * 4, cropHeight,
                cudaMemcpyDeviceToDevice);
            if (cudaResult != cudaSuccess)
                break;
            success = true;
        } while (false);

        if (mapped)
            cudaGraphicsUnmapResources(1, &slot->cudaResource, nullptr);

        if (success)
        {
            latest.bgra = slot->gpuFrame;
            latest.owner = slot->shared_from_this();
            latest.sequence = decoded.load() + 1;
            latest.sourceWidth = sourceWidth;
            latest.sourceHeight = sourceHeight;
            ++decoded;
        }
        else
        {
            ++dropped;
            setError("D3D11/CUDA frame conversion or copy failed");
        }
        slot->writing = false;
        if (success)
            framePublishedCv.notify_one();
        return success;
    }

    int receiveAvailableFrames()
    {
        int received = 0;
        for (;;)
        {
            av_frame_unref(frame);
            const int result = avcodec_receive_frame(codec, frame);
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF)
                return received;
            if (result < 0)
            {
                setError("avcodec_receive_frame failed: " + FfmpegString(result));
                return result;
            }
            ++received;
            processDecodedFrame();
        }
    }

    bool initialize(
        int format, int width, int height, int fps, int outputWidth, int outputHeight)
    {
        std::lock_guard<std::mutex> lock(apiMutex);
        shutdownLocked();
        videoFormat = format;
        sourceWidth = width;
        sourceHeight = height;
        frameRate = fps;
        cropWidth = std::max(1, outputWidth);
        cropHeight = std::max(1, outputHeight);

        if (sourceWidth <= 0 || sourceHeight <= 0)
        {
            setError("Invalid source dimensions");
            return false;
        }
        if (!createDevice() || !createHardwareDeviceContext() ||
            !compileShaders() || !createOutputSlots() || !openCodec())
        {
            shutdownLocked();
            return false;
        }

        packet = av_packet_alloc();
        frame = av_frame_alloc();
        if (!packet || !frame)
        {
            setError("Failed to allocate FFmpeg packet/frame");
            shutdownLocked();
            return false;
        }

        initialized.store(true);
        return true;
    }

    int submitDecodeUnit(PDECODE_UNIT du)
    {
        std::lock_guard<std::mutex> lock(apiMutex);
        if (!initialized.load() || !du || !du->bufferList || du->fullLength <= 0)
            return DR_NEED_IDR;
        if (framesSubmitted == 0 && du->frameType != FRAME_TYPE_IDR)
            return DR_NEED_IDR;

        av_packet_unref(packet);
        int result = av_new_packet(packet, du->fullLength);
        if (result < 0)
        {
            setError("av_new_packet failed: " + FfmpegString(result));
            return DR_NEED_IDR;
        }

        int offset = 0;
        for (PLENTRY entry = du->bufferList; entry; entry = entry->next)
        {
            if (entry->length < 0 || offset + entry->length > du->fullLength)
            {
                setError("Invalid decode-unit buffer list");
                return DR_NEED_IDR;
            }
            if (entry->length > 0)
                std::memcpy(packet->data + offset, entry->data, static_cast<std::size_t>(entry->length));
            offset += entry->length;
        }
        packet->pts = du->rtpTimestamp;
        packet->dts = du->rtpTimestamp;

        for (;;)
        {
            result = avcodec_send_packet(codec, packet);
            if (result != AVERROR(EAGAIN))
                break;
            const int received = receiveAvailableFrames();
            if (received < 0)
                return DR_NEED_IDR;
            if (received == 0)
            {
                setError("Decoder is not accepting input or producing output");
                return DR_NEED_IDR;
            }
        }

        if (result < 0)
        {
            setError("avcodec_send_packet failed: " + FfmpegString(result));
            return DR_NEED_IDR;
        }
        ++framesSubmitted;
        lastFrameNumber = du->frameNumber;
        const int received = receiveAvailableFrames();
        if (received < 0)
            return DR_NEED_IDR;
        return DR_OK;
    }

    bool tryTakeFrame(MoonlightGpuFrame& out, std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(publishMutex);
        if ((!latest.owner || latest.bgra.empty()) && timeout.count() > 0)
        {
            framePublishedCv.wait_for(lock, timeout, [this] {
                return latest.owner != nullptr && !latest.bgra.empty();
            });
        }
        if (!latest.owner || latest.bgra.empty())
            return false;
        out = std::move(latest);
        latest = MoonlightGpuFrame{};
        return true;
    }

    void shutdownLocked()
    {
        initialized.store(false);
        if (codec)
        {
            avcodec_free_context(&codec);
            codec = nullptr;
        }
        if (packet)
        {
            av_packet_free(&packet);
            packet = nullptr;
        }
        if (frame)
        {
            av_frame_free(&frame);
            frame = nullptr;
        }
        if (hwDevice)
        {
            av_buffer_unref(&hwDevice);
            hwDevice = nullptr;
        }
        poolViews.clear();
        decodeTexture.Reset();
        latest = MoonlightGpuFrame{};
        framePublishedCv.notify_all();
        for (auto& slot : slots)
            slot.reset();
        conversionConstants.Reset();
        sampler.Reset();
        pixelShader.Reset();
        vertexShader.Reset();
        context.Reset();
        device.Reset();
        framesSubmitted = 0;
        lastFrameNumber = 0;
        textureWidth = textureHeight = 0;
    }

    void shutdown()
    {
        std::lock_guard<std::mutex> lock(apiMutex);
        shutdownLocked();
    }
};

MoonlightGpuDecoder::MoonlightGpuDecoder()
    : impl_(std::make_unique<Impl>())
{
}

MoonlightGpuDecoder::~MoonlightGpuDecoder() = default;

bool MoonlightGpuDecoder::initialize(
    int videoFormat, int sourceWidth, int sourceHeight, int frameRate,
    int cropWidth, int cropHeight)
{
    return impl_->initialize(videoFormat, sourceWidth, sourceHeight, frameRate, cropWidth, cropHeight);
}

int MoonlightGpuDecoder::submitDecodeUnit(PDECODE_UNIT du)
{
    return impl_->submitDecodeUnit(du);
}

bool MoonlightGpuDecoder::tryTakeFrame(
    MoonlightGpuFrame& outFrame, std::chrono::milliseconds timeout)
{
    return impl_->tryTakeFrame(outFrame, timeout);
}

void MoonlightGpuDecoder::shutdown()
{
    impl_->shutdown();
}

bool MoonlightGpuDecoder::isInitialized() const
{
    return impl_->initialized.load();
}

std::string MoonlightGpuDecoder::lastError() const
{
    std::lock_guard<std::mutex> lock(impl_->errorMutex);
    return impl_->error;
}

std::uint64_t MoonlightGpuDecoder::decodedFrames() const
{
    return impl_->decoded.load();
}

std::uint64_t MoonlightGpuDecoder::droppedFrames() const
{
    return impl_->dropped.load();
}
