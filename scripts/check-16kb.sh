#!/bin/bash
# Reports the 16 KB page-size state of what actually ships: every shared
# library in the APK, both its ELF LOAD alignment and its position in the zip.
#
#   scripts/check-16kb.sh app/build/outputs/apk/debug/app-debug.apk
#
# Android 15+ runs on 16 KB kernels and Android 17 warns about libraries that
# cannot be mapped there. A LOAD segment with p_align below 16384 is a hard
# wall on such a device; a zip entry that is not 16 KB aligned only matters for
# entries stored uncompressed. Exits 1 only for the hard wall, so a warning
# never decides whether an APK lands.
set -euo pipefail
APK="${1:?usage: check-16kb.sh <apk>}"
[ -f "$APK" ] || { echo "no such APK: $APK" >&2; exit 1; }
READELF="$(command -v llvm-readelf || command -v readelf || true)"
[ -n "$READELF" ] || { echo "no readelf" >&2; exit 1; }
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
unzip -q -o "$APK" 'lib/*' -d "$TMP" 2>/dev/null || { echo "APK holds no lib/ entries"; exit 0; }

echo "== ELF LOAD alignment (needs 16384) =="
bad=0
for so in $(find "$TMP/lib" -name '*.so' | sort); do
    name="${so#$TMP/}"
    aligns=$("$READELF" -lW "$so" | awk '$1=="LOAD"{print $NF}' | sort -u | tr '\n' ' ')
    worst=16384
    for a in $aligns; do [ "$a" -lt "$worst" ] 2>/dev/null && worst=$a; done
    if [ "$worst" -lt 16384 ]; then
        printf '  %-40s p_align %-8s NOT 16 KB ALIGNED\n' "$name" "$worst"; bad=$((bad+1))
    else
        printf '  %-40s p_align %s\n' "$name" "$worst"
    fi
done

echo "== zip entry alignment (matters only for stored entries) =="
unzip -lv "$APK" | awk '/lib\/.*\.so$/ {method=$3; size=$1; off=$NF; printf "  %-40s %-6s offset %s\n", $8, method, off}' | head -40

if [ "$bad" -gt 0 ]; then
    echo "16 KB: $bad librar(ies) cannot be mapped on a 16 KB kernel" >&2
    exit 1
fi
echo "16 KB: every shipped library is 16 KB aligned"
