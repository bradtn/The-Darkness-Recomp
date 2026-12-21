#pragma once
#include <windows.h>
#include <Xinput.h>
#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

// Controller button layout: which physical button drives each of the title's
// Xbox 360 buttons, and which labels are printed on the pad. Physical buttons
// are positional, as the platform reports them (A = bottom face button). The
// title's prompts are redrawn with the label of the button that now drives
// each action, so a Nintendo-style pad shows B where the original showed A.
namespace DarkRecomp::Native {
enum class PadLabels : uint8_t { Auto, Xbox, Nintendo, PlayStation };
enum class PadButton : uint8_t { A, B, X, Y, LB, RB, LT, RT, LS, RS, Back, Start };
inline constexpr size_t kPadButtonCount = 12;

struct ControllerLayout {
    PadLabels labels = PadLabels::Auto;
    // source[g]: the physical button that drives title button g.
    std::array<uint8_t, kPadButtonCount> source{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    bool identityMapping() const noexcept;
    bool operator==(const ControllerLayout&) const = default;
};

// Platform identity of the pad currently in use (vendor/product ids, name).
// Selects that pad's saved layout; unknown pads use the default layout.
void setActiveController(uint32_t vendor, uint32_t product, std::string_view name);
// Where layouts are saved ([Controller] section of the settings INI).
void setControllerSettingsPath(const std::filesystem::path& path);
ControllerLayout activeControllerLayout();
PadLabels resolvedPadLabels(); // Auto resolved by vendor: Nintendo, Sony, else Xbox.
std::string padButtonLabel(PadButton physical, PadLabels labels);

// Applied to the physical pad before the title sees it. Sticks and D-pad pass through.
XINPUT_GAMEPAD applyControllerLayout(const XINPUT_GAMEPAD& physical);

// In-game "Controller buttons" page (generated darkrecomp_controller menu).
inline constexpr std::string_view kControllerMenuName = "darkrecomp_controller";
void beginControllerMenu();
void endControllerMenu();
bool controllerMenuActive();
bool controllerMenuAction(std::string_view action);           // confirm on a page button
bool changeControllerSetting(std::string_view action, int direction); // left/right on a value
std::string controllerMenuLabel(std::string_view action);    // empty when not ours
bool takeControllerMenuCloseRequest();
// Fed every physical poll. True while a "press a button" capture owns the pad:
// the title then sees a neutral pad.
bool controllerMenuCapture(const XINPUT_GAMEPAD& physical);
}
