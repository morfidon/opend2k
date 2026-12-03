#include "formats/content_manifest.hpp"

#include "formats/io.hpp"
#include "formats/mission_ini.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>

namespace d2k::formats {

namespace {

namespace fs = std::filesystem;

constexpr std::uint64_t kFnvBasis = 0xcbf29ce484222325ull;

void hashBytes(std::uint64_t& h, const void* p, std::size_t n) {
    const auto* b = static_cast<const std::uint8_t*>(p);
    for (std::size_t i = 0; i < n; ++i) {
        h ^= b[i];
        h *= 0x100000001b3ull;
    }
}

std::string upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// FNV-1a of a file, streamed; cached by path + size + modification time (a community mods folder can hold
// hundreds of MB and the lobby asks again at every map choice).
bool fileHash(const std::string& path, std::uint64_t& size, std::uint64_t& hash) {
    struct Entry {
        std::uint64_t size = 0, hash = 0;
        std::int64_t mtime = 0;
    };
    static std::mutex mu;
    static std::map<std::string, Entry> cache;
    std::error_code ec;
    const std::uint64_t sz = fs::file_size(path, ec);
    if (ec) return false;
    const std::int64_t mt = static_cast<std::int64_t>(fs::last_write_time(path, ec).time_since_epoch().count());
    {
        std::lock_guard<std::mutex> lk(mu);
        const auto it = cache.find(path);
        if (it != cache.end() && it->second.size == sz && it->second.mtime == mt) {
            size = sz;
            hash = it->second.hash;
            return true;
        }
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::uint64_t h = kFnvBasis;
    std::vector<char> buf(1 << 20);
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize n = in.gcount();
        if (n <= 0) break;
        hashBytes(h, buf.data(), static_cast<std::size_t>(n));
    }
    size = sz;
    hash = h;
    std::lock_guard<std::mutex> lk(mu);
    cache[path] = {sz, h, mt};
    return true;
}

void add(ContentManifest& m, const std::string& name, const std::string& path, ContentOrigin origin = ContentOrigin::Original,
         const std::string& dest = {}) {
    ContentFile f;
    f.name = name;
    if (path.empty() || !fileHash(path, f.size, f.hash)) f.present = false;
    else f.path = path;
    f.origin = origin;
    f.dest = origin == ContentOrigin::Community ? dest : std::string();
    m.files.push_back(std::move(f));
}

std::string fileNameOf(const std::string& path) { return fs::path(path).filename().string(); }

// A map / mission file found in the data folder (or an overlay's): Community with its download place, unless its
// name is one of the original game's files.
void addDataFile(ContentManifest& m, const std::string& name, const std::string& path, const std::string& mapsDir) {
    if (path.empty()) return add(m, name, path);
    const std::string fn = fileNameOf(path);
    if (isOriginalGameFileName(fn)) return add(m, name, path, ContentOrigin::Original);
    const bool inMaps = !mapsDir.empty() && fs::path(path).parent_path() == fs::path(mapsDir);
    add(m, name, path, ContentOrigin::Community, std::string(inMaps ? "data/maps/" : "data/Missions/") + fn);
}

void addValue(ContentManifest& m, const std::string& name, std::uint64_t hash) {
    ContentFile f;
    f.name = name;
    f.hash = hash;
    m.files.push_back(std::move(f));
}

std::string find(const std::string& dir, const std::string& name) {
    std::error_code ec;
    if (dir.empty() || name.empty() || !fs::is_directory(dir, ec)) return {};
    return findFileNoCase(dir, name);
}

std::string gameFolderOf(const std::string& dataDir) {
    fs::path d(dataDir);
    if (!d.has_filename()) d = d.parent_path();
    return d.parent_path().string();
}

// Every file below `root`, by lower-case relative path (`destPrefix` + the path as spelled on disk: its download place).
void addTree(ContentManifest& m, const std::string& prefix, const std::string& root, const std::string& destPrefix) {
    std::error_code ec;
    if (root.empty() || !fs::is_directory(root, ec)) {
        addValue(m, prefix + " (missing folder)", 0);
        m.files.back().present = false;
        return;
    }
    struct Item {
        std::string lowerRel, rel, path;
        bool operator<(const Item& o) const { return lowerRel < o.lowerRel; }
    };
    std::vector<Item> files;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const std::string rel = fs::relative(it->path(), root, ec).generic_string();
        files.push_back({lower(rel), rel, it->path().string()});
    }
    std::sort(files.begin(), files.end());
    for (const Item& f : files) add(m, prefix + "/" + f.lowerRel, f.path, ContentOrigin::Community, destPrefix + f.rel);
}

}  // namespace

std::uint64_t ContentManifest::fingerprint() const {
    std::uint64_t h = kFnvBasis;
    for (const ContentFile& f : files) {
        const std::string n = upper(f.name);
        hashBytes(h, n.data(), n.size());
        if (!f.present) {
            hashBytes(h, "missing", 7);
            continue;
        }
        hashBytes(h, &f.size, sizeof f.size);
        hashBytes(h, &f.hash, sizeof f.hash);
    }
    return h;
}

std::uint64_t rulesFingerprint(const std::string&) {
    return 0x4F44324B00000001ULL;
}

std::string overlayDataDir(const std::string& overlay) { return overlay.empty() ? std::string() : (fs::path(overlay) / "data").string(); }
std::string overlayCampaignsDir(const std::string& overlay) { return overlay.empty() ? std::string() : (fs::path(overlay) / "campaigns").string(); }

bool overlayHasMap(const std::string& overlay, const std::string& map) {
    std::error_code ec;
    if (overlay.empty() || map.empty() || !fs::is_directory(overlay, ec)) return false;
    const std::string d = overlayDataDir(overlay);
    return !find(dataSubdir(d, "maps"), map).empty() || !find(formats::missionsDir(d), map).empty();
}

bool overlayHasMission(const std::string& overlay, const std::string& mission) {
    std::error_code ec;
    if (overlay.empty() || mission.empty() || !fs::is_directory(overlay, ec)) return false;
    const std::string stem = fs::path(mission).stem().string();
    if (!find(overlayCampaignsDir(overlay), stem + ".ini").empty()) return true;
    const std::string d = overlayDataDir(overlay), missions = formats::missionsDir(d), maps = dataSubdir(d, "maps");
    return overlayHasMap(overlay, mission) || !find(missions, stem + ".MIS").empty() || !find(missions, "_" + stem + ".MIS").empty() ||
           !find(maps, "_" + stem + ".MIS").empty() || !find(missions, stem + ".ini").empty();
}

bool isOriginalGameFileName(const std::string& fileName) {
    const std::string fn = upper(fs::path(fileName).filename().string());
    const std::string ext = upper(fs::path(fn).extension().string());
    std::string stem = fs::path(fn).stem().string();
    if (ext != ".MAP" && ext != ".MIS" && ext != ".INI") return false;
    if (!stem.empty() && stem[0] == '_') stem.erase(0, 1);
    if (stem == "SPAWN" || stem == "PRAC" || stem == "TESTA" || stem == "TESTH" || stem == "TESTO") return true;
    if (originalCampaignHouse(stem) >= 0) return true;
    static const char* const kMaps[] = {"2PLAY1", "2PLAY2", "2PLAY3", "2PLAY4", "2PLAY5", "2PLAY6", "2PLAY7", "2PLAY8", "2PLAY9",
                                        "2PLAY10", "3PLAY1", "4PLAY1", "4PLAY2", "4PLAY3", "4PLAY4", "4PLAY5", "4PLAY6", "4PLAY7",
                                        "6PLAY1", "6PLAY2", "8PLAY1", "8PLAY2", "8PLAY3", "8PLAY4", "8PLAY5", "8PLAY6"};
    for (const char* m : kMaps)
        if (stem == m) return true;
    return false;
}

std::string communityMapMis(const std::string& dataDir, const std::string& map) {
    const std::string mapsDir = dataSubdir(dataDir, "maps"), missionsDir = formats::missionsDir(dataDir);
    if (!find(mapsDir, map).empty() || find(missionsDir, map).empty()) return {};  // a stock map, or no map at all
    const std::string stem = fs::path(map).stem().string();
    std::string p = find(missionsDir, stem + ".MIS");
    if (p.empty()) p = find(missionsDir, "_" + stem + ".MIS");
    if (p.empty()) p = find(mapsDir, "_" + stem + ".MIS");
    return p;
}

ContentManifest skirmishContent(const std::string& dataDir, const std::string& map, const std::string& overlay) {
    ContentManifest m;
    addValue(m, "rules", rulesFingerprint(dataDir));
    // The map and what comes with it from the overlay when it has the map, else from the data folder; _SPAWN.MIS (an
    // original file) always from the data folder.
    const std::string root = overlayHasMap(overlay, map) ? overlayDataDir(overlay) : dataDir;
    const std::string mapsDir = dataSubdir(root, "maps"), missionsDir = formats::missionsDir(root);
    std::string mapPath = find(mapsDir, map);
    if (mapPath.empty()) mapPath = find(missionsDir, map);
    const std::string dataMaps = dataSubdir(dataDir, "maps");
    std::string misPath = find(dataMaps, "_SPAWN.MIS");
    if (misPath.empty()) misPath = find(dataMaps, "_PRAC.MIS");
    addDataFile(m, "map", mapPath, mapsDir);
    add(m, "mission", misPath);
    m.complete = !mapPath.empty() && !misPath.empty();
    if (const std::string src = communityMapMis(root, map); !src.empty()) {
        addDataFile(m, "tilesource", src, mapsDir);
        addDataFile(m, "ini", find(missionsDir, fs::path(map).stem().string() + ".ini"), mapsDir);
    }
    return m;
}

ContentManifest missionContent(const std::string& dataDir, const std::vector<std::string>& builtinDirs,
                               const std::string& mission, const std::string& campaignId, const std::string& overlay) {
    ContentManifest m;
    addValue(m, "rules", rulesFingerprint(dataDir));
    const bool fromOverlay = overlayHasMission(overlay, mission);
    const std::string root = fromOverlay ? overlayDataDir(overlay) : dataDir;
    const std::string mapsDir = dataSubdir(root, "maps"), missionsDir = formats::missionsDir(root);
    const std::string stem = fs::path(mission).stem().string();
    std::string mapPath, misPath, iniPath;
    // OpenD2K's own missions (campaigns/; an overlay's copy first): .ini and .MIS of ours, their own map or an original
    // BaseMap from the data folder.
    MissionFiles built;
    if (fromOverlay) built = findBuiltinMission(dataDir, {overlayCampaignsDir(overlay)}, stem);
    if (!built.builtin() && !fromOverlay) built = findBuiltinMission(dataDir, builtinDirs, stem);
    if (built.builtin()) {
        auto ours = [&](const std::string& name, const std::string& path) {
            if (path.empty() || isOriginalGameFileName(path)) return add(m, name, path);
            add(m, name, path, ContentOrigin::Community, "campaigns/" + fileNameOf(path));
        };
        if (built.ownMap) ours("map", built.map);
        else add(m, "map", built.map);  // a BaseMap: the player's own original map
        ours("mission", built.mis);
        ours("ini", built.ini);
        mapPath = built.map;
        misPath = built.mis;
        iniPath = built.ini;
    } else {
        mapPath = find(mapsDir, mission);
        if (mapPath.empty()) mapPath = find(missionsDir, mission);
        misPath = find(mapsDir, "_" + stem + ".MIS");
        if (misPath.empty()) misPath = find(missionsDir, stem + ".MIS");
        if (misPath.empty()) misPath = find(missionsDir, "_" + stem + ".MIS");
        iniPath = find(missionsDir, stem + ".ini");
        addDataFile(m, "map", mapPath, mapsDir);
        addDataFile(m, "mission", misPath, mapsDir);
        addDataFile(m, "ini", iniPath, mapsDir);
    }
    m.complete = !mapPath.empty() && !misPath.empty();
    addValue(m, "campaign:" + campaignId, 0);
    if (const std::string rules = find(gameFolderOf(dataDir), "rules.ini"); !rules.empty()) add(m, "rules.ini", rules);
    if (iniPath.empty()) return m;
    MissionIni mi;
    try {
        mi = loadMissionIni(iniPath);
    } catch (const std::exception&) {
        return m;
    }
    // The mods folder replaces data files while the mission runs (game_data.cpp: findOverlayFile).
    const std::string ccd = "CustomCampaignData/" + mi.campaignFolder + "/";
    if (!mi.modsFolder.empty()) addTree(m, "mods", missionModsDataDir(root, mi), ccd + mi.modsFolder + "/data/");
    const std::string campaignDir = customCampaignDir(root, mi.campaignFolder);
    if (!mi.coloursFile.empty()) {
        const std::string dir = campaignDir.empty() ? std::string() : find(campaignDir, "Colours");
        const std::string p = find(dir, mi.coloursFile);
        add(m, "colours/" + lower(mi.coloursFile), p, ContentOrigin::Community, ccd + "Colours/" + fileNameOf(p));
    }
    if (!mi.playersFile.empty()) {
        const std::string dir = campaignDir.empty() ? std::string() : find(campaignDir, "Players");
        const std::string p = find(dir, mi.playersFile);
        add(m, "players/" + lower(mi.playersFile), p, ContentOrigin::Community, ccd + "Players/" + fileNameOf(p));
    }
    return m;
}

int mapStartPositions(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return 0;
    std::uint8_t hd[4];
    in.read(reinterpret_cast<char*>(hd), 4);
    if (in.gcount() != 4) return 0;
    const std::size_t cells = static_cast<std::size_t>(hd[0] | (hd[1] << 8)) * static_cast<std::size_t>(hd[2] | (hd[3] << 8));
    if (cells == 0 || cells > 512 * 512) return 0;
    std::vector<std::uint8_t> b(cells * 4);
    in.read(reinterpret_cast<char*>(b.data()), static_cast<std::streamsize>(b.size()));
    if (static_cast<std::size_t>(in.gcount()) != b.size()) return 0;
    int n = 0;
    for (std::size_t i = 0; i < cells; ++i)
        if ((b[i * 4 + 2] | (b[i * 4 + 3] << 8)) == 0x17) ++n;
    return std::min(n, 8);
}

}  // namespace d2k::formats
