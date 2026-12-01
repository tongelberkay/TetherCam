// Wire protocol between the Android app (TCP server) and the Windows host (client).
// Mirrored in android/app/src/main/java/dev/awc/webcam/Protocol.kt. All integers little-endian.
#pragma once
#include <cstdint>

namespace awc {

constexpr uint32_t kMagic = 0x31435741;  // "AWC1"
constexpr uint32_t kProtocolVersion = 1;
constexpr uint16_t kDefaultPort = 5555;

#pragma pack(push, 1)
struct MsgHeader {
    uint32_t magic;
    uint16_t type;
    uint16_t flags;
    uint32_t length;  // payload bytes following the header
};
#pragma pack(pop)
static_assert(sizeof(MsgHeader) == 12);

enum MsgType : uint16_t {
    kMsgHello = 1,   // phone -> pc: HelloPayload
    kMsgConfig = 2,  // phone -> pc: H.264 SPS/PPS (Annex-B)
    kMsgFrame = 3,   // phone -> pc: int64 ptsUs + Annex-B access unit
    kMsgCaps = 4,    // phone -> pc: uint32 count + ControlCap[count]
    kMsgCtrl = 5,    // pc -> phone: uint32 command + args
};

enum MsgFlags : uint16_t {
    kFlagKeyframe = 1,
};

#pragma pack(push, 1)
struct HelloPayload {
    uint32_t version;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    char model[64];  // NUL-terminated device name
};

struct ControlCap {
    uint32_t id;
    int32_t min, max, step, def;
    uint32_t caps;  // ControlCapsFlags
};
#pragma pack(pop)

enum CtrlCommand : uint32_t {
    kCmdSetControl = 1,    // uint32 id, int32 value, uint32 flags (kCtlFlagAuto)
    kCmdKeyframe = 2,      // no args
    kCmdConfigure = 3,     // uint32 width, uint32 height, uint32 fps
    kCmdStreamOn = 4,      // no args
    kCmdStreamOff = 5,     // no args
    kCmdSwitchCamera = 6,  // no args
    kCmdTorch = 7,         // uint32 on
    kCmdCenterStage = 8,   // uint32 on: keep faces framed by moving the crop
};

enum ControlCapsFlags : uint32_t {
    kCapSupported = 1,
    kCapAuto = 2,    // control has an automatic mode
    kCapManual = 4,  // control can be set manually
};

constexpr uint32_t kCtlFlagAuto = 1;

// Control ids encode the Windows KS property set and id so the virtual camera can map
// them 1:1: high 16 bits = set (0 = VIDEOPROCAMP, 1 = CAMERACONTROL), low = KSPROPERTY id.
constexpr uint32_t CtlId(uint32_t set, uint32_t prop) { return (set << 16) | prop; }

enum ControlId : uint32_t {
    kCtlBrightness = CtlId(0, 0),    // host-side LUT
    kCtlContrast = CtlId(0, 1),      // host-side LUT
    kCtlSaturation = CtlId(0, 3),    // host-side LUT
    kCtlSharpness = CtlId(0, 4),     // phone EDGE_MODE
    kCtlWhiteBalance = CtlId(0, 7),  // phone AWB presets (Kelvin)
    kCtlPowerline = CtlId(0, 13),    // phone AE antibanding
    kCtlPan = CtlId(1, 0),           // phone crop offset
    kCtlTilt = CtlId(1, 1),          // phone crop offset
    kCtlRoll = CtlId(1, 2),          // phone: extra rotation, 0..3 x 90°
    kCtlZoom = CtlId(1, 3),          // phone crop region
    kCtlExposure = CtlId(1, 4),      // phone AE compensation
    kCtlFocus = CtlId(1, 6),         // phone manual focus distance
};

constexpr uint32_t kAllControls[] = {
    kCtlBrightness, kCtlContrast, kCtlSaturation, kCtlSharpness, kCtlWhiteBalance, kCtlPowerline,
    kCtlPan,        kCtlTilt,     kCtlRoll,       kCtlZoom,      kCtlExposure,  kCtlFocus,
};
constexpr uint32_t kControlCount = sizeof(kAllControls) / sizeof(kAllControls[0]);

inline bool IsHostSideControl(uint32_t id) {
    return id == kCtlBrightness || id == kCtlContrast || id == kCtlSaturation;
}

}  // namespace awc
