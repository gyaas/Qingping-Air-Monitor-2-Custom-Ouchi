# Record 3 seconds from the device mic and pull the wav to Windows.
# Does not play anything and does not change the home screen.
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$adb = Join-Path $here "adb.exe"
if (-not (Test-Path $adb)) { $adb = "adb.exe" }
& $adb devices
Write-Host "Recording 3 seconds. Say something near the device."
& $adb shell "arecord -D default -f S16_LE -r 16000 -c 1 -d 3 /tmp/qingping-home-test.wav; ls -la /tmp/qingping-home-test.wav"
& $adb pull /tmp/qingping-home-test.wav (Join-Path $here "qingping-home-test.wav")
Write-Host "Saved qingping-home-test.wav next to this script. Play it on Windows to check."
