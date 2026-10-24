#pragma once
#include <guiddef.h>

namespace awc {

// CLSID of the virtual camera media source (vcam.dll).
// {7B1A6E2C-3F4D-4C8B-9E21-5A6D8F0B4C31}
constexpr GUID kVcamClsid = {0x7b1a6e2c, 0x3f4d, 0x4c8b, {0x9e, 0x21, 0x5a, 0x6d, 0x8f, 0x0b, 0x4c, 0x31}};
constexpr wchar_t kVcamClsidString[] = L"{7B1A6E2C-3F4D-4C8B-9E21-5A6D8F0B4C31}";
constexpr wchar_t kCameraName[] = L"Android Webcam";

}  // namespace awc
