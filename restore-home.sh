#!/bin/sh
# Stop the custom home screen and return to the stock screen.
PIDDIR=/tmp/qingping-home-pids

for f in "$PIDDIR"/*.pid; do
    [ -f "$f" ] && kill -TERM -"$(cat "$f")" 2>/dev/null; kill "$(cat "$f")" 2>/dev/null
    rm -f "$f"
done
sleep 1

# Stop the offscreen stock app; watchdog relaunches the stock screen.
for d in /proc/[0-9]*; do
    if grep -qa QingSnow2App "$d/cmdline" 2>/dev/null && grep -qa offscreen "$d/cmdline" 2>/dev/null; then
        kill "${d#/proc/}" 2>/dev/null
    fi
done

setsid /qingping/bin/watchdog.sh > /dev/null 2>&1 &
sleep 7
echo "done"
