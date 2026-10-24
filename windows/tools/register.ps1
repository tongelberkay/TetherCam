# Registers (or with -Uninstall removes) the Android Webcam virtual camera. Run as Administrator.
param([switch]$Uninstall, [string]$BuildDir = "$PSScriptRoot\..\build\Release")

$ErrorActionPreference = 'Stop'
$dll = Resolve-Path "$BuildDir\vcam.dll"
$hostExe = Resolve-Path "$BuildDir\host.exe"

if ($Uninstall) {
    & $hostExe uninstall
    Start-Process regsvr32.exe -ArgumentList "/s","/u","`"$dll`"" -Wait
    Write-Host "Removed."
    return
}

# Frame Server (LocalService) must be able to read the DLL.
icacls (Split-Path $dll) /grant "*S-1-5-19:(OI)(CI)RX" | Out-Null
$p = Start-Process regsvr32.exe -ArgumentList "/s","`"$dll`"" -Wait -PassThru
if ($p.ExitCode -ne 0) { throw "regsvr32 failed ($($p.ExitCode))" }

New-Item -ItemType Directory -Force C:\ProgramData\AndroidWebcam | Out-Null
icacls C:\ProgramData\AndroidWebcam /grant "*S-1-5-32-545:(OI)(CI)M" | Out-Null

& $hostExe install
if ($LASTEXITCODE -ne 0) { throw "virtual camera install failed" }
Write-Host "Done. Start streaming with: $hostExe --usb   (or --wifi <phone-ip>)"
