#!/bin/sh
# Start the custom home screen. Stock files and boot sequence are
# untouched; reboot returns to the stock screen.
# watchdog.sh cannot see the offscreen stock app (tty-scoped ps) and
# would relaunch the stock screen, so it is stopped while the custom
# screen runs. restore-home.sh starts it again.
export QT_QPA_EGLFS_ALWAYS_SET_MODE=1
export QT_QPA_EGLFS_KMS_ATOMIC=1
export QT_QPA_EGLFS_WIDTH=720
export QT_QPA_EGLFS_HEIGHT=720
export QT_QPA_EGLFS_PHYSICAL_WIDTH=720
export QT_QPA_EGLFS_PHYSICAL_HEIGHT=720
export QT_QPA_FONTDIR=/usr/share/fonts
export QML_XHR_ALLOW_FILE_READ=1
export XDG_RUNTIME_DIR=/var/run
export GST_PLUGIN_PATH=/userdata/qingping-home/gst-plugins
export GST_REGISTRY=/tmp/gst-registry.bin
# Drop the cached plugin registry: adb push preserves the
# build-time mtime of new .so files, so a stale registry can
# miss newly added plugins. It is rebuilt on first use.
rm -f /tmp/gst-registry.bin

DIR=/userdata/qingping-home
PIDDIR=/tmp/qingping-home-pids
mkdir -p "$PIDDIR"

# Stop processes from a previous run by pidfile.
stop_old() {
    for f in "$PIDDIR"/*.pid; do
        [ -f "$f" ] || continue
        kill -TERM -"$(cat "$f")" 2>/dev/null; kill "$(cat "$f")" 2>/dev/null
        rm -f "$f"
    done
}

stock_pid() {
    for d in /proc/[0-9]*; do
        if grep -qa QingSnow2App "$d/cmdline" 2>/dev/null && grep -qa "$1" "$d/cmdline" 2>/dev/null; then
            echo "${d#/proc/}"
            return
        fi
    done
}

pkill -f "^/bin/sh /qingping/bin/watchdog.sh" 2>/dev/null
stop_old
# Pidfiles can miss the real wrapper (setsid forks), leaving duplicate
# qmlscene/muse-button processes fighting over the screen and port.
# Scan /proc and stop every leftover from previous runs. This script's
# own cmdline never contains these patterns.
for d in /proc/[0-9]*; do
    [ "${d#/proc/}" = "$$" ] && continue
    [ "${d#/proc/}" = "$PPID" ] && continue
    if grep -qa "qmlscene -platform eglfs" "$d/cmdline" 2>/dev/null \
       || grep -qa "muse-button.py" "$d/cmdline" 2>/dev/null \
       || grep -qa "state-updater.sh" "$d/cmdline" 2>/dev/null; then
        kill -TERM -"${d#/proc/}" 2>/dev/null; kill "${d#/proc/}" 2>/dev/null
    fi
done
# A qmlscene frozen in pipeline teardown ignores SIGTERM
# and keeps the display while the new screen starts beside
# it (two qmlscene processes, frozen picture). Give TERM a
# moment, then SIGKILL whatever is left.
sleep 1
for d in /proc/[0-9]*; do
    [ "${d#/proc/}" = "$$" ] && continue
    [ "${d#/proc/}" = "$PPID" ] && continue
    if grep -qa "qmlscene -platform eglfs" "$d/cmdline" 2>/dev/null \
       || grep -qa "muse-button.py" "$d/cmdline" 2>/dev/null \
       || grep -qa "state-updater.sh" "$d/cmdline" 2>/dev/null; then
        kill -KILL -"${d#/proc/}" 2>/dev/null; kill -KILL "${d#/proc/}" 2>/dev/null
    fi
done
# Kill leftover call/wake processes from previous runs (not in pidfiles)
for d in /proc/[0-9]*; do
    if grep -qa qingping_live.py "$d/cmdline" 2>/dev/null; then
        kill -TERM -"${d#/proc/}" 2>/dev/null; kill "${d#/proc/}" 2>/dev/null
    fi
done
sleep 1

if [ -z "$(stock_pid offscreen)" ]; then
    cd /qingping/bin
    setsid ./QingSnow2App -platform offscreen > /tmp/qingping-home-stock.log 2>&1 &
    echo $! > "$PIDDIR/offscreen.pid"
    sleep 3
fi
echo "offscreen pid: $(stock_pid offscreen)"

eglfs=$(stock_pid eglfs)
[ -n "$eglfs" ] && kill "$eglfs" && sleep 2
echo "eglfs pid after kill: $(stock_pid eglfs)"

chmod +x /userdata/musegadget-bundle/python/bin/python3.12 2>/dev/null
# adb push drops execute bits; restore them for our scripts.
chmod +x "$DIR"/*.sh 2>/dev/null
setsid /userdata/musegadget-bundle/python/bin/python3.12 "$DIR/muse-button.py" > /tmp/muse-button.log 2>&1 &
echo $! > "$PIDDIR/muse-button.pid"

# Ensure musegadget daemon is running (dies on reboot)
if ! grep -qa "musegadget run" /proc/[0-9]*/cmdline 2>/dev/null; then
    rm -f /run/musegadget/musegadget.sock
    setsid sh -c 'SSL_CERT_DIR=/nonexistent SSL_CERT_FILE=/userdata/musegadget-bundle/qingping-ca-certificates.crt MUSEGADGET_STATE_DIR=/userdata/musegadget-state /userdata/musegadget-bundle/python/bin/python3.12 -m musegadget run --run-as root > /tmp/musegadget.log 2>&1' < /dev/null > /dev/null 2>&1 &
fi

setsid "$DIR/state-updater.sh" > /tmp/qingping-home-state.log 2>&1 &
echo $! > "$PIDDIR/updater.pid"
sleep 1

cd "$DIR"
# Restart the screen if it crashes; exit code 42 means the user
# chose "back to stock" in settings, so restore instead.
setsid sh -c 'while true; do qmlscene -platform eglfs /userdata/qingping-home/Home.qml >> /tmp/qingping-home-qml.log 2>&1; rc=$?; echo "qmlscene exit $rc at $(date)" >> /tmp/qingping-home-qml.log; [ $rc -eq 42 ] && break; sleep 2; done; /userdata/qingping-home/restore-home.sh' > /dev/null 2>&1 &
echo $! > "$PIDDIR/screen.pid"
sleep 3
echo "done"
