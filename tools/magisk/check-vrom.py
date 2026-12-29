#!/usr/bin/env python3
"""Checks a .vrom before it is handed to anyone.

The same things the app's importer will look at, plus the ones a download can
spoil: the archive is intact, manifest.json is there, every member's SHA-256
matches what the manifest says, and the manifest carries what the app needs
to offer the ROM.

    python3 check-vrom.py lineage20-magisk.vrom

Exit status 0 when everything matches, 1 with the reason when it does not.
"""

import hashlib
import json
import sys
import zipfile

REQUIRED = ("kind", "displayName", "androidVersion", "apiLevel", "supportedAbis", "sha256")


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: check-vrom.py FILE.vrom")
    path = sys.argv[1]
    problems = []
    try:
        with zipfile.ZipFile(path) as z:
            bad = z.testzip()
            if bad is not None:
                problems.append("the archive is damaged at " + bad)
            names = z.namelist()
            for want in ("manifest.json", "system.img"):
                if want not in names:
                    problems.append("no " + want + " in the archive")
            if "manifest.json" not in names:
                report(path, problems)
                return
            manifest = json.loads(z.read("manifest.json"))
            for key in REQUIRED:
                if key not in manifest:
                    problems.append("manifest.json has no " + key)
            hashes = manifest.get("sha256") or {}
            for name in names:
                if name == "manifest.json":
                    continue
                h = hashlib.sha256()
                with z.open(name) as f:
                    for chunk in iter(lambda: f.read(1 << 20), b""):
                        h.update(chunk)
                if name not in hashes:
                    problems.append(name + " is in the archive but not in manifest.json")
                elif hashes[name] != h.hexdigest():
                    problems.append("%s: sha256 %s, manifest says %s" % (name, h.hexdigest(), hashes[name]))
                else:
                    print("%-12s %12d bytes  sha256 ok" % (name, z.getinfo(name).file_size))
            print("name:    %s" % manifest.get("displayName"))
            print("android: %s (API %s)" % (manifest.get("androidVersion"), manifest.get("apiLevel")))
            print("abis:    %s" % ", ".join(manifest.get("supportedAbis") or []))
            magisk = manifest.get("magisk") or {}
            if magisk:
                print("magisk:  %s, %d files" % (magisk.get("daemon"), len(magisk.get("files") or [])))
    except zipfile.BadZipFile as e:
        problems.append("not a zip: %s" % e)
    report(path, problems)


def report(path, problems):
    print()
    if problems:
        for p in problems:
            print("FAIL " + p)
        sys.exit(1)
    print("%s is consistent" % path)


if __name__ == "__main__":
    main()
