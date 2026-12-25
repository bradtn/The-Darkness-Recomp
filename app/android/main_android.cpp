// NativeActivity shell for Android arm64. Mirrors app/macos/main.mm: the same
// settings, runtime start and frame loop, with EnginePreviewVulkan presenting
// to the activity's ANativeWindow and the gamepad fed to the XInput bridge in
// platform/android. Intent extras (adb shell am start ... --es KEY VALUE):
//   smoke=1        render one red quad, read it back, log PASS/FAIL and exit
//   smoke=shaders  as smoke=1, then compile every shader permutation
//   game=PATH      game directory (default.xex, Content, System)
//   env=A=1;B=2    environment variables applied before anything starts
// Clicking both sticks together saves the next frames to files/bugs: pictures
// plus a .dkf capture. DARK_ANDROID_REPLAY=<file.dkf> plays one back in a loop
// without running the game (see runReplay).
#include "runtime/native/guest_lock_trace.h"
#include "runtime/native/runtime.h"
#include "runtime/native/audio_driver.h"
#include "runtime/native/developer_tools.h"
#include "runtime/native/display_mode.h"
#include "runtime/native/draw_distance.h"
#include "runtime/native/fov_settings.h"
#include "runtime/native/graphics_settings.h"
#include "runtime/native/input.h"
#include "runtime/native/keyboard_menu.h"
#include "runtime/native/language_settings.h"
#include "runtime/native/menu_pointer.h"
#include "runtime/native/movement_settings.h"
#include "runtime/native/controller_layout.h"
#include "runtime/native/storage.h"
#include "runtime/native/user_data_paths.h"
#include "runtime/native/video_settings_menu.h"
#include "renderer/engine/scene_work.h"
#include "renderer/engine/simple_mesh.h"
#include "renderer/engine/stored_geometry.h"
#include "renderer/engine/world_mesh.h"
#include "renderer/vulkan/engine_preview_vulkan.h"
#include "app/windows/display_options.h"
#include "app/windows/display_settings.h"
#include "app/windows/keyboard_settings.h"
#include "app/windows/mouse_settings.h"
#include "android_shim.h"
#include "frame_capture.h"
#include "platform/android/ab_switch.h"
#include "platform/android/performance_hint.h"
#include "platform/android/thread_placement.h"
#include "Xinput.h"
#include <android/asset_manager.h>
#include <android/keycodes.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <android/window.h>
#include <android_native_app_glue.h>
#include <jni.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <dlfcn.h>
#include <sys/resource.h>
#include <unwind.h>
#include <csignal>
#include <sys/syscall.h>
#include <unistd.h>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <unistd.h>
#include <vector>

using namespace DarkRecomp;
using namespace DarkRecomp::Native;
namespace fs = std::filesystem;

namespace {
constexpr const char *kTag = "DarkRecomp";

// ---- Logging: the shared code writes to stdout/stderr, which Android drops.
// Session log next to the game folder (Android/data/<package>/files/logs),
// so a player can send it without adb. The previous session is kept too.
std::atomic<FILE *> sessionLog{nullptr};
std::atomic<size_t> sessionLogBytes{0};
constexpr size_t kSessionLogLimit = size_t(64) << 20;
void openSessionLog(const char *externalDataPath) {
    if (!externalDataPath || sessionLog.load()) return;
    const fs::path directory = fs::path(externalDataPath) / "logs";
    std::error_code ec;
    fs::create_directories(directory, ec);
    fs::rename(directory / "darkrecomp.log", directory / "darkrecomp.previous.log", ec);
    if (FILE *file = std::fopen((directory / "darkrecomp.log").c_str(), "w")) {
        setvbuf(file, nullptr, _IOLBF, 0);
        sessionLog.store(file);
    }
}

void redirectStdioToLogcat() {
    static bool started = false;
    if (started) return;
    started = true;
    int fds[2];
    if (pipe(fds) != 0) return;
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setvbuf(stderr, nullptr, _IOLBF, 0);
    dup2(fds[1], STDOUT_FILENO);
    dup2(fds[1], STDERR_FILENO);
    close(fds[1]);
    std::thread([fd = fds[0]] {
        std::string line;
        char buffer[4096];
        for (;;) {
            const ssize_t n = read(fd, buffer, sizeof buffer);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            for (ssize_t i = 0; i < n; ++i) {
                // logcat truncates near 4 KiB; flush long lines in pieces.
                if (buffer[i] == '\n' || line.size() >= 3800) {
                    if (!line.empty()) {
                        __android_log_write(ANDROID_LOG_INFO, kTag, line.c_str());
                        if (FILE *file = sessionLog.load(std::memory_order_acquire);
                            file && sessionLogBytes.fetch_add(line.size() + 1) < kSessionLogLimit) {
                            std::fwrite(line.data(), 1, line.size(), file);
                            std::fputc('\n', file);
                        }
                    }
                    line.clear();
                    if (buffer[i] == '\n') continue;
                }
                line.push_back(buffer[i]);
            }
        }
    }).detach();
}

// ---- UI thread. NativeActivity runs android_main on its own thread, but
// window decoration, dialogs and anything else touching Views must run on
// the activity's main looper. DarkActivity_onCreate (the manifest's
// android.app.func_name) runs there and registers a pipe with that looper;
// any thread posts a one-byte command to it.
enum UiCommand : uint8_t { UiImmersive = 1, UiError, UiRumble, UiDevices, UiToast };
struct UiState {
    ANativeActivity *activity = nullptr;
    int pipe[2] = {-1, -1};
    std::mutex mutex;
    std::string error;
    std::set<int32_t> pendingDevices;
    std::map<int32_t, int32_t> vendors; // device id -> USB vendor id
    struct DeviceInfo { int32_t vendor = 0, product = 0; std::string name; };
    std::map<int32_t, DeviceInfo> devices; // device id -> identity, for the controller layout
    std::deque<std::pair<std::string, bool>> toasts; // text, long duration
    // Intent extras, read on the UI thread before android_main starts.
    std::string smoke, game, env;
} ui;
std::atomic<uint32_t> rumbleLevel{0}; // (low << 16) | high, 0..65535 each

void postUi(UiCommand command) {
    if (ui.pipe[1] < 0) return;
    const uint8_t byte = command;
    while (write(ui.pipe[1], &byte, 1) < 0 && errno == EINTR) {
    }
}

bool jniFailed(JNIEnv *env, const char *what) {
    if (!env->ExceptionCheck()) return false;
    env->ExceptionDescribe(); // Java stack trace to logcat.
    env->ExceptionClear();
    __android_log_print(ANDROID_LOG_WARN, kTag, "[Activity] %s failed", what);
    return true;
}

std::string intentExtra(JNIEnv *env, jobject activity, const char *name) {
    std::string result;
    jclass activityClass = env->GetObjectClass(activity);
    jmethodID getIntent = env->GetMethodID(activityClass, "getIntent", "()Landroid/content/Intent;");
    jobject intent = getIntent ? env->CallObjectMethod(activity, getIntent) : nullptr;
    if (jniFailed(env, "getIntent") || !intent) return result;
    jclass intentClass = env->GetObjectClass(intent);
    jmethodID getStringExtra = env->GetMethodID(intentClass, "getStringExtra", "(Ljava/lang/String;)Ljava/lang/String;");
    jstring key = env->NewStringUTF(name);
    auto value = static_cast<jstring>(env->CallObjectMethod(intent, getStringExtra, key));
    if (!jniFailed(env, "getStringExtra") && value) {
        const char *chars = env->GetStringUTFChars(value, nullptr);
        result = chars ? chars : "";
        env->ReleaseStringUTFChars(value, chars);
        env->DeleteLocalRef(value);
    }
    env->DeleteLocalRef(key);
    env->DeleteLocalRef(intentClass);
    env->DeleteLocalRef(intent);
    env->DeleteLocalRef(activityClass);
    return result;
}

void applyImmersive(JNIEnv *env, jobject activity) {
    // Sticky immersive: no status or navigation bar; a swipe shows them briefly.
    constexpr jint flags = 0x1000 /*IMMERSIVE_STICKY*/ | 0x0004 /*FULLSCREEN*/ | 0x0002 /*HIDE_NAVIGATION*/ |
                           0x0400 /*LAYOUT_FULLSCREEN*/ | 0x0200 /*LAYOUT_HIDE_NAVIGATION*/ | 0x0100 /*LAYOUT_STABLE*/;
    jclass activityClass = env->GetObjectClass(activity);
    jobject window = env->CallObjectMethod(activity, env->GetMethodID(activityClass, "getWindow", "()Landroid/view/Window;"));
    if (jniFailed(env, "getWindow") || !window) return;
    jclass windowClass = env->GetObjectClass(window);
    jobject decor = env->CallObjectMethod(window, env->GetMethodID(windowClass, "getDecorView", "()Landroid/view/View;"));
    if (!jniFailed(env, "getDecorView") && decor) {
        jclass viewClass = env->GetObjectClass(decor);
        env->CallVoidMethod(decor, env->GetMethodID(viewClass, "setSystemUiVisibility", "(I)V"), flags);
        jniFailed(env, "setSystemUiVisibility");
        env->DeleteLocalRef(viewClass);
        env->DeleteLocalRef(decor);
    }
    env->DeleteLocalRef(windowClass);
    env->DeleteLocalRef(window);
    env->DeleteLocalRef(activityClass);
}

void showError(JNIEnv *env, jobject activity, const std::string &message) {
    jclass builderClass = env->FindClass("android/app/AlertDialog$Builder");
    if (jniFailed(env, "AlertDialog.Builder") || !builderClass) return;
    jobject builder = env->NewObject(builderClass, env->GetMethodID(builderClass, "<init>", "(Landroid/content/Context;)V"), activity);
    if (jniFailed(env, "AlertDialog.Builder()") || !builder) return;
    const auto call = [&](const char *name, const char *signature, auto... args) {
        jobject result = env->CallObjectMethod(builder, env->GetMethodID(builderClass, name, signature), args...);
        if (!jniFailed(env, name) && result) env->DeleteLocalRef(result);
    };
    jstring title = env->NewStringUTF("The Darkness could not start");
    jstring text = env->NewStringUTF(message.c_str());
    call("setTitle", "(Ljava/lang/CharSequence;)Landroid/app/AlertDialog$Builder;", title);
    call("setMessage", "(Ljava/lang/CharSequence;)Landroid/app/AlertDialog$Builder;", text);
    call("setCancelable", "(Z)Landroid/app/AlertDialog$Builder;", jboolean(JNI_TRUE));
    call("show", "()Landroid/app/AlertDialog;");
    env->DeleteLocalRef(text);
    env->DeleteLocalRef(title);
    env->DeleteLocalRef(builder);
    env->DeleteLocalRef(builderClass);
}

void showToast(JNIEnv *env, jobject activity, const std::string &message, bool longDuration) {
    jclass toastClass = env->FindClass("android/widget/Toast");
    if (jniFailed(env, "Toast") || !toastClass) return;
    jstring text = env->NewStringUTF(message.c_str());
    jobject toast = env->CallStaticObjectMethod(toastClass,
        env->GetStaticMethodID(toastClass, "makeText", "(Landroid/content/Context;Ljava/lang/CharSequence;I)Landroid/widget/Toast;"),
        activity, text, jint(longDuration ? 1 : 0));
    if (!jniFailed(env, "Toast.makeText") && toast) {
        env->CallVoidMethod(toast, env->GetMethodID(toastClass, "show", "()V"));
        jniFailed(env, "Toast.show");
        env->DeleteLocalRef(toast);
    }
    env->DeleteLocalRef(text);
    env->DeleteLocalRef(toastClass);
}

// The built-in Thor pad has no separate actuator; the device vibrator is it.
// One-shot effects are refreshed by the main loop while the level is held.
void applyRumble(JNIEnv *env, jobject activity) {
    const uint32_t level = rumbleLevel.load(std::memory_order_acquire);
    const uint32_t strongest = std::max(level >> 16, level & 0xffff);
    jclass activityClass = env->GetObjectClass(activity);
    jstring service = env->NewStringUTF("vibrator");
    jobject vibrator = env->CallObjectMethod(activity,
        env->GetMethodID(activityClass, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;"), service);
    env->DeleteLocalRef(service);
    env->DeleteLocalRef(activityClass);
    if (jniFailed(env, "getSystemService(vibrator)") || !vibrator) return;
    jclass vibratorClass = env->GetObjectClass(vibrator);
    if (!strongest) {
        env->CallVoidMethod(vibrator, env->GetMethodID(vibratorClass, "cancel", "()V"));
        jniFailed(env, "Vibrator.cancel");
    } else {
        jclass effectClass = env->FindClass("android/os/VibrationEffect");
        if (!jniFailed(env, "VibrationEffect") && effectClass) {
            const jint amplitude = jint(std::clamp<uint32_t>(strongest >> 8, 1, 255));
            jobject effect = env->CallStaticObjectMethod(effectClass,
                env->GetStaticMethodID(effectClass, "createOneShot", "(JI)Landroid/os/VibrationEffect;"), jlong(1500), amplitude);
            if (!jniFailed(env, "createOneShot") && effect) {
                env->CallVoidMethod(vibrator, env->GetMethodID(vibratorClass, "vibrate", "(Landroid/os/VibrationEffect;)V"), effect);
                jniFailed(env, "Vibrator.vibrate");
                env->DeleteLocalRef(effect);
            }
            env->DeleteLocalRef(effectClass);
        }
    }
    env->DeleteLocalRef(vibratorClass);
    env->DeleteLocalRef(vibrator);
}

// Vendor/product ids and name, which select the pad's saved button layout.
UiState::DeviceInfo deviceInfo(JNIEnv *env, int32_t deviceId) {
    UiState::DeviceInfo info;
    jclass deviceClass = env->FindClass("android/view/InputDevice");
    if (jniFailed(env, "InputDevice") || !deviceClass) return info;
    jobject device = env->CallStaticObjectMethod(deviceClass,
        env->GetStaticMethodID(deviceClass, "getDevice", "(I)Landroid/view/InputDevice;"), jint(deviceId));
    if (!jniFailed(env, "InputDevice.getDevice") && device) {
        info.vendor = env->CallIntMethod(device, env->GetMethodID(deviceClass, "getVendorId", "()I"));
        if (jniFailed(env, "InputDevice.getVendorId")) info.vendor = 0;
        info.product = env->CallIntMethod(device, env->GetMethodID(deviceClass, "getProductId", "()I"));
        if (jniFailed(env, "InputDevice.getProductId")) info.product = 0;
        auto name = jstring(env->CallObjectMethod(device, env->GetMethodID(deviceClass, "getName", "()Ljava/lang/String;")));
        if (!jniFailed(env, "InputDevice.getName") && name) {
            if (const char *chars = env->GetStringUTFChars(name, nullptr)) {
                info.name = chars;
                env->ReleaseStringUTFChars(name, chars);
            }
            env->DeleteLocalRef(name);
        }
        env->DeleteLocalRef(device);
    }
    env->DeleteLocalRef(deviceClass);
    return info;
}

int32_t vendorId(JNIEnv *env, int32_t deviceId) {
    jclass deviceClass = env->FindClass("android/view/InputDevice");
    if (jniFailed(env, "InputDevice") || !deviceClass) return 0;
    jobject device = env->CallStaticObjectMethod(deviceClass,
        env->GetStaticMethodID(deviceClass, "getDevice", "(I)Landroid/view/InputDevice;"), jint(deviceId));
    int32_t vendor = 0;
    if (!jniFailed(env, "InputDevice.getDevice") && device) {
        vendor = env->CallIntMethod(device, env->GetMethodID(deviceClass, "getVendorId", "()I"));
        if (jniFailed(env, "InputDevice.getVendorId")) vendor = 0;
        env->DeleteLocalRef(device);
    }
    env->DeleteLocalRef(deviceClass);
    return vendor;
}

// Attached gamepads at startup, so the game sees a controller before the
// first button press: InputDevice ids whose sources include GAMEPAD or JOYSTICK.
std::vector<int32_t> attachedGamepads(JNIEnv *env) {
    std::vector<int32_t> result;
    jclass deviceClass = env->FindClass("android/view/InputDevice");
    if (jniFailed(env, "InputDevice") || !deviceClass) return result;
    auto ids = static_cast<jintArray>(env->CallStaticObjectMethod(deviceClass,
        env->GetStaticMethodID(deviceClass, "getDeviceIds", "()[I")));
    if (!jniFailed(env, "InputDevice.getDeviceIds") && ids) {
        const jsize count = env->GetArrayLength(ids);
        std::vector<jint> values(static_cast<size_t>(count));
        env->GetIntArrayRegion(ids, 0, count, values.data());
        const jmethodID getDevice = env->GetStaticMethodID(deviceClass, "getDevice", "(I)Landroid/view/InputDevice;");
        const jmethodID getSources = env->GetMethodID(deviceClass, "getSources", "()I");
        for (const jint id : values) {
            jobject device = env->CallStaticObjectMethod(deviceClass, getDevice, id);
            if (jniFailed(env, "InputDevice.getDevice") || !device) continue;
            const jint sources = env->CallIntMethod(device, getSources);
            if (!jniFailed(env, "InputDevice.getSources") &&
                ((sources & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD ||
                 (sources & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK))
                result.push_back(id);
            env->DeleteLocalRef(device);
        }
        env->DeleteLocalRef(ids);
    }
    env->DeleteLocalRef(deviceClass);
    return result;
}

int uiCallback(int fd, int, void *) {
    uint8_t command;
    while (read(fd, &command, 1) == 1) {
        JNIEnv *env = ui.activity->env; // The UI thread's own env.
        jobject activity = ui.activity->clazz;
        switch (command) {
        case UiImmersive:
            applyImmersive(env, activity);
            break;
        case UiError: {
            std::string message;
            {
                std::lock_guard lock(ui.mutex);
                message = ui.error;
            }
            showError(env, activity, message);
            break;
        }
        case UiRumble:
            applyRumble(env, activity);
            break;
        case UiToast: {
            std::deque<std::pair<std::string, bool>> toasts;
            {
                std::lock_guard lock(ui.mutex);
                toasts.swap(ui.toasts);
            }
            for (const auto &[text, longDuration] : toasts) showToast(env, activity, text, longDuration);
            break;
        }
        case UiDevices: {
            std::set<int32_t> pending;
            {
                std::lock_guard lock(ui.mutex);
                pending.swap(ui.pendingDevices);
            }
            for (const int32_t id : pending) {
                auto info = deviceInfo(env, id);
                std::lock_guard lock(ui.mutex);
                ui.vendors[id] = info.vendor;
                ui.devices[id] = std::move(info);
            }
            break;
        }
        default:
            break;
        }
    }
    return 1; // Keep the callback registered.
}

// A short notice over the game, like the shader cache messages.
void toast(const std::string &message, bool longDuration = false) {
    std::printf("[Toast] %s\n", message.c_str());
    {
        std::lock_guard lock(ui.mutex);
        ui.toasts.emplace_back(message, longDuration);
    }
    postUi(UiToast);
}

void reportError(const std::string &message) {
    std::fprintf(stderr, "[Fatal] %s\n", message.c_str());
    {
        std::lock_guard lock(ui.mutex);
        ui.error = message;
    }
    postUi(UiError);
}

// ---- Gamepad: every pad feeds XInput user 0 (one player).
struct Gamepad {
    uint16_t keyButtons = 0, hatButtons = 0;
    float lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0;
    bool l2 = false, r2 = false, connected = false, playStation = false;
    int32_t lastDevice = -1;
} pad;

int16_t stick(float value) {
    return int16_t(std::lround(std::clamp(value, -1.0f, 1.0f) * 32767.0f));
}
uint8_t trigger(float value, bool digital) {
    return digital ? 255 : uint8_t(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
}
void publishGamepad() {
    DarkAndroidGamepadState state;
    state.connected = pad.connected;
    state.playStation = pad.playStation;
    state.buttons = pad.keyButtons | pad.hatButtons;
    state.lx = stick(pad.lx);
    state.ly = stick(-pad.ly); // Android Y grows downward; XInput Y is up.
    state.rx = stick(pad.rx);
    state.ry = stick(-pad.ry);
    state.leftTrigger = trigger(pad.lt, pad.l2);
    state.rightTrigger = trigger(pad.rt, pad.r2);
    DarkAndroidSetGamepadState(0, state);
}
void noteDevice(int32_t device) {
    pad.connected = true;
    if (device == pad.lastDevice) return;
    pad.lastDevice = device;
    std::optional<UiState::DeviceInfo> info;
    {
        std::lock_guard lock(ui.mutex);
        if (auto found = ui.devices.find(device); found != ui.devices.end())
            info = found->second;
        else
            ui.pendingDevices.insert(device);
    }
    if (info) {
        pad.playStation = info->vendor == 0x054c;
        setActiveController(uint32_t(info->vendor), uint32_t(info->product), info->name);
    } else {
        pad.lastDevice = -1; // Identify it on the next event, once the UI thread has looked it up.
        postUi(UiDevices);
    }
}

bool gamepadSource(int32_t source) {
    return (source & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD ||
           (source & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK ||
           (source & AINPUT_SOURCE_DPAD) == AINPUT_SOURCE_DPAD;
}
uint16_t gamepadButton(int32_t key, bool fromPad) {
    switch (key) {
    case AKEYCODE_BUTTON_A: return XINPUT_GAMEPAD_A;
    case AKEYCODE_BUTTON_B: return XINPUT_GAMEPAD_B;
    case AKEYCODE_BUTTON_X: return XINPUT_GAMEPAD_X;
    case AKEYCODE_BUTTON_Y: return XINPUT_GAMEPAD_Y;
    case AKEYCODE_BUTTON_L1: return XINPUT_GAMEPAD_LEFT_SHOULDER;
    case AKEYCODE_BUTTON_R1: return XINPUT_GAMEPAD_RIGHT_SHOULDER;
    case AKEYCODE_BUTTON_THUMBL: return XINPUT_GAMEPAD_LEFT_THUMB;
    case AKEYCODE_BUTTON_THUMBR: return XINPUT_GAMEPAD_RIGHT_THUMB;
    case AKEYCODE_BUTTON_START: return XINPUT_GAMEPAD_START;
    case AKEYCODE_BUTTON_SELECT: return XINPUT_GAMEPAD_BACK;
    default: break;
    }
    if (!fromPad) return 0;
    switch (key) {
    // Pads that send BACK for their select button: the game's Back, never "leave the app".
    case AKEYCODE_BACK: return XINPUT_GAMEPAD_BACK;
    case AKEYCODE_DPAD_UP: return XINPUT_GAMEPAD_DPAD_UP;
    case AKEYCODE_DPAD_DOWN: return XINPUT_GAMEPAD_DPAD_DOWN;
    case AKEYCODE_DPAD_LEFT: return XINPUT_GAMEPAD_DPAD_LEFT;
    case AKEYCODE_DPAD_RIGHT: return XINPUT_GAMEPAD_DPAD_RIGHT;
    default: return 0;
    }
}
unsigned virtualKey(int32_t key) {
    if (key >= AKEYCODE_A && key <= AKEYCODE_Z) return 'A' + unsigned(key - AKEYCODE_A);
    if (key >= AKEYCODE_0 && key <= AKEYCODE_9) return '0' + unsigned(key - AKEYCODE_0);
    if (key >= AKEYCODE_F1 && key <= AKEYCODE_F12) return VK_F1 + unsigned(key - AKEYCODE_F1);
    switch (key) {
    case AKEYCODE_ENTER: case AKEYCODE_NUMPAD_ENTER: return VK_RETURN;
    case AKEYCODE_ESCAPE: case AKEYCODE_BACK: return VK_ESCAPE;
    case AKEYCODE_SPACE: return VK_SPACE;
    case AKEYCODE_TAB: return VK_TAB;
    case AKEYCODE_DEL: return VK_BACK;
    case AKEYCODE_FORWARD_DEL: return VK_DELETE;
    case AKEYCODE_DPAD_UP: return VK_UP;
    case AKEYCODE_DPAD_DOWN: return VK_DOWN;
    case AKEYCODE_DPAD_LEFT: return VK_LEFT;
    case AKEYCODE_DPAD_RIGHT: return VK_RIGHT;
    case AKEYCODE_SHIFT_LEFT: case AKEYCODE_SHIFT_RIGHT: return VK_SHIFT;
    case AKEYCODE_CTRL_LEFT: case AKEYCODE_CTRL_RIGHT: return VK_CONTROL;
    case AKEYCODE_ALT_LEFT: case AKEYCODE_ALT_RIGHT: return VK_MENU;
    case AKEYCODE_MOVE_HOME: return VK_HOME;
    case AKEYCODE_MOVE_END: return VK_END;
    case AKEYCODE_PAGE_UP: return VK_PRIOR;
    case AKEYCODE_PAGE_DOWN: return VK_NEXT;
    default: return 0;
    }
}

HWND inputWindow = nullptr;
bool markBugRequested = false; // Both sticks clicked; android_main thread only.

int32_t onInput(android_app *, AInputEvent *event) {
    const int32_t source = AInputEvent_getSource(event);
    const int32_t device = AInputEvent_getDeviceId(event);
    if (AInputEvent_getType(event) == AINPUT_EVENT_TYPE_KEY) {
        const int32_t key = AKeyEvent_getKeyCode(event), action = AKeyEvent_getAction(event);
        if (action != AKEY_EVENT_ACTION_DOWN && action != AKEY_EVENT_ACTION_UP) return 0;
        const bool down = action == AKEY_EVENT_ACTION_DOWN;
        const bool fromPad = gamepadSource(source);
        if (key == AKEYCODE_BUTTON_L2 || key == AKEYCODE_BUTTON_R2) {
            (key == AKEYCODE_BUTTON_L2 ? pad.l2 : pad.r2) = down;
            noteDevice(device);
            publishGamepad();
            return 1;
        }
        if (const uint16_t bit = gamepadButton(key, fromPad)) {
            constexpr uint16_t sticks = XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB;
            const bool marked = (pad.keyButtons & sticks) == sticks;
            pad.keyButtons = down ? pad.keyButtons | bit : pad.keyButtons & ~bit;
            if (!marked && (pad.keyButtons & sticks) == sticks) markBugRequested = true;
            noteDevice(device);
            publishGamepad();
            return 1;
        }
        if (const unsigned vk = virtualKey(key)) {
            const LPARAM detail = AKeyEvent_getRepeatCount(event) > 0 ? LPARAM(1) << 30 : 0;
            nativeInput().windowMessage(inputWindow, down ? WM_KEYDOWN : WM_KEYUP, vk, detail);
            return 1; // Includes a stray BACK: Escape opens the game's menu, it does not close the app.
        }
        return 0; // Volume, home and the rest stay with the system.
    }
    if (AInputEvent_getType(event) == AINPUT_EVENT_TYPE_MOTION &&
        ((source & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK ||
         (source & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD)) {
        const auto axis = [&](int32_t id) { return AMotionEvent_getAxisValue(event, id, 0); };
        pad.lx = axis(AMOTION_EVENT_AXIS_X);
        pad.ly = axis(AMOTION_EVENT_AXIS_Y);
        // Most pads put the right stick on Z/RZ; some use RX/RY. Take the live pair.
        const float z = axis(AMOTION_EVENT_AXIS_Z), rz = axis(AMOTION_EVENT_AXIS_RZ);
        const float rx = axis(AMOTION_EVENT_AXIS_RX), ry = axis(AMOTION_EVENT_AXIS_RY);
        const bool useR = std::fabs(rx) + std::fabs(ry) > std::fabs(z) + std::fabs(rz);
        pad.rx = useR ? rx : z;
        pad.ry = useR ? ry : rz;
        pad.lt = std::max(axis(AMOTION_EVENT_AXIS_LTRIGGER), axis(AMOTION_EVENT_AXIS_BRAKE));
        pad.rt = std::max(axis(AMOTION_EVENT_AXIS_RTRIGGER), axis(AMOTION_EVENT_AXIS_GAS));
        const float hx = axis(AMOTION_EVENT_AXIS_HAT_X), hy = axis(AMOTION_EVENT_AXIS_HAT_Y);
        pad.hatButtons = uint16_t((hx < -0.5f ? XINPUT_GAMEPAD_DPAD_LEFT : 0) | (hx > 0.5f ? XINPUT_GAMEPAD_DPAD_RIGHT : 0) |
                                  (hy < -0.5f ? XINPUT_GAMEPAD_DPAD_UP : 0) | (hy > 0.5f ? XINPUT_GAMEPAD_DPAD_DOWN : 0));
        noteDevice(device);
        publishGamepad();
        return 1;
    }
    return 0;
}

void onRumble(unsigned user, uint16_t low, uint16_t high) {
    if (user == 0) rumbleLevel.store((uint32_t(low) << 16) | high, std::memory_order_release);
}

// ---- Files.
// Bundled native assets (the PC menu and its archive) ship in the APK under
// assets/native. The runtime looks for them next to the module path, and the
// APK's lib directory is not a readable folder, so copy them to internal
// storage and point the module path there.
fs::path extractBundledAssets(AAssetManager *assets, const fs::path &internal) {
    const fs::path directory = internal / "bundle";
    std::error_code error;
    fs::create_directories(directory, error);
    AAssetDir *dir = AAssetManager_openDir(assets, "native");
    if (!dir) return directory;
    unsigned copied = 0, kept = 0;
    while (const char *name = AAssetDir_getNextFileName(dir)) {
        AAsset *asset = AAssetManager_open(assets, (std::string("native/") + name).c_str(), AASSET_MODE_STREAMING);
        if (!asset) continue;
        std::string data(size_t(AAsset_getLength64(asset)), '\0');
        size_t offset = 0;
        while (offset < data.size()) {
            const int n = AAsset_read(asset, data.data() + offset, data.size() - offset);
            if (n <= 0) break;
            offset += size_t(n);
        }
        AAsset_close(asset);
        if (offset != data.size()) {
            std::fprintf(stderr, "[Assets] short read of %s\n", name);
            continue;
        }
        const fs::path target = directory / name;
        std::ifstream existing(target, std::ios::binary);
        const std::string current((std::istreambuf_iterator<char>(existing)), std::istreambuf_iterator<char>());
        if (existing && current == data) {
            ++kept;
            continue;
        }
        const fs::path temporary = target.string() + ".tmp";
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        output.write(data.data(), std::streamsize(data.size()));
        output.close();
        if (!output || std::rename(temporary.c_str(), target.c_str()) != 0) {
            std::fprintf(stderr, "[Assets] cannot write %s\n", target.c_str());
            continue;
        }
        ++copied;
    }
    AAssetDir_close(dir);
    std::printf("[Assets] bundle=%s copied=%u unchanged=%u\n", directory.c_str(), copied, kept);
    return directory;
}

std::optional<fs::path> findGame(const ANativeActivity *activity, std::string &report) {
    std::vector<std::pair<fs::path, const char *>> candidates;
    // An explicit choice wins over the default locations.
    if (!ui.game.empty()) candidates.emplace_back(ui.game, "intent extra 'game'");
    if (const char *env = std::getenv("DARK_GAME_DIR"); env && *env) candidates.emplace_back(env, "DARK_GAME_DIR");
    if (activity->externalDataPath) candidates.emplace_back(fs::path(activity->externalDataPath) / "game", "app storage");
    candidates.emplace_back("/data/local/tmp/darkness/game", "development copy");
    for (const auto &[path, label] : candidates) {
        const auto xex = path / "default.xex";
        if (access(xex.c_str(), R_OK) == 0) {
            std::printf("[Paths] game=%s (%s)\n", path.c_str(), label);
            // A file the app cannot read (copied with the wrong owner or
            // mode) makes the title run without it, e.g. a black 3D screen.
            std::vector<std::string> unreadable;
            std::error_code walkError;
            for (fs::recursive_directory_iterator it(path, fs::directory_options::skip_permission_denied, walkError), end;
                 !walkError && it != end; it.increment(walkError)) {
                if (!it->is_regular_file(walkError) || access(it->path().c_str(), R_OK) == 0) continue;
                unreadable.push_back(fs::relative(it->path(), path, walkError).string());
            }
            if (!unreadable.empty()) {
                std::string list;
                for (size_t i = 0; i < unreadable.size() && i < 8; ++i) list += "\n- " + unreadable[i];
                if (unreadable.size() > 8) list += "\n- ... and " + std::to_string(unreadable.size() - 8) + " more";
                throw std::runtime_error("The app cannot read " + std::to_string(unreadable.size()) +
                    " game file(s) in " + path.string() + ":" + list +
                    "\nCopy the game folder again with a file manager, or fix the file permissions.");
            }
            return path;
        }
        const int error = errno;
        report += "\n- " + path.string() + ": " + std::strerror(error);
        // adb-pushed files under /data/local/tmp belong to shell. An app needs
        // o+x on every directory and o+r on every file, and SELinux may still
        // refuse shell_data_file to apps; the app storage copy always works.
        if (error == EACCES && path.string().starts_with("/data/local/tmp"))
            report += " (run: adb shell chmod -R o+rX /data/local/tmp/darkness; if it still fails, copy the game to app storage)";
    }
    return std::nullopt;
}

void applyEnvironmentExtra(const std::string &text) {
    size_t start = 0;
    while (start < text.size()) {
        const size_t end = std::min(text.find(';', start), text.size());
        const std::string item = text.substr(start, end - start);
        if (const size_t equals = item.find('='); equals != std::string::npos && equals > 0) {
            setenv(item.substr(0, equals).c_str(), item.substr(equals + 1).c_str(), 1);
            std::printf("[Env] %s\n", item.c_str());
        }
        start = end + 1;
    }
}

SimpleMesh smokeQuad() {
    SimpleMesh mesh;
    mesh.projection = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    mesh.vertices = {{{-1, -1, 0.5f}, {0, 1}, {1, 0, 0, 1}},
                     {{1, -1, 0.5f}, {1, 1}, {1, 0, 0, 1}},
                     {{1, 1, 0.5f}, {1, 0}, {1, 0, 0, 1}},
                     {{-1, 1, 0.5f}, {0, 0}, {1, 0, 0, 1}}};
    mesh.indices = {0, 1, 2, 0, 2, 3};
    auto image = std::make_shared<AlphaImage>();
    image->width = image->height = 1;
    image->pixels = {255};
    mesh.texture = image;
    mesh.opaque = true;
    return mesh;
}

bool envFlagSet(const char *name) {
    const char *value = std::getenv(name);
    return value && *value && std::strcmp(value, "0") != 0;
}

// ---- Activity state, touched only on the android_main thread.
struct App {
    android_app *app = nullptr;
    std::unique_ptr<EnginePreviewVulkan> renderer;
    bool resumed = false, focused = false, windowReady = false;
    std::atomic<int> loadState{0}; // 0 idle, 1 loading, 2 loaded, 3 failed
    std::string loadError;
    bool guestStarted = false, failed = false;
};
App state;

void focus(bool focused) {
    state.focused = focused;
    nativeInput().windowMessage(inputWindow, WM_ACTIVATEAPP, focused, 0);
    nativeInput().windowMessage(inputWindow, focused ? WM_SETFOCUS : WM_KILLFOCUS, 0, 0);
}

[[noreturn]] void shutdown(int code) {
    std::puts("[Shutdown] beginning native shutdown.");
    DarkAndroidSetRumbleCallback(nullptr);
    rumbleLevel = 0;
    nativeInput().shutdownControllers();
    setPreviewFrameBackpressure(false);
    if (state.renderer) {
        state.renderer->waitForGpu();
        state.renderer->printPerformance();
    }
    if (state.guestStarted) AudioRenderDriver::instance().shutdown();
    std::fflush(nullptr);
    // Guest worker threads own translated stacks until process teardown,
    // and the runtime cannot start twice in one process.
    std::_Exit(code);
}

void onCommand(android_app *app, int32_t command) {
    switch (command) {
    case APP_CMD_INIT_WINDOW:
        state.windowReady = app->window != nullptr;
        if (state.renderer && app->window) {
            state.renderer->setWindow(app->window);
            state.renderer->layoutPresentation();
        }
        break;
    case APP_CMD_TERM_WINDOW:
        // The glue releases the window right after this returns.
        state.windowReady = false;
        if (state.renderer) state.renderer->setWindow(nullptr);
        break;
    case APP_CMD_WINDOW_RESIZED:
    case APP_CMD_CONFIG_CHANGED:
    case APP_CMD_CONTENT_RECT_CHANGED:
        if (state.renderer && state.windowReady) state.renderer->layoutPresentation();
        break;
    case APP_CMD_GAINED_FOCUS:
        focus(true);
        postUi(UiImmersive);
        break;
    case APP_CMD_LOST_FOCUS:
        focus(false);
        break;
    case APP_CMD_RESUME:
        state.resumed = true;
        break;
    case APP_CMD_PAUSE:
        state.resumed = false;
        // Android may kill a paused app without warning: keep compiled shaders.
        if (state.renderer) state.renderer->savePipelineCache();
        break;
    case APP_CMD_DESTROY:
        shutdown(0);
    default:
        break;
    }
}

// Drain the looper. timeoutMs < 0 blocks until an event arrives.
void pollEvents(int timeoutMs) {
    for (;;) {
        int events = 0;
        android_poll_source *source = nullptr;
        const int ident = ALooper_pollOnce(timeoutMs, nullptr, &events, reinterpret_cast<void **>(&source));
        if (ident < 0) return; // Timeout, wake or error: nothing more queued.
        if (source) source->process(state.app, source);
        if (state.app->destroyRequested) shutdown(0);
        timeoutMs = 0;
    }
}

void waitForWindow() {
    while (!state.windowReady) pollEvents(-1);
}

// Refresh rumble on the UI thread on change, and before the one-shot runs out.
void rumbleTick() {
    static uint32_t last = 0;
    static auto lastPost = std::chrono::steady_clock::time_point{};
    const uint32_t level = rumbleLevel.load(std::memory_order_acquire);
    const auto now = std::chrono::steady_clock::now();
    if (level != last || (level && now - lastPost > std::chrono::seconds(1))) {
        last = level;
        lastPost = now;
        postUi(UiRumble);
    }
}

[[noreturn]] void idleAfterError() {
    // Keep the activity alive so the dialog stays readable; leaving the app ends it.
    state.failed = true;
    for (;;) pollEvents(-1);
}

// Alternates the performance switches while running; see ab_switch.h.
void abTick(std::chrono::steady_clock::time_point now, uint64_t frames) {
    static const unsigned seconds = [] {
        const char *value = std::getenv("DARK_ANDROID_AB");
        return value ? unsigned(std::atoi(value)) : 0u;
    }();
    if (!seconds) return;
    static auto next = now + std::chrono::seconds(seconds);
    if (now < next) return;
    next = now + std::chrono::seconds(seconds);
    static std::atomic<bool> &abSwitch = []() -> std::atomic<bool> & {
        const char *value = std::getenv("DARK_ANDROID_AB_ONLY");
        const std::string only = value ? value : "";
        if (only == "phase") return darkAndroidPhaseLockOff;
        if (only == "draw") return darkAndroidDrawShortcutsOff;
        if (only == "hint") return darkAndroidPerformanceHintOff;
        if (only == "place") return darkAndroidPlacementOff;
        return darkAndroidOldPaths;
    }();
    static bool old = false;
    old = !old;
    abSwitch.store(old, std::memory_order_relaxed);
    const auto wall = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::printf("[AB] t=%.2f old=%u frames=%llu\n", wall, unsigned(old), static_cast<unsigned long long>(frames));
    std::fflush(stdout);
}

// "Mark this bug": keeps a few consecutive frames as the renderer received
// them, with a picture of each, so a flicker shows up as a difference.
class BugMarker {
    static constexpr size_t frameCount = 3;
    static inline std::atomic<bool> writing{false};
    bool active = false, inFrame = false;
    fs::path stem;
    std::vector<CapturedFrame> frames;
    SimpleMesh current; // Renderer state the first frame starts with.

public:
    void request(const fs::path &directory) {
        if (active) return;
        if (writing) {
            toast("Still saving the last one");
            return;
        }
        std::error_code ec;
        fs::create_directories(directory, ec);
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_r(&now, &local);
        char name[40];
        std::strftime(name, sizeof name, "bug-%Y%m%d-%H%M%S", &local);
        stem = directory / name;
        frames.clear();
        active = true;
        inFrame = false;
    }
    void before(const EnginePreviewVulkan &renderer, const std::vector<SimpleMesh> &meshes, const PreviewFramePart &part) {
        if (!active) return;
        if (part.first) {
            if (frames.empty()) current.displayGamma = renderer.displayGamma();
            frames.emplace_back();
            if (current.displayGamma) frames.back().push_back(std::exchange(current, {}));
            inFrame = true;
        }
        if (inFrame) frames.back().insert(frames.back().end(), meshes.begin(), meshes.end());
    }
    // After a finished frame. A failure loses the mark, never the game.
    void after(EnginePreviewVulkan &renderer) {
        if (!active || !inFrame) return;
        inFrame = false;
        try {
            renderer.saveBmp(stem.string() + "-" + std::to_string(frames.size()) + ".bmp");
        } catch (const std::exception &error) {
            std::printf("[Bug] picture failed: %s\n", error.what());
        }
        if (frames.size() < frameCount) return;
        active = false;
        writing = true;
        toast("Marking this spot...");
        std::thread([path = fs::path(stem.string() + ".dkf"), saved = std::move(frames)]() mutable {
            setpriority(PRIO_PROCESS, gettid(), 10);
            try {
                saveFrames(path, saved);
                std::printf("[Bug] saved %s\n", path.c_str());
                toast("Spot saved");
            } catch (const std::exception &error) {
                std::printf("[Bug] capture failed: %s\n", error.what());
                std::error_code ec;
                fs::remove(path, ec);
                toast("Could not save this spot");
            }
            saved.clear();
            writing = false;
        }).detach();
        frames.clear();
    }
};

void listFrames(const fs::path &path, const std::vector<CapturedFrame> &frames) {
    std::unique_ptr<FILE, int (*)(FILE *)> out(std::fopen(path.c_str(), "w"), std::fclose);
    if (!out) return;
    for (size_t f = 0; f < frames.size(); ++f)
        for (size_t i = 0; i < frames[f].size(); ++i) {
            const auto &mesh = frames[f][i];
            std::fprintf(out.get(), "%zu %zu ", f + 1, i);
            if (const auto *d = mesh.world.get()) {
                std::fprintf(out.get(), "draw material=%u fragment=%s flags=%x vertices=%08x indices=%08x first=%u count=%u "
                                        "color=%llx depth=%llx textures=",
                             unsigned(d->material), d->fragmentName.c_str(), d->fragmentFlags,
                             d->geometry.vertices ? d->geometry.vertices->address : 0,
                             d->geometry.indices ? d->geometry.indices->address : 0, d->geometry.firstIndex,
                             d->geometry.indexCount, static_cast<unsigned long long>(d->surfaceKey(0)),
                             static_cast<unsigned long long>(d->surfaceKey(4)));
                for (unsigned slot = 0; slot < 16; ++slot)
                    if (d->textures[slot] || d->textureObjects[slot].object)
                        std::fprintf(out.get(), "%u:%u%s,", slot, unsigned(d->textureIds[slot]), d->textures[slot] ? "" : "*");
                std::fputs(" attributes=", out.get());
                for (const auto byte : d->attributes) std::fprintf(out.get(), "%02x", byte);
                std::fputc('\n', out.get());
            } else
                std::fprintf(out.get(), "%s\n",
                             mesh.worldClear     ? "clear"
                             : mesh.worldResolve ? "resolve"
                             : mesh.worldPresent ? "present"
                             : mesh.worldQuery   ? (mesh.worldQueryBegin ? "query begin" : "query end")
                             : mesh.displayGamma ? "gamma"
                             : mesh.video        ? "video"
                                                 : "2d");
        }
}

// Loops a capture without the game: the same view every time, for measuring
// the renderer and for finding a wrong draw. Never returns.
//   DARK_ANDROID_REPLAY=<file.dkf>
//   DARK_ANDROID_REPLAY_FPS=<n>          pace; default the game's limit, 0 = uncapped
//   DARK_ANDROID_REPLAY_SHOTS=1          save each frame's picture and the draw list, then exit
//   DARK_ANDROID_REPLAY_SKIP=<a>-<b>     leave out world draws at these command numbers
// DARK_ANDROID_AB works as in the game.
[[noreturn]] void runReplay(const fs::path &path) {
    auto &renderer = *state.renderer;
    auto frames = loadFrames(path);
    if (frames.empty()) throw std::runtime_error("The frame capture is empty.");
    size_t commands = 0;
    for (const auto &frame : frames) commands += frame.size();
    std::printf("[Replay] %s frames=%zu commands=%zu\n", path.c_str(), frames.size(), commands);
    const bool shots = envFlagSet("DARK_ANDROID_REPLAY_SHOTS");
    if (shots) listFrames(path.string() + ".txt", frames);
    unsigned skipFrom = 0, skipTo = 0;
    if (const char *skip = std::getenv("DARK_ANDROID_REPLAY_SKIP"); skip && std::sscanf(skip, "%u-%u", &skipFrom, &skipTo) == 2)
        for (auto &frame : frames)
            for (size_t i = frame.size(); i-- > 0;)
                if (i >= skipFrom && i <= skipTo && frame[i].world) frame.erase(frame.begin() + ptrdiff_t(i));
    const char *pace = std::getenv("DARK_ANDROID_REPLAY_FPS");
    const unsigned fps = pace ? unsigned(std::atoi(pace)) : graphicsSettings().frameRateLimit;
    const auto threadSeconds = [] {
        timespec value{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value);
        return double(value.tv_sec) + double(value.tv_nsec) * 1e-9;
    };
    std::vector<MetalFrameTimings> completed;
    auto reportStart = std::chrono::steady_clock::now(), nextFrame = reportStart;
    uint64_t total = 0, counted = 0, gpuCount = 0;
    double cpu = 0, gpu = 0;
    bool old = false;
    for (;;) {
        const bool presenting = state.resumed && state.windowReady;
        pollEvents(presenting ? 0 : 250);
        if (!presenting) continue;
        const size_t index = total % frames.size();
        const double cpuStart = threadSeconds();
        renderer.render(frames[index]);
        renderer.copyToDisplay();
        cpu += threadSeconds() - cpuStart;
        ++total;
        ++counted;
        // Several passes first, so targets carried between frames settle.
        if (shots && total > frames.size() * 10) {
            renderer.saveBmp(path.string() + "-replay-" + std::to_string(index + 1) + ".bmp");
            if (index + 1 == frames.size()) {
                std::puts("[Replay] pictures saved");
                shutdown(0);
            }
        }
        renderer.takeCompletedTimings(completed);
        for (const auto &timing : completed)
            if (timing.gpuMilliseconds >= 0) {
                gpu += timing.gpuMilliseconds;
                ++gpuCount;
            }
        const auto now = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(now - reportStart).count();
        if (elapsed >= 5) {
            std::printf("[Replay] old=%u fps=%.1f cpuMs=%.3f gpuMs=%.3f\n", unsigned(old), double(counted) / elapsed,
                        cpu * 1000 / double(counted), gpuCount ? gpu / double(gpuCount) : -1);
            std::fflush(stdout);
            reportStart = now;
            counted = gpuCount = 0;
            cpu = gpu = 0;
        }
        abTick(now, total);
        const bool nowOld = darkAndroidOldPaths || darkAndroidDrawShortcutsOff || darkAndroidPhaseLockOff ||
                            darkAndroidPerformanceHintOff || darkAndroidPlacementOff;
        if (nowOld != old) { // Never mix two phases in one report.
            old = nowOld;
            reportStart = now;
            counted = gpuCount = 0;
            cpu = gpu = 0;
        }
        if (fps) {
            nextFrame += std::chrono::nanoseconds(1000000000 / fps);
            if (nextFrame < now) nextFrame = now;
            std::this_thread::sleep_until(nextFrame);
        }
    }
}

[[noreturn]] void runSmoke(bool shaders) {
    auto &renderer = *state.renderer;
    renderer.render({smokeQuad()});
    renderer.copyToDisplay();
    const uint32_t pixel = renderer.readPixel(renderer.renderWidth() / 2, renderer.renderHeight() / 2);
    const bool red = (pixel & 0xff) >= 200 && ((pixel >> 8) & 0xff) <= 40 && ((pixel >> 16) & 0xff) <= 40;
    std::printf("[VulkanSmoke] centerPixel=%08x\n", pixel);
    std::puts(red ? "[VulkanSmoke] PASS: Vulkan pipeline rendered and read back a red quad."
                  : "[VulkanSmoke] FAIL: expected a red center pixel.");
    bool ok = red;
    if (const char *dir = std::getenv("DARK_VULKAN_SPIRV_TEST"); dir && *dir) {
        EnginePreviewVulkan::testSpirvDirectory(dir);
    } else if (shaders) {
        const auto start = std::chrono::steady_clock::now();
        try {
            if (!std::getenv("DARK_VULKAN_DUMP_DIR") && state.app && state.app->activity->externalDataPath)
                setenv("DARK_VULKAN_DUMP_DIR", state.app->activity->externalDataPath, 0);
            const uint32_t programs = EnginePreviewVulkan::validateShaders();
            std::printf("[VulkanSmoke] shaders PASS: %u programs in %.1f s\n", programs,
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        } catch (const std::exception &error) {
            std::printf("[VulkanSmoke] shaders FAIL: %s\n", error.what());
            ok = false;
        }
    }
    // Leave the quad on screen briefly so a person watching sees the result.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < until) pollEvents(100);
    ANativeActivity_finish(state.app->activity);
    shutdown(ok ? 0 : 1);
}
} // namespace

// Runs on the activity's UI thread (manifest meta-data android.app.func_name).
extern "C" __attribute__((visibility("default"))) void DarkActivity_onCreate(ANativeActivity *activity, void *savedState,
                                                                             size_t savedStateSize) {
    // Everything android_main reads is ready before the glue starts it.
    ui.activity = activity;
    if (ui.pipe[0] < 0 && pipe(ui.pipe) == 0) {
        fcntl(ui.pipe[0], F_SETFL, fcntl(ui.pipe[0], F_GETFL) | O_NONBLOCK);
        ALooper_addFd(ALooper_forThread(), ui.pipe[0], ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT, uiCallback, nullptr);
    }
    JNIEnv *env = activity->env;
    {
        std::lock_guard lock(ui.mutex);
        ui.smoke = intentExtra(env, activity->clazz, "smoke");
        ui.game = intentExtra(env, activity->clazz, "game");
        ui.env = intentExtra(env, activity->clazz, "env");
        for (const int32_t id : attachedGamepads(env)) {
            ui.devices[id] = deviceInfo(env, id);
            ui.vendors[id] = ui.devices[id].vendor;
        }
    }
    ANativeActivity_setWindowFlags(activity, AWINDOW_FLAG_KEEP_SCREEN_ON | AWINDOW_FLAG_FULLSCREEN, 0);
    applyImmersive(env, activity->clazz);
    ANativeActivity_onCreate(activity, savedState, savedStateSize); // native_app_glue: starts android_main
}

// ---- Host loop watchdog: when the frame loop stops for 3 s, log its stack
// (module + offset per frame) once per stall, so a hang on a user's device can
// be symbolized against the unstripped library.
namespace hostWatch {
std::atomic<uint64_t> beat{0};
std::atomic<pid_t> hostThread{0};
constexpr int kMaxFrames = 64;
uintptr_t frames[kMaxFrames];
std::atomic<int> frameCount{-1};
int signalNumber() { return SIGRTMIN + 6; }
_Unwind_Reason_Code collect(_Unwind_Context *context, void *argument) {
    auto &count = *static_cast<int *>(argument);
    if (count >= kMaxFrames) return _URC_END_OF_STACK;
    frames[count++] = _Unwind_GetIP(context);
    return _URC_NO_REASON;
}
void handler(int, siginfo_t *, void *) {
    int count = 0;
    _Unwind_Backtrace(collect, &count);
    frameCount.store(count, std::memory_order_release);
}
// Signal one thread and print its stack; false if it did not answer.
bool printStack(pid_t tid, const char *label) {
    frameCount.store(-1);
    if (syscall(SYS_tgkill, getpid(), tid, signalNumber()) != 0) return false;
    for (int wait = 0; wait < 100 && frameCount.load(std::memory_order_acquire) < 0; ++wait)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const int count = frameCount.load(std::memory_order_acquire);
    std::printf("[HostWatch] %s tid %d stack (%d frames):\n", label, int(tid), count);
    for (int i = 0; i < count; ++i) {
        Dl_info info{};
        if (dladdr(reinterpret_cast<void *>(frames[i]), &info) && info.dli_fname) {
            const char *slash = std::strrchr(info.dli_fname, '/');
            std::printf("[HostWatch]  #%02d %s+0x%zx %s\n", i, slash ? slash + 1 : info.dli_fname,
                        size_t(frames[i] - uintptr_t(info.dli_fbase)), info.dli_sname ? info.dli_sname : "");
        } else {
            std::printf("[HostWatch]  #%02d 0x%zx\n", i, size_t(frames[i]));
        }
    }
    return count >= 0;
}
// Waits blocked 15 s or more (each once), with their objects and stack, so a
// game that stops progressing on a user's device shows what it is waiting on.
void reportLongWaits() {
    static int stacksLeft = 48;
    DarkAndroidLongWait waits[16];
    const size_t found = DarkAndroidLongWaits(15, waits, 16);
    for (size_t i = 0; i < found; ++i) {
        const auto &wait = waits[i];
        std::printf("[WaitWatch] tid %d blocked %u s%s%s on: %s\n", wait.tid, wait.seconds,
                    wait.infinite ? " (no timeout)" : "", wait.lostWake ? " LOST WAKE: object is ready" : "",
                    wait.objects);
        if (stacksLeft > 0 && (wait.lostWake || wait.infinite)) {
            --stacksLeft;
            printStack(wait.tid, "waiting");
        }
    }
    if (found) std::fflush(nullptr);
}
// On a crash, print the lock recorder, then let the previous handler (Android's
// own, which writes the tombstone) take the fault when the instruction reruns.
struct sigaction previousSegv, previousBus;
void crashHandler(int number, siginfo_t *, void *) {
    static std::atomic<bool> entered{false};
    const int savedErrno = errno;
    if (!entered.exchange(true)) {
        GuestLockTrace::dump(nullptr, number == SIGBUS ? "crash (SIGBUS)" : "crash (SIGSEGV)");
        usleep(200000); // The log reader drains the pipe.
    }
    sigaction(number, number == SIGBUS ? &previousBus : &previousSegv, nullptr);
    errno = savedErrno;
}
void start() {
    hostThread = pid_t(gettid());
    struct sigaction crash {};
    crash.sa_sigaction = crashHandler;
    crash.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&crash.sa_mask);
    sigaction(SIGSEGV, &crash, &previousSegv);
    sigaction(SIGBUS, &crash, &previousBus);
    struct sigaction action {};
    action.sa_sigaction = handler;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&action.sa_mask);
    if (sigaction(signalNumber(), &action, nullptr) != 0) return;
    std::thread([] {
        uint64_t last = beat.load();
        int stalledSeconds = 0;
        bool reported = false;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            reportLongWaits();
            if (memory) GuestLockTrace::reportStuckLocks(memory->base(), 5);
            const uint64_t now = beat.load();
            if (now != last) {
                if (reported) std::printf("[HostWatch] frame loop resumed after %d s\n", stalledSeconds);
                last = now; stalledSeconds = 0; reported = false;
                continue;
            }
            if (++stalledSeconds < 3 || reported) continue;
            reported = true;
            std::printf("[HostWatch] frame loop stalled %d s\n", stalledSeconds);
            printStack(hostThread.load(), "host loop");
            std::fflush(nullptr);
        }
    }).detach();
}
}

void android_main(android_app *app) {
    redirectStdioToLogcat();
    umask(002); // Saves and logs in Android/data stay readable from adb and file tools.
    openSessionLog(app->activity->externalDataPath);
    std::puts("[Build] DarkRecomp native Android arm64 / Vulkan");
    state.app = app;
    app->onAppCmd = onCommand;
    app->onInputEvent = onInput;
    // An opaque, stable handle: input only compares it and tracks focus.
    inputWindow = app;
    nativeInput().attachWindow(inputWindow);
    std::string smoke, envExtra;
    {
        std::lock_guard lock(ui.mutex);
        smoke = ui.smoke;
        envExtra = ui.env;
        // Startup controllers: report one as connected before any input.
        for (const auto &[id, info] : ui.devices) {
            pad.connected = true;
            pad.lastDevice = id;
            pad.playStation = pad.playStation || info.vendor == 0x054c;
            setActiveController(uint32_t(info.vendor), uint32_t(info.product), info.name);
        }
    }
    publishGamepad();
    DarkAndroidSetRumbleCallback(onRumble);
    try {
        applyEnvironmentExtra(envExtra);
        // App policy defaults, as on macOS; explicit environment values win.
        for (const char *policy : {"DARK_VULKAN_ALPHA_ALWAYS", "DARK_MAC_BATCH_GUEST_READS",
                                   "DARK_MAC_GUEST_READ_SPAN_CACHE", "DARK_MAC_EXTRA_METADATA_LEASES",
                                   "DARK_MAC_STORED_DRAW_INTO", "DARK_MAC_FRAME_PRODUCER_QOS",
                                   "DARK_MAC_CACHED_FULL_READ_WRAPPER"})
            setenv(policy, "1", 0);
        // Handhelds: park the title's frame-wait loop until work is published
        // instead of spinning a core (issue #162). DARK_APP_POLL=yield or 0 overrides.
        setenv("DARK_APP_POLL", "notify", 0);
        // internalDataPath is /data/user/0/<pkg>/files and /data/user/0 is a symlink to
        // /data/data; the runtime refuses user-data roots below a link, so use the real path.
        fs::path internal = app->activity->internalDataPath;
        {
            std::error_code ec;
            fs::create_directories(internal, ec);
            const auto real = fs::canonical(internal, ec);
            if (!ec) internal = real;
        }
        const fs::path bundle = extractBundledAssets(app->activity->assetManager, internal);
        // GetModuleFileNameW: the runtime takes bundled assets from this file's directory.
        DarkAndroidSetModulePath((bundle / "libdarkrecomp.so").c_str());
        DarkAndroidSetDataDirectory(internal.c_str());

        const bool smokeMode = !smoke.empty() && smoke != "0";
        std::optional<UserDataPaths> paths;
        fs::path game;
        GraphicsSettings graphics;
        if (!smokeMode) {
            std::string report;
            const auto found = findGame(app->activity, report);
            if (!found) {
                const std::string external = app->activity->externalDataPath ? app->activity->externalDataPath : "";
                reportError("No game found. Copy the extracted game folder (default.xex, Content, System) to " +
                            external + "/game\n\nChecked:" + report);
                idleAfterError();
            }
            game = *found;
            paths = resolveUserDataPaths(game, internal);
            prepareUserDataDirectory(*paths);
            // Saves live in the app's external files folder (Android/data/<pkg>/files/saves),
            // where players can back them up and repair them; older builds kept them in
            // the private internal folder, so move those across once.
            if (app->activity->externalDataPath && *app->activity->externalDataPath) {
                const fs::path external = app->activity->externalDataPath;
                const fs::path saves = external / "saves";
                std::error_code ec;
                if (!fs::exists(saves, ec) && fs::exists(paths->saves, ec) && !fs::is_empty(paths->saves, ec)) {
                    fs::copy(paths->saves, saves, fs::copy_options::recursive, ec);
                    if (ec) {
                        std::printf("[Paths] could not move saves to %s: %s\n", saves.c_str(), ec.message().c_str());
                        fs::remove_all(saves, ec);
                    } else {
                        fs::remove_all(paths->saves, ec);
                        std::printf("[Paths] moved saves to %s\n", saves.c_str());
                    }
                }
                if (!fs::exists(paths->saves, ec) || fs::is_empty(paths->saves, ec)) {
                    fs::create_directories(saves, ec);
                    paths->saves = saves;
                }
                // Readable by adb and file tools, like the game folder the player copied in.
                for (auto it = fs::recursive_directory_iterator(saves, ec); !ec && it != fs::recursive_directory_iterator();
                     it.increment(ec))
                    fs::permissions(it->path(), it->is_directory() ? fs::perms(0775) : fs::perms(0664),
                                    fs::perm_options::add, ec);
                fs::permissions(saves, fs::perms(0775), fs::perm_options::add, ec);
                DarkAndroidSetSaveRoot(paths->saves.c_str(), (external / "save-pending").c_str());
            }
            Storage::SetSaveRootOverride(paths->saves);
            std::printf("[Paths] saves=%s\n", paths->saves.c_str());
            std::printf("[Paths] data=%s\n", paths->root.c_str());
            graphics = loadGraphicsSettings(paths->settings);
        }

        waitForWindow();
        // Landscape only: a portrait size here is the window before rotation settles.
        const uint32_t windowWidth = uint32_t(ANativeWindow_getWidth(app->window));
        const uint32_t windowHeight = uint32_t(ANativeWindow_getHeight(app->window));
        const NativeDisplaySize output{std::max(windowWidth, windowHeight), std::min(windowWidth, windowHeight)};
        const auto renderSize = renderSizeForDisplay(output, smokeMode ? 720 : graphics.renderHeight);
        if (!renderSize.width) throw std::runtime_error("The window has no usable size.");
        const uint32_t resolutionScale = nativeResolutionScale(renderSize);
        if (!smokeMode) {
            std::error_code ec;
            fs::create_directories(internal / "shader_cache", ec);
            EnginePreviewVulkan::setCacheDirectory(internal / "shader_cache");
        }
        state.renderer = std::make_unique<EnginePreviewVulkan>(
            app->window, renderSize.width, renderSize.height, resolutionScale, std::function<void()>{},
            (smokeMode || envFlagSet("DARK_DISPLAY_8BIT")) ? MetalDisplayPrecision::Compatibility8
                                                          : MetalDisplayPrecision::Original10);
        auto &renderer = *state.renderer;
        std::printf("[Display] window=%ux%u render=%ux%u scale=%u\n", windowWidth, windowHeight, renderSize.width,
                    renderSize.height, resolutionScale);
        if (smokeMode) runSmoke(smoke == "shaders");
        // First launch on a GPU/driver: translate every shader and compile the
        // driver programs up front (several seconds, once). Later launches load
        // both from the shader cache.
        if (!envFlagSet("DARK_SKIP_SHADER_WARMUP")) {
            const auto cache = renderer.shaderCacheState();
            if (!cache.warm)
                toast(cache.translations ? "Building shaders for this GPU driver (one time)..."
                                         : "Building shader cache (first launch, about 10 seconds)...",
                      true);
            const auto warm = renderer.warmShaders();
            char text[160];
            if (cache.warm)
                std::snprintf(text, sizeof text, "Loaded %u cached shaders (%.1f s)", warm.programs,
                              warm.translateSeconds + warm.pipelineSeconds);
            else
                std::snprintf(text, sizeof text, "Shader cache ready: %u shaders in %.1f s", warm.programs,
                              warm.translateSeconds + warm.pipelineSeconds);
            toast(text);
        }

        initializeGameLanguageSetting(loadGameLanguage(paths->settings));
        setFieldOfViewSetting(loadFieldOfView(paths->settings));
        setDrawDistanceSetting(loadDrawDistance(paths->settings));
        setMovementStyle(loadMovementStyle(paths->settings));
        setControllerSettingsPath(paths->settings);
        graphics.renderHeight = renderSize.height;
        setGraphicsSettings(graphics);
        initializeVideoSettingsMenu();
        initializeMenuPointer();
        initializeDeveloperTools();
        nativeInput().setKeyboardBindings(loadKeyboardBindings(paths->settings));
        nativeInput().setMouseSensitivity(loadMouseSensitivity(paths->settings));
        if (!setNativeVideoMode(renderSize.width / resolutionScale, renderSize.height / resolutionScale))
            throw std::runtime_error("Guest render dimensions must fit within 4096x4096.");
        std::printf("[Display] guest=%ux%u fpsLimit=%u vsync=%u\n", renderSize.width / resolutionScale,
                    renderSize.height / resolutionScale, graphics.frameRateLimit, unsigned(graphics.verticalSync));
        if (const char *replay = std::getenv("DARK_ANDROID_REPLAY"); replay && *replay) runReplay(replay);
        const char *mute = std::getenv("DARK_MUTE");
        if (!AudioRenderDriver::instance().setMuted(mute && std::strcmp(mute, "1") == 0))
            std::puts("[Audio] mute setting not applied");
        enableEnginePreview();
        setPreviewTextureBudget(renderer.textureBudget());
        setPreviewFrameBackpressure(true, true);
        initializeSceneWorkers(0);

        // Loading the image takes seconds; keep the looper serviced meanwhile so
        // lifecycle callbacks (which wait on this thread) never stall the UI.
        auto *addressSpace = new Memory; // Guest workers retain it for the process lifetime.
        memory = addressSpace;
        state.loadState = 1;
        const auto loadStart = std::chrono::steady_clock::now();
        struct LoadJob {
            Memory *addressSpace;
            fs::path game, root;
        };
        // A large stack like the guest's: Bionic threads default to 1 MiB.
        HANDLE loader = CreateThread(
            nullptr, 16 * 1024 * 1024,
            +[](void *raw) -> DWORD {
                const auto job = std::unique_ptr<LoadJob>(static_cast<LoadJob *>(raw));
                try {
                    job->addressSpace->load(job->game, job->root);
                    state.loadState = 2;
                } catch (const std::exception &error) {
                    state.loadError = error.what();
                    state.loadState = 3;
                }
                return 0;
            },
            new LoadJob{addressSpace, game, paths->root}, 0, nullptr);
        if (!loader) throw std::runtime_error("Cannot create the loader thread.");
        CloseHandle(loader);
        while (state.loadState == 1) pollEvents(50);
        if (state.loadState == 3) {
            reportError("The game could not be loaded: " + state.loadError);
            idleAfterError();
        }
        std::printf("[Paths] loaded in %.1f s\n",
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - loadStart).count());
        // Kernel setup registers the calling thread, as the macOS main thread does.
        auto *context = new PPCContext{};
        addressSpace->initThread(*context);
        initializeKernel();
        struct GuestStart {
            Memory *addressSpace;
            PPCContext *context;
        };
        auto *start = new GuestStart{addressSpace, context};
        // Bionic's default thread stack is 1 MiB; the translated engine needs
        // the same 64 MiB native stack as its Windows host.
        HANDLE guest = CreateThread(
            nullptr, 64 * 1024 * 1024,
            +[](void *raw) -> DWORD {
                const auto entry = std::unique_ptr<GuestStart>(static_cast<GuestStart *>(raw));
                currentContext = entry->context;
                const int status = runGuest(*entry->context, entry->addressSpace->base());
                std::fprintf(stderr, "[STOP] Guest execution ended: %d\n", status);
                std::fflush(nullptr);
                std::_Exit(status ? status : 4);
            },
            start, 0, nullptr);
        if (!guest) {
            delete start;
            throw std::runtime_error("Cannot create the native engine thread.");
        }
        CloseHandle(guest);
        state.guestStarted = true;

        std::vector<SimpleMesh> meshes;
        BugMarker bugMarker;
        const auto epoch = std::chrono::steady_clock::now();
        auto nextFrame = epoch, nextReport = epoch + std::chrono::seconds(5);
        uint64_t frames = 0;
        hostWatch::start();
        for (;;) {
            hostWatch::beat.fetch_add(1, std::memory_order_relaxed);
            const bool presenting = state.resumed && state.windowReady;
            // While paused the guest blocks on frame backpressure; nothing to do
            // here but wait for the activity to come back.
            pollEvents(presenting ? 0 : 250);
            rumbleTick();
            if (!presenting) continue;
            if (takeExitGameRequest()) {
                ANativeActivity_finish(app->activity);
                shutdown(0);
            }
            setMenuPointerDisplay(renderer.renderWidth(), renderer.renderHeight(),
                                  uint32_t(ANativeWindow_getWidth(app->window)),
                                  uint32_t(ANativeWindow_getHeight(app->window)));
            if (std::exchange(markBugRequested, false)) bugMarker.request(fs::path(app->activity->externalDataPath) / "bugs");
            PreviewFramePart part;
            bool frameCompleted = false;
            if (takePreviewFrame(meshes, 2, &part)) {
                bugMarker.before(renderer, meshes, part);
                renderer.render(meshes, part);
                if (part.last) {
                    renderer.copyToDisplay();
                    bugMarker.after(renderer);
                    ++frames;
                    frameCompleted = true;
                }
            }
            if (takeDisplaySettingsSaveRequest())
                reportDisplaySettingsSave(saveDisplaySettings(paths->settings, fieldOfViewSetting(), graphicsSettings(),
                                                              gameLanguageSetting()));
            if (takeMouseSensitivitySaveRequest())
                reportMouseSensitivitySave(saveMouseSensitivity(paths->settings, nativeInput().mouseSensitivity()));
            if (takeMovementStyleSaveRequest())
                reportMovementStyleSave(saveMovementStyle(paths->settings, movementStyle()));
            KeyboardMenuSaveRequest keyboard;
            if (takeKeyboardMenuSaveRequest(keyboard)) {
                const bool success = saveKeyboardBindings(paths->settings, keyboard.bindings);
                if (success) nativeInput().setKeyboardBindings(keyboard.bindings);
                reportKeyboardMenuSave(keyboard.id, success);
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= nextReport) {
                std::printf("[Host] completedFrames=%llu world=%u\n", static_cast<unsigned long long>(frames),
                            unsigned(renderer.worldPresented()));
                renderer.printPerformance();
                printPreviewCounters();
                renderer.savePipelineCache();
                std::fflush(nullptr);
                nextReport = now + std::chrono::seconds(5);
            }
            const auto fps = graphicsSettings().frameRateLimit;
            if (frameCompleted) {
                static DarkAndroidThreadPlacement placement;
                placement.frame(!darkAndroidPlacementOff.load(std::memory_order_relaxed) &&
                                !darkAndroidOldPaths.load(std::memory_order_relaxed));
                static DarkAndroidPerformanceHint performanceHint;
                performanceHint.frame(fps, !darkAndroidPerformanceHintOff.load(std::memory_order_relaxed) &&
                                               !darkAndroidOldPaths.load(std::memory_order_relaxed));
            }
            // Only a finished frame uses up its slot. Sleeping after an empty wait
            // would hold a frame that is just late for a whole extra period.
            static const bool limiterEveryPass = [] {
                const char *value = std::getenv("DARK_ANDROID_OLD_LIMITER");
                return value && std::strcmp(value, "1") == 0;
            }();
            abTick(now, frames);
            if (fps && (limiterEveryPass || darkAndroidOldPaths.load(std::memory_order_relaxed) ? !renderer.frameInProgress() : frameCompleted)) {
                nextFrame += std::chrono::nanoseconds(1000000000 / fps);
                if (nextFrame < now) nextFrame = now;
                std::this_thread::sleep_until(nextFrame);
            }
        }
    } catch (const std::exception &error) {
        setPreviewFrameBackpressure(false);
        reportError(error.what());
        idleAfterError();
    }
}
