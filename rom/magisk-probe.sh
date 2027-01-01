# Magisk diagnostics, fetched at boot instead of baked into the image.
#
# boot.sh pulls this from this branch at boot-complete, when the network is up,
# and runs it in its own shell so say() and run() are already there. Changing
# it costs a ROM download of nothing - push the file and the next boot has it.
#
# It is sourced, not executed: no exit, and no variables boot.sh relies on.

say "=== probe (fetched) ==="

# What the engine gives us, measured rather than assumed.
run /system/bin/sh -c "grep -E '^(Uid|Cap|Seccomp|NoNewPrivs)' /proc/self/status"
run /system/bin/sh -c "cat /proc/self/attr/current 2>&1 ; echo ; cat /sys/fs/selinux/enforce 2>&1"

# magiskd: the one thing still not running.
#
# `magisk --daemon` forks the daemon and then retries the socket in a loop with
# no timeout, so a daemon that dies looks like a command that hangs - the last
# boot returned 124 from timeout and nothing else. MAGISK_DEBUG makes the
# daemon keep its own logging, and the redirect catches it, because the child
# inherits this file. Everything the daemon says about why it died lands here.
rm -f /data/adb/magiskd.log
run /system/bin/sh -c "ls -la /debug_ramdisk/.magisk /debug_ramdisk/.magisk/device 2>&1"
run /system/bin/sh -c "MAGISK_DEBUG=1 /system/bin/timeout 8 $RAM/magisk --daemon >/data/adb/magiskd.log 2>&1 ; echo daemon-rc=$?"
run /system/bin/sh -c "ls -la /debug_ramdisk/.magisk/device 2>&1"
run /system/bin/sh -c "wc -c /data/adb/magiskd.log 2>&1 ; cat /data/adb/magiskd.log 2>/dev/null | head -60"
run /system/bin/sh -c "ps -A 2>/dev/null | grep -i magisk | head -5 ; echo ps-done"
run /system/bin/sh -c "ls -la /debug_ramdisk/.magisk 2>&1"
run /system/bin/sh -c "cat /data/adb/magisk.log 2>/dev/null | tail -40"

# Is the daemon answering at all?
run "$RAM/magisk" -V
run /system/bin/sh -c "$RAM/su -c id 2>&1"
