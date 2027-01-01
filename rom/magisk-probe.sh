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
run /system/bin/sh -c "grep debug_ramdisk /proc/mounts 2>&1 ; stat -c '%a %U %G %n' /debug_ramdisk /debug_ramdisk/.magisk 2>&1"
run /system/bin/sh -c "MAGISK_DEBUG=1 /system/bin/timeout 8 $RAM/magisk --daemon >/data/adb/magiskd.log 2>&1 ; echo daemon-rc=$?"
run /system/bin/sh -c "ls -la /debug_ramdisk/.magisk/device 2>&1"
run /system/bin/sh -c "wc -c /data/adb/magiskd.log 2>&1 ; cat /data/adb/magiskd.log 2>/dev/null | head -60"
run /system/bin/sh -c "ps -A 2>/dev/null | grep -i magisk | head -5 ; echo ps-done"
run /system/bin/sh -c "ls -la /debug_ramdisk/.magisk 2>&1"
run /system/bin/sh -c "cat /data/adb/magisk.log 2>/dev/null | tail -40"

# Is the daemon answering at all?
run "$RAM/magisk" -V
run /system/bin/sh -c "$RAM/su -c id 2>&1"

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
/debug_ramdisk/magisk --path 2>&1
ls -la /data/adb/modules 2>&1
ls /data/adb/magisk 2>&1 | head -20
echo "--- magiskd log tail"
tail -30 /cache/magisk.log 2>&1
ROOTPROBE
chmod 755 /data/adb/rootprobe.sh 2>/dev/null
run /system/bin/timeout 25 "$RAM/su" -c /data/adb/rootprobe.sh

# Modules. magiskd does its magic mount - the bind mounts that put each module's
# files over /system - inside its post-fs-data stage, and this image never calls
# that stage: boot.sh starts the daemon, runs install.sh and moves on. Magisk's
# own magisk.rs has the subcommand (`--post-fs-data`, RequestCode::POST_FS_DATA,
# bounded by POST_FS_DATA_WAIT_TIME), so the door is there and nobody knocked.
#
# Running it at boot-complete is late, but it is free: this probe is fetched at
# boot, so the answer costs him no ROM download. What it prints decides whether
# the next vrom is worth one - the mount list is the whole question.
cat > /data/adb/pfdprobe.sh <<'PFD'
#!/system/bin/sh
echo "--- mounts mentioning magisk, before"
mount 2>/dev/null | grep -c magisk
echo "--- post-fs-data stage"
timeout 60 /debug_ramdisk/magisk --post-fs-data 2>&1; echo "post-fs-data-rc=$?"
echo "--- mounts mentioning magisk, after"
mount 2>/dev/null | grep magisk | head -20
echo "--- modules dir"
ls -la /data/adb/modules 2>&1 | head -10
echo "--- magisk log tail"
tail -40 /cache/magisk.log 2>&1
echo "--- su still works"
/debug_ramdisk/su -c id 2>&1
echo "--- magisk settings"
/debug_ramdisk/magisk --sqlite "select * from settings" 2>&1
echo "--- zygisk files"
ls -la /debug_ramdisk/.magisk/zygisk 2>&1 | head -5
ls -la /data/adb/magisk.db 2>&1
echo "--- zygote injection traces"
grep -i zygisk /cache/magisk.log 2>/dev/null | tail -10
PFD
chmod 755 /data/adb/pfdprobe.sh 2>/dev/null
run /system/bin/timeout 90 "$RAM/su" -c /data/adb/pfdprobe.sh
