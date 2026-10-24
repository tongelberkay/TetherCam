; Tethercam setup. Built by CI (.github/workflows/build.yml):
;   iscc /DAppVersion=1.2.3 /DBinDir=<dir with tethercam.exe, vcam.dll> /DApk=<app.apk> tethercam.iss
#ifndef AppVersion
  #define AppVersion "0.0.0-dev"
#endif
#ifndef BinDir
  #define BinDir "..\build\Release"
#endif
#ifndef Apk
  #define Apk "..\..\android\app\build\outputs\apk\debug\app-debug.apk"
#endif

[Setup]
AppId={{3E0B5D52-6C1B-4A57-9C7E-0E2F5C1D8A41}
AppName=Tethercam
AppVersion={#AppVersion}
AppPublisher=tongelberkay
DefaultDirName={autopf}\Tethercam
DefaultGroupName=Tethercam
OutputBaseFilename=TethercamSetup-{#AppVersion}
OutputDir=output
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; The virtual camera API (MFCreateVirtualCamera) needs Windows 11.
MinVersion=10.0.22000
PrivilegesRequired=admin
CloseApplications=yes
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
UninstallDisplayIcon={app}\tethercam.exe

[Files]
Source: "{#BinDir}\tethercam.exe"; DestDir: "{app}"; Flags: ignoreversion
; Frame Server may hold the DLL during an upgrade; replace it on reboot if so.
Source: "{#BinDir}\vcam.dll"; DestDir: "{app}"; Flags: ignoreversion restartreplace uninsrestartdelete
Source: "{#Apk}"; DestDir: "{app}"; DestName: "tethercam.apk"; Flags: ignoreversion
Source: "..\tools\register.ps1"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\Tethercam"; Filename: "{app}\tethercam.exe"
Name: "{group}\Uninstall Tethercam"; Filename: "{uninstallexe}"

[Run]
; Registers the virtual camera and the phone power-off task.
Filename: "powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\register.ps1"" -BuildDir ""{app}"""; \
  StatusMsg: "Registering the Android Webcam virtual camera..."; Flags: runhidden waituntilterminated
Filename: "{app}\tethercam.exe"; Description: "Start Tethercam"; Flags: postinstall nowait skipifsilent runasoriginaluser

[UninstallRun]
Filename: "taskkill.exe"; Parameters: "/IM tethercam.exe /F"; Flags: runhidden; RunOnceId: "StopTethercam"
Filename: "powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\register.ps1"" -Uninstall -BuildDir ""{app}"""; \
  Flags: runhidden waituntilterminated; RunOnceId: "Unregister"
