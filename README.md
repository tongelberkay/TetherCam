# Tethercam

Use an Android phone (7.0+) as a real Windows webcam, over USB or Wi-Fi.

The Windows side registers a **system-wide Media Foundation virtual camera** (Windows 11)
named "Android Webcam". Every app sees it: OBS, Teams, Zoom, Discord, browsers and the Camera
app. It needs no kernel driver and no test-signing. Camera controls (brightness, contrast,
saturation, sharpness, white balance, powerline frequency, zoom, pan/tilt, roll, exposure,
focus) are exposed through `IKsControl`, exactly like a UVC webcam. They show up in
**Settings → Bluetooth & devices → Cameras → Android Webcam**, in OBS's *Configure Video*
dialog, and in AMCap.

```
Phone: Camera2 → SurfaceTexture → GL (rotation) → MediaCodec H.264 → TCP :5555
PC:    tethercam.exe → MF H.264 decoder → NV12 → shared memory → vcam.dll (Frame Server) → apps
       vcam.dll IKsControl SET → shared memory → tethercam.exe → phone (Camera2 CaptureRequest)
```

## Build

**Windows** (VS 2022+ with the C++ workload, Windows SDK 10.0.22000+):

```bash
cmake -S windows -B windows/build -A x64
```
```bash
cmake --build windows/build --config Release
```

**Android**: open `android/` in Android Studio and run it, or `gradle :app:assembleDebug`.

## Install & use

1. In an **Administrator** PowerShell: `windows\tools\register.ps1`. This registers the
   virtual camera and the phone power-off task (see below); have `adb` in PATH first.
2. Enable USB debugging on the phone and plug it in.
3. Run `windows\build\Release\tethercam.exe`. It lives in the tray (needs `adb` in PATH).
   For Wi-Fi, run `tethercam.exe --wifi <phone-ip>`; the phone app shows the address.
4. Start the phone app from the tray (**Phone app → Start**) or on the phone.
5. Pick **Android Webcam** in any app.

### Tray menu

| Item | What it does |
|---|---|
| Status line | Waiting / connected / streaming, with phone model and resolution |
| Flashlight | Toggles the phone's torch (back camera, while streaming) |
| Phone app → Start / Stop | Launches or stops the phone's streaming server over adb |
| Phone screen → Wake / Turn off | Screen off saves battery; streaming continues |
| Phone power → Reboot / Power off | Power off asks first; the phone can't be turned back on from the PC |
| Open log | `%LOCALAPPDATA%\Tethercam\tethercam.log` |

The icon is gray while waiting for the phone, amber when connected but idle, and green while
streaming. Phone actions need USB with adb; the flashlight also works over Wi-Fi.

The phone app's status shows which camera is in use, e.g.
`Camera: Back · 63° · 13 MP · flash  (id 0)`.

### Phone power-off on PC shutdown

`register.ps1` installs a scheduled task, **Tethercam phone power-off**, that powers off the
USB-connected phone (`adb shell reboot -p`) when Windows shuts down. Restarts don't trigger
it. The task listens for event 1074 (User32) and matches its shutdown type, which Windows
writes in its display language. So the installer reads the same words from `user32.dll`
(strings 706/707) and works in any language. Notes:

- It runs as the installing user, because adb's authorization key lives in that profile.
- The adb path is fixed at install time; re-run `register.ps1` if adb moves.
- A very fast shutdown can finish before the command reaches the phone.

The phone camera only runs while some app has the virtual camera open. Tethercam turns it
off about 3 s after the last app closes. Control values persist in
`C:\ProgramData\AndroidWebcam\controls.dat` and are re-applied when the phone reconnects.

Uninstall: `windows\tools\register.ps1 -Uninstall` (removes the camera and the task).

## Notes
- Output modes: NV12 1920×1080, 1280×720, 960×540 and 640×480 at 30 fps, plus their
  portrait versions. When an app opens the camera, the default matches the phone's
  orientation. Apps that force 16:9 (Discord, Teams) get the phone's picture cropped to fill;
  pass `--fit` to letterbox instead.
- An app keeps the mode it opened the camera with; reopen the camera in that app after
  rotating the phone to switch between portrait and landscape.
- Pan and tilt move a zoomed window around the sensor, so set Zoom above 100 first.
- Brightness, contrast and saturation are applied on the PC with a LUT, so they work on
  every phone. The other controls map to Camera2 keys, and only the ones the phone supports
  are advertised.
- Colour bars mean Tethercam isn't running or the phone isn't streaming.
- Debugging: `--dump <file>` records the raw stream from the phone.
