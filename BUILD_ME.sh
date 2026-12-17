#!/bin/sh
# BUILD_ME.sh: turn this repository into a playable PS3 package (ps3/build/ppu/game/MACE00001.pkg).
#
# Usage: sh BUILD_ME.sh [path/to/Melee.iso]
#   With an ISO: extracts it to orig/GALE01, makes the .dat schema, and builds the package.
#   Without one: rebuilds with the existing orig/GALE01 extraction (or MELEE_ISO).
# The ISO can be a clean US 1.02 disc or an ACE-patched (m-ex) 1.02 disc.
# Needs Docker Desktop (Windows 10/11, run from Git Bash or BUILD_ME.bat) and Python 3.
set -eu

ROOT="$(cd "$(dirname "$0")" && pwd -W 2>/dev/null || pwd)"
cd "$ROOT"

PKG="ps3/build/ppu/game/MACE00001.pkg"
MD5_CLEAN="0e63d4223b01d9aba596259dc155a174"
MD5_ACE="072f3f07cfaa1602960be31e68d7e800"

say() {
    echo "BUILD_ME: $*"
}

die() {
    echo "BUILD_ME: $*" >&2
    exit 1
}

# Paths from Windows drag and drop can hold quotes, backslashes, or drive letters.
ISO="${1:-${MELEE_ISO:-}}"
ISO="${ISO#\"}"
ISO="${ISO%\"}"
if [ -n "$ISO" ] && command -v cygpath >/dev/null 2>&1; then
    ISO="$(cygpath -u "$ISO" 2>/dev/null || printf '%s' "$ISO")"
fi

# A Windows checkout can give CRLF line endings. sh and make cannot read them.
for f in ps3/build.sh ps3/build_linux.sh ps3/tools/datgen/datgen.sh ps3/Makefile ps3/melee.ld \
         ps3/rollback_data.ld ps3/rollback_bss.ld; do
    if [ -f "$f" ] && grep -q "$(printf '\r')" "$f" 2>/dev/null; then
        sed -i 's/\r$//' "$f" || true
    fi
done

# Python 3: python3, python, or the Windows launcher (py -3).
PY=""
find_python() {
    for c in python3 python; do
        if command -v "$c" >/dev/null 2>&1 &&
            "$c" -c 'import sys; raise SystemExit(0 if sys.version_info[0] == 3 else 1)' >/dev/null 2>&1; then
            PY="$c"
            return 0
        fi
    done
    if command -v py >/dev/null 2>&1 &&
        py -3 -c 'import sys; raise SystemExit(0 if sys.version_info[0] == 3 else 1)' >/dev/null 2>&1; then
        PY="py -3"
        return 0
    fi
    return 1
}

command -v docker >/dev/null 2>&1 || die "Docker is missing. Install Docker Desktop and start it first."
docker info >/dev/null 2>&1 || die "Docker is not running. Start Docker Desktop, wait until it is ready, and run this again."

JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
if [ "$JOBS" -gt 8 ] 2>/dev/null; then
    JOBS=8
fi
case "$JOBS" in
    ''|*[!0-9]*) JOBS=4 ;;
esac

md5_file() {
    if command -v md5sum >/dev/null 2>&1; then
        md5sum "$1" | cut -d' ' -f1
    else
        $PY -c 'import hashlib, sys
h = hashlib.md5()
with open(sys.argv[1], "rb") as f:
    for block in iter(lambda: f.read(1 << 20), b""):
        h.update(block)
print(h.hexdigest())' "$1"
    fi
}

if [ -n "$ISO" ]; then
    [ -f "$ISO" ] || die "ISO not found: $ISO"
    find_python || die "Python 3 is missing. Install Python 3 (python.org) to extract the ISO."

    say "checking $ISO ..."
    SUM="$(md5_file "$ISO")"
    case "$SUM" in
        "$MD5_CLEAN") say "clean US 1.02 ISO (GALE01). ACE characters are not in this disc." ;;
        "$MD5_ACE") say "ACE-patched 1.02 ISO found (m-ex build)." ;;
        *) say "unknown ISO checksum $SUM. Clean 1.02 is $MD5_CLEAN, ACE v2.0.1 is $MD5_ACE. Trying it anyway." ;;
    esac

    say "extracting $ISO to orig/GALE01 ..."
    rm -rf orig/GALE01/sys orig/GALE01/files
    $PY ps3/tools/datgen/extract.py "$ISO" orig/GALE01
fi

[ -f orig/GALE01/sys/main.dol ] ||
    die "orig/GALE01/sys/main.dol is missing. Run: sh BUILD_ME.sh /path/to/Melee.iso (US 1.02, GALE01)"
[ -n "$(find orig/GALE01/files -name '*.dat' -type f 2>/dev/null | head -n 1)" ] ||
    die "orig/GALE01/files has no .dat files. Run: sh BUILD_ME.sh /path/to/Melee.iso (US 1.02, GALE01)"

if [ -n "$(find orig/GALE01/files -maxdepth 1 -iname 'Mx*' 2>/dev/null | head -n 1)" ]; then
    say "this disc has m-ex data (ACE). The extra ACE characters and L-loads need m-ex code,"
    say "which this port does not have. The 26 standard characters still build and play."
fi

# The PS3 toolchain image. Same image as NotDC-PS3.
if ! docker image inspect ps3dev-latest:latest >/dev/null 2>&1; then
    say "pulling ps3dev-latest:latest ..."
    docker pull mayo2853/ps3dev-latest:latest
    docker tag mayo2853/ps3dev-latest:latest ps3dev-latest:latest
fi

# The .dat schema generator: clang, lld, Rust and Aurora (see ps3/tools/datgen/Dockerfile).
if ! docker image inspect melee-datgen:1 >/dev/null 2>&1; then
    say "building melee-datgen:1 (first run takes a while) ..."
    docker build -t melee-datgen:1 ps3/tools/datgen
fi

say "generating the native .dat schema ..."
if ! MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*' docker run --rm -v "$ROOT:/src" -w /src \
        melee-datgen:1 sh ps3/tools/datgen/datgen.sh; then
    die "the .dat schema step failed. If Docker cannot see $ROOT, move the repo to a local drive (not OneDrive or a network share) and try again."
fi

say "building the PS3 package (jobs: $JOBS) ..."
sh ps3/build.sh "-j$JOBS" game

[ -f "$PKG" ] || die "the build ended, but $PKG was not made. Look at the messages above."
say "done: $ROOT/$PKG"
say "copy MACE00001.pkg to the PS3 and install it with the Package Manager."
say "copy the disc image (or the orig/GALE01 folder) to /dev_hdd0/game/MACE00001/USRDIR/games/ on the PS3."
