#!/usr/bin/env bash
# Build the ultra-light Shake-to-Boost companion overlay APK.
#
# The APK contains no launcher activity and no icon. It only exposes an
# explicit broadcast receiver (com.shakeboost.overlay.TRIGGER) and four
# TYPE_APPLICATION_OVERLAY strips. Output default:
#   module/overlay/shake_boost_overlay.apk
#
# Requirements:
#   * JDK 21 (javac/keytool) via JAVA_HOME or /tmp/opencode/tools/jdk-21.0.13.1+2
#   * Android SDK build-tools 36.0.0 + platforms/android-36 via
#     ANDROID_SDK_ROOT/ANDROID_HOME or /tmp/opencode/tools/android-sdk
#   * python3 (stdlib only), zip, unzip
#
# The debug keystore is created in /tmp/opencode/tools/overlay-debug.keystore
# and is never written into the repository.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
OUT="$REPO_ROOT/module/overlay/shake_boost_overlay.apk"

usage() {
    cat <<'USAGE'
usage: overlay/build_apk.sh [--out PATH]

  --out PATH   output APK path (default: module/overlay/shake_boost_overlay.apk).
               Relative paths are resolved against the repository root.
  -h, --help   show this help

Environment overrides:
  JAVA_HOME          JDK with javac/keytool
  ANDROID_SDK_ROOT   Android SDK (build-tools/36.0.0, platforms/android-36)
  ANDROID_HOME       fallback Android SDK location
  OVERLAY_KEYSTORE   debug keystore path
                     (default: /tmp/opencode/tools/overlay-debug.keystore)
USAGE
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --out)
            [ "$#" -ge 2 ] || { echo "error: --out needs a path" >&2; exit 2; }
            OUT="$2"
            shift 2
            ;;
        --out=*)
            OUT="${1#--out=}"
            [ -n "$OUT" ] || { echo "error: --out needs a path" >&2; exit 2; }
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "error: unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

case "$OUT" in
    /*) : ;;
    *) OUT="$REPO_ROOT/$OUT" ;;
esac

need() {
    command -v "$1" >/dev/null 2>&1 || {
        echo "error: required command '$1' is missing" >&2
        exit 1
    }
}

need python3
need zip
need unzip
need file
need sha256sum
need wc
need mktemp

# --- JDK -------------------------------------------------------------------
if [ -n "${JAVA_HOME:-}" ] && [ -x "$JAVA_HOME/bin/javac" ] && [ -x "$JAVA_HOME/bin/keytool" ]; then
    :
elif [ -x "/tmp/opencode/tools/jdk-21.0.13.1+2/bin/javac" ] && \
     [ -x "/tmp/opencode/tools/jdk-21.0.13.1+2/bin/keytool" ]; then
    JAVA_HOME="/tmp/opencode/tools/jdk-21.0.13.1+2"
elif command -v javac >/dev/null 2>&1; then
    JAVA_HOME="$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")"
else
    echo "error: JDK not found; set JAVA_HOME" >&2
    exit 1
fi
JAVAC="$JAVA_HOME/bin/javac"
KEYTOOL="$JAVA_HOME/bin/keytool"

# --- Android SDK -----------------------------------------------------------
sdk_ok() {
    local sdk="$1"
    [ -n "$sdk" ] || return 1
    [ -x "$sdk/build-tools/36.0.0/aapt2" ] || return 1
    [ -x "$sdk/build-tools/36.0.0/d8" ] || return 1
    [ -x "$sdk/build-tools/36.0.0/zipalign" ] || return 1
    [ -x "$sdk/build-tools/36.0.0/apksigner" ] || return 1
    [ -f "$sdk/platforms/android-36/android.jar" ] || return 1
    return 0
}

SDK=""
if sdk_ok "${ANDROID_SDK_ROOT:-}"; then
    SDK="$ANDROID_SDK_ROOT"
elif sdk_ok "${ANDROID_HOME:-}"; then
    SDK="$ANDROID_HOME"
elif sdk_ok "/tmp/opencode/tools/android-sdk"; then
    SDK="/tmp/opencode/tools/android-sdk"
else
    echo "error: Android SDK with build-tools/36.0.0 and platforms/android-36 not found" >&2
    echo "       set ANDROID_SDK_ROOT or ANDROID_HOME" >&2
    exit 1
fi

BUILD_TOOLS="$SDK/build-tools/36.0.0"
ANDROID_JAR="$SDK/platforms/android-36/android.jar"
AAPT2="$BUILD_TOOLS/aapt2"
D8="$BUILD_TOOLS/d8"
ZIPALIGN="$BUILD_TOOLS/zipalign"
APKSIGNER="$BUILD_TOOLS/apksigner"

KEYSTORE="${OVERLAY_KEYSTORE:-/tmp/opencode/tools/overlay-debug.keystore}"
KS_ALIAS="overlaydebug"
KS_PASS="android"

# --- workspace -------------------------------------------------------------
TMP_BASE="/tmp/opencode"
[ -d "$TMP_BASE" ] || TMP_BASE="${TMPDIR:-/tmp}"
mkdir -p "$TMP_BASE"
WORK="$(mktemp -d "$TMP_BASE/shake-overlay-build.XXXXXX")"
cleanup() {
    rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

mkdir -p "$SCRIPT_DIR/assets"

# --- 1. deterministic PNG assets ------------------------------------------
echo "==> generating halftone PNG assets"
python3 "$SCRIPT_DIR/tools/gen_halftone.py" --out-dir "$SCRIPT_DIR/assets"

for png in halftone_h.png halftone_v.png; do
    png_path="$SCRIPT_DIR/assets/$png"
    [ -s "$png_path" ] || { echo "error: missing $png_path" >&2; exit 1; }
    png_size="$(wc -c < "$png_path" | tr -d ' ')"
    if [ "$png_size" -ge 5120 ]; then
        echo "error: $png is $png_size bytes, limit is 5120" >&2
        exit 1
    fi
    echo "    $png: $png_size bytes"
done

# --- 2. Java -> classes -> dex --------------------------------------------
CLASSES="$WORK/classes"
DEX_DIR="$WORK/dex"
mkdir -p "$CLASSES" "$DEX_DIR"
find "$SCRIPT_DIR/src" -type f -name '*.java' -print | LC_ALL=C sort > "$WORK/sources.txt"
[ -s "$WORK/sources.txt" ] || { echo "error: no Java sources found" >&2; exit 1; }

echo "==> compiling Java"
if ! "$JAVAC" \
    -source 8 -target 8 \
    -Xlint:all -Xlint:-options \
    -encoding UTF-8 \
    -bootclasspath "$ANDROID_JAR" \
    -d "$CLASSES" \
    @"$WORK/sources.txt" >"$WORK/javac.log" 2>&1; then
    cat "$WORK/javac.log" >&2
    exit 1
fi
if [ -s "$WORK/javac.log" ]; then
    cat "$WORK/javac.log" >&2
fi

echo "==> dexing with d8"
mapfile -t CLASS_FILES < <(find "$CLASSES" -type f -name '*.class' -print | LC_ALL=C sort)
[ "${#CLASS_FILES[@]}" -gt 0 ] || { echo "error: no compiled classes found" >&2; exit 1; }
"$D8" --release --min-api 31 --lib "$ANDROID_JAR" --output "$DEX_DIR" "${CLASS_FILES[@]}"
[ -f "$DEX_DIR/classes.dex" ] || { echo "error: d8 did not produce classes.dex" >&2; exit 1; }

# --- 3. manifest + assets -> unsigned APK --------------------------------
echo "==> linking APK resources and assets"
"$AAPT2" link \
    -o "$WORK/base.apk" \
    --manifest "$SCRIPT_DIR/AndroidManifest.xml" \
    -I "$ANDROID_JAR" \
    -A "$SCRIPT_DIR/assets"
[ -f "$WORK/base.apk" ] || { echo "error: aapt2 did not produce base.apk" >&2; exit 1; }

echo "==> adding classes.dex"
# Pin the entry timestamp so repeated builds with the same tools/keystore are
# byte-identical (aapt2 already stamps its entries at 1980-01-01 00:00).
touch -d '1980-01-01 00:00:00 UTC' "$DEX_DIR/classes.dex"
( cd "$DEX_DIR" && TZ=UTC zip -q -X -9 "$WORK/base.apk" classes.dex )

# --- 4. zipalign + sign ----------------------------------------------------
echo "==> zipalign"
"$ZIPALIGN" -f 4 "$WORK/base.apk" "$WORK/aligned.apk"
"$ZIPALIGN" -c 4 "$WORK/aligned.apk"

mkdir -p "$(dirname "$KEYSTORE")"
if [ ! -f "$KEYSTORE" ]; then
    echo "==> creating debug keystore at $KEYSTORE"
    "$KEYTOOL" -genkeypair \
        -keystore "$KEYSTORE" \
        -storetype PKCS12 \
        -storepass "$KS_PASS" \
        -keypass "$KS_PASS" \
        -alias "$KS_ALIAS" \
        -keyalg RSA \
        -keysize 2048 \
        -validity 10000 \
        -dname "CN=Shake Boost Overlay Debug, OU=ShakeBoost, O=ShakeBoost, L=NA, ST=NA, C=US" \
        >/dev/null 2>&1
    chmod 0600 "$KEYSTORE"
fi

echo "==> signing APK"
"$APKSIGNER" sign \
    --ks "$KEYSTORE" \
    --ks-type PKCS12 \
    --ks-pass "pass:$KS_PASS" \
    --ks-key-alias "$KS_ALIAS" \
    --key-pass "pass:$KS_PASS" \
    --v1-signing-enabled false \
    --v2-signing-enabled true \
    --v3-signing-enabled false \
    --v4-signing-enabled false \
    --out "$WORK/signed.apk" \
    "$WORK/aligned.apk"

# --- 5. validation ---------------------------------------------------------
echo "==> verifying signature"
"$APKSIGNER" verify --verbose --print-certs "$WORK/signed.apk" > "$WORK/verify.txt"
cat "$WORK/verify.txt"
grep -q '^Verifies$' "$WORK/verify.txt" || { echo "error: APK signature does not verify" >&2; exit 1; }
grep -q 'Verified using v2 scheme (APK Signature Scheme v2): true' "$WORK/verify.txt" || {
    echo "error: APK is not v2-signed" >&2
    exit 1
}

echo "==> dumping badging"
"$AAPT2" dump badging "$WORK/signed.apk" > "$WORK/badging.txt"
cat "$WORK/badging.txt"
grep -q "^package: name='com.shakeboost.overlay' versionCode='220' versionName='2.2.0'" \
    "$WORK/badging.txt" || { echo "error: package/version mismatch" >&2; exit 1; }
grep -Eq "^(sdkVersion|minSdkVersion):'31'" "$WORK/badging.txt" || {
    echo "error: minSdkVersion mismatch" >&2
    exit 1
}
grep -q "^targetSdkVersion:'36'" "$WORK/badging.txt" || { echo "error: targetSdkVersion mismatch" >&2; exit 1; }
grep -q "^uses-permission: name='android.permission.SYSTEM_ALERT_WINDOW'" \
    "$WORK/badging.txt" || { echo "error: SYSTEM_ALERT_WINDOW missing" >&2; exit 1; }
if grep -q 'launchable-activity' "$WORK/badging.txt"; then
    echo "error: APK declares a launcher activity" >&2
    exit 1
fi
if grep -q 'application-icon' "$WORK/badging.txt"; then
    echo "error: APK declares an application icon" >&2
    exit 1
fi
if grep -Eq 'android:icon|<activity|android.intent.action.MAIN|android.intent.category.LAUNCHER' \
    "$SCRIPT_DIR/AndroidManifest.xml"; then
    echo "error: manifest contains an icon, activity, or launcher intent" >&2
    exit 1
fi

echo "==> checking APK entries"
unzip -l "$WORK/signed.apk"
unzip -Z1 "$WORK/signed.apk" > "$WORK/entries.txt"
for required in AndroidManifest.xml classes.dex assets/halftone_h.png assets/halftone_v.png; do
    grep -qx "$required" "$WORK/entries.txt" || {
        echo "error: APK is missing $required" >&2
        exit 1
    }
done
unexpected="$(grep -Ev '^(AndroidManifest\.xml|classes\.dex|assets/halftone_h\.png|assets/halftone_v\.png|resources\.arsc|META-INF/[^/]+)$' "$WORK/entries.txt" || true)"
if [ -n "$unexpected" ]; then
    echo "error: unexpected APK entries:" >&2
    printf '%s\n' "$unexpected" >&2
    exit 1
fi

apk_size="$(wc -c < "$WORK/signed.apk" | tr -d ' ')"
if [ "$apk_size" -ge $((100 * 1024)) ]; then
    echo "error: APK is $apk_size bytes, limit is $((100 * 1024))" >&2
    exit 1
fi

mkdir -p "$(dirname "$OUT")"
cp -f "$WORK/signed.apk" "$OUT"
chmod 0644 "$OUT"

echo "==> built $OUT"
echo "    APK size: $apk_size bytes ($((apk_size / 1024)) KiB, limit $((100 * 1024)) bytes)"
file "$OUT"
ls -lh "$OUT"
sha256sum "$OUT"
echo "    assets:"
sha256sum "$SCRIPT_DIR/assets/halftone_h.png" "$SCRIPT_DIR/assets/halftone_v.png"
