#pragma once
#include <functional>
#include <string>

// Notification-area icon and menu for Tethercam. RunTray() owns the UI thread's message
// loop; every action callback is invoked on that thread and must not block.
struct TrayState {
    bool connected = false;  // phone app is talking to us
    bool streaming = false;  // an app has the camera open and frames flow
    bool torch = false;
    bool centerStage = false;
    bool adb = false;        // adb.exe available, so phone actions can work
    bool appMissing = false;  // a phone is plugged in without the app; offer to install it
    bool appOutdated = false;  // the phone app is older than the bundled APK; offer to update it
    bool installing = false;
    bool idleStopApp = false;    // "When idle" setting: stop the phone app instead of standby
    bool idleStopAvailable = false;  // needs USB + adb
    std::wstring status;     // one line, e.g. "Streaming 1920x1080 from SM-G610F"
};

struct TrayActions {
    std::function<TrayState()> state;
    std::function<void()> toggleTorch, toggleCenterStage, startApp, stopApp, screenOn, screenOff, reboot, powerOff, openLog;
    std::function<void(bool stopApp)> setIdleStopApp;
    std::function<void()> installApp;
};

// Returns when the user picks Exit or `quit` is set.
int RunTray(const TrayActions& actions, const std::function<bool()>& quit);
