# Android app shell

`main_android.cpp` is the NativeActivity entry for arm64 Android (first target:
AYN Thor, Android 13, Adreno 740). It follows `app/macos/main.mm`: same
settings files, runtime start and frame loop, with `EnginePreviewVulkan`
presenting to the activity window and the gamepad feeding the XInput bridge
in `platform/android`. No Java or Gradle: the APK is NativeActivity with
`hasCode="false"`.

## Build

On the Linux build host (NDK r27, SDK build-tools and platform 34 or newer):

```bash
export ANDROID_NDK_HOME=/path/to/ndk ANDROID_HOME=/path/to/sdk
tools/build_android.sh --with-app      # builds build_android/arm64/app/android/libdarkrecomp.so
tools/android/package_apk.sh           # writes build_android/TheDarkness.apk
adb install -r build_android/TheDarkness.apk
```

`package_apk.sh` writes the manifest, links it with aapt2, adds the stripped
library stored and page-aligned (`extractNativeLibs="false"`), adds the PC
menu files from `build_android/arm64/native_assets` under `assets/native`,
and signs with a debug keystore it creates at `build_android/android-debug.keystore`
(set `DARK_ANDROID_KEYSTORE` to use another). `--help` lists the options. It
fails with the `sdkmanager` package to install when build-tools or the
platform are missing.

Package id: `com.darkrecomp.darkness`, minSdk 29, targetSdk 34, landscape.

## Game files

The app looks for `default.xex` in, in order:

1. the `game` intent extra, then the `DARK_GAME_DIR` environment variable (see `env` below);
2. `/sdcard/Android/data/com.darkrecomp.darkness/files/game` (app storage, recommended);
3. `/data/local/tmp/darkness/game` (development copy).

Copy the extracted game (`default.xex`, `Content`, `System`) to app storage.
Launch the app once so Android creates its folder, then:

```bash
adb push Darkness/. /sdcard/Android/data/com.darkrecomp.darkness/files/game/
# or, from a copy already on the device:
adb shell cp -r /data/local/tmp/darkness/game /sdcard/Android/data/com.darkrecomp.darkness/files/
```

`/data/local/tmp` belongs to the shell user. An app can read it only if every
directory is `o+x` and every file `o+r` (`adb shell chmod -R o+rX /data/local/tmp/darkness`),
and SELinux may still refuse app access to `shell_data_file` on some builds.
When no copy is readable the app shows a dialog naming each path it tried and
why, and logs the same; it does not crash.

Settings, saves and caches live in the app's internal storage
(`/data/data/com.darkrecomp.darkness/files`), so uninstalling removes them.

## Smoke test and options

```bash
adb shell am start -n com.darkrecomp.darkness/android.app.NativeActivity --es smoke 1
adb logcat -s DarkRecomp
```

`smoke=1` renders one red quad, reads it back and logs
`[VulkanSmoke] PASS` or `FAIL`, then exits after two seconds. It needs no game.
`smoke=shaders` also compiles every original shader permutation
(`EnginePreviewVulkan::validateShaders`).

Other extras (`--es KEY VALUE`):

| Extra | Effect |
|---|---|
| `game` | Game directory |
| `env` | `NAME=VALUE;NAME=VALUE` set before startup, e.g. `DARK_VULKAN_VALIDATION=1`, `DARK_MUTE=1` |

The activity is `singleTask`: stop it first (`adb shell am force-stop com.darkrecomp.darkness`)
so a new start sees new extras.

All output (stdout, stderr and `DarkAndroidLog`) goes to logcat with tag `DarkRecomp`.

## Input

Every gamepad feeds player 1. Buttons map by keycode (A/B/X/Y, L1/R1, thumbs,
Start, Select to Back); L2/R2 and the analog triggers (`LTRIGGER`/`BRAKE`,
`RTRIGGER`/`GAS`) to the triggers; `AXIS_X/Y` to the left stick; `AXIS_Z/RZ`
(or `RX/RY` on pads that use them) to the right stick; the hat and D-pad keys
to the D-pad. A Back key from a pad is the game's Back button; from the
navigation bar it is Escape. Neither leaves the app. Sony pads (vendor 0x054c)
switch prompts to PlayStation glyphs. A hardware keyboard sends Windows
virtual keys like the desktop builds.

Rumble drives the device vibrator (the Thor's built-in pad has no separate
motor), at the stronger of the two motor levels. External controllers' own
motors are not driven yet.

## Lifecycle

The runtime starts once per process. The window comes and goes with the
activity: the renderer drops presentation on `TERM_WINDOW` and picks up the
new window on `INIT_WINDOW`. While paused the frame loop stops taking frames,
so the guest blocks on frame backpressure. Leaving the game from its menu or
destroying the activity ends the process.
