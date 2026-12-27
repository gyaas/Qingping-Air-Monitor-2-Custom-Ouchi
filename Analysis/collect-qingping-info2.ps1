# Qingping Air Monitor 2 (CGS2) read-only info collector, round 2.
# - Runs only read-only commands on the device via adb shell.
# - Does NOT read settings files (Wi-Fi / MQTT secrets stay on the device).
# - Output: qingping-diagnose2.txt next to this script. Review it before sending.

$ErrorActionPreference = "Continue"
$outFile = Join-Path $PSScriptRoot "qingping-diagnose2.txt"

$adb = $null
if (Get-Command adb -ErrorAction SilentlyContinue) { $adb = "adb" }
elseif (Test-Path (Join-Path $PSScriptRoot "adb.exe")) { $adb = Join-Path $PSScriptRoot "adb.exe" }
else {
    Write-Host "adb not found. Put adb.exe from Android SDK Platform-Tools in this folder or on PATH."
    exit 1
}

function Log($text) {
    $text | Out-File -FilePath $outFile -Append -Encoding utf8
    Write-Host $text
}

"=== Qingping diagnose2 $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') ===" | Set-Content -Path $outFile -Encoding UTF8

$commands = @(
    "cat /oem/bin/start.sh",
    "cat /oem/bin/watchdog.sh",
    "cat /etc/init.d/S50launcher; cat /oem/S50launcher; echo done",
    "ls -la /usr/qml; ls /usr/lib/qt/plugins; ls /usr/lib/qt/plugins/imageformats 2>/dev/null; echo done",
    "which sqlite3; ls -la /userdata/bin; echo done",
    "cat /oem/etc/models.ini; echo done",
    "ls -la /userdata/etc/log; echo done",
    "for p in /proc/[0-9]*; do if grep -qa QingSnow2App `$p/cmdline 2>/dev/null && grep -qa eglfs `$p/cmdline 2>/dev/null; then echo PID=`$p; tr '\0' '\n' < `$p/environ; fi; done; echo done",
    "ls -la /usr/lib/qt/plugins/platforms; echo done",
    "cat /oem/etc/asound.conf; echo done"
)

foreach ($cmd in $commands) {
    Log "`n--- adb shell: $cmd ---"
    & $adb shell $cmd 2>&1 | ForEach-Object { Log $_ }
}

Log "`n=== end ==="
Write-Host "Done: $outFile"
Write-Host "Review the file before sending it. Settings file contents were not collected."
