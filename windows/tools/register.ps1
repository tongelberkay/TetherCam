# Registers (or with -Uninstall removes) the Android Webcam virtual camera and the
# "power off the phone when Windows shuts down" task. Run as Administrator.
param([switch]$Uninstall, [string]$BuildDir = "$PSScriptRoot\..\build\Release")

$ErrorActionPreference = 'Stop'
$dll = Resolve-Path "$BuildDir\vcam.dll"
$hostExe = Resolve-Path "$BuildDir\tethercam.exe"
$taskName = 'Tethercam phone power-off'

# tethercam.exe is a GUI app, so PowerShell would not wait for it or see its exit code.
function Invoke-Tethercam([string]$arg) {
    (Start-Process $hostExe -ArgumentList $arg -Wait -PassThru -NoNewWindow).ExitCode
}

if ($Uninstall) {
    Invoke-Tethercam uninstall | Out-Null
    Start-Process regsvr32.exe -ArgumentList "/s","/u","`"$dll`"" -Wait
    Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction SilentlyContinue
    Write-Host "Removed."
    return
}

# Frame Server (LocalService) must be able to read the DLL.
icacls (Split-Path $dll) /grant "*S-1-5-19:(OI)(CI)RX" | Out-Null
$p = Start-Process regsvr32.exe -ArgumentList "/s","`"$dll`"" -Wait -PassThru
if ($p.ExitCode -ne 0) { throw "regsvr32 failed ($($p.ExitCode))" }

New-Item -ItemType Directory -Force C:\ProgramData\AndroidWebcam | Out-Null
icacls C:\ProgramData\AndroidWebcam /grant "*S-1-5-32-545:(OI)(CI)M" | Out-Null

if ((Invoke-Tethercam install) -ne 0) { throw "virtual camera install failed" }

# Power the phone off when Windows shuts down. Event 1074 (User32) is logged when a
# shutdown/restart starts. The task runs as this user because adb's authorization key lives
# in the user profile; a SYSTEM task would show up on the phone as an unauthorized computer.
$adb = (Get-Command adb.exe -ErrorAction SilentlyContinue).Source
if (-not $adb) {
    Write-Warning "adb.exe not found in PATH; skipping the phone power-off task."
} else {
    $user = [Security.Principal.WindowsIdentity]::GetCurrent().Name

    # Only shutdowns, not restarts. Event 1074 names the type in the Windows display language
    # ("power off" / "restart" on English Windows), taken from user32.dll's string table, so
    # read the same strings (706 = "shutdown", 707 = "power off") to match any language.
    Add-Type -Namespace Tethercam -Name User32 -MemberDefinition @'
[DllImport("kernel32", CharSet = CharSet.Unicode)] static extern IntPtr LoadLibraryExW(string f, IntPtr h, uint flags);
[DllImport("user32", CharSet = CharSet.Unicode)] static extern int LoadStringW(IntPtr h, uint id, System.Text.StringBuilder b, int n);
public static string Str(uint id) {
    var h = LoadLibraryExW("user32.dll", IntPtr.Zero, 0x22);  // as data/image resource
    var sb = new System.Text.StringBuilder(256);
    return LoadStringW(h, id, sb, sb.Capacity) > 0 ? sb.ToString() : null;
}
'@
    $types = @(706, 707 | ForEach-Object { [Tethercam.User32]::Str($_) } | Where-Object { $_ -and $_ -notmatch "'" })
    if (-not $types) { throw "couldn't read the shutdown type names from user32.dll" }
    $typeFilter = ($types | ForEach-Object { "Data[@Name='param5']='$_'" }) -join ' or '
    $query = "*[System[Provider[@Name='User32'] and EventID=1074]] and *[EventData[$typeFilter]]"
    $subscription = [Security.SecurityElement]::Escape(
        "<QueryList><Query Id=`"0`" Path=`"System`"><Select Path=`"System`">$query</Select></Query></QueryList>")
    $xml = @"
<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.2" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo>
    <Description>Tethercam: powers off the USB-connected Android phone when Windows shuts down (not on restart).</Description>
  </RegistrationInfo>
  <Triggers>
    <EventTrigger>
      <Enabled>true</Enabled>
      <Subscription>$subscription</Subscription>
    </EventTrigger>
  </Triggers>
  <Principals>
    <Principal id="Author">
      <UserId>$user</UserId>
      <LogonType>InteractiveToken</LogonType>
      <RunLevel>LeastPrivilege</RunLevel>
    </Principal>
  </Principals>
  <Settings>
    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>
    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>
    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>
    <ExecutionTimeLimit>PT1M</ExecutionTimeLimit>
    <Priority>4</Priority>
  </Settings>
  <Actions Context="Author">
    <Exec>
      <Command>cmd.exe</Command>
      <Arguments>/c ""$adb" shell reboot -p || "$adb" shell svc power shutdown"</Arguments>
    </Exec>
  </Actions>
</Task>
"@
    Register-ScheduledTask -TaskName $taskName -Xml $xml -Force | Out-Null
    Write-Host "Scheduled task '$taskName' installed."
}

Write-Host "Done. Start Tethercam with: $hostExe   (USB; or --wifi <phone-ip>)"
