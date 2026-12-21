# platform/android

Android arm64 (API 29+) counterpart of `platform/macos`. It supplies the Win32,
XAudio2 and XInput stand-ins the shared runtime includes by name (`windows.h`,
`xaudio2.h`, `Xinput.h`, `bcrypt.h`, `thread_diagnostics.h`, `floating_point.h`, ...)
and builds as the static target `DarkAndroidPlatform` (see `CMakeLists.txt`,
pulled in by `cmake/Android.cmake`). Shared code keeps calling the `DarkMac*`
names; they are defined here with the same contracts.

## macOS API → Android replacement

| macOS | Android |
|---|---|
| Mach `thread_suspend` / `thread_resume` | real-time signal (`SIGRTMIN+4`) parking the target on a semaphore |
| `thread_info`, `mach_absolute_time` | `clock_gettime` (thread CPU clock, `CLOCK_MONOTONIC`) |
| `mach_vm_region`, `mach_vm_read_overwrite` | shim-tracked regions, `process_vm_readv` on our own pid |
| `pthread_threadid_np`, `pthread_main_np` | `gettid()`, `gettid() == getpid()` (inline shim in `windows.h`) |
| `pthread_cpu_number_np` | `sched_getcpu` |
| QoS classes, affinity tags | `setpriority` nice values; opt-in `sched_setaffinity`; efficiency classes from `/sys/devices/system/cpu/cpu*/cpu_capacity` |
| `os_unfair_lock`, dispatch | `std::mutex`, `std::condition_variable`, `std::thread` |
| CommonCrypto SHA-256 / AES-128-CBC | `third_party/sha256` (`DarkSha256` one-shot), `third_party/tiny-aes` |
| `arc4random_buf` | `getrandom(2)` |
| `_NSGetExecutablePath`, bundle paths | `DarkAndroidSetModulePath` / `DarkAndroidSetDataDirectory` |
| `NSLocale.preferredLanguages` | `persist.sys.locale` system property |
| GameController (`GCController`) | `DarkAndroidSetGamepadState` bridge fed by the app shell |
| AudioQueue (`audio_driver.mm`) | AAudio float stereo data-callback stream, low-latency, shared mode |
| `<execinfo.h>` (`backtrace`) | `execinfo.h` shim over `_Unwind_Backtrace` + `dladdr` (Bionic has it only from API 33) |
| case-insensitive APFS/NTFS lookups | `DarkAndroidResolvePathCase`: exact path first, then per-component ASCII-casefold match on ENOENT; directory listings cached and revalidated by mtime. Used by every path entry point in `native_shim.cpp` and `settings_shim.cpp`. |
| `shm_open` guest backing | `memfd_create` (in `runtime/native/runtime.cpp`) |

## What the app shell must do at startup

Before the runtime starts (all in `android_shim.h`):

1. `DarkAndroidSetModulePath(path)`: `/proc/self/exe` is `app_process64` inside an
   APK, so `GetModuleFileNameW` needs a real path. The runtime reads bundled
   native assets (video menu `.xcr`/`.xdf`, `CubeWnd.pc.xcr.source.sha256`) from
   its parent directory, so point it at a file in the directory where the shell
   extracted those assets.
2. `DarkAndroidSetDataDirectory(filesDir)`: named-mutex lock files and scratch.
3. Each input frame, `DarkAndroidSetGamepadState(user, state)` per pad (XInput
   ranges, Y up; `connected = false` on removal; `playStation = true` for vendor
   id 0x054c to get PlayStation glyphs).
4. Optionally `DarkAndroidSetRumbleCallback(fn)`: `XInputSetState` forwards motor
   speeds (0..65535) there, e.g. to `Vibrator`/`VibratorManager` via JNI.
5. Redirect stderr to logcat (pipe + reader thread). The shared runtime logs with
   `fprintf(stderr, ...)`, which Android discards. Platform code itself logs via
   `DarkAndroidLog` (logcat tag `DarkRecomp`).

Optional: `DARK_ANDROID_AUDIO_DEVICE_ID=<AAudio device id>` pins audio output,
like `DARK_MAC_AUDIO_DEVICE_UID` on macOS.

## Audio

`audio_driver.cpp` keeps the macOS voice model: 16 submit slots per voice, the
same 5.1 → stereo fold-down and `GetOutputMatrix`, and `OnBufferEnd` per finished
buffer. It then `#include`s `runtime/native/audio_driver.cpp`, as macOS does,
which is why the CMake target gives that one file DarkRuntime's defines and the
generated AOT include path. Differences:

- `CreateMasteringVoice` probes AAudio and returns `ERROR_NOT_FOUND` when no
  output opens, so the runtime falls back to its paced silent sink.
- A disconnect (headphones, Bluetooth, USB) reopens the stream on a worker
  thread, since AAudio forbids closing a stream in its error callback. If reopen
  fails the voice reports `OnVoiceError`.
- `GetPerformanceData` reports AAudio xruns as engine glitches (AudioQueue
  reported none).
- Master volume is a gain in the data callback rather than a queue parameter.

## Known gaps

- Shared code that touches game paths through `std::filesystem`/`std::ifstream`
  directly (`runtime/native/storage.cpp`, the `exists` check in
  `runtime/native/filesystem.cpp` before the weapon cache) bypasses the
  case resolver. Guest file I/O (NtCreateFile, NtQueryFullAttributesFile,
  NtQueryDirectoryFile) goes through it.

- `renderer/engine/subtitle_font.cpp` uses CoreText under `DARK_HOST_POSIX`.
  Android needs its own rasterizer (FreeType or stb_truetype plus a bundled or
  system font) before that file builds.
- `runtime/native/kernel.cpp` lines ~1935: `DarkRecomp::Native::` qualification
  inside its own namespace. Clang (NDK) accepts it, GCC does not; only host GCC
  syntax checks trip on it.
- No QoS on Linux: `thread_diagnostics.h` reports "unavailable" and the
  interactive setter returns `ENOTSUP`. Negative nice values need the app's
  `RLIMIT_NICE`; refusals are logged once and priorities stay at default.
- The guest-thread dispatch trace hook (`DARK_MAC_GUEST_THREAD_TRACE_HOOK`) is
  Apple-only in `ppc_context.template.h` and not enabled here.
- Not yet built with the NDK. Checked only with host `g++ -fsyntax-only` on
  x86-64 Linux using stub `aaudio/AAudio.h`, `android/log.h`,
  `sys/system_properties.h` and stub generated headers. On x86-64 the
  `floating_point.h` fallback honours rounding only; the arm64 FPCR path is the
  one that ships.
