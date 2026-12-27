# Send a dynamic message to the Qingping home screen over USB (adb).
# Writes only /userdata/qingping-home/message.json on the device.
# Home.qml polls it every 5 seconds when messageDynamic is on.
#
# Examples:
#   .\send-message.ps1 -Message "hello"             # until cleared
#   .\send-message.ps1 -Message "CO2 is high" -Minutes 30
#   .\send-message.ps1 -Clear                        # back to fixed text
#   .\send-message.ps1 -Message "test" -NoPush       # only write message.json here
param(
    [string]$Message = "",
    [int]$Minutes = 0,
    [switch]$Clear,
    [switch]$NoPush
)
$ErrorActionPreference = "Stop"
$obj = [ordered]@{ message = $(if ($Clear) { "" } else { $Message }) }
if ($Minutes -gt 0 -and -not $Clear) {
    $obj["expiresAt"] = [DateTimeOffset]::UtcNow.AddMinutes($Minutes).ToUnixTimeMilliseconds()
}
$json = $obj | ConvertTo-Json -Compress
$local = Join-Path $PSScriptRoot "message.json"
[System.IO.File]::WriteAllText($local, $json, (New-Object System.Text.UTF8Encoding($false)))
Write-Host "message.json: $json"
if ($NoPush) { exit 0 }
$adb = $null
if (Get-Command adb -ErrorAction SilentlyContinue) { $adb = "adb" }
elseif (Test-Path (Join-Path $PSScriptRoot "adb.exe")) { $adb = Join-Path $PSScriptRoot "adb.exe" }
else { Write-Host "adb not found. Put adb.exe in this folder or on PATH."; exit 1 }
& $adb push $local /userdata/qingping-home/message.json
Write-Host "Sent. It should appear within about 5 seconds if dynamic message is enabled."
