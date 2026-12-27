# Qingping Air Monitor 2 (CGS2) read-only info collector
# - Runs only read-only commands on the device via adb shell.
# - Does NOT read settings files (Wi-Fi / MQTT secrets stay on the device).
# - Output: qingping-diagnose.txt next to this script. Review it before sending.

$ErrorActionPreference = "Continue"
$outFile = Join-Path $PSScriptRoot "qingping-diagnose.txt"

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

"=== Qingping diagnose $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') ===" | Set-Content -Path $outFile -Encoding UTF8

Log "`n--- adb devices ---"
& $adb devices 2>&1 | ForEach-Object { Log $_ }

# Read-only device commands. File names and process list only; no config contents.
$commands = @(
    "id",
    "uname -a",
    "cat /proc/version",
    "date",
    "uptime",
    "cat /etc/os-release 2>/dev/null; cat /etc/buildroot-release 2>/dev/null; echo done",
    "ps w 2>/dev/null || ps",
    "df -h",
    "mount",
    "ls -la /",
    "ls -la /qingping 2>/dev/null; ls -la /qingping/bin 2>/dev/null; echo done",
    "ls -la /etc/init.d 2>/dev/null; echo done",
    "ls -la /oem 2>/dev/null; ls -la /oem/bin 2>/dev/null; echo done",
    "ls -la /userdata 2>/dev/null; echo done",
    "ls -la /data 2>/dev/null; ls -la /data/etc 2>/dev/null; echo done",
    "find /qingping -maxdepth 3 2>/dev/null | head -n 300",
    "find /oem -maxdepth 3 2>/dev/null | head -n 300",
    "ls -la /usr/bin/qml* 2>/dev/null; ls -la /usr/lib/qt* 2>/dev/null; which qmlscene; echo done",
    "cat /proc/cpuinfo | head -n 40; cat /proc/meminfo | head -n 5; echo done",
    "ls -la /dev/video* /dev/media* 2>/dev/null; echo done",
    "find /usr /qingping /oem -maxdepth 6 \( -iname '*multimedia*' -o -iname '*gstreamer*' -o -iname 'gst-*' -o -iname 'ffmpeg*' -o -iname 'mplayer*' -o -iname 'mpv*' \) 2>/dev/null | head -n 200; echo done",
    "find /usr /qingping /oem -maxdepth 6 \( -iname '*gif*' -o -iname '*webp*' -o -iname '*apng*' \) 2>/dev/null | head -n 100; echo done",
    "cat /proc/asound/cards 2>/dev/null; ls -la /dev/snd 2>/dev/null; echo done",
    "which aplay arecord amixer alsamixer espeak espeak-ng flite sox 2>/dev/null; aplay -l 2>/dev/null; arecord -l 2>/dev/null; echo done",
    "find /usr /qingping /oem -maxdepth 5 \( -iname '*alsa*' -o -iname '*.wav' -o -iname '*.mp3' -o -iname '*ring*' -o -iname '*alarm*' \) 2>/dev/null | head -n 100; echo done",
    "for p in /proc/[0-9]*; do if grep -qa QingSnow2App `$p/cmdline 2>/dev/null; then echo PID=`$p; tr '\0' ' ' < `$p/cmdline; echo; ls -l `$p/exe `$p/cwd 2>/dev/null; fi; done; echo done"
)

foreach ($cmd in $commands) {
    Log "`n--- adb shell: $cmd ---"
    & $adb shell $cmd 2>&1 | ForEach-Object { Log $_ }
}

Log "`n=== end ==="
Write-Host "Done: $outFile"
Write-Host "Review the file before sending it. Settings file contents were not collected."
