#pragma once
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <atomic>
#include <mutex>
#include <thread>

#include "../common/shm.h"

namespace awc {

using Microsoft::WRL::ComPtr;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;
using Microsoft::WRL::ClassicCom;

class MediaSource;

// Owns the Global shared-memory section shared with host.exe.
class SharedState {
public:
    bool Open();
    void Close();
    ShmHeader* header() const { return header_; }

private:
    HANDLE handle_ = nullptr;
    ShmHeader* header_ = nullptr;
};

class MediaStream : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFMediaStream2, IMFMediaStream, IMFMediaEventGenerator> {
public:
    HRESULT RuntimeClassInitialize(MediaSource* source, ShmHeader* shm);

    // IMFMediaEventGenerator
    IFACEMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* state) override;
    IFACEMETHODIMP EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) override;
    IFACEMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** event) override;
    IFACEMETHODIMP QueueEvent(MediaEventType type, REFGUID ext, HRESULT status, const PROPVARIANT* value) override;
    // IMFMediaStream
    IFACEMETHODIMP GetMediaSource(IMFMediaSource** source) override;
    IFACEMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** sd) override;
    IFACEMETHODIMP RequestSample(IUnknown* token) override;
    // IMFMediaStream2
    IFACEMETHODIMP SetStreamState(MF_STREAM_STATE state) override;
    IFACEMETHODIMP GetStreamState(MF_STREAM_STATE* state) override;

    HRESULT Start(IMFMediaType* type);
    HRESULT Stop();
    void Shutdown();
    IMFStreamDescriptor* descriptor() const { return descriptor_.Get(); }

private:
    void Worker();
    HRESULT DeliverSample(IUnknown* token);
    void FillFrame(uint8_t* dst);

    std::mutex lock_;
    ComPtr<IMFMediaEventQueue> queue_;
    ComPtr<IMFStreamDescriptor> descriptor_;
    MediaSource* source_ = nullptr;  // weak; the source outlives its streams' use
    ShmHeader* shm_ = nullptr;
    MF_STREAM_STATE state_ = MF_STREAM_STATE_STOPPED;
    bool shutdown_ = false;
    uint32_t width_ = 0, height_ = 0, fps_ = 30;
    LONGLONG startTime_ = 0;
    uint64_t frameIndex_ = 0;
    std::atomic<int> pendingRequests_{0};
    ComPtr<IUnknown> tokens_[16];
    int tokenHead_ = 0, tokenCount_ = 0;
    std::thread worker_;
    std::atomic<bool> running_{false};
    HANDLE wake_ = nullptr;
};

class MediaSource : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFMediaSourceEx, IMFMediaSource,
                                        IMFMediaEventGenerator, IMFGetService, IKsControl> {
public:
    HRESULT RuntimeClassInitialize();
    ~MediaSource();

    // IMFMediaEventGenerator
    IFACEMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* state) override;
    IFACEMETHODIMP EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) override;
    IFACEMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** event) override;
    IFACEMETHODIMP QueueEvent(MediaEventType type, REFGUID ext, HRESULT status, const PROPVARIANT* value) override;
    // IMFMediaSource
    IFACEMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** pd) override;
    IFACEMETHODIMP GetCharacteristics(DWORD* characteristics) override;
    IFACEMETHODIMP Pause() override;
    IFACEMETHODIMP Shutdown() override;
    IFACEMETHODIMP Start(IMFPresentationDescriptor* pd, const GUID* timeFormat, const PROPVARIANT* startPos) override;
    IFACEMETHODIMP Stop() override;
    // IMFMediaSourceEx
    IFACEMETHODIMP GetSourceAttributes(IMFAttributes** attributes) override;
    IFACEMETHODIMP GetStreamAttributes(DWORD streamId, IMFAttributes** attributes) override;
    IFACEMETHODIMP SetD3DManager(IUnknown* manager) override;
    // IMFGetService
    IFACEMETHODIMP GetService(REFGUID service, REFIID riid, LPVOID* object) override;
    // IKsControl
    IFACEMETHODIMP KsProperty(PKSPROPERTY property, ULONG propertyLength, LPVOID data, ULONG dataLength,
                              ULONG* bytesReturned) override;
    IFACEMETHODIMP KsMethod(PKSMETHOD method, ULONG methodLength, LPVOID data, ULONG dataLength,
                            ULONG* bytesReturned) override;
    IFACEMETHODIMP KsEvent(PKSEVENT event, ULONG eventLength, LPVOID data, ULONG dataLength,
                           ULONG* bytesReturned) override;

private:
    HRESULT CheckShutdown() const { return shutdown_ ? MF_E_SHUTDOWN : S_OK; }

    std::mutex lock_;
    ComPtr<IMFMediaEventQueue> queue_;
    ComPtr<IMFPresentationDescriptor> pd_;
    ComPtr<IMFAttributes> attributes_;
    ComPtr<MediaStream> stream_;
    SharedState shared_;
    ShmControl fallbackControls_[kControlCount];
    bool shutdown_ = false;
    bool streamActive_ = false;
};

// Frame Server activates the camera through IMFActivate.
class Activate : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFActivate, IMFAttributes> {
public:
    HRESULT RuntimeClassInitialize();

    IFACEMETHODIMP ActivateObject(REFIID riid, void** ppv) override;
    IFACEMETHODIMP ShutdownObject() override;
    IFACEMETHODIMP DetachObject() override;

    // IMFAttributes, forwarded to attributes_.
#define FWD(name, sig, args) \
    IFACEMETHODIMP name sig override { return attributes_->name args; }
    FWD(GetItem, (REFGUID k, PROPVARIANT* v), (k, v))
    FWD(GetItemType, (REFGUID k, MF_ATTRIBUTE_TYPE* t), (k, t))
    FWD(CompareItem, (REFGUID k, REFPROPVARIANT v, BOOL* r), (k, v, r))
    FWD(Compare, (IMFAttributes* a, MF_ATTRIBUTES_MATCH_TYPE m, BOOL* r), (a, m, r))
    FWD(GetUINT32, (REFGUID k, UINT32* v), (k, v))
    FWD(GetUINT64, (REFGUID k, UINT64* v), (k, v))
    FWD(GetDouble, (REFGUID k, double* v), (k, v))
    FWD(GetGUID, (REFGUID k, GUID* v), (k, v))
    FWD(GetStringLength, (REFGUID k, UINT32* v), (k, v))
    FWD(GetString, (REFGUID k, LPWSTR s, UINT32 n, UINT32* l), (k, s, n, l))
    FWD(GetAllocatedString, (REFGUID k, LPWSTR* s, UINT32* l), (k, s, l))
    FWD(GetBlobSize, (REFGUID k, UINT32* v), (k, v))
    FWD(GetBlob, (REFGUID k, UINT8* b, UINT32 n, UINT32* l), (k, b, n, l))
    FWD(GetAllocatedBlob, (REFGUID k, UINT8** b, UINT32* l), (k, b, l))
    FWD(GetUnknown, (REFGUID k, REFIID r, LPVOID* p), (k, r, p))
    FWD(SetItem, (REFGUID k, REFPROPVARIANT v), (k, v))
    FWD(DeleteItem, (REFGUID k), (k))
    FWD(DeleteAllItems, (), ())
    FWD(SetUINT32, (REFGUID k, UINT32 v), (k, v))
    FWD(SetUINT64, (REFGUID k, UINT64 v), (k, v))
    FWD(SetDouble, (REFGUID k, double v), (k, v))
    FWD(SetGUID, (REFGUID k, REFGUID v), (k, v))
    FWD(SetString, (REFGUID k, LPCWSTR v), (k, v))
    FWD(SetBlob, (REFGUID k, const UINT8* b, UINT32 n), (k, b, n))
    FWD(SetUnknown, (REFGUID k, IUnknown* u), (k, u))
    FWD(LockStore, (), ())
    FWD(UnlockStore, (), ())
    FWD(GetCount, (UINT32* c), (c))
    FWD(GetItemByIndex, (UINT32 i, GUID* k, PROPVARIANT* v), (i, k, v))
    FWD(CopyAllItems, (IMFAttributes* d), (d))
#undef FWD

private:
    ComPtr<IMFAttributes> attributes_;
    ComPtr<MediaSource> source_;
};

}  // namespace awc
