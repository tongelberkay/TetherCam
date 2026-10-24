#include "decoder.h"
#include <codecapi.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <cstdio>

using Microsoft::WRL::ComPtr;

HRESULT H264Decoder::Init() {
    Reset();
    HRESULT hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mft_));
    if (FAILED(hr)) return hr;

    ComPtr<ICodecAPI> codecApi;
    if (SUCCEEDED(mft_.As(&codecApi))) {
        VARIANT v{};
        v.vt = VT_UI4;
        v.ulVal = 1;
        codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &v);
    }

    ComPtr<IMFMediaType> in;
    MFCreateMediaType(&in);
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (FAILED(hr = mft_->SetInputType(0, in.Get(), 0))) return hr;
    if (FAILED(hr = SelectOutputType())) return hr;

    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return S_OK;
}

void H264Decoder::Reset() {
    mft_.Reset();
    outSample_.Reset();
    width_ = height_ = alignedHeight_ = stride_ = 0;
}

HRESULT H264Decoder::SelectOutputType() {
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> t;
        HRESULT hr = mft_->GetOutputAvailableType(0, i, &t);
        if (FAILED(hr)) return hr;
        GUID sub{};
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        if (sub != MFVideoFormat_NV12) continue;
        if (FAILED(hr = mft_->SetOutputType(0, t.Get(), 0))) return hr;

        UINT32 w = 0, h = 0;
        MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &w, &h);
        alignedHeight_ = h;
        width_ = w;
        height_ = h;
        MFVideoArea area{};
        if (SUCCEEDED(t->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), nullptr))) {
            width_ = area.Area.cx;
            height_ = area.Area.cy;
        }
        stride_ = MFGetAttributeUINT32(t.Get(), MF_MT_DEFAULT_STRIDE, w);

        MFT_OUTPUT_STREAM_INFO info{};
        mft_->GetOutputStreamInfo(0, &info);
        providesSamples_ = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        outBufferSize_ = info.cbSize ? info.cbSize : w * h * 3 / 2;
        outSample_.Reset();
        return S_OK;
    }
}

HRESULT H264Decoder::Decode(const uint8_t* data, size_t size, int64_t ptsUs, const FrameCallback& cb) {
    if (!mft_) return E_UNEXPECTED;
    ComPtr<IMFMediaBuffer> buf;
    HRESULT hr = MFCreateMemoryBuffer(static_cast<DWORD>(size), &buf);
    if (FAILED(hr)) return hr;
    BYTE* p = nullptr;
    buf->Lock(&p, nullptr, nullptr);
    memcpy(p, data, size);
    buf->Unlock();
    buf->SetCurrentLength(static_cast<DWORD>(size));

    ComPtr<IMFSample> sample;
    MFCreateSample(&sample);
    sample->AddBuffer(buf.Get());
    sample->SetSampleTime(ptsUs * 10);

    lastStage = "ProcessInput";
    hr = mft_->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        DrainOutput(cb);
        lastStage = "ProcessInput(retry)";
        hr = mft_->ProcessInput(0, sample.Get(), 0);
    }
    if (FAILED(hr)) return hr;
    return DrainOutput(cb);
}

HRESULT H264Decoder::DrainOutput(const FrameCallback& cb) {
    bool produced = false;
    for (;;) {
        MFT_OUTPUT_DATA_BUFFER out{};
        if (!providesSamples_) {
            if (!outSample_) {
                ComPtr<IMFMediaBuffer> b;
                MFCreateMemoryBuffer(outBufferSize_, &b);
                MFCreateSample(&outSample_);
                outSample_->AddBuffer(b.Get());
            }
            // Reused sample: clear the previous frame's length or some decoders reject it.
            ComPtr<IMFMediaBuffer> ob;
            if (SUCCEEDED(outSample_->GetBufferByIndex(0, &ob))) ob->SetCurrentLength(0);
            out.pSample = outSample_.Get();
        }
        DWORD status = 0;
        lastStage = "ProcessOutput";
        HRESULT hr = mft_->ProcessOutput(0, 1, &out, &status);
        if (out.pEvents) out.pEvents->Release();
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return S_OK;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            lastStage = "SelectOutputType";
            if (FAILED(hr = SelectOutputType())) return hr;
            continue;
        }
        // Some decoder builds return E_FAIL instead of NEED_MORE_INPUT once drained.
        if (FAILED(hr)) return produced ? S_OK : hr;

        produced = true;
        ComPtr<IMFSample> s = out.pSample;
        if (providesSamples_ && out.pSample) out.pSample->Release();
        ComPtr<IMFMediaBuffer> mb;
        if (FAILED(s->ConvertToContiguousBuffer(&mb))) continue;

        ComPtr<IMF2DBuffer> b2d;
        BYTE* scan0 = nullptr;
        LONG pitch = 0;
        bool locked2d = SUCCEEDED(mb.As(&b2d)) && SUCCEEDED(b2d->Lock2D(&scan0, &pitch));
        BYTE* raw = nullptr;
        if (!locked2d) {
            mb->Lock(&raw, nullptr, nullptr);
            scan0 = raw;
            pitch = static_cast<LONG>(stride_);
        }
        Nv12View v{scan0, scan0 + size_t(pitch) * alignedHeight_, static_cast<uint32_t>(pitch), width_, height_};
        cb(v);
        if (locked2d) b2d->Unlock2D();
        else mb->Unlock();
    }
}
