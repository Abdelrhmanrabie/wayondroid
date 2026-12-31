# Magisk diagnostics, fetched at boot instead of baked into the image.
#
# The point of this file is that changing it costs him nothing: boot.sh pulls
# it from this branch at boot-complete, when the network is up, and runs it in
# its own shell so say() and run() are already there. Before this, every
# question cost a 633 MB ROM download.
#
# It is sourced, not executed, so it must not exit and must not set variables
# that boot.sh relies on.

say "=== probe (fetched) ==="

# What the engine actually gives us, measured rather than assumed.
run /system/bin/sh -c "grep -E '^(Uid|Gid|Cap|Seccomp|NoNewPrivs)' /proc/self/status"
run /system/bin/sh -c "cat /proc/self/attr/current 2>&1 ; echo ; cat /sys/fs/selinux/enforce 2>&1"
run /system/bin/sh -c "ls -l /sys/fs/selinux/policy 2>&1 ; head -c 4 /sys/fs/selinux/policy 2>&1 | od -c | head -2"

# The mount primitives magiskd and su need. toybox mount cannot parse
# --make-rprivate at all (it wants /etc/fstab), so it is asked with busybox.
run /system/bin/sh -c "$M/busybox unshare -m $M/busybox mount --make-rprivate / ; echo rprivate-rc=$?"
run /system/bin/sh -c "$M/busybox mount --make-rslave / ; echo rslave-rc=$?"
run /system/bin/sh -c "$M/busybox mount -t tmpfs none /debug_ramdisk ; echo tmpfs-on-ramdisk-rc=$? ; $M/busybox umount /debug_ramdisk"

# The daemon, its own words, and whether anything answers on its socket.
run "$RAM/magisk" -V
run /system/bin/timeout 8 "$RAM/magisk" --daemon
run "$RAM/magisk" -V
run /system/bin/sh -c "ls -la /debug_ramdisk/.magisk 2>&1"
run /system/bin/sh -c "cat /data/adb/magisk.log 2>/dev/null | tail -40"
run /system/bin/sh -c "logcat -d -s magisk magiskd -t 60 2>&1 | tail -30"

# Root itself: the whole point of the exercise.
run "$RAM/su" -c id
run /system/bin/sh -c "$RAM/su -c 'id; ls -l /sbin/su' 2>&1"
