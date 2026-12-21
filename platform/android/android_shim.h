#pragma once
// Android-only entry points the NativeActivity shell calls into the platform
// layer. Nothing in the shared runtime includes this header; it is the glue
// between app/android and the Windows-API stand-ins in native_shim.cpp.
#include <cstdint>
#include <string>

// Paths. GetModuleFileNameW returns the module path (readlink(/proc/self/exe)
// is app_process64 inside an APK, so the app must set it). The data directory
// hosts the named-mutex lock files and any other scratch the shim needs;
// it should be the app's files directory. Both copy the string.
void DarkAndroidSetModulePath(const char *path);
void DarkAndroidSetDataDirectory(const char *path);
const char *DarkAndroidModulePath();
const char *DarkAndroidDataDirectory();

// Case-insensitive lookup for existing paths: returns `path` unchanged when it
// exists (or fails for a reason other than ENOENT), otherwise the on-disk
// spelling of each existing component, ASCII-casefolded. Components that do
// not exist keep the requested spelling, so it is safe for paths to create.
// Every file entry point in native_shim.cpp goes through it.
std::string DarkAndroidResolvePathCase(const std::string &path);

// Gamepad bridge. The activity's input queue (AInputEvent) feeds one slot per
// user; XInputGetState reads it. `buttons` uses the XINPUT_GAMEPAD_* bits from
// Xinput.h; sticks are XInput range (-32768..32767, Y up); triggers 0..255.
struct DarkAndroidGamepadState {
    uint16_t buttons = 0;
    uint8_t leftTrigger = 0, rightTrigger = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    bool connected = false;
    // Sony pad (vendor id 0x054c): switches button prompts to PlayStation glyphs.
    bool playStation = false;
};
void DarkAndroidSetGamepadState(unsigned user, const DarkAndroidGamepadState &state);
bool DarkAndroidGetGamepadState(unsigned user, DarkAndroidGamepadState &state);
// XInputSetState forwards rumble here (0..65535 per motor). Null disables it.
void DarkAndroidSetRumbleCallback(void (*callback)(unsigned user, uint16_t low, uint16_t high));

// Logging: logcat tag "DarkRecomp" on Android, stderr elsewhere.
// Save files replaced under `saves` are written in `pending` (same file
// system) and renamed into place on close. Clears unfinished pending files.
void DarkAndroidSetSaveRoot(const char *saves, const char *pending);
// Diagnostics: host waits blocked longer than a threshold (native_shim.cpp).
struct DarkAndroidLongWait {
    int tid;
    unsigned seconds;
    bool infinite, lostWake;
    char objects[400];
};
size_t DarkAndroidLongWaits(unsigned seconds, DarkAndroidLongWait *out, size_t capacity);
void DarkAndroidLog(const char *format, ...) __attribute__((format(printf, 1, 2)));
