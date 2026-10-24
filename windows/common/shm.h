// Shared memory between the virtual camera media source (runs in the Frame Server
// service, session 0) and the host app (user session). The media source creates the
// Global section because only it holds SeCreateGlobalPrivilege; the host opens it.
#pragma once
#include <windows.h>
#include <cstdint>
#include "protocol.h"

namespace awc {

constexpr wchar_t kShmName[] = L"Global\\AndroidWebcamShm";
constexpr uint32_t kShmMagic = 0x4D485341;  // "ASHM"
constexpr uint32_t kShmVersion = 3;
constexpr uint32_t kMaxWidth = 1920;
constexpr uint32_t kMaxHeight = 1080;
constexpr uint32_t kMaxPixels = kMaxWidth * kMaxHeight;   // also covers 1080x1920 portrait
constexpr uint32_t kSlotBytes = kMaxPixels * 3 / 2;  // NV12
constexpr uint32_t kSlotCount = 3;

// Persisted control table (caps + current values), shared by host and media source so
// the Settings page shows real ranges even before the host has attached.
constexpr wchar_t kStateDir[] = L"C:\\ProgramData\\AndroidWebcam";
constexpr wchar_t kStateFile[] = L"C:\\ProgramData\\AndroidWebcam\\controls.dat";

struct ShmControl {
    uint32_t id;
    int32_t min, max, step, def;
    uint32_t caps;   // ControlCapsFlags
    int32_t value;   // current value
    uint32_t flags;  // kCtlFlagAuto
};

struct ShmSlot {
    volatile LONG seq;  // odd while being written
    uint32_t width, height;
    uint32_t pad;
    uint64_t timestampQpc;
};

struct ShmHeader {
    uint32_t magic, version;
    // Written by the media source.
    volatile LONG requestedWidth, requestedHeight, requestedFps;
    volatile LONG streaming;         // number of started streams
    volatile LONG controlsSeq;       // bumped on every control SET
    volatile LONG64 sourceHeartbeat; // GetTickCount64() of the last delivered sample
    // Written by the host.
    volatile LONG64 hostHeartbeat;   // GetTickCount64() of the last host tick
    volatile LONG latestSlot;        // -1 = no frame yet
    volatile LONG64 frameCounter;
    volatile LONG capsSeq;           // bumped when the host updates control caps
    volatile LONG phonePortrait;     // 1 if the phone currently streams portrait video
    ShmControl controls[kControlCount];
    ShmSlot slots[kSlotCount];
};

constexpr size_t kShmDataOffset = (sizeof(ShmHeader) + 4095) & ~size_t(4095);
constexpr size_t kShmSize = kShmDataOffset + size_t(kSlotBytes) * kSlotCount;

inline uint8_t* SlotData(ShmHeader* h, uint32_t slot) {
    return reinterpret_cast<uint8_t*>(h) + kShmDataOffset + size_t(kSlotBytes) * slot;
}

inline ShmControl* FindControl(ShmHeader* h, uint32_t id) {
    for (auto& c : h->controls)
        if (c.id == id) return &c;
    return nullptr;
}

// Default table used before any phone has reported its capabilities.
inline void DefaultControls(ShmControl (&out)[kControlCount]) {
    for (uint32_t i = 0; i < kControlCount; ++i) {
        ShmControl& c = out[i];
        c = {};
        c.id = kAllControls[i];
        switch (c.id) {
            case kCtlBrightness: c = {c.id, -100, 100, 1, 0, kCapSupported | kCapManual, 0, 0}; break;
            case kCtlContrast: c = {c.id, 0, 200, 1, 100, kCapSupported | kCapManual, 100, 0}; break;
            case kCtlSaturation: c = {c.id, 0, 200, 1, 100, kCapSupported | kCapManual, 100, 0}; break;
            default: break;  // phone-side: unsupported until the phone says otherwise
        }
    }
}

}  // namespace awc

namespace awc {

// Reads the persisted control table (uint32 magic, uint32 count, ShmControl[count]),
// matching entries by id so files written by older builds still load.
inline bool LoadControlsFile(HANDLE f, ShmControl (&controls)[kControlCount]) {
    uint32_t hdr[2] = {};
    DWORD n = 0;
    if (!ReadFile(f, hdr, sizeof(hdr), &n, nullptr) || n != sizeof(hdr) || hdr[0] != kShmMagic || hdr[1] > 64)
        return false;
    for (uint32_t i = 0; i < hdr[1]; ++i) {
        ShmControl c;
        if (!ReadFile(f, &c, sizeof(c), &n, nullptr) || n != sizeof(c)) return false;
        for (auto& dst : controls)
            if (dst.id == c.id) dst = c;
    }
    return true;
}

}  // namespace awc
