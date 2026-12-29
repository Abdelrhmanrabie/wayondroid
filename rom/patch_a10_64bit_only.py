#!/usr/bin/env python3
"""Makes a 17.1 (Android 10) Waydroid image pair 64-bit only, in place.

The image is a 64_32 build: it advertises armeabi-v7a/armeabi and starts a
second, 32-bit zygote. On a phone whose kernel has no AArch32 (the A34's
Dimensity 1080 on One UI is one) every 32-bit binary fails with ENOEXEC, and
zygote_secondary's own onrestart trigger kills the 64-bit zygote before boot
finishes: the guest never gets past the splash.

Everything here is done with debugfs on the image files, so no root and no
mount is needed:

  init.zygote64_32.rc   truncated at the zygote_secondary service, written back
                        under the same name and as init.zygote64.rc, so whichever
                        name ro.zygote resolves to there is only one zygote
  /init.rc              its "start zygote_secondary" commands removed
  /system/build.prop    ro.zygote=zygote64, abilist arm64-v8a only
  /vendor/build.prop    the vendor abilist properties, same

The 32-bit binaries stay in the image. Removing their service files is the
engine's job at prep time, where it knows whether the host really has AArch32.

Usage: rom/patch_a10_64bit_only.py images-dir [--system system.img] [--vendor vendor.img]
"""

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ZYGOTE_RC = "/init.zygote64_32.rc"
ZYGOTE_RC_64 = "/init.zygote64.rc"
INIT_RC = "/init.rc"
# The system image is system-as-root, the vendor image's root is /vendor itself.
PROP_FILES = ("/system/build.prop", "/vendor/build.prop", "/build.prop", "/odm/etc/build.prop")


def dbg(img: Path, cmd: str, write: bool = False) -> str:
    args = ["debugfs"] + (["-w"] if write else []) + ["-R", cmd, str(img)]
    proc = subprocess.run(args, capture_output=True, text=True)
    if write and proc.returncode != 0:
        raise SystemExit(f"debugfs failed on {img.name}: {cmd}\n{proc.stderr}")
    # debugfs reports "File not found" on stderr, so reads need both streams.
    return proc.stdout + proc.stderr


def read_file(img: Path, path: str) -> str | None:
    with tempfile.NamedTemporaryFile(delete=False) as tmp:
        local = Path(tmp.name)
    out = dbg(img, f"dump {path} {local}")
    if not local.exists() or local.stat().st_size == 0 or "File not found" in out:
        local.unlink(missing_ok=True)
        return None
    text = local.read_text(errors="surrogateescape")
    local.unlink()
    return text


def write_file(img: Path, path: str, text: str, mode: str = "0100644") -> None:
    with tempfile.NamedTemporaryFile("w", delete=False, errors="surrogateescape") as tmp:
        tmp.write(text)
        local = Path(tmp.name)
    dbg(img, f"rm {path}", write=True)  # absent is fine; debugfs says so on stderr
    dbg(img, f"write {local} {path}", write=True)
    dbg(img, f"sif {path} mode {mode}", write=True)
    dbg(img, f"sif {path} uid 0", write=True)
    dbg(img, f"sif {path} gid 0", write=True)
    local.unlink()


def zygote64_only(rc: str) -> str:
    at = rc.find("\nservice zygote_secondary")
    return rc if at < 0 else rc[: at + 1]


def props_64bit_only(prop: str) -> str:
    """Rewrites the ABI properties and forces a 64-bit zygote."""
    abilist = re.compile(r"ro\.([a-z0-9_]+\.)*product\.cpu\.abilist$")
    abilist32 = re.compile(r"ro\.([a-z0-9_]+\.)*product\.cpu\.abilist32$")
    out, seen_zygote = [], False
    for line in prop.splitlines():
        key = line.split("=", 1)[0]
        if abilist32.fullmatch(key):
            line = f"{key}="
        elif abilist.fullmatch(key):
            line = f"{key}=arm64-v8a"
        elif key == "ro.zygote":
            line, seen_zygote = "ro.zygote=zygote64", True
        out.append(line)
    if not seen_zygote:
        out.append("ro.zygote=zygote64")
    return "\n".join(out) + "\n"


def drop_secondary_starts(init_rc: str) -> str:
    keep = [ln for ln in init_rc.splitlines() if ln.strip() != "start zygote_secondary"]
    return "\n".join(keep) + "\n"


def list_dir(img: Path, path: str) -> list[str]:
    """Names in a directory, from debugfs's "ls -p" (/inode/mode/uid/gid/name/size/)."""
    out = dbg(img, f"ls -p {path}")
    names = []
    for line in out.splitlines():
        line = line.strip()
        if not line.startswith("/"):
            continue
        parts = line.split("/")
        if len(parts) < 7:
            continue
        name = parts[5]
        if name and name not in (".", ".."):
            names.append(name)
    return names


def resolve(img: Path, path: str) -> str | None:
    """The rc files name /vendor/bin/... but the vendor image's root IS /vendor,
    so the same file is /bin/... in it. Try the path as written, then with the
    image's own prefix removed."""
    for candidate in (path, path.removeprefix("/vendor"), path.removeprefix("/system")):
        if "File not found" not in dbg(img, f"stat {candidate}"):
            return candidate
    return None


def elf_class(img: Path, path: str, cache: dict[str, int | None]) -> int | None:
    if path in cache:
        return cache[path]
    found = resolve(img, path)
    if found is None:
        cache[path] = None
        return None
    path = found
    with tempfile.NamedTemporaryFile(delete=False) as tmp:
        local = Path(tmp.name)
    dbg(img, f"dump {path} {local}")
    head = local.read_bytes()[:20] if local.exists() else b""
    local.unlink(missing_ok=True)
    cls = 32 if head[:4] == b"\x7fELF" and head[4] == 1 else (64 if head[:4] == b"\x7fELF" else None)
    cache[path] = cls
    return cls


def drop_32bit_services(img: Path) -> list[str]:
    """Removes service files whose services are all 32-bit.

    init would restart each of them every few seconds forever on a kernel with
    no AArch32, which is pure noise and load. The binaries stay in the image;
    only the service definitions go."""
    removed, cache = [], {}
    for init_dir in ("/system/etc/init", "/vendor/etc/init", "/etc/init"):
        if "File not found" in dbg(img, f"stat {init_dir}"):
            continue
        for name in list_dir(img, init_dir):
            if not name.endswith(".rc"):
                continue
            rc = read_file(img, f"{init_dir}/{name}")
            if rc is None:
                continue
            services = re.findall(r"^\s*service\s+(\S+)\s+(\S+)", rc, re.MULTILINE)
            if not services:
                continue
            classes = [elf_class(img, path, cache) for _, path in services]
            if classes and all(c == 32 for c in classes):
                dbg(img, f"rm {init_dir}/{name}", write=True)
                removed.append(f"{init_dir}/{name} ({', '.join(n for n, _ in services)})")
    return removed


def patch(img: Path, drop_services: bool) -> list[str]:
    """Zygote, init.rc and the ABI properties. The vendor image has neither
    init.rc nor a zygote rc, so those parts are skipped when absent."""
    done = []
    rc = read_file(img, ZYGOTE_RC)
    if rc is None:
        done.append(f"{ZYGOTE_RC} not in this image")
    elif "service zygote_secondary" not in rc:
        done.append(f"{ZYGOTE_RC} already has no secondary zygote")
    else:
        only = zygote64_only(rc)
        write_file(img, ZYGOTE_RC, only)
        write_file(img, ZYGOTE_RC_64, only)
        done.append(f"{ZYGOTE_RC} and {ZYGOTE_RC_64}: zygote_secondary removed")

    init_rc = read_file(img, INIT_RC)
    if init_rc is None:
        done.append(f"{INIT_RC} not in this image")
    elif "start zygote_secondary" in init_rc:
        write_file(img, INIT_RC, drop_secondary_starts(init_rc))
        done.append(f"{INIT_RC}: start zygote_secondary removed")

    patched = 0
    for prop in PROP_FILES:
        text = read_file(img, prop)
        if text is None:
            continue
        edited = props_64bit_only(text)
        if edited != text:
            write_file(img, prop, edited)
            done.append(f"{prop}: ro.zygote=zygote64, arm64-v8a only")
        patched += 1
    if patched == 0:
        raise SystemExit(f"{img.name}: no build.prop at any of {', '.join(PROP_FILES)}")
    if drop_services:
        for line in drop_32bit_services(img):
            done.append(f"removed 32-bit-only service {line}")
    return done


def verify(img: Path) -> list[str]:
    problems = []
    for name in (ZYGOTE_RC, ZYGOTE_RC_64):
        rc = read_file(img, name)
        if rc is None:
            continue  # the vendor image carries neither
        if "service zygote " not in rc:
            problems.append(f"{name} has no 64-bit zygote service")
        if "zygote_secondary" in rc:
            problems.append(f"{name} still declares zygote_secondary")
    init_rc = read_file(img, INIT_RC) or ""
    if "start zygote_secondary" in init_rc:
        problems.append(f"{INIT_RC} still starts zygote_secondary")
    for prop in PROP_FILES:
        text = read_file(img, prop)
        if text is None:
            continue
        for line in text.splitlines():
            if line.startswith("ro.zygote=") and line != "ro.zygote=zygote64":
                problems.append(f"{prop}: {line}")
            if line.endswith(".product.cpu.abilist=arm64-v8a,armeabi-v7a,armeabi"):
                problems.append(f"{prop}: {line}")
    return problems


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("images", help="folder holding system.img and vendor.img")
    p.add_argument("--system", default="system.img")
    p.add_argument("--vendor", default="vendor.img")
    p.add_argument(
        "--keep-32bit-services",
        action="store_true",
        help="leave the service files of 32-bit-only HALs in place (they cannot run)",
    )
    args = p.parse_args()

    src = Path(args.images)
    targets = [src / args.system]
    if (src / args.vendor).is_file():
        targets.append(src / args.vendor)
    for img in targets:
        if not img.is_file():
            raise SystemExit(f"missing {img}")

    for img in targets:
        print(f"== {img.name}")
        for line in patch(img, not args.keep_32bit_services):
            print(f"   {line}")

    failed = False
    for img in targets:
        problems = verify(img)
        for problem in problems:
            print(f"ERROR: {img.name}: {problem}", file=sys.stderr)
            failed = True
        if not problems:
            print(f"   verified: {img.name} is 64-bit only")
    if failed:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
