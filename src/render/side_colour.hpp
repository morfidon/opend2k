#pragma once
// The COLOURS.BIN row a side's units and buildings are drawn in (the house-colour remap, the radar dot,
// the 3D models' house tint). The original keeps it in the side -> colour table 0x5175d8 (identity at
// startup): a campaign game (not a network game, GameType != 1) copies the .MIS houses gMisHouseId into
// it; a skirmish fills it from NetPlayersColor[side] - the player's pick on the Practice page and the
// colours the AIs drew (World::assignSkirmishColours; re/notes/rendering.md "House colour").
// The house itself still picks the art (house-specific sprites, models, sidebar).

#include "formats/bintables.hpp"
#include "formats/colour_ramp.hpp"
#include "game/lockstep.hpp"
#include "game/world.hpp"

namespace d2k::render {

inline int sideColour(const game::World& w, int side) {
    if (side < 0 || side >= int(w.sides().size())) return 0;
    // A free colour (multiplayer lobby picker): its own table row, filled by fillCustomColours at the game start.
    if (w.customColour(side) >= 0) return formats::kCustomColourRow + side;
    const int c = w.playerColor(side);  // -1 outside a skirmish (and for its sides 6, 7)
    return c >= 0 && c < 8 ? c : int(w.sides()[std::size_t(side)].house);
}

// Shade 8 is the base colour used for units and buildings on the radar.
inline formats::Rgba sideBaseColour(const game::World& w, int side, const formats::HouseColours& colours) {
    const int row = sideColour(w, side);
    return colours[row >= 0 && row < formats::kColourRows ? row : 0][8];
}

// The generated ramps of the free colours (docs/multiplayer.md "Free colours"): table row 8 + side for each human
// side of the game start that picked one. Before the first draw; every peer computes the same rows.
inline void fillCustomColours(formats::HouseColours& table, const game::MpStart& start) {
    for (int i = 0; i < int(start.players.size()); ++i) {
        const game::MpPlayer& p = start.players[std::size_t(i)];
        const int side = start.sideOf(i);
        if (!p.human || !p.customRgb || side < 0 || side >= 8) continue;
        table[std::size_t(formats::kCustomColourRow + side)] = formats::makeColourRamp(p.customRgb);
    }
}

}  // namespace d2k::render
