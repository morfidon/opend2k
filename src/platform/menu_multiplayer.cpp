// Multiplayer pages of the Enhanced front end (docs/multiplayer.md "Phase C"): the Multiplayer page
// (host a game: name, mode, port, map / mission with its preview; join a game: the LAN games found by
// discovery, or an address) and the lobby (players, computer players, the host's rules shown to
// everyone, chat, ready / start). The connection is a NetConnect (platform/net_game.hpp); when its
// game starts the App takes it (MenuResult::NetStart, Menu::takeNet).

#include "platform/menu.hpp"

#include "formats/content_manifest.hpp"
#include "formats/io.hpp"
#include "formats/mission_ini.hpp"
#include "formats/map.hpp"
#include "formats/mis.hpp"
#include "net/discovery.hpp"
#include "net/protocol.hpp"
#include "platform/campaign_screens.hpp"
#include "platform/data_dir.hpp"
#include "platform/movies.hpp"
#include "platform/mp_start.hpp"
#include "platform/net_game.hpp"
#include "platform/settings.hpp"
#include "platform/ui.hpp"
#include "render/ui_text.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <map>
#include <set>
#include <thread>

namespace d2k::platform {

namespace {

using render::tr;
using render::trf;

const std::vector<int> kMpCredits = {1000, 2500, 5000, 7500, 10000, 15000, 20000};
const std::vector<int> kMpUnits = {0, 3, 5, 10};
const std::vector<int> kMpSpeeds = {40, 60, 80, 100};
const std::vector<int> kMpPauses = {0, 1, 3, 5, game::kUnlimitedPauses};
const std::vector<int> kMpPauseMax = {0, 30, 60};
constexpr int kMpColours[6] = {0, 1, 2, 3, 5, 6};  // COLOURS.BIN rows offered (as the Skirmish page)

Colour colourSwatch(int c) {
    static const Colour k[8] = {{56, 96, 214, 255}, {206, 44, 40, 255},  {48, 160, 64, 255}, {150, 70, 182, 255},
                                {150, 150, 150, 255}, {140, 96, 52, 255}, {226, 184, 46, 255}, {230, 230, 230, 255}};
    return k[c & 7];
}
// The swatch of a lobby row: its free colour, else the preset's.
Colour rowSwatch(const net::LobbyPlayer& p) {
    if (!p.customRgb) return colourSwatch(p.color);
    return Colour{std::uint8_t(p.customRgb >> 16 & 255), std::uint8_t(p.customRgb >> 8 & 255), std::uint8_t(p.customRgb & 255), 255};
}
// The co-op partner's house names (the Emperor and the Mercenaries are free-choice houses of the own base).
const char* coopHouseName(int house) {
    switch (house) {
        case 3: return "Emperor";
        case 6: return "Mercenaries";
        default: return kHouseNames[std::clamp(house, 0, 2)];
    }
}

const char* colourName(int c) {
    static const char* const k[8] = {"Blue", "Red", "Green", "Purple", "Grey", "Brown", "Gold", "White"};
    return k[c & 7];
}
const char* modeName(net::LobbyMode m) {
    switch (m) {
    case net::LobbyMode::Versus: return "Versus";
    case net::LobbyMode::CoopSkirmish: return "Co-op skirmish";
    case net::LobbyMode::CoopCampaign: return "Co-op mission";
    }
    return "";
}

std::map<std::string, CoopMissionInfo>& missionCache() {
    static std::map<std::string, CoopMissionInfo> c;
    return c;
}

// The co-op modes (game/coop.hpp) as shown: the label, and why a mode is not offered (translated).
std::string coopModeLabel(const net::LobbySettings& set, game::CoopMode m) {
    switch (m) {
    case game::CoopMode::Shared: return tr("Shared base");
    case game::CoopMode::Ally: return set.allySide >= 0 ? trf("Play the ally (%s)", tr(houseName(set.allyHouse))) : std::string(tr("Play the ally"));
    case game::CoopMode::OwnBase: return tr("Own base");
    }
    return {};
}
std::string coopReasonTr(const net::LobbySettings& set, game::CoopMode m) {
    switch (static_cast<game::CoopReason>(set.coopReason[static_cast<std::size_t>(m)])) {
    case game::CoopReason::None: return {};
    case game::CoopReason::NoAlly: return tr("No allied side in this mission");
    case game::CoopReason::HarvestGoal: return tr("This mission's goal is to harvest spice; a second base would make it trivial");
    case game::CoopReason::NoBase: return tr("The player starts without a base");
    case game::CoopReason::NoFreeSide: return tr("All eight sides are used by this mission");
    case game::CoopReason::NoSpace:
        return trf("Not enough free buildable space on this map for a second base (largest safe area %d cells, needs %d)", set.coopReasonArg,
                   game::coop_rules::kMinCells);
    case game::CoopReason::TooFar:
        return trf("The only free buildable space is too far from the player's base (%d cells away, at most %d)", set.coopReasonArg,
                   game::coop_rules::kOwnBaseMaxDist);
    case game::CoopReason::Disabled: return tr("Not offered for this mission");
    case game::CoopReason::Unsafe: return tr("The free buildable space within reach is too close to the enemy");
    }
    return {};
}

int indexOf(const std::vector<int>& v, int value, int fallback) {
    for (std::size_t i = 0; i < v.size(); ++i)
        if (v[i] == value) return static_cast<int>(i);
    return fallback;
}

// The lobby rules a game was played with (docs/multiplayer.md "Lobby rules"), as label / value rows (translated).
std::vector<std::pair<std::string, std::string>> mpRulesRows(const game::MpStart& m) {
    namespace r = game::mp_rules;
    std::vector<std::pair<std::string, std::string>> out;
    auto onOff = [&](const char* label, std::uint32_t bit, const char* off, const char* on) {
        out.emplace_back(tr(label), tr((m.rules & bit) ? on : off));
    };
    const bool coop = !m.campaign() && m.humanSideCount() < m.humanCount();
    out.emplace_back(tr("Mode"), tr(m.campaign() ? "Co-op mission" : coop ? "Co-op skirmish" : "Versus"));
    out.emplace_back(tr(m.campaign() ? "Mission" : "Map"), m.campaign() ? m.mission : m.map);
    if (m.campaign()) {
        out.emplace_back(tr("Difficulty"), tr(m.difficulty == 0 ? "Easy" : m.difficulty == 2 ? "Hard" : "Normal"));
    } else {
        out.emplace_back(tr("Starting credits"), std::to_string(m.startingCredits));
        out.emplace_back(tr("Tech level"), std::to_string(m.techLevel));
        out.emplace_back(tr("Starting units"), m.unitCount == 0 ? std::string(tr("MCV only")) : trf("MCV + %d", m.unitCount));
        out.emplace_back(tr("Worms"), tr(m.worms == 0 ? "Off" : m.worms == 1 ? "Low" : m.worms == 2 ? "Medium" : "High"));
        out.emplace_back(tr("Crates"), tr(m.crates ? "On" : "Off"));
        out.emplace_back(tr("AI difficulty"), tr(m.difficulty == 0 ? "Easy" : m.difficulty == 2 ? "Hard" : "Normal"));
    }
    const int speed = indexOf(kMpSpeeds, m.gameSpeed, -1);
    static const char* const kSpeedNames[] = {"Slow", "Normal", "Fast", "Fastest"};
    out.emplace_back(tr("Game speed"), speed >= 0 ? std::string(tr(kSpeedNames[speed])) : std::to_string(m.gameSpeed));
    onOff("Unit movement", r::kModernMovement, "Original", "Modern");
    onOff("Rally points", r::kRallyPoints, "Off", "On");
    onOff("Dynamic fog of war", r::kDynamicFog, "Off", "On");
    onOff("Extended queue", r::kExtendedQueue, "Off", "On");
    onOff("Attack-move", r::kAttackMove, "Off", "On");
    onOff("Patrol", r::kPatrol, "Off", "On");
    onOff("Veterancy", r::kVeterancy, "Off", "On");
    onOff("Build plans", r::kBuildPlans, "Off", "On");
    onOff("Unit limit", r::kUnlimitedUnits, "Original", "Unlimited");
    onOff("Tactical pause", r::kTacticalPause, "Off", "On");
    out.emplace_back(tr("Pauses per player"), m.unlimitedPauses() ? std::string(tr("Unlimited")) : std::to_string(m.pausesPerPlayer));
    if (m.tacticalPause()) {
        out.emplace_back(tr("Who may pause"), tr(m.pauseWho == game::PauseWho::Consent ? "With consent" : "Anyone"));
        out.emplace_back(tr("Longest pause"), m.pauseMaxSec > 0 ? trf("%d s", m.pauseMaxSec) : std::string(tr("No limit")));
        out.emplace_back(tr("Orders while paused"), tr(m.pauseOrders ? "Allowed" : "Not allowed"));
    }
    {
        static const char* const kStart[] = {"Off", "Day", "Dusk", "Night", "Dawn"};
        out.emplace_back(tr("Sync day/night"), tr(kStart[std::min<int>(m.dayNight, game::kDayNightDawn)]));
    }
    out.emplace_back(tr("A leaver's side"), tr(m.leaverAi ? "Computer" : "Stays idle"));
    out.emplace_back(tr("Input delay"), m.adaptiveDelay ? std::string(tr("Adaptive")) : trf("%u ticks", m.inputDelay));
    if (m.startTick > 0) out.emplace_back(tr("Resumed from a save"), trf("tick %u", m.startTick));
    return out;
}

}  // namespace

Menu::~Menu() = default;

// After a network game: the outcome, every player's numbers and the lobby rules the game was played with.
MenuResult Menu::pageMpResult() {
    MenuResult res;
    backdrop(multi_, 0.25f);
    const MpResultInfo& R = mpResult_;
    if (!R.start.mp) {
        open(MenuPage::Multiplayer);
        return res;
    }
    const game::MpStart& m = *R.start.mp;
    title(!R.ended ? tr("You left the game") : R.won ? tr("Victory") : tr("Defeat"), 30, 18);
    const float s = ui_.textScale;
    // The players (one row per player; co-op partners share their side's numbers).
    const SDL_FRect pp = st_.r(20, 52, 390, 300);
    ui_.panel(pp);
    const float cols[] = {28, 150, 200, 250, 300, 350};
    {
        const char* heads[] = {"Player", "Killed", "Lost", "Destroyed", "Lost", "Spice"};
        for (int i = 0; i < 6; ++i) {
            const SDL_FRect h = st_.r(cols[i] + (i == 0 ? 14 : 0), 58, 0, 0);  // (the name column starts after the colour swatch)
            ui_.text(tr(heads[i]), h.x, h.y, theme::kDim, ts_);
        }
        const SDL_FRect u = st_.r(150, 70, 0, 0), b = st_.r(250, 70, 0, 0);
        ui_.text(tr("units"), u.x, u.y, theme::kDim, ts_);
        ui_.text(tr("buildings"), b.x, b.y, theme::kDim, ts_);
    }
    float y = 86;
    for (int p = 0; p < static_cast<int>(m.players.size()) && p < 10; ++p) {
        const game::MpPlayer& pl = m.players[static_cast<std::size_t>(p)];
        const int side = m.sideOf(p);
        const game::ScoreSide& sc = R.score.sides[static_cast<std::size_t>(side)];
        const bool me = side == R.score.mySide && pl.human;
        if (me) ui_.fill(st_.r(22, y - 2, 386, 18), Colour{255, 200, 120, 26});
        const SDL_FRect sw = st_.r(cols[0], y + 2, 8, 8);  // inside the panel (its left edge is x = 20)
        ui_.fill(sw, colourSwatch(sc.colour));
        const SDL_FRect n = st_.r(cols[0] + 14, y, 0, 0);
        ui_.text(ui_.ellipsize(pl.human ? pl.name : std::string(tr("Computer")) + " - " + tr(houseName(sc.house)), st_.r(0, 0, 104, 0).w, ts_), n.x, n.y,
                 pl.human ? theme::kText : theme::kDim, ts_);
        const int vals[] = {sc.unitsKilled, sc.unitsLost, sc.buildingsKilled, sc.buildingsLost, sc.spiceHarvested};
        for (int i = 0; i < 5; ++i) {
            const SDL_FRect c = st_.r(cols[i + 1], y, 0, 0);
            ui_.text(std::to_string(vals[i]), c.x, c.y, theme::kText, ts_);
        }
        y += 18;
    }
    // The rules of this game.
    const SDL_FRect rp = st_.r(420, 52, 204, 300);
    ui_.panel(rp);
    {
        const SDL_FRect h = st_.r(428, 58, 0, 0);
        ui_.text(tr("Rules of this game"), h.x, h.y, theme::kTitle, ts_);
        float ry = 74;
        for (const auto& [label, value] : mpRulesRows(m)) {
            const SDL_FRect r = st_.r(428, ry, 188, 14);
            ui_.text(ui_.ellipsize(label, r.w * 0.6f, ts_), r.x, r.y, theme::kDim, ts_);
            ui_.text(ui_.ellipsize(value, r.w * 0.4f, ts_), r.x + r.w, r.y, theme::kText, ts_, Align::Right);
            ry += 13;
        }
    }
    (void)s;
    if (ui_.button(st_.r(520, 367, 104, 22), tr("Continue"), ButtonStyle::Primary) || ui_.takeBack() || ui_.takeActivate()) open(MenuPage::Multiplayer);
    return res;
}

std::unique_ptr<NetConnect> Menu::takeNet() {
    scanner_.reset();
    stopTextInput();
    return std::move(net_);
}

void Menu::stopTextInput() {
    if (editField_ >= 0 && window_) SDL_StopTextInput(window_);
    editField_ = -1;
}

// A one-line text field (name, address, port, chat): a click starts typing, a click elsewhere or Esc
// stops; returns true when Enter was pressed in it.
bool Menu::textField(const SDL_FRect& r, const std::string& label, std::string& value, int id, std::size_t maxLen, bool placeholder) {
    const float s = ui_.textScale;
    const float mx = ui_.mouseX(), my = ui_.mouseY();
    const bool hover = mx >= r.x && mx < r.x + r.w && my >= r.y && my < r.y + r.h;
    if (ui_.clicked()) {
        if (hover && editField_ != id) {
            if (editField_ >= 0 && window_) SDL_StopTextInput(window_);
            editField_ = id;
            if (window_) SDL_StartTextInput(window_);
            ui_.takeTextInput();
            ui_.takeBackspaces();
        } else if (!hover && editField_ == id) {
            stopTextInput();
        }
    }
    const bool editing = editField_ == id;
    bool submit = false;
    if (editing) {
        const std::string t = ui_.takeTextInput();
        for (int bs = ui_.takeBackspaces(); bs > 0 && !value.empty(); --bs) {
            std::size_t n = value.size() - 1;
            while (n > 0 && (static_cast<unsigned char>(value[n]) & 0xC0) == 0x80) --n;
            value.resize(n);
        }
        for (char c : t)
            if ((static_cast<unsigned char>(c) >= 32) && value.size() < maxLen) value += c;
        submit = enterPressed_ && t.find(' ') == std::string::npos;
        if (submit) enterPressed_ = false;
    }
    ui_.fill(r, Colour{12, 8, 5, 210});
    ui_.outline(r, editing ? theme::kAccent : hover ? Colour{190, 140, 80, 255} : theme::kEdge, 1);
    float x = r.x + 6 * s;
    const float ty = r.y + (r.h - ui_.textHeight(s)) / 2;
    if (!label.empty() && placeholder) {  // no label column: the text starts at the field's edge; the label is a hint while empty
        if (value.empty() && !editing) ui_.text(label, x, ty, theme::kDim, s);
    } else if (!label.empty()) {
        ui_.text(label, x, ty, theme::kDim, s);
        x = r.x + std::max(r.w * 0.34f, ui_.textWidth(label, s) + 14 * s);
    }
    std::string shown = value;
    const bool caret = editing && (SDL_GetTicks() / 500) % 2 == 0;
    const float room = r.x + r.w - 6 * s - x;
    while (!shown.empty() && ui_.textWidth(shown + "_", s) > room) shown.erase(0, 1);  // keep the end visible
    ui_.text(shown + (caret ? "_" : ""), x, ty, theme::kText, s);
    return submit;
}

// "Atreides - Mission 1a" -> "Atreides 1a" (fits the lobby's rules row); "Emperor - Foo" -> "Emperor Foo".
static std::string shortMissionTitle(std::string t) {
    if (const auto p = t.find(" - Mission "); p != std::string::npos) t.replace(p, 11, " ");
    else if (const auto q = t.find(" - "); q != std::string::npos) t.replace(q, 3, " ");
    return t;
}

// The co-op missions on offer: the three original campaigns, OpenD2K's Emperor campaign and every community
// campaign's missions (then the community missions that belong to no campaign), grouped for the list. Built once
// (the language changes the house names).
const std::vector<Menu::MpMission>& Menu::mpMissions() const {
    const std::string key = std::string(tr("Atreides")) + "|" + tr("Emperor") + "|" + std::to_string(catalog_.custom.size());
    if (key == mpMissionsKey_ && !mpMissionsCache_.empty()) return mpMissionsCache_;
    mpMissionsKey_ = key;
    std::vector<MpMission>& out = mpMissionsCache_;
    out.clear();
    std::set<std::string> seen;  // a mission in two campaigns is listed once
    auto add = [&](const std::string& map, const std::string& title, const std::string& campaignId, const std::string& group) {
        if (!seen.insert(map).second) return;
        out.push_back({map, title, campaignId, group});
    };
    for (int h = 0; h < 3; ++h)
        for (const MissionInfo& m : catalog_.campaign[h])
            add(m.map, std::string(tr(kHouseNames[h])) + " - " + m.shortName, "", tr("Original campaigns"));
    const int e = emperorCampaignIndex();
    if (e >= 0) {
        const auto& c = catalog_.community[static_cast<std::size_t>(e)];
        for (const auto& st : c.steps)
            for (int i : st.missions)
                if (i >= 0 && i < static_cast<int>(catalog_.custom.size()))
                    add(catalog_.custom[static_cast<std::size_t>(i)].map, std::string(tr("Emperor")) + " - " + st.label, c.id, tr("Emperor campaign"));
    }
    // Community campaigns (Gruntmods and others; the built-in ones are above), then the loose missions.
    std::set<int> inCampaign;
    for (std::size_t ci = 0; ci < catalog_.community.size(); ++ci) {
        const auto& c = catalog_.community[ci];
        if (!c.builtin.empty()) continue;
        const std::string group = std::string(tr("Community")) + " - " + c.name;
        for (const auto& st : c.steps)
            for (int i : st.missions) {
                if (i < 0 || i >= static_cast<int>(catalog_.custom.size())) continue;
                inCampaign.insert(i);
                const MissionInfo& m = catalog_.custom[static_cast<std::size_t>(i)];
                add(m.map, m.name.empty() ? m.map : m.name, c.id, group);
            }
    }
    for (std::size_t i = 0; i < catalog_.custom.size(); ++i) {
        const MissionInfo& m = catalog_.custom[i];
        if (!m.builtin.empty() || inCampaign.count(static_cast<int>(i))) continue;
        add(m.map, m.name.empty() ? m.map : m.name, "", std::string(tr("Community")) + " - " + tr("Other missions"));
    }
    return out;
}

// The original 26 multiplayer maps (the 1998 CD's); everything else the catalog knows is community content.
static bool originalMpMap(const std::string& stem) {
    std::string u = stem;
    for (char& c : u) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    static const std::set<std::string> k = {"2PLAY1", "2PLAY2", "2PLAY3", "2PLAY4", "2PLAY5", "2PLAY6", "2PLAY7", "2PLAY8", "2PLAY9", "2PLAY10",
                                            "3PLAY1", "4PLAY1", "4PLAY2", "4PLAY3", "4PLAY4", "4PLAY5", "4PLAY6", "4PLAY7", "6PLAY1", "6PLAY2",
                                            "8PLAY1", "8PLAY2", "8PLAY3", "8PLAY4", "8PLAY5", "8PLAY6"};
    return k.count(u) > 0;
}

// The multiplayer maps: MultiplayerMaps.ini (Original first, then what Gruntmods and other installs added), then
// maps of the data folder the ini does not list and the community missions' maps that have start positions (a
// campaign map with two or more start-position cells plays as a skirmish map; maps that need a mods folder do
// not: the skirmish loader has no mods overlay).
const std::vector<Menu::MpMap>& Menu::mpMaps() {
    if (mpMapsRead_) return mpMapsCache_;
    mpMapsRead_ = true;
    std::vector<MpMap> orig, comm;
    std::set<std::string> have;
    for (const SkirmishMap& m : catalog_.skirmish) {
        MpMap x;
        x.file = m.file;
        x.stem = m.stem;
        x.name = m.name;
        if (const auto p = x.name.find(" ("); p != std::string::npos) {
            x.detail = x.name.substr(p + 2);
            if (!x.detail.empty() && x.detail.back() == ')') x.detail.pop_back();
            x.name = x.name.substr(0, p);
        }
        x.maxPlayers = std::clamp(m.maxPlayers, 2, 8);
        x.community = !originalMpMap(m.stem);
        x.group = x.community ? std::string(tr("Community maps")) : std::string(tr("Original maps"));
        std::string l = m.file;
        for (char& c : l) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        have.insert(l);
        (x.community ? comm : orig).push_back(std::move(x));
    }
    const std::string mapsDir = formats::dataSubdir(dataDir_, "maps"), missionsDir = formats::missionsDir(dataDir_);
    auto lowerOf = [](std::string v) {
        for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return v;
    };
    std::error_code ec;
    // Maps in maps/ the ini does not list (named <n>PLAY*.MAP or with start positions).
    if (std::filesystem::is_directory(mapsDir, ec)) {
        std::vector<std::string> extra;
        formats::forEachDirEntry(mapsDir, [&](const std::filesystem::directory_entry& e) {
            const std::string f = e.path().filename().string();
            if (lowerOf(e.path().extension().string()) != ".map" || have.count(lowerOf(f))) return;
            if (formats::mapStartPositions(e.path().string()) >= 2) extra.push_back(f);
        });
        std::sort(extra.begin(), extra.end());
        for (const std::string& f : extra) {
            MpMap x;
            x.file = f;
            x.stem = std::filesystem::path(f).stem().string();
            x.name = x.stem;
            x.community = true;
            x.group = tr("Community maps");
            x.maxPlayers = std::clamp(formats::mapStartPositions((std::filesystem::path(mapsDir) / f).string()), 2, 8);
            have.insert(lowerOf(f));
            comm.push_back(std::move(x));
        }
    }
    // Community missions whose maps have start positions.
    for (const MissionInfo& m : catalog_.custom) {
        if (!m.builtin.empty() || !m.modsFolder.empty() || have.count(lowerOf(m.map))) continue;
        const std::string path = formats::findDataMap(dataDir_, m.map);
        const int starts = path.empty() ? 0 : formats::mapStartPositions(path);
        if (starts < 2) continue;
        MpMap x;
        x.file = m.map;
        x.stem = m.stem;
        x.name = m.name.empty() ? m.stem : m.name;
        x.detail = m.author;
        x.community = true;
        x.group = tr("Community maps");
        x.maxPlayers = std::clamp(starts, 2, 8);
        have.insert(lowerOf(m.map));
        comm.push_back(std::move(x));
    }
    mpMapsCache_ = std::move(orig);
    mpMapsCache_.insert(mpMapsCache_.end(), std::make_move_iterator(comm.begin()), std::make_move_iterator(comm.end()));
    return mpMapsCache_;
}

// A list with group headings (disabled rows) between the groups; `sel` indexes `entries`. True when the user chose
// another entry. Keyboard moves skip the headings.
bool Menu::groupedList(const SDL_FRect& r, const std::vector<MpEntry>& entries, int& sel, float& scroll) {
    std::vector<ListRow> rows;
    std::vector<int> rowOf, entryOf;
    std::string group = "\x01";
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].group != group) {
            group = entries[i].group;
            if (!group.empty()) {
                rows.push_back({group, "", false});
                entryOf.push_back(-1);
            }
        }
        rowOf.push_back(static_cast<int>(rows.size()));
        entryOf.push_back(static_cast<int>(i));
        rows.push_back({entries[i].text, entries[i].detail, true});
    }
    if (entries.empty()) return false;
    sel = std::clamp(sel, 0, static_cast<int>(entries.size()) - 1);
    const int before = rowOf[static_cast<std::size_t>(sel)];
    int row = before;
    ui_.list(r, rows, row, scroll);
    if (row == before) return false;
    if (entryOf[static_cast<std::size_t>(row)] < 0) {  // a heading: the next entry in the direction of the move
        const int d = row > before ? 1 : -1;
        int k = row;
        while (k >= 0 && k < static_cast<int>(rows.size()) && entryOf[static_cast<std::size_t>(k)] < 0) k += d;
        if (k < 0 || k >= static_cast<int>(rows.size())) return false;
        row = k;
    }
    sel = entryOf[static_cast<std::size_t>(row)];
    return true;
}

void Menu::mpMapInto(net::LobbySettings& set, int mapIndex) {
    const auto& maps = mpMaps();
    if (maps.empty()) return;
    mapIndex = std::clamp(mapIndex, 0, static_cast<int>(maps.size()) - 1);
    const MpMap& m = maps[static_cast<std::size_t>(mapIndex)];
    set.map = m.file;
    set.mapTitle = m.name;
    set.maxPlayers = std::clamp(m.maxPlayers, 2, 8);
    settings_.skirmishMap = m.stem;
}

bool Menu::mpMissionInto(net::LobbySettings& set, int index) {
    const auto list = mpMissions();
    if (list.empty()) return false;
    index = std::clamp(index, 0, static_cast<int>(list.size()) - 1);
    const MpMission& m = list[static_cast<std::size_t>(index)];
    auto& cache = missionCache();
    auto it = cache.find(dataDir_ + "|" + m.map);
    if (it == cache.end()) it = cache.emplace(dataDir_ + "|" + m.map, coopMissionInfo(dataDir_, m.map)).first;
    const CoopMissionInfo& ci = it->second;
    set.mission = m.map;
    set.missionTitle = m.title;
    set.campaignId = m.campaignId;
    set.maxPlayers = 4;
    coopInto(set, ci);  // availability, reasons, spawn; the default = the best mode offered
    return ci.ok;
}

void Menu::mpPreview(const std::string& file, bool mission) {
    if (file.empty() || file == mpPreviewFile_) return;
    mpPreviewFile_ = file;
    previewFor_ = -1;  // (the Skirmish page builds its own again)
    try {
        const std::string mapsDir = formats::dataSubdir(dataDir_, "maps"), missionsDir = formats::missionsDir(dataDir_);
        std::string path = formats::findFileNoCase(mapsDir, file);
        if (path.empty() && !missionsDir.empty()) path = formats::findFileNoCase(missionsDir, file);
        if (path.empty()) return;
        std::string tiles = formats::findFileNoCase(dataDir_, "BLOXBGBS.R16");
        if (mission) {
            const std::string stem = std::filesystem::path(file).stem().string();
            std::string mis = formats::findFileNoCase(mapsDir, "_" + stem + ".MIS");
            if (mis.empty() && !missionsDir.empty()) mis = formats::findFileNoCase(missionsDir, stem + ".MIS");
            if (!mis.empty()) {
                const auto m = formats::loadMis(mis);
                const std::string t = formats::findFileNoCase(dataDir_, m.tileset + ".R16");
                if (!t.empty()) tiles = t;
            }
        }
        preview_.build(formats::loadMap(path), tiles);
    } catch (const std::exception& e) {
        SDL_Log("Map preview: %s", e.what());
    }
}

void Menu::pollNetDuringMovie() {
    MenuResult r;
    pollNet(r);
    // The shared intro movie ends with the phase (the host cancelled it, started, or the lobby is gone).
    if (lobbyMovieMine_ && movies_ && (!net_ || r.kind == MenuResult::NetStart || (net_->inLobby() && !net_->lobby().moviePhase))) movies_->stop();
}

void Menu::pollNet(MenuResult& res) {
    if (!net_) return;
    const std::uint64_t now = SDL_GetTicks();
    net_->poll(now);
    for (auto& p : previewNet_)
        if (p) p->poll(now);
    if (net_->failed()) {
        const std::string why = net_->error();
        net_.reset();
        stopTextInput();
        if (page_ == MenuPage::Lobby || page_ == MenuPage::Multiplayer) open(MenuPage::Multiplayer);
        showNotice(why);
        return;
    }
    if (net_->started()) {
        res.kind = MenuResult::NetStart;
        return;
    }
    if (net::LobbyHost* lh = net_->lobbyHost(); lh && lh->state().briefPhase && net::briefingComplete(lh->state())) {
        // Everybody finished the briefing (also while one of us watches the cutscene): the shared intro movie
        // (Cutscenes: Together), else the host starts.
        if (net::lobbyBlocker(lh->state()).empty() && !lh->beginMovies()) net_->hostStart(dataDir_);
    }
    if (net::LobbyHost* lh = net_->lobbyHost(); lh && lh->state().moviePhase && net::moviesComplete(lh->state())) {
        // Everybody saw (or skipped, or cannot play) the intro movie: the mission begins for all at once.
        if (net::lobbyBlocker(lh->state()).empty()) net_->hostStart(dataDir_);
    }
    if (page_ == MenuPage::Multiplayer && net_->inLobby()) {
        stopTextInput();
        open(MenuPage::Lobby);
    }
}

// --- the Multiplayer page --------------------------------------------------------------------

// The lobby settings of a new hosted game from the "Host a game" tab's choices (the map / mission, the mode,
// the skirmish rows, the lobby rules) and this player's row. Shared by the Host tab (LAN / direct IP) and the
// Internet tab (menu_internet.cpp). False (with a notice) when the mission cannot be played.
bool Menu::mpHostSettings(net::LobbySettings& set, net::LobbyPlayer& me) {
    const int mode = std::clamp(settings_.mpMode, 0, 2);
    set = net::LobbySettings{};
    set.mode = static_cast<net::LobbyMode>(mode);
    bool ok = true;
    if (mode == 2) ok = mpMissionInto(set, mpMissionSel_);
    else mpMapInto(set, mpMapSel_);
    set.techLevel = settings_.skirmishTech;
    set.credits = static_cast<std::uint32_t>(settings_.skirmishCredits);
    set.unitCount = settings_.skirmishUnits;
    set.worms = settings_.skirmishWorms;
    set.difficulty = settings_.skirmishDifficulty;
    set.crates = settings_.skirmishCrates;
    set.rules = lobbyRulesOf(settings_);
    set.leaverAi = mode == 0;  // versus: the computer takes a leaver's side; co-op: the partner plays on
    if (!ok) {
        showNotice(tr("This mission cannot be played here"));
        return false;
    }
    me = net::LobbyPlayer{};
    me.name = settings_.playerName;
    me.house = settings_.skirmishHouse;
    me.color = settings_.skirmishColour & 7;
    me.customRgb = std::uint32_t(settings_.customColour);
    return true;
}

// After net_ became a hosted lobby: the co-op skirmish's computer opponent, then the lobby page.
void Menu::mpOpenHostedLobby() {
    if (std::clamp(settings_.mpMode, 0, 2) == 1) net_->lobbyHost()->addComputer();
    lobbyRulesScroll_ = lobbyChatScroll_ = 0;
    open(MenuPage::Lobby);
}

MenuResult Menu::pageMultiplayer() {
    MenuResult res;
    backdrop(multi_);
    title(tr("Multiplayer"), 30, 22);
    enterPressed_ = false;
    if (editField_ >= 0) {
        enterPressed_ = ui_.takeActivate();
        if (ui_.takeBack()) stopTextInput();
    }
    if (mpPortText_.empty()) mpPortText_ = std::to_string(settings_.mpPort);
    const bool connecting = net_ && !net_->isHost();
    // Back to where the page was opened from (the original MULTIPLAYERTYPE page in Graphics: Original).
    auto leavePage = [&]() {
        if (mpFromOriginal_ && !settings_.enhanced()) {
            mpFromOriginal_ = false;
            openOriginal({"MAINMENU", "MULTIPLAYERTYPE"});
        } else {
            open(MenuPage::Main);
        }
    };
    // Tabs.
    {
        // Internet first (tab id 3), then the LAN host / join tabs and the replays.
        static const int ids[4] = {3, 0, 1, 2};
        const char* names[4] = {"Host on LAN", "Join on LAN", "Replays", "Internet"};
        for (int k = 0; k < 4; ++k) {
            const int i = ids[k];
            Ui::BoldScope bold(ui_, i == mpTab_);
            if (ui_.button(st_.r(28 + k * 146, 50, 140, 20), tr(names[i]), i == mpTab_ ? ButtonStyle::Primary : ButtonStyle::Normal, !connecting)) {
                mpTab_ = i;
                mpHostInternet_ = false;
                replaysRead_ = false;
                stopTextInput();
            }
        }
    }
    if (mpTab_ == 3) return pageMultiplayerInternet();  // menu_internet.cpp
    const float s = ui_.textScale;
    if (mpTab_ == 2) {
        // Replays: every network game writes one (replays/ in the user data folder); Watch plays it back.
        scanner_.reset();
        if (!replaysRead_) {
            replays_ = listReplays();
            replaysRead_ = true;
            replayDeleteArmed_.clear();
        }
        std::vector<ListRow> rows;
        for (const ReplayEntry& r : replays_) {
            char when[32] = "";
            if (r.savedAt > 0) {
                const std::time_t t = static_cast<std::time_t>(r.savedAt);
                std::tm tm{};
#if defined(_WIN32)
                localtime_s(&tm, &t);
#else
                localtime_r(&t, &tm);
#endif
                std::strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tm);
            }
            rows.push_back({r.valid ? (r.title.empty() ? r.map : r.title) : r.file, r.valid ? std::string(when) + "  " + r.names : r.error, r.valid});
        }
        const SDL_FRect listR = st_.r(28, 76, 400, 276);
        replaySel_ = std::clamp(replaySel_, 0, std::max(0, static_cast<int>(rows.size()) - 1));
        int activated = -1;
        if (rows.empty()) {
            ui_.panel(listR);
            ui_.wrapped(tr("No replays yet. Every network game records one; it appears here after the game."),
                        {listR.x + 10 * s, listR.y + 10 * s, listR.w - 20 * s, listR.h - 20 * s}, theme::kDim, ts_);
        } else {
            activated = ui_.list(listR, rows, replaySel_, replayScroll_);
        }
        const ReplayEntry* sel = rows.empty() ? nullptr : &replays_[static_cast<std::size_t>(replaySel_)];
        if (sel && sel->valid) {
            const unsigned sec = sel->endTick / 60;  // (an estimate at the default rate; the viewer shows the real clock)
            const std::string info = std::string(tr("Map")) + ": " + sel->map + "\n" + trf("Players: %s", sel->names.c_str()) + "\n" +
                                     trf("Length: %u ticks (about %u:%02u)", sel->endTick, sec / 60, sec % 60) + "\n\n" +
                                     tr("In the viewer: Space pause, - / + speed, F9 whose view, R reveal the map, Esc back.");
            ui_.wrapped(info, st_.r(440, 76, 172, 220), theme::kDim, ts_);
        }
        const bool watch = ui_.button(st_.r(470, 367, 142, 22), tr("Watch"), ButtonStyle::Primary, sel && sel->valid);
        const bool armed = sel && replayDeleteArmed_ == sel->path;
        if (ui_.button(st_.r(360, 367, 100, 22), armed ? tr("Really delete?") : tr("Delete"), ButtonStyle::Normal, sel != nullptr)) {
            if (armed) {
                std::error_code ec;
                std::filesystem::remove(sel->path, ec);
                replaysRead_ = false;
            } else {
                replayDeleteArmed_ = sel->path;
            }
        }
        if ((watch || activated >= 0) && sel && sel->valid) {
            res.kind = MenuResult::WatchReplay;
            res.path = sel->path;
        }
        const bool back = ui_.button(st_.r(84, 367, 82, 22), tr("Back"));
        if (back || ui_.takeBack()) leavePage();
        return res;
    }
    if (mpTab_ == 0) {
        scanner_.reset();
        const int mode = std::clamp(settings_.mpMode, 0, 2);
        const bool mission = mode == 2;
        static const std::vector<MpMission> kNoMissions;
        const std::vector<MpMission>& missions = mission ? mpMissions() : kNoMissions;
        const std::vector<MpMap>& maps = mpMaps();
        std::vector<MpEntry> entries;
        if (mission) {
            for (const auto& m : missions) entries.push_back({m.title, m.map, m.group});
            mpMissionSel_ = std::clamp(mpMissionSel_, 0, std::max(0, static_cast<int>(missions.size()) - 1));
            groupedList(st_.r(28, 100, 282, 252), entries, mpMissionSel_, mpListScroll_);
        } else {
            for (const auto& m : maps) entries.push_back({m.name, m.detail, m.group});
            if (mpMapSel_ == 0)
                for (std::size_t i = 0; i < maps.size(); ++i)
                    if (maps[i].stem == settings_.skirmishMap) mpMapSel_ = static_cast<int>(i);
            groupedList(st_.r(28, 100, 282, 252), entries, mpMapSel_, mpListScroll_);
        }
        textField(st_.r(326, 100, 286, 20), tr("Your name"), settings_.playerName, 1, 24);
        // The mode switches the list below: Versus / Co-op skirmish = the multiplayer maps, Co-op mission = the campaigns.
        {
            const char* const modeNames[3] = {"Versus", "Co-op skirmish", "Co-op mission"};
            for (int i = 0; i < 3; ++i) {
                Ui::BoldScope bold(ui_, i == mode);
                if (ui_.button(st_.r(28 + i * 196, 76, 190, 20), tr(modeNames[i]), i == mode ? ButtonStyle::Primary : ButtonStyle::Normal) && i != mode) {
                    settings_.mpMode = i;
                    mpListScroll_ = 0;
                    wantSave = true;
                }
            }
        }
        if (!mpHostInternet_) textField(st_.r(326, 124, 286, 20), tr("UDP port"), mpPortText_, 2, 5);
        const SDL_FRect pv = st_.r(326, 150, 286, 150);
        ui_.fill(pv, Colour{0, 0, 0, 170});
        std::string info;
        if (mission && !missions.empty()) {
            const MpMission& mm = missions[static_cast<std::size_t>(mpMissionSel_)];
            mpPreview(mm.map, true);
            net::LobbySettings probe;
            if (mpMissionInto(probe, mpMissionSel_)) {
                info = trf("You play %s", tr(houseName(probe.missionHouse)));
                std::string modes;
                for (int k = 0; k < game::kCoopModes; ++k)
                    if (probe.coopOffers(static_cast<game::CoopMode>(k)))
                        modes += (modes.empty() ? "" : ", ") + coopModeLabel(probe, static_cast<game::CoopMode>(k));
                info += "  -  " + trf("Co-op modes: %s", modes.c_str());
            } else {
                info = tr("This mission cannot be played here");
            }
        } else if (!mission && mpMapSel_ >= 0 && mpMapSel_ < static_cast<int>(maps.size())) {
            const MpMap& sm = maps[static_cast<std::size_t>(mpMapSel_)];
            mpPreview(sm.file, false);
            info = trf("Up to %d players", sm.maxPlayers);
            if (sm.community) info += "  -  " + std::string(tr("community map"));
            if (mode == 1) info += "  -  " + std::string(tr("all players share one base against the computer"));
        }
        preview_.draw({pv.x + 4, pv.y + 4, pv.w - 8, pv.h - 8});
        ui_.outline(pv, Colour{0, 0, 0, 220});
        ui_.wrapped(info, st_.r(326, 304, 286, 40), theme::kDim, ts_);
        const bool back = ui_.button(st_.r(84, 367, 82, 22), tr("Back"));
        const bool go = ui_.button(st_.r(mpHostInternet_ ? 412 : 470, 367, mpHostInternet_ ? 200 : 142, 22),
                                   mpHostInternet_ ? tr("Use this and go back") : tr("Host game"), ButtonStyle::Primary,
                                   mission ? !missions.empty() : !maps.empty());
        if (back || (ui_.takeBack() && editField_ < 0)) {
            stopTextInput();
            if (mpHostInternet_) {  // back to the Internet tab (the choice stays)
                mpHostInternet_ = false;
                mpTab_ = 3;
            } else {
                leavePage();
            }
            return res;
        }
        if (go && mpHostInternet_) {
            stopTextInput();
            mpHostInternet_ = false;
            mpTab_ = 3;
            wantSave = true;
        } else if (go) {
            stopTextInput();
            const int port = std::atoi(mpPortText_.c_str());
            settings_.mpPort = port >= 1024 && port <= 65535 ? port : 47100;
            mpPortText_ = std::to_string(settings_.mpPort);
            if (settings_.playerName.empty()) settings_.playerName = "Player";
            wantSave = true;
            net::LobbySettings set;
            net::LobbyPlayer me;
            if (mpHostSettings(set, me)) {
                std::string err;
                net_ = NetConnect::host(set, me, static_cast<std::uint16_t>(settings_.mpPort), mpRulesHash(dataDir_), err);
                if (!net_) showNotice(trf("Could not host on UDP port %d: %s", settings_.mpPort, trNet(err).c_str()));
                else {
                    net_->attachContent(dataDir_);
                    mpOpenHostedLobby();
                }
            }
        }
        return res;
    }
    // Join a game.
    if (!scanner_) scanner_ = std::make_unique<net::LanScanner>();
    scanner_->poll(SDL_GetTicks());
    std::vector<ListRow> rows;
    const auto& games = scanner_->games();
    for (const auto& f : games) {
        const net::LanGame& g = f.game;
        std::string text = g.host + "  -  " + g.title;
        std::string detail = std::string(tr(modeName(g.mode))) + "  " + std::to_string(g.players) + "/" + std::to_string(g.maxPlayers) + "  " + g.address;
        rows.push_back({text, detail, g.protocol == net::kNetProtocol});
    }
    const SDL_FRect listR = st_.r(28, 76, 400, 256);
    ui_.text(tr("Games on this network"), listR.x, listR.y - ui_.textHeight(ts_) - 2 * ts_, theme::kDim, ts_);
    lanSel_ = std::clamp(lanSel_, 0, std::max(0, static_cast<int>(rows.size()) - 1));
    int activated = -1;
    if (rows.empty()) {
        ui_.panel(listR);
        ui_.wrapped(scanner_->ok() ? tr("Looking for games on this network... A host appears here when its lobby is open.")
                                   : tr("LAN discovery is not available here; type the host's address."),
                    {listR.x + 10 * s, listR.y + 10 * s, listR.w - 20 * s, listR.h - 20 * s}, theme::kDim, ts_);
    } else {
        activated = ui_.list(listR, rows, lanSel_, lanScroll_);
    }
    if (ui_.button(st_.r(28, 337, 110, 20), tr("Refresh"), ButtonStyle::Normal, !connecting)) scanner_->refresh();
    textField(st_.r(440, 76, 172, 20), tr("Name"), settings_.playerName, 1, 24);
    if (settings_.mpLastIp.empty() && !games.empty()) settings_.mpLastIp = games[static_cast<std::size_t>(lanSel_)].game.address;
    if (activated >= 0 && activated < static_cast<int>(games.size())) settings_.mpLastIp = games[static_cast<std::size_t>(activated)].game.address;
    if (ui_.clicked() && !rows.empty() && ui_.mouseX() >= listR.x && ui_.mouseX() < listR.x + listR.w && ui_.mouseY() >= listR.y &&
        ui_.mouseY() < listR.y + listR.h && lanSel_ < static_cast<int>(games.size()))
        settings_.mpLastIp = games[static_cast<std::size_t>(lanSel_)].game.address;
    const bool typedEnter = textField(st_.r(440, 100, 172, 20), tr("Address"), settings_.mpLastIp, 3, 64);
    ui_.wrapped(tr("Pick a game on the left, or type the host's address (IP, or IP:port)."), st_.r(440, 126, 172, 60), theme::kDim, ts_);
    if (connecting) {
        ui_.wrapped(trf("Connecting to %s...", net_->address().c_str()), st_.r(440, 196, 172, 60), theme::kAccent, ts_);
        if (ui_.button(st_.r(470, 367, 142, 22), tr("Cancel"))) {
            net_->leave();
            net_.reset();
        }
    } else {
        const bool go = ui_.button(st_.r(470, 367, 142, 22), tr("Join game"), ButtonStyle::Primary, !settings_.mpLastIp.empty());
        if ((go || typedEnter || activated >= 0) && !settings_.mpLastIp.empty()) {
            stopTextInput();
            if (settings_.playerName.empty()) settings_.playerName = "Player";
            wantSave = true;
            std::string err;
            net_ = NetConnect::join(settings_.mpLastIp, settings_.playerName, mpRulesHash(dataDir_), SDL_GetTicks(), err);
            if (!net_) showNotice(trNet(err));
            else net_->attachContent(dataDir_);
        }
    }
    const bool back = ui_.button(st_.r(84, 367, 82, 22), tr("Back"));
    if (back || (ui_.takeBack() && editField_ < 0)) {
        stopTextInput();
        if (net_) {
            net_->leave();
            net_.reset();
        }
        scanner_.reset();
        leavePage();
    }
    return res;
}

// --- the lobby -------------------------------------------------------------------------------

// The mission's intro movie (the one the single-player campaign plays after the mission is chosen: the page
// MVE_<HOUSE><n> holds its movie widget "mve_briefing_<house><n>"); "" for a mission that is not a campaign map.
// `house` = the campaign house (the movie's language / house variant).
std::string Menu::missionMovie(const std::string& map, int& house) const {
    static const char* const kHouse[3] = {"atreides", "harkonnen", "ordos"};
    int n = 0;
    house = 0;
    if (!movies_ || !CampaignScreens::parseCampaignMap(map, house, n)) return {};
    return std::string("mve_briefing_") + kHouse[std::clamp(house, 0, 2)] + std::to_string(n);
}

// The shared intro movie phase (Cutscenes: Together): this machine plays the mission's movie once (when it has
// it; else it is done at once), reports done when it ends or is skipped, and waits for the others.
MenuResult Menu::lobbyMoviePage(const std::string& map, const net::LobbyState& L) {
    MenuResult res;
    backdrop(multi_, 0.6f);
    const bool host = net_ && net_->isHost();
    const int me = net_ ? net_->myRow() : -1;
    const bool done = me >= 0 && me < static_cast<int>(L.players.size()) && L.players[static_cast<std::size_t>(me)].movieDone;
    int h = 0;
    const std::string movie = missionMovie(map, h);
    if (!done && !lobbyMovieStarted_) {
        lobbyMovieStarted_ = true;
        lobbyMovieMine_ = !movie.empty() && movies_->available(movie, h) && movies_->play(movie, h, true);
    }
    if (!done && lobbyMovieStarted_ && !(lobbyMovieMine_ && movies_->active())) {  // over, skipped, or nothing to play
        if (host) net_->lobbyHost()->hostMovieDone();
        else if (net_->lobbyClient()) {
            net_->lobbyClient()->mine().movieDone = true;
            net_->lobbyClient()->changed();
        }
    }
    const SDL_FRect box = st_.r(120, 120, 400, 120);
    ui_.panel(box, Colour{14, 10, 7, 225});
    const float pad = 16 * st_.s;
    ui_.text(tr("MISSION CUTSCENE"), box.x + pad, box.y + pad, theme::kAccent, ts_);
    const std::vector<std::string> waiting = net::moviesWaitingFor(L);
    std::string names;
    for (const std::string& w : waiting) names += (names.empty() ? "" : ", ") + w;
    std::string msg;
    if (waiting.empty()) msg = tr("Starting...");
    else if (done) msg = waiting.size() == 1 && L.players.size() <= 2 ? std::string(tr("Waiting for your partner...")) : trf("Waiting for %s...", names.c_str());
    else msg = tr("Starting...");
    ui_.wrapped(msg, SDL_FRect{box.x + pad, box.y + pad + 34 * st_.s, box.w - 2 * pad, 40 * st_.s}, theme::kText, ts_);
    if (host) {
        if (ui_.button(st_.r(310, 202, 150, 24), tr("Cancel cutscene"))) {
            net_->lobbyHost()->cancelMovies();
            movies_->stop();
        }
    } else if (ui_.button(st_.r(170, 202, 100, 24), tr("Leave"))) {
        stopTextInput();
        net_->leave();
        net_.reset();
        for (auto& p : previewNet_) p.reset();
        open(MenuPage::Multiplayer);
    }
    (void)ui_.takeBack();
    return res;
}

// The co-op lobby's local Briefing overlay: the mission's full name and briefing text, and Watch cutscene when
// the campaign's briefing movie (MVE_<HOUSE><n>) exists. Nothing is sent: only this player sees it.
MenuResult Menu::lobbyBriefingPage(const std::string& map, const net::LobbyState* phase) {
    MenuResult res;
    backdrop(multi_, 0.6f);
    const MissionInfo* m = nullptr;
    for (const auto& h : catalog_.campaign) for (const MissionInfo& mi : h) if (!m && mi.map == map) m = &mi;
    for (const MissionInfo& mi : catalog_.custom) if (!m && mi.map == map) m = &mi;
    const SDL_FRect box = st_.r(40, 16, 560, 336);
    ui_.panel(box, Colour{14, 10, 7, 225});
    const float pad = 16 * st_.s;
    ui_.text(tr("MISSION BRIEFING"), box.x + pad, box.y + pad, theme::kAccent, ts_);
    const float hs = ui_.textScale + 1;
    std::string name = m ? m->name : map;
    if (name.empty()) name = map;
    ui_.text(ui_.ellipsize(name, box.w - 2 * pad, hs), box.x + pad, box.y + pad + ui_.textHeight(ts_) + 4 * ts_, theme::kTitle, hs);
    const float top = box.y + pad + 50 * st_.s;
    ui_.fill({box.x + pad, top - 8 * st_.s, box.w - 2 * pad, 1}, Colour{theme::kEdge.r, theme::kEdge.g, theme::kEdge.b, 180});
    const SDL_FRect textR{box.x + pad, top, box.w - 2 * pad, box.y + box.h - top - pad};
    const std::string txt = !m || m->briefing.empty() ? std::string(tr("(No briefing text.)")) : m->briefing;
    const float total = ui_.wrapped(txt, textR, theme::kText, ui_.fitScale(txt, textR, {ui_.textScale, ts_}), lobbyBriefScroll_);
    lobbyBriefScroll_ = std::clamp(lobbyBriefScroll_, 0.f, std::max(0.f, total - textR.h));
    if (total > textR.h) ui_.text(tr("(scroll for more)"), box.x + box.w - pad, box.y + box.h - pad / 2 - ui_.textHeight(ts_) / 2, theme::kDim, ts_, Align::Right);
    int h = 0;
    const std::string movie = missionMovie(map, h);
    const bool hasMovie = !movie.empty() && (!net_ || net_->lobby().set.cutscenes == game::CoopCutscenes::Each);  // (Together plays it for everybody at the start; Off: none)
    const bool canWatch = hasMovie && movies_->available(movie, h);
    if (!phase) {  // the optional, local-only overlay
        const bool back = ui_.button(st_.r(40, 362, 110, 24), tr("Back"));
        if (hasMovie && ui_.button(st_.r(160, 362, 170, 24), tr("Watch cutscene"), ButtonStyle::Primary, canWatch) && canWatch) movies_->play(movie, h, true);
        if (back || ui_.takeBack()) lobbyBriefing_ = false;
        return res;
    }
    // The synchronized briefing: Continue when done, then wait for the others; the host can start without waiting.
    const bool host = net_ && net_->isHost();
    const int me = net_ ? net_->myRow() : -1;
    const bool done = me >= 0 && me < static_cast<int>(phase->players.size()) && phase->players[static_cast<std::size_t>(me)].briefDone;
    const std::vector<std::string> waiting = net::briefingWaitingFor(*phase);
    if (hasMovie && ui_.button(st_.r(40, 362, 120, 24), tr("Watch cutscene"), ButtonStyle::Normal, canWatch) && canWatch) movies_->play(movie, h, true);
    if (!done) {
        if (ui_.button(st_.r(460, 362, 140, 24), tr("Continue"), ButtonStyle::Primary) || ui_.takeActivate()) {
            if (host) net_->lobbyHost()->hostBriefed();
            else if (net_->lobbyClient()) {
                net_->lobbyClient()->mine().briefDone = true;
                net_->lobbyClient()->changed();
            }
        }
    } else {
        std::string names;
        for (const std::string& w : waiting) names += (names.empty() ? "" : ", ") + w;
        const std::string msg = names.empty() ? std::string(tr("Starting...")) : trf("Waiting for %s...", names.c_str());
        ui_.text(ui_.ellipsize(msg, box.w - 2 * pad, ts_), st_.r(56, 338, 0, 0).x, st_.r(0, 338, 0, 0).y, theme::kAccent, ts_);
    }
    if (host) {
        if (ui_.button(st_.r(310, 362, 130, 24), tr("Cancel briefing"))) net_->lobbyHost()->cancelBriefing();
    } else if (ui_.button(st_.r(170, 362, 100, 24), tr("Leave"))) {
        stopTextInput();
        net_->leave();
        net_.reset();
        for (auto& p : previewNet_) p.reset();
        open(MenuPage::Multiplayer);
    }
    (void)ui_.takeBack();
    return res;
}

// The host's chooser in the lobby: the maps (Original / Community) or the co-op missions (Original campaigns,
// Emperor, one group per community campaign) as a grouped list with the preview; Choose applies it and clears
// everybody's Ready (their files are checked against the new choice).
// The free colour picker (docs/multiplayer.md "Free colours"): a page of its own over the lobby. Apply sends the row's
// colour (a client: LobbyClient::mine, the host's word wins; the host: its live row) and remembers it in settings.ini.
MenuResult Menu::lobbyColourPage() {
    MenuResult res;
    backdrop(multi_, 0.4f);
    net::LobbyHost* lh = net_ ? net_->lobbyHost() : nullptr;
    net::LobbyClient* lc = net_ ? net_->lobbyClient() : nullptr;
    const int me = net_ ? net_->myRow() : -1;
    if (!net_ || !net_->inLobby() || me < 0 || (!lh && !lc)) {
        lobbyColourPick_ = false;
        return res;
    }
    const net::LobbyState L = net_->lobby();
    title(tr("Choose your colour"), 30, 18);
    auto check = [&](std::uint32_t rgb, int preset) {
        ColourPicker::Verdict v;
        if (preset >= 0) {
            if (!net::colourFree(L, me, preset)) {
                v.ok = false;
                v.note = "Another player or a mission side already has this colour.";
                if (const int c = net::firstFreeColour(L, me); net::colourFree(L, me, c)) v.suggestion = formats::presetRgb(c);
            }
            return v;
        }
        const formats::ColourVerdict cv = net::colourVerdict(L, me, rgb);
        if (cv.ok()) return v;
        v.ok = false;
        v.suggestion = cv.suggestion;
        switch (cv.problem) {
            case formats::ColourProblem::TooDark: v.note = "Too dark: your units would vanish against the sand."; break;
            case formats::ColourProblem::TooPale: v.note = "Too pale: your units would wash out."; break;
            case formats::ColourProblem::TooGrey: v.note = "Too grey: pick a colour with more colour in it."; break;
            default: v.note = "Practically the same as another player's colour."; break;
        }
        return v;
    };
    const auto stage = [this](float x, float y, float w, float h) { return st_.r(x, y, w, h); };
    const ColourPicker::Result r = colourPicker_.draw(ui_, stage, ui_.textScale, check);
    if (r == ColourPicker::Result::Apply) {
        const bool custom = colourPicker_.preset() < 0;
        const std::uint32_t rgb = custom ? colourPicker_.rgb() : 0;
        const int preset = custom ? formats::nearestPreset(rgb) : colourPicker_.preset();
        net::LobbyPlayer& row = lh ? lh->edit().players[static_cast<std::size_t>(me)] : lc->mine();
        row.color = preset;
        row.customRgb = rgb;
        if (lh) lh->changed(false);
        else lc->changed();
        settings_.skirmishColour = preset;
        settings_.customColour = int(rgb);
    }
    if (r != ColourPicker::Result::Open) lobbyColourPick_ = false;
    return res;
}

MenuResult Menu::lobbyPickerPage() {
    MenuResult res;
    backdrop(multi_, 0.4f);
    net::LobbyHost* lh = net_ ? net_->lobbyHost() : nullptr;
    const bool mission = lobbyPicker_ == 2;
    if (!lh) {
        lobbyPicker_ = 0;
        return res;
    }
    title(tr(mission ? "Choose a mission" : "Choose a map"), 30, 18);
    std::vector<MpEntry> entries;
    std::string info;
    if (mission) {
        for (const auto& m : mpMissions()) entries.push_back({m.title, "", m.group});
    } else {
        for (const auto& m : mpMaps()) entries.push_back({m.name, m.detail, m.group});
    }
    const SDL_FRect listR = st_.r(28, 52, 330, 300);
    groupedList(listR, entries, lobbyPickerSel_, lobbyPickerScroll_);
    const SDL_FRect pv = st_.r(372, 52, 250, 130);
    ui_.fill(pv, Colour{0, 0, 0, 170});
    if (!entries.empty()) {
        if (mission) {
            const MpMission& m = mpMissions()[static_cast<std::size_t>(lobbyPickerSel_)];
            mpPreview(m.map, true);
            net::LobbySettings probe;
            if (mpMissionInto(probe, lobbyPickerSel_)) {
                info = trf("You play %s", tr(houseName(probe.missionHouse)));
            } else {
                info = tr("This mission cannot be played here");
            }
            info += "\n" + m.group;
        } else {
            const MpMap& m = mpMaps()[static_cast<std::size_t>(lobbyPickerSel_)];
            mpPreview(m.file, false);
            info = trf("Up to %d players", m.maxPlayers) + "\n" + m.group;
        }
    }
    preview_.draw({pv.x + 4, pv.y + 4, pv.w - 8, pv.h - 8});
    ui_.outline(pv, Colour{0, 0, 0, 220});
    ui_.wrapped(info, st_.r(372, 188, 250, 80), theme::kDim, ts_);
    const bool choose = ui_.button(st_.r(520, 367, 104, 22), tr("Choose"), ButtonStyle::Primary, !entries.empty()) || ui_.takeActivate();
    const bool cancel = ui_.button(st_.r(20, 367, 100, 22), tr("Cancel")) || ui_.takeBack();
    if (choose && !entries.empty()) {
        net::LobbySettings edit = lh->state().set;
        if (mission) {
            mpMissionSel_ = lobbyPickerSel_;
            mpMissionInto(edit, lobbyPickerSel_);
        } else {
            mpMapSel_ = lobbyPickerSel_;
            mpMapInto(edit, lobbyPickerSel_);
        }
        lh->edit().set = edit;
        auto& rows = lh->edit().players;
        for (auto& p : rows)
            if (p.spawn >= edit.maxPlayers) p.spawn = -1;
        if (!mission) {
            int humans = 0;
            for (const auto& p : rows) humans += p.human;
            const bool coop = edit.mode == net::LobbyMode::CoopSkirmish;
            while (static_cast<int>(rows.size()) > (coop ? edit.maxPlayers - 1 + humans : edit.maxPlayers) && !rows.back().human) rows.pop_back();
        }
        lh->changed(true);
    }
    if (choose || cancel) lobbyPicker_ = 0;
    return res;
}

MenuResult Menu::pageLobby() {
    MenuResult res;
    backdrop(multi_, 0.2f);
    if (!net_ || !net_->inLobby()) {
        open(MenuPage::Multiplayer);
        return res;
    }
    enterPressed_ = false;
    if (editField_ >= 0) {
        enterPressed_ = ui_.takeActivate();
        if (ui_.takeBack()) stopTextInput();
    }
    const bool host = net_->isHost();
    net::LobbyHost* lh = net_->lobbyHost();
    net::LobbyClient* lc = net_->lobbyClient();
    const net::LobbyState L = net_->lobby();  // (a copy: edits below change the live one)
    const net::LobbySettings& set = L.set;
    const int me = net_->myRow();
    const bool campaign = set.mode == net::LobbyMode::CoopCampaign, coop = set.mode == net::LobbyMode::CoopSkirmish;
    // One text size for the dense lobby (row text, the row buttons and the rules), between the body and label sizes.
    const float rs = std::max(ts_, std::round((ts_ + ui_.textScale) * 0.5f * 2) / 2);
    struct ScaleBack {
        Ui& ui;
        float v;
        ~ScaleBack() { ui.textScale = v; }
    } scaleBack{ui_, ui_.textScale};
    if (!L.moviePhase) lobbyMovieStarted_ = lobbyMovieMine_ = false;
    if (campaign && L.moviePhase) return lobbyMoviePage(set.mission, L);  // Cutscenes: Together: the intro movie for everybody
    if (campaign && L.briefPhase) return lobbyBriefingPage(set.mission, &L);  // the synchronized briefing before the start
    if (lobbyBriefing_ && campaign) return lobbyBriefingPage(set.mission, nullptr);
    lobbyBriefing_ = false;
    if (lobbyColourPick_) return lobbyColourPage();
    // The saved free colour goes to the host once, when this client's row is known (the host may refuse it).
    if (lc && me >= 0 && lobbyColourSentFor_ != lc) {
        lobbyColourSentFor_ = lc;
        if (settings_.customColour && !lc->mine().customRgb && !set.loading() && !(campaign && set.mode == net::LobbyMode::CoopCampaign && me == 0)) {
            lc->mine().customRgb = std::uint32_t(settings_.customColour);
            lc->mine().color = formats::nearestPreset(lc->mine().customRgb);
            lc->changed();
        }
    }
    if (lobbyPicker_ != 0 && host && !set.loading()) return lobbyPickerPage();
    lobbyPicker_ = 0;
    const std::string where = campaign ? set.missionTitle : set.mapTitle;
    title(std::string(tr("Lobby")) + "  -  " + where, 30, 18);
    ui_.textScale = rs;
    const float s = ui_.textScale;
    {
        std::string sub = std::string(tr(modeName(set.mode)));
        if (host && net_->online()) {
            sub += "   " + lobbyOnlineLine();
        } else if (host) {
            std::string addrs;
            for (const std::string& a : net::localAddresses()) addrs += (addrs.empty() ? "" : ", ") + a;
            sub += "   " + trf("Others join: %s (UDP port %d)", addrs.empty() ? "127.0.0.1" : addrs.c_str(), int(net_->port()));
        } else {
            sub += "   " + trf("Host: %s (%s)", L.players.empty() ? "?" : L.players[0].name.c_str(), net_->address().c_str());
        }
        const SDL_FRect p = st_.r(32, 44, 0, 0);
        ui_.text(ui_.ellipsize(sub, st_.r(0, 0, net_->online() ? 466 : 580, 0).w, rs), p.x, p.y, theme::kDim, rs);
        lobbyOnlineButton(st_.r(504, 40, 120, 15));  // internet host: Copy invite link
    }
    std::string tipTitle, tipBody;
    SDL_FRect tipAnchor{};
    // Players.
    const SDL_FRect pp = st_.r(20, 56, 400, 168);
    ui_.panel(pp);
    const float cols[] = {26, 140, 216, 280, 324, 372};
    {
        const char* heads[] = {"Player", "House", "Colour", "Team", "Position", "Ready"};
        for (int i = 0; i < 6; ++i) {
            const SDL_FRect h = st_.r(cols[i], 60, 0, 0);
            ui_.text(tr(heads[i]), h.x, h.y, theme::kDim, rs);
        }
    }
    const std::vector<std::string> teams = {"-", "1", "2", "3", "4"};
    const std::vector<int> seats = net::lobbySeats(L);  // a saved game: the saved player each row takes
    int humanIndex = 0;
    int removeRow = -1;
    for (int row = 0; row < static_cast<int>(L.players.size()); ++row) {
        const net::LobbyPlayer& p = L.players[static_cast<std::size_t>(row)];
        const float y = 74 + row * 18.0f;
        const bool mine = row == me;
        const bool hostEditsComputer = host && !p.human;
        if (mine) ui_.fill(st_.r(22, y - 1, 396, 18), Colour{255, 200, 120, 26});
        // Name.
        {
            const SDL_FRect n = st_.r(cols[0], y + 2, 0, 0);
            std::string name = p.name;
            if (row == 0) name += "  (" + std::string(tr("host")) + ")";
            const bool showFiles = p.human && set.contentHash != 0 && !set.loading();
            ui_.text(ui_.ellipsize(name, st_.r(0, 0, showFiles ? 80 : 110, 0).w, rs), n.x, n.y, p.human ? theme::kText : theme::kDim, rs);
            if (showFiles) {  // do this machine's files for the chosen map / mission match the host's?
                const char* label = "OK";
                Colour c{140, 220, 120, 255};
                switch (p.files) {
                case net::FilesState::Same: break;
                case net::FilesState::Missing: label = "Missing"; c = theme::kBad; break;
                case net::FilesState::Different: label = "Different"; c = theme::kBad; break;
                case net::FilesState::Unknown: label = "..."; c = theme::kDim; break;
                }
                // A file transfer from the host running for this row: its progress (the joiner's own row from its live state).
                net::XferState xs = p.xfer;
                int pct = p.xferPct;
                if (mine && lc) {
                    const NetConnect::Transfer xt = net_->transfer();
                    xs = xt.state;
                    pct = static_cast<int>(xt.progress * 100.0f);
                }
                const SDL_FRect badge = st_.r(96, y, 40, 16);
                const SDL_FPoint pointer{ui_.mouseX(), ui_.mouseY()};
                if (SDL_PointInRectFloat(&pointer, &badge)) {
                    tipAnchor = badge;
                    tipTitle = tr(label);
                    if (xs == net::XferState::Running && p.files != net::FilesState::Same)
                        tipBody = trf("Downloading files from the host: %d%%", std::clamp(pct, 0, 100));
                    else switch (p.files) {
                    case net::FilesState::Same: tipBody = tr("This player's files match the host's for this map or mission."); break;
                    case net::FilesState::Different: tipBody = tr("The files differ from the host's. The match may go out of sync."); break;
                    case net::FilesState::Missing: tipBody = tr("This player is missing files required by the selected map or mission."); break;
                    case net::FilesState::Unknown: tipBody = tr("Waiting for this player's file check."); break;
                    }
                }
                if (p.files != net::FilesState::Same && xs == net::XferState::Running) {
                    const SDL_FRect bar = st_.r(96, y + 3, 40, 11);
                    ui_.fill(bar, Colour{0, 0, 0, 170});
                    ui_.fill(SDL_FRect{bar.x, bar.y, bar.w * std::clamp(pct, 0, 100) / 100.0f, bar.h}, theme::kAccent);
                    ui_.outline(bar, Colour{0, 0, 0, 230}, 1);
                    ui_.text(std::to_string(std::clamp(pct, 0, 100)) + "%", bar.x + bar.w / 2, bar.y + (bar.h - ui_.textHeight(rs)) / 2, theme::kText, rs,
                             Align::Centre);
                } else {
                    const SDL_FRect f = st_.r(136, y + 2, 0, 0);
                    ui_.text(ui_.ellipsize(tr(label), st_.r(0, 0, 54, 0).w, rs), f.x, f.y, c, rs, Align::Right);
                }
            }
        }
        // What this row may change: its own row (a client: through LobbyClient), the host's computer rows.
        net::LobbyPlayer want = mine && lc ? lc->mine() : p;
        bool changed = false;
        auto cycle = [&](float x, float w, const std::string& label, bool editable, Colour c = theme::kText) -> bool {
            const SDL_FRect r = st_.r(x, y, w, 16);
            if (editable) return ui_.button(r, label, ButtonStyle::Normal, true);
            ui_.text(ui_.ellipsize(label, r.w, rs), r.x + 3 * s, r.y + (r.h - ui_.textHeight(rs)) / 2, c, rs);
            return false;
        };
        const bool sharedPartner = (coop || campaign) && p.human && humanIndex > 0;
        if (set.loading() && p.human) {
            // A saved game: the row takes one of the saved players' seats (its side, house and colour as saved).
            const int seat = seats[static_cast<std::size_t>(row)];
            const std::string label = seat >= 0 && seat < static_cast<int>(set.saveSeats.size())
                                          ? trf("Plays %s (side %d)", set.saveSeats[static_cast<std::size_t>(seat)].name.c_str(),
                                                set.saveSeats[static_cast<std::size_t>(seat)].side + 1)
                                          : std::string(tr("No seat left"));
            if (cycle(cols[1], 230, label, mine)) {
                const int n = static_cast<int>(set.saveSeats.size());
                for (int step = 1; step <= n; ++step) {
                    const int next = ((seat < 0 ? -1 : seat) + step) % n;
                    bool taken = !set.saveSeats[static_cast<std::size_t>(next)].human;
                    for (std::size_t i = 0; i < L.players.size(); ++i)
                        if (static_cast<int>(i) != row && seats[i] == next) taken = true;
                    if (!taken) {
                        want.seat = next;
                        break;
                    }
                }
                changed = true;
            }
        } else if (campaign && p.human && humanIndex == 1 && set.ownBase()) {
            // Own base: player 2 picks the house (Atreides / Harkonnen / Ordos) and the colour of the new side.
            // (a wide house cell and the colour where Team / Position would be: a mission has neither)
            if (!set.partnerHouseFree) want.house = game::coopDefaultHouse(set.missionHouse);  // rule: the mission's house
            else want.house = game::coopFreeHouse(want.house);
            if (cycle(cols[1], 134, trf("Own base - %s", tr(coopHouseName(want.house))), mine && set.partnerHouseFree, theme::kAccent)) {
                want.house = game::coopNextFreeHouse(want.house);  // free choice: any of the five, an enemy's too (told apart by colour)
                changed = true;
            }
            const SDL_FRect sw = st_.r(cols[3] + 2, y + 3, 10, 10);
            want.color = game::coopPartnerColour(set.usedColours, want.color);  // only colours no mission side shows
            ui_.fill(sw, rowSwatch(want));
            ui_.outline(sw, Colour{0, 0, 0, 255}, 1);
            if (mine && ui_.button(st_.r(cols[3] + 16, y, 24, 16), "...", ButtonStyle::Normal, true)) {  // the colour picker
                colourPicker_.open(net::rowRgb(want), want.customRgb ? -1 : want.color);
                lobbyColourPick_ = true;
            }
        } else if (campaign && p.human) {
            const bool ally = humanIndex == 1 && set.takeAlly();
            const std::string role = ally ? trf("Ally - %s", tr(houseName(set.allyHouse))) : trf("Mission side - %s", tr(houseName(set.missionHouse)));
            const SDL_FRect r = st_.r(cols[1], y + 2, 0, 0);
            ui_.text(role + (humanIndex > 0 && !ally ? std::string("  (") + tr("shared") + ")" : std::string()), r.x, r.y, theme::kAccent, rs);
        } else if (sharedPartner) {
            const SDL_FRect r = st_.r(cols[1], y + 2, 0, 0);
            ui_.text(tr("shares the host's base"), r.x, r.y, theme::kAccent, rs);
        } else {
            // House.
            if (!p.human) {
                cycle(cols[1], 70, tr("Random"), false, theme::kDim);
            } else if (cycle(cols[1], 70, want.house == 3 ? "Sardaukar" : tr(kHouseNames[std::clamp(want.house, 0, 2)]), mine)) {
                want.house = (want.house + 1) % 4;
                changed = true;
            }
            // Colour.
            if (p.human) {
                const SDL_FRect sw = st_.r(cols[2], y + 3, 10, 10);
                ui_.fill(sw, rowSwatch(want));
                ui_.outline(sw, Colour{0, 0, 0, 255}, 1);
                if (cycle(cols[2] + 12, 50, want.customRgb ? tr("Custom") : tr(colourName(want.color)), mine)) {  // opens the picker
                    colourPicker_.open(net::rowRgb(want), want.customRgb ? -1 : want.color);
                    lobbyColourPick_ = true;
                }
            } else {
                cycle(cols[2], 60, "-", false, theme::kDim);
            }
            // Team.
            if (cycle(cols[3], 42, teams[static_cast<std::size_t>(std::clamp(want.team, 0, 4))], mine || hostEditsComputer)) {
                want.team = (want.team + 1) % 5;
                changed = true;
            }
            // Start position.
            if (p.human) {
                const std::string sp = want.spawn < 0 ? std::string(tr("Random")) : std::to_string(want.spawn + 1);
                if (cycle(cols[4], 46, sp, mine)) {
                    int next = want.spawn;
                    for (int step = 0; step <= set.maxPlayers; ++step) {
                        next = next + 1 >= set.maxPlayers ? -1 : next + 1;
                        bool free = true;
                        for (std::size_t i = 0; i < L.players.size(); ++i)
                            if (static_cast<int>(i) != row && next >= 0 && L.players[i].spawn == next) free = false;
                        if (free) break;
                    }
                    want.spawn = next;
                    changed = true;
                }
            } else {
                cycle(cols[4], 46, "-", false, theme::kDim);
            }
        }
        // Ready.
        {
            const SDL_FRect r = st_.r(cols[5], y + 2, 0, 0);
            if (set.loading() && p.human && !p.haveSave) ui_.text(tr("No save"), r.x, r.y, theme::kBad, rs);
            else if (row == 0) ui_.text(tr("Host"), r.x, r.y, theme::kDim, rs);
            else if (!p.human)
                ui_.text(ui_.ellipsize(trf("AI: %s", tr(set.difficulty == 0 ? "Easy" : set.difficulty == 2 ? "Hard" : "Normal")), st_.r(0, 0, 29, 0).w, rs),
                         r.x, r.y, theme::kDim, rs);
            else ui_.text(p.ready ? tr("Ready") : "...", r.x, r.y, p.ready ? Colour{140, 220, 120, 255} : theme::kDim, rs);
        }
        if (host && row > 0 && ui_.button(st_.r(402, y, 14, 16), "x", ButtonStyle::Subtle)) removeRow = row;
        if (changed) {
            if (mine && lc) {
                lc->mine() = want;
                lc->changed();
            } else if (host) {
                net::LobbyPlayer& live = lh->edit().players[static_cast<std::size_t>(row)];
                live.house = want.house;
                live.color = want.color;
                live.customRgb = want.customRgb;
                live.team = want.team;
                live.spawn = want.spawn;
                live.seat = want.seat;
                lh->changed(false);
            }
        }
        if (p.human) ++humanIndex;
    }
    if (host && removeRow > 0) lh->removeRow(removeRow);
    if (!host && me >= 0 && me < static_cast<int>(L.players.size()) && !set.loading() && set.contentHash != 0) {
        // This player's own files do not match: say what to do (the host cannot start until they do).
        const net::FilesState f = L.players[static_cast<std::size_t>(me)].files;
        const NetConnect::Transfer xt = net_->transfer();
        const bool fake = xt.state == net::XferState::Running && f == net::FilesState::Same;  // (screenshots)
        if (f == net::FilesState::Missing || f == net::FilesState::Different || fake) {
            // The in-lobby file transfer (docs/multiplayer.md section 14): progress, "Get files from host", or why not.
            std::string msg;
            Colour mc = theme::kBad;
            const SDL_FRect area = st_.r(26, 190, 388, 32);
            if (xt.state == net::XferState::Running) {
                const SDL_FRect bar = st_.r(26, 192, 388, 10);
                ui_.fill(bar, Colour{0, 0, 0, 170});
                ui_.fill(SDL_FRect{bar.x, bar.y, bar.w * std::clamp(xt.progress, 0.0f, 1.0f), bar.h}, theme::kAccent);
                ui_.outline(bar, Colour{0, 0, 0, 230}, 1);
                const int pct = static_cast<int>(std::clamp(xt.progress, 0.0f, 1.0f) * 100.0f);
                const std::string t = xt.total ? trf("Getting the files from the host: %d%% (%.1f of %.1f MB)", pct, xt.done / 1048576.0, xt.total / 1048576.0)
                                               : trf("Getting the file list from the host...");
                ui_.text(ui_.ellipsize(t, area.w, rs), area.x, st_.r(0, 206, 0, 0).y, theme::kText, rs);
            } else if (xt.state == net::XferState::Done) {
                ui_.wrapped(tr("Files received. Checking them..."), area, theme::kDim, ts_);
            } else if (f == net::FilesState::Different && set.transfer != net::XferAvail::Offer) {
                msg = tr("Your files differ from the host's. You can play, but the game may go out of sync.");
            } else if (xt.state == net::XferState::MissingOriginal || (set.transfer == net::XferAvail::Nothing && set.contentHash != 0)) {
                msg = tr("Missing original game data: install the game data");
            } else if (set.transfer == net::XferAvail::Offer) {
                const bool failed = xt.state == net::XferState::Failed;
                if (failed) msg = trf("The file transfer failed: %s", trNet(xt.error).c_str());
                else msg = trf(campaign ? "The host can send you this mission's community files (%.1f MB)." : "The host can send you this map's community files (%.1f MB).",
                               set.transferBytes / 1048576.0);
                mc = failed ? theme::kBad : theme::kText;
                if (ui_.button(st_.r(294, 204, 120, 17), tr(failed ? "Try again" : "Get files from host"), ButtonStyle::Primary, net_->canRequestFiles()))
                    net_->requestFiles(SDL_GetTicks());
                ui_.wrapped(msg, st_.r(26, 190, 262, 32), mc, ts_);
                msg.clear();
            } else {
                msg = f == net::FilesState::Missing
                          ? std::string(tr(campaign ? "You do not have the files of this mission. Install the same community content as the host."
                                                    : "You do not have the files of this map. Install the same community content as the host."))
                          : std::string(tr(campaign ? "Your files for this mission differ from the host's. You both need the same version."
                                                    : "Your files for this map differ from the host's. You both need the same version."));
            }
            if (!msg.empty()) ui_.wrapped(msg, st_.r(26, 196, 388, 26), mc, ts_);
        }
    }
    if (host && !campaign && !set.loading()) {
        int computers = 0, humans = 0;
        for (const auto& p : L.players) (p.human ? humans : computers)++;
        const int sides = (coop ? 1 : humans) + computers;
        if (ui_.button(st_.r(26, 204, 120, 16), std::string("+ ") + tr("Computer player"), ButtonStyle::Normal,
                       sides < set.maxPlayers && static_cast<int>(L.players.size()) < net::kLobbyMaxRows))
            lh->addComputer();
    }
    // Chat.
    const SDL_FRect cp = st_.r(20, 230, 400, 128);
    ui_.panel(cp);
    {
        const float lh2 = ui_.textHeight(rs) + 2 * rs;
        const SDL_FRect area = st_.r(26, 234, 388, 98);
        const int fit = std::max(1, static_cast<int>(area.h / lh2));
        const int n = static_cast<int>(L.chat.size());
        float y = area.y + area.h - std::min(fit, n) * lh2;
        for (int i = std::max(0, n - fit); i < n; ++i) {
            const auto& c = L.chat[static_cast<std::size_t>(i)];
            const float nw = ui_.text(c.name + ":", area.x, y, theme::kAccent, rs);
            (void)nw;
            const float x2 = area.x + ui_.textWidth(c.name + ": ", rs);
            ui_.text(ui_.ellipsize(c.text, area.x + area.w - x2, rs), x2, y, theme::kText, rs);
            y += lh2;
        }
        if (n == 0) ui_.text(tr("Chat: click the line below, type, Enter sends."), area.x, area.y, theme::kDim, rs);
        if (textField(st_.r(26, 336, 388, 18), tr("Say"), mpChat_, 10, 120, true) && !mpChat_.empty()) {
            if (host) lh->say(mpChat_);
            else lc->say(mpChat_);
            mpChat_.clear();
        }
    }
    // Map preview + the rules (the host edits, the others read).
    const SDL_FRect rp = st_.r(428, 56, 196, 302);
    ui_.panel(rp);
    {
        const SDL_FRect pv = st_.r(434, 60, 184, 92);
        ui_.fill(pv, Colour{0, 0, 0, 170});
        mpPreview(campaign ? set.mission : set.map, campaign);
        preview_.draw({pv.x + 2, pv.y + 2, pv.w - 4, pv.h - 4});
        ui_.outline(pv, Colour{0, 0, 0, 220});
    }
    {
        const SDL_FRect view = st_.r(432, 156, 186, 198);
        const int rowsN = (campaign ? 13 : 16) + 6;
        const float contentH = std::max(rowsN * 18.0f, lobbyRulesH_);
        float y = (ui_.beginScroll(view, lobbyRulesScroll_, contentH * st_.s, 4 * st_.s) - st_.y) / st_.s;
        const float y0 = y;
        net::LobbySettings edit = set;
        bool changed = false, resetReady = true;
        const bool editable = host && !set.loading();  // (a saved game keeps its own rules)
        bool gameChanged = false;                      // the host picked another game: this frame's copy is stale
        auto row = [&](const char* label, int& idx, const std::vector<std::string>& opts, const char* help) {
            const SDL_FRect r = st_.r(434, y, 176, 17);
            y += 18;
            const SDL_FPoint pointer{ui_.mouseX(), ui_.mouseY()};
            if (SDL_PointInRectFloat(&pointer, &view) && SDL_PointInRectFloat(&pointer, &r)) {
                tipAnchor = r;
                tipTitle = tr(label);
                tipBody = tr(help);
            }
            if (editable) {
                if (ui_.choice(r, tr(label), idx, opts)) changed = true;
                return;
            }
            ui_.text(ui_.ellipsize(tr(label), r.w * 0.58f, rs), r.x + 4 * s, r.y + (r.h - ui_.textHeight(rs)) / 2, theme::kDim, rs);
            const std::string v = idx >= 0 && idx < static_cast<int>(opts.size()) ? opts[static_cast<std::size_t>(idx)] : "?";
            ui_.text(ui_.ellipsize(v, r.w * 0.42f, rs), r.x + r.w - 4 * s, r.y + (r.h - ui_.textHeight(rs)) / 2, theme::kText, rs, Align::Right);
        };
        auto flag = [&](const char* label, std::uint32_t bit, const char* off, const char* on, const char* help) {
            int v = (edit.rules & bit) ? 1 : 0;
            row(label, v, {tr(off), tr(on)}, help);
            edit.rules = v ? (edit.rules | bit) : (edit.rules & ~bit);
        };
        // The game: new, or a saved multiplayer game to resume (the host picks; everybody needs the same save).
        if (host) {
            if (mpSaves_.empty() || SDL_GetTicks() - mpSavesAt_ > 3000) {
                mpSaves_ = listMpSaves();
                mpSavesAt_ = SDL_GetTicks();
            }
            std::vector<std::string> games = {tr("New game")};
            int gsel = 0;
            for (std::size_t i = 0; i < mpSaves_.size(); ++i) {
                const MpSaveEntry& e = mpSaves_[i];
                games.push_back(e.valid ? trf("%s (tick %u)", (e.meta.name.empty() ? e.file : e.meta.name).c_str(), e.start.startTick) : e.file);
                if (set.loading() && e.valid && e.contentHash == set.saveHash) gsel = static_cast<int>(i) + 1;
            }
            const SDL_FRect r = st_.r(434, y, 176, 17);
            y += 18;
            int pick = gsel;
            if (ui_.choice(r, tr("Game"), pick, games) && pick != gsel) {
                std::string err;
                if (pick == 0) net_->hostLoad("", err);
                else if (!mpSaves_[static_cast<std::size_t>(pick - 1)].valid || !net_->hostLoad(mpSaves_[static_cast<std::size_t>(pick - 1)].path, err))
                    showNotice(trf("Cannot load that saved game: %s", err.c_str()));
                gameChanged = true;
            }
        }
        if (set.loading()) {
            const std::string t = trf("Saved game: %s, tick %u", set.saveTitle.c_str(), set.saveTick);
            const SDL_FRect wr = st_.r(436, y, 172, 200);
            const float hgt = ui_.wrapped(t, wr, theme::kAccent, ts_, 0, false);
            ui_.wrapped(t, SDL_FRect{wr.x, wr.y, wr.w, hgt + 2}, theme::kAccent, ts_);
            y += hgt / st_.s + 4;
        }
        if (campaign) {
            const auto& missions = mpMissions();
            int sel = 0;
            for (std::size_t i = 0; i < missions.size(); ++i)
                if (missions[i].map == set.mission) sel = static_cast<int>(i);
            if (!missions.empty()) {
                const int before = sel;
                const float rowY = y;
                {  // the host opens the chooser (a long grouped list), the others see the name ("Atreides 1a"; the full name is in the tooltip)
                    const std::string cur = shortMissionTitle(missions[static_cast<std::size_t>(sel)].title);
                    const SDL_FRect r = st_.r(434, y, 176, 17);
                    y += 18;
                    if (editable) {
                        if (ui_.button(r, ui_.ellipsize(std::string(tr("Mission")) + ": " + cur, r.w - 8 * s, rs))) {
                            lobbyPicker_ = 2;
                            lobbyPickerSel_ = sel;
                            lobbyPickerScroll_ = 0;
                        }
                    } else {
                        ui_.text(ui_.ellipsize(tr("Mission"), r.w * 0.3f, rs), r.x + 4 * s, r.y + (r.h - ui_.textHeight(rs)) / 2, theme::kDim, rs);
                        ui_.text(ui_.ellipsize(cur, r.w * 0.68f, rs), r.x + r.w - 4 * s, r.y + (r.h - ui_.textHeight(rs)) / 2, theme::kText, rs, Align::Right);
                    }
                }
                {  // local only: opens the briefing (and its cutscene) for this player alone
                    const SDL_FRect br = st_.r(434, y, 176, 17);
                    y += 18;
                    if (ui_.button(br, tr("Briefing"))) {
                        lobbyBriefing_ = true;
                        lobbyBriefScroll_ = 0;
                    }
                }
                {  // hover tooltip: the full name and the start of the briefing
                    const SDL_FRect rr = st_.r(434, rowY, 176, 17);
                    if (ui_.mouseX() >= rr.x && ui_.mouseX() < rr.x + rr.w && ui_.mouseY() >= rr.y && ui_.mouseY() < rr.y + rr.h &&
                        ui_.mouseY() >= view.y && ui_.mouseY() < view.y + view.h) {
                        const std::string& map = missions[static_cast<std::size_t>(sel)].map;
                        tipTitle = missions[static_cast<std::size_t>(sel)].title;
                        tipBody.clear();
                        auto scan = [&](const MissionInfo& mi) {
                            if (!tipBody.empty() || mi.map != map) return;
                            if (!mi.name.empty()) tipTitle = mi.name;
                            tipBody = mi.briefing;
                        };
                        for (const auto& h : catalog_.campaign) for (const MissionInfo& mi : h) scan(mi);
                        for (const MissionInfo& mi : catalog_.custom) scan(mi);
                        tipAnchor = rr;
                    }
                }
                if (editable && sel != before) {
                    mpMissionSel_ = sel;
                    mpMissionInto(edit, sel);
                }
            }
            int diff = std::clamp(edit.difficulty, 0, 2);
            row("Difficulty", diff, {tr("Easy"), tr("Normal"), tr("Hard")}, "Sets the difficulty of this campaign mission.");
            edit.difficulty = diff;
            {
                int brief = edit.briefing ? 1 : 0;
                row("Briefing before the mission", brief, {tr("Off"), tr("On")}, "Show the mission objectives before play begins.");
                edit.briefing = brief == 1;
                int cut = static_cast<int>(edit.cutscenes);
                row("Cutscenes", cut, {tr("Off"), tr("Each player"), tr("Together")}, "Choose whether players watch the cutscenes separately or together.");
                edit.cutscenes = static_cast<game::CoopCutscenes>(std::clamp(cut, 0, 2));
                if (edit.ownBase()) {  // host rule: the partner plays the mission's house or any of the three
                    int ph = edit.partnerHouseFree ? 1 : 0;
                    row("Partner house", ph, {tr("Mission"), tr("Free choice")}, "Use the house from the mission or let the partner choose.");
                    edit.partnerHouseFree = ph == 1;
                }
            }
            // The co-op mode: three choices; a mode the mission does not offer is greyed with the reason.
            {
                const SDL_FRect h = st_.r(434, y, 176, 17);
                ui_.text(tr("Co-op mode"), h.x + 4 * s, h.y + (h.h - ui_.textHeight(rs)) / 2, theme::kDim, rs);
                y += 18;
                for (int k = 0; k < game::kCoopModes; ++k) {
                    const auto m = static_cast<game::CoopMode>(k);
                    const bool offered = edit.coopOffers(m), chosen = edit.coopMode == m;
                    const SDL_FRect r = st_.r(440, y, 170, 17);
                    y += 18;
                    if (editable) {
                        if (ui_.button(r, coopModeLabel(edit, m), chosen ? ButtonStyle::Primary : ButtonStyle::Normal, offered) && offered && !chosen) {
                            edit.coopMode = m;
                            changed = true;
                        }
                    } else {
                        ui_.text(ui_.ellipsize((chosen ? "> " : "  ") + coopModeLabel(edit, m), r.w, rs), r.x + 4 * s,
                                 r.y + (r.h - ui_.textHeight(rs)) / 2, offered ? (chosen ? theme::kAccent : theme::kText) : theme::kDim, rs);
                    }
                    if (!offered) {
                        const std::string why = coopReasonTr(edit, m);
                        const SDL_FRect wr = st_.r(444, y, 166, 200);
                        const float hgt = ui_.wrapped(why, wr, theme::kDim, ts_, 0, false);
                        ui_.wrapped(why, SDL_FRect{wr.x, wr.y, wr.w, hgt + 2}, Colour{150, 130, 110, 255}, ts_);
                        y += hgt / st_.s + 3;
                    }
                }
            }
        } else {
            const auto& maps = mpMaps();
            int sel = -1;
            for (std::size_t i = 0; i < maps.size(); ++i)
                if (maps[i].file == set.map) sel = static_cast<int>(i);
            {
                std::string cur = sel >= 0 ? maps[static_cast<std::size_t>(sel)].name : set.mapTitle;
                if (cur.empty()) cur = set.map;
                const bool comm = sel >= 0 && maps[static_cast<std::size_t>(sel)].community;
                const SDL_FRect r = st_.r(434, y, 176, 17);
                y += 18;
                if (editable) {
                    if (ui_.button(r, ui_.ellipsize(std::string(tr("Map")) + ": " + cur, r.w - 8 * s, rs))) {
                        lobbyPicker_ = 1;
                        lobbyPickerSel_ = std::max(0, sel);
                        lobbyPickerScroll_ = 0;
                    }
                } else {
                    ui_.text(ui_.ellipsize(tr("Map"), r.w * 0.2f, rs), r.x + 4 * s, r.y + (r.h - ui_.textHeight(rs)) / 2, theme::kDim, rs);
                    ui_.text(ui_.ellipsize(cur, r.w * 0.76f, rs), r.x + r.w - 4 * s, r.y + (r.h - ui_.textHeight(rs)) / 2, theme::kText, rs, Align::Right);
                }
                if (comm) {
                    ui_.text(tr("Community map"), r.x + 4 * s, y + 0, theme::kDim, ts_);
                    y += 12;
                }
            }
            std::vector<std::string> credits;
            for (int c : kMpCredits) credits.push_back(std::to_string(c));
            int ci = indexOf(kMpCredits, static_cast<int>(edit.credits), 2);
            row("Starting credits", ci, credits, "Credits each side can spend at the start.");
            edit.credits = static_cast<std::uint32_t>(kMpCredits[static_cast<std::size_t>(ci)]);
            int tech = std::clamp(edit.techLevel, 1, 7) - 1;
            row("Tech level", tech, {"1", "2", "3", "4", "5", "6", "7"}, "Higher levels allow more advanced units and buildings.");
            edit.techLevel = tech + 1;
            int units = indexOf(kMpUnits, edit.unitCount, 3);
            row("Starting units", units, {tr("MCV only"), trf("MCV + %d", 3), trf("MCV + %d", 5), trf("MCV + %d", 10)}, "Choose how many units accompany each starting MCV.");
            edit.unitCount = kMpUnits[static_cast<std::size_t>(units)];
            int worms = std::clamp(edit.worms, 0, 3);
            row("Worms", worms, {tr("Off"), tr("Low"), tr("Medium"), tr("High")}, "Controls sandworm activity on the map.");
            edit.worms = worms;
            int crates = edit.crates ? 1 : 0;
            row("Crates", crates, {tr("Off"), tr("On")}, "Allow collectible crates to appear on the map.");
            edit.crates = crates == 1;
            int diff = std::clamp(edit.difficulty, 0, 2);
            row("AI difficulty", diff, {tr("Easy"), tr("Normal"), tr("Hard")}, "Sets the difficulty of computer-controlled opponents.");
            edit.difficulty = diff;
        }
        int speed = indexOf(kMpSpeeds, edit.gameSpeed, 3);
        row("Game speed", speed, {tr("Slow"), tr("Normal"), tr("Fast"), tr("Fastest")}, "Controls how fast the simulation runs for everyone.");
        edit.gameSpeed = kMpSpeeds[static_cast<std::size_t>(speed)];
        flag("Unit movement", game::mp_rules::kModernMovement, "Original", "Modern", "Choose original or modern pathfinding for ground units.");
        flag("Rally points", game::mp_rules::kRallyPoints, "Off", "On", "Let factories send new units to a chosen destination.");
        flag("Dynamic fog of war", game::mp_rules::kDynamicFog, "Off", "On", "When your troops leave, explored terrain stays on the map but enemy movements go out of sight.");
        flag("Extended queue", game::mp_rules::kExtendedQueue, "Off", "On", "Queue several units or repeat production continuously.");
        flag("Attack-move", game::mp_rules::kAttackMove, "Off", "On", "Let units engage enemies on the way to their destination.");
        flag("Patrol", game::mp_rules::kPatrol, "Off", "On", "Let units attack-move back and forth between two points (W). Needs attack-move.");
        flag("Veterancy", game::mp_rules::kVeterancy, "Off", "On", "Units that score kills gain ranks: more damage, less damage taken; elite units repair themselves.");
        flag("Build plans", game::mp_rules::kBuildPlans, "Off", "On", "Mark where a building in production goes, and drag walls into lines the yard builds one by one.");
        flag("Unit limit", game::mp_rules::kUnlimitedUnits, "Original", "Unlimited", "Keep or remove the original unit cap.");
        // Pausing: without the tactical pause the shared pause (anyone, the game stops, no orders); with it the host
        // sets who may pause, how long a pause may last and whether orders may be given while paused.
        flag("Tactical pause", game::mp_rules::kTacticalPause, "Off", "On", "Enable shared rules for pausing and giving orders during a pause.");
        int pauses = indexOf(kMpPauses, edit.pauses, 2);
        row("Pauses per player", pauses, {"0", "1", "3", "5", tr("Unlimited")}, "Number of pauses each player may use during the match.");
        edit.pauses = kMpPauses[static_cast<std::size_t>(pauses)];
        if (edit.rules & game::mp_rules::kTacticalPause) {
            int who = edit.pauseWho == game::PauseWho::Consent ? 1 : 0;
            row("Who may pause", who, {tr("Anyone"), tr("With consent")}, "Allow one player to pause immediately or require consent.");
            edit.pauseWho = who ? game::PauseWho::Consent : game::PauseWho::Anyone;
            int longest = indexOf(kMpPauseMax, edit.pauseMaxSec, 0);
            row("Longest pause", longest, {tr("No limit"), trf("%d s", 30), trf("%d s", 60)}, "Resume automatically after the selected time.");
            edit.pauseMaxSec = kMpPauseMax[static_cast<std::size_t>(longest)];
            int orders = edit.pauseOrders ? 1 : 0;
            row("Orders while paused", orders, {tr("Not allowed"), tr("Allowed")}, "Allow players to issue orders that take effect when play resumes.");
            edit.pauseOrders = orders == 1;
        }
        {  // render only: every player sees the same time of day (the Cycle from a chosen start), else their own setting
            int sync = edit.dayNight != game::kDayNightOff ? 1 : 0;
            row("Sync day/night", sync, {tr("Off"), tr("On")}, "Show the same day and night cycle to every player.");
            if (sync == 0) {
                edit.dayNight = game::kDayNightOff;
            } else {
                int start = std::clamp(int(edit.dayNight), int(game::kDayNightDay), int(game::kDayNightDawn)) - 1;
                row("Start time", start, {tr("Day"), tr("Dusk"), tr("Night"), tr("Dawn")}, "Choose the starting phase of the shared day and night cycle.");
                edit.dayNight = static_cast<std::uint8_t>(start + 1);
            }
        }
        int leaver = edit.leaverAi ? 0 : 1;
        row("A leaver's side", leaver, {tr("Computer"), tr("Stays idle")}, "Choose who takes control when a player leaves.");
        edit.leaverAi = leaver == 0;
        {  // the in-lobby file transfer: joiners missing the community files get them without a click
            int autoSend = edit.autoSendFiles ? 1 : 0;
            const bool before = changed;
            row("Send missing files automatically", autoSend, {tr("Off"), tr("On")}, "Send available community map files to players who need them.");
            if (changed && !before) resetReady = false;  // (not a game rule)
            edit.autoSendFiles = autoSend == 1;
        }
        lobbyRulesH_ = y - y0 + 4;
        ui_.endScroll();
        if (!tipTitle.empty()) {  // drawn over everything, left of the rules panel
            const float tw = 230 * s;
            const float ln = ui_.textHeight(ts_) + 3 * ts_;
            std::string body = tipBody;
            if (body.size() > 420) {  // the start only: cut at a word
                body.resize(420);
                if (const auto sp = body.rfind(' '); sp != std::string::npos) body.resize(sp);
                body += "...";
            }
            const float inner = tw - 16 * s;
            const float th = ui_.wrapped(tipTitle, {0, 0, inner, 1000}, theme::kAccent, ts_, 0, false);
            const float bh = body.empty() ? 0 : ui_.wrapped(body, {0, 0, inner, 1000}, theme::kText, ts_, 0, false);
            const float maxBody = ln * 6;  // a few lines
            const float shownBody = std::min(bh, maxBody);
            const float h = th + (body.empty() ? 0 : 6 * s) + shownBody + 14 * s;
            SDL_FRect box{rp.x - tw - 6 * s, std::max(tipAnchor.y, rp.y), tw, h};
            if (box.y + box.h > st_.r(0, 360, 0, 0).y) box.y = st_.r(0, 360, 0, 0).y - box.h;
            ui_.panel(box);
            ui_.outline(box, theme::kAccent, 1);
            ui_.wrapped(tipTitle, {box.x + 8 * s, box.y + 7 * s, inner, th}, theme::kAccent, ts_);
            if (!body.empty()) ui_.wrapped(body, {box.x + 8 * s, box.y + 7 * s + th + 6 * s, inner, shownBody}, theme::kText, ts_);
        }
        if (editable && changed && !gameChanged) {
            lh->edit().set = edit;
            // Fewer start positions: computer rows over the limit go, start positions past it reset.
            auto& rows = lh->edit().players;
            for (auto& p : rows)
                if (p.spawn >= edit.maxPlayers) p.spawn = -1;
            if (!campaign) {
                int humans = 0;
                for (const auto& p : rows) humans += p.human;
                while (static_cast<int>(rows.size()) > (coop ? edit.maxPlayers - 1 + humans : edit.maxPlayers) && !rows.back().human) {
                    rows.pop_back();
                }
            }
            lh->changed(resetReady);
            if (campaign) settings_.skirmishDifficulty = edit.difficulty;
            else {
                settings_.skirmishCredits = static_cast<int>(edit.credits);
                settings_.skirmishTech = edit.techLevel;
                settings_.skirmishUnits = edit.unitCount;
                settings_.skirmishWorms = edit.worms;
                settings_.skirmishCrates = edit.crates;
                settings_.skirmishDifficulty = edit.difficulty;
            }
        }
    }
    // Leave / Ready / Start.
    std::string blocker = net::lobbyBlocker(L);
    {
        net::FilesState what = net::FilesState::Same;
        const int prow = set.loading() ? -1 : net::firstFilesProblem(L, &what);
        if (prow >= 0 && !blocker.empty() && blocker.find(L.players[static_cast<std::size_t>(prow)].name) != std::string::npos) {
            const char* name = L.players[static_cast<std::size_t>(prow)].name.c_str();
            blocker = what == net::FilesState::Missing
                          ? trf(campaign ? "%s does not have the files of this mission" : "%s does not have the files of this map", name)
                          : trf("Checking %s's files...", name);
        }
    }
    if (ui_.button(st_.r(20, 367, 100, 22), tr("Leave")) || (ui_.takeBack() && editField_ < 0)) {
        stopTextInput();
        net_->leave();
        net_.reset();
        for (auto& p : previewNet_) p.reset();
        open(MenuPage::Multiplayer);
        return res;
    }
    if (host) {
        if (!blocker.empty()) ui_.text(ui_.ellipsize(blocker, st_.r(0, 0, 380, 0).w, rs), st_.r(130, 372, 0, 0).x, st_.r(0, 372, 0, 0).y, theme::kDim, rs);
        if (ui_.button(st_.r(520, 367, 104, 22), tr("Start game"), ButtonStyle::Primary, blocker.empty())) {
            stopTextInput();
            if (campaign && set.briefing && !set.loading()) {
                lh->beginBriefing();  // everybody reads the briefing first; the game starts when all are done (pollNet)
                lobbyBriefScroll_ = 0;
            } else if (campaign && !set.loading() && lh->beginMovies()) {
                // Cutscenes: Together without a briefing: the intro movie plays for everybody (lobbyMoviePage), then the start
            } else if (!net_->hostStart(dataDir_)) {
                showNotice(blocker.empty() ? std::string(tr("The game could not start")) : blocker);
            }
        }
    } else {
        const bool ready = me >= 0 && lc->mine().ready;
        ui_.text(ui_.ellipsize(ready ? std::string(tr("Waiting for the host to start the game...")) : std::string(tr("Press Ready when you are set.")),
                               st_.r(0, 0, 380, 0).w, rs),
                 st_.r(130, 372, 0, 0).x, st_.r(0, 372, 0, 0).y, theme::kDim, rs);
        if (ui_.button(st_.r(520, 367, 104, 22), ready ? tr("Not ready") : tr("Ready"), ready ? ButtonStyle::Normal : ButtonStyle::Primary, me >= 0)) {
            lc->mine().ready = !ready;
            lc->changed();
        }
    }
    return res;
}

// --- screenshots: --menu-page multiplayer[-join|-mission] / lobby[-client] ---------------------

bool Menu::openMultiplayerPreview(const std::string& name) {
    if (name == "mp-result") {  // the result page of a made-up 3-player game
        game::MpStart m;
        m.map = "4PLAY1.MAP";
        m.players = {{"Desert Fox", true, 0, 0, 0, 0, -1, 0}, {"Sandrider", true, 1, 1, 1, 0, -1, 1}, {"Computer", false, -1, 2, 2, 0, -1, -1}};
        m.rules = game::mp_rules::kRallyPoints | game::mp_rules::kAttackMove | game::mp_rules::kTacticalPause;
        m.pauseWho = game::PauseWho::Consent;
        m.pauseMaxSec = 60;
        mpResult_.start.mp = m;
        mpResult_.start.map = m.map;
        mpResult_.won = true;
        mpResult_.ended = true;
        for (int i = 0; i < 3; ++i) {
            game::ScoreSide& sc = mpResult_.score.sides[static_cast<std::size_t>(i)];
            sc.participates = true;
            sc.house = i;
            sc.colour = i;
            sc.unitsKilled = 40 - 11 * i;
            sc.unitsLost = 12 + 7 * i;
            sc.buildingsKilled = 9 - 3 * i;
            sc.buildingsLost = 2 + 3 * i;
            sc.spiceHarvested = 21000 - 5500 * i;
        }
        page_ = MenuPage::MpResult;
        return true;
    }
    if (name == "multiplayer" || name == "multiplayer-join" || name == "multiplayer-mission" || name == "multiplayer-replays" ||
        name == "multiplayer-internet") {
        mpTab_ = name == "multiplayer-join" ? 1 : name == "multiplayer-replays" ? 2 : name == "multiplayer-internet" ? 3 : 0;
        if (mpTab_ == 3) prefetchOnlineList();  // (one frame: wait for the list / the timeout first)
        if (name == "multiplayer-mission") settings_.mpMode = 2;
        open(MenuPage::Multiplayer);
        return true;
    }
    if (name == "lobby-briefing") {  // the co-op lobby's local Briefing overlay
        if (!openMultiplayerPreview("lobby-mission")) return false;
        lobbyBriefing_ = true;
        return true;
    }
    if (name == "lobby-briefing-phase") {  // the synchronized briefing: the host pressed Start, the guest is still reading
        if (!openMultiplayerPreview("lobby-mission")) return false;
        if (net_ && net_->lobbyHost()) {
            net_->lobbyHost()->beginBriefing();
            net_->lobbyHost()->hostBriefed();
        }
        return true;
    }
    if (name == "lobby-colour" || name == "lobby-colour-taken") {  // the free colour picker over a versus lobby (a taken colour: the note)
        if (!openMultiplayerPreview("lobby")) return false;
        colourPicker_.open(name == "lobby-colour" ? 0xC0A030 : 0xDA5046, -1);
        if (name == "lobby-colour" && std::getenv("D2K_PICKER_PRESET")) colourPicker_.open(formats::presetRgb(2), 2);
        lobbyColourPick_ = true;
        return true;
    }
    if (name == "lobby-custom") {  // the lobby with the host's free colour picked
        if (!openMultiplayerPreview("lobby")) return false;
        if (net::LobbyHost* lh = net_ ? net_->lobbyHost() : nullptr) {
            lh->edit().players[0].customRgb = 0xC0A030;
            lh->edit().players[0].color = formats::nearestPreset(0xC0A030);
            lh->changed(false);
        }
        return true;
    }
    if (name == "lobby-online") return openOnlineLobbyPreview();  // menu_internet.cpp (needs --server)
    if (name != "lobby" && name != "lobby-client" && name != "lobby-coop" && name != "lobby-mission" && name != "lobby-own" && name != "lobby-shared" &&
        name != "lobby-pause" && name != "lobby-files" && name != "lobby-files-client" && name != "lobby-picker" && name != "lobby-picker-missions" &&
        name != "lobby-community" && name != "lobby-transfer" && name != "lobby-transfer-client" && name != "lobby-transfer-offer")
        return false;
    // A real lobby over 127.0.0.1: a host and a client in this process, polled until the client is in.
    net::LobbySettings set;
    const bool missionPage = name == "lobby-mission" || name == "lobby-own" || name == "lobby-shared" || name == "lobby-community" ||
                             name == "lobby-picker-missions";
    set.mode = name == "lobby-coop" ? net::LobbyMode::CoopSkirmish : missionPage ? net::LobbyMode::CoopCampaign : net::LobbyMode::Versus;
    if (set.mode == net::LobbyMode::CoopCampaign) {
        // lobby-mission: A4V1 with the ally; lobby-own: O7V1 with an own base; lobby-shared: A1V1 (shared only, reasons shown).
        std::string want = name == "lobby-own" ? "O7V1.MAP" : name == "lobby-shared" ? "A1V1.MAP" : "A4V1.MAP";
        if (name == "lobby-community" || name == "lobby-picker-missions") {  // the first community mission the catalog has
            for (const auto& m : mpMissions())
                if (m.group.rfind(tr("Community"), 0) == 0) {
                    want = m.map;
                    break;
                }
        }
        const auto& missions = mpMissions();
        int idx = 0;
        for (std::size_t i = 0; i < missions.size(); ++i)
            if (missions[i].map == want) idx = static_cast<int>(i);
        mpMissionInto(set, idx);
        if (name == "lobby-mission") set.coopMode = set.allySide >= 0 ? game::CoopMode::Ally : game::CoopMode::Shared;
    } else {
        int idx = 0;
        for (std::size_t i = 0; i < mpMaps().size(); ++i)
            if (mpMaps()[i].stem == "4PLAY1") idx = static_cast<int>(i);
        mpMapInto(set, idx);
    }
    set.rules = game::mp_rules::kRallyPoints | game::mp_rules::kAttackMove | game::mp_rules::kTacticalPause;
    if (name == "lobby-pause") {  // the pause rule group, scrolled into view
        set.pauseWho = game::PauseWho::Consent;
        set.pauseMaxSec = 30;
        set.pauses = game::kUnlimitedPauses;
        set.dayNight = game::kDayNightDusk;  // (the "Sync day/night" rows below the pause group)
        lobbyRulesScroll_ = 1000;
    }
    net::LobbyPlayer me;
    me.name = "Desert Fox";
    me.color = 0;
    std::string err;
    const std::uint64_t rules = mpRulesHash(dataDir_);
    auto hostConn = NetConnect::host(set, me, 47190, rules, err);
    if (!hostConn) {
        SDL_Log("lobby preview: %s", err.c_str());
        return false;
    }
    hostConn->attachContent(dataDir_);
    auto joinConn = NetConnect::join("127.0.0.1:47190", "Sandrider", rules, SDL_GetTicks(), err);
    if (!joinConn) return false;
    joinConn->attachContent(dataDir_);
    if (set.mode != net::LobbyMode::CoopCampaign) hostConn->lobbyHost()->addComputer();
    for (int i = 0; i < 400; ++i) {
        const std::uint64_t now = SDL_GetTicks();
        hostConn->poll(now);
        joinConn->poll(now);
        if (joinConn->inLobby() && i == 60) {
            joinConn->lobbyClient()->mine().house = 1;
            joinConn->lobbyClient()->mine().team = set.mode == net::LobbyMode::Versus ? 2 : 0;
            joinConn->lobbyClient()->mine().ready = true;
            joinConn->lobbyClient()->changed();
            joinConn->lobbyClient()->say("Ready when you are.");
            hostConn->lobbyHost()->say("Welcome! Allied or not?");
        }
        if (i > 140) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const bool xferPage = name == "lobby-transfer" || name == "lobby-transfer-client";
    if (name == "lobby-transfer-offer") {  // the joiner is offered the host's files ("Get files from host"; a fake offer)
        net::LobbySettings& hs = hostConn->lobbyHost()->edit().set;
        hs.transfer = net::XferAvail::Offer;
        hs.transferBytes = 3495252;
        hs.autoSendFiles = false;
        hostConn->lobbyHost()->changed(false);
    }
    if (name == "lobby-files" || name == "lobby-files-client" || xferPage || name == "lobby-transfer-offer") {  // the joiner's files differ from the host's
        joinConn->lobbyClient()->setContentResolver([](const net::LobbySettings&) { return std::uint64_t{0x1234}; });
        if (xferPage) {  // a file transfer from the host in progress (a fake state: no community map needed)
            NetConnect::Transfer t;
            t.state = net::XferState::Running;
            t.progress = 0.42f;
            t.done = 1468006;
            t.total = 3495252;
            joinConn->setFakeTransfer(t);
        }
        for (int i = 0; i < 120; ++i) {
            const std::uint64_t now = SDL_GetTicks();
            hostConn->poll(now);
            joinConn->poll(now);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    if (name == "lobby-picker") lobbyPicker_ = 1;
    if (name == "lobby-picker-missions") lobbyPicker_ = 2;
    if (name == "lobby-client" || name == "lobby-files-client" || name == "lobby-transfer-client" || name == "lobby-transfer-offer") {
        net_ = std::move(joinConn);
        previewNet_[0] = std::move(hostConn);
    } else {
        net_ = std::move(hostConn);
        previewNet_[0] = std::move(joinConn);
    }
    open(MenuPage::Lobby);
    return true;
}

}  // namespace d2k::platform
