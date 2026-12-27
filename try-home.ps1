# Trial: push the custom home screen and switch the display to it.
# Stock files and the boot sequence are not modified. Reboot, or
# restore-home.ps1, returns to the stock screen.
# credentials.json on the device is never pushed or overwritten.
# settings.json bundled in this pack IS pushed (overwrites device
# copy), except per-channel volume values recorded on the device
# (urlN.volume) are carried over into the pushed copy.
$ErrorActionPreference = "Continue"
$adb = $null
if (Get-Command adb -ErrorAction SilentlyContinue) { $adb = "adb" }
elseif (Test-Path (Join-Path $PSScriptRoot "adb.exe")) { $adb = Join-Path $PSScriptRoot "adb.exe" }
else { Write-Host "adb not found. Put adb.exe in this folder or on PATH."; exit 1 }

& $adb devices
& $adb shell "mkdir -p /userdata/qingping-home/themes /userdata/qingping-home/gst-plugins"
foreach ($f in @("Home.qml", "VideoLayer.qml", "ClockHHMMSS.qml", "theme.js", "default-theme.json", "run-home.sh", "restore-home.sh", "state-updater.sh", "muse-button.py", "ai_voice.py", "ir_remote.py", "appliances.py", "yas-client.pem", "ir-captures.json.gz")) {
    $p = Join-Path $PSScriptRoot $f
    if (Test-Path $p) { & $adb push $p "/userdata/qingping-home/$f" }
}
# settings.json: carry over device-recorded urlN.volume values
# (volume bar changes) so an update does not reset them.
$settingsLocal = Join-Path $PSScriptRoot "settings.json"
if (Test-Path $settingsLocal) {
    $merged = $settingsLocal
    $deviceSettings = Join-Path $env:TEMP "qingping-device-settings.json"
    & $adb pull "/userdata/qingping-home/settings.json" $deviceSettings 2>$null | Out-Null
    if (Test-Path $deviceSettings) {
        try {
            $newCfg = Get-Content $settingsLocal -Raw | ConvertFrom-Json
            $oldCfg = Get-Content $deviceSettings -Raw | ConvertFrom-Json
            foreach ($prop in $oldCfg.video.PSObject.Properties) {
                if ($prop.Name -like "url*" -and $null -ne $prop.Value.volume -and "$($prop.Value.volume)" -ne "") {
                    $target = $newCfg.video.($prop.Name)
                    if ($null -ne $target) {
                        $target | Add-Member -NotePropertyName volume -NotePropertyValue $prop.Value.volume -Force
                    }
                }
            }
            $merged = Join-Path $env:TEMP "qingping-merged-settings.json"
            $json = $newCfg | ConvertTo-Json -Depth 10
            [System.IO.File]::WriteAllText($merged, $json, (New-Object System.Text.UTF8Encoding($false)))
        } catch {
            Write-Host "settings volume carry-over skipped: $_"
            $merged = $settingsLocal
        }
    }
    & $adb push $merged "/userdata/qingping-home/settings.json"
}
# All custom GStreamer plugins. The qphttpsrc and qpkvmdsrc
# elements are both registered by libgstqpkvmdsrc.so; there is
# no separate qphttpsrc plugin file (gst-inspect verified).
# libgstqpabrsrc.so registers qphlssrc + qpdashsrc;
# libgstqprtmpsrc.so registers qprtmpsrc;
# libgstqpsrtsrc.so registers qpsrtsrc (libsrt static).
foreach ($plugin in @("libgstmppdec.so", "libgstqpaacdec.so", "libgstqpmpdemux.so", "libgstqpvolume.so", "libgstqpkvmdsrc.so", "libgstqpjanussrc.so", "libgstqpabrsrc.so", "libgstqprtmpsrc.so", "libgstqpsrtsrc.so")) {
    $p = Join-Path $PSScriptRoot "gst-plugins\$plugin"
    if (Test-Path $p) { & $adb push $p "/userdata/qingping-home/gst-plugins/$plugin" }
}
$themes = Join-Path $PSScriptRoot "themes"
if (Test-Path $themes) { & $adb push $themes "/userdata/qingping-home/" }
& $adb push (Join-Path $PSScriptRoot "qingping_live.py") "/userdata/musegadget-bundle/qingping_live.py"
# Restart the screen and muse-button so the pushed files
# take effect; without this the running processes keep the
# old code in memory.
& $adb shell "sh /userdata/qingping-home/run-home.sh"
Write-Host "Check the device screen now. To go back: restore-home.ps1"
