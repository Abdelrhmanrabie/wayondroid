#!/usr/bin/env python3
"""Prints the current Waydroid OTA image URLs, one "name url" line each.

The OTA index is JSON with the download under .response[0].url (not .url -
that is a different, older shape and it is the trap here).

    python3 ota-urls.py system
    python3 ota-urls.py vendor
    python3 ota-urls.py            # both
"""

import json
import sys
import urllib.request

INDEXES = {
    "system": "https://ota.waydro.id/system/lineage/waydroid_arm64_only/VANILLA.json",
    "vendor": "https://ota.waydro.id/vendor/waydroid_arm64_only/MAINLINE.json",
}


def resolve(name):
    with urllib.request.urlopen(INDEXES[name], timeout=60) as r:
        index = json.load(r)
    entry = index["response"][0]
    return entry["filename"], entry["url"]


def main():
    names = sys.argv[1:] or list(INDEXES)
    for name in names:
        if name not in INDEXES:
            sys.exit("ota-urls.py: unknown image %r (system, vendor)" % name)
        filename, url = resolve(name)
        print("%s\t%s\t%s" % (name, filename, url))


if __name__ == "__main__":
    main()
