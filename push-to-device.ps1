# USB transfer (adb push) of the home-screen package to the device.
# - No firmware flashing, no stock file is modified.
# - Files go to /userdata/qingping-home/ only.
# - This script does NOT stop/restart the stock app and does NOT
#   change the boot sequence. Launching the custom home screen is
#   a separate step, decided after the read-only device survey.
# Usage: put adb.exe next to this script (or on PATH), connect the
# device by USB-C with developer mode / Adbd Debugging enabled, run:
#   .\push-to-device.ps1
$ErrorActionPreference = "Stop"
$src = Join-Path $PSScriptRoot "qingping-home"
if (-not (Test-Path $src)) { $src = $PSScriptRoot }

$adb = $null
if (Get-Command adb -ErrorAction SilentlyContinue) { $adb = "adb" }
elseif (Test-Path (Join-Path $PSScriptRoot "adb.exe")) { $adb = Join-Path $PSScriptRoot "adb.exe" }
else {
    Write-Host "adb not found. Put adb.exe from Android SDK Platform-Tools in this folder."
    exit 1
}

& $adb devices
& $adb shell "mkdir -p /userdata/qingping-home/themes"
foreach ($f in @("Home.qml", "ClockHHMMSS.qml", "theme.js", "default-theme.json")) {
    $p = Join-Path $src $f
    if (Test-Path $p) { & $adb push $p "/userdata/qingping-home/$f" }
}
$themes = Join-Path $src "themes"
if (Test-Path $themes) { & $adb push $themes "/userdata/qingping-home/" }

Write-Host "Transfer done: /userdata/qingping-home/"
Write-Host "Stock files were not modified. Screen switching is a separate step."
