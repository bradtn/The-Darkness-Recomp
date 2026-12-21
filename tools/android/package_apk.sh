#!/bin/bash
# Package libdarkrecomp.so into a signed, installable APK without Gradle:
# aapt2 (manifest + assets), the stored, page-aligned native library,
# zipalign and apksigner. Run after tools/build_android.sh --with-app.
# Requires ANDROID_HOME (or ANDROID_SDK_ROOT) with build-tools and a platform
# of API 34 or newer, python3 and keytool (JDK). A debug keystore is created
# in the build directory on first use; it never belongs in git.
set -euo pipefail
project_root="$(cd "$(dirname "$0")/../.." && pwd)"
build="$project_root/build_android"

package=com.darkrecomp.darkness
label="The Darkness"
library="$build/arm64/app/android/libdarkrecomp.so"
assets="$build/arm64/native_assets"
output="$build/TheDarkness.apk"
# Ten-minute steps: two builds in one hour still get different codes.
version_code="$(date -u +%y%m%d%H%M | cut -c1-9)"
version_name="0.1-android"
keystore="${DARK_ANDROID_KEYSTORE:-$build/android-debug.keystore}"
while [[ $# -gt 0 ]]; do
    case "$1" in
        --lib) library="${2:?}"; shift 2 ;;
        --assets) assets="${2:?}"; shift 2 ;;
        --out) output="${2:?}"; shift 2 ;;
        --package) package="${2:?}"; shift 2 ;;
        --version-code) version_code="${2:?}"; shift 2 ;;
        --version-name) version_name="${2:?}"; shift 2 ;;
        --help)
            echo "Usage: tools/android/package_apk.sh [--lib libdarkrecomp.so] [--assets DIR] [--out APK]"
            echo "       [--package ID] [--version-code N] [--version-name NAME]"
            echo "Env: ANDROID_HOME, ANDROID_NDK_HOME (optional, for llvm-strip), DARK_ANDROID_KEYSTORE"
            exit 0 ;;
        *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
done

fail() { echo "package_apk: $*" >&2; exit 1; }
sdk="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}"
[[ -n "$sdk" && -d "$sdk" ]] || fail "set ANDROID_HOME to the Android SDK root"
[[ -f "$library" ]] || fail "no $library; run tools/build_android.sh --with-app first"

# Newest build-tools that has all three tools.
tools=""
for dir in $(ls -d "$sdk"/build-tools/*/ 2>/dev/null | sort -V -r); do
    if [[ -x "$dir/aapt2" && -x "$dir/zipalign" && -x "$dir/apksigner" ]]; then tools="${dir%/}"; break; fi
done
[[ -n "$tools" ]] || fail "no SDK build-tools found; install with: sdkmanager 'build-tools;34.0.0'"
# Newest platform at API 34 or later (target SDK is 34; compiling against newer is fine).
platform=""
for dir in $(ls -d "$sdk"/platforms/android-*/ 2>/dev/null | sort -V -r); do
    api="${dir%/}"; api="${api##*-}"
    if [[ "$api" =~ ^[0-9]+$ && "$api" -ge 34 && -f "$dir/android.jar" ]]; then platform="${dir%/}"; break; fi
done
[[ -n "$platform" ]] || fail "no platforms/android-34 or newer; install with: sdkmanager 'platforms;android-34'"
command -v python3 >/dev/null || fail "python3 is required"
keytool_bin="$(command -v keytool || true)"
[[ -z "$keytool_bin" && -n "${JAVA_HOME:-}" ]] && keytool_bin="$JAVA_HOME/bin/keytool"
[[ -x "$keytool_bin" ]] || fail "keytool (JDK) is required"
echo "== build-tools $(basename "$tools"), platform $(basename "$platform")"

stage="$build/apk"
rm -rf "$stage"
mkdir -p "$stage/lib/arm64-v8a" "$stage/assets/native"

# Strip debug info when the NDK is at hand; the unstripped library stays in the build tree.
ndk="${ANDROID_NDK_HOME:-}"
[[ -z "$ndk" ]] && ndk="$(ls -d "$sdk"/ndk/*/ 2>/dev/null | sort -V | tail -n 1)"
strip_tool="${ndk%/}/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip"
if [[ -n "$ndk" && -x "$strip_tool" ]]; then
    "$strip_tool" --strip-unneeded -o "$stage/lib/arm64-v8a/libdarkrecomp.so" "$library"
else
    echo "   (no llvm-strip found; packaging the library unstripped)"
    cp "$library" "$stage/lib/arm64-v8a/libdarkrecomp.so"
fi

# The PC menu files the runtime reads next to its module path. Without them
# the game still runs, with the original console menus.
copied=0
for name in CubeWnd.pc.xcr CubeWnd.pc.ru.xcr GameContext_Create.pc.xdf CubeWnd.pc.xcr.source.sha256; do
    if [[ -f "$assets/$name" ]]; then cp "$assets/$name" "$stage/assets/native/"; copied=$((copied + 1)); fi
done
[[ "$copied" == 4 ]] || echo "   warning: $copied of 4 native menu assets found in $assets; menus fall back to the originals"

cat > "$stage/AndroidManifest.xml" <<EOF
<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android" package="$package">
    <uses-permission android:name="android.permission.VIBRATE" />
    <uses-feature android:name="android.hardware.gamepad" android:required="false" />
    <uses-feature android:name="android.hardware.touchscreen" android:required="false" />
    <application android:label="$label" android:hasCode="false" android:extractNativeLibs="false"
        android:isGame="true" android:appCategory="game" android:allowBackup="false">
        <!-- Lets the platform CPU profiler (simpleperf) attach to a release build; no debugger access. -->
        <profileable android:shell="true" />
        <activity android:name="android.app.NativeActivity" android:exported="true"
            android:theme="@android:style/Theme.Black.NoTitleBar.Fullscreen"
            android:screenOrientation="sensorLandscape" android:launchMode="singleTask"
            android:resizeableActivity="false"
            android:configChanges="orientation|screenSize|smallestScreenSize|screenLayout|keyboard|keyboardHidden|navigation|uiMode|density|fontScale|locale|layoutDirection|touchscreen|colorMode">
            <meta-data android:name="android.app.lib_name" android:value="darkrecomp" />
            <!-- Entry point in main_android.cpp: sets up the UI-thread bridge, then runs the native_app_glue. -->
            <meta-data android:name="android.app.func_name" android:value="DarkActivity_onCreate" />
            <intent-filter>
                <action android:name="android.intent.action.MAIN" />
                <category android:name="android.intent.category.LAUNCHER" />
            </intent-filter>
        </activity>
    </application>
</manifest>
EOF

echo "== aapt2 link"
"$tools/aapt2" link -o "$stage/unaligned.apk" -I "$platform/android.jar" --manifest "$stage/AndroidManifest.xml" \
    -A "$stage/assets" --min-sdk-version 29 --target-sdk-version 34 \
    --version-code "$version_code" --version-name "$version_name"

# extractNativeLibs=false: the library is mapped straight from the APK, so it
# must be stored uncompressed; zipalign -p then page-aligns it.
python3 - "$stage/unaligned.apk" "$stage/lib/arm64-v8a/libdarkrecomp.so" <<'EOF'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], "a") as apk:
    apk.write(sys.argv[2], "lib/arm64-v8a/libdarkrecomp.so", compress_type=zipfile.ZIP_STORED)
EOF
"$tools/zipalign" -f -p 4 "$stage/unaligned.apk" "$stage/aligned.apk"

if [[ ! -f "$keystore" ]]; then
    echo "== creating debug keystore $keystore"
    mkdir -p "$(dirname "$keystore")"
    "$keytool_bin" -genkeypair -keystore "$keystore" -alias androiddebugkey -storepass android -keypass android \
        -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Android Debug,O=Android,C=US" >/dev/null
fi
echo "== apksigner"
mkdir -p "$(dirname "$output")"
"$tools/apksigner" sign --ks "$keystore" --ks-key-alias androiddebugkey --ks-pass pass:android --key-pass pass:android \
    --out "$output" "$stage/aligned.apk"
"$tools/apksigner" verify "$output"
"$tools/zipalign" -c -p 4 "$output"
echo "== $output ($(du -h "$output" | cut -f1)), package $package, versionCode $version_code"
