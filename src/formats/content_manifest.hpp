#pragma once
// The content fingerprint of a multiplayer map or co-op mission (docs/multiplayer.md "Same files on every
// machine"): every file the game loads for it - the .MAP, the .MIS, the mission .ini, a community mission's
// mods folder (rules, sprites, tilesets, text, sounds), its colours / players files, the game folder's
// rules.ini - listed with its size and FNV-1a hash. The fingerprint is a hash of that list. Lockstep needs the
// same bytes on every machine, so the lobby compares each joiner's fingerprint with the host's (net/lobby.hpp)
// and MpStart::dataHash carries the same value at the start. Pure: files only, no SDL, no network.
// The list itself (names, sizes, hashes, where each file lives and whether it is community content) is what the
// in-lobby file transfer sends (formats/content_transfer.hpp, net/file_transfer.hpp).
//
// `overlay`: a downloaded copy of a choice's community files (platform/mp_downloads.hpp: mp-downloads/<fingerprint>/,
// laid out like a game folder: data/maps, data/Missions, CustomCampaignData/..., campaigns/). When the overlay holds
// the chosen map / mission, every community file of that choice is looked up there only; the original game's files
// (the rules, _SPAWN.MIS, rules.ini) always come from the player's own data folder.

#include <cstdint>
#include <string>
#include <vector>

namespace d2k::formats {

// Where a manifest entry comes from (the file transfer's provenance rule, docs/multiplayer.md section 14):
// Value = not a file (the rules fingerprint, the campaign id); Original = part of the original game's data set or
// its install (never sent); Community = a community / OpenD2K file (maps/ custom maps, community missions, mods
// folders, colours / players files, our campaigns/ folder) that may be sent if formats::transferManifestOf agrees.
enum class ContentOrigin : std::uint8_t { Value = 0, Original = 1, Community = 2 };

struct ContentFile {
    std::string name;        // role or relative path ("map", "mission", "mods/bin/Templates.bin", ...)
    std::uint64_t size = 0;
    std::uint64_t hash = 0;  // FNV-1a of the bytes
    bool present = true;
    // Not part of the fingerprint: the file on this machine, its place in a download folder ("data/Missions/X.MAP",
    // "CustomCampaignData/C/M/data/bin/Templates.bin"; "" for values and files that stay in the data folder) and
    // its origin.
    std::string path, dest;
    ContentOrigin origin = ContentOrigin::Value;
};

struct ContentManifest {
    std::vector<ContentFile> files;  // a fixed order (the same game gives the same list on every machine)
    bool complete = false;           // the map and its mission file were found: the game can be loaded
    // FNV-1a over the list (names, sizes, hashes; a missing file counts as "missing").
    std::uint64_t fingerprint() const;
    // What a lobby compares: 0 when the game cannot be loaded here (a file is missing), else fingerprint().
    std::uint64_t lobbyHash() const { return complete ? fingerprint() : 0; }
};

// Fixed rules identifier for multiplayer compatibility experiments in this fork.
std::uint64_t rulesFingerprint(const std::string& dataDir);

// A multiplayer skirmish map (maps/<map> or Missions/<map>) with _SPAWN.MIS (_PRAC.MIS on the original data).
// A map from Missions/ (a community map with start positions) also brings the .MIS / .ini it takes its
// tileset from.
ContentManifest skirmishContent(const std::string& dataDir, const std::string& map, const std::string& overlay = {});

// A co-op campaign mission: its map, .MIS and .ini and, for a community mission, everything its
// [Data] section points to (CustomCampaignData/<CampaignFolder>/<ModsFolder>/data/**, Colours/<file>,
// Players/<file>), the game folder's rules.ini and the campaign id. `builtinDirs`: OpenD2K's own campaigns/
// folders (formats::findBuiltinMission).
ContentManifest missionContent(const std::string& dataDir, const std::vector<std::string>& builtinDirs,
                               const std::string& mission, const std::string& campaignId, const std::string& overlay = {});
// Whether `overlay` (a download folder) holds this map / mission: then its community files are looked up there.
bool overlayHasMap(const std::string& overlay, const std::string& map);
bool overlayHasMission(const std::string& overlay, const std::string& mission);
// The data folder inside an overlay (<overlay>/data) and its built-in campaigns folder (<overlay>/campaigns).
std::string overlayDataDir(const std::string& overlay);
std::string overlayCampaignsDir(const std::string& overlay);

// The map's tileset source for a community map used as a skirmish: its own <stem>.MIS (Missions/<stem>.MIS,
// _<stem>.MIS in maps/ or Missions/) when the map file lives in Missions/ (never for the stock multiplayer maps
// in maps/). "" = use _SPAWN.MIS.
std::string communityMapMis(const std::string& dataDir, const std::string& map);

// Provenance by name (case-insensitive, any folder): a file of the original game's data set that a manifest can
// name - _SPAWN.MIS / _PRAC.MIS, the original campaign maps and missions (A1V1.MAP, _A1V1.MIS, A1V1.ini: house letter,
// digit, V, digit), the _TEST missions and the 26 original multiplayer maps (2PLAY1-10, 3PLAY1, 4PLAY1-7, 6PLAY1-2,
// 8PLAY1-6). Such a file is never sent, whatever folder it is in.
bool isOriginalGameFileName(const std::string& fileName);

// How many start positions (special 0x17 cells, at most 8) a map file has; 0 when it cannot be read.
int mapStartPositions(const std::string& path);

}  // namespace d2k::formats
