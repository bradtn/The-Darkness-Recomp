#include "controller_layout.h"
#include "native_menu_text.h"
#include "renderer/engine/prompt_bindings.h"
#include <algorithm>
#include <charconv>
#include <cwchar>
#include <cstdio>
#include <map>
#include <mutex>
#include <optional>

namespace DarkRecomp::Native {
namespace {
constexpr std::array<WORD, kPadButtonCount> kButtonBits{
    XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_Y,
    XINPUT_GAMEPAD_LEFT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER, 0, 0,
    XINPUT_GAMEPAD_LEFT_THUMB, XINPUT_GAMEPAD_RIGHT_THUMB, XINPUT_GAMEPAD_BACK, XINPUT_GAMEPAD_START};
constexpr size_t kLT = size_t(PadButton::LT), kRT = size_t(PadButton::RT);
constexpr ULONGLONG kCaptureTimeout = 6000;

uint8_t analog(const XINPUT_GAMEPAD& pad, size_t button) {
    if (button == kLT) return pad.bLeftTrigger;
    if (button == kRT) return pad.bRightTrigger;
    return (pad.wButtons & kButtonBits[button]) ? 255 : 0;
}
bool pressed(const XINPUT_GAMEPAD& pad, size_t button) {
    return analog(pad, button) > XINPUT_GAMEPAD_TRIGGER_THRESHOLD;
}

struct Identity { uint32_t vendor = 0, product = 0; std::string name; };
std::wstring layoutKey(const Identity& id) {
    wchar_t key[48];
    std::swprintf(key, 48, L"Layout_%04x_%04x", id.vendor & 0xffff, id.product & 0xffff);
    return key;
}
const char* labelsName(PadLabels labels) {
    switch (labels) {
    case PadLabels::Xbox: return "xbox";
    case PadLabels::Nintendo: return "nintendo";
    case PadLabels::PlayStation: return "playstation";
    default: return "auto";
    }
}
std::string encode(const ControllerLayout& layout) {
    std::string text = std::string("labels=") + labelsName(layout.labels) + ";map=";
    for (auto source : layout.source) text += "0123456789ab"[source % kPadButtonCount];
    return text;
}
std::optional<ControllerLayout> decode(std::string_view text) {
    ControllerLayout layout;
    const auto labels = text.find("labels="), map = text.find("map=");
    if (labels == std::string_view::npos || map == std::string_view::npos) return {};
    const auto value = text.substr(labels + 7, text.find(';', labels) - labels - 7);
    if (value == "xbox") layout.labels = PadLabels::Xbox;
    else if (value == "nintendo") layout.labels = PadLabels::Nintendo;
    else if (value == "playstation") layout.labels = PadLabels::PlayStation;
    else layout.labels = PadLabels::Auto;
    const auto digits = text.substr(map + 4);
    if (digits.size() < kPadButtonCount) return {};
    std::array<bool, kPadButtonCount> used{};
    for (size_t g = 0; g < kPadButtonCount; ++g) {
        const char c = digits[g];
        const int source = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'b' ? c - 'a' + 10 : -1;
        if (source < 0 || used[size_t(source)]) return {};
        used[size_t(source)] = true;
        layout.source[g] = uint8_t(source);
    }
    return layout;
}

struct State {
    std::mutex mutex;
    std::filesystem::path settings;
    Identity identity;
    std::map<std::wstring, ControllerLayout> saved; // loaded on demand per pad
    ControllerLayout active;
    // Menu
    bool menuActive = false, closeRequested = false, awaitRelease = false;
    ControllerLayout staged;
    size_t capture = kPadButtonCount; // title button awaiting a physical press
    ULONGLONG captureStarted = 0;
    enum class Status { Ready, Release, Capture, Updated, Defaults, Saved, Failed, TimedOut } status = Status::Ready;
} state;

PadLabels resolve(PadLabels labels, const Identity& id) {
    if (labels != PadLabels::Auto) return labels;
    if (id.vendor == 0x057e) return PadLabels::Nintendo;    // Nintendo
    if (id.vendor == 0x054c) return PadLabels::PlayStation; // Sony
    // Handhelds with Nintendo-style printed labels (B bottom, A right).
    std::string name;
    for (char c : id.name) name += char(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
    for (const char* family : {"AYN", "ODIN", "THOR", "RETROID", "AYANEO POCKET"})
        if (name.find(family) != std::string::npos) return PadLabels::Nintendo;
    return PadLabels::Xbox;
}

// Prompt glyph specs for the renderer, indexed like Prompts::Button
// (A B X Y LB RB LT RT LS RS Start Back ...). Empty keeps the original art.
void publishGlyphsLocked() {
    const auto& layout = state.menuActive ? state.staged : state.active;
    const auto labels = resolve(layout.labels, state.identity);
    Prompts::PadGlyphs glyphs;
    if (labels != PadLabels::Xbox || !layout.identityMapping()) {
        constexpr std::array<PadButton, 12> promptOrder{
            PadButton::A, PadButton::B, PadButton::X, PadButton::Y, PadButton::LB, PadButton::RB,
            PadButton::LT, PadButton::RT, PadButton::LS, PadButton::RS, PadButton::Start, PadButton::Back};
        for (size_t i = 0; i < promptOrder.size(); ++i) {
            const auto physical = PadButton(layout.source[size_t(promptOrder[i])]);
            const auto p = size_t(physical);
            if (p <= size_t(PadButton::Y)) {
                // Face buttons: a code-drawn round button in the pad's style.
                static constexpr const char* xbox[] = {"A", "B", "X", "Y"};
                static constexpr const char* nintendo[] = {"B", "A", "Y", "X"};
                if (labels == PadLabels::PlayStation) glyphs[i] = "ps:" + std::to_string(p);
                else if (labels == PadLabels::Nintendo) glyphs[i] = std::string("nin:") + nintendo[p];
                else glyphs[i] = std::string("xbox:") + xbox[p];
            } else {
                glyphs[i] = "key:" + padButtonLabel(physical, labels);
            }
        }
    }
    Prompts::setPadGlyphs(glyphs);
}

ControllerLayout loadLayoutLocked(const Identity& id) {
    const auto key = layoutKey(id);
    if (auto it = state.saved.find(key); it != state.saved.end()) return it->second;
    ControllerLayout layout;
    if (!state.settings.empty()) {
        wchar_t text[96]{};
        try {
            GetPrivateProfileStringW(L"Controller", key.c_str(), L"", text, 96, state.settings.wstring().c_str());
        } catch (...) { text[0] = 0; }
        std::string narrow;
        for (const wchar_t* c = text; *c; ++c) narrow += char(*c & 0x7f);
        if (auto decoded = decode(narrow)) layout = *decoded;
    }
    state.saved[key] = layout;
    return layout;
}
bool saveLayoutLocked(const ControllerLayout& layout) {
    if (state.settings.empty()) return false;
    const auto key = layoutKey(state.identity);
    const auto text = encode(layout);
    const std::wstring wide(text.begin(), text.end());
    try {
        if (!WritePrivateProfileStringW(L"Controller", key.c_str(), wide.c_str(), state.settings.wstring().c_str()))
            return false;
        WritePrivateProfileStringW(nullptr, nullptr, nullptr, state.settings.wstring().c_str());
    } catch (...) { return false; }
    state.saved[key] = layout;
    return true;
}

std::optional<size_t> bindIndex(std::string_view action) {
    constexpr std::string_view prefix = "darkrecomp.pad.bind.";
    if (!action.starts_with(prefix)) return {};
    action.remove_prefix(prefix.size());
    unsigned index = 0;
    const auto result = std::from_chars(action.data(), action.data() + action.size(), index);
    if (result.ec != std::errc{} || result.ptr != action.data() + action.size() || index >= kPadButtonCount) return {};
    return index;
}
std::string centered(std::string text, size_t width) {
    if (text.size() > width) text.resize(width);
    const auto padding = width - text.size();
    return std::string(padding / 2, ' ') + text + std::string(padding - padding / 2, ' ');
}
std::string upper(std::string text) {
    for (char& c : text) if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
    return text;
}
}

bool ControllerLayout::identityMapping() const noexcept {
    for (size_t g = 0; g < kPadButtonCount; ++g) if (source[g] != g) return false;
    return true;
}

void setActiveController(uint32_t vendor, uint32_t product, std::string_view name) {
    std::lock_guard lock(state.mutex);
    if (state.identity.vendor == vendor && state.identity.product == product && state.identity.name == name) return;
    state.identity = {vendor, product, std::string(name)};
    state.active = loadLayoutLocked(state.identity);
    std::fprintf(stderr, "[Controller] %04x:%04x '%.*s' layout %s\n", vendor & 0xffff, product & 0xffff,
                 int(name.size()), name.data(), encode(state.active).c_str());
    if (state.menuActive) state.staged = state.active;
    publishGlyphsLocked();
}
void setControllerSettingsPath(const std::filesystem::path& path) {
    std::lock_guard lock(state.mutex);
    state.settings = path;
    state.saved.clear();
    state.active = loadLayoutLocked(state.identity);
    publishGlyphsLocked();
}
ControllerLayout activeControllerLayout() {
    std::lock_guard lock(state.mutex);
    return state.active;
}
PadLabels resolvedPadLabels() {
    std::lock_guard lock(state.mutex);
    return resolve(state.active.labels, state.identity);
}
std::string padButtonLabel(PadButton physical, PadLabels labels) {
    static constexpr const char* xbox[] = {"A", "B", "X", "Y", "LB", "RB", "LT", "RT", "LS", "RS", "BACK", "START"};
    static constexpr const char* nintendo[] = {"B", "A", "Y", "X", "L", "R", "ZL", "ZR", "LS", "RS", "MINUS", "PLUS"};
    static constexpr const char* sony[] = {"CROSS", "CIRCLE", "SQUARE", "TRI", "L1", "R1", "L2", "R2", "L3", "R3",
                                          "CREATE", "OPTIONS"};
    const auto i = size_t(physical) % kPadButtonCount;
    return labels == PadLabels::Nintendo ? nintendo[i] : labels == PadLabels::PlayStation ? sony[i] : xbox[i];
}

XINPUT_GAMEPAD applyControllerLayout(const XINPUT_GAMEPAD& physical) {
    ControllerLayout layout;
    {
        std::lock_guard lock(state.mutex);
        layout = state.active;
    }
    if (layout.identityMapping()) return physical;
    XINPUT_GAMEPAD out = physical;
    WORD mask = 0;
    for (auto bit : kButtonBits) mask |= bit;
    out.wButtons = WORD(physical.wButtons & ~mask);
    out.bLeftTrigger = out.bRightTrigger = 0;
    for (size_t g = 0; g < kPadButtonCount; ++g) {
        const size_t p = layout.source[g];
        if (g == kLT) out.bLeftTrigger = std::max(out.bLeftTrigger, analog(physical, p));
        else if (g == kRT) out.bRightTrigger = std::max(out.bRightTrigger, analog(physical, p));
        else if (pressed(physical, p)) out.wButtons |= kButtonBits[g];
    }
    return out;
}

void beginControllerMenu() {
    std::lock_guard lock(state.mutex);
    if (state.menuActive) return;
    state.menuActive = true;
    state.staged = state.active;
    state.capture = kPadButtonCount;
    state.awaitRelease = state.closeRequested = false;
    state.status = State::Status::Ready;
    publishGlyphsLocked();
}
void endControllerMenu() {
    std::lock_guard lock(state.mutex);
    if (!state.menuActive) return;
    state.menuActive = false;
    state.capture = kPadButtonCount;
    state.awaitRelease = state.closeRequested = false;
    publishGlyphsLocked(); // Unsaved staged changes are discarded.
}
bool controllerMenuActive() {
    std::lock_guard lock(state.mutex);
    return state.menuActive;
}
bool controllerMenuAction(std::string_view action) {
    const auto bind = bindIndex(action);
    const bool defaults = action == "darkrecomp.pad.defaults", save = action == "darkrecomp.pad.save",
               cancel = action == "darkrecomp.pad.cancel", labels = action == "darkrecomp.pad.labels";
    if (!bind && !defaults && !save && !cancel && !labels) return false;
    std::lock_guard lock(state.mutex);
    if (!state.menuActive) return true;
    if (bind) {
        // The confirm press that chose this row is still held: wait for release.
        state.capture = *bind;
        state.awaitRelease = true;
        state.captureStarted = GetTickCount64();
        state.status = State::Status::Release;
    } else if (defaults) {
        state.staged = ControllerLayout{};
        state.capture = kPadButtonCount;
        state.status = State::Status::Defaults;
    } else if (labels) {
        state.staged.labels = PadLabels((int(state.staged.labels) + 1) % 4);
    } else if (cancel) {
        state.capture = kPadButtonCount;
        state.closeRequested = true;
    } else if (save) {
        state.capture = kPadButtonCount;
        if (saveLayoutLocked(state.staged)) {
            state.active = state.staged;
            state.status = State::Status::Saved;
            state.closeRequested = true;
        } else {
            state.status = State::Status::Failed;
        }
    }
    publishGlyphsLocked();
    return true;
}
bool changeControllerSetting(std::string_view action, int direction) {
    if (action != "darkrecomp.pad.labels" || (direction != 1 && direction != -1)) return false;
    std::lock_guard lock(state.mutex);
    if (!state.menuActive) return true;
    state.staged.labels = PadLabels((int(state.staged.labels) + direction + 4) % 4);
    publishGlyphsLocked();
    return true;
}
std::string controllerMenuLabel(std::string_view action) {
    std::lock_guard lock(state.mutex);
    const auto& layout = state.menuActive ? state.staged : state.active;
    const auto labels = resolve(layout.labels, state.identity);
    if (const auto bind = bindIndex(action)) {
        std::string text;
        if (state.capture == *bind) text = state.awaitRelease ? "RELEASE" : "PRESS";
        else text = padButtonLabel(PadButton(layout.source[*bind]), labels);
        return "sc, [" + centered(std::string(nativeMenuText(upper(text))), 8) + "]";
    }
    if (action == "darkrecomp.pad.labels") {
        std::string name = layout.labels == PadLabels::Auto
            ? std::string("AUTO ") + (labels == PadLabels::Nintendo ? "(NIN)" : labels == PadLabels::PlayStation ? "(PS)" : "(XBOX)")
            : layout.labels == PadLabels::Nintendo ? "NINTENDO" : layout.labels == PadLabels::PlayStation ? "PLAYSTATION" : "XBOX";
        return "sc, < " + centered(std::string(nativeMenuText(name)), 12) + " >";
    }
    if (action == "darkrecomp.pad.save")
        return "sc, " + std::string(nativeMenuText(state.status == State::Status::Failed ? "FAIL" : "SAVE"));
    if (action != "darkrecomp.pad.status") return {};
    const char* text = "CONFIRM A ROW, THEN PRESS YOUR BUTTON.";
    switch (state.status) {
    case State::Status::Ready: break;
    case State::Status::Release: text = "RELEASE ALL BUTTONS..."; break;
    case State::Status::Capture: text = "PRESS THE BUTTON FOR THIS ACTION."; break;
    case State::Status::Updated: text = "BUTTON UPDATED. SAVE TO APPLY."; break;
    case State::Status::Defaults: text = "DEFAULTS STAGED. SAVE TO APPLY."; break;
    case State::Status::Saved: text = "CONTROLLER LAYOUT SAVED."; break;
    case State::Status::Failed: text = "SAVE FAILED. TRY AGAIN OR CANCEL."; break;
    case State::Status::TimedOut: text = "NO BUTTON PRESSED. NOTHING CHANGED."; break;
    }
    return "sc, " + centered(std::string(nativeMenuText(text)), 40);
}
bool takeControllerMenuCloseRequest() {
    std::lock_guard lock(state.mutex);
    if (!state.menuActive || !state.closeRequested) return false;
    state.closeRequested = false;
    return true;
}
bool controllerMenuCapture(const XINPUT_GAMEPAD& physical) {
    std::lock_guard lock(state.mutex);
    if (!state.menuActive || state.capture >= kPadButtonCount) {
        // After an assignment, keep the pad from the title until it is released,
        // so the captured press does not also activate a menu row.
        if (state.awaitRelease) {
            bool any = false;
            for (size_t p = 0; p < kPadButtonCount; ++p) any = any || pressed(physical, p);
            if (!any) state.awaitRelease = false;
            return true;
        }
        return false;
    }
    bool any = false;
    std::optional<size_t> first;
    for (size_t p = 0; p < kPadButtonCount; ++p)
        if (pressed(physical, p)) { any = true; if (!first) first = p; }
    if (state.awaitRelease) {
        if (!any) { state.awaitRelease = false; state.status = State::Status::Capture; state.captureStarted = GetTickCount64(); }
        return true;
    }
    if (!first) {
        if (GetTickCount64() - state.captureStarted > kCaptureTimeout) {
            state.capture = kPadButtonCount;
            state.status = State::Status::TimedOut;
        }
        return true;
    }
    // Swap, so every physical button keeps exactly one title button.
    auto& source = state.staged.source;
    const auto previous = source[state.capture];
    for (auto& s : source) if (s == *first) { s = previous; break; }
    source[state.capture] = uint8_t(*first);
    state.capture = kPadButtonCount;
    state.awaitRelease = true; // release-gate via the branch above
    state.status = State::Status::Updated;
    publishGlyphsLocked();
    return true;
}
}
