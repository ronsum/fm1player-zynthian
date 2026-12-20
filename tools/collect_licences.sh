#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Ronald Summers and contributors
# Copies the licence texts of the firmware source trees into a bundle, so that a binary release carries them.
#   sh tools/collect_licences.sh BUNDLE_DIR        (run after build.sh and make bundle)
# Takes every LICENSE*, LICENSING*, COPYING*, NOTICE* and *OFL* (font licence) file, and every file in a LICENSES/ folder,
# from the trees build.sh downloaded (fm1vst-src/, extra-src/, with their submodules) and copies them to
# BUNDLE_DIR/licenses/, keeping their paths.
set -e
HERE=$(cd "$(dirname "$0")/.." && pwd)
[ -d "$1" ] || { echo "usage: $0 BUNDLE_DIR" >&2; exit 1; }
dest=$(cd "$1" && pwd)/licenses
cd "$HERE"
trees=""
for d in fm1vst-src extra-src; do [ -d "$d" ] && trees="$trees $d"; done
[ -n "$trees" ] || { echo "no firmware sources: run build.sh first" >&2; exit 1; }
rm -rf "$dest"; mkdir -p "$dest"
find $trees \( -name .git -o -name node_modules \) -prune -o -type f \
    \( -iname 'LICEN[CS]E*' -o -iname 'LICENSING*' -o -iname 'COPYING*' -o -iname 'NOTICE*' -o -iname '*OFL*' \
        -o -ipath '*/LICENSES/*' \) -print |
while read -r f; do
    mkdir -p "$dest/$(dirname "$f")"
    cp "$f" "$dest/$f"
done
n=$(find "$dest" -type f | wc -l)
[ "$n" -gt 0 ] || { echo "no licence files found in:$trees" >&2; exit 1; }
echo "licenses/: $n files from:$trees"
