#!/usr/bin/env bash
# Shake-to-Boost v2.1.0 build script.
# Cross-compiles a static AArch64 musl binary and packs a clean module ZIP
# containing exactly the files inside module/.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"

CLEAN=0
INSTALL=0
REBOOT=0

for arg in "$@"; do
    case "$arg" in
        --clean) CLEAN=1 ;;
        --install) INSTALL=1 ;;
        --reboot) REBOOT=1 ;;
        -h|--help)
            cat <<'USAGE'
usage: ./build.sh [--clean] [--install] [--reboot]

  --clean    remove module/bin, dist/ and the root ZIP (logs are preserved)
  --install  adb push the ZIP and install it with magisk or ksud
  --reboot   reboot after --install
USAGE
            exit 0
            ;;
        *) echo "unknown argument: $arg" >&2; exit 2 ;;
    esac
done

if [ "$CLEAN" -eq 1 ]; then
    rm -rf module/bin dist
    rm -f shake_boost-v*.zip
fi

need() {
    command -v "$1" >/dev/null 2>&1 || {
        echo "error: required command '$1' is missing" >&2
        exit 1
    }
}

need zig
need file
need readelf
need unzip
need zip
need sha256sum
need find
need touch

VERSION="$(sed -n 's/^version=//p' module/module.prop | head -n 1)"
VERSION="${VERSION#v}"
if [ -z "$VERSION" ]; then
    echo "error: version missing in module/module.prop" >&2
    exit 1
fi

BIN="module/bin/shake_boostd"
ZIP_NAME="shake_boost-v${VERSION}.zip"
ZIP="$ROOT/$ZIP_NAME"

mkdir -p module/bin dist

echo "==> compiling $BIN (aarch64-linux-musl)"
zig c++ -std=c++17 -target aarch64-linux-musl -O3 -s -pthread \
    -Wall -Wextra src/shake_boostd.cpp -o "$BIN"

chmod 0755 "$BIN"
echo "==> verifying ELF"
FILE_OUT="$(file -b "$BIN")"
echo "    $FILE_OUT"
case "$FILE_OUT" in
    *"ARM aarch64"*) ;;
    *) echo "error: binary is not ARM aarch64" >&2; exit 1 ;;
esac
case "$FILE_OUT" in
    *"statically linked"*|*"static-pie"*) ;;
    *) echo "error: binary is not statically linked" >&2; exit 1 ;;
esac
if readelf -d "$BIN" 2>/dev/null | grep -q 'NEEDED'; then
    echo "error: binary has dynamic dependencies" >&2
    exit 1
fi
readelf -h "$BIN" | grep -q 'AArch64' || {
    echo "error: readelf does not report AArch64" >&2
    exit 1
}

echo "==> checking shell scripts"
for f in module/service.sh module/supervisor.sh module/stop_helpers.sh \
         module/restore_fallback.sh module/action.sh module/uninstall.sh module/customize.sh; do
    bash -n "$f"
done

echo "==> packaging $ZIP_NAME from module/ (deterministic)"
rm -f "$ZIP"
chmod 0755 module/*.sh module/bin/shake_boostd
chmod 0644 module/module.prop module/config/*.conf module/webroot/index.html \
    module/README.md module/LICENSE module/sepolicy.rule
# Fixed timestamp, sorted file list, stripped extra fields: the same source
# tree always produces byte-identical ZIP output.
find module -type f ! -path 'module/logs/*' -exec touch -t 198001010000 {} +
(cd module && find . -type f ! -path './logs/*' -printf '%P\n' | LC_ALL=C sort | \
    zip -q -9 -X -D "$ZIP" -@)

echo "==> validating archive"
REQUIRED="module.prop service.sh supervisor.sh stop_helpers.sh restore_fallback.sh \
action.sh uninstall.sh customize.sh \
bin/shake_boostd config/tuning.conf config/whitelist.conf \
sepolicy.rule webroot/index.html README.md LICENSE"
LIST="$(unzip -Z1 "$ZIP")"
for f in $REQUIRED; do
    echo "$LIST" | grep -qx "$f" || {
        echo "error: missing $f in ZIP" >&2
        exit 1
    }
done
if echo "$LIST" | grep -Eq '^(src|docs|legacy_dump|logs|dist|build)/'; then
    echo "error: ZIP contains forbidden paths" >&2
    exit 1
fi
if echo "$LIST" | grep -Eq '\.(cpp|o|a|so)$'; then
    echo "error: ZIP contains source/object files" >&2
    exit 1
fi

cp -f "$ZIP" "dist/$ZIP_NAME"
echo "==> built $ZIP"
echo "    files: $(echo "$LIST" | wc -l)"
sha256sum "$ZIP" "dist/$ZIP_NAME" "$BIN"

if [ "$INSTALL" -eq 1 ]; then
    command -v adb >/dev/null 2>&1 || { echo "error: adb not found" >&2; exit 1; }
    echo "==> pushing to device"
    adb push "$ZIP" "/data/local/tmp/$ZIP_NAME"
    if adb shell 'command -v ksud' >/dev/null 2>&1; then
        adb shell "ksud module install /data/local/tmp/$ZIP_NAME"
    else
        adb shell "magisk --install-module /data/local/tmp/$ZIP_NAME"
    fi
    if [ "$REBOOT" -eq 1 ]; then
        adb reboot
    fi
fi

echo "done"
