# Magisk diagnostics, fetched at boot instead of baked into the image.
#
# boot.sh pulls this from this branch at boot-complete, when the network is up,
# and sources it in its own shell so say() and run() are already there. Changing
# it costs a ROM download of nothing - push the file and the next boot has it.
#
# It is sourced, not executed: no exit, and no variables boot.sh relies on.
#
# Time budget: boot.sh runs the whole boot-complete stage under timeout 90 and
# calls install-app.sh after this probe. An earlier probe bounded its two su
# scripts at 25 + 90 s, which alone could outlast the outer bound and kill the
# stage before install-app.sh ever ran. Keep every step short so install-app
# always gets its turn.

say "=== probe (fetched) start ==="

# What the engine gives us, measured rather than assumed.
run /system/bin/sh -c "grep -E '^(Uid|Cap|Seccomp|NoNewPrivs)' /proc/self/status"
run /system/bin/sh -c "cat /proc/self/attr/current 2>&1 ; echo ; cat /sys/fs/selinux/enforce 2>&1"

# The tmpfs guard in boot.sh runs once per stage. Exactly one entry for
# /debug_ramdisk/.magisk proves the first stage mounted it and the others
# (service, boot-complete, zygote-restart) kept it instead of wiping the
# daemon's socket and mounts.
run /system/bin/sh -c "echo mounts-of-magisk-tmpfs=$(grep -c ' /debug_ramdisk/.magisk tmpfs ' /proc/mounts 2>/dev/null)"
run /system/bin/sh -c "grep -E ' (/debug_ramdisk/.magisk|/sbin/.magisk|/data/adb) ' /proc/mounts 2>&1 | head -10"
run /system/bin/sh -c "ls -la /debug_ramdisk/.magisk /debug_ramdisk/.magisk/device 2>&1"

# Every stage's own record, newest last: which stages ran, whether the daemon
# answered `magisk -V` at each, and what `magisk --post-fs-data` printed.
run /system/bin/sh -c "grep -E '^MAGISK\\[(post-fs-data|service|boot-complete|zygote-restart)\\] (=== (start|end)|run .* -> rc=|  \\| )' /data/magisk-boot.log 2>/dev/null | tail -70"
run /system/bin/sh -c "ps -A 2>/dev/null | grep -i magisk | head -5 ; echo ps-done"
run /system/bin/sh -c "ls -la /debug_ramdisk/.magisk 2>&1"
run /system/bin/sh -c "cat /data/adb/magisk.log 2>/dev/null | tail -30"

# Is the daemon answering at all?
run /system/bin/timeout 5 "$RAM/magisk" -V
run /system/bin/timeout 5 /system/bin/sh -c "$RAM/su -c id 2>&1"

# Root is up now (magisk -V answers and su returns uid=0), so the next question
# is the one that decides whether modules can ever work here: can root in this
# container make a mount namespace and mount a tmpfs? Magisk's module mounting
# is exactly that - it builds a private mount view and bind-mounts each module's
# files over /system - so no namespace or no CAP_SYS_ADMIN means no modules,
# whatever the daemon says.
#
# Written to a file and run through su so the quoting stays honest and the whole
# probe runs as the root context rather than the app's.
cat > /data/adb/rootprobe.sh <<'ROOTPROBE'
#!/system/bin/sh
echo "whoami: $(id)"
echo "--- caps"
grep -E '^(Cap|Seccomp|NoNewPrivs)' /proc/self/status
echo "--- mount namespace"
unshare -m true 2>&1; echo "unshare-m-rc=$?"
echo "--- tmpfs mount"
mkdir -p /data/local/tmp/mnttest 2>&1
mount -t tmpfs tmpfs /data/local/tmp/mnttest 2>&1; echo "mount-tmpfs-rc=$?"
mount 2>/dev/null | grep mnttest
umount /data/local/tmp/mnttest 2>/dev/null
echo "--- magisk state"
/system/bin/timeout 5 /debug_ramdisk/magisk --path 2>&1
echo "tmpfs-mounts=$(grep -c ' /debug_ramdisk/.magisk tmpfs ' /proc/mounts 2>/dev/null)"
echo "--- daemon version"
/system/bin/timeout 5 /debug_ramdisk/magisk -V 2>&1; echo "magisk-V-rc=$?"
echo "--- modules dir"
ls -la /data/adb/modules 2>&1 | head -20
echo "--- modules_update dir"
ls -la /data/adb/modules_update 2>&1 | head -10
echo "--- magisk settings and modules tables"
/system/bin/timeout 5 /debug_ramdisk/magisk --sqlite "select * from settings" 2>&1
/system/bin/timeout 5 /debug_ramdisk/magisk --sqlite "select * from modules" 2>&1
echo "--- magisk /data/adb/magisk"
ls /data/adb/magisk 2>&1 | head -20
echo "--- magiskd log tail"
tail -20 /cache/magisk.log 2>&1
echo "--- magiskd log (/data/adb)"
tail -20 /data/adb/magisk.log 2>&1
ROOTPROBE
chmod 755 /data/adb/rootprobe.sh 2>/dev/null
run /system/bin/timeout 15 "$RAM/su" -c /data/adb/rootprobe.sh

# Modules. magiskd does its magic mount - the bind mounts that put each module's
# files over /system - inside its post-fs-data stage, and this image never calls
# that stage: boot.sh starts the daemon, runs install.sh and moves on. Magisk's
# own magisk.rs has the subcommand (`--post-fs-data`, RequestCode::POST_FS_DATA,
# bounded by POST_FS_DATA_WAIT_TIME), so the door is there and nobody knocked.
#
# Running it again at boot-complete is almost free and is the answer that
# decides whether the next vrom is worth one: mounts mentioning magisk before
# and after, and each module's own files visible under /system. Bounded at 25 s
# so it can never hold boot-complete past the stage's own timeout.
cat > /data/adb/pfdprobe.sh <<'PFD'
#!/system/bin/sh
echo "--- mounts mentioning magisk, before"
mount 2>/dev/null | grep -c magisk
echo "--- post-fs-data stage"
/system/bin/timeout 25 /debug_ramdisk/magisk --post-fs-data 2>&1; echo "post-fs-data-rc=$?"
echo "--- mounts mentioning magisk, after"
mount 2>/dev/null | grep -i magisk | head -25
echo "--- modules dir"
ls -la /data/adb/modules 2>&1 | head -20
for d in /data/adb/modules/*; do
    [ -d "$d" ] || continue
    echo "module $(basename "$d"): disabled=$([ -f "$d/disable" ] && echo yes || echo no) skip_mount=$([ -f "$d/skip_mount" ] && echo yes || echo no) remove=$([ -f "$d/remove" ] && echo yes || echo no)"
    [ -f "$d/module.prop" ] && grep -E '^(id|name|version|versionCode|author|description)=' "$d/module.prop" | head -6
done
echo "--- module files visible over /system"
for f in /system/bin/su /system/etc/hosts /system/product/bin/magisk /system/bin/magisk; do
    ls -la "$f" 2>&1 | head -1
done
echo "--- magisk log tail"
tail -40 /cache/magisk.log 2>&1
tail -20 /data/adb/magisk.log 2>&1
echo "--- su still works"
/system/bin/timeout 5 /debug_ramdisk/su -c id 2>&1
echo "--- magisk settings (incl. zygisk)"
/system/bin/timeout 5 /debug_ramdisk/magisk --sqlite "select * from settings" 2>&1
echo "--- zygisk files"
ls -la /debug_ramdisk/.magisk/zygisk 2>&1 | head -10
ls -la /data/adb/modules 2>&1 | grep -i zygisk
ls -la /data/adb/magisk.db 2>&1
echo "--- zygote state and recent crashes"
echo "init.svc.zygote=$(getprop init.svc.zygote) init.svc.zygote_secondary=$(getprop init.svc.zygote_secondary)"
ps -A 2>/dev/null | grep -E 'zygote' | head -5
ls -lat /data/tombstones 2>/dev/null | head -6
/system/bin/timeout 5 logcat -d -b crash -t 40 2>/dev/null | tail -40
echo "--- zygisk log lines"
grep -i zygisk /cache/magisk.log /data/adb/magisk.log 2>/dev/null | tail -15
PFD
chmod 755 /data/adb/pfdprobe.sh 2>/dev/null
run /system/bin/timeout 35 "$RAM/su" -c /data/adb/pfdprobe.sh

# Where install-app.sh (which boot.sh runs right after this probe) stands: the
# marker it writes on success, the copied APK and its label, and whether the
# package manager has the app.
run /system/bin/sh -c "ls -l /data/adb/magisk/.app-installed 2>&1; ls -l /data/local/tmp/magisk.apk /data/adb/magisk.apk 2>&1"
run /system/bin/sh -c "ls -l /system/bin/chcon /system/bin/restorecon 2>&1"
run /system/bin/timeout 10 /system/bin/sh -c "pm list packages 2>/dev/null | grep -i magisk; echo pm-list-rc=$?"
run /system/bin/timeout 10 /system/bin/sh -c "dumpsys package com.topjohnwu.magisk 2>/dev/null | grep -E 'versionName=|firstInstallTime=|lastUpdateTime=' | head -5"

# Install the Magisk app through stdin. install-app.sh uses `pm install PATH`,
# and system_server refuses to open that path:
#   Unknown class fileSystem server has no access to read file context
#   u:object_r:app_data_file:s0:c168,... (from path /data/local/tmp/magisk.apk)
# chcon/restorecon cannot relabel a copy on the passthrough rootfs, so the copy
# keeps the app data dir's label. `pm install -S <size>` streams the APK over
# the shell's stdin instead, and system_server never opens the file itself.
# On success drop the marker install-app.sh checks, so it exits without trying
# the path install again. Bounded so boot-complete can never hang here.
run /system/bin/timeout 45 /system/bin/sh -c 'if [ ! -f /data/adb/magisk/.app-installed ] && [ -f /system/etc/init/magisk/magisk.apk ]; then n=$(stat -c %s /system/etc/init/magisk/magisk.apk); pm install -r -S "$n" < /system/etc/init/magisk/magisk.apk 2>&1; rc=$?; echo "pm-install-stream rc=$rc"; [ "$rc" -eq 0 ] && mkdir -p /data/adb/magisk && touch /data/adb/magisk/.app-installed; else echo "pm-install-stream skipped"; fi'

say "=== probe (fetched) end ==="
