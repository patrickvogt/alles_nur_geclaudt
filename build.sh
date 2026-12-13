#!/usr/bin/env bash
# ANG - Alles nur geclaudt: build script
#
#   ./build.sh [command] [--docker | --local] [--no-audio | --audio-rate-low]
#
# commands:
#   rom        (default) build alles_nur_geclaudt.z64
#   native     build the PC test harness for the Game Boy core (build/native/ang_native)
#   sim        build the VR4300 performance simulator and benchmark (build/sim)
#   deps       only download / build the N64 toolchain and libdragon
#   clean      remove build output
#   distclean  remove build output and the downloaded dependencies (deps/)
#
# Dependencies are fetched on first use:
#   - N64 GCC toolchain: prebuilt release from the libdragon project
#   - libdragon: git checkout of the pinned commit LIBDRAGON_REF, built and
#     installed next to the toolchain
# Nothing is installed system-wide; everything goes to deps/ (or DEPS_DIR).
#
# Where it runs:
#   --local   on this machine (Linux x86_64; needs bash, git, curl, make, gcc,
#             libpng-dev, dpkg-deb or ar+tar)
#   --docker  inside a small Ubuntu container (Windows, macOS, or any Linux
#             without the packages above); deps are kept in the docker volume
#             "ang-deps" so they survive between builds
#   default:  N64_INST with libdragon already installed -> use it;
#             Linux with the tools above -> --local; otherwise -> --docker
#
# --no-audio  build without any sound (no samples, no N64 audio output), as a
#             speed reference. The ROM is then alles_nur_geclaudt_noaudio.z64.
# --audio-rate-low  sound at 22050 instead of 32000 Hz: less work per frame,
#             slightly duller sound. The ROM is then alles_nur_geclaudt_audiolow.z64.
#
# environment:
#   N64_INST        use an existing toolchain/libdragon installation
#   DEPS_DIR        where to put downloaded dependencies (default: ./deps)
#   LIBDRAGON_REF   libdragon commit/branch to use (default: pinned below)
#   JOBS            parallel make jobs (default: number of CPUs)

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"

LIBDRAGON_REPO="${LIBDRAGON_REPO:-https://github.com/DragonMinded/libdragon.git}"
# libdragon "preview" branch, 2026-09-15 - the version ANG was developed and tested with
LIBDRAGON_REF="${LIBDRAGON_REF:-39d0d6096130836a65710da6730290701d060272}"
TOOLCHAIN_URL="${TOOLCHAIN_URL:-https://github.com/DragonMinded/libdragon/releases/download/toolchain-continuous-prerelease/gcc-toolchain-mips64-x86_64.deb}"
DOCKER_IMAGE="ang-build"
DOCKER_VOLUME="ang-deps"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"

cmd="rom"
mode="auto"
ANG_AUDIO="${ANG_AUDIO:-1}"
for arg in "$@"; do
    case "$arg" in
        --docker) mode="docker" ;;
        --local)  mode="local" ;;
        --no-audio) ANG_AUDIO=0 ;;
        --audio-rate-low) ANG_AUDIO=low ;;
        rom|native|sim|deps|clean|distclean) cmd="$arg" ;;
        -h|--help) sed -n '2,36p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "unknown argument: $arg (see ./build.sh --help)" >&2; exit 1 ;;
    esac
done

log() { printf '\033[1;34m==>\033[0m %s\n' "$*"; }
die() { printf '\033[1;31mERROR:\033[0m %s\n' "$*" >&2; exit 1; }
have() { command -v "$1" >/dev/null 2>&1; }

# ---------------------------------------------------------------- simple commands
case "$cmd" in
    clean)
        rm -rf build alles_nur_geclaudt.z64 alles_nur_geclaudt_noaudio.z64 alles_nur_geclaudt_audiolow.z64
        log "build output removed"; exit 0 ;;
    distclean)
        rm -rf build alles_nur_geclaudt.z64 alles_nur_geclaudt_noaudio.z64 alles_nur_geclaudt_audiolow.z64 deps
        have docker && docker volume rm "$DOCKER_VOLUME" >/dev/null 2>&1 || true
        log "build output and dependencies removed"; exit 0 ;;
    native)
        # only needs a host C compiler, no N64 toolchain
        CC="${CC:-cc}"
        have "$CC" || CC=gcc
        have "$CC" || die "no host C compiler found (set CC=...)"
        mkdir -p build/native
        native_def=""; [ "$ANG_AUDIO" = 0 ] && native_def="-DGB_NO_AUDIO"
        "$CC" -O2 -Wall -std=gnu17 $native_def -Isrc -o build/native/ang_native test/native.c src/gb.c
        log "built build/native/ang_native  (usage: ang_native <rom.gb> [frames] [out.ppm])"
        exit 0 ;;
esac

# ---------------------------------------------------------------- choose where to build
libdragon_installed() { [ -n "${1:-}" ] && [ -f "$1/include/n64.mk" ] && [ -x "$1/bin/mips64-elf-gcc" ]; }

local_tools_ok() {
    [ "$(uname -s)" = "Linux" ] && [ "$(uname -m)" = "x86_64" ] || return 1
    for t in git curl make gcc tar; do have "$t" || return 1; done
    have dpkg-deb || have ar || return 1
}

if [ "$mode" = "auto" ]; then
    if libdragon_installed "${N64_INST:-}"; then mode="local"
    elif local_tools_ok; then mode="local"
    elif have docker; then mode="docker"
    else die "neither the local build tools nor docker were found - see README.md"; fi
fi

# ---------------------------------------------------------------- docker: rerun this script in a container
if [ "$mode" = "docker" ]; then
    have docker || die "docker not found"
    docker info >/dev/null 2>&1 || die "docker is installed but not running"
    log "building docker image $DOCKER_IMAGE (system packages only)"
    docker build -q -t "$DOCKER_IMAGE" docker >/dev/null
    # Git Bash on Windows: hand docker a Windows path and stop MSYS path mangling
    host_dir="$ROOT"
    if pwd -W >/dev/null 2>&1; then host_dir="$(pwd -W)"; export MSYS_NO_PATHCONV=1; fi
    tty_flag=""; [ -t 1 ] && tty_flag="-t"
    exec docker run --rm $tty_flag \
        -v "$host_dir:/work" -v "$DOCKER_VOLUME:/deps" \
        -e DEPS_DIR=/deps -e LIBDRAGON_REF="$LIBDRAGON_REF" -e JOBS="$JOBS" \
        -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" -e ANG_AUDIO="$ANG_AUDIO" \
        -w /work "$DOCKER_IMAGE" bash ./build.sh "$cmd" --local
fi

# ---------------------------------------------------------------- local: fetch toolchain + libdragon
DEPS_DIR="${DEPS_DIR:-$ROOT/deps}"

ensure_toolchain() {
    if [ -n "${N64_INST:-}" ] && [ -x "$N64_INST/bin/mips64-elf-gcc" ]; then return; fi
    export N64_INST="$DEPS_DIR/n64inst"
    [ -x "$N64_INST/bin/mips64-elf-gcc" ] && return
    log "downloading the N64 GCC toolchain"
    local tmp="$DEPS_DIR/tmp"
    rm -rf "$tmp"; mkdir -p "$tmp"
    curl -fsSL --retry 3 -o "$tmp/toolchain.deb" "$TOOLCHAIN_URL"
    log "unpacking the toolchain"
    if have dpkg-deb; then
        dpkg-deb -x "$tmp/toolchain.deb" "$tmp/root"
    else
        (cd "$tmp" && ar x toolchain.deb && mkdir -p root && tar -xf data.tar.* -C root)
    fi
    local gcc_path
    gcc_path="$(find "$tmp/root" -path '*/bin/mips64-elf-gcc' | head -1)"
    [ -n "$gcc_path" ] || die "toolchain package has an unexpected layout"
    rm -rf "$N64_INST"
    mv "$(dirname "$(dirname "$gcc_path")")" "$N64_INST"
    rm -rf "$tmp"
}

ensure_libdragon() {
    local stamp="$N64_INST/.ang-libdragon-ref"
    if [ -f "$N64_INST/include/n64.mk" ]; then
        # an installation we did not make ourselves is used as it is
        [ -f "$stamp" ] || return 0
        [ "$(cat "$stamp")" = "$LIBDRAGON_REF" ] && return 0
    fi
    local src="$DEPS_DIR/libdragon"
    log "fetching libdragon $LIBDRAGON_REF"
    if [ ! -d "$src/.git" ]; then
        rm -rf "$src"; mkdir -p "$src"
        git -C "$src" init -q
        git -C "$src" remote add origin "$LIBDRAGON_REPO"
    fi
    git -C "$src" fetch -q --depth 1 origin "$LIBDRAGON_REF"
    git -C "$src" -c advice.detachedHead=false checkout -q --force FETCH_HEAD
    log "building and installing libdragon (takes a few minutes the first time)"
    make -C "$src" -j"$JOBS" install tools-install N64_INST="$N64_INST" >"$DEPS_DIR/libdragon-build.log" 2>&1 \
        || { tail -30 "$DEPS_DIR/libdragon-build.log"; die "libdragon build failed (full log: $DEPS_DIR/libdragon-build.log)"; }
    echo "$LIBDRAGON_REF" > "$stamp"
}

fix_owner() {
    # inside docker everything is created as root; hand it back to the host user
    if [ -n "${HOST_UID:-}" ] && [ "$(id -u)" = "0" ] && [ "$HOST_UID" != "0" ]; then
        chown -R "$HOST_UID:${HOST_GID:-$HOST_UID}" "$@" 2>/dev/null || true
    fi
}

mkdir -p "$DEPS_DIR"
if libdragon_installed "${N64_INST:-}"; then
    log "using libdragon in N64_INST=$N64_INST"
else
    ensure_toolchain
    ensure_libdragon
fi
export N64_INST ANG_AUDIO
# objects built with the other audio setting must not be reused
if [ "$(cat build/.ang-audio 2>/dev/null)" != "$ANG_AUDIO" ]; then
    rm -f build/*.o build/*.d
    mkdir -p build && echo "$ANG_AUDIO" > build/.ang-audio
fi
case "$ANG_AUDIO" in
    0)   ROM_OUT=alles_nur_geclaudt_noaudio.z64 ;;
    low) ROM_OUT=alles_nur_geclaudt_audiolow.z64 ;;
    *)   ROM_OUT=alles_nur_geclaudt.z64 ;;
esac

case "$cmd" in
    deps)
        log "toolchain and libdragon ready in $N64_INST" ;;
    rom)
        log "building the ROM"
        make -j"$JOBS"
        fix_owner build "$ROM_OUT"
        log "done: $ROM_OUT" ;;
    sim)
        log "building the VR4300 simulator and benchmark"
        make -j"$JOBS"   # builds build/gb.o with the ROM's flags: the benchmark runs it
        bench_def=""; [ "$ANG_AUDIO" = low ] && bench_def="-DANG_AUDIO_RATE=22050"
        OUT="$ROOT/build/sim" TC="$N64_INST/bin" BENCH_CFLAGS="$bench_def" sh sim/build.sh
        fix_owner build
        log "done: build/sim  (run: node sim/measure.js build/sim/vr4300sim build/sim/bench.bin <cpu_instrs.gb>)" ;;
esac
