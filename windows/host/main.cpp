// Tethercam host: connects to the Android app, decodes H.264 and feeds the virtual camera
// through shared memory. Runs as a tray app; also installs/removes the virtual camera.
//
//   tethercam.exe install          register "Android Webcam" with Windows (run once)
//   tethercam.exe uninstall        remove it
//   tethercam.exe [--usb]          stream over USB (adb forward)
//   tethercam.exe --wifi <ip>      stream over Wi-Fi
//   options: --port <n>, --fit (letterbox instead of cropping to fill), --dump <file>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mfapi.h>
#include <mfvirtualcamera.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../common/ids.h"
#include "../common/protocol.h"
#include "../common/shm.h"
#include "decoder.h"
#include "tray.h"

using namespace awc;
using Microsoft::WRL::ComPtr;

namespace {

std::atomic<bool> g_quit{false};
FILE* g_logFile = nullptr;   // %LOCALAPPDATA%\Tethercam\tethercam.log
bool g_hasConsole = false;   // launched from a terminal
std::wstring g_logPath;
std::mutex g_logLock;

void Log(const char* fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::lock_guard lk(g_logLock);
    for (FILE* f : {g_hasConsole ? stdout : nullptr, g_logFile})
        if (f) {
            fprintf(f, "[%02d:%02d:%02d] %s\n", t.wHour, t.wMinute, t.wSecond, line);
            fflush(f);
        }
}

// Phone status shown in the tray.
std::atomic<bool> g_connected{false};
std::atomic<bool> g_torch{false};
std::atomic<bool> g_centerStage{false};
std::atomic<uint64_t> g_lastFrameTick{0};
std::mutex g_statusLock;
std::wstring g_phoneDesc;  // "SM-G610F 1920x1080"

// ---------------------------------------------------------------------------------------
// Virtual camera registration

HRESULT CreateVcam(ComPtr<IMFVirtualCamera>& cam) {
    return MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource, MFVirtualCameraLifetime_System,
                                 MFVirtualCameraAccess_CurrentUser, kCameraName, kVcamClsidString, nullptr, 0, &cam);
}

int Install() {
    ComPtr<IMFVirtualCamera> cam;
    HRESULT hr = CreateVcam(cam);
    if (SUCCEEDED(hr)) hr = cam->Start(nullptr);
    if (cam) cam->Shutdown();
    if (FAILED(hr)) {
        Log("install failed: 0x%08lx (is vcam.dll registered with regsvr32?)", hr);
        return 1;
    }
    Log("virtual camera \"Android Webcam\" installed");
    return 0;
}

int Uninstall() {
    ComPtr<IMFVirtualCamera> cam;
    HRESULT hr = CreateVcam(cam);
    if (SUCCEEDED(hr)) hr = cam->Remove();
    if (FAILED(hr)) {
        Log("uninstall failed: 0x%08lx", hr);
        return 1;
    }
    Log("virtual camera removed");
    return 0;
}

// ---------------------------------------------------------------------------------------
// Control table: local copy, persisted to disk and mirrored into shared memory.

std::mutex g_lock;  // guards everything below
ShmControl g_controls[kControlCount];
ShmHeader* g_shm = nullptr;
HANDLE g_shmHandle = nullptr;
SOCKET g_sock = INVALID_SOCKET;
LONG g_phonePortrait = 0;
LONG g_lastControlsSeq = -1;

struct StateFile {
    uint32_t magic, count;
    ShmControl controls[kControlCount];
};

void LoadState() {
    DefaultControls(g_controls);
    HANDLE f = CreateFileW(kStateFile, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    LoadControlsFile(f, g_controls);
    CloseHandle(f);
}

void SaveState() {
    CreateDirectoryW(kStateDir, nullptr);
    StateFile s{kShmMagic, kControlCount, {}};
    memcpy(s.controls, g_controls, sizeof(g_controls));
    HANDLE f = CreateFileW(kStateFile, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD n = 0;
    WriteFile(f, &s, sizeof(s), &n, nullptr);
    CloseHandle(f);
}

ShmControl* LocalControl(uint32_t id) {
    for (auto& c : g_controls)
        if (c.id == id) return &c;
    return nullptr;
}

void PublishCaps() {
    if (!g_shm) return;
    memcpy(g_shm->controls, g_controls, sizeof(g_controls));
    InterlockedIncrement(&g_shm->capsSeq);
}

// ---------------------------------------------------------------------------------------
// Network

bool SendAll(SOCKET s, const void* data, int len) {
    auto p = static_cast<const char*>(data);
    while (len > 0) {
        int n = send(s, p, len, 0);
        if (n <= 0) return false;
        p += n;
        len -= n;
    }
    return true;
}

void SendCtrl(std::initializer_list<uint32_t> words) {
    if (g_sock == INVALID_SOCKET) return;
    std::vector<uint32_t> payload(words);
    MsgHeader h{kMagic, kMsgCtrl, 0, static_cast<uint32_t>(payload.size() * 4)};
    SendAll(g_sock, &h, sizeof(h));
    SendAll(g_sock, payload.data(), static_cast<int>(payload.size() * 4));
}

void SendPhoneControls() {
    for (auto& c : g_controls)
        if ((c.caps & kCapSupported) && !IsHostSideControl(c.id))
            SendCtrl({kCmdSetControl, c.id, static_cast<uint32_t>(c.value), c.flags});
}

bool RecvAll(SOCKET s, void* data, int len) {
    auto p = static_cast<char*>(data);
    while (len > 0) {
        int n = recv(s, p, len, 0);
        if (n <= 0) return false;
        p += n;
        len -= n;
    }
    return true;
}

std::wstring FindAdb() {
    wchar_t path[MAX_PATH];
    if (SearchPathW(nullptr, L"adb.exe", nullptr, MAX_PATH, path, nullptr)) return path;
    wchar_t* local = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
        std::wstring p = std::wstring(local) + L"\\Android\\Sdk\\platform-tools\\adb.exe";
        CoTaskMemFree(local);
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
    }
    return {};
}

const std::wstring& AdbPath() {
    static const std::wstring adb = FindAdb();
    return adb;
}

// Runs `adb <args>` hidden and returns its exit code (-1 if adb couldn't run).
// Runs `adb <args>` hidden and returns its exit code (-1 if adb couldn't run). With `out`,
// also captures stdout+stderr.
int RunAdb(const std::wstring& args, std::string* out = nullptr, DWORD timeoutMs = 15000) {
    if (AdbPath().empty()) return -1;
    std::wstring cmd = L"\"" + AdbPath() + L"\" " + args;
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    HANDLE readPipe = nullptr, writePipe = nullptr;
    if (out) {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) return -1;
        SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
        si.dwFlags |= STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = writePipe;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    }
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, out != nullptr, CREATE_NO_WINDOW, nullptr, nullptr,
                             &si, &pi);
    if (writePipe) CloseHandle(writePipe);
    if (!ok) {
        if (readPipe) CloseHandle(readPipe);
        return -1;
    }
    if (out) {
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(readPipe, buf, sizeof(buf), &n, nullptr) && n) out->append(buf, n);
        CloseHandle(readPipe);
    }
    WaitForSingleObject(pi.hProcess, timeoutMs);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return static_cast<int>(code);
}

// --- Phone app installation: the APK ships next to tethercam.exe (tethercam.apk). ---------

std::wstring ApkPath() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring p = exe;
    return p.substr(0, p.find_last_of(L'\\') + 1) + L"tethercam.apk";
}

// True when an adb device is connected and dev.awc.webcam isn't installed on it, or is older
// than the APK shipped with this build (CI stamps both with the same versionCode).
std::atomic<bool> g_appMissing{false};
std::atomic<bool> g_appOutdated{false};
std::atomic<bool> g_installing{false};

void CheckPhoneApp() {
    std::string state, path;
    bool device = RunAdb(L"get-state", &state) == 0 && state.find("device") != std::string::npos;
    if (!device) {
        g_appMissing = g_appOutdated = false;
        return;
    }
    RunAdb(L"shell pm path dev.awc.webcam", &path);  // exit codes are unreliable before Android 7
    g_appMissing = path.find("package:") == std::string::npos;
    bool outdated = false;
    if (!g_appMissing && PHONE_APP_VERSION > 0) {
        std::string info;
        RunAdb(L"shell dumpsys package dev.awc.webcam", &info);
        size_t at = info.find("versionCode=");
        if (at != std::string::npos) outdated = strtol(info.c_str() + at + 12, nullptr, 10) < PHONE_APP_VERSION;
    }
    g_appOutdated = outdated;
}

bool AdbForward(uint16_t port) {
    if (AdbPath().empty()) {
        static bool warned = false;
        if (!warned) Log("adb.exe not found in PATH or Android SDK");
        warned = true;
        return false;
    }
    return RunAdb(L"forward tcp:" + std::to_wstring(port) + L" tcp:" + std::to_wstring(port)) == 0;
}

// Phone actions from the tray run on a worker thread so the menu never blocks.
void AdbAsync(const char* what, std::vector<std::wstring> commands) {
    std::thread([what, commands = std::move(commands)] {
        for (auto& c : commands)
            if (RunAdb(c) == 0) {
                Log("%s: done", what);
                return;
            }
        Log("%s: failed (is the phone connected with USB debugging on?)", what);
    }).detach();
}

// `adb install` streams the APK to the phone (no temp copy on the device, Android 7+). -g grants
// the camera permission up front. An app signed with another key (e.g. a local build) can't be
// updated in place, so that one is removed first.
void StartPhoneApp();
void InstallPhoneApp() {
    if (g_installing.exchange(true)) return;
    std::thread([] {
        bool wasRunning = g_connected;
        Log("installing the phone app...");
        std::wstring install = L"install -r -g \"" + ApkPath() + L"\"";
        std::string out;
        int code = RunAdb(install, &out, 180000);
        if (out.find("INSTALL_FAILED_UPDATE_INCOMPATIBLE") != std::string::npos ||
            out.find("INSTALL_FAILED_VERSION_DOWNGRADE") != std::string::npos) {
            Log("removing the old phone app first");
            RunAdb(L"uninstall dev.awc.webcam");
            out.clear();
            code = RunAdb(install, &out, 180000);
        }
        if (code == 0 && out.find("Success") != std::string::npos) {
            Log("phone app installed");
            if (wasRunning) StartPhoneApp();  // installing stopped the old one
        } else {
            Log("phone app install failed: %s", out.c_str());
        }
        CheckPhoneApp();
        g_installing = false;
    }).detach();
}

// Polls whether the connected phone has the app, so the tray can offer to install it.
void PhoneAppWatch() {
    if (GetFileAttributesW(ApkPath().c_str()) == INVALID_FILE_ATTRIBUTES) return;  // no bundled APK
    bool checkedConnected = false;
    while (!g_quit) {
        if (!g_installing && !g_connected) CheckPhoneApp();
        else if (g_connected) g_appMissing = false;  // it's talking to us, so it's installed
        // Check the version once per connection too, so an app that's already running gets flagged.
        if (g_connected && !checkedConnected && !g_installing) CheckPhoneApp();
        checkedConnected = g_connected;
        for (int i = 0; i < 25 && !g_quit; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

// ---------------------------------------------------------------------------------------
// Frame processing: letterbox-scale NV12 into the shared memory slot and apply the
// host-side brightness/contrast/saturation controls.

uint8_t g_lutY[256], g_lutUV[256];
int g_lutKey[3] = {INT32_MIN, INT32_MIN, INT32_MIN};

void UpdateLuts() {
    int b = LocalControl(kCtlBrightness)->value;
    int c = LocalControl(kCtlContrast)->value;
    int s = LocalControl(kCtlSaturation)->value;
    if (b == g_lutKey[0] && c == g_lutKey[1] && s == g_lutKey[2]) return;
    g_lutKey[0] = b;
    g_lutKey[1] = c;
    g_lutKey[2] = s;
    for (int i = 0; i < 256; ++i) {
        int y = (i - 128) * c / 100 + 128 + b * 128 / 100;
        int uv = (i - 128) * s / 100 + 128;
        g_lutY[i] = static_cast<uint8_t>(y < 0 ? 0 : y > 255 ? 255 : y);
        g_lutUV[i] = static_cast<uint8_t>(uv < 0 ? 0 : uv > 255 ? 255 : uv);
    }
}

bool g_fit = false;  // --fit: letterbox instead of crop-to-fill

void ScaleNv12(const Nv12View& src, uint8_t* dst, uint32_t dw, uint32_t dh) {
    // Source rect (crop-to-fill) and destination rect (letterbox), even-aligned for chroma.
    uint32_t sx0 = 0, sy0 = 0, sw = src.width, sh = src.height;
    uint32_t fw = dw, fh = dh;
    bool srcWider = uint64_t(src.width) * dh > uint64_t(src.height) * dw;
    if (g_fit) {
        if (srcWider) fh = uint32_t(uint64_t(dw) * src.height / src.width);
        else fw = uint32_t(uint64_t(dh) * src.width / src.height);
    } else {
        if (srcWider) sw = uint32_t(uint64_t(src.height) * dw / dh);
        else sh = uint32_t(uint64_t(src.width) * dh / dw);
        sx0 = ((src.width - sw) / 2) & ~1u;
        sy0 = ((src.height - sh) / 2) & ~1u;
    }
    sw &= ~1u;
    sh &= ~1u;
    fw &= ~1u;
    fh &= ~1u;
    uint32_t ox = ((dw - fw) / 2) & ~1u, oy = ((dh - fh) / 2) & ~1u;

    uint8_t* dy = dst;
    uint8_t* duv = dst + size_t(dw) * dh;
    if (fw != dw || fh != dh) {
        memset(dy, 16, size_t(dw) * dh);
        memset(duv, 128, size_t(dw) * dh / 2);
    }

    static std::vector<uint32_t> xmap;
    xmap.resize(fw);
    for (uint32_t x = 0; x < fw; ++x) xmap[x] = sx0 + uint32_t(uint64_t(x) * sw / fw);

    for (uint32_t y = 0; y < fh; ++y) {
        const uint8_t* sr = src.y + size_t(src.pitch) * (sy0 + uint64_t(y) * sh / fh);
        uint8_t* dr = dy + size_t(dw) * (y + oy) + ox;
        for (uint32_t x = 0; x < fw; ++x) dr[x] = g_lutY[sr[xmap[x]]];
    }
    for (uint32_t y = 0; y < fh / 2; ++y) {
        const uint8_t* sr = src.uv + size_t(src.pitch) * (sy0 / 2 + uint64_t(y) * (sh / 2) / (fh / 2));
        uint8_t* dr = duv + size_t(dw) * (y + oy / 2) + ox;
        for (uint32_t x = 0; x < fw / 2; ++x) {
            uint32_t sx = (xmap[x * 2] & ~1u);
            dr[x * 2] = g_lutUV[sr[sx]];
            dr[x * 2 + 1] = g_lutUV[sr[sx + 1]];
        }
    }
}


void PublishFrame(const Nv12View& v) {
    std::lock_guard lk(g_lock);
    if (!g_shm || v.width == 0 || v.height == 0) return;
    uint32_t w = static_cast<uint32_t>(g_shm->requestedWidth);
    uint32_t h = static_cast<uint32_t>(g_shm->requestedHeight);
    if (w == 0 || h == 0 || w * h > kMaxPixels) return;
    UpdateLuts();

    LONG latest = g_shm->latestSlot;
    uint32_t slot = latest < 0 ? 0 : (latest + 1) % kSlotCount;
    ShmSlot& s = g_shm->slots[slot];
    InterlockedIncrement(&s.seq);  // odd: writing
    ScaleNv12(v, SlotData(g_shm, slot), w, h);
    s.width = w;
    s.height = h;
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    s.timestampQpc = qpc.QuadPart;
    InterlockedIncrement(&s.seq);  // even: done
    InterlockedExchange(&g_shm->latestSlot, static_cast<LONG>(slot));
    InterlockedIncrement64(&g_shm->frameCounter);
}

// ---------------------------------------------------------------------------------------

struct Options {
    bool usb = true;
    std::string ip = "127.0.0.1";
    uint16_t port = kDefaultPort;
    std::wstring dump;  // --dump <file>: record raw phone messages for offline debugging
};

void HandleCaps(const uint8_t* p, uint32_t len) {
    if (len < 4) return;
    uint32_t n = *reinterpret_cast<const uint32_t*>(p);
    if (len < 4 + n * sizeof(ControlCap)) return;
    auto caps = reinterpret_cast<const ControlCap*>(p + 4);

    std::lock_guard lk(g_lock);
    for (auto& c : g_controls) {
        if (IsHostSideControl(c.id)) continue;
        const ControlCap* cap = nullptr;
        for (uint32_t i = 0; i < n; ++i)
            if (caps[i].id == c.id) cap = &caps[i];
        bool wasSupported = c.caps & kCapSupported;
        if (!cap) {
            c.caps = 0;
            continue;
        }
        bool rangeChanged = c.min != cap->min || c.max != cap->max;
        c.min = cap->min;
        c.max = cap->max;
        c.step = cap->step ? cap->step : 1;
        c.def = cap->def;
        c.caps = cap->caps;
        if (!wasSupported || rangeChanged || c.value < c.min || c.value > c.max) {
            c.value = c.def;
            c.flags = (c.caps & kCapAuto) ? kCtlFlagAuto : 0;
        }
    }
    PublishCaps();
    SaveState();
    SendPhoneControls();
}

// True if the Annex-B buffer contains an IDR slice (NAL type 5).
bool ContainsIdr(const uint8_t* p, size_t n) {
    for (size_t i = 0; i + 3 < n; ++i)
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && (p[i + 3] & 0x1f) == 5) return true;
    return false;
}

// Lists the NAL unit types in an Annex-B buffer, e.g. " 7 8 5", for diagnostics.
std::string NalTypes(const uint8_t* p, size_t n) {
    std::string s;
    for (size_t i = 0; i + 3 < n && s.size() < 60; ++i)
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) s += " " + std::to_string(p[i + 3] & 0x1f);
    return s;
}

void NetworkLoop(const Options& opt) {
    H264Decoder decoder;
    FILE* dump = opt.dump.empty() ? nullptr : _wfopen(opt.dump.c_str(), L"wb");
    std::vector<uint8_t> payload, config;
    bool needKeyframe = true;

    while (!g_quit) {
        if (opt.usb && !AdbForward(opt.port)) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            continue;
        }
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(opt.port);
        inet_pton(AF_INET, opt.ip.c_str(), &addr.sin_addr);
        BOOL nodelay = TRUE;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&nodelay), sizeof(nodelay));
        int rcvbuf = 4 << 20;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&rcvbuf), sizeof(rcvbuf));
        if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            closesocket(s);
            std::this_thread::sleep_for(std::chrono::seconds(1));
            continue;
        }

        // adb forward accepts the TCP connection even when the app isn't listening, so
        // a connection only counts once the phone sends something.
        {
            std::lock_guard lk(g_lock);
            g_sock = s;
            uint32_t w = g_shm && g_shm->requestedWidth ? g_shm->requestedWidth : 1920;
            uint32_t h = g_shm && g_shm->requestedHeight ? g_shm->requestedHeight : 1080;
            uint32_t fps = g_shm && g_shm->requestedFps ? g_shm->requestedFps : 30;
            SendCtrl({kCmdConfigure, w, h, fps});
            SendCtrl({(g_shm && g_shm->streaming > 0) ? kCmdStreamOn : kCmdStreamOff});
        }
        bool announced = false;
        int failStreak = 0;
        struct {
            ULONGLONG since;
            uint32_t received, skipped, decoded;
        } stats{GetTickCount64()};

        decoder.Init();
        needKeyframe = true;
        config.clear();
        for (;;) {
            MsgHeader h;
            if (!RecvAll(s, &h, sizeof(h)) || h.magic != kMagic || h.length > (16u << 20)) break;
            payload.resize(h.length);
            if (h.length && !RecvAll(s, payload.data(), static_cast<int>(h.length))) break;
            if (dump) {
                fwrite(&h, sizeof(h), 1, dump);
                fwrite(payload.data(), 1, payload.size(), dump);
                fflush(dump);
            }
            if (!announced) {
                Log("phone connected");
                announced = true;
                g_connected = true;
                std::lock_guard lk(g_lock);
                if (g_torch) SendCtrl({kCmdTorch, 1});
                if (g_centerStage) SendCtrl({kCmdCenterStage, 1});
            }

            switch (h.type) {
                case kMsgHello:
                    if (h.length >= sizeof(HelloPayload)) {
                        auto hello = reinterpret_cast<HelloPayload*>(payload.data());
                        hello->model[63] = 0;
                        Log("streaming from %s: %ux%u @ %u fps", hello->model, hello->width, hello->height, hello->fps);
                        {
                            wchar_t model[64];
                            MultiByteToWideChar(CP_UTF8, 0, hello->model, -1, model, 64);
                            std::lock_guard sl(g_statusLock);
                            g_phoneDesc = std::wstring(model) + L" " + std::to_wstring(hello->width) + L"x" + std::to_wstring(hello->height);
                        }
                        std::lock_guard lk(g_lock);
                        g_phonePortrait = hello->height > hello->width;
                        if (g_shm) InterlockedExchange(&g_shm->phonePortrait, g_phonePortrait);
                    }
                    break;
                case kMsgCaps:
                    HandleCaps(payload.data(), h.length);
                    break;
                case kMsgConfig:
                    config = payload;
                    decoder.Init();
                    needKeyframe = true;
                    break;
                case kMsgFrame: {
                    if (h.length < 8) break;
                    ++stats.received;
                    if (GetTickCount64() - stats.since > 5000) {
                        Log("frames: received %u, skipped %u, decoded %u", stats.received, stats.skipped, stats.decoded);
                        stats = {GetTickCount64()};
                    }
                    // Some encoders (older Exynos) don't set the keyframe flag; trust the bitstream.
                    bool key = (h.flags & kFlagKeyframe) || ContainsIdr(payload.data() + 8, h.length - 8);
                    if (needKeyframe && !key) {
                        ++stats.skipped;
                        if (stats.skipped % 30 == 1) {
                            std::lock_guard lk(g_lock);
                            SendCtrl({kCmdKeyframe});
                        }
                        break;
                    }
                    int64_t pts = *reinterpret_cast<int64_t*>(payload.data());
                    std::vector<uint8_t> au;
                    if (key) au = config;  // prepend SPS/PPS so the decoder can (re)start anywhere
                    au.insert(au.end(), payload.begin() + 8, payload.end());
                    HRESULT hr = decoder.Decode(au.data(), au.size(), pts, [&](const Nv12View& v) {
                        ++stats.decoded;
                        g_lastFrameTick = GetTickCount64();
                        PublishFrame(v);
                    });
                    needKeyframe = false;
                    // The MS decoder recovers from isolated errors by itself; only reset it when
                    // it is clearly stuck, so we don't throw away a working reference chain.
                    failStreak = SUCCEEDED(hr) ? 0 : failStreak + 1;
                    if (failStreak == 1 || failStreak == 30)
                        Log("decode error 0x%08lx in %s (key=%d, au=%zu bytes, NALs:%s)", hr, decoder.lastStage, key,
                            au.size(), NalTypes(au.data(), au.size()).c_str());
                    if (failStreak >= 30) {
                        failStreak = 0;
                        decoder.Init();
                        needKeyframe = true;
                        std::lock_guard lk(g_lock);
                        SendCtrl({kCmdKeyframe});
                    }
                    break;
                }
            }
        }
        {
            std::lock_guard lk(g_lock);
            g_sock = INVALID_SOCKET;
        }
        closesocket(s);
        g_connected = false;
        if (announced) Log("phone disconnected");
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

// Attaches to the media source's shared memory, forwards control changes and stream
// on/off/resolution requests to the phone.
// What happens to the phone app while no Windows app uses the camera. The phone camera is
// always released after a few seconds; "stop app" additionally stops the phone app over adb
// and starts it again when the camera is wanted. Saved in HKCU\Software\Tethercam.
enum IdleAction : DWORD { kIdleStandby = 0, kIdleStopApp = 1 };
std::atomic<DWORD> g_idleAction{kIdleStandby};
bool g_usb = true;
constexpr ULONGLONG kStopAppAfterMs = 30000;

void LoadIdleAction() {
    DWORD v = 0, size = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Tethercam", L"IdleAction", RRF_RT_REG_DWORD, nullptr, &v, &size) ==
        ERROR_SUCCESS)
        g_idleAction = v == kIdleStopApp ? kIdleStopApp : kIdleStandby;
}

void SaveIdleAction(IdleAction a) {
    g_idleAction = a;
    DWORD v = a;
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Tethercam", L"IdleAction", REG_DWORD, &v, sizeof(v));
}

void StartPhoneApp() {
    AdbAsync("start phone app", {L"shell am start -n dev.awc.webcam/.MainActivity -a dev.awc.webcam.START"});
}

void StopPhoneApp() {
    AdbAsync("stop phone app", {L"shell am start -n dev.awc.webcam/.MainActivity -a dev.awc.webcam.STOP"});
}

void ShmLoop() {
    LONG lastStreaming = -1, lastW = 0, lastH = 0, lastFps = 0;
    ULONGLONG idleSince = 0;
    SOCKET lastSock = INVALID_SOCKET;
    ULONGLONG idleFrom = 0, wantedFrom = 0, lastStartTry = 0;  // for kIdleStopApp
    bool appStopped = false;

    while (!g_quit) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::lock_guard lk(g_lock);

        if (!g_shm) {
            g_shmHandle = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, kShmName);
            if (!g_shmHandle) continue;
            g_shm = static_cast<ShmHeader*>(MapViewOfFile(g_shmHandle, FILE_MAP_ALL_ACCESS, 0, 0, kShmSize));
            if (!g_shm || g_shm->magic != kShmMagic || g_shm->version != kShmVersion) {
                if (g_shm) UnmapViewOfFile(g_shm);
                CloseHandle(g_shmHandle);
                g_shm = nullptr;
                g_shmHandle = nullptr;
                continue;
            }
            Log("virtual camera opened by an application");
            // Values set by apps before we attached win; our caps are fresher.
            for (auto& c : g_controls)
                if (auto sc = FindControl(g_shm, c.id)) {
                    c.value = sc->value;
                    c.flags = sc->flags;
                }
            g_lastControlsSeq = g_shm->controlsSeq;
            InterlockedExchange(&g_shm->phonePortrait, g_phonePortrait);
            PublishCaps();
            SendPhoneControls();
            lastStreaming = -1;
            lastW = lastH = lastFps = 0;
        }

        InterlockedExchange64(&g_shm->hostHeartbeat, static_cast<LONG64>(GetTickCount64()));

        // We keep the mapping open for good: holding the handle keeps the section alive,
        // so the media source re-attaches to the same one on its next activation.
        if (g_shm->controlsSeq != g_lastControlsSeq) {
            g_lastControlsSeq = g_shm->controlsSeq;
            bool changed = false;
            for (auto& c : g_controls) {
                auto sc = FindControl(g_shm, c.id);
                if (!sc || (sc->value == c.value && sc->flags == c.flags)) continue;
                c.value = sc->value;
                c.flags = sc->flags;
                changed = true;
                if (!IsHostSideControl(c.id)) SendCtrl({kCmdSetControl, c.id, static_cast<uint32_t>(c.value), c.flags});
            }
            if (changed) SaveState();
        }

        bool newSock = g_sock != lastSock;
        lastSock = g_sock;
        // A crashed Frame Server leaves streaming > 0; trust it only while samples flow.
        LONG streaming = g_shm->streaming > 0 && GetTickCount64() - g_shm->sourceHeartbeat < 3000 ? 1 : 0;
        if (g_shm->requestedWidth != lastW || g_shm->requestedHeight != lastH || g_shm->requestedFps != lastFps ||
            newSock) {
            lastW = g_shm->requestedWidth;
            lastH = g_shm->requestedHeight;
            lastFps = g_shm->requestedFps;
            if (lastW && lastH)
                SendCtrl({kCmdConfigure, static_cast<uint32_t>(lastW), static_cast<uint32_t>(lastH),
                          static_cast<uint32_t>(lastFps ? lastFps : 30)});
        }
        if (streaming) {
            idleSince = 0;
            if (lastStreaming != 1 || newSock) {
                SendCtrl({kCmdStreamOn});
                lastStreaming = 1;
            }
        } else if (lastStreaming != 0 || newSock) {
            // Give apps a few seconds to reopen before turning the phone camera off.
            if (!idleSince) idleSince = GetTickCount64();
            if (GetTickCount64() - idleSince > 3000) {
                SendCtrl({kCmdStreamOff});
                lastStreaming = 0;
            }
        }

        if (g_idleAction == kIdleStopApp && g_usb && !AdbPath().empty()) {
            ULONGLONG now = GetTickCount64();
            if (streaming) {
                idleFrom = 0;
                if (!wantedFrom) wantedFrom = now;
                // Camera wanted but the phone app is stopped (or hasn't connected within 5 s): start it,
                // retrying every 10 s.
                if ((appStopped || (!g_connected && now - wantedFrom > 5000)) && now - lastStartTry > 10000) {
                    lastStartTry = now;
                    appStopped = false;
                    Log("camera opened: starting the phone app");
                    StartPhoneApp();
                }
            } else {
                wantedFrom = 0;
                if (!idleFrom) idleFrom = now;
                if (!appStopped && g_connected && now - idleFrom > kStopAppAfterMs) {
                    appStopped = true;
                    Log("camera idle for %llu s: stopping the phone app", kStopAppAfterMs / 1000);
                    StopPhoneApp();
                }
            }
        } else {
            idleFrom = wantedFrom = 0;
            appStopped = false;
        }
    }
}

BOOL WINAPI OnCtrl(DWORD) {
    g_quit = true;
    return TRUE;
}


// Prints to the terminal when launched from one; the tray app itself has no console.
void AttachParentConsole() {
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) return;
    FILE* f;
    freopen_s(&f, "CONOUT$", "w", stdout);
    freopen_s(&f, "CONOUT$", "w", stderr);
    g_hasConsole = true;
    printf("\n");
}

void OpenLogFile() {
    wchar_t* local = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) return;
    std::wstring dir = std::wstring(local) + L"\\Tethercam";
    CoTaskMemFree(local);
    CreateDirectoryW(dir.c_str(), nullptr);
    g_logPath = dir + L"\\tethercam.log";
    g_logFile = _wfopen(g_logPath.c_str(), L"w");
}

TrayActions MakeTrayActions() {
    TrayActions a;
    a.state = [] {
        TrayState st;
        st.connected = g_connected;
        st.streaming = g_connected && GetTickCount64() - g_lastFrameTick < 2000;
        st.torch = g_torch;
        st.centerStage = g_centerStage;
        st.adb = !AdbPath().empty();
        st.idleStopApp = g_idleAction == kIdleStopApp;
        st.appMissing = g_appMissing;
        st.appOutdated = g_appOutdated;
        st.installing = g_installing;
        st.idleStopAvailable = g_usb && st.adb;
        std::lock_guard lk(g_statusLock);
        st.status = !g_connected   ? L"Waiting for phone"
                    : st.streaming ? L"Streaming " + g_phoneDesc
                                   : L"Connected, idle - " + g_phoneDesc;
        return st;
    };
    a.toggleTorch = [] {
        g_torch = !g_torch;
        std::lock_guard lk(g_lock);
        SendCtrl({kCmdTorch, g_torch ? 1u : 0u});
        Log("flashlight %s", g_torch ? "on" : "off");
    };
    a.toggleCenterStage = [] {
        g_centerStage = !g_centerStage;
        std::lock_guard lk(g_lock);
        SendCtrl({kCmdCenterStage, g_centerStage ? 1u : 0u});
        Log("center stage %s", g_centerStage ? "on" : "off");
    };
    a.installApp = InstallPhoneApp;
    a.startApp = StartPhoneApp;
    a.stopApp = StopPhoneApp;
    a.setIdleStopApp = [](bool stop) {
        SaveIdleAction(stop ? kIdleStopApp : kIdleStandby);
        Log("when idle: %s", stop ? "stop phone app" : "keep phone app on standby");
    };
    a.screenOn = [] { AdbAsync("wake phone screen", {L"shell input keyevent 224"}); };     // KEYCODE_WAKEUP
    a.screenOff = [] { AdbAsync("turn phone screen off", {L"shell input keyevent 223"}); };  // KEYCODE_SLEEP
    a.reboot = [] { AdbAsync("reboot phone", {L"reboot"}); };
    a.powerOff = [] { AdbAsync("power off phone", {L"shell reboot -p", L"shell svc power shutdown"}); };
    a.openLog = [] { ShellExecuteW(nullptr, L"open", g_logPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL); };
    return a;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    AttachParentConsole();
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    Options opt;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"install") return Install();
        if (a == L"uninstall") return Uninstall();
        if (a == L"--usb") opt.usb = true;
        else if (a == L"--fit") g_fit = true;
        else if (a == L"--dump" && i + 1 < argc) opt.dump = argv[++i];
        else if (a == L"--wifi" && i + 1 < argc) {
            opt.usb = false;
            char buf[64];
            WideCharToMultiByte(CP_UTF8, 0, argv[++i], -1, buf, sizeof(buf), nullptr, nullptr);
            opt.ip = buf;
        } else if (a == L"--port" && i + 1 < argc) opt.port = static_cast<uint16_t>(_wtoi(argv[++i]));
        else {
            printf("usage: tethercam.exe [install|uninstall] [--usb | --wifi <ip>] [--port <n>] [--fit]\n");
            return 1;
        }
    }

    // One instance: a second one would fight over the phone connection.
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\TethercamHost");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        printf("Tethercam is already running (see the tray icon).\n");
        return 1;
    }

    OpenLogFile();
    g_usb = opt.usb;
    LoadIdleAction();
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SetConsoleCtrlHandler(OnCtrl, TRUE);
    LoadState();

    Log("Tethercam - %s %s:%u", opt.usb ? "USB" : "Wi-Fi", opt.ip.c_str(), opt.port);
    std::thread shm(ShmLoop);
    std::thread net(NetworkLoop, std::cref(opt));
    std::thread appWatch(PhoneAppWatch);
    TrayActions actions = MakeTrayActions();
    RunTray(actions, [] { return g_quit.load(); });
    g_quit = true;
    {
        std::lock_guard lk(g_lock);
        if (g_sock != INVALID_SOCKET) shutdown(g_sock, SD_BOTH);
    }
    shm.join();
    net.join();
    appWatch.join();
    CloseHandle(single);
    return 0;
}
