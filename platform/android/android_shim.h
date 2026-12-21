#pragma once
// Android-only entry points the NativeActivity shell calls into the platform
// layer. Nothing in the shared runtime includes this header; it is the glue
// between app/android and the Windows-API stand-ins in native_shim.cpp.
#include <cstdint>

// Paths. GetModuleFileNameW returns the module path (readlink(/proc/self/exe)
// is app_process64 inside an APK, so the app must set it). The data directory
// hosts the named-mutex lock files and any other scratch the shim needs;
// it should be the app's files directory. Both copy the string.
void DarkAndroidSetModulePath(const char *path);
void DarkAndroidSetDataDirectory(const char *path);
const char *DarkAndroidModulePath();
const char *DarkAndroidDataDirectory();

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
void DarkAndroidLog(const char *format, ...) __attribute__((format(printf, 1, 2)));
