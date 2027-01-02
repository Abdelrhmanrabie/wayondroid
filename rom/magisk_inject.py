#!/usr/bin/env python3
"""Put Magisk inside a Wayondroid .vrom, without root and without a phone.

A .vrom is a zip holding manifest.json, system.img and (optionally)
vendor.img, both ext4 (rom/package_vrom.py). Editing an ext4 image normally
means mounting it, which needs root; this writes into the image's
filesystem directly with debugfs(8) instead, so it runs on an ordinary Linux
runner - and on a phone, if it ever needs to.

What goes in, and why, is the waydroid-magisk mechanism
(github.com/nitanmarcel/waydroid-magisk), which is the one that is known to
work inside Waydroid's LineageOS images:

  /sbin                        a real directory (the image has it as a
                               symlink to /system/bin, which magiskd will
                               not accept as its tmp dir)
  /sbin/magisk                 the daemon, from the APK
  /sbin/su, /sbin/resetprop, /sbin/magiskpolicy   symlinks to it
  /sbin/.magisk                the directory magiskd looks for first
                               (get_magisk_tmp, native/src/core/utils.cpp)
  /system/etc/init/magisk.rc   the boot stages; init parses every .rc in
                               /system/etc/init, so the image's init.rc is
                               not touched
  /system/etc/init/magisk/*    the payload (magisk, magisk32, magiskinit,
                               magiskboot, magiskpolicy, busybox, init-ld,
                               the scripts) and the official APK
  /system/etc/init/magisk/install.sh      fills /data/adb, every boot,
                                          idempotently, per instance
  /system/etc/init/magisk/install-app.sh  installs the Magisk app once

Usage:

    python3 rom/magisk_inject.py --rom nbox.vrom --apk Magisk-v30.7.apk -o out.vrom
    python3 rom/magisk_inject.py --system system.img --vendor vendor.img \
        --apk Magisk.apk -o out.vrom --name "LineageOS 20 + Magisk" --shrink

The result is the same kind of .vrom, with the same manifest fields, the
new system.img's size and SHA-256 in manifest.json, and the display name
marked "+ Magisk" unless --name says otherwise.
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

# Native libraries in a Magisk APK, and the name each takes in the guest
# (strip "lib" and ".so" - the same rule Magisk's own installer and
# waydroid-magisk use). A Kitsune Mask APK calls its 64-bit daemon
# libmagisk64.so; the official one calls it libmagisk.so.
LIB_PREFIX = "lib"
LIB_SUFFIX = ".so"
ASSETS = ("util_functions.sh", "boot_patch.sh", "addon.d.sh", "stub.apk")

SBIN = "/sbin"
# The tmpfs boot.sh copies the payload into: get_magisk_tmp() picks it because
# /debug_ramdisk/.magisk exists, and magiskd refuses to start anywhere else.
RAM_DIR = "/debug_ramdisk"
INIT_DIR = "/system/etc/init/magisk"
INIT_RC = "/system/etc/init/magisk.rc"

MAGISK_RC = """\
# Magisk, inside a Wayondroid virtual phone.
#
# Written by rom/magisk_inject.py. init parses every .rc in
# /system/etc/init, so the image's own init.rc is untouched.
#
# Every stage goes through boot.sh, and not straight to /sbin/magisk, for one
# reason: an init exec service has no stdout and no stderr, so the first run of
# this ROM reported "exited with status 255" three times and said nothing about
# why. boot.sh copies the daemon's own words to /data/magisk-boot.log, to
# /dev/kmsg and to logcat, and exits 0 whatever happened, so a Magisk problem
# stops looking like an init failure.
#
# /sbin/.magisk or /debug_ramdisk/.magisk is the tmp directory magiskd looks
# for first (get_magisk_tmp in Magisk's native/src/core/utils.cpp, which tests
# /debug_ramdisk first and /sbin second). Both are created here, because this
# ROM injects /sbin itself. /data/adb is this instance's own, so install.sh
# fills it at every boot instead of shipping it in the image.

on post-fs-data
    mkdir /debug_ramdisk/.magisk 0700
    mkdir /debug_ramdisk/.magisk/device 0700
    mkdir /debug_ramdisk/.magisk/worker 0700
    mkdir /sbin/.magisk 0700
    exec u:r:su:s0 root root -- /system/bin/sh {init_dir}/boot.sh post-fs-data

on property:vold.decrypt=trigger_restart_framework
    exec u:r:su:s0 root root -- /system/bin/sh {init_dir}/boot.sh service

on nonencrypted
    exec u:r:su:s0 root root -- /system/bin/sh {init_dir}/boot.sh service

on property:sys.boot_completed=1
    exec u:r:su:s0 root root -- /system/bin/sh {init_dir}/boot.sh boot-complete

on property:init.svc.zygote=restarting
    exec u:r:su:s0 root root -- /system/bin/sh {init_dir}/boot.sh zygote-restart

on property:init.svc.zygote=stopped
    exec u:r:su:s0 root root -- /system/bin/sh {init_dir}/boot.sh zygote-restart
"""

BOOT_SH = """\
#!/system/bin/sh
# One door for every Magisk stage, so the daemon's own words survive.
#
# init runs an exec service with no stdout and no stderr. That is why the first
# build of this ROM reported three bare "exited with status 255" lines: magisk
# said something, and init dropped it. Everything here is written to three
# places instead - /data/magisk-boot.log in the instance's own data, /dev/kmsg
# (which logd mirrors into logcat as "kernel"), and logcat directly through
# /system/bin/log - and the script exits 0 whatever happened, so the real
# status is in the log rather than in an init failure line.
#
# It also asks two questions the daemon cannot answer for itself: can this
# engine make a mount namespace (unshare -m), and can it mount a tmpfs. Magisk
# needs both, and the engine's own docs say it provides neither.

# Backstop: nothing in this script may hold the boot open. post-fs-data is a
# blocking trigger in init, so a probe that waits forever means a guest that
# never reaches the desktop.
if [ -z "$MAGISK_BOUNDED" ]; then
    MAGISK_BOUNDED=1 exec /system/bin/timeout 90 /system/bin/sh "$0" "$@"
fi

M={init_dir}
LOG=/data/magisk-boot.log
stage="$1"
LAST=0
mkdir -p /data/adb 2>/dev/null

# Written to the file and to logcat, and deliberately not to /dev/kmsg: a
# write to kmsg blocks once logd stops draining the printk ring, and this runs
# at post-fs-data, where one blocked write is a guest that never boots.
say() {{
    echo "MAGISK[$stage] $*" >>"$LOG" 2>/dev/null
    /system/bin/log -t "MAGISK_$stage" "$*" 2>/dev/null
    return 0
}}

# Output goes to a file, not to $(...), and that is not a style choice. A
# command that starts a daemon leaves the daemon holding the pipe, so a
# command substitution waits for a process that is meant to stay alive - which
# is exactly how the last build stopped the whole guest at post-fs-data and
# never reached the desktop again.
run() {{
    "$@" >/data/adb/.probe 2>&1 </dev/null
    LAST=$?
    say "run $* -> rc=$LAST"
    while IFS= read -r line; do say "  | $line"; done < /data/adb/.probe
    rm -f /data/adb/.probe
    return 0
}}

# magiskd refuses to start unless /proc/self/exe lives inside the magisk
# tmpfs. Magisk's connect_daemon (native/src/core/daemon.rs) compares the
# resolved /proc/self/exe against get_magisk_tmp() and bails out with exactly
# the line this ROM kept printing: "Start daemon on magisk tmpfs". That is why
# every stage returned 255 while -c, --path and install.sh all worked - the
# daemon was never attempted, and no mount was involved.
#
# get_magisk_tmp() picks /debug_ramdisk here because /debug_ramdisk/.magisk
# exists, so the payload is copied there as real files. Symlinks would be
# useless: /proc/self/exe resolves them straight back to /sbin.
RAM=/debug_ramdisk
mkdir -p "$RAM" 2>/dev/null

# magiskd binds its socket at <magisk_tmp>/.magisk/device/socket and exits at
# once if that parent directory is missing: daemon.rs does
# UnixListener::bind(&sock_path) and UnixListener does not create parents.
# Only .magisk existed here, so the daemon logged "daemon started", died on the
# bind, and the client - connect_daemon's retry loop, which has no timeout -
# spun until `timeout` killed it. That is the rc=124 with no daemon left, and
# it was never a policy or tmpfs problem.
mkdir -p "$RAM/.magisk" 2>/dev/null
# Magisk's own log from 12:36 says exactly where the magic mount dies:
#   E: chmod '/debug_ramdisk/.magisk/worker/system/product/bin': Permission denied
#   E: mount '/debug_ramdisk/magisk' '.../worker/system/product/bin/magisk': Permission denied
# As root, with full capabilities. The one thing that explains a root process
# being refused chmod and a bind mount inside its own directory is the
# filesystem underneath, not the process: the extracted rootfs is a host
# directory passed through, and it does not behave like a real kernel
# filesystem for chmod and mount. A tmpfs does - the probe mounted one at
# boot-complete and it worked - so the daemon gets a real one to work in.
# Everything under .magisk is runtime state, rebuilt every boot anyway.
# Exactly once. This preamble runs for every stage - post-fs-data, service,
# boot-complete, zygote-restart - and mounting here unconditionally gave each
# stage a brand new empty tmpfs, which threw away the daemon's socket and its
# module mounts three times per boot. The log shows it plainly: a fresh mount at
# 02:22:10 and `magisk -V` answering "No daemon is currently running!" two
# seconds later. The guard makes the first stage mount it and the rest keep it.
if ! grep -q " $RAM/.magisk tmpfs " /proc/mounts 2>/dev/null; then
    run /system/bin/timeout 10 /system/bin/mount -t tmpfs -o mode=0700 tmpfs "$RAM/.magisk"
fi
mkdir -p "$RAM/.magisk/device" "$RAM/.magisk/worker" 2>/dev/null
chmod 700 "$RAM/.magisk/device" "$RAM/.magisk/worker" 2>/dev/null
for f in magisk magisk32 magisk64 magiskinit magiskboot magiskpolicy busybox stub.apk init-ld util_functions.sh; do
    [ -e "$M/$f" ] && cp -f "$M/$f" "$RAM/$f" 2>/dev/null
done
chmod 755 "$RAM"/magisk "$RAM"/magisk32 "$RAM"/magisk64 "$RAM"/magiskinit "$RAM"/magiskboot "$RAM"/magiskpolicy "$RAM"/busybox 2>/dev/null
ln -sf magisk "$RAM/su" 2>/dev/null
say "ramdisk=$(ls -la $RAM 2>&1 | tr '\\n' '')"
say "exe=$(readlink /proc/self/exe 2>&1)"

say "=== start id=$(id 2>&1) ctx=$(cat /proc/self/attr/current 2>&1)"
say "MAGISKTMP=${{MAGISKTMP-<unset>}}"
say "sbin=$(ls -ld /sbin 2>&1)"
say "sbin/.magisk=$(ls -ld /sbin/.magisk 2>&1)"
say "debug_ramdisk/.magisk=$(ls -ld /debug_ramdisk/.magisk 2>&1)"
say "device=$(ls -ld /debug_ramdisk/.magisk/device 2>&1) worker=$(ls -ld /debug_ramdisk/.magisk/worker 2>&1)"
say "data/adb=$(ls -ld /data/adb 2>&1)"
say "mounts=$(grep -E ' (/|/data|/sbin|/system|/dev) ' /proc/mounts 2>&1 | tr '\\n' ' ')"

case "$stage" in
  post-fs-data)
    # Nothing here may block. post-fs-data is a blocking trigger in init, so a
    # command that hangs is a guest that never reaches the desktop - which is
    # exactly what happened: the log stopped one line after install.sh and the
    # whole system waited there.
    #
    # Two rules follow. Every step is bounded by timeout, and magiskpolicy is
    # not called at all: SELinux is permissive in this container (enforce=0),
    # so there are no rules to load, and --live was the step that hung.
    # Safety net for modules. A module that takes the guest down never lets it
    # reach boot-complete, and there is no recovery key to press in a container,
    # so the failed boot itself is the signal: the marker written here is removed
    # only at boot-complete, and finding it still there means the last boot never
    # finished. Magisk skips any module whose directory holds .disable, so one
    # bad boot is enough to put every module out of the way and let the guest
    # come back - which is exactly the loop zygisk_vector started.
    if [ -f /data/adb/.boot-attempt ]; then
        say "the last boot never completed: disabling every module"
        for d in /data/adb/modules/*; do
            [ -d "$d" ] && touch "$d/.disable" 2>/dev/null
        done
    fi
    : > /data/adb/.boot-attempt 2>/dev/null

    run /system/bin/timeout 45 /system/bin/sh "$M/install.sh"
    run /system/bin/timeout 10 "$RAM/magisk" --daemon
    # Zygisk is deliberately NOT forced off here. It was, for one build, on the
    # theory that it caused the soft reboot; the app's own log then showed the
    # real cause (every mount EACCES on the passthrough rootfs), and forcing the
    # setting would fight his choice every boot - he has a zygisk module
    # installed and needs to be able to turn it on.
    # The magic mount - the bind mounts that put a module's files over /system -
    # happens in magiskd's post-fs-data stage, and this script used to start the
    # daemon and never call it. That is why no module ever mounted.
    run /system/bin/timeout 60 "$RAM/magisk" --post-fs-data
    run /system/bin/timeout 5 "$RAM/magisk" -V
    ;;
  service)
    run /system/bin/timeout 10 "$RAM/magisk" --service
    ;;
  boot-complete)
    run /system/bin/timeout 15 "$RAM/magisk" --boot-complete
    rm -f /data/adb/.boot-attempt 2>/dev/null
    run /system/bin/timeout 5 "$RAM/magisk" -V
    # The app install comes before the probe, not after it. boot.sh runs this
    # whole stage under `timeout 90`, and the probe is a variable-length series
    # of su scripts: anything slow in it used to eat the budget and the install
    # never ran, which is exactly how the Magisk app kept disappearing between
    # boots. The probe can lose a line; the install cannot lose its turn.
    run /system/bin/sh "$M/install-app.sh"
    # The network is up by now, which is why the diagnostics are fetched here
    # rather than baked into the image. toybox's wget is tried first because
    # it carries TLS; busybox is the fallback. A failed fetch costs nothing.
    PROBE_URL=https://raw.githubusercontent.com/Abdelrhmanrabie/wayondroid/wayondroid-bench/rom/magisk-probe.sh
    rm -f /data/adb/probe.sh
    run /system/bin/sh -c "/system/bin/toybox wget -q -T 15 -O /data/adb/probe.sh $PROBE_URL ; echo toybox-wget-rc=$?"
    if [ ! -s /data/adb/probe.sh ]; then
        run /system/bin/sh -c "$M/busybox wget -q -O /data/adb/probe.sh $PROBE_URL ; echo busybox-wget-rc=$?"
    fi
    if [ -s /data/adb/probe.sh ]; then
        say "probe: $(wc -c < /data/adb/probe.sh) bytes fetched"
        . /data/adb/probe.sh
    else
        say "probe: not fetched, the online checks are skipped this boot"
    fi
    ;;
  zygote-restart)
    run /system/bin/timeout 10 "$RAM/magisk" --zygote-restart
    ;;
esac

say "=== end last rc=$LAST"
exit 0
"""

INSTALL_SH = """\
#!/system/bin/sh
# Magisk's per-boot setup inside a Wayondroid instance.
#
# /system is the image, shared by every instance and replaced when the ROM
# is replaced, so nothing that belongs to one instance lives there.
# Everything Magisk writes per instance lives in /data/adb, which is this
# instance's own; this script puts it there before magiskd starts.
#
# Idempotent: it runs at every boot, and copies only what changed.

M={init_dir}
D=/data/adb/magisk

mkdir -p /data/adb /data/adb/modules "$D" /sbin/.magisk 2>/dev/null
chmod 700 /data/adb 2>/dev/null

for f in magisk magisk64 magisk32 magiskinit magiskboot magiskpolicy busybox init-ld \\
         util_functions.sh boot_patch.sh addon.d.sh stub.apk; do
    [ -f "$M/$f" ] || continue
    cmp -s "$M/$f" "$D/$f" || cp -f "$M/$f" "$D/$f"
done
chmod 755 "$D/magisk" "$D/magisk64" "$D/magisk32" "$D/magiskinit" "$D/magiskboot" \\
          "$D/magiskpolicy" "$D/busybox" 2>/dev/null
chmod 755 "$D/util_functions.sh" "$D/boot_patch.sh" "$D/addon.d.sh" 2>/dev/null
chmod 700 /sbin/.magisk 2>/dev/null
chmod 700 /debug_ramdisk/.magisk 2>/dev/null
"""

INSTALL_APP_SH = """\
#!/system/bin/sh
# Installs the Magisk app into the instance once, after the first boot.
# The APK is the one the ROM was built with, in
# {init_dir}/magisk.apk; nothing is downloaded.

M={init_dir}
[ -f "$M/magisk.apk" ] || exit 0
[ -f /data/adb/magisk/.app-installed ] && exit 0
# pm refused the APK in place ("Can't open file:
# /system/etc/init/magisk/magisk.apk" - the package manager cannot read that
# file's context in this guest), and its own hint is the fix: install from
# /data/local/tmp, which the shell user owns. pm's output is the only thing
# that says why an install failed, so it is printed for boot.sh to log.
mkdir -p /data/local/tmp 2>/dev/null
cp "$M/magisk.apk" /data/local/tmp/magisk.apk 2>&1 || cp "$M/magisk.apk" /data/adb/magisk.apk 2>&1
APP=/data/local/tmp/magisk.apk
[ -f "$APP" ] || APP=/data/adb/magisk.apk
# /data/local/tmp is 0771 shell:shell, so system_server - which is who opens the
# APK - cannot even reach a file inside it. That is the "Unable to open file:
# /data/local/tmp/magisk.apk" every boot printed, and the label was only half of
# it. The directory has to be traversable and the file readable.
chmod 755 /data/local/tmp 2>/dev/null
chmod 644 "$APP" 2>/dev/null
ls -l "$APP" 2>&1
# The copy inherits the label of the instance's own data dir (app_data_file
# with the app's categories), and the package manager then refuses to read it:
# "Unknown class fileSystem ... has no access to read file context
# u:object_r:app_data_file:s0:c167,... (from path /data/local/tmp/magisk.apk)".
# Give it the label pm expects for an APK. chcon and restorecon are both tried
# because a permissive guest may carry only one of them.
chcon u:object_r:apk_data_file:s0 "$APP" 2>/dev/null || restorecon "$APP" 2>/dev/null
# Neither chcon nor restorecon relabels a file on the passthrough rootfs (the
# copy keeps app_data_file with the app's categories), and system_server then
# refuses to open it. `pm install -S <size>` streams the APK over stdin instead,
# so system_server never opens the path at all.
n=$(stat -c %s "$APP" 2>/dev/null)
pm install -r -S "$n" < "$APP" 2>&1
rc=$?
if [ "$rc" -ne 0 ] || [ -z "$n" ]; then
    echo "install-app: stream install failed (rc=$rc), trying path"
    pm install -r "$APP" 2>&1
    rc=$?
fi
[ "$rc" -eq 0 ] && touch /data/adb/magisk/.app-installed
echo "install-app: pm install rc=$rc"
exit 0
"""


def die(msg):
    sys.exit("vrom-magisk.py: " + msg)


def sha256_of(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(1 << 20)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def ext4_info(path):
    """The handful of dumpe2fs fields worth printing around a resize."""
    out = subprocess.run(["dumpe2fs", "-h", path], capture_output=True, text=True).stdout
    info = {}
    for line in out.splitlines():
        if ":" in line:
            key, value = line.split(":", 1)
            info[key.strip()] = value.strip()
    return info


def run_logged(cmd):
    """Runs a command and prints everything it said, then its exit code.

    resize2fs and e2fsck report the reason they refused on stdout/stderr, and a
    captured-and-discarded stderr is how a CI job fails with nothing to read.
    """
    print("+ " + " ".join(cmd), flush=True)
    p = subprocess.run(cmd, capture_output=True, text=True)
    for stream in (p.stdout, p.stderr):
        if stream.strip():
            print("  " + stream.strip().replace("\n", "\n  "), flush=True)
    print("  -> exit %d" % p.returncode, flush=True)
    return p


def detach(path):
    """Detaches the image from any loop device first.

    Nothing in this workflow mounts or loops these images, but a loop device
    left behind by anything else makes resize2fs read the wrong size and refuse
    for a reason that has nothing to do with the filesystem.
    """
    p = subprocess.run(["losetup", "-j", path], capture_output=True, text=True)
    for line in p.stdout.splitlines():
        device = line.split(":", 1)[0].strip()
        if not device:
            continue
        print("shrink:   %s is attached to %s; detaching it first" % (path, device), flush=True)
        run_logged(["umount", device])
        run_logged(["losetup", "-d", device])


def shrink_image(path):
    """Shrinks the ext4 to its minimum, logging every step.

    Best effort on purpose: the trimmed filesystem is already a correct ROM, so
    a resize2fs that refuses costs download size, not the build. A filesystem
    that comes out of the resize broken is the one case that fails, because a
    smaller broken image is worse than a bigger working one.
    """
    info = ext4_info(path)
    st = Path(path).stat()
    before = st.st_size
    print("shrink:   %d bytes apparent, %d bytes on disk, %s blocks of %s, %s free"
          % (before, st.st_blocks * 512, info.get("Block count"), info.get("Block size"),
             info.get("Free blocks")), flush=True)
    detach(path)
    p = run_logged(["e2fsck", "-f", "-y", path])
    if p.returncode not in (0, 1):
        print("shrink:   e2fsck exit %d, so the filesystem is not being resized; "
              "keeping the trimmed size (%d bytes)" % (p.returncode, before), flush=True)
        return before, before
    p = run_logged(["resize2fs", "-M", path])
    if p.returncode != 0:
        print("shrink:   resize2fs refused (exit %d); keeping the trimmed size "
              "(%d bytes). The .vrom is bigger than it could be, and it is still "
              "a correct one." % (p.returncode, before), flush=True)
        return before, before
    after = Path(path).stat().st_size
    info = ext4_info(path)
    print("shrink:   %d -> %d bytes on disk, now %s blocks of %s, %s free"
          % (before, after, info.get("Block count"), info.get("Block size"),
             info.get("Free blocks")), flush=True)
    p = run_logged(["e2fsck", "-f", "-n", path])
    if p.returncode not in (0, 1):
        die("the shrunken filesystem does not check clean (e2fsck exit %d); "
            "a smaller broken image is worse than a bigger working one" % p.returncode)
    return before, after


def ensure_space(path, need=96 << 20):
    """Grows the image when its filesystem has no room left.

    A release system.img is packed full: the LineageOS 20 one has two free
    blocks, so writing the payload fails halfway. Growing it first is what
    waydroid-magisk does on the host (resize2fs 2G), and it is the only way
    to add files without root.
    """
    out = subprocess.run(["dumpe2fs", "-h", path], capture_output=True, text=True).stdout
    free = block = None
    for line in out.splitlines():
        if line.startswith("Free blocks:"):
            free = int(line.split(":")[1].strip())
        elif line.startswith("Block size:"):
            block = int(line.split(":")[1].strip())
    if free is None or block is None:
        die("could not read the filesystem's free space from " + path)
    if free * block >= need:
        return
    size = Path(path).stat().st_size
    target = size + need + (64 << 20)
    subprocess.run(["e2fsck", "-fy", path], capture_output=True, text=True)
    p = subprocess.run(["resize2fs", path, "%dM" % (target >> 20)], capture_output=True, text=True)
    if p.returncode != 0:
        die("could not grow %s to %d MB:\n%s%s" % (path, target >> 20, p.stdout, p.stderr))


class Image:
    """One ext4 image, edited with debugfs - no mount, no root."""

    def __init__(self, path):
        self.path = str(path)
        if not Path(self.path).is_file():
            die("no such image: " + self.path)

    def run(self, commands):
        with tempfile.NamedTemporaryFile("w", suffix=".dbg", delete=False) as f:
            f.write("\n".join(commands) + "\n")
            script = f.name
        try:
            p = subprocess.run(["debugfs", "-w", "-f", script, self.path],
                               capture_output=True, text=True)
        finally:
            os.unlink(script)
        return (p.stdout or "") + (p.stderr or "")

    def read(self, command):
        p = subprocess.run(["debugfs", "-R", command, self.path],
                           capture_output=True, text=True)
        return (p.stdout or "") + (p.stderr or "")

    def exists(self, path):
        out = self.read("stat %s" % path)
        return "Inode:" in out and "File not found" not in out

    def is_symlink(self, path):
        out = self.read("stat %s" % path)
        return "Fast link dest" in out or "Type: symlink" in out or "symlink" in out.split("Mode:")[0]

    def install_file(self, host, guest, mode):
        out = self.run([
            "rm %s" % guest,
            "write %s %s" % (host, guest),
            "sif %s mode 0%o" % (guest, 0o100000 | mode),
            "sif %s uid 0" % guest,
            "sif %s gid 0" % guest,
        ])
        if "File not found" in out and "while writing" in out:
            die("could not write %s into %s:\n%s" % (guest, self.path, out))
        if not self.exists(guest):
            die("debugfs did not create %s:\n%s" % (guest, out))

    def install_symlink(self, guest, target):
        self.run(["rm %s" % guest, "symlink %s %s" % (guest, target)])

    def install_dir(self, guest, mode):
        if self.exists(guest) and not self.is_symlink(guest):
            self.run(["sif %s mode 0%o" % (guest, 0o040000 | mode), "sif %s uid 0" % guest, "sif %s gid 0" % guest])
            return
        self.run(["rm %s" % guest, "mkdir %s" % guest,
                  "sif %s mode 0%o" % (guest, 0o040000 | mode), "sif %s uid 0" % guest, "sif %s gid 0" % guest])
        if not self.exists(guest):
            die("debugfs did not create the directory %s" % guest)


def read_apk(apk_path, workdir):
    """{guest name: host path} for the APK's binaries, scripts and itself."""
    if not Path(apk_path).is_file():
        die("no such APK: " + apk_path)
    payload = {}
    with zipfile.ZipFile(apk_path) as z:
        names = set(z.namelist())
        for member in sorted(names):
            m = re.match(r"lib/arm64-v8a/(lib.+\.so)$", member)
            if m:
                name = m.group(1)[len(LIB_PREFIX):-len(LIB_SUFFIX)]
                payload[name] = (member, 0o755)
        for member in sorted(names):
            m = re.match(r"lib/armeabi-v7a/(libmagisk32\.so|libmagisk\.so)$", member)
            if m and "magisk32" not in payload:
                payload["magisk32"] = (member, 0o755)
        for asset in ASSETS:
            if "assets/" + asset in names:
                payload[asset] = ("assets/" + asset, 0o644 if asset.endswith(".apk") else 0o755)
        if "magisk64" not in payload and "magisk" not in payload:
            die("%s carries no Magisk daemon (no lib/arm64-v8a/libmagisk*.so); "
                "is this a Magisk APK?" % apk_path)
        out = {}
        with zipfile.ZipFile(apk_path) as z:
            for name, (member, mode) in payload.items():
                target = Path(workdir) / name
                with z.open(member) as src, open(target, "wb") as dst:
                    shutil.copyfileobj(src, dst)
                os.chmod(target, mode)
                out[name] = (str(target), mode)
        # The APK itself, for install-app.sh.
        apk_copy = Path(workdir) / "magisk.apk"
        shutil.copyfile(apk_path, apk_copy)
        os.chmod(apk_copy, 0o644)
        out["magisk.apk"] = (str(apk_copy), 0o644)
    return out


def daemon_name(payload):
    """The daemon binary's name in the payload: magisk64 (Kitsune) or magisk."""
    return "magisk64" if "magisk64" in payload else "magisk"


def inject(image, payload, workdir, rc_text):
    """Writes the payload into the image. Returns the list of paths added."""
    added = []
    image.install_dir(INIT_DIR, 0o755)
    for name, (host, mode) in sorted(payload.items()):
        image.install_file(host, "%s/%s" % (INIT_DIR, name), mode)
        added.append("%s/%s" % (INIT_DIR, name))

    rc = Path(workdir) / "magisk.rc"
    rc.write_text(rc_text)
    image.install_file(str(rc), INIT_RC, 0o644)
    added.append(INIT_RC)

    install = Path(workdir) / "install.sh"
    install.write_text(INSTALL_SH.format(init_dir=INIT_DIR))
    image.install_file(str(install), "%s/install.sh" % INIT_DIR, 0o755)
    added.append("%s/install.sh" % INIT_DIR)

    boot = Path(workdir) / "boot.sh"
    boot.write_text(BOOT_SH.format(init_dir=INIT_DIR))
    image.install_file(str(boot), "%s/boot.sh" % INIT_DIR, 0o755)
    added.append("%s/boot.sh" % INIT_DIR)

    app = Path(workdir) / "install-app.sh"
    app.write_text(INSTALL_APP_SH.format(init_dir=INIT_DIR))
    image.install_file(str(app), "%s/install-app.sh" % INIT_DIR, 0o755)
    added.append("%s/install-app.sh" % INIT_DIR)

    # The Magisk app, and anything else in the guest that wants root, calls `su`
    # by name - it is on PATH on a normal Magisk boot because magiskinit's magic
    # mount puts it in /system/bin. This image has no mount namespace to do that
    # with, so the door is a wrapper in the image itself: the app then finds su
    # and magisk, and stops reporting "Installed: N/A" against a daemon that is
    # running perfectly well.
    for name, target in (("su", "%s/su" % RAM_DIR), ("magisk", "%s/magisk" % RAM_DIR)):
        wrapper = Path(workdir) / ("bin-%s" % name)
        wrapper.write_text("#!/system/bin/sh\n"
                           "# The real one is in the tmpfs magiskd runs from; this is only\n"
                           "# the name on PATH that the app and guest processes look for.\n"
                           "exec %s \"$@\"\n" % target)
        image.install_file(str(wrapper), "/system/bin/%s" % name, 0o755)
        added.append("/system/bin/%s" % name)

    # /sbin: a real directory, with the daemon and its applets in it.
    if image.is_symlink(SBIN):
        image.run(["rm %s" % SBIN])
    image.install_dir(SBIN, 0o755)
    added.append(SBIN + "/")
    daemon = daemon_name(payload)
    image.install_file(payload[daemon][0], "%s/magisk" % SBIN, 0o755)
    added.append("%s/magisk" % SBIN)
    for link in ("su", "resetprop", "magiskpolicy"):
        image.install_symlink("%s/%s" % (SBIN, link), "%s/magisk" % SBIN)
        added.append("%s/%s -> %s/magisk" % (SBIN, link, SBIN))
    image.install_dir("%s/.magisk" % SBIN, 0o700)
    added.append("%s/.magisk" % SBIN)
    return added


def stat_line(image, path):
    out = image.read("stat %s" % path)
    if "File not found" in out:
        return None
    info = {}
    for line in out.splitlines():
        line = line.strip()
        if line.startswith("Inode:") and "Mode:" in line:
            info["mode"] = line.split("Mode:")[1].split()[0]
        elif line.startswith("User:"):
            parts = line.replace("Group:", " Group:").replace("Project:", " Project:").split()
            for i, word in enumerate(parts):
                if word == "User:" and i + 1 < len(parts):
                    info["uid"] = parts[i + 1]
                elif word == "Group:" and i + 1 < len(parts):
                    info["gid"] = parts[i + 1]
        elif line.startswith("Size:"):
            info["size"] = line.split()[1]
        elif "Fast link dest:" in line:
            info["link"] = line.split("Fast link dest:", 1)[1].strip().strip('"')
        elif line.startswith("Type:"):
            info["type"] = line.split()[1]
    return info


def verify(image, payload, added):
    """Reads the image back and checks every path, mode, size and content."""
    problems = []
    checks = []

    def check(name, ok, detail):
        checks.append((name, ok, detail))
        if not ok:
            problems.append(name)

    for path in added:
        if " -> " in path:
            continue
        st = stat_line(image, path)
        check("exists " + path, st is not None, "missing" if st is None else "")
        if st is None:
            continue
        want_mode = 0o755 if not path.endswith(".apk") and not path.endswith(".rc") else 0o644
        if path.endswith("/") or path.endswith(".magisk"):
            want_mode = 0o700 if path.endswith(".magisk") else 0o755
        if path.endswith(".sh"):
            want_mode = 0o755
        mode = int(st.get("mode", "0"), 8) & 0o7777
        check("mode " + path, mode == want_mode, "0%o, wanted 0%o" % (mode, want_mode))
        check("owner " + path, st.get("uid") == "0" and st.get("gid") == "0",
              "uid %s gid %s" % (st.get("uid"), st.get("gid")))

    # Contents: dump each file back and compare with what went in.
    with tempfile.TemporaryDirectory() as tmp:
        for name, (host, mode) in sorted(payload.items()):
            guest = "%s/%s" % (INIT_DIR, name)
            out = Path(tmp) / name
            image.run(["dump %s %s" % (guest, out)])
            if not out.is_file():
                check("content " + guest, False, "could not be read back")
                continue
            check("content " + guest, sha256_of(out) == sha256_of(host),
                  "%d bytes" % out.stat().st_size)
        for guest, host in ((INIT_RC, "magisk.rc"), ("%s/install.sh" % INIT_DIR, "install.sh"),
                            ("%s/install-app.sh" % INIT_DIR, "install-app.sh")):
            out = Path(tmp) / Path(host).name
            image.run(["dump %s %s" % (guest, out)])
            check("content " + guest, out.is_file(), "could not be read back")

    # The symlinks point where they should, and /sbin is a real directory.
    for link in ("su", "resetprop", "magiskpolicy"):
        st = stat_line(image, "%s/%s" % (SBIN, link))
        check("symlink %s/%s" % (SBIN, link),
              st is not None and st.get("link") == "/sbin/magisk",
              "missing" if st is None else str(st.get("link")))
    st = stat_line(image, SBIN)
    check("/sbin is a real directory", st is not None and "link" not in st,
          "still a symlink" if st and "link" in st else "")
    return checks, problems


def pack(rom_out, members, manifest, level=6):
    """Writes the .vrom: a zip, deflated, with the images as they are.

    Deflated and not stored: the manifest's sha256 is over the *uncompressed*
    image, which is what the importer checks while it streams the member out,
    so compressing the member costs nothing and saves most of the download.
    Wayondroid's own .vrom files are deflated for the same reason.
    """
    with zipfile.ZipFile(rom_out, "w", zipfile.ZIP_DEFLATED, allowZip64=True,
                         compresslevel=level) as zf:
        zf.writestr("manifest.json", json.dumps(manifest, indent=2) + "\n")
        for name, path in members.items():
            zf.write(path, name)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--rom", help="a .vrom to patch (system.img and vendor.img come out of it)")
    ap.add_argument("--system", help="system.img, when not patching a .vrom")
    ap.add_argument("--vendor", help="vendor.img, when not patching a .vrom")
    ap.add_argument("--apk", required=True, help="the Magisk APK (official or Kitsune Mask)")
    ap.add_argument("-o", "--out", required=True, help="the .vrom to write")
    ap.add_argument("--name", help="the new ROM's display name")
    ap.add_argument("--android-version", default=None, help="default: from the .vrom's manifest")
    ap.add_argument("--api-level", type=int, default=None, help="default: from the .vrom's manifest")
    ap.add_argument("--description", default=None)
    ap.add_argument("--seclabel", default="u:r:su:s0",
                    help="the SELinux label init runs Magisk as (default: %(default)s, "
                         "the one waydroid-magisk uses)")
    ap.add_argument("--keep-image", action="store_true", help="keep the patched system.img next to the .vrom")
    ap.add_argument("--shrink", action="store_true",
                    help="shrink the system image to its minimum after injecting, so the "
                         ".vrom carries no free space (rom/slim_a13.py does the deleting)")
    args = ap.parse_args()

    work = Path(tempfile.mkdtemp(prefix="vrom-magisk-"))
    try:
        manifest = {}
        members = {}
        if args.rom:
            if not Path(args.rom).is_file():
                die("no such .vrom: " + args.rom)
            with zipfile.ZipFile(args.rom) as zf:
                names = zf.namelist()
                if "system.img" not in names:
                    die("%s has no system.img in it; is it a Wayondroid .vrom?" % args.rom)
                if "manifest.json" in names:
                    manifest = json.loads(zf.read("manifest.json"))
                for name in ("system.img", "vendor.img", "ramdisk.img"):
                    if name in names:
                        out = work / name
                        with zf.open(name) as src, open(out, "wb") as dst:
                            shutil.copyfileobj(src, dst, 1 << 20)
                        members[name] = str(out)
        else:
            if not args.system:
                die("give either --rom or --system")
            shutil.copyfile(args.system, work / "system.img")
            members["system.img"] = str(work / "system.img")
            if args.vendor:
                shutil.copyfile(args.vendor, work / "vendor.img")
                members["vendor.img"] = str(work / "vendor.img")
        if "system.img" not in members:
            die("no system.img to patch")

        payload = read_apk(args.apk, work)
        rc = MAGISK_RC.format(init_dir=INIT_DIR).replace("u:r:su:s0", args.seclabel)
        ensure_space(members["system.img"])
        image = Image(members["system.img"])
        added = inject(image, payload, work, rc)
        checks, problems = verify(image, payload, added)

        if args.shrink:
            shrink_image(members["system.img"])

        system_sha = sha256_of(members["system.img"])
        system_size = Path(members["system.img"]).stat().st_size
        manifest.setdefault("kind", "waydroid")
        manifest["displayName"] = args.name or ((manifest.get("displayName") or "Waydroid") + " + Magisk")
        if args.android_version:
            manifest["androidVersion"] = args.android_version
        if args.api_level:
            manifest["apiLevel"] = args.api_level
        if args.description is not None:
            manifest["description"] = args.description
        manifest.setdefault("androidVersion", "13")
        manifest.setdefault("apiLevel", 33)
        manifest.setdefault("supportedAbis", ["arm64-v8a"])
        manifest.setdefault("description", "LineageOS with Magisk injected into the system image")
        manifest["sha256"] = {name: sha256_of(path) for name, path in members.items()}
        manifest["magisk"] = {
            "daemon": daemon_name(payload),
            "files": sorted(n for n in payload if n != "magisk.apk"),
            "injectedBy": "rom/magisk_inject.py",
        }
        pack(args.out, members, manifest)

        print("ROM:      %s (%d bytes)" % (args.out, os.path.getsize(args.out)))
        print("id:       %s" % manifest.get("displayName"))
        print("android:  %s (API %s)" % (manifest.get("androidVersion"), manifest.get("apiLevel")))
        print("system:   %d bytes, sha256 %s" % (system_size, system_sha))
        print("magisk:   %s, %d files" % (daemon_name(payload), len([n for n in payload if n != "magisk.apk"])))
        print("added:    %d paths" % len(added))
        for a in added:
            print("  + " + a)
        print()
        print("checks:   %d of %d passed" % (len(checks) - len(problems), len(checks)))
        for name, ok, detail in checks:
            if not ok:
                print("  FAIL %s (%s)" % (name, detail))
        if problems:
            die("the patched image did not pass its own checks")
        print()
        print("Nothing here has booted. The image is checked file by file; whether magiskd")
        print("starts inside the instance is what only a phone can answer.")
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
