#!/bin/sh
# Builds copili.elf. If PS4_PAYLOAD_SDK is not set, the PS4 payload SDK is built from its
# source into ./.sdk first (needs git, make, bash, clang 18 with lld 18 and network access to
# GitHub; the SDK build itself downloads nothing).
#
#     tools/build-ps4.sh                      build with the default options
#     tools/build-ps4.sh PIN=4821 PORT=9000   options are passed on to Makefile.ps4
#     tools/build-ps4.sh test PS4_HOST=192.168.1.20    build and send to the console
#
# PS4_SDK_SRC can point at a different SDK repository or a local copy of it.
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
cd "$here"

need() {
    command -v "$1" >/dev/null 2>&1 || { echo "Missing tool: $1" >&2; echo "$2" >&2; exit 1; }
}

if [ -z "${PS4_PAYLOAD_SDK:-}" ]; then
    sdk="$here/.sdk"
    if [ ! -f "$sdk/toolchain/orbis.mk" ]; then
        hint="On Debian or Ubuntu: sudo apt-get install bash clang-18 lld-18 make git"
        need git "$hint"
        need make "$hint"
        need bash "$hint"
        found=""
        for c in llvm-config-21 llvm-config-20 llvm-config-19 llvm-config-18 llvm-config-17 llvm-config-16 llvm-config-15 llvm-config; do
            if command -v "$c" >/dev/null 2>&1; then found="$c"; break; fi
        done
        if [ -z "$found" ] && [ -z "${LLVM_CONFIG:-}" ]; then
            echo "Missing tool: llvm-config (LLVM 15 to 21, with clang and lld)" >&2
            echo "$hint" >&2
            exit 1
        fi
        src="${PS4_SDK_SRC:-https://github.com/ps4-payload-dev/sdk}"
        rm -rf "$here/.sdk-src"
        case "$src" in
            http://*|https://*) git clone --depth 1 "$src" "$here/.sdk-src" ;;
            *)                  git clone "$src" "$here/.sdk-src" ;;
        esac
        make -C "$here/.sdk-src" DESTDIR="$sdk" install
        rm -rf "$here/.sdk-src"
    fi
    PS4_PAYLOAD_SDK="$sdk"
    export PS4_PAYLOAD_SDK
fi

exec make -f Makefile.ps4 "$@"
