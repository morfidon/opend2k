// The battlefield key bindings in ONE table (not the front end's menus), so the planned Controls menu (ROADMAP 0.0.5,
// key rebinding) only has to edit / load this table. Keys are PHYSICAL keys (SDL scancodes: the same position on any
// keyboard layout, a Russian layout has no "t" keycode). The original's keys (Dune 2000 1998; the community patch's
// hotkeys-func.c lists the same stock defaults) are tagged `original`.
//
// Conflicts with this port's own keys are resolved by the mouse scheme and the view:
//   Original controls: the original's keys win (E select all, P make primary, Home centre on the selection); the 3D
//     camera turns with , and . (and the reset moves to End).
//   Modern controls: the port's keys stay (3D: Q / E turn, Home resets the camera, P opens the menu); the original's keys
//     that do not clash are added (in 2D, where nothing turns, E and Home are the original's too); P (primary) is Shift+P.
// Always available: , . End as camera keys in 3D (also with Modern controls).
#pragma once
#include <SDL3/SDL.h>
#include <span>
#include <string>

namespace d2k::platform {

enum class KeyAction {
    None,
    Stop,               // S   original: GenerateStopOrder
    Deploy,             // D   not original (the original deploys by a second click on the unit)
    AttackMove,         // A   not original (the original's A = alliance request, network games only)
    Patrol,             // W   not original: arm a patrol (then click the far end)
    Scatter,            // X   original: GenerateUnitScatterOrder
    Guard,              // G   original: guard order + GUARDING
    Retreat,            // R   original: retreat order + RETREAT
    Repair,             // T   original: repair mode (as the REPAIR button)
    Sell,               // Y   original: sell mode (as the SELL button)
    Upgrades,
    Starport,
    SetPrimary,         // P   original: GenerateBuildingSetPrimaryOrder (selected buildings)
    SelectArmy,
    LastAlarm,
    CentreBase,         // H   original: centre on the base (primary construction yard)
    NextUnit,           // N   original: SelectNextUnit + centre on it
    NextFactory,        // B   not original: select the next factory (construction yard, barracks, factories, starport)
    PrevFactory,        // Shift+B not original: the same backwards
    SelectAllOnScreen,  // E   original: SelectAllUnitsInArea (the visible map)
    CentreSelection,    // Home original: centre on the selected units / buildings
    PauseMenu,          // P   not original (Modern controls): the in-game menu (Esc everywhere)
    TurnLeft,           // 3D camera
    TurnRight,
    TiltUp,
    TiltDown,
    ResetCamera,
};

enum class KeyScheme { Both, Original, Modern };  // which mouse scheme the binding is active under
enum class KeyView { Any, Only2D, Only3D };

struct KeyBinding {
    KeyAction action;
    SDL_Scancode scancode;
    bool shift;  // needs Shift (bindings without it ignore Shift unless another binding has it)
    KeyScheme scheme;
    KeyView view;
    bool original;  // the 1998 game's own key
    const char* label;  // docs / the future Controls menu
};

struct KeyContext {
    bool modern = false;  // !Session::originalControls()
    bool view3d = false;
    SDL_Scancode alarmKey = SDL_SCANCODE_J;
    SDL_Scancode armyKey = SDL_SCANCODE_F2;
};

std::span<const KeyBinding> keyBindings();

// The action a key press triggers, or None. Ctrl / Cmd / Alt held = None (those are other shortcuts).
KeyAction resolveKey(SDL_Scancode sc, SDL_Keymod mod, KeyContext ctx);
// A held-key action (camera turn / tilt): true when any binding of `action` valid in `ctx` is down in `keys`.
bool actionHeld(KeyAction action, const bool* keys, int keyCount, KeyContext ctx);
std::string shortcutLabel(KeyAction action, KeyContext ctx);
// The first scancode of an action valid in `ctx` (SDL_SCANCODE_UNKNOWN: none).
SDL_Scancode actionScancode(KeyAction action, KeyContext ctx);

}  // namespace d2k::platform
