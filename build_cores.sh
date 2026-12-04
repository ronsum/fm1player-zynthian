#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Ronald Summers and contributors
# Builds FM-1 firmware cores (*.fm1core) on Linux from FM1VST (https://github.com/Quixotic7/FM1VST) into ./cores.
# FM1VST's own build is macOS-only; this uses its core recipes (core-glue/*/core*.cmake, cmake/FM1Cores.cmake)
# with two Linux adjustments, made on a copy: a linker version script for the exported symbol, and a no-op os/lock.h
# (the core contract runs every core on one thread, so the macOS lock has nothing to exclude).
#
#   sh build_cores.sh                      choralroot coralflower felucca fmini grimm
#   sh build_cores.sh choralroot fmini     only those
#   sh build_cores.sh myid=felucca_web/core_myid.cmake:cores-submodule-name    any other FM1VST core
# Needs: git cmake build-essential python3 python3-pil python3-fonttools   (apt install ...)
# FM1VST_SRC=/path uses an existing FM1VST checkout instead of cloning one next to this script.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=${FM1VST_SRC:-$HERE/fm1vst-src}
BLD=$HERE/cores-build
FM1VST_COMMIT=177e27a7643284833f06b37435faf7a611ecf065     # pinned: the commit these recipes were tested against
if [ ! -d "$SRC/.git" ]; then
    mkdir -p "$SRC"; git -C "$SRC" init -q; git -C "$SRC" remote add origin https://github.com/Quixotic7/FM1VST
    git -C "$SRC" fetch -q --depth 1 origin "$FM1VST_COMMIT"; git -C "$SRC" checkout -q -f FETCH_HEAD
fi
[ $# -gt 0 ] || set -- choralroot coralflower felucca fmini grimm
CMAKES=""; SUBS=""
for a in "$@"; do
    case "$a" in
        choralroot)  C=choralroot/core_choralroot.cmake; S=ChoralRootFM1 ;;
        coralflower) C=choralroot/core_coralflower.cmake; S=CoralFlower ;;
        felucca)     C=felucca_web/core_felucca.cmake; S=Felucca ;;
        fmini)       C=felucca_web/core_fmini.cmake; S=fmini-1 ;;
        grimm)       C=dinghy/core_grimm.cmake; S=grimm ;;
        *=*:*)       C=${a#*=}; C=${C%%:*}; S=${a##*:} ;;
        *) echo "unknown core $a"; exit 1 ;;
    esac
    CMAKES="$CMAKES;$C"; SUBS="$SUBS cores/$S"
    # the glue folder's other cores are not built here, but a family's .cmake may read a shared submodule
done
# the firmware sources: shallow submodules, and each firmware's own submodules (Felucca-Engines)
for s in $SUBS; do
    (cd "$SRC" && GIT_LFS_SKIP_SMUDGE=1 git submodule update --init --depth 1 "$s")
    (cd "$SRC/$s" && [ -f .gitmodules ] && GIT_LFS_SKIP_SMUDGE=1 git submodule update --init --depth 1 --recursive || true)
done
# a build tree of symlinks to FM1VST, with a patched copy of the cmake recipe and a minimal top level
rm -rf "$BLD"; mkdir -p "$BLD/shim/os"
for d in cores core-glue core-api engine tests; do ln -s "$SRC/$d" "$BLD/$d"; done
cp -r "$SRC/cmake" "$BLD/cmake"
printf '{ global: fm1core_get; local: *; };\n' > "$BLD/fm1core.map"
cat > "$BLD/shim/os/lock.h" <<'EOT'
/* SPDX-License-Identifier: GPL-3.0-only: <os/lock.h> for Linux: a core runs on one thread (fm1core.h), nothing to exclude */
#pragma once
typedef int os_unfair_lock;
#define OS_UNFAIR_LOCK_INIT 0
static inline void os_unfair_lock_lock(os_unfair_lock *l) { (void)l; }
static inline void os_unfair_lock_unlock(os_unfair_lock *l) { (void)l; }
static inline _Bool os_unfair_lock_trylock(os_unfair_lock *l) { (void)l; return 1; }
EOT
python3 - "$BLD/cmake/FM1Cores.cmake" <<'EOT'
import sys
p = sys.argv[1]; s = open(p).read()
old = '    target_link_options(${id}_core PRIVATE -Wl,-exported_symbol,_fm1core_get)'
new = ('    if(APPLE)\n        target_link_options(${id}_core PRIVATE -Wl,-exported_symbol,_fm1core_get)\n'
       '    else()\n        target_link_options(${id}_core PRIVATE -Wl,--version-script=${FM1_CORE_MAP})\n    endif()')
assert old in s, "FM1Cores.cmake changed upstream: the link line was not found"
open(p, "w").write(s.replace(old, new))
EOT
cat > "$BLD/CMakeLists.txt" <<'EOT'
cmake_minimum_required(VERSION 3.22)
project(FM1Cores C CXX)
find_library(MATH_LIB m)
option(FM1_PUBLIC_BUILD "" OFF)
set(FM1_CORE_MAP ${CMAKE_SOURCE_DIR}/fm1core.map)
include(cmake/FM1Cores.cmake)
set(FM1_EXTRA_CORE_IDS "")
foreach(_f ${CORES})
    include(${CMAKE_SOURCE_DIR}/core-glue/${_f})
endforeach()
message(STATUS "cores: ${FM1_CORE_IDS}")
EOT
cmake -S "$BLD" -B "$BLD/b" -DCMAKE_BUILD_TYPE=Release -DCR_PYTHON="$(command -v python3)" \
      "-DCORES=${CMAKES#;}" "-DCMAKE_C_FLAGS=-I$BLD/shim -D_DEFAULT_SOURCE" "-DCMAKE_CXX_FLAGS=-I$BLD/shim"
TARGETS=""
for a in "$@"; do id=${a%%=*}; TARGETS="$TARGETS ${id}_core"; done
cmake --build "$BLD/b" --target $TARGETS -j"$(nproc)"
mkdir -p "$HERE/cores"
cp "$BLD"/b/cores/*.fm1core "$HERE/cores/"
echo "cores in $HERE/cores:"; ls "$HERE/cores"
