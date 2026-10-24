#pragma once
#include <windows.h>
#include <mfapi.h>
#include <mftransform.h>
#include <wrl/client.h>
#include <cstdint>
#include <functional>

// Decoded NV12 picture. uv points to the interleaved chroma plane.
struct Nv12View {
    const uint8_t* y;
    const uint8_t* uv;
    uint32_t pitch;
    uint32_t width, height;
};

// Wraps the in-box Media Foundation H.264 decoder MFT (synchronous, software or DXVA-less).
class H264Decoder {
public:
    using FrameCallback = std::function<void(const Nv12View&)>;

    HRESULT Init();
    void Reset();
    // Feeds one Annex-B access unit; invokes cb for every picture the decoder emits.
    HRESULT Decode(const uint8_t* data, size_t size, int64_t ptsUs, const FrameCallback& cb);

private:
    HRESULT SelectOutputType();
    HRESULT DrainOutput(const FrameCallback& cb);

    Microsoft::WRL::ComPtr<IMFTransform> mft_;
    Microsoft::WRL::ComPtr<IMFSample> outSample_;
    bool providesSamples_ = false;
    uint32_t outBufferSize_ = 0;
    uint32_t width_ = 0, height_ = 0, alignedHeight_ = 0, stride_ = 0;

public:
    const char* lastStage = "";
};
