# Android Webcam

Use an Android phone (7.0+) as a real Windows webcam, over USB or Wi-Fi.

The Windows side registers a **system-wide Media Foundation virtual camera** (Windows 11).
Every app sees it: OBS, Teams, Zoom, browsers and the Camera app. It needs no kernel
driver and no test-signing. Camera controls (brightness, contrast, saturation, sharpness,
white balance, powerline frequency, zoom, pan/tilt, exposure, focus) are exposed through
`IKsControl`, exactly like a UVC webcam. They show up in **Settings → Bluetooth & devices →
Cameras → Android Webcam**, in OBS's *Configure Video* dialog, and in AMCap.

```
Phone: Camera2 → MediaCodec H.264 → TCP :5555
PC:    host.exe → MF H.264 decoder → NV12 → shared memory → vcam.dll (Frame Server) → apps
       vcam.dll IKsControl SET → shared memory → host.exe → phone (Camera2 CaptureRequest)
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

1. In an **Administrator** PowerShell: `windows\tools\register.ps1`
2. On the phone, open *Android Webcam* and tap **Start server**.
3. USB: enable USB debugging, plug the phone in, then run `host.exe --usb` (needs `adb` in PATH).
   Wi-Fi: run `host.exe --wifi <phone-ip>`. The app shows the address.
4. Pick **Android Webcam** in any app.

The phone camera only runs while some app has the virtual camera open. The host turns it
off about 3 s after the last app closes. Control values persist in
`C:\ProgramData\AndroidWebcam\controls.dat` and are re-applied when the phone reconnects.

Uninstall: `windows\tools\register.ps1 -Uninstall`

## Notes
- Output modes: NV12 1920×1080, 1280×720, 960×540 and 640×480 at 30 fps. The phone is asked
  for the closest size. If the aspect ratio differs (e.g. phone held upright), the host
  crops to fill the frame; pass `--fit` to `host.exe` to letterbox instead.
- Brightness, contrast and saturation are applied on the PC with a LUT, so they work on
  every phone. The other controls map to Camera2 keys, and only the ones the phone supports
  are advertised.
- Colour bars mean the host isn't running or the phone isn't streaming.
