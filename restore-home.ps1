# Back to the stock screen.
$ErrorActionPreference = "Continue"
$adb = $null
if (Get-Command adb -ErrorAction SilentlyContinue) { $adb = "adb" }
elseif (Test-Path (Join-Path $PSScriptRoot "adb.exe")) { $adb = Join-Path $PSScriptRoot "adb.exe" }
else { Write-Host "adb not found. Put adb.exe in this folder or on PATH."; exit 1 }
& $adb shell "/userdata/qingping-home/restore-home.sh"
Write-Host "Stock screen should be back within a few seconds."
