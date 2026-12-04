#include "platform/keybindings.hpp"

namespace d2k::platform {
namespace {
using A = KeyAction;
using S = KeyScheme;
using V = KeyView;
constexpr KeyBinding kBindings[] = {
    {A::Stop, SDL_SCANCODE_S, false, S::Both, V::Any, true, "Stop"},
    {A::Deploy, SDL_SCANCODE_D, false, S::Both, V::Any, false, "Deploy (MCV, Devastator, thumper, saboteur)"},
    {A::AttackMove, SDL_SCANCODE_A, false, S::Both, V::Any, false, "Attack-move"},
    {A::Patrol, SDL_SCANCODE_W, false, S::Both, V::Any, false, "Patrol (then click the far end)"},
    {A::Scatter, SDL_SCANCODE_X, false, S::Both, V::Any, true, "Scatter"},
    {A::Guard, SDL_SCANCODE_G, false, S::Both, V::Any, true, "Guard"},
    {A::Retreat, SDL_SCANCODE_R, false, S::Both, V::Any, true, "Retreat"},
    {A::Repair, SDL_SCANCODE_T, false, S::Both, V::Any, true, "Repair mode"},
    {A::Sell, SDL_SCANCODE_Y, false, S::Both, V::Any, true, "Sell mode"},
    {A::Upgrades, SDL_SCANCODE_U, false, S::Both, V::Any, false, "Open upgrades"},
    {A::Starport, SDL_SCANCODE_O, false, S::Both, V::Any, false, "Open Starport"},
    {A::SetPrimary, SDL_SCANCODE_P, false, S::Original, V::Any, true, "Make the selected building primary"},
    {A::SetPrimary, SDL_SCANCODE_P, true, S::Modern, V::Any, false, "Make the selected building primary"},
    {A::PauseMenu, SDL_SCANCODE_P, false, S::Modern, V::Any, false, "In-game menu"},
    {A::SelectArmy, SDL_SCANCODE_F2, false, S::Both, V::Any, false, "Select combat units"},
    {A::LastAlarm, SDL_SCANCODE_J, false, S::Both, V::Any, false, "Centre on last radar alarm"},
    {A::CentreBase, SDL_SCANCODE_H, false, S::Both, V::Any, true, "Centre on the base"},
    {A::NextUnit, SDL_SCANCODE_N, false, S::Both, V::Any, true, "Select the next unit"},
    {A::NextFactory, SDL_SCANCODE_B, false, S::Both, V::Any, false, "Select the next factory"},
    {A::PrevFactory, SDL_SCANCODE_B, true, S::Both, V::Any, false, "Select the previous factory"},
    {A::SelectAllOnScreen, SDL_SCANCODE_E, false, S::Original, V::Any, true, "Select all units on screen"},
    {A::SelectAllOnScreen, SDL_SCANCODE_E, false, S::Modern, V::Only2D, true, "Select all units on screen"},
    {A::CentreSelection, SDL_SCANCODE_HOME, false, S::Original, V::Any, true, "Centre on the selection"},
    {A::CentreSelection, SDL_SCANCODE_HOME, false, S::Modern, V::Only2D, true, "Centre on the selection"},
    // 3D camera
    {A::TurnLeft, SDL_SCANCODE_Q, false, S::Modern, V::Only3D, false, "Turn the camera left"},
    {A::TurnRight, SDL_SCANCODE_E, false, S::Modern, V::Only3D, false, "Turn the camera right"},
    {A::TurnLeft, SDL_SCANCODE_COMMA, false, S::Both, V::Only3D, false, "Turn the camera left"},
    {A::TurnRight, SDL_SCANCODE_PERIOD, false, S::Both, V::Only3D, false, "Turn the camera right"},
    {A::TiltUp, SDL_SCANCODE_PAGEUP, false, S::Both, V::Only3D, false, "Tilt the camera up"},
    {A::TiltDown, SDL_SCANCODE_PAGEDOWN, false, S::Both, V::Only3D, false, "Tilt the camera down"},
    {A::ResetCamera, SDL_SCANCODE_HOME, false, S::Modern, V::Only3D, false, "Reset the camera (north up, default tilt)"},
    {A::ResetCamera, SDL_SCANCODE_END, false, S::Both, V::Only3D, false, "Reset the camera (north up, default tilt)"},
};

SDL_Scancode boundKey(const KeyBinding& b, KeyContext c) {
    if (b.action == A::SelectArmy) return c.armyKey;
    return b.action == A::LastAlarm ? c.alarmKey : b.scancode;
}

bool active(const KeyBinding& b, KeyContext c) {
    if (b.scheme == S::Original && c.modern) return false;
    if (b.scheme == S::Modern && !c.modern) return false;
    if (b.view == V::Only2D && c.view3d) return false;
    if (b.view == V::Only3D && !c.view3d) return false;
    return true;
}
}  // namespace

std::span<const KeyBinding> keyBindings() { return kBindings; }

KeyAction resolveKey(SDL_Scancode sc, SDL_Keymod mod, KeyContext ctx) {
    if (mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_ALT)) return A::None;
    const bool shift = (mod & SDL_KMOD_SHIFT) != 0;
    KeyAction loose = A::None;
    for (const KeyBinding& b : kBindings) {
        if (boundKey(b, ctx) != sc || !active(b, ctx)) continue;
        if (b.shift == shift) return b.action;
        if (!b.shift && loose == A::None) loose = b.action;  // Shift held, no Shift-specific binding: still the plain key
    }
    // (a Shift-specific binding of this key, e.g. Shift+P, must not be shadowed by the plain one when Shift is held)
    return loose;
}

bool actionHeld(KeyAction action, const bool* keys, int keyCount, KeyContext ctx) {
    if (!keys) return false;
    for (const KeyBinding& b : kBindings)
        if (b.action == action && active(b, ctx) && int(boundKey(b, ctx)) < keyCount && keys[boundKey(b, ctx)]) return true;
    return false;
}

std::string shortcutLabel(KeyAction action, KeyContext ctx) {
    for (const KeyBinding& b : kBindings)
        if (b.action == action && active(b, ctx))
            return std::string(b.shift ? "Shift+" : "") + SDL_GetScancodeName(boundKey(b, ctx));
    return {};
}

SDL_Scancode actionScancode(KeyAction action, KeyContext ctx) {
    for (const KeyBinding& b : kBindings)
        if (b.action == action && active(b, ctx)) return boundKey(b, ctx);
    return SDL_SCANCODE_UNKNOWN;
}

}  // namespace d2k::platform
