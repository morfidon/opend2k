#include "formats/language.hpp"

#include "formats/io.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <functional>

namespace d2k::formats::lang {

namespace fs = std::filesystem;

namespace {

struct Info {
    Id id;
    const char* code;
    const char* native;
    const char* english;
    const char* suffix;  // Gruntmods file suffix ("Fre": TextFre.UIB, GAMESFXFre, ui_FRE.r16)
    char movie;          // cutscene file letter
};
constexpr Info kInfo[kCount] = {
    {Id::English, "en", "English", "English", "Eng", 'e'},
    {Id::French, "fr", "Fran\xC3\xA7" "ais", "French", "Fre", 'f'},
    {Id::German, "de", "Deutsch", "German", "Ger", 'g'},
    {Id::Spanish, "es", "Espa\xC3\xB1ol", "Spanish", "Spa", 's'},
    {Id::RussianPs1, "ru-ps1", "\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9 (PS1)", "Russian (PS1)", "Rus", 'e'},
    {Id::RussianPc, "ru-pc",
     "\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9 (\xD0\xBF\xD0\xB5\xD1\x80\xD0\xB5\xD0\xB2\xD0\xBE\xD0\xB4)",
     "Russian (translation)", "Rus", 'e'},
    {Id::RussianAi, "ru-ai", "\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9 (AI, \xD0\xBE\xD1\x80\xD0\xB8\xD0\xB3\xD0\xB8\xD0\xBD\xD0\xB0\xD0\xBB\xD1\x8C\xD0\xBD\xD1\x8B\xD0\xB5 \xD0\xB3\xD0\xBE\xD0\xBB\xD0\xBE\xD1\x81\xD0\xB0)", "Russian (AI voices)", "Rus", 'e'},
    {Id::Polish, "pl", "Polski", "Polish", "Pol", 'e'},
};
const Info& info(Id id) { return kInfo[static_cast<int>(id)]; }

// Bytes 0x80..0xFF -> Unicode (0 = undefined), generated from Python's cp1251 / cp1252 codecs.
constexpr std::uint16_t kCp1251[128] = {
    0x0402, 0x0403, 0x201A, 0x0453, 0x201E, 0x2026, 0x2020, 0x2021, 0x20AC, 0x2030, 0x0409, 0x2039, 0x040A, 0x040C, 0x040B, 0x040F,
    0x0452, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0,      0x2122, 0x0459, 0x203A, 0x045A, 0x045C, 0x045B, 0x045F,
    0x00A0, 0x040E, 0x045E, 0x0408, 0x00A4, 0x0490, 0x00A6, 0x00A7, 0x0401, 0x00A9, 0x0404, 0x00AB, 0x00AC, 0x00AD, 0x00AE, 0x0407,
    0x00B0, 0x00B1, 0x0406, 0x0456, 0x0491, 0x00B5, 0x00B6, 0x00B7, 0x0451, 0x2116, 0x0454, 0x00BB, 0x0458, 0x0405, 0x0455, 0x0457,
    0x0410, 0x0411, 0x0412, 0x0413, 0x0414, 0x0415, 0x0416, 0x0417, 0x0418, 0x0419, 0x041A, 0x041B, 0x041C, 0x041D, 0x041E, 0x041F,
    0x0420, 0x0421, 0x0422, 0x0423, 0x0424, 0x0425, 0x0426, 0x0427, 0x0428, 0x0429, 0x042A, 0x042B, 0x042C, 0x042D, 0x042E, 0x042F,
    0x0430, 0x0431, 0x0432, 0x0433, 0x0434, 0x0435, 0x0436, 0x0437, 0x0438, 0x0439, 0x043A, 0x043B, 0x043C, 0x043D, 0x043E, 0x043F,
    0x0440, 0x0441, 0x0442, 0x0443, 0x0444, 0x0445, 0x0446, 0x0447, 0x0448, 0x0449, 0x044A, 0x044B, 0x044C, 0x044D, 0x044E, 0x044F,
};
constexpr std::uint16_t kCp1250[128] = {
    0x20ac, 0, 0x201a, 0, 0x201e, 0x2026, 0x2020, 0x2021, 0, 0x2030, 0x160, 0x2039,
    0x15a, 0x164, 0x17d, 0x179, 0, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
    0, 0x2122, 0x161, 0x203a, 0x15b, 0x165, 0x17e, 0x17a, 0xa0, 0x2c7, 0x2d8, 0x141,
    0xa4, 0x104, 0xa6, 0xa7, 0xa8, 0xa9, 0x15e, 0xab, 0xac, 0xad, 0xae, 0x17b,
    0xb0, 0xb1, 0x2db, 0x142, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0x105, 0x15f, 0xbb,
    0x13d, 0x2dd, 0x13e, 0x17c, 0x154, 0xc1, 0xc2, 0x102, 0xc4, 0x139, 0x106, 0xc7,
    0x10c, 0xc9, 0x118, 0xcb, 0x11a, 0xcd, 0xce, 0x10e, 0x110, 0x143, 0x147, 0xd3,
    0xd4, 0x150, 0xd6, 0xd7, 0x158, 0x16e, 0xda, 0x170, 0xdc, 0xdd, 0x162, 0xdf,
    0x155, 0xe1, 0xe2, 0x103, 0xe4, 0x13a, 0x107, 0xe7, 0x10d, 0xe9, 0x119, 0xeb,
    0x11b, 0xed, 0xee, 0x10f, 0x111, 0x144, 0x148, 0xf3, 0xf4, 0x151, 0xf6, 0xf7,
    0x159, 0x16f, 0xfa, 0x171, 0xfc, 0xfd, 0x163, 0x2d9,
};
constexpr std::uint16_t kCp1252[32] = {
    0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0,
    0,      0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178,
};

std::uint32_t decodeByte(unsigned char b, int cp) {
    if (b < 0x80) return b;
    if (cp == 1250) return kCp1250[b - 0x80];
    if (cp == 1251) return kCp1251[b - 0x80];
    if (b < 0xA0) return kCp1252[b - 0x80];
    return b;  // CP1252 0xA0..0xFF = Latin-1
}

int encodeChar(std::uint32_t u, int cp) {
    if (u < 0x80) return int(u);
    for (int b = 0x80; b < 0x100; ++b)
        if (decodeByte(static_cast<unsigned char>(b), cp) == u) return b;
    return -1;
}

// Transliteration for characters a code page lacks.
std::string translit(std::uint32_t u) {
    // The original Latin bitmap fonts lack Central European glyphs.
    switch (u) {
    case 0x104: return "A";
    case 0x105: return "a";
    case 0x106: return "C";
    case 0x107: return "c";
    case 0x118: return "E";
    case 0x119: return "e";
    case 0x141: return "L";
    case 0x142: return "l";
    case 0x143: return "N";
    case 0x144: return "n";
    case 0x15a: return "S";
    case 0x15b: return "s";
    case 0x179: return "Z";
    case 0x17a: return "z";
    case 0x17b: return "Z";
    case 0x17c: return "z";
    }
    // Latin-1 letters -> base letter (for CP1251 fonts).
    static const char* const kLatin = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
    if (u >= 0xC0 && u <= 0xFF) {
        if (u == 0xC6) return "AE";
        if (u == 0xE6) return "ae";
        if (u == 0xDF) return "ss";
        return std::string(1, kLatin[u - 0xC0]);
    }
    if (u == 0x0152) return "OE";
    if (u == 0x0153) return "oe";
    // Russian -> Latin (for CP1252 fonts).
    static const char* const kCyr[32] = {"A", "B", "V", "G", "D", "E", "Zh", "Z", "I", "J", "K", "L", "M", "N", "O", "P",
                                         "R", "S", "T", "U", "F", "Kh", "Ts", "Ch", "Sh", "Shch", "\"", "Y", "'", "E", "Yu", "Ya"};
    if (u >= 0x0410 && u <= 0x042F) return kCyr[u - 0x0410];
    if (u >= 0x0430 && u <= 0x044F) {
        std::string s = kCyr[u - 0x0430];
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }
    if (u == 0x0401) return "Yo";
    if (u == 0x0451) return "yo";
    if (u == 0x2018 || u == 0x2019) return "'";
    if (u == 0x201C || u == 0x201D || u == 0x00AB || u == 0x00BB) return "\"";
    if (u == 0x2013 || u == 0x2014) return "-";
    if (u == 0x2026) return "...";
    return "?";
}

// UTF-8 decoding (invalid bytes become U+FFFD).
template <class F>
void forEachCodePoint(const std::string& s, F&& f) {
    for (std::size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        std::uint32_t u = 0xFFFD;
        int n = 1;
        if (c < 0x80) u = c;
        else if ((c & 0xE0) == 0xC0) { u = c & 0x1F; n = 2; }
        else if ((c & 0xF0) == 0xE0) { u = c & 0x0F; n = 3; }
        else if ((c & 0xF8) == 0xF0) { u = c & 0x07; n = 4; }
        if (n > 1) {
            if (i + std::size_t(n) > s.size()) { u = 0xFFFD; n = 1; }
            else
                for (int k = 1; k < n; ++k) {
                    const unsigned char d = static_cast<unsigned char>(s[i + std::size_t(k)]);
                    if ((d & 0xC0) != 0x80) { u = 0xFFFD; n = 1; break; }
                    u = (u << 6) | (d & 0x3F);
                }
        }
        f(u);
        i += std::size_t(n);
    }
}

void appendUtf8(std::string& out, std::uint32_t u) {
    if (u < 0x80) out += static_cast<char>(u);
    else if (u < 0x800) {
        out += static_cast<char>(0xC0 | (u >> 6));
        out += static_cast<char>(0x80 | (u & 0x3F));
    } else {
        out += static_cast<char>(0xE0 | (u >> 12));
        out += static_cast<char>(0x80 | ((u >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (u & 0x3F));
    }
}

int gActiveCodepage = 1252;

std::string lowerStr(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool isDir(const std::string& p) {
    std::error_code ec;
    return !p.empty() && fs::is_directory(p, ec);
}

// A sub-folder of `dir`, any case ("" when missing).
std::string subDir(const std::string& dir, const std::string& name) {
    const std::string p = findFileNoCase(dir, name);
    return isDir(p) ? p : std::string();
}

bool hasFileWithExt(const std::string& dir, const std::string& ext) {
    std::error_code ec;
    bool found = false;
    forEachDirEntry(dir, [&](const fs::directory_entry& e) {
        if (e.is_regular_file(ec) && e.file_size(ec) > 0 && lowerStr(e.path().extension().string()) == ext) found = true;
        return found;
    });
    return found;
}

// Any non-empty "<stem>_<letter>.vqa" in the folders.
bool hasMovies(const std::vector<std::string>& dirs, char letter) {
    const std::string tail = std::string("_") + letter + ".vqa";
    for (const std::string& d : dirs) {
        std::error_code ec;
        bool found = false;
        forEachDirEntry(d, [&](const fs::directory_entry& e) {
            if (!e.is_regular_file(ec) || e.file_size(ec) == 0) return false;
            const std::string n = lowerStr(e.path().filename().string());
            found = n.size() > tail.size() && n.compare(n.size() - tail.size(), tail.size(), tail) == 0;
            return found;
        });
        if (found) return true;
    }
    return false;
}

std::string gruntmodsText(const std::string& dataDir, Id id) {
    const std::string ui = subDir(dataDir, "UI_DATA");
    return ui.empty() ? std::string() : findFileNoCase(ui, std::string("Text") + info(id).suffix + ".UIB");
}

std::string gruntmodsVoices(const std::string& dataDir, Id id) { return subDir(dataDir, std::string("GAMESFX") + info(id).suffix); }

}  // namespace

const char* code(Id id) { return info(id).code; }
const char* nativeName(Id id) { return info(id).native; }
const char* englishName(Id id) { return info(id).english; }

std::optional<Id> fromCode(const std::string& c) {
    for (const Info& i : kInfo)
        if (lowerStr(c) == i.code) return i.id;
    return std::nullopt;
}

bool isRussian(Id id) { return id == Id::RussianPs1 || id == Id::RussianPc || id == Id::RussianAi; }

const char* campaignSuffix(Id id) {
    switch (id) {
        case Id::French: return "fr";
        case Id::German: return "de";
        case Id::Spanish: return "es";
        case Id::Polish: return "pl";
        case Id::English: return "";
        default: return "ru";
    }
}

int codepageOf(Id id) { return id == Id::Polish ? 1250 : isRussian(id) ? 1251 : 1252; }

std::string displayName(Id id, int cp, bool brief) {
    const char* n = brief && id == Id::RussianAi ? "\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9 (AI)" : nativeName(id);
    return encodable(n, cp) ? toCodepage(n, cp) : std::string(englishName(id));
}

std::string toCodepage(const std::string& utf8, int cp) {
    std::string out;
    forEachCodePoint(utf8, [&](std::uint32_t u) {
        const int b = encodeChar(u, cp);
        if (b >= 0) out += static_cast<char>(b);
        else out += translit(u);
    });
    return out;
}

bool encodable(const std::string& utf8, int cp) {
    bool ok = true;
    forEachCodePoint(utf8, [&](std::uint32_t u) { ok = ok && encodeChar(u, cp) >= 0; });
    return ok;
}

std::string toUtf8(const std::string& bytes, int cp) {
    std::string out;
    for (unsigned char b : bytes) {
        const std::uint32_t u = decodeByte(b, cp);
        appendUtf8(out, u ? u : 0xFFFD);
    }
    return out;
}

std::string upper(std::string s, int cp) {
    for (auto& ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c >= 'a' && c <= 'z') ch = static_cast<char>(c - 32);
        else if (cp == 1250) {
            switch (c) {
            case 0xb9: ch = static_cast<char>(0xa5); break;
            case 0xe6: ch = static_cast<char>(0xc6); break;
            case 0xea: ch = static_cast<char>(0xca); break;
            case 0xb3: ch = static_cast<char>(0xa3); break;
            case 0xf1: ch = static_cast<char>(0xd1); break;
            case 0xf3: ch = static_cast<char>(0xd3); break;
            case 0x9c: ch = static_cast<char>(0x8c); break;
            case 0x9f: ch = static_cast<char>(0x8f); break;
            case 0xbf: ch = static_cast<char>(0xaf); break;
            }
        }
        else if (c >= 0xE0 && (cp == 1251 || (c != 0xF7 && c != 0xFF))) ch = static_cast<char>(c - 32);  // а-я / à-þ
        else if (cp == 1251 && c == 0xB8) ch = static_cast<char>(0xA8);                 // ё
    }
    return s;
}

int activeCodepage() { return gActiveCodepage; }
void setActiveCodepage(int cp) { gActiveCodepage = cp == 1250 || cp == 1251 ? cp : 1252; }

namespace {
bool gBitmapFontsCyrillic = false;
}
bool bitmapFontsCyrillic() { return gBitmapFontsCyrillic; }
void setBitmapFontsCyrillic(bool on) { gBitmapFontsCyrillic = on; }

const char* ruTextCode(RuText t) {
    switch (t) {
    case RuText::Fargus: return "fargus";
    case RuText::Fixes: return "fixes";
    case RuText::OpenD2K: return "opend2k";
    }
    return "fixes";
}

std::optional<RuText> ruTextFromCode(const std::string& code) {
    const std::string c = lowerStr(code);
    if (c == "fargus") return RuText::Fargus;
    if (c == "fixes") return RuText::Fixes;
    if (c == "opend2k" || c == "own") return RuText::OpenD2K;
    return std::nullopt;
}

OwnText parseOwnText(const std::string& utf8) {
    OwnText t;
    std::size_t pos = 0;
    if (utf8.rfind("\xEF\xBB\xBF", 0) == 0) pos = 3;  // BOM
    while (pos < utf8.size()) {
        std::size_t end = utf8.find('\n', pos);
        if (end == std::string::npos) end = utf8.size();
        std::string line = utf8.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const std::size_t tab = line.find('\t');
        if (tab == std::string::npos || tab == 0) continue;
        OwnText::Entry e;
        e.key = line.substr(0, tab);
        e.value = line.substr(tab + 1);
        if (const std::size_t h = e.key.rfind('#'); h != std::string::npos && h > 0 && h + 1 < e.key.size()) {
            const std::string n = e.key.substr(h + 1);
            if (std::all_of(n.begin(), n.end(), [](char c) { return c >= '0' && c <= '9'; }) && n.size() < 6) {
                e.occurrence = std::stoi(n);
                e.key.resize(h);
                if (e.occurrence <= 0) continue;
            }
        }
        t.entries.push_back(std::move(e));
    }
    return t;
}

StringTable applyOwnText(const StringTable& english, const OwnText& own, int codepage) {
    StringTable out = english;
    if (own.entries.empty()) return out;
    // key -> positions of its occurrences in the table.
    std::unordered_map<std::string, std::vector<std::size_t>> pos;
    for (std::size_t i = 0; i < out.entries.size(); ++i) pos[out.entries[i].first].push_back(i);
    for (const OwnText::Entry& e : own.entries) {
        const auto it = pos.find(e.key);
        if (it == pos.end()) continue;
        const std::string v = toCodepage(e.value, codepage);
        if (e.occurrence == 0) {
            for (std::size_t i : it->second) out.entries[i].second = v;
        } else if (static_cast<std::size_t>(e.occurrence) <= it->second.size()) {
            out.entries[it->second[static_cast<std::size_t>(e.occurrence) - 1]].second = v;
        }
    }
    return out;
}

bool isUtf8(const std::string& s) {
    bool multi = false;
    for (std::size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) { ++i; continue; }
        const int n = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        if (n == 0 || c == 0xC0 || c == 0xC1 || i + std::size_t(n) > s.size()) return false;
        for (int k = 1; k < n; ++k)
            if ((static_cast<unsigned char>(s[i + std::size_t(k)]) & 0xC0) != 0x80) return false;
        multi = true;
        i += std::size_t(n);
    }
    return multi;
}

int detectCodepage(const std::string& bytes) {
    if (isUtf8(bytes)) return kUtf8;
    std::size_t ascii = 0, cyr = 0;
    for (unsigned char c : bytes) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) ++ascii;
        else if (c >= 0xC0 || c == 0xA8 || c == 0xB8) ++cyr;
    }
    // French / German / Spanish text has a few accented letters among many ASCII ones; Russian
    // text is mostly 0xC0..0xFF.
    return cyr > 0 && cyr >= ascii ? 1251 : 1252;
}

std::string sourceToUtf8(const std::string& bytes, int cp) {
    if (cp == kUtf8) return bytes;
    return toUtf8(bytes, cp);
}

std::string recode(const std::string& bytes, int from, int to) {
    if (from == to) return bytes;
    bool ascii = true;
    for (unsigned char c : bytes) ascii = ascii && c < 0x80;
    if (ascii) return bytes;
    const std::string u = sourceToUtf8(bytes, from);
    return to == kUtf8 ? u : toCodepage(u, to);
}

std::string forBitmapFont(const std::string& s, int cp) { return isUtf8(s) ? toCodepage(s, cp) : s; }

int detectCodepage(const StringTable& t) {
    std::string all;
    for (const auto& [k, v] : t.entries) {
        all += v;
        all += ' ';
    }
    return detectCodepage(all);
}

void recodeValues(StringTable& t, int from, int to) {
    if (from == to) return;
    for (auto& [k, v] : t.entries) v = recode(v, from, to);
}

Translation scanTranslation(const std::string& root) {
    Translation t;
    if (!isDir(root)) return t;
    t.root = root;
    std::function<void(const fs::path&, int)> walk = [&](const fs::path& dir, int depth) {
        const std::string d = dir.string();
        const std::string name = lowerStr(dir.filename().string());
        if (t.textDir.empty()) {
            const std::string ui = subDir(d, "Ui_data");
            if (!ui.empty() && !findFileNoCase(ui, "Text.uib").empty() && !findFileNoCase(d, "font.fnt").empty()) t.textDir = d;
        }
        if (t.voicesDir.empty() && name == "gamesfx" && hasFileWithExt(d, ".aud")) t.voicesDir = d;
        if (t.moviesDir.empty() && name == "movies" && hasFileWithExt(d, ".vqa")) t.moviesDir = d;
        if (depth >= 4) return;
        std::error_code ec;
        std::vector<fs::path> subs;
        forEachDirEntry(dir, [&](const fs::directory_entry& e) {
            if (e.is_directory(ec)) subs.push_back(e.path());
        });
        std::sort(subs.begin(), subs.end());
        for (const auto& s : subs) walk(s, depth + 1);
    };
    walk(fs::path(root), 0);
    return t;
}

std::string findAiVoices(const std::string& root) {
    if (!isDir(root)) return {};
    if (const std::string g = subDir(root, "GAMESFX"); !g.empty() && hasFileWithExt(g, ".aud")) return g;
    return hasFileWithExt(root, ".aud") ? root : std::string();
}

Availability availability(Id id, const Sources& s) {
    Availability a;
    switch (id) {
    case Id::Polish:
        a.text = true;  // Built-in text; audio and movies use the English fallback.
        break;
    case Id::English:
        a.text = !s.dataDir.empty();
        a.voices = !s.dataDir.empty();
        a.movies = true;
        break;
    case Id::French:
    case Id::German:
    case Id::Spanish:
        a.text = !gruntmodsText(s.dataDir, id).empty();
        a.voices = !gruntmodsVoices(s.dataDir, id).empty();
        a.movies = hasMovies(s.movieDirs, info(id).movie);
        if (!a.text || !a.voices) a.needs = "needs the Gruntmods data (Text" + std::string(info(id).suffix) + ".UIB, GAMESFX" + info(id).suffix + ")";
        else if (!a.movies) a.needs = std::string("no ") + englishName(id) + " cutscenes (English ones play)";
        break;
    case Id::RussianPc:
        a.text = !s.translation.textDir.empty() || !s.ruOwnText.empty();
        a.voices = !s.translation.voicesDir.empty();
        a.movies = !s.translation.moviesDir.empty();
        if (!a.any()) a.needs = "needs the Russian translation folder (ru-pc)";
        else if (!a.text) a.needs = "no Russian text in the translation folder";
        else if (!a.voices) a.needs = "no Russian voices in the translation folder";
        break;
    case Id::RussianPs1:
        a.voices = s.ps1Russian;
        a.movies = s.ps1Russian;
        a.text = !s.translation.textDir.empty() || !s.ruOwnText.empty();
        if (!s.ps1Russian) a.needs = "needs the Russian PS1 disc image";
        else if (!a.text) a.needs = "text needs the Russian translation folder (ru-pc)";
        break;
    case Id::RussianAi:
        // Offered only with the generated voice set; text and movies as Russian (translation).
        a.voices = !s.aiVoicesDir.empty();
        // Text: the translation's, or OpenD2K's own (text_ru.tsv, shipped with the voices).
        a.text = a.voices && (!s.translation.textDir.empty() || !s.ruOwnText.empty());
        a.movies = a.voices && !s.translation.moviesDir.empty();
        if (!a.voices) a.needs = "no AI voices: download them in Options > Art pack";  // (the ru-ai-voices extra)
        else if (!a.text) a.needs = "no Russian text: update the AI voices download";
        else if (!a.movies) a.needs = "no Russian cutscenes in the translation folder (English ones play)";
        break;
    }
    return a;
}

Resolved resolve(const Selection& sel, const Sources& s) {
    Resolved r;
    r.sel = sel;
    // Text + fonts.
    const Availability at = availability(sel.text, s);
    const Id text = at.text ? sel.text : Id::English;
    r.sel.text = text;
    r.codepage = codepageOf(text);
    if (isRussian(text)) {
        const std::string& d = s.translation.textDir;
        const std::string fargus = findFileNoCase(subDir(d, "Ui_data"), "Text.uib");
        // The fonts with Cyrillic glyphs exist only in the translation folder (Fargus); OpenD2K's text uses them too.
        r.fontFnt = findFileNoCase(d, "font.fnt");
        r.fontColFnt = findFileNoCase(d, "fontcol.fnt");
        r.fontBin = findFileNoCase(subDir(d, "Bin"), "Font.bin");
        r.bitmapCyrillic = !r.fontFnt.empty() && !r.fontBin.empty();
        // Which text: the chosen one, else whichever exists (no Fargus folder -> OpenD2K's own).
        RuText rt = sel.ruText;
        if (rt != RuText::OpenD2K && fargus.empty()) rt = RuText::OpenD2K;
        if (rt == RuText::OpenD2K && s.ruOwnText.empty()) rt = RuText::Fixes;
        r.ruText = rt;
        if (rt == RuText::OpenD2K) r.ownTextTsv = s.ruOwnText;
        else r.textUib = fargus;
        if (rt == RuText::Fixes && !r.textUib.empty() && !s.ruFixesDir.empty())
            r.textOverlayUib = findFileNoCase(s.ruFixesDir, "Text.uib");
        // (Its UI_gfx has no Russian art — English Easy/Normal/Hard, the plain title without the
        // Gruntmods credit — so data/UI_GFX stays; uiGfxDir remains for translations that have some.)
        // The Gruntmods data has a Russian sidebar art file too (Setup__LoadUI_LanguageFile "ui_%s.r16").
        r.uiR16 = findFileNoCase(s.dataDir, "UI_RUS.R16");
        // Graphics: Original draws all text with the bitmap fonts: without Cyrillic ones, English text (our own
        // Cyrillic bitmap font is a later step; docs/languages.md).
        if (sel.bitmapFontsOnly && !r.bitmapCyrillic) {
            const Selection keep = r.sel;
            r = Resolved{};
            r.sel = keep;
            r.sel.text = Id::English;
            r.codepage = 1252;
        }
    } else if (text != Id::English && text != Id::Polish) {
        const std::string suf = info(text).suffix;
        r.textUib = gruntmodsText(s.dataDir, text);
        r.fontFnt = findFileNoCase(s.dataDir, "FONT" + suf + ".FNT");
        r.fontColFnt = findFileNoCase(s.dataDir, "FONTCOL" + suf + ".FNT");
        r.fontBin = findFileNoCase(subDir(s.dataDir, "bin"), "FONT" + suf + ".BIN");
        std::string lng = suf;
        for (char& c : lng) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        r.uiR16 = findFileNoCase(s.dataDir, "ui_" + lng + ".r16");
    }
    // Speech.
    const Availability av = availability(sel.voices, s);
    const Id voices = av.voices ? sel.voices : Id::English;
    r.sel.voices = voices;
    if (voices == Id::RussianPc) r.voicesDir = s.translation.voicesDir;
    // The AI set alone: lines it lacks play in English (SoundBank's next folders), never the Stream dub.
    else if (voices == Id::RussianAi) r.voicesDir = s.aiVoicesDir;
    else if (voices == Id::RussianPs1) {
        r.ps1Speech = s.ps1Image;
        // Lines the disc lacks (campaign-map briefings, game saved/loaded, Ordos saboteur): the
        // Russian PC dub when present, else English.
        r.voicesDir = s.translation.voicesDir;
    }
    else r.voicesDir = gruntmodsVoices(s.dataDir, voices);
    // Cutscenes.
    const Id movies = sel.movies == Id::Polish ? Id::English : sel.movies;
    r.sel.movies = movies;
    r.movieLetter = info(movies).movie;
    if ((movies == Id::RussianPc || movies == Id::RussianAi) && !s.translation.moviesDir.empty())
        r.movieDirs.push_back(s.translation.moviesDir);
    if (movies == Id::RussianPs1 && s.ps1Russian) r.ps1Movies = s.ps1Image;
    return r;
}

namespace {

void appendKey(StringTable& t, const std::string& k, const std::string& v) {
    t.index.emplace(k, t.entries.size());
    t.lowerIndex.emplace(lowerStr(k), t.entries.size());
    t.entries.emplace_back(k, v);
}

// key -> the values of all its occurrences, in file order.
std::unordered_map<std::string, std::vector<const std::string*>> occurrences(const StringTable& t) {
    std::unordered_map<std::string, std::vector<const std::string*>> m;
    for (const auto& [k, v] : t.entries) m[k].push_back(&v);
    return m;
}

}  // namespace

StringTable mergeTranslation(const StringTable& base, const StringTable& english, const StringTable& translated) {
    if (translated.entries.empty()) return base;
    StringTable out = base;
    const auto tOcc = occurrences(translated);
    const auto bOcc = occurrences(base);
    std::unordered_map<std::string, std::size_t> seen;
    for (auto& [k, v] : out.entries) {
        const std::size_t n = seen[k]++;
        if (k == "VersionNumber" || k == "Language") continue;  // the data's version ("V 1.06"), not the translation's
        const auto t = tOcc.find(k);
        if (t == tOcc.end()) continue;  // missing in the translation: keep (English)
        // Repeated keys (the credits are 348 x "CreditEntry"): positional, and only when both
        // tables repeat the key equally often; otherwise every line would get the first value.
        const std::size_t nb = bOcc.at(k).size();
        if (nb > 1 && t->second.size() != nb) continue;
        const std::string& tv = *t->second[nb > 1 ? n : 0];
        if (tv.empty() && !v.empty()) continue;  // empty in the translation: keep
        const std::string* e = english.find(k);
        if (&base == &english || !e || *e == v) v = tv;
    }
    for (const auto& [k, v] : translated.entries)
        if (!out.index.count(k)) appendKey(out, k, v);
    return out;
}

StringTable applyOverlay(const StringTable& translated, const StringTable& overlay) {
    if (overlay.entries.empty()) return translated;
    StringTable out = translated;
    for (auto& [k, v] : out.entries)
        if (const std::string* o = overlay.find(k); o && !o->empty()) v = *o;
    for (const auto& [k, v] : overlay.entries)
        if (!v.empty() && !out.index.count(k)) appendKey(out, k, v);
    return out;
}

std::string findRuFixes(const std::vector<std::string>& roots) {
    for (const auto& root : roots) {
        if (root.empty()) continue;
        for (const std::string& d : {subDir(subDir(root, "lang"), "ru-fixes"), subDir(root, "ru-fixes")})
            if (!d.empty() && !findFileNoCase(d, "Text.uib").empty()) return d;
    }
    return {};
}

}  // namespace d2k::formats::lang
