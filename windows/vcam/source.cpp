#include "source.h"

#include <sddl.h>
#include <uuids.h>

namespace awc {

namespace {

const uint32_t kLandscapeModes[][2] = {{1920, 1080}, {1280, 720}, {960, 540}, {640, 480}};
constexpr size_t kModeCount = ARRAYSIZE(kLandscapeModes) * 2;  // each also offered as portrait
constexpr uint32_t kFps = 30;
constexpr ULONGLONG kStaleMs = 2000;

HRESULT CreateVideoType(uint32_t w, uint32_t h, IMFMediaType** out) {
    ComPtr<IMFMediaType> t;
    HRESULT hr = MFCreateMediaType(&t);
    if (FAILED(hr)) return hr;
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, w, h);
    MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, kFps, 1);
    MFSetAttributeRatio(t.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    t->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    t->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
    t->SetUINT32(MF_MT_DEFAULT_STRIDE, w);
    t->SetUINT32(MF_MT_SAMPLE_SIZE, w * h * 3 / 2);
    t->SetUINT32(MF_MT_AVG_BITRATE, w * h * 12 * kFps);
    *out = t.Detach();
    return S_OK;
}

bool LoadStateFile(ShmControl (&controls)[kControlCount]) {
    HANDLE f = CreateFileW(kStateFile, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool ok = LoadControlsFile(f, controls);
    CloseHandle(f);
    return ok;
}

// 75% colour bars (BT.601), shown when the phone isn't streaming.
void FillBars(uint8_t* dst, uint32_t w, uint32_t h) {
    static const uint8_t bars[7][3] = {{180, 128, 128}, {162, 44, 142}, {131, 156, 44}, {112, 72, 58},
                                       {84, 184, 198},  {65, 100, 212}, {35, 212, 114}};
    uint8_t* uv = dst + size_t(w) * h;
    for (uint32_t x = 0; x < w; ++x) {
        const uint8_t* c = bars[x * 7 / w];
        dst[x] = c[0];
        if (!(x & 1)) {
            uv[x] = c[1];
            uv[x + 1] = c[2];
        }
    }
    for (uint32_t y = 1; y < h; ++y) memcpy(dst + size_t(w) * y, dst, w);
    for (uint32_t y = 1; y < h / 2; ++y) memcpy(uv + size_t(w) * y, uv, w);
}

}  // namespace

// ---------------------------------------------------------------------------------------
// SharedState

bool SharedState::Open() {
    PSECURITY_DESCRIPTOR sd = nullptr;
    // SYSTEM, LocalService, Administrators and interactive users get full access.
    ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;LS)(A;;GA;;;BA)(A;;GA;;;IU)",
                                                         SDDL_REVISION_1, &sd, nullptr);
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    handle_ = CreateFileMappingW(INVALID_HANDLE_VALUE, sd ? &sa : nullptr, PAGE_READWRITE, 0,
                                 static_cast<DWORD>(kShmSize), kShmName);
    bool existed = GetLastError() == ERROR_ALREADY_EXISTS;
    if (sd) LocalFree(sd);
    if (!handle_) return false;
    header_ = static_cast<ShmHeader*>(MapViewOfFile(handle_, FILE_MAP_ALL_ACCESS, 0, 0, kShmSize));
    if (!header_) {
        Close();
        return false;
    }
    if (!existed || header_->magic != kShmMagic || header_->version != kShmVersion) {
        memset(header_, 0, sizeof(ShmHeader));
        header_->version = kShmVersion;
        header_->latestSlot = -1;
        DefaultControls(header_->controls);
        LoadStateFile(header_->controls);
        MemoryBarrier();
        header_->magic = kShmMagic;
    }
    header_->streaming = 0;
    return true;
}

void SharedState::Close() {
    if (header_) UnmapViewOfFile(header_);
    if (handle_) CloseHandle(handle_);
    header_ = nullptr;
    handle_ = nullptr;
}

// ---------------------------------------------------------------------------------------
// MediaStream

HRESULT MediaStream::RuntimeClassInitialize(MediaSource* source, ShmHeader* shm) {
    source_ = source;
    shm_ = shm;
    HRESULT hr = MFCreateEventQueue(&queue_);
    if (FAILED(hr)) return hr;

    // Offer landscape and portrait modes. The orientation the phone is in right now goes
    // first, so apps that take the default mode get an unbarred, uncropped picture.
    bool portraitFirst = shm && shm->phonePortrait;
    IMFMediaType* types[kModeCount] = {};
    size_t n = 0;
    for (int pass = 0; pass < 2; ++pass) {
        bool portrait = (pass == 0) == portraitFirst;
        for (auto& m : kLandscapeModes) {
            uint32_t w = portrait ? m[1] : m[0], h = portrait ? m[0] : m[1];
            if (FAILED(hr = CreateVideoType(w, h, &types[n++]))) return hr;
        }
    }
    hr = MFCreateStreamDescriptor(0, kModeCount, types, &descriptor_);
    if (SUCCEEDED(hr)) {
        ComPtr<IMFMediaTypeHandler> handler;
        descriptor_->GetMediaTypeHandler(&handler);
        handler->SetCurrentMediaType(types[0]);
        descriptor_->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, PINNAME_VIDEO_CAPTURE);
        descriptor_->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0);
        descriptor_->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1);
        descriptor_->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, MFFrameSourceTypes_Color);
    }
    for (auto t : types)
        if (t) t->Release();
    wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return hr;
}

IFACEMETHODIMP MediaStream::BeginGetEvent(IMFAsyncCallback* cb, IUnknown* state) {
    std::lock_guard lk(lock_);
    return shutdown_ ? MF_E_SHUTDOWN : queue_->BeginGetEvent(cb, state);
}
IFACEMETHODIMP MediaStream::EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) {
    std::lock_guard lk(lock_);
    return shutdown_ ? MF_E_SHUTDOWN : queue_->EndGetEvent(result, event);
}
IFACEMETHODIMP MediaStream::GetEvent(DWORD flags, IMFMediaEvent** event) {
    ComPtr<IMFMediaEventQueue> q;
    {
        std::lock_guard lk(lock_);
        if (shutdown_) return MF_E_SHUTDOWN;
        q = queue_;
    }
    return q->GetEvent(flags, event);
}
IFACEMETHODIMP MediaStream::QueueEvent(MediaEventType type, REFGUID ext, HRESULT status, const PROPVARIANT* pv) {
    std::lock_guard lk(lock_);
    return shutdown_ ? MF_E_SHUTDOWN : queue_->QueueEventParamVar(type, ext, status, pv);
}

IFACEMETHODIMP MediaStream::GetMediaSource(IMFMediaSource** source) {
    if (!source) return E_POINTER;
    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return source_->QueryInterface(IID_PPV_ARGS(source));
}

IFACEMETHODIMP MediaStream::GetStreamDescriptor(IMFStreamDescriptor** sd) {
    if (!sd) return E_POINTER;
    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return descriptor_.CopyTo(sd);
}

IFACEMETHODIMP MediaStream::RequestSample(IUnknown* token) {
    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;
    if (state_ != MF_STREAM_STATE_RUNNING) return MF_E_MEDIA_SOURCE_WRONGSTATE;
    if (tokenCount_ == ARRAYSIZE(tokens_)) return MF_E_SAMPLEALLOCATOR_EMPTY;
    tokens_[(tokenHead_ + tokenCount_) % ARRAYSIZE(tokens_)] = token;
    ++tokenCount_;
    return S_OK;
}

IFACEMETHODIMP MediaStream::SetStreamState(MF_STREAM_STATE state) {
    {
        std::lock_guard lk(lock_);
        if (shutdown_) return MF_E_SHUTDOWN;
        if (state == state_) return S_OK;
    }
    if (state == MF_STREAM_STATE_RUNNING) {
        ComPtr<IMFMediaTypeHandler> handler;
        ComPtr<IMFMediaType> type;
        descriptor_->GetMediaTypeHandler(&handler);
        handler->GetCurrentMediaType(&type);
        return Start(type.Get());
    }
    HRESULT hr = Stop();
    std::lock_guard lk(lock_);
    state_ = state;
    return hr;
}

IFACEMETHODIMP MediaStream::GetStreamState(MF_STREAM_STATE* state) {
    if (!state) return E_POINTER;
    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;
    *state = state_;
    return S_OK;
}

HRESULT MediaStream::Start(IMFMediaType* type) {
    {
        std::lock_guard lk(lock_);
        if (shutdown_) return MF_E_SHUTDOWN;
        UINT32 w = 0, h = 0, num = kFps, den = 1;
        MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &w, &h);
        MFGetAttributeRatio(type, MF_MT_FRAME_RATE, &num, &den);
        width_ = w;
        height_ = h;
        fps_ = den ? num / den : kFps;
        if (!fps_) fps_ = kFps;
        if (shm_) {
            InterlockedExchange(&shm_->requestedWidth, static_cast<LONG>(w));
            InterlockedExchange(&shm_->requestedHeight, static_cast<LONG>(h));
            InterlockedExchange(&shm_->requestedFps, static_cast<LONG>(fps_));
            if (state_ != MF_STREAM_STATE_RUNNING) InterlockedIncrement(&shm_->streaming);
        }
        state_ = MF_STREAM_STATE_RUNNING;
        startTime_ = MFGetSystemTime();
        queue_->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, nullptr);
    }
    if (!running_.exchange(true)) worker_ = std::thread(&MediaStream::Worker, this);
    return S_OK;
}

HRESULT MediaStream::Stop() {
    if (running_.exchange(false)) {
        SetEvent(wake_);
        if (worker_.joinable()) worker_.join();
    }
    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;
    if (state_ == MF_STREAM_STATE_RUNNING && shm_) InterlockedDecrement(&shm_->streaming);
    state_ = MF_STREAM_STATE_STOPPED;
    for (auto& t : tokens_) t.Reset();
    tokenHead_ = tokenCount_ = 0;
    return queue_->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr);
}

void MediaStream::Shutdown() {
    if (running_.exchange(false)) {
        SetEvent(wake_);
        if (worker_.joinable()) worker_.join();
    }
    std::lock_guard lk(lock_);
    if (shutdown_) return;
    if (state_ == MF_STREAM_STATE_RUNNING && shm_) InterlockedDecrement(&shm_->streaming);
    shutdown_ = true;
    queue_->Shutdown();
    for (auto& t : tokens_) t.Reset();
    if (wake_) CloseHandle(wake_);
    wake_ = nullptr;
}

// Paces delivery at the negotiated frame rate, answering queued RequestSample calls.
void MediaStream::Worker() {
    LARGE_INTEGER freq, next;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&next);
    while (running_) {
        next.QuadPart += freq.QuadPart / fps_;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        LONGLONG waitMs = (next.QuadPart - now.QuadPart) * 1000 / freq.QuadPart;
        if (waitMs < -100) next = now;  // fell far behind; resync
        if (waitMs > 0 && WaitForSingleObject(wake_, static_cast<DWORD>(waitMs)) == WAIT_OBJECT_0) break;

        ComPtr<IUnknown> token;
        {
            std::lock_guard lk(lock_);
            if (shutdown_ || state_ != MF_STREAM_STATE_RUNNING || tokenCount_ == 0) continue;
            token = tokens_[tokenHead_];
            tokens_[tokenHead_].Reset();
            tokenHead_ = (tokenHead_ + 1) % ARRAYSIZE(tokens_);
            --tokenCount_;
        }
        DeliverSample(token.Get());
    }
}

void MediaStream::FillFrame(uint8_t* dst) {
    ShmHeader* h = shm_;
    ULONGLONG now = GetTickCount64();
    if (h && now - static_cast<ULONGLONG>(h->hostHeartbeat) < kStaleMs) {
        for (int attempt = 0; attempt < 3; ++attempt) {
            LONG slot = h->latestSlot;
            if (slot < 0 || slot >= static_cast<LONG>(kSlotCount)) break;
            ShmSlot& s = h->slots[slot];
            LONG seq = s.seq;
            if (seq & 1) continue;
            if (s.width != width_ || s.height != height_) break;
            LARGE_INTEGER qpc, freq;
            QueryPerformanceCounter(&qpc);
            QueryPerformanceFrequency(&freq);
            if ((qpc.QuadPart - static_cast<LONGLONG>(s.timestampQpc)) * 1000 / freq.QuadPart > static_cast<LONGLONG>(kStaleMs))
                break;
            memcpy(dst, SlotData(h, slot), size_t(width_) * height_ * 3 / 2);
            MemoryBarrier();
            if (s.seq == seq) return;
        }
    }
    FillBars(dst, width_, height_);
}

HRESULT MediaStream::DeliverSample(IUnknown* token) {
    DWORD size = width_ * height_ * 3 / 2;
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = MFCreateMemoryBuffer(size, &buffer);
    if (FAILED(hr)) return hr;
    BYTE* p = nullptr;
    buffer->Lock(&p, nullptr, nullptr);
    FillFrame(p);
    buffer->Unlock();
    buffer->SetCurrentLength(size);

    ComPtr<IMFSample> sample;
    MFCreateSample(&sample);
    sample->AddBuffer(buffer.Get());
    sample->SetSampleTime(MFGetSystemTime());
    sample->SetSampleDuration(10'000'000LL / fps_);
    sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
    if (token) sample->SetUnknown(MFSampleExtension_Token, token);
    if (shm_) InterlockedExchange64(&shm_->sourceHeartbeat, static_cast<LONG64>(GetTickCount64()));

    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return queue_->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.Get());
}

// ---------------------------------------------------------------------------------------
// MediaSource

HRESULT MediaSource::RuntimeClassInitialize() {
    DefaultControls(fallbackControls_);
    LoadStateFile(fallbackControls_);
    shared_.Open();

    HRESULT hr = MFCreateEventQueue(&queue_);
    if (FAILED(hr)) return hr;
    if (FAILED(hr = MFCreateAttributes(&attributes_, 4))) return hr;
    if (FAILED(hr = Microsoft::WRL::MakeAndInitialize<MediaStream>(&stream_, this, shared_.header()))) return hr;
    IMFStreamDescriptor* sds[] = {stream_->descriptor()};
    if (FAILED(hr = MFCreatePresentationDescriptor(1, sds, &pd_))) return hr;
    return pd_->SelectStream(0);
}

MediaSource::~MediaSource() {
    Shutdown();
    shared_.Close();
}

IFACEMETHODIMP MediaSource::BeginGetEvent(IMFAsyncCallback* cb, IUnknown* state) {
    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return queue_->BeginGetEvent(cb, state);
}
IFACEMETHODIMP MediaSource::EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) {
    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return queue_->EndGetEvent(result, event);
}
IFACEMETHODIMP MediaSource::GetEvent(DWORD flags, IMFMediaEvent** event) {
    ComPtr<IMFMediaEventQueue> q;
    {
        std::lock_guard lk(lock_);
        if (shutdown_) return MF_E_SHUTDOWN;
        q = queue_;
    }
    return q->GetEvent(flags, event);
}
IFACEMETHODIMP MediaSource::QueueEvent(MediaEventType type, REFGUID ext, HRESULT status, const PROPVARIANT* pv) {
    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return queue_->QueueEventParamVar(type, ext, status, pv);
}

IFACEMETHODIMP MediaSource::CreatePresentationDescriptor(IMFPresentationDescriptor** pd) {
    if (!pd) return E_POINTER;
    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;

    // Each app that opens the camera starts here. Frame Server keeps this source alive
    // between apps, so re-point the default mode at the phone's current orientation.
    ShmHeader* shm = shared_.header();
    MF_STREAM_STATE state = MF_STREAM_STATE_STOPPED;
    stream_->GetStreamState(&state);
    if (shm && state != MF_STREAM_STATE_RUNNING) {
        ComPtr<IMFMediaTypeHandler> handler;
        ComPtr<IMFMediaType> current;
        UINT32 w = 0, h = 0;
        if (SUCCEEDED(stream_->descriptor()->GetMediaTypeHandler(&handler)) &&
            SUCCEEDED(handler->GetCurrentMediaType(&current)) &&
            SUCCEEDED(MFGetAttributeSize(current.Get(), MF_MT_FRAME_SIZE, &w, &h)) &&
            (h > w) != (shm->phonePortrait != 0)) {
            DWORD count = 0;
            handler->GetMediaTypeCount(&count);
            for (DWORD i = 0; i < count; ++i) {
                ComPtr<IMFMediaType> t;
                UINT32 tw = 0, th = 0;
                if (SUCCEEDED(handler->GetMediaTypeByIndex(i, &t)) &&
                    SUCCEEDED(MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &tw, &th)) && tw == h && th == w) {
                    handler->SetCurrentMediaType(t.Get());
                    break;
                }
            }
        }
    }
    return pd_->Clone(pd);
}

IFACEMETHODIMP MediaSource::GetCharacteristics(DWORD* characteristics) {
    if (!characteristics) return E_POINTER;
    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;
    *characteristics = MFMEDIASOURCE_IS_LIVE;
    return S_OK;
}

IFACEMETHODIMP MediaSource::Pause() { return MF_E_INVALID_STATE_TRANSITION; }

IFACEMETHODIMP MediaSource::Shutdown() {
    ComPtr<MediaStream> stream;
    {
        std::lock_guard lk(lock_);
        if (shutdown_) return MF_E_SHUTDOWN;
        shutdown_ = true;
        queue_->Shutdown();
        stream = stream_;
    }
    if (stream) stream->Shutdown();
    return S_OK;
}

IFACEMETHODIMP MediaSource::Start(IMFPresentationDescriptor* pd, const GUID* timeFormat, const PROPVARIANT* startPos) {
    if (!pd || !startPos) return E_INVALIDARG;
    if (timeFormat && *timeFormat != GUID_NULL) return MF_E_UNSUPPORTED_TIME_FORMAT;

    BOOL selected = FALSE;
    ComPtr<IMFStreamDescriptor> sd;
    HRESULT hr = pd->GetStreamDescriptorByIndex(0, &selected, &sd);
    if (FAILED(hr)) return hr;

    ComPtr<IMFMediaType> type;
    {
        ComPtr<IMFMediaTypeHandler> handler;
        sd->GetMediaTypeHandler(&handler);
        if (FAILED(hr = handler->GetCurrentMediaType(&type))) return hr;
    }

    {
        std::lock_guard lk(lock_);
        if (shutdown_) return MF_E_SHUTDOWN;
        if (selected) {
            ComPtr<IUnknown> unk;
            stream_.As(&unk);
            queue_->QueueEventParamUnk(streamActive_ ? MEUpdatedStream : MENewStream, GUID_NULL, S_OK, unk.Get());
            streamActive_ = true;
        }
    }
    if (selected && FAILED(hr = stream_->Start(type.Get()))) return hr;

    PROPVARIANT time;
    PropVariantInit(&time);
    time.vt = VT_I8;
    time.hVal.QuadPart = MFGetSystemTime();
    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return queue_->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, &time);
}

IFACEMETHODIMP MediaSource::Stop() {
    {
        std::lock_guard lk(lock_);
        if (shutdown_) return MF_E_SHUTDOWN;
    }
    stream_->Stop();
    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return queue_->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, nullptr);
}

IFACEMETHODIMP MediaSource::GetSourceAttributes(IMFAttributes** attributes) {
    if (!attributes) return E_POINTER;
    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return attributes_.CopyTo(attributes);
}

IFACEMETHODIMP MediaSource::GetStreamAttributes(DWORD streamId, IMFAttributes** attributes) {
    if (!attributes) return E_POINTER;
    if (streamId != 0) return MF_E_INVALIDSTREAMNUMBER;
    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return stream_->descriptor()->QueryInterface(IID_PPV_ARGS(attributes));
}

IFACEMETHODIMP MediaSource::SetD3DManager(IUnknown*) { return S_OK; }

IFACEMETHODIMP MediaSource::GetService(REFGUID, REFIID, LPVOID* object) {
    if (object) *object = nullptr;
    return MF_E_UNSUPPORTED_SERVICE;
}

// ---------------------------------------------------------------------------------------
// IKsControl: VIDEOPROCAMP and CAMERACONTROL, so apps and Windows Settings show the
// same sliders as for a UVC webcam. The two KS structs share one layout.

IFACEMETHODIMP MediaSource::KsProperty(PKSPROPERTY property, ULONG propertyLength, LPVOID data, ULONG dataLength,
                                       ULONG* bytesReturned) {
    if (!property || propertyLength < sizeof(KSPROPERTY) || !bytesReturned) return E_INVALIDARG;
    *bytesReturned = 0;

    uint32_t set;
    if (IsEqualGUID(property->Set, PROPSETID_VIDCAP_VIDEOPROCAMP)) set = 0;
    else if (IsEqualGUID(property->Set, PROPSETID_VIDCAP_CAMERACONTROL)) set = 1;
    else return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);

    std::lock_guard lk(lock_);
    if (shutdown_) return MF_E_SHUTDOWN;
    ShmHeader* shm = shared_.header();
    uint32_t id = CtlId(set, property->Id);
    ShmControl* c = nullptr;
    if (shm) c = FindControl(shm, id);
    else
        for (auto& fc : fallbackControls_)
            if (fc.id == id) c = &fc;
    if (!c || !(c->caps & kCapSupported)) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);

    const ULONG kAuto = KSPROPERTY_VIDEOPROCAMP_FLAGS_AUTO, kManual = KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
    ULONG capsFlags = ((c->caps & kCapAuto) ? kAuto : 0) | ((c->caps & kCapManual) ? kManual : 0);
    ULONG type = property->Flags & ~KSPROPERTY_TYPE_TOPOLOGY;

    if (type == KSPROPERTY_TYPE_GET) {
        if (dataLength < sizeof(KSPROPERTY_VIDEOPROCAMP_S)) {
            *bytesReturned = sizeof(KSPROPERTY_VIDEOPROCAMP_S);
            return HRESULT_FROM_WIN32(dataLength ? ERROR_INSUFFICIENT_BUFFER : ERROR_MORE_DATA);
        }
        auto out = static_cast<KSPROPERTY_VIDEOPROCAMP_S*>(data);
        out->Property = *property;
        out->Value = c->value;
        out->Flags = (c->flags & kCtlFlagAuto) ? kAuto : kManual;
        out->Capabilities = capsFlags;
        *bytesReturned = sizeof(KSPROPERTY_VIDEOPROCAMP_S);
        return S_OK;
    }

    if (type == KSPROPERTY_TYPE_SET) {
        const KSPROPERTY_VIDEOPROCAMP_S* in = nullptr;
        if (data && dataLength >= sizeof(KSPROPERTY_VIDEOPROCAMP_S)) in = static_cast<KSPROPERTY_VIDEOPROCAMP_S*>(data);
        else if (propertyLength >= sizeof(KSPROPERTY_VIDEOPROCAMP_S))
            in = reinterpret_cast<KSPROPERTY_VIDEOPROCAMP_S*>(property);
        else return E_INVALIDARG;
        bool autoMode = (in->Flags & kAuto) && (c->caps & kCapAuto);
        if (!autoMode && (in->Value < c->min || in->Value > c->max)) return E_INVALIDARG;
        if (!autoMode) c->value = in->Value;
        c->flags = autoMode ? kCtlFlagAuto : 0;
        if (shm) InterlockedIncrement(&shm->controlsSeq);
        return S_OK;
    }

    if (type == KSPROPERTY_TYPE_BASICSUPPORT || type == KSPROPERTY_TYPE_DEFAULTVALUES) {
        struct Range {
            KSPROPERTY_DESCRIPTION desc;
            KSPROPERTY_MEMBERSHEADER hdr;
            KSPROPERTY_STEPPING_LONG step;
        };
        struct Default {
            KSPROPERTY_DESCRIPTION desc;
            KSPROPERTY_MEMBERSHEADER hdr;
            LONG value;
        };
        bool basic = type == KSPROPERTY_TYPE_BASICSUPPORT;
        ULONG full = basic ? sizeof(Range) : sizeof(Default);

        KSPROPERTY_DESCRIPTION desc{};
        desc.AccessFlags = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT |
                           KSPROPERTY_TYPE_DEFAULTVALUES;
        desc.DescriptionSize = full;
        desc.PropTypeSet.Set = KSPROPTYPESETID_General;
        desc.PropTypeSet.Id = VT_I4;
        desc.MembersListCount = 1;

        if (dataLength == 0) {
            *bytesReturned = full;
            return HRESULT_FROM_WIN32(ERROR_MORE_DATA);
        }
        if (dataLength >= full) {
            if (basic) {
                Range r{desc};
                r.hdr.MembersFlags = KSPROPERTY_MEMBER_STEPPEDRANGES;
                r.hdr.MembersSize = sizeof(KSPROPERTY_STEPPING_LONG);
                r.hdr.MembersCount = 1;
                r.step.SteppingDelta = static_cast<ULONG>(c->step > 0 ? c->step : 1);
                r.step.Bounds.SignedMinimum = c->min;
                r.step.Bounds.SignedMaximum = c->max;
                memcpy(data, &r, sizeof(r));
            } else {
                Default d{desc};
                d.hdr.MembersFlags = KSPROPERTY_MEMBER_VALUES;
                d.hdr.MembersSize = sizeof(LONG);
                d.hdr.MembersCount = 1;
                d.hdr.Flags = KSPROPERTY_MEMBER_FLAG_DEFAULT;
                d.value = c->def;
                memcpy(data, &d, sizeof(d));
            }
            *bytesReturned = full;
        } else if (dataLength >= sizeof(KSPROPERTY_DESCRIPTION)) {
            memcpy(data, &desc, sizeof(desc));
            *bytesReturned = sizeof(desc);
        } else if (dataLength >= sizeof(ULONG)) {
            *static_cast<ULONG*>(data) = desc.AccessFlags;
            *bytesReturned = sizeof(ULONG);
        } else {
            return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
        }
        return S_OK;
    }
    return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
}

IFACEMETHODIMP MediaSource::KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG*) {
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

IFACEMETHODIMP MediaSource::KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG*) {
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

// ---------------------------------------------------------------------------------------
// Activate

HRESULT Activate::RuntimeClassInitialize() { return MFCreateAttributes(&attributes_, 1); }

IFACEMETHODIMP Activate::ActivateObject(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (!source_) {
        HRESULT hr = Microsoft::WRL::MakeAndInitialize<MediaSource>(&source_);
        if (FAILED(hr)) return hr;
    }
    return source_->QueryInterface(riid, ppv);
}

IFACEMETHODIMP Activate::ShutdownObject() {
    if (source_) source_->Shutdown();
    source_.Reset();
    return S_OK;
}

IFACEMETHODIMP Activate::DetachObject() {
    source_.Reset();
    return S_OK;
}

}  // namespace awc
