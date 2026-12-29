#!/usr/bin/env bash
# Downloads one Waydroid image zip, proves it is the file we meant, and leaves the
# image at $DIR/$MEMBER.img whatever the archive calls it or however it nests it.
#
#   fetch-image.sh URL SHA256 DIR MEMBER
#
# Mirrors rename things: SourceForge serves through a redirect, the archive member
# has been seen as both system.img and a name built from the build, and a zip can
# carry a directory. So nothing here trusts a name it did not just find on disk.
set -euo pipefail

url="$1"; want="$2"; dir="$3"; member="$4"

mkdir -p "$dir"
zip="$dir/$member.zip"
echo "$member <- $url"
curl -fL --retry 5 --retry-delay 10 --retry-all-errors -o "$zip" "$url"

got=$(sha256sum "$zip" | cut -d' ' -f1)
if [ "$want" = "-" ]; then
    echo "$member: no sha256 pinned, got $got"
elif [ "$got" != "$want" ]; then
    echo "ERROR: $member.zip sha256 $got, expected $want" >&2
    exit 1
fi
unzip -tq "$zip"

# Unpack beside the zip and look for the image by content, not by assumption.
work="$dir/.unpack-$member"
rm -rf "$work"
mkdir -p "$work"
unzip -oq "$zip" -d "$work"
rm -f "$zip"

target="$work/$member.img"
if [ ! -f "$target" ]; then
    # Exactly one .img of any name is unambiguous; several means we need a better rule.
    found=$(find "$work" -type f -name '*.img' | sort)
    count=$(printf '%s\n' "$found" | grep -c . || true)
    if [ "$count" = "1" ]; then
        target="$found"
        echo "$member: archive named it $(basename "$target")"
    else
        echo "ERROR: $member: cannot tell which .img is the image ($count found)" >&2
        find "$work" -type f -name '*.img' -printf '%s %p\n' >&2 || ls -lR "$work" >&2
        exit 1
    fi
fi

if [ ! -s "$target" ]; then
    echo "ERROR: $member: image is empty: $target" >&2
    exit 1
fi

mv -f "$target" "$dir/$member.img"
rm -rf "$work"
echo "$member: $(stat -c '%s' "$dir/$member.img") bytes at $dir/$member.img"
