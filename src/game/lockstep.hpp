#pragma once
// Multiplayer building blocks in the model (docs/multiplayer.md) - pure, deterministic, no
// network and no SDL: the order stream of a lockstep game (stamped orders in a canonical order,
// their wire encoding), the game start every peer builds the same World from, and the sync
// hash schedule. The network layer (src/net, Phase B) only moves what these produce.

#include "game/save_check.hpp"
#include "game/savegame.hpp"
#include "game/world.hpp"

#include <array>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <vector>

namespace d2k::game {

// Version of the start description + order encoding; peers with another one cannot play together.
inline constexpr std::uint32_t kMpProtocol = 15;  // 2: campaign co-op fields, pauses, leaver policy (Phase C); 3: co-op modes (own base);
                                                // 4: adaptive delay, pause configuration, resumed saves (startTick, absent players)
                                                // 5: co-op briefing phase (LobbyState::briefPhase, LobbyPlayer::briefDone, LobbySettings::briefing)
                                                // 6: content fingerprints in the lobby (LobbySettings::contentHash, LobbyPlayer::content / files), community maps and missions
                                                // 7: co-op cutscene rule (MpStart::cutscenes, LobbySettings::cutscenes, the lobby movie phase, NetControl::MovieDone)
                                                // 9: co-op partner houses 3 (Emperor) and 6 (Mercenaries) in the lobby rows and MpStart
                                                // 10: free player colours (MpPlayer::customRgb, LobbyPlayer::customRgb)
                                                // 8: in-lobby transfer of community content (net/file_transfer.hpp; LobbySettings::autoSendFiles / transfer, LobbyPlayer::xfer*)
                                                // 11: the "Sync day/night" rule (MpStart::dayNight, LobbySettings::dayNight); Unit::bornTick in the
                                                //     world section (save v12), so the sync hashes of older builds differ
                                                // 12: multiplayer-only units (Thumper, Grenadier, Stealth Raider, MP Sardaukar) are buildable in
                                                //     skirmish / multiplayer (UpdateIcons 0x46c0b0), so what the AIs and players build differs
                                                // 13: the Patrol order and lobby rule (mp_rules::kPatrol; World::patrols_ in the save's QOL tail)
                                                // 14: the Veterancy lobby rule (mp_rules::kVeterancy; World::vets_ in the QOL tail)
                                                // 15: the BuildPlan / ClearBuildPlans orders and the Build plans lobby rule (mp_rules::kBuildPlans)

// One player's order in the stream. Issued while the world shows gameTicks() == T, it runs in
// tick T + 1 + inputDelay on every peer. `player` is the issuing person (co-op shared command:
// several players command one side; for display and ordering only - the simulation sees the
// side), seq numbers that player's orders in issue order.
struct StampedOrder {
    std::uint32_t tick = 0;  // the tick it runs in (gameTicks() after that tick's ++)
    std::uint8_t side = 0;   // the commanded side (== order.side for every player order)
    std::uint8_t player = 0; // MpStart::players index of the issuer
    std::uint32_t seq = 0;
    World::Order order{World::Order::Stop, 0, kNoIndex, 0, 0};
};
// The canonical order: tick, side, player, seq. Every peer feeds a tick's orders to the world
// in this order, so the arrival order over the network never matters.
bool canonicalBefore(const StampedOrder& a, const StampedOrder& b);
void sortCanonical(std::vector<StampedOrder>& v);

// The Order field list of the save format (defined in savegame.cpp) - also the wire format.
void writeOrder(SaveWriter& w, const World::Order& o);
World::Order readOrder(SaveReader& r);
std::vector<std::uint8_t> encodeOrders(std::span<const StampedOrder> v);
std::vector<StampedOrder> decodeOrders(std::span<const std::uint8_t> data);  // throws SaveError

// The whole order stream of a game (every player): the lockstep queue of the ticks to come,
// and afterwards a replay. Kept sorted.
class OrderStream {
public:
    void add(const StampedOrder& o);
    void add(std::span<const StampedOrder> v);
    std::vector<World::Order> ordersFor(std::uint32_t tick) const;  // canonical order
    std::size_t size() const;
    std::vector<StampedOrder> all() const;
    void dropBefore(std::uint32_t tick);  // forget executed ticks (a replay keeps them)

private:
    std::map<std::uint32_t, std::vector<StampedOrder>> byTick_;
};

// Stamps the orders a peer's UI (or a script) queued on its world since the last call: takes
// them off the world (World::takeOrders) - they run only when the stream brings them back.
class OrderStamper {
public:
    explicit OrderStamper(std::uint32_t inputDelay = 0, int player = 0)
        : delay_(inputDelay), player_(static_cast<std::uint8_t>(player)) {}
    std::vector<StampedOrder> collect(World& w);
    std::uint32_t inputDelay() const { return delay_; }
    void setInputDelay(std::uint32_t d) { delay_ = d; }  // takes effect for later orders (never shrink below a sent tick)

private:
    std::uint32_t delay_ = 0;
    std::uint8_t player_ = 0;
    std::uint32_t seq_ = 0;
};

// One lockstep step: the stream's orders for the next tick into the world, then World::tick().
void stepWithStream(World& w, const OrderStream& s);

// ---------------------------------------------------------------------------------------
// The game start: what the host's lobby sends so that every peer builds an identical World.

// A participant. Players map to sides many-to-one: co-op shared command = several human players
// with the same `side` (one base, one credit pool; each their own camera and selection).
struct MpPlayer {
    std::string name;
    bool human = true;  // false: a computer player
    int side = -1;      // the side commanded; -1 = automatic (each human a new side, in order)
    int house = 0;      // 0 Atreides, 1 Harkonnen, 2 Ordos (computer players: chosen by the RNG as the original)
    int color = 0;      // 0..7, unique among the humans (with a free colour: the nearest preset)
    int team = 0;       // 0 none; equal non-zero teams are allies
    int spawn = -1;     // start location (map order), -1 = automatic
    int peer = -1;      // which peer plays this side (network layer); -1 = computer
    // A game resumed from a multiplayer save (MpStart::startTick > 0): nobody took this player's place in the
    // lobby (the session treats the player as left at the start: the computer takes the side over), and the
    // pauses the player had already used.
    bool absent = false;
    int pausesUsed = 0;
    std::uint32_t customRgb = 0;  // free colour 0x00RRGGBB (formats/colour_ramp.hpp); 0 = the preset `color`
};

// The pause rules of a multiplayer game (docs/multiplayer.md "Tactical pause"): the shared pause always stops
// the game for everybody; the host's lobby picks who may pause, how often, for how long, and (with the
// tactical-pause rule) whether orders may be given while paused.
enum class PauseWho : std::uint8_t { Anyone = 0, Consent = 1 };
inline constexpr int kUnlimitedPauses = -1;  // MpStart::pausesPerPlayer
// Adaptive input delay bounds (ticks).
inline constexpr std::uint32_t kMinInputDelay = 2, kMaxInputDelay = 20;

// The host's gameplay options are lobby rules (mp_rules bits in world.hpp; docs/multiplayer.md
// "Lobby rules"): equal for every player, carried here and stored in the World.

// The co-op lobby rule "Cutscenes" (docs/multiplayer.md "Cutscenes"): none / each player watches the
// briefing movie on their own / the intro (and the victory or defeat movie) plays for everybody together.
enum class CoopCutscenes : std::uint8_t { Off = 0, Each = 1, Together = 2 };
// MpStart::dayNight: the lobby rule "Sync day/night" (Off) and the time of day the shared cycle starts at.
inline constexpr std::uint8_t kDayNightOff = 0, kDayNightDay = 1, kDayNightDusk = 2, kDayNightNight = 3, kDayNightDawn = 4;

struct MpStart {
    std::uint32_t protocol = kMpProtocol;
    std::string map;         // multiplayer map file, e.g. "4PLAY1.MAP" (MultiplayerMaps.ini)
    std::string tileset;     // tileset override ("" = the map table's)
    std::uint32_t seed = 1;  // srand of the game (SkirmishSetup::seed)
    std::vector<MpPlayer> players;  // humans first (their sides 0..n-1), computer players after
    int techLevel = 7;
    std::uint32_t startingCredits = 5000;
    int unitCount = 10;
    int worms = 1;
    int difficulty = 1;      // the computer players' difficulty (and the humans' cost/speed level)
    bool crates = false;
    std::uint32_t rules = 0;  // mp_rules bits (World::setMpRules); cheats are always off
    int gameSpeed = 100;      // Settings::gameSpeed of the host: ticks per second for everyone
    std::uint32_t inputDelay = 6;   // ticks between issuing and running an order (adaptive later)
    std::uint32_t syncEvery = 100;  // worldSyncHash compared every N ticks
    std::uint64_t dataHash = 0;     // fingerprint of the rules files the host loaded (must match)
    // Co-op campaign mission (Phase C; docs/multiplayer.md "Co-op"): `mission` set = a campaign map
    // ("A4V1.MAP") instead of the skirmish `map`; the humans' `side`s are explicit (the mission's
    // player side `missionSide`, and an allied side for "take an ally"). `campaignId` = a community
    // campaign (the Emperor campaign) whose data folder holds the mission ("" = the original campaign).
    std::string mission;
    std::string campaignId;
    int missionSide = -1;
    int pausesPerPlayer = 3;  // pause requests each player may make (0 = none)
    CoopCutscenes cutscenes = CoopCutscenes::Together;  // co-op missions only; Together = the end movie waits for every human too
    bool leaverAi = true;     // a leaver's side (nobody left on it) is taken over by the computer player; else idle
    // Co-op mode of a campaign mission (game/coop.hpp): Shared / Ally (player 2's side = the ally) / OwnBase
    // (player 2's side = a free slot, its MCV at coopSpawnX/Y; set up by applyMpCampaign on every peer).
    CoopMode coopMode = CoopMode::Shared;
    int coopSpawnX = -1, coopSpawnY = -1;
    // Protocol 4. `inputDelay` is where the adaptive delay starts (adaptiveDelay; else fixed for the game).
    bool adaptiveDelay = true;
    // Pause rules: who may pause (anyone / with every other player's consent), the longest pause in seconds
    // before it ends by itself (0 = no limit), whether orders may be given while paused (only with the
    // tactical-pause rule; they run after the resume, stamped like any other order).
    PauseWho pauseWho = PauseWho::Anyone;
    int pauseMaxSec = 0;
    bool pauseOrders = true;
    // A game resumed from a multiplayer save: the save's tick (the World is the save's world state) and the
    // content hash of that save (game::MpSave::contentHash; every peer loads its own copy). 0 = a new game.
    std::uint32_t startTick = 0;
    std::uint64_t saveHash = 0;
    // Protocol 10. Lobby rule "Sync day/night" (render only, never the simulation): 0 = Off, each player's own
    // Time of day setting; else every player sees the same Cycle clock, started at kDayNightDay / Dusk / Night / Dawn
    // and moved by the game tick (render::syncedCycleSeconds).
    std::uint8_t dayNight = 0;

    int humanCount() const;                 // human PLAYERS
    int sideOf(int player) const;           // the side a player commands (resolves side = -1)
    int humanSideCount() const;             // distinct human sides (skirmish: sides 0..n-1)
    std::uint8_t humanMask() const;          // bit per human side (skirmish: sides 0..n-1)
    bool campaign() const { return !mission.empty(); }
    int coopPartnerSide() const;            // own base: player 2's side (-1 otherwise)
    bool unlimitedPauses() const { return pausesPerPlayer < 0; }
    bool tacticalPause() const { return (rules & mp_rules::kTacticalPause) != 0; }
    // Orders given while the game is paused are kept (tactical pause + pauseOrders), else dropped.
    bool ordersWhilePaused() const { return tacticalPause() && pauseOrders; }
};
std::vector<std::uint8_t> encodeStart(const MpStart& s);
MpStart decodeStart(std::span<const std::uint8_t> data);  // throws SaveError
// The World construction parameters (World(map, mission, ..., SkirmishSetup)).
SkirmishSetup skirmishSetupOf(const MpStart& s, const formats::TechPos* techPos);
// A co-op campaign start on a world built with World(map, mis, ..., s.missionSide, -1, s.difficulty):
// own base (player 2's side, MCV + TECHPOS escort, enemy scaling), the human sides (their computer
// players off, own shroud planes revealed now) and the lobby rules.
void applyMpCampaign(World& w, const MpStart& s, const formats::TechPos* techPos = nullptr);
// (The lobby rules travel in SkirmishSetup::mpRules: the World applies them itself.)

// ---------------------------------------------------------------------------------------
// The lockstep core without a network: two peers in one process, each with its own World built
// from the same start, each issuing orders only for its own side, exchanging stamped orders
// (the second peer receives them in a scrambled order) and comparing worldSyncHash every
// `compareEvery` ticks. game_test and `d2k --mp-selftest` run it.

struct LockstepPairReport {
    bool ok = false;
    std::string error;
    int ticks = 0, checks = 0, orders = 0;
    std::uint64_t finalHash = 0;
    int divergedAt = -1;  // first compared tick with different hashes
};
// `peerSides[k]`: the side peer k (= player k) commands; equal sides = co-op shared command.
// `script(w, side, player, step)` issues that player's orders on that peer's world.
// `sabotageTick` > 0: peer 1 alone gets one extra order at that tick (the check must catch it).
using PeerScript = std::function<void(World&, int side, int player, std::uint32_t step)>;
LockstepPairReport runLockstepPair(const WorldFactory& make, std::array<int, 2> peerSides, int ticks,
                                   std::uint32_t inputDelay, int compareEvery, const PeerScript& script,
                                   int sabotageTick = 0);

}  // namespace d2k::game
