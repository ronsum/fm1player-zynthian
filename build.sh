#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Ronald Summers and contributors
# Builds FM1Player with the firmwares you choose, then the plugin bundle. The Firmware port lists exactly the cores
# put in ./cores here.
#   sh build.sh                      no firmware (the plugin alone: add cores later, see README)
#   sh build.sh --all                all the firmwares this script knows
#   sh build.sh zen1 grimm           only those
#   sh build.sh --source --all       build every core from source (no download)
#   sh build.sh --list               the names
# For each firmware asked for, the core is first taken from FM1Player's current release (the bundle for this machine's
# architecture, which carries all the cores: FM1_RELEASE_REPO, default ronsum/fm1player-zynthian; FM1_RELEASE, a tag
# vX.Y.Z or "latest", the default, for the newest release). A core that cannot be downloaded is built from its own
# repository at the commit pinned in build_cores.sh / build_extra_cores.sh. --source skips the download (CI uses it:
# a release must carry the sources of the cores it ships, which tools/firmware_sources.sh takes from the build trees).
# Needs: build-essential lv2-dev python3, and curl or wget to download; to build cores from source also git cmake
# python3-pil python3-fonttools   (apt install ...)
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
VST="choralroot coralflower felucca fmini grimm"
EXTRA="echofield mutabledreams vector37 zen1"
REPO=${FM1_RELEASE_REPO:-ronsum/fm1player-zynthian}
RELEASE=${FM1_RELEASE:-latest}
DOWNLOAD=1; WANT=""
for a in "$@"; do
    case "$a" in
        --list) echo $VST $EXTRA; exit 0 ;;
        --all) WANT="$WANT $VST $EXTRA" ;;
        --source) DOWNLOAD=0 ;;
        -*) echo "unknown option '$a' (sh build.sh [--source] [--all | NAME...] | --list)"; exit 1 ;;
        *)  case " $VST $EXTRA " in *" $a "*) WANT="$WANT $a" ;;
                *) echo "unknown firmware '$a' (sh build.sh --list)"; exit 1 ;; esac ;;
    esac
done
WANT=$(printf '%s\n' $WANT | sort -u | tr '\n' ' ')

cd "$HERE"
mkdir -p cores; rm -f cores/*.fm1core               # (the bundle offers what is put here now, and nothing left over)

# 1. download: FM1Player's release bundle for this architecture, and the requested cores from it
GOT=""
if [ -n "${WANT% }" ] && [ $DOWNLOAD = 1 ]; then
    case "$(uname -m)" in
        x86_64|amd64)  ARCH=x86_64 ;;
        aarch64|arm64) ARCH=arm64 ;;
        *) ARCH="" ;;
    esac
    if [ "$RELEASE" = latest ]; then URL=https://github.com/$REPO/releases/latest/download/fm1player-lv2-$ARCH.tar.gz
    else URL=https://github.com/$REPO/releases/download/$RELEASE/fm1player-lv2-$ARCH.tar.gz; fi
    TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
    ok=0
    if [ -z "$ARCH" ]; then echo "no release build for $(uname -m): building the firmwares from source"
    elif command -v curl >/dev/null 2>&1; then curl -fsSL -o "$TMP/r.tar.gz" "$URL" && ok=1
    elif command -v wget >/dev/null 2>&1; then wget -q -O "$TMP/r.tar.gz" "$URL" && ok=1
    else echo "neither curl nor wget: building the firmwares from source"; fi
    if [ $ok = 1 ] && tar -xzf "$TMP/r.tar.gz" -C "$TMP" fm1player.lv2/cores 2>/dev/null; then
        echo "release $REPO $RELEASE ($ARCH): $(cd "$TMP/fm1player.lv2/cores" && ls *.fm1core 2>/dev/null | sed 's/\.fm1core$//' | tr '\n' ' ')"
        for a in $WANT; do
            if [ -s "$TMP/fm1player.lv2/cores/$a.fm1core" ]; then
                cp "$TMP/fm1player.lv2/cores/$a.fm1core" cores/; GOT="$GOT $a"
            fi
        done
    elif [ -n "$ARCH" ]; then
        echo "could not download $URL: building the firmwares from source"
    fi
fi

# 2. build from source what was not downloaded
V=""; E=""
for a in $WANT; do
    case " $GOT " in *" $a "*) continue ;; esac
    case " $VST " in *" $a "*) V="$V $a"; continue ;; esac
    E="$E $a"
done
[ -z "$V" ] || sh build_cores.sh $V
[ -z "$E" ] || sh build_extra_cores.sh $E
rm -f cores/*.shim.o

make bundle
echo
echo "Built: build/fm1player.lv2"
echo "  firmwares downloaded:${GOT:- none}"
S="$V$E"
echo "  firmwares built from source:${S:- none}"
