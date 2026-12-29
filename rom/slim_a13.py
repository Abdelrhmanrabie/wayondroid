#!/usr/bin/env python3
"""Trims a LineageOS 20 (Android 13) Waydroid system image.

Everything is done with debugfs on the image file, so no root and no mount are
needed, and the image is edited in place. Nothing here deletes anything the
framework boots through: the list below is weight that either cannot work in a
Waydroid instance at all (no NFC radio, no SIM, no printer, no camera) or is
compatibility ballast for a vendor partition we do not have.

What it does not touch, on purpose:

  /system/apex/com.android.vndk.current   the vendor image is ro.vndk.version=33,
                                          so this is the one the framework needs
  /system/framework, /system/lib64, /system/bin
  Settings, SystemUI, Trebuchet, PackageInstaller, DocumentsUI, MediaProvider,
  Telephony providers, keyguard and the settings providers
  /system/product/app/webview            184 MB, and half the apps on the system
                                          crash without it; left in
  LatinIME, Contacts, DeskClock, Etar, Gallery2, Jelly, Eleven
                                          the apps a person actually opens

Each entry carries the reason it goes, because "why is this missing" is the
question a stripped ROM always gets.

Usage:
  rom/slim_a13.py --system images/system.img              # delete, report bytes
  rom/slim_a13.py --system images/system.img --dry-run    # only report
  rom/slim_a13.py --system images/system.img --shrink     # also shrink the ext4
"""

import argparse
import re
import subprocess
import sys
from pathlib import Path

# (path, reason). Sizes are what the 20260927 VANILLA image actually holds.
PRUNE = [
    # A vendor built against vndk 33 does not load the v28-v30 libraries, and
    # nothing on the system side does either. This is the single biggest cut.
    ("/system/system_ext/apex/com.android.vndk.v28", "VNDK for a vendor we do not have (57.5 MB)"),
    ("/system/system_ext/apex/com.android.vndk.v29", "VNDK for a vendor we do not have (67.4 MB)"),
    ("/system/system_ext/apex/com.android.vndk.v30", "VNDK for a vendor we do not have (76.0 MB)"),

    # Hardware a container does not have. The framework does not bind any of
    # these at boot; they are apps that answer intents.
    ("/system/app/NfcNci", "no NFC radio (13.2 MB)"),
    ("/system/app/SecureElement", "no embedded secure element (0.2 MB)"),
    ("/system/app/SimAppDialog", "no SIM (0.4 MB)"),
    ("/system/app/CompanionDeviceManager", "no Bluetooth to pair with (2.0 MB)"),
    ("/system/app/PrintSpooler", "no printer (1.1 MB)"),
    ("/system/app/PrintRecommendationService", "no printer (0.1 MB)"),
    ("/system/priv-app/BuiltInPrintService", "no printer (0.6 MB)"),
    ("/system/priv-app/MtpService", "no USB host to talk MTP to (1.7 MB)"),
    ("/system/product/app/Aperture", "no camera (10.1 MB)"),
    ("/system/product/app/Recorder", "no capture path worth the space (3.8 MB)"),
    ("/system/system_ext/priv-app/EmergencyInfo", "no SIM to call from (12.1 MB)"),

    # Cosmetic and management extras.
    ("/system/app/EasterEgg", "an easter egg (5.2 MB)"),
    ("/system/app/BasicDreams", "daydream screensaver (0.2 MB)"),
    ("/system/priv-app/LiveWallpapersPicker", "live wallpaper picker (4.8 MB)"),
    ("/system/product/app/PhotoTable", "photo table daydream (0.5 MB)"),
    ("/system/product/app/Backgrounds", "LineageOS wallpaper pack (4.4 MB)"),
    ("/system/system_ext/priv-app/Seedvault", "backup app with no transport here (19.9 MB)"),

    # Fonts for scripts this ROM is not for. Arabic, Latin, Hebrew, Cyrillic,
    # Greek, Devanagari and the symbol fonts all stay.
    ("/system/fonts/NotoSerifCJK-Regular.ttc", "CJK serif (24.8 MB)"),
    ("/system/fonts/NotoSansCJK-Regular.ttc", "CJK sans (19.5 MB)"),
    ("/system/fonts/NotoColorEmojiLegacy.ttf", "pre-API-31 emoji font, superseded (9.5 MB)"),
]

LINE = re.compile(r"^\s*(\d+)\s+(\d+)\s+\(\d+\)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\S+\s+\S+)\s+(.+?)\s*$")

# What must still be there when this finishes. The list is the boot path and the
# apps the system is unusable without, checked by name rather than by size, so a
# prune list that grows a mistake fails here instead of on a phone.
REQUIRED = (
    "/system/bin/linker64",
    "/system/build.prop",
    "/system/framework/framework.jar",
    "/system/framework/arm64/boot.art",
    "/system/lib64/libc.so",
    "/system/apex/com.android.vndk.current",
    "/system/system_ext/priv-app/Settings/Settings.apk",
    "/system/system_ext/priv-app/SystemUI/SystemUI.apk",
    "/system/system_ext/priv-app/TrebuchetQuickStep/TrebuchetQuickStep.apk",
    "/system/priv-app/PackageInstaller/PackageInstaller.apk",
    "/system/priv-app/DocumentsUI/DocumentsUI.apk",
    "/system/product/app/webview/webview.apk",
    "/system/product/app/LatinIME/LatinIME.apk",
    "/system/fonts/NotoNaskhArabic-Regular.ttf",
    "/system/fonts/NotoColorEmoji.ttf",
    "/system/fonts/Roboto-Regular.ttf",
)


def die(msg):
    sys.exit("slim_a13.py: " + msg)


def dbg(img, cmd, write=False):
    args = ["debugfs"] + (["-w"] if write else []) + ["-R", cmd, str(img)]
    p = subprocess.run(args, capture_output=True, text=True)
    return p.stdout + p.stderr


def ls(img, path):
    """(name, size, is_dir) for one directory, from debugfs's `ls -l`."""
    out = dbg(img, "ls -l %s" % path)
    items = []
    for line in out.splitlines():
        m = LINE.match(line)
        if not m:
            continue
        mode, size, name = int(m.group(2), 8), int(m.group(5)), m.group(7)
        if name in (".", ".."):
            continue
        items.append((name, size, (mode & 0o170000) == 0o040000))
    return items


def collect(img, path):
    """Every file and directory under path, depth first, as (path, size, is_dir)."""
    st = dbg(img, "stat %s" % path)
    if "File not found" in st:
        return None
    is_dir = "Type: directory" in st or "(directory)" in st
    if not is_dir:
        # debugfs prints Size: twice (the inode's, then a fragment's), so take
        # the first one and stop.
        size = 0
        for line in st.splitlines():
            if "Size:" in line:
                try:
                    size = int(line.split("Size:")[1].split()[0])
                except (IndexError, ValueError):
                    size = 0
                break
        return [(path, size, False)]
    out = [(path, 0, True)]
    for name, size, child_dir in ls(img, path):
        out.extend(collect(img, path.rstrip("/") + "/" + name))
    return out


def free_bytes(img):
    out = subprocess.run(["dumpe2fs", "-h", str(img)], capture_output=True, text=True).stdout
    free = block = None
    for line in out.splitlines():
        if line.startswith("Free blocks:"):
            free = int(line.split(":")[1].strip())
        elif line.startswith("Block size:"):
            block = int(line.split(":")[1].strip())
    if free is None or block is None:
        die("could not read free space from " + str(img))
    return free * block


def guard(img):
    """Fails if the image lost something the boot path needs."""
    missing = [p for p in REQUIRED if "File not found" in dbg(img, "stat %s" % p)]
    if missing:
        die("the image lost something it needs:\n  " + "\n  ".join(missing))
    print("kept:     all %d required paths are still there" % len(REQUIRED))


def shrink(img):
    """Shrinks the ext4 to its minimum. resize2fs truncates the file itself."""
    before = Path(img).stat().st_size
    p = subprocess.run(["e2fsck", "-fy", str(img)], capture_output=True, text=True)
    if p.returncode not in (0, 1):
        die("e2fsck refused the image:\n%s%s" % (p.stdout[-2000:], p.stderr[-2000:]))
    p = subprocess.run(["resize2fs", "-M", str(img)], capture_output=True, text=True)
    if p.returncode != 0:
        die("resize2fs could not shrink the image:\n%s%s" % (p.stdout[-2000:], p.stderr[-2000:]))
    return before, Path(img).stat().st_size


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--system", required=True, help="system.img to trim, edited in place")
    ap.add_argument("--dry-run", action="store_true", help="report what would go, delete nothing")
    ap.add_argument("--shrink", action="store_true",
                    help="also shrink the ext4 to its minimum after deleting")
    args = ap.parse_args()

    img = Path(args.system)
    if not img.is_file():
        die("no such image: %s" % img)

    start_free = free_bytes(img)
    start_size = img.stat().st_size
    print("image:    %s" % img)
    print("before:   %d bytes on disk, %d bytes free inside the filesystem"
          % (start_size, start_free))
    print()

    script = []
    freed = 0
    removed = []
    for path, reason in PRUNE:
        entries = collect(img, path)
        if entries is None:
            print("  absent   %s  (%s)" % (path, reason))
            continue
        size = sum(s for _, s, is_dir in entries if not is_dir)
        print("  %-8s %10d  %s  (%s)" % ("would go" if args.dry_run else "remove", size, path, reason))
        freed += size
        removed.append((path, size))
        # Children before parents, so rmdir finds each one empty.
        for p, _, is_dir in sorted(entries, key=lambda e: -e[0].count("/")):
            script.append(("rmdir " if is_dir else "rm ") + p)

    print()
    print("files:    %d paths, %d bytes (%.1f MB)"
          % (len(script), freed, freed / (1 << 20)))
    if args.dry_run:
        guard(img)
        print("dry run:  nothing was deleted")
        return
    if not script:
        print("nothing to do")
        return

    import tempfile
    with tempfile.NamedTemporaryFile("w", suffix=".dbg", delete=False) as f:
        f.write("\n".join(script) + "\n")
        name = f.name
    try:
        p = subprocess.run(["debugfs", "-w", "-f", name, str(img)], capture_output=True, text=True)
        failed = [l for l in (p.stdout + p.stderr).splitlines()
                  if "File not found" in l or "not a directory" in l or "Directory not empty" in l]
        if p.returncode != 0:
            die("debugfs failed:\n%s" % (p.stdout[-2000:] + p.stderr[-2000:]))
        for line in failed[:10]:
            print("  warning: " + line)
    finally:
        Path(name).unlink(missing_ok=True)

    end_free = free_bytes(img)
    print("freed:    %d bytes now free inside the filesystem (was %d)" % (end_free, start_free))

    guard(img)

    if args.shrink:
        before, after = shrink(img)
        print("shrink:   %d -> %d bytes on disk (%.1f MB off the .vrom)"
              % (before, after, (before - after) / (1 << 20)))
    print()
    print("Not tested by booting: what this removes cannot be reached by the framework at")
    print("boot, but only a phone can prove the instance still comes up.")


if __name__ == "__main__":
    main()
