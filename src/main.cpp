// ============================================================================
//  Frame Window Counter - przepisany od zera
//
//  Najwazniejsze zmiany wzgledem starej wersji:
//   * Odtwarzanie i analiza sa sterowane LICZNIKIEM KLATEK GRY
//     (m_gameState.m_currentProgress), a nie wlasnym zegarem. Dzieki temu
//     input trafia dokladnie w ta klatke, w ktora zostal nagrany.
//   * Kazdy krok fizyki jest weryfikowany (czy gra faktycznie zrobila 1 krok),
//     wiec nie "gubi" ani nie dubluje klatek.
//   * Wlasny parser GDR2 (Mega Hack) zgodny ze specyfikacja i ZWERYFIKOWANY na
//     prawdziwym pliku .gdr2 - zero zgadywania, zero zewnetrznych bibliotek.
//     Dodatkowo JSON (gdr1 / mhr.json) i TXT.
//   * Zachowana kolejnosc inputow z pliku (stable sort po klatce) + obsluga
//     przyciskow platformerowych (btn 1/2/3).
//   * Analiza sub-tickowa (dokladnosc 0.05 frame = 1/4800s = ~0.21ms):
//     wyszukiwanie binarne co 0.05 frame'a dla kazdego klikniecia (np. 0.05,
//     0.25, 1.55 frame). Release jest analizowany tylko dla wave, ship, robot
//     oraz kazdego dash orba.
//   * Tryb CBF: kazdy klik ma dokladnosc 0.05 frame'a, a srednia trudnosc
//     poziomu jest wyliczana ze sredniego czasu w ms na click (zaokraglona do
//     czesci setnych).
//   * Znaczniki frame'ow w swiecie maja ciemne tlo, wyrazny obrys i NIE
//     znikaja po czasie ani po przejsciu poziomu (czyszcza sie dopiero przy
//     resecie poziomu).
// ============================================================================

#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/CCKeyboardDispatcher.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/utils/file.hpp>
#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace geode::prelude;

// ============================================================================
// 1. DANE I USTAWIENIA
// ============================================================================

struct MacroAction {
    int frame = 0;       // klatka fizyki (tick) wzgledem startu poziomu
    int button = 1;      // 1 = skok, 2 = lewo, 3 = prawo (platformer)
    bool down = true;
    bool player2 = false;
};

struct Macro {
    std::vector<MacroAction> actions;
    double fps = 240.0;
    std::string format;
    std::string path;
    uint64_t hash = 0;
    bool empty() const { return actions.empty(); }
};

struct TierDefinition {
    std::string label;
    double minInclusive;
    double maxInclusive;
    ccColor3B color;
};

class ModSettings {
public:
    bool cbfEnabled = true;
    double macroFPS = 240.0;
    bool autoPlayMacro = true;
    bool showWorldRings = true;
    bool playClickSounds = true;
    bool autoFixDeaths = true;
    std::string macroPath;
    enumKeyCodes toggleKey = KEY_Insert;

    Macro macro;
    std::vector<double> windows;       // w jednostkach 240Hz frame (krok 0.05f); <0 = brak analizy
    bool isAnalysisScreenOpen = false;

    static ModSettings& get() {
        static ModSettings instance;
        return instance;
    }

    bool hasAnalysis() const {
        return !macro.empty() && windows.size() == macro.actions.size();
    }

    void loadFromSaved() {
        auto mod = Mod::get();
        cbfEnabled = mod->getSavedValue<bool>("cbf-enabled", true);
        macroFPS = mod->getSavedValue<double>("macro-fps", 240.0);
        autoPlayMacro = mod->getSavedValue<bool>("auto-play", true);
        showWorldRings = mod->getSavedValue<bool>("show-rings", true);
        playClickSounds = mod->getSavedValue<bool>("play-sounds", true);
        autoFixDeaths = mod->getSavedValue<bool>("auto-fix", true);
        macroPath = mod->getSavedValue<std::string>("macro-path", "");
        toggleKey = static_cast<enumKeyCodes>(
            mod->getSavedValue<int>("toggle-key", static_cast<int>(KEY_Insert))
        );
    }

    void save() {
        auto mod = Mod::get();
        mod->setSavedValue("cbf-enabled", cbfEnabled);
        mod->setSavedValue("macro-fps", macroFPS);
        mod->setSavedValue("auto-play", autoPlayMacro);
        mod->setSavedValue("show-rings", showWorldRings);
        mod->setSavedValue("play-sounds", playClickSounds);
        mod->setSavedValue("auto-fix", autoFixDeaths);
        mod->setSavedValue("macro-path", macroPath);
        mod->setSavedValue("toggle-key", static_cast<int>(toggleKey));
    }

    static std::vector<TierDefinition> getCBFTiers() {
        return {
            {"<=12", 10.0001, 12.00, {185, 130, 255}},
            {"8-10",  8.0001, 10.00, {135, 145, 255}},
            {"6-8",   6.0001,  8.00, {115, 180, 255}},
            {"5-6",   5.0001,  6.00, {110, 240, 255}},
            {"4-5",   4.0001,  5.00, {115, 245, 130}},
            {"3-4",   3.0001,  4.00, {255, 245, 105}},
            {"2-3",   2.0001,  3.00, {255, 175,  65}},
            {"1-2",   1.0001,  2.00, {255, 100,  75}},
            {"0-1",   0.0000,  1.00, {255,  95, 125}}
        };
    }

    static std::vector<TierDefinition> getNonCBFTiers() {
        return {
            {"<=12", 9.0, 12.0, {135, 145, 255}},
            {"7-8",  7.0,  8.0, {115, 180, 255}},
            {"5-6",  5.0,  6.0, {115, 245, 130}},
            {"4",    4.0,  4.0, {255, 255, 255}},
            {"3",    3.0,  3.0, {255, 245, 105}},
            {"2",    2.0,  2.0, {255, 175,  65}},
            {"1",    1.0,  1.0, {255,  95,  85}}
        };
    }

    static double roundToHundredths(double val) {
        return std::round(val * 100.0) / 100.0;
    }

    static double roundToTwentieths(double val) {
        return std::round(val * 20.0) / 20.0;
    }

    // windows[] przechowuje okno w jednostkach 240Hz frame (z krokiem 0.05 frame)
    static double frames240ToMs(double frames240) {
        return frames240 * (1000.0 / 240.0);
    }

    // Przeliczenie sredniego czasu w ms na 240Hz frame'y CBF zgodnie ze skala Syzzi'ego:
    //  0.0 -  4.2 ms ( 1/240s) -> 0 - 1 Frames
    //  4.2 -  8.3 ms ( 2/240s) -> 1 - 2 Frames
    //  8.3 - 12.5 ms ( 3/240s) -> 2 - 3 Frames
    // 12.5 - 16.7 ms ( 4/240s) -> 3 - 4 Frames
    // 16.7 - 20.8 ms ( 5/240s) -> 4 - 5 Frames
    // 20.8 - 29.2 ms ( 7/240s) -> 5 - 6 Frames
    // 29.2 - 37.5 ms ( 9/240s) -> 6 - 8 Frames
    // 37.5 - 45.8 ms (11/240s) -> 8 - 10 Frames
    // 45.8 - 50.0 ms (12/240s) -> 10 - 12 Frames (<=12)
    static double msToCbfFrames(double ms) {
        if (ms <= 0.0) return 0.0;

        constexpr double kTick240 = 1000.0 / 240.0; // 4.1666666667 ms
        struct Knot { double ms; double frames; };
        constexpr Knot kScale[] = {
            { 0.0 * kTick240,  0.0 },
            { 1.0 * kTick240,  1.0 }, // ~4.2 ms
            { 2.0 * kTick240,  2.0 }, // ~8.3 ms
            { 3.0 * kTick240,  3.0 }, // 12.5 ms
            { 4.0 * kTick240,  4.0 }, // ~16.7 ms
            { 5.0 * kTick240,  5.0 }, // ~20.8 ms
            { 7.0 * kTick240,  6.0 }, // ~29.2 ms
            { 9.0 * kTick240,  8.0 }, // 37.5 ms
            {11.0 * kTick240, 10.0 }, // ~45.8 ms
            {12.0 * kTick240, 12.0 }  // 50.0 ms
        };

        constexpr size_t n = sizeof(kScale) / sizeof(kScale[0]);
        for (size_t i = 0; i + 1 < n; ++i) {
            if (ms <= kScale[i + 1].ms + 1e-9) {
                double spanMs = kScale[i + 1].ms - kScale[i].ms;
                double t = spanMs > 0.0 ? std::clamp((ms - kScale[i].ms) / spanMs, 0.0, 1.0) : 0.0;
                return kScale[i].frames + t * (kScale[i + 1].frames - kScale[i].frames);
            }
        }
        return 12.0 + (ms - kScale[n - 1].ms) / kTick240;
    }

    // W trybie CBF kazdy klik jest wyswietlany z dokladnoscia do 0.05 frame'a
    // (np. 0.05, 0.25, 1.55 frame), a bez CBF jako calkowita liczba klatek.
    static double windowToDisplayValue(double wFrames240, bool cbf) {
        if (!cbf) return std::max(1.0, std::round(wFrames240));
        return std::max(0.05, roundToTwentieths(wFrames240));
    }

    static bool isValidWindow(double wFrames240) {
        return wFrames240 > 0.0 && wFrames240 <= 12.0001;
    }

    bool computeCbfStats(double& avgMsOut, double& avgFramesOut, size_t& countOut) const {
        avgMsOut = 0.0;
        avgFramesOut = 0.0;
        countOut = 0;
        if (!hasAnalysis()) return false;

        double totalMs = 0.0;
        size_t count = 0;
        for (double w : windows) {
            if (!isValidWindow(w)) continue;
            totalMs += frames240ToMs(w);
            ++count;
        }
        if (count == 0) return false;

        avgMsOut = totalMs / static_cast<double>(count);
        avgFramesOut = roundToHundredths(msToCbfFrames(avgMsOut));
        countOut = count;
        return true;
    }

    static int matchTierIndex(double w, bool cbf) {
        auto tiers = cbf ? getCBFTiers() : getNonCBFTiers();
        double val = windowToDisplayValue(w, cbf);
        if (val > 12.0001 || val <= 0.0) return -1;
        for (int i = 0; i < static_cast<int>(tiers.size()); ++i) {
            if (val >= tiers[i].minInclusive - 1e-6 && val <= tiers[i].maxInclusive + 1e-6) return i;
        }
        return -1;
    }

    static ccColor3B getColorForWindow(double w, bool cbf) {
        auto tiers = cbf ? getCBFTiers() : getNonCBFTiers();
        int idx = matchTierIndex(w, cbf);
        if (idx >= 0 && idx < static_cast<int>(tiers.size())) return tiers[idx].color;
        return {200, 200, 200};
    }

    static ccColor3B getColorForCbfFrames(double cbfFrames) {
        auto tiers = getCBFTiers();
        double val = std::clamp(cbfFrames, 0.0, 12.0);
        for (const auto& t : tiers) {
            if (val >= t.minInclusive && val <= t.maxInclusive) return t.color;
        }
        return {200, 200, 200};
    }
};

// ============================================================================
// 2. WCZYTYWANIE MAKR
// ============================================================================

static uint64_t fnv1a(const std::vector<uint8_t>& b) {
    uint64_t h = 1469598103934665603ULL;
    for (auto c : b) { h ^= c; h *= 1099511628211ULL; }
    return h;
}

static void finalizeMacro(Macro& m) {
    // STABLE sort: zachowuje kolejnosc z pliku dla inputow z tej samej klatki
    std::stable_sort(m.actions.begin(), m.actions.end(),
        [](const MacroAction& a, const MacroAction& b) { return a.frame < b.frame; });
}

// Odcisk faktycznej zawartosci makra (klatki, przyciski) - uwzglednia tez poprawki.
static uint64_t macroSig(const Macro& m) {
    uint64_t h = 1469598103934665603ULL;
    auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ULL; };
    mix(m.actions.size());
    for (const auto& a : m.actions) {
        mix(static_cast<uint64_t>(a.frame));
        mix(static_cast<uint64_t>(a.button) | (a.down ? 16u : 0u) | (a.player2 ? 32u : 0u));
    }
    return h;
}

static int jInt(const matjson::Value& o, const char* k, int def) {
    if (!o.contains(k)) return def;
    return o[k].asInt().unwrapOr(def);
}

static bool jBool(const matjson::Value& o, const char* k, bool def) {
    if (!o.contains(k)) return def;
    auto& v = o[k];
    if (v.isBool()) return v.asBool().unwrapOr(def);
    return v.asInt().unwrapOr(def ? 1 : 0) != 0;
}

// ---- GDR2 (Mega Hack v9+, specyfikacja: maxnut/GDReplayFormat) ----------
static bool gdr2TryParse(const std::vector<uint8_t>& buf, int layout, bool perInputExt,
                         double& fpsOut, std::vector<MacroAction>& out) {
    size_t p = 3;
    const size_t n = buf.size();

    auto varint = [&](uint64_t& o) -> bool {
        o = 0;
        int shift = 0;
        while (true) {
            if (p >= n || shift > 63) return false;
            uint8_t b = buf[p++];
            o |= static_cast<uint64_t>(b & 0x7F) << shift;
            if (!(b & 0x80)) return true;
            shift += 7;
        }
    };
    auto str = [&](std::string& s) -> bool {
        uint64_t len = 0;
        if (!varint(len) || len > n - p) return false;
        s.assign(reinterpret_cast<const char*>(&buf[p]), static_cast<size_t>(len));
        p += static_cast<size_t>(len);
        return true;
    };
    auto u8 = [&](uint8_t& o) -> bool {
        if (p >= n) return false;
        o = buf[p++];
        return true;
    };

    uint64_t version = 0;
    if (!varint(version)) return false;

    std::string tag, author, desc;
    if (!str(tag) || !str(author) || !str(desc)) return false;

    if (layout == 0) { // duration = float32
        if (n - p < 4) return false;
        p += 4;
    } else {           // duration = varint (wg README)
        uint64_t d = 0;
        if (!varint(d)) return false;
    }

    uint64_t gameVersion = 0;
    if (!varint(gameVersion)) return false;

    double fps = 0.0;
    if (layout == 0) { // framerate = double (Mega Hack zapisuje big-endian)
        if (n - p < 8) return false;
        uint64_t be = 0, le = 0;
        for (int i = 0; i < 8; ++i) {
            be = (be << 8) | buf[p + i];
            le |= static_cast<uint64_t>(buf[p + i]) << (8 * i);
        }
        p += 8;
        double dbe, dle;
        std::memcpy(&dbe, &be, 8);
        std::memcpy(&dle, &le, 8);
        if (dbe >= 1.0 && dbe <= 20000.0) fps = dbe;
        else if (dle >= 1.0 && dle <= 20000.0) fps = dle;
    } else {           // framerate = varint (wg README)
        uint64_t f = 0;
        if (!varint(f)) return false;
        fps = static_cast<double>(f);
    }
    if (!(fps >= 1.0 && fps <= 20000.0)) return false;

    uint64_t seed = 0, coins = 0, botVersion = 0, levelId = 0;
    uint8_t ldm = 0, platformer = 0;
    std::string botName, levelName;
    if (!varint(seed) || !varint(coins) || !u8(ldm) || !u8(platformer) ||
        !str(botName) || !varint(botVersion) || !varint(levelId) || !str(levelName)) return false;
    if (platformer > 1 || ldm > 1) return false;

    uint64_t extSize = 0;
    if (!varint(extSize) || extSize > n - p) return false;
    p += static_cast<size_t>(extSize);

    uint64_t deathCount = 0;
    if (!varint(deathCount) || deathCount > 10000000ULL) return false;
    for (uint64_t i = 0; i < deathCount; ++i) {
        uint64_t d = 0;
        if (!varint(d)) return false;
    }

    uint64_t inputCount = 0, p1Count = 0;
    if (!varint(inputCount) || !varint(p1Count)) return false;
    if (inputCount == 0 || inputCount > 5000000ULL || p1Count > inputCount) return false;

    std::vector<MacroAction> actions;
    actions.reserve(static_cast<size_t>(inputCount));

    uint64_t frame = 0;
    for (uint64_t i = 0; i < inputCount; ++i) {
        if (i == p1Count) frame = 0; // P2 liczy delty od zera

        uint64_t packed = 0;
        if (!varint(packed)) return false;
        if (perInputExt) {
            uint64_t es = 0;
            if (!varint(es) || es > n - p) return false;
            p += static_cast<size_t>(es);
        }

        MacroAction a;
        a.down = (packed & 1) != 0;
        a.player2 = i >= p1Count;
        uint64_t delta;
        if (platformer) {
            a.button = static_cast<int>((packed >> 1) & 3);
            delta = packed >> 3;
        } else {
            a.button = 1;
            delta = packed >> 1;
        }
        if (delta > 100000000ULL) return false;
        frame += delta;
        a.frame = static_cast<int>(frame);

        if (a.button >= 1 && a.button <= 3) actions.push_back(a); // 0 = brak przycisku
    }

    if (p != n) return false;          // parsowanie musi skonczyc sie DOKLADNIE na koncu pliku
    if (actions.empty()) return false;

    fpsOut = fps;
    out = std::move(actions);
    return true;
}

static bool loadBinaryGDR2(const std::vector<uint8_t>& bytes, double& fps, Macro& m, std::string& err) {
    if (bytes.size() < 8 || bytes[0] != 'G' || bytes[1] != 'D' || bytes[2] != 'R') {
        err = "To nie jest plik GDR.";
        return false;
    }
    for (int layout = 0; layout < 2; ++layout) {
        for (int ext = 0; ext < 2; ++ext) {
            std::vector<MacroAction> acts;
            double f = 0.0;
            if (gdr2TryParse(bytes, layout, ext != 0, f, acts)) {
                fps = f;
                m.actions = std::move(acts);
                m.format = "GDR2";
                return true;
            }
        }
    }
    err = "Nie udalo sie odczytac pliku GDR2 (nieznana wersja lub uszkodzony plik).";
    return false;
}

static bool parseJsonMacro(const std::string& content, double& fps, Macro& m, std::string& err) {
    auto parsed = matjson::parse(content);
    if (!parsed.isOk()) { err = "Blad skladni JSON makra."; return false; }
    auto root = std::move(parsed).unwrap();

    if (root.isObject()) {
        double f = 0.0;
        if (root.contains("framerate")) f = root["framerate"].asDouble().unwrapOr(0.0);
        else if (root.contains("fps")) f = root["fps"].asDouble().unwrapOr(0.0);
        else if (root.contains("meta") && root["meta"].isObject() && root["meta"].contains("fps"))
            f = root["meta"]["fps"].asDouble().unwrapOr(0.0);
        if (f > 1.0 && f <= 20000.0) fps = f;
    }

    matjson::Value inputs;
    if (root.isArray()) inputs = root;
    else if (root.contains("inputs") && root["inputs"].isArray()) inputs = root["inputs"];
    else if (root.contains("events") && root["events"].isArray()) inputs = root["events"];
    else if (root.contains("actions") && root["actions"].isArray()) inputs = root["actions"];
    else { err = "Nieznana struktura JSON (brak inputs/events)."; return false; }

    auto arrRes = inputs.asArray();
    if (!arrRes.isOk()) { err = "Zly format tablicy akcji w JSON."; return false; }
    auto arr = std::move(arrRes).unwrap();

    for (int pass = 0; pass < 2 && m.actions.empty(); ++pass) {
        for (const auto& item : arr) {
            if (!item.isObject()) continue;
            if (pass == 0 && item.contains("type") && jInt(item, "type", -1) != 45) continue;

            int btn = jInt(item, "btn", jInt(item, "button", 1));
            if (btn == 0) btn = 1;
            if (btn < 1 || btn > 3) continue;

            MacroAction a;
            a.button = btn;
            a.frame = jInt(item, "frame", jInt(item, "f", 0));
            a.down = jBool(item, "down", jBool(item, "hold", true));
            a.player2 = jBool(item, "2p", jBool(item, "p2", jBool(item, "player2", false)));
            m.actions.push_back(a);
        }
    }
    if (m.actions.empty()) { err = "JSON nie zawiera zadnych inputow."; return false; }
    m.format = "JSON";
    return true;
}

static bool parseTxtMacro(const std::string& content, double& fps, Macro& m, std::string& err) {
    std::istringstream iss(content);
    std::string line;
    bool first = true;
    while (std::getline(iss, line)) {
        if (line.empty()) continue;
        std::istringstream ls(line);
        int f = 0, d = 0, p2 = 0;
        if (ls >> f) {
            if (!(ls >> d)) {
                if (first && f >= 30 && f <= 20000) fps = f;
                first = false;
                continue;
            }
            ls >> p2;
            MacroAction a;
            a.frame = f;
            a.down = d != 0;
            a.player2 = p2 != 0;
            m.actions.push_back(a);
        }
        first = false;
    }
    if (m.actions.empty()) { err = "TXT nie zawiera zadnych inputow."; return false; }
    m.format = "TXT";
    return true;
}

static bool loadMacroFile(const std::string& path, double fpsHint, Macro& out, std::string& err) {
    Macro m;
    m.path = path;
    m.fps = fpsHint > 0.0 ? fpsHint : 240.0;

    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) { err = "Nie udalo sie otworzyc pliku makra."; return false; }
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (bytes.empty()) { err = "Plik makra jest pusty."; return false; }

    size_t i = 0;
    while (i < bytes.size() && (bytes[i] == ' ' || bytes[i] == '\t' || bytes[i] == '\r' || bytes[i] == '\n')) ++i;
    bool isJson = i < bytes.size() && (bytes[i] == '{' || bytes[i] == '[');
    bool isText = true;
    for (size_t n = 0; n < std::min<size_t>(bytes.size(), 128); ++n) {
        uint8_t c = bytes[n];
        if (c < 9 || (c > 13 && c < 32) || c > 126) { isText = false; break; }
    }

    bool ok = false;
    bool isGdr = bytes.size() >= 4 && bytes[0] == 'G' && bytes[1] == 'D' && bytes[2] == 'R';
    if (isGdr) {
        ok = loadBinaryGDR2(bytes, m.fps, m, err);
    } else if (isJson) {
        ok = parseJsonMacro(std::string(bytes.begin(), bytes.end()), m.fps, m, err);
    } else if (isText) {
        ok = parseTxtMacro(std::string(bytes.begin(), bytes.end()), m.fps, m, err);
    } else {
        err = "Nieznany format makra (obslugiwane: .gdr2, .json, .txt).";
    }
    if (!ok) return false;

    finalizeMacro(m);
    m.hash = fnv1a(bytes);
    out = std::move(m);
    return true;
}

// ============================================================================
// 3. CACHE ANALIZY (per poziom, powiazany z hashem makra)
// ============================================================================

class LevelCache {
public:
    static std::string levelKey(PlayLayer* pl) {
        if (!pl || !pl->m_level) return "unknown";
        int id = pl->m_level->m_levelID.value();
        if (id > 0) return fmt::format("id_{}", id);
        return fmt::format("local_{}", pl->m_level->m_levelName);
    }

    static std::string filePath() {
        return (Mod::get()->getSaveDir() / "fwc_cache_v9.json").string();
    }

    static matjson::Value loadRoot() {
        std::ifstream f(filePath());
        if (!f.is_open()) return matjson::makeObject({});
        std::stringstream ss;
        ss << f.rdbuf();
        auto parsed = matjson::parse(ss.str());
        if (!parsed.isOk()) return matjson::makeObject({});
        auto v = std::move(parsed).unwrap();
        return v.isObject() ? v : matjson::makeObject({});
    }

    static void save(PlayLayer* pl) {
        auto& S = ModSettings::get();
        if (!pl || !S.hasAnalysis()) return;
        auto root = loadRoot();

        std::vector<matjson::Value> arr;
        arr.reserve(S.windows.size());
        for (double w : S.windows) arr.push_back(matjson::Value(w));

        root[levelKey(pl)] = matjson::makeObject({
            {"hash", fmt::format("{}", macroSig(S.macro))},
            {"count", static_cast<int>(S.macro.actions.size())},
            {"fps", S.macro.fps},
            {"cbf", S.cbfEnabled},
            {"windows", matjson::Value(arr)}
        });

        std::ofstream out(filePath());
        if (out.is_open()) out << root.dump(2);
    }

    static bool restore(PlayLayer* pl, size_t* validOut = nullptr) {
        auto& S = ModSettings::get();
        S.windows.clear();
        if (!pl || S.macro.empty()) return false;

        auto root = loadRoot();
        auto key = levelKey(pl);
        if (!root.contains(key) || !root[key].isObject()) return false;
        auto& e = root[key];

        if (e["hash"].asString().unwrapOr("") != fmt::format("{}", macroSig(S.macro))) return false;
        if (e["count"].asInt().unwrapOr(-1) != static_cast<int>(S.macro.actions.size())) return false;
        if (!e.contains("windows") || !e["windows"].isArray()) return false;

        auto arrRes = e["windows"].asArray();
        if (!arrRes.isOk()) return false;
        auto arr = std::move(arrRes).unwrap();
        if (arr.size() != S.macro.actions.size()) return false;

        size_t valid = 0;
        for (const auto& item : arr) {
            double w = item.asDouble().unwrapOr(-1.0);
            S.windows.push_back(w);
            if (ModSettings::isValidWindow(w)) valid++;
        }
        if (validOut) *validOut = valid;
        return valid > 0;
    }

    static bool has(PlayLayer* pl, size_t* validOut = nullptr) {
        auto& S = ModSettings::get();
        auto backup = S.windows;
        bool ok = restore(pl, validOut);
        S.windows = std::move(backup);
        return ok;
    }
};

// ============================================================================
// 4. HUD (tabela po prawej stronie + trudnosc CBF + czytelne tlo)
// ============================================================================

class CounterHUD : public CCNode {
private:
    bool m_currentCBF = true;
    std::vector<TierDefinition> m_tiers;
    std::vector<int> m_counts;
    std::vector<CCLabelBMFont*> m_countLabels;
    std::vector<CCSprite*> m_glowSprites;
    CCLabelBMFont* m_macroStatusLabel = nullptr;
    CCLabelBMFont* m_cbfDiffLabel = nullptr;
    int m_lastHighlightedIdx = -1;
    std::string m_warn;
    std::string m_info;
    size_t m_lastExec = 0, m_lastTotal = 0;
    bool m_lastActive = true;

    double m_runSumMs = 0.0;
    size_t m_runValidCount = 0;

public:
    void setWarning(const std::string& w) { m_warn = w; updateMacroStatus(m_lastExec, m_lastTotal, m_lastActive); }

    static CounterHUD* create() {
        auto ret = new CounterHUD();
        if (ret && ret->init()) { ret->autorelease(); return ret; }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }

    bool init() override {
        if (!CCNode::init()) return false;
        auto winSize = CCDirector::sharedDirector()->getWinSize();
        this->setPosition({winSize.width - 14.f, winSize.height - 14.f});
        this->setZOrder(150);
        rebuildLayout(ModSettings::get().cbfEnabled);
        return true;
    }

    void updateCbfDifficultyLabel() {
        if (!m_cbfDiffLabel) return;
        auto& S = ModSettings::get();
        if (!m_currentCBF) {
            m_cbfDiffLabel->setVisible(false);
            return;
        }

        double avgMs = 0.0;
        double avgFrames = 0.0;
        size_t count = 0;

        if (m_runValidCount > 0) {
            avgMs = m_runSumMs / static_cast<double>(m_runValidCount);
            avgFrames = ModSettings::roundToHundredths(ModSettings::msToCbfFrames(avgMs));
            count = m_runValidCount;
        } else {
            S.computeCbfStats(avgMs, avgFrames, count);
        }

        if (count == 0) {
            m_cbfDiffLabel->setVisible(false);
            return;
        }

        m_cbfDiffLabel->setVisible(true);
        m_cbfDiffLabel->setString(fmt::format("Trudnosc CBF: {:.2f}f ({:.1f}ms)", avgFrames, avgMs).c_str());
        m_cbfDiffLabel->setColor(ModSettings::getColorForCbfFrames(avgFrames));
    }

    void rebuildLayout(bool cbfMode) {
        this->removeAllChildren();
        m_countLabels.clear();
        m_glowSprites.clear();
        m_cbfDiffLabel = nullptr;

        m_currentCBF = cbfMode;
        m_tiers = cbfMode ? ModSettings::getCBFTiers() : ModSettings::getNonCBFTiers();
        m_counts.assign(m_tiers.size(), 0);
        m_lastHighlightedIdx = -1;

        float rowSpacing = cbfMode ? 18.0f : 21.5f;
        float fontScale = cbfMode ? 0.48f : 0.54f;

        float panelW = cbfMode ? 132.f : 112.f;
        float panelH = static_cast<float>(m_tiers.size()) * rowSpacing + (cbfMode ? 36.f : 22.f);
        auto bg = CCLayerColor::create({0, 0, 0, 145}, panelW, panelH);
        bg->setPosition({-panelW + 6.f, -panelH + 10.f});
        this->addChild(bg, 0);

        for (size_t i = 0; i < m_tiers.size(); ++i) {
            float y = -static_cast<float>(i) * rowSpacing;
            const auto& tier = m_tiers[i];

            auto nameLbl = CCLabelBMFont::create(fmt::format("{}:", tier.label).c_str(), "bigFont.fnt");
            nameLbl->setAnchorPoint({1.f, 0.5f});
            nameLbl->setPosition({-30.f, y});
            nameLbl->setScale(fontScale);
            nameLbl->setColor(tier.color);
            this->addChild(nameLbl, 2);

            auto glow = CCSprite::createWithSpriteFrameName("shine.png");
            if (!glow) glow = CCSprite::createWithSpriteFrameName("particle_00_001.png");
            if (glow) {
                glow->setPosition({-12.f, y});
                glow->setScale(0.80f);
                glow->setOpacity(0);
                glow->setBlendFunc({GL_SRC_ALPHA, GL_ONE});
                this->addChild(glow, 1);
            }

            auto countLbl = CCLabelBMFont::create("0", "bigFont.fnt");
            countLbl->setPosition({-12.f, y});
            countLbl->setScale(fontScale);
            countLbl->setColor(tier.color);
            this->addChild(countLbl, 3);

            m_countLabels.push_back(countLbl);
            m_glowSprites.push_back(glow);
        }

        float bottomY = -static_cast<float>(m_tiers.size()) * rowSpacing - 4.f;
        m_macroStatusLabel = CCLabelBMFont::create("Makro: BRAK", "chatFont.fnt");
        m_macroStatusLabel->setAnchorPoint({1.f, 0.5f});
        m_macroStatusLabel->setPosition({0.f, bottomY});
        m_macroStatusLabel->setScale(0.58f);
        m_macroStatusLabel->setColor({210, 210, 210});
        this->addChild(m_macroStatusLabel, 3);

        m_cbfDiffLabel = CCLabelBMFont::create("", "chatFont.fnt");
        m_cbfDiffLabel->setAnchorPoint({1.f, 0.5f});
        m_cbfDiffLabel->setPosition({0.f, bottomY - 15.f});
        m_cbfDiffLabel->setScale(0.58f);
        m_cbfDiffLabel->setVisible(false);
        this->addChild(m_cbfDiffLabel, 3);

        updateCbfDifficultyLabel();
    }

    void updateMacroStatus(size_t executed, size_t total, bool active) {
        m_lastExec = executed; m_lastTotal = total; m_lastActive = active;
        if (!m_macroStatusLabel) return;
        if (total == 0) {
            m_macroStatusLabel->setString("Makro: BRAK (INS)");
            m_macroStatusLabel->setColor({210, 210, 210});
        } else if (!active) {
            m_macroStatusLabel->setString(fmt::format("Makro: PAUZA ({})", total).c_str());
            m_macroStatusLabel->setColor({255, 210, 100});
        } else if (!m_warn.empty()) {
            m_macroStatusLabel->setString(fmt::format("Makro ({}/{}) {}", executed, total, m_warn).c_str());
            m_macroStatusLabel->setColor({255, 110, 110});
        } else if (!m_info.empty()) {
            m_macroStatusLabel->setString(fmt::format("Makro ({}/{}) {}", executed, total, m_info).c_str());
            m_macroStatusLabel->setColor({255, 225, 110});
        } else {
            m_macroStatusLabel->setString(fmt::format("Makro: ON ({}/{})", executed, total).c_str());
            m_macroStatusLabel->setColor({115, 245, 130});
        }
    }

    void setInfo(const std::string& i) { m_info = i; updateMacroStatus(m_lastExec, m_lastTotal, m_lastActive); }

    void registerAction(double w) {
        auto& S = ModSettings::get();
        if (m_currentCBF != S.cbfEnabled) rebuildLayout(S.cbfEnabled);

        m_runSumMs += ModSettings::frames240ToMs(w);
        m_runValidCount++;
        updateCbfDifficultyLabel();

        int idx = ModSettings::matchTierIndex(w, m_currentCBF);
        if (idx < 0 || idx >= static_cast<int>(m_counts.size())) return;

        m_counts[idx]++;
        m_countLabels[idx]->setString(std::to_string(m_counts[idx]).c_str());

        if (m_lastHighlightedIdx >= 0 && m_lastHighlightedIdx != idx) {
            int prev = m_lastHighlightedIdx;
            m_countLabels[prev]->setColor(m_tiers[prev].color);
            if (m_glowSprites[prev]) { m_glowSprites[prev]->stopAllActions(); m_glowSprites[prev]->setOpacity(0); }
        }

        float baseScale = m_currentCBF ? 0.48f : 0.54f;
        m_countLabels[idx]->stopAllActions();
        m_countLabels[idx]->setColor({245, 255, 245});
        m_countLabels[idx]->setScale(baseScale * 1.28f);
        m_countLabels[idx]->runAction(CCEaseBackOut::create(CCScaleTo::create(0.22f, baseScale)));

        if (m_glowSprites[idx]) {
            m_glowSprites[idx]->stopAllActions();
            m_glowSprites[idx]->setOpacity(210);
            m_glowSprites[idx]->setScale(0.90f);
            m_glowSprites[idx]->runAction(CCScaleTo::create(0.25f, 0.76f));
        }
        m_lastHighlightedIdx = idx;
    }

    ~CounterHUD() override;

    void resetCounts() {
        for (size_t i = 0; i < m_counts.size(); ++i) {
            m_counts[i] = 0;
            m_countLabels[i]->setString("0");
            m_countLabels[i]->setColor(m_tiers[i].color);
            if (m_glowSprites[i]) { m_glowSprites[i]->stopAllActions(); m_glowSprites[i]->setOpacity(0); }
        }
        m_lastHighlightedIdx = -1;
        m_runSumMs = 0.0;
        m_runValidCount = 0;
        updateCbfDifficultyLabel();
    }
};

class OverlayNode : public CCNode {
public:
    static OverlayNode* create() {
        auto ret = new OverlayNode();
        if (ret && ret->init()) { ret->autorelease(); return ret; }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }
    ~OverlayNode() override;
};

// ============================================================================
// 5. EFEKTY (dzwiek + wyrazne, trwale znaczniki frame'ow w swiecie)
// ============================================================================

static void playClickSound(double w, bool cbf) {
    if (!ModSettings::get().playClickSounds) return;
    auto engine = FMODAudioEngine::sharedEngine();
    if (!engine) return;
    double val = ModSettings::windowToDisplayValue(w, cbf);
    if (val <= 1.0001) engine->playEffect("crystal01.ogg", 1.15f, 1.0f, 1.0f);
    else if (val <= 2.0001) engine->playEffect("gold01.ogg", 1.05f, 1.0f, 0.90f);
    else if (val <= 4.0001) engine->playEffect("counter003.ogg", 1.30f, 1.0f, 0.70f);
    else engine->playEffect("counter003.ogg", 1.00f, 1.0f, 0.40f);
}

static void spawnActionCircle(CCNode* parent, CCPoint pos, double w, bool cbf) {
    if (!parent) return;

    ccColor3B color = ModSettings::getColorForWindow(w, cbf);
    auto container = CCNode::create();
    container->setPosition(pos);
    container->setZOrder(500);

    constexpr int segments = 48;
    constexpr float radius = 9.0f;
    constexpr float dotRadius = 2.4f;
    constexpr float pi = 3.14159265358979323846f;

    CCPoint verts[segments];
    CCPoint dotVerts[16];
    for (int i = 0; i < segments; ++i) {
        float angle = (2.f * pi * i) / segments;
        verts[i] = ccp(std::cos(angle) * radius, std::sin(angle) * radius);
    }
    for (int i = 0; i < 16; ++i) {
        float angle = (2.f * pi * i) / 16;
        dotVerts[i] = ccp(std::cos(angle) * dotRadius, std::sin(angle) * dotRadius);
    }

    auto drawNode = CCDrawNode::create();
    ccColor4F transparent = {0.f, 0.f, 0.f, 0.f};
    ccColor4F black = {0.f, 0.f, 0.f, 1.f};
    ccColor4F inner = {color.r / 255.f, color.g / 255.f, color.b / 255.f, 1.f};
    ccColor4F pillBg = {0.04f, 0.05f, 0.08f, 0.85f};
    ccColor4F pillBorder = {color.r / 255.f, color.g / 255.f, color.b / 255.f, 0.90f};

    // Wyrazny pierscien + kropka dokladnego miejsca klikniecia
    drawNode->drawPolygon(verts, segments, transparent, 3.0f, black);
    drawNode->drawPolygon(verts, segments, transparent, 1.7f, inner);
    drawNode->drawPolygon(dotVerts, 16, inner, 0.9f, black);

    double dispVal = ModSettings::windowToDisplayValue(w, cbf);
    std::string text = cbf ? fmt::format("{:.2f}", dispVal)
                           : fmt::format("{}", static_cast<int>(std::max(1.0, std::round(dispVal))));

    float scale = 0.50f;
    auto label = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
    label->setAnchorPoint({1.f, 0.5f});
    label->setPosition({-15.f, 0.f});
    label->setScale(scale);
    label->setColor(color);

    // Ciemna plakietka pod tekstem, zeby cyfry byly idealnie czytelne na kazdym tle
    float textW = label->getContentSize().width * scale;
    float textH = label->getContentSize().height * scale;
    float padX = 4.5f;
    float padY = 2.5f;
    CCPoint boxVerts[4] = {
        ccp(-15.f - textW - padX, -textH * 0.5f - padY),
        ccp(-15.f + padX,         -textH * 0.5f - padY),
        ccp(-15.f + padX,          textH * 0.5f + padY),
        ccp(-15.f - textW - padX,  textH * 0.5f + padY)
    };
    drawNode->drawPolygon(boxVerts, 4, pillBg, 0.9f, pillBorder);
    container->addChild(drawNode, 1);

    // Czarny cien pod tekstem dla maksymalnego kontrastu
    auto shadow = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
    shadow->setAnchorPoint({1.f, 0.5f});
    shadow->setPosition({-13.8f, -1.1f});
    shadow->setScale(scale);
    shadow->setColor({0, 0, 0});
    container->addChild(shadow, 2);
    container->addChild(label, 3);

    // Znacznik zostaje na ekranie az do resetu/wyjscia z poziomu (nie znika po przejsciu)
    container->setScale(0.75f);
    container->runAction(CCEaseBackOut::create(CCScaleTo::create(0.12f, 1.0f)));
    parent->addChild(container);
}

// ============================================================================
// 6. DRIVER - jedno miejsce, ktore krokuje fizyke i podaje inputy
// ============================================================================

static void spawnDeathMarker(CCNode* parent, CCPoint pos, const std::string& text) {
    if (!parent) return;
    if (auto old = parent->getChildByID("fwc-death-marker")) old->removeFromParent();

    auto container = CCNode::create();
    container->setID("fwc-death-marker");
    container->setPosition(pos);
    container->setZOrder(1000);

    auto draw = CCDrawNode::create();
    ccColor4F red = {1.f, 0.15f, 0.15f, 1.f};
    ccColor4F black = {0.f, 0.f, 0.f, 1.f};
    draw->drawSegment(ccp(-14.f, -14.f), ccp(14.f, 14.f), 5.f, black);
    draw->drawSegment(ccp(-14.f, 14.f), ccp(14.f, -14.f), 5.f, black);
    draw->drawSegment(ccp(-14.f, -14.f), ccp(14.f, 14.f), 3.f, red);
    draw->drawSegment(ccp(-14.f, 14.f), ccp(14.f, -14.f), 3.f, red);
    container->addChild(draw, 1);

    auto label = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
    label->setScale(0.32f);
    label->setColor({255, 110, 110});
    label->setPosition({0.f, 30.f});
    container->addChild(label, 2);

    parent->addChild(container);
}

class Driver {
public:
    CounterHUD* hud = nullptr;
    CCNode* worldOverlay = nullptr;

    bool raw = false;
    double acc = 0.0;
    bool needBase = true;
    int mf = 0;
    size_t cursor = 0;
    int lastRel = -1;
    bool deathHandled = false;
    bool completionHandled = false;

    int monN = 0;
    long monSteps = 0;
    double measuredRatio = 1.0;
    int stepUnit = 1;
    int monAnom = 0;
    bool tpsMismatch = false;
    bool tpsWarned = false;
    bool anomWarned = false;

    static Driver& get() {
        static Driver d;
        return d;
    }

    static int progressOf(GJBaseGameLayer* gl) {
        return static_cast<int>(gl->m_gameState.m_currentProgress);
    }

    static bool isDead(GJBaseGameLayer* gl) {
        return (gl->m_player1 && gl->m_player1->m_isDead) ||
               (gl->m_player2 && gl->m_player2->m_isDead);
    }

    void resetMonitor() {
        monN = 0; monSteps = 0; measuredRatio = 1.0; stepUnit = 1; monAnom = 0;
        tpsMismatch = false; tpsWarned = false; anomWarned = false;
    }

    void evaluateTps() {
        if (monN < 48) return;
        measuredRatio = static_cast<double>(monSteps) / static_cast<double>(monN);
        double nearest = std::max(1.0, std::round(measuredRatio));
        stepUnit = static_cast<int>(nearest);
        tpsMismatch = std::abs(measuredRatio - nearest) > 0.10 * nearest;
    }

    static int stepOnce(GJBaseGameLayer* gl, double fps) {
        auto& d = get();
        float dt = static_cast<float>(1.0 / fps);
        int before = progressOf(gl);
        gl->update(dt);
        int adv = progressOf(gl) - before;

        d.monN++;
        d.monSteps += adv;
        if (d.monN >= 48 && (d.monN % 16) == 0) d.evaluateTps();

        for (int tries = 0; adv == 0 && tries < 4 && !d.tpsMismatch; ++tries) {
            gl->update(dt * 0.01f);
            adv = progressOf(gl) - before;
        }

        if (d.monN > 64 && !d.tpsMismatch && adv != d.stepUnit) d.monAnom++;
        return adv;
    }

    void releaseAll(GJBaseGameLayer* gl) {
        if (!gl) return;
        for (int b = 1; b <= 3; ++b) {
            if (gl->m_player1) gl->handleButton(false, b, true);
            if (gl->m_player2) gl->handleButton(false, b, false);
        }
    }

    void resetState() {
        acc = 0.0;
        needBase = true;
        mf = 0;
        cursor = 0;
        lastRel = -1;
        deathHandled = false;
        completionHandled = false;
    }

    bool active() const { return hud != nullptr; }
    bool activeFor(CCNode* layer) const { return hud != nullptr && layer && hud->getParent() == layer; }

    void onLevelReset(GJBaseGameLayer* gl) {
        resetState();
        releaseAll(gl);

        auto& S = ModSettings::get();
        if (hud) {
            hud->resetCounts();
            hud->updateMacroStatus(0, S.macro.actions.size(), S.autoPlayMacro);
        }
        if (worldOverlay) worldOverlay->removeAllChildren();
    }

    void refreshHud() {
        auto& S = ModSettings::get();
        if (hud) {
            hud->rebuildLayout(S.cbfEnabled);
            hud->updateMacroStatus(cursor, S.macro.actions.size(), S.autoPlayMacro);
        }
    }

    void applyMacroInputs(GJBaseGameLayer* gl, int rel) {
        auto& S = ModSettings::get();
        auto& A = S.macro.actions;
        size_t cursorBefore = cursor;

        if (rel < lastRel) {
            cursor = std::lower_bound(A.begin(), A.end(), rel,
                [](const MacroAction& a, int f) { return a.frame < f; }) - A.begin();
        }
        lastRel = rel;

        while (cursor < A.size() && A[cursor].frame <= rel) {
            const auto& a = A[cursor];
            gl->handleButton(a.down, a.button, !a.player2);
            onActionPlayed(gl, cursor);
            ++cursor;
        }
        if (hud && cursor != cursorBefore) hud->updateMacroStatus(cursor, A.size(), true);
    }

    void onActionPlayed(GJBaseGameLayer* gl, size_t idx) {
        auto& S = ModSettings::get();
        if (!S.hasAnalysis()) return;
        double w = S.windows[idx];
        if (!ModSettings::isValidWindow(w)) return;

        if (hud) hud->registerAction(w);
        playClickSound(w, S.cbfEnabled);
        if (S.showWorldRings && worldOverlay) {
            if (gl->m_player1) {
                spawnActionCircle(worldOverlay, gl->m_player1->getPosition(), w, S.cbfEnabled);
            }
            if (gl->m_gameState.m_isDualMode && gl->m_player2) {
                spawnActionCircle(worldOverlay, gl->m_player2->getPosition(), w, S.cbfEnabled);
            }
        }
    }
};

// ----------------------------------------------------------------------------
// Zapis poprawek auto-naprawy (per poziom, powiazany z plikiem makra)
// ----------------------------------------------------------------------------
class Fixes {
public:
    static std::string filePath() { return (Mod::get()->getSaveDir() / "fwc_fixes_v1.json").string(); }

    static matjson::Value loadRoot() {
        std::ifstream f(filePath());
        if (!f.is_open()) return matjson::makeObject({});
        std::stringstream ss;
        ss << f.rdbuf();
        auto parsed = matjson::parse(ss.str());
        if (!parsed.isOk()) return matjson::makeObject({});
        auto v = std::move(parsed).unwrap();
        return v.isObject() ? v : matjson::makeObject({});
    }

    static void writeRoot(const matjson::Value& root) {
        std::ofstream out(filePath());
        if (out.is_open()) out << root.dump(2);
    }

    static void save(PlayLayer* pl, const std::vector<std::pair<int, int>>& fixes) {
        if (!pl) return;
        auto& S = ModSettings::get();
        auto root = loadRoot();
        std::vector<matjson::Value> arr;
        for (auto const& [i, f] : fixes) arr.push_back(matjson::makeObject({{"i", i}, {"f", f}}));
        root[LevelCache::levelKey(pl)] = matjson::makeObject({
            {"hash", fmt::format("{}", S.macro.hash)},
            {"count", static_cast<int>(S.macro.actions.size())},
            {"fixes", matjson::Value(arr)}
        });
        writeRoot(root);
    }

    static bool load(PlayLayer* pl, std::vector<std::pair<int, int>>& out) {
        out.clear();
        auto& S = ModSettings::get();
        if (!pl || S.macro.empty()) return false;
        auto root = loadRoot();
        auto key = LevelCache::levelKey(pl);
        if (!root.contains(key) || !root[key].isObject()) return false;
        auto& e = root[key];
        if (e["hash"].asString().unwrapOr("") != fmt::format("{}", S.macro.hash)) return false;
        if (e["count"].asInt().unwrapOr(-1) != static_cast<int>(S.macro.actions.size())) return false;
        if (!e.contains("fixes") || !e["fixes"].isArray()) return false;
        auto arrRes = e["fixes"].asArray();
        if (!arrRes.isOk()) return false;
        auto arr = std::move(arrRes).unwrap();
        for (const auto& item : arr) {
            out.push_back({item["i"].asInt().unwrapOr(-1), item["f"].asInt().unwrapOr(-1)});
        }
        return !out.empty();
    }

    static void clear(PlayLayer* pl) {
        if (!pl) return;
        auto root = loadRoot();
        auto key = LevelCache::levelKey(pl);
        if (!root.contains(key)) return;
        root[key] = matjson::makeObject({});
        writeRoot(root);
    }
};

// ----------------------------------------------------------------------------
// AUTO-NAPRAWA SMIERCI
// ----------------------------------------------------------------------------
class AutoFix {
public:
    enum class State { Idle, Trying, Failed };
    State state = State::Idle;
    int idx = -1;
    int origFrame = 0;
    int attempt = -1;
    int baseDeath = 0;
    std::vector<int> fixedIdx;
    std::vector<std::pair<int, int>> applied;

    static constexpr int kShifts[6] = {1, 2, 3, -1, -2, -3};

    static AutoFix& get() {
        static AutoFix a;
        return a;
    }

    void resetAll() { state = State::Idle; idx = -1; attempt = -1; fixedIdx.clear(); applied.clear(); }
    void resetState() { state = State::Idle; idx = -1; attempt = -1; }

    bool isFixed(int i) const { return std::find(fixedIdx.begin(), fixedIdx.end(), i) != fixedIdx.end(); }

    bool nextAttempt() {
        auto& A = ModSettings::get().macro.actions;
        while (++attempt < 6) {
            int nf = origFrame + kShifts[attempt];
            int lo = idx > 0 ? A[idx - 1].frame : 0;
            int hi = (static_cast<size_t>(idx) + 1 < A.size()) ? A[idx + 1].frame : INT_MAX;
            if (nf < 0 || nf < lo || nf > hi) continue;
            A[idx].frame = nf;
            return true;
        }
        A[idx].frame = origFrame;
        return false;
    }

    void showTrying() {
        auto& d = Driver::get();
        if (d.hud) d.hud->setInfo(fmt::format("naprawa: akcja {} {:+d} kl.", idx + 1, kShifts[attempt]));
    }

    void commit(PlayLayer* pl) {
        auto& A = ModSettings::get().macro.actions;
        int shift = A[idx].frame - origFrame;
        fixedIdx.push_back(idx);
        applied.push_back({idx, A[idx].frame});
        Fixes::save(pl, applied);
        Notification::create(fmt::format("Poprawka: akcja {} przesunieta o {:+d} kl. (zapisano)", idx + 1, shift),
                             NotificationIcon::Success)->show();
    }

    void fail(PlayLayer* pl, int deathFrame) {
        state = State::Failed;
        auto& d = Driver::get();
        CCPoint pos = pl->m_player1 ? pl->m_player1->getPosition() : CCPoint{0.f, 0.f};
        float pct = pl->getCurrentPercent();
        std::string text = fmt::format("Smierc: kl. {} ({:.1f}%)", deathFrame, pct);
        if (pl->m_objectLayer) spawnDeathMarker(pl->m_objectLayer, pos, text);
        if (d.hud) { d.hud->setInfo(""); d.hud->setWarning(fmt::format("NIEUDANE kl.{}", deathFrame)); }
        Notification::create(
            fmt::format("Makro nieudane: smierc w klatce {} (~{:.1f}%), przesuniecia +/-3 kl. nie pomogly.", deathFrame, pct),
            NotificationIcon::Error, 6.f)->show();
    }

    void onDeath(PlayLayer* pl) {
        auto& S = ModSettings::get();
        auto& d = Driver::get();
        auto& A = S.macro.actions;
        if (!S.autoFixDeaths || A.empty() || state == State::Failed) return;

        int D = d.mf;

        if (state == State::Trying) {
            int margin = std::max(8, static_cast<int>(std::round(S.macro.fps / 20.0)));
            if (D <= baseDeath + margin) {
                if (nextAttempt()) { showTrying(); return; }
                fail(pl, D);
                return;
            }
            commit(pl);
            state = State::Idle;
        }

        if (d.cursor == 0) { fail(pl, D); return; }
        idx = static_cast<int>(d.cursor) - 1;
        if (isFixed(idx)) { fail(pl, D); return; }

        origFrame = A[idx].frame;
        baseDeath = D;
        attempt = -1;
        state = State::Trying;
        if (!nextAttempt()) { fail(pl, D); return; }
        showTrying();
    }

    void onComplete(PlayLayer* pl) {
        if (state == State::Trying) {
            commit(pl);
            state = State::Idle;
        }
        auto& d = Driver::get();
        if (d.hud) d.hud->setInfo("");
    }
};

static void applyStoredFixes(PlayLayer* pl) {
    auto& af = AutoFix::get();
    af.resetAll();
    if (!pl) return;
    std::vector<std::pair<int, int>> fx;
    if (!Fixes::load(pl, fx)) return;
    auto& A = ModSettings::get().macro.actions;
    for (auto const& [i, f] : fx) {
        if (i < 0 || static_cast<size_t>(i) >= A.size() || f < 0) continue;
        A[i].frame = f;
        af.applied.push_back({i, f});
        af.fixedIdx.push_back(i);
    }
}

inline CounterHUD::~CounterHUD() {
    auto& d = Driver::get();
    if (d.hud == this) d.hud = nullptr;
}

inline OverlayNode::~OverlayNode() {
    auto& d = Driver::get();
    if (d.worldOverlay == this) d.worldOverlay = nullptr;
}

// ============================================================================
// 7. ANALIZATOR OKIEN KLATEK (dokladnosc 0.05 frame = 1/20 klatki 240Hz)
// ============================================================================

class AudioMute {
    float m_bg = 1.f, m_sfx = 1.f;
    bool m_muted = false;
public:
    static AudioMute& get() { static AudioMute a; return a; }
    void mute() {
        if (m_muted) return;
        auto gm = GameManager::get();
        auto fmod = FMODAudioEngine::get();
        if (!gm || !fmod) return;
        m_bg = gm->m_bgVolume;
        m_sfx = gm->m_sfxVolume;
        fmod->setBackgroundMusicVolume(0.f);
        fmod->setEffectsVolume(0.f);
        m_muted = true;
    }
    void restore() {
        if (!m_muted) return;
        auto fmod = FMODAudioEngine::get();
        if (fmod) {
            fmod->setBackgroundMusicVolume(m_bg);
            fmod->setEffectsVolume(m_sfx);
        }
        m_muted = false;
    }
};

class Analyzer {
public:
    enum class Phase { Base, EarlyCoarse, EarlyFine, LateCoarse, LateFine };

    static constexpr int kSubDiv = 20;       // 1/20 frame'a = 0.05 frame
    static constexpr double kSimFps = 240.0; // natywny zegar fizyki GD 2.2

    std::vector<double> windows;
    size_t k = 0, total = 0;
    bool finished = false;
    bool failed = false;
    std::string failMsg;
    std::chrono::steady_clock::time_point t0;

    static Analyzer& get() {
        static Analyzer a;
        return a;
    }

    void begin(const Macro& m) {
        windows.assign(m.actions.size(), -1.0);
        total = m.actions.size();
        k = 0;
        finished = total == 0;
        failed = false;
        failMsg.clear();
        baseFailStreak = 0;
        anyBaseOk = false;
        trialRunning = false;
        tSkipped = false;
        tWasDashing[0] = tWasDashing[1] = false;
        Driver::get().resetMonitor();
        t0 = std::chrono::steady_clock::now();
        if (!finished) setupAction(m);
    }

    void pump(PlayLayer* pl, const Macro& m, double budgetMs) {
        auto start = std::chrono::steady_clock::now();
        while (!finished && !failed) {
            if (!trialRunning) startNextTrial(pl, m);
            if (finished || failed || !trialRunning) break;

            double used = msSince(start);
            if (!runTrial(pl, m, std::max(0.5, budgetMs - used))) return;
            onResult(trialOk, m);

            if (Driver::get().tpsMismatch) {
                failed = true;
                failMsg = "Nieregularne tempo krokow gry. Sprawdz TPS bypass w MH = 240.";
                return;
            }
            if (msSince(start) >= budgetMs) return;
        }
    }

    double etaSeconds() const {
        if (k == 0 || total == 0) return -1.0;
        double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        double ratio = static_cast<double>(k) / static_cast<double>(total);
        if (ratio < 0.005) return -1.0;
        return elapsed / ratio * (1.0 - ratio);
    }

private:
    struct SimEvent {
        int tick240 = 0;    // pelny tick 240Hz
        int subStep = 0;    // 0..19 -> 0.00, 0.05, 0.10, ..., 0.95 klatki
        size_t origIdx = 0;
        int button = 1;
        bool down = true;
        bool player2 = false;
    };

    Phase phase = Phase::Base;
    int earlySub = 0, lateSub = 0;
    int maxEarlySub = 0, maxLateSub = 0;
    int searchPass = 0, searchLo = 0, searchHi = 0, searchCand = 0;

    int64_t lowSub = 0, highSub = INT64_MAX;
    int capTotalSub = 240; // 12.00 frame * 20 = 240 krokow po 0.05f
    int endTick = 0;
    int baseFailStreak = 0;
    bool anyBaseOk = false;

    bool trialRunning = false, trialOk = false, tSkipped = false;
    bool tWasDashing[2] = {false, false};
    CCPoint pPosHist[2][3] = {};
    double pVelHist[2][3] = {};
    int pHistCount[2] = {0, 0};

    std::vector<SimEvent> tEvents;
    size_t tCur = 0;
    int tMf = 0, tEnd = 0, tWait = 0;

    static double msSince(std::chrono::steady_clock::time_point s) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s).count();
    }

    static int64_t actionToSubSteps(const MacroAction& a, double macroFps) {
        double safeFps = macroFps > 0.0 ? macroFps : kSimFps;
        double sub = (static_cast<double>(a.frame) / safeFps) * (kSimFps * kSubDiv);
        return static_cast<int64_t>(std::llround(sub));
    }

    static bool shouldAnalyzeRelease(PlayLayer* pl, const SimEvent& ev, bool wasDashing) {
        if (!pl) return true;
        if (ev.button != 1) return true;

        PlayerObject* p = ev.player2 ? pl->m_player2 : pl->m_player1;
        if (!p) return true;

        // Analizuj release tylko dla: wave (m_isDart), ship (m_isShip), robot (m_isRobot)
        if (p->m_isDart || p->m_isShip || p->m_isRobot) return true;

        // Wyjatek dla kazdego modulu: kazdy rodzaj dash orb (zielony 1704, rozowy/grawitacyjny 1751 itp.)
        if (p->m_isDashing || wasDashing) return true;
        if (p->m_touchingRings) {
            CCArrayExt<GameObject*> rings = p->m_touchingRings;
            for (auto* obj : rings) {
                if (!obj) continue;
                if (obj->m_objectID == 1704 || obj->m_objectID == 1751) return true;
            }
        }

        return false;
    }

    void setupAction(const Macro& m) {
        const auto& A = m.actions;
        const auto& a = A[k];
        int64_t curSub = actionToSubSteps(a, m.fps);

        lowSub = 0;
        highSub = INT64_MAX;
        for (size_t i = k; i > 0; --i) {
            if (A[i - 1].player2 == a.player2 && A[i - 1].button == a.button) {
                lowSub = actionToSubSteps(A[i - 1], m.fps) + 1;
                break;
            }
        }
        for (size_t i = k + 1; i < A.size(); ++i) {
            if (A[i].player2 == a.player2 && A[i].button == a.button) {
                highSub = actionToSubSteps(A[i], m.fps) - 1;
                break;
            }
        }

        capTotalSub = 12 * kSubDiv; // 240 krokow po 0.05 = 12.00 frame
        int curTick = static_cast<int>(curSub / kSubDiv);
        int look = static_cast<int>(kSimFps * 0.6);
        int nextTick = (k + 1 < A.size())
            ? static_cast<int>(actionToSubSteps(A[k + 1], m.fps) / kSubDiv)
            : curTick + static_cast<int>(kSimFps);
        endTick = std::max(std::max(curTick, nextTick) + look, curTick + 14);

        int64_t boundEarly = std::min<int64_t>(curSub, curSub - lowSub);
        maxEarlySub = static_cast<int>(std::clamp<int64_t>(boundEarly, 0, capTotalSub));

        int64_t boundLate = (highSub == INT64_MAX) ? capTotalSub : (highSub - curSub);
        maxLateSub = static_cast<int>(std::clamp<int64_t>(boundLate, 0, capTotalSub));

        phase = Phase::Base;
        earlySub = lateSub = 0;
        searchPass = searchLo = searchHi = searchCand = 0;
    }

    void nextAction(const Macro& m) {
        ++k;
        if (k >= total) finished = true;
        else setupAction(m);
    }

    void finishAction(const Macro& m) {
        int totalSub = earlySub + lateSub + 1;
        windows[k] = (totalSub > capTotalSub) ? 13.0 : (static_cast<double>(totalSub) * 0.05);
        nextAction(m);
    }

    void beginEarlySearch() {
        earlySub = 0;
        searchPass = 0;
        if (maxEarlySub <= 0) {
            beginLateSearch();
        } else {
            phase = Phase::EarlyCoarse;
        }
    }

    void beginLateSearch() {
        lateSub = 0;
        searchPass = 0;
        int remCap = capTotalSub - earlySub;
        maxLateSub = std::min(maxLateSub, std::max(0, remCap));
        if (maxLateSub <= 0) {
            phase = Phase::LateFine;
            searchLo = 1;
            searchHi = 0;
        } else {
            phase = Phase::LateCoarse;
        }
    }

    void startTrial(PlayLayer* pl, const Macro& m, int shiftSub) {
        const auto& A = m.actions;
        tEvents.clear();
        tEvents.reserve(A.size());

        for (size_t i = 0; i < A.size(); ++i) {
            int64_t sub = actionToSubSteps(A[i], m.fps);
            if (i == k) sub = std::max<int64_t>(0, sub + shiftSub);

            SimEvent ev;
            ev.tick240 = static_cast<int>(sub / kSubDiv);
            ev.subStep = static_cast<int>(sub % kSubDiv);
            ev.origIdx = i;
            ev.button = A[i].button;
            ev.down = A[i].down;
            ev.player2 = A[i].player2;
            tEvents.push_back(ev);
        }

        std::stable_sort(tEvents.begin(), tEvents.end(),
            [](const SimEvent& a, const SimEvent& b) {
                if (a.tick240 != b.tick240) return a.tick240 < b.tick240;
                return a.subStep < b.subStep;
            });

        tCur = 0;
        tMf = 0;
        tWait = 0;
        tEnd = endTick;
        trialRunning = true;
        trialOk = false;
        tSkipped = false;
        tWasDashing[0] = tWasDashing[1] = false;
        pHistCount[0] = pHistCount[1] = 0;

        auto& d = Driver::get();
        d.raw = true;
        d.releaseAll(pl);
        pl->resetLevel();
        d.raw = false;
    }

    void startNextTrial(PlayLayer* pl, const Macro& m) {
        while (true) {
            switch (phase) {
                case Phase::Base:
                    startTrial(pl, m, 0);
                    return;

                case Phase::EarlyCoarse: {
                    if (searchPass >= maxEarlySub) {
                        earlySub = maxEarlySub;
                        beginLateSearch();
                        continue;
                    }
                    searchCand = std::min(searchPass + kSubDiv, maxEarlySub);
                    startTrial(pl, m, -searchCand);
                    return;
                }

                case Phase::EarlyFine: {
                    if (searchLo > searchHi) {
                        earlySub = searchPass;
                        beginLateSearch();
                        continue;
                    }
                    searchCand = searchLo + (searchHi - searchLo) / 2;
                    startTrial(pl, m, -searchCand);
                    return;
                }

                case Phase::LateCoarse: {
                    if (searchPass >= maxLateSub) {
                        lateSub = maxLateSub;
                        finishAction(m);
                        if (finished) return;
                        continue;
                    }
                    searchCand = std::min(searchPass + kSubDiv, maxLateSub);
                    startTrial(pl, m, searchCand);
                    return;
                }

                case Phase::LateFine: {
                    if (searchLo > searchHi) {
                        lateSub = searchPass;
                        finishAction(m);
                        if (finished) return;
                        continue;
                    }
                    searchCand = searchLo + (searchHi - searchLo) / 2;
                    startTrial(pl, m, searchCand);
                    return;
                }
            }
        }
    }

    void onResult(bool ok, const Macro& m) {
        if (tSkipped) {
            tSkipped = false;
            anyBaseOk = true;
            baseFailStreak = 0;
            windows[k] = -1.0;
            trialRunning = false;
            nextAction(m);
            return;
        }
        switch (phase) {
            case Phase::Base:
                if (ok) {
                    anyBaseOk = true;
                    baseFailStreak = 0;
                    beginEarlySearch();
                } else {
                    ++baseFailStreak;
                    windows[k] = 0.0;
                    if (!anyBaseOk && baseFailStreak >= 3) {
                        failed = true;
                        failMsg = "Makro nie przechodzi poziomu (zly poziom, FPS/TPS, tryb gry lub desync).";
                        return;
                    }
                    nextAction(m);
                }
                break;

            case Phase::EarlyCoarse:
                if (ok) {
                    searchPass = searchCand;
                    if (searchPass >= maxEarlySub) {
                        earlySub = maxEarlySub;
                        beginLateSearch();
                    }
                } else {
                    searchLo = searchPass + 1;
                    searchHi = searchCand - 1;
                    phase = Phase::EarlyFine;
                }
                break;

            case Phase::EarlyFine:
                if (ok) {
                    searchPass = searchCand;
                    searchLo = searchCand + 1;
                } else {
                    searchHi = searchCand - 1;
                }
                if (searchLo > searchHi) {
                    earlySub = searchPass;
                    beginLateSearch();
                }
                break;

            case Phase::LateCoarse:
                if (ok) {
                    searchPass = searchCand;
                    if (searchPass >= maxLateSub) {
                        lateSub = maxLateSub;
                        finishAction(m);
                    }
                } else {
                    searchLo = searchPass + 1;
                    searchHi = searchCand - 1;
                    phase = Phase::LateFine;
                }
                break;

            case Phase::LateFine:
                if (ok) {
                    searchPass = searchCand;
                    searchLo = searchCand + 1;
                } else {
                    searchHi = searchCand - 1;
                }
                if (searchLo > searchHi) {
                    lateSub = searchPass;
                    finishAction(m);
                }
                break;
        }
        trialRunning = false;
    }

    void recordPlayerState(PlayerObject* p, int idx) {
        if (!p) return;
        pPosHist[idx][2] = pPosHist[idx][1];
        pPosHist[idx][1] = pPosHist[idx][0];
        pPosHist[idx][0] = p->getPosition();

        pVelHist[idx][2] = pVelHist[idx][1];
        pVelHist[idx][1] = pVelHist[idx][0];
        pVelHist[idx][0] = p->m_yVelocity;

        pHistCount[idx]++;
    }

    bool runTrial(PlayLayer* pl, const Macro& m, double budgetMs) {
        auto& d = Driver::get();
        auto start = std::chrono::steady_clock::now();
        d.raw = true;

        bool done = false;
        int iter = 0;
        while (!done) {
            if (!pl->m_started) {
                pl->update(static_cast<float>(1.0 / kSimFps));
                if (++tWait > 4000) { trialOk = false; done = true; }
            } else {
                int rel = tMf;

                recordPlayerState(pl->m_player1, 0);
                recordPlayerState(pl->m_player2, 1);

                struct SubStepPost {
                    bool active = false;
                    double alpha = 0.0;
                    CCPoint posClick = {0.f, 0.f};
                    double vyClick = 0.0;
                    bool wasOnGround = false;
                };
                SubStepPost postFix[2];

                while (tCur < tEvents.size() && tEvents[tCur].tick240 <= rel) {
                    const auto& ev = tEvents[tCur];
                    int pIdx = ev.player2 ? 1 : 0;

                    if (phase == Phase::Base && ev.origIdx == k && !ev.down) {
                        if (!shouldAnalyzeRelease(pl, ev, tWasDashing[pIdx])) {
                            tSkipped = true;
                            trialOk = true;
                            done = true;
                            break;
                        }
                    }

                    PlayerObject* p = ev.player2 ? pl->m_player2 : pl->m_player1;

                    // Jesli akcja wypada wewnatrz klatki (0.05..0.95), przesuwamy gracza
                    // do dokladnej pozycji i predkosci sub-tickowej przed kliknieciem.
                    if (ev.origIdx == k && ev.subStep > 0 && p && pHistCount[pIdx] >= 3 && !postFix[pIdx].active) {
                        double alpha = static_cast<double>(ev.subStep) * 0.05;
                        CCPoint pos0 = pPosHist[pIdx][0];
                        double dxPrev = pos0.x - pPosHist[pIdx][1].x;
                        double dyPrev = pos0.y - pPosHist[pIdx][1].y;
                        double dyPrev2 = pPosHist[pIdx][1].y - pPosHist[pIdx][2].y;
                        double ddy = dyPrev - dyPrev2;

                        double dxPre = alpha * dxPrev;
                        double dyPre = alpha * dyPrev + 0.5 * alpha * (1.0 + alpha) * ddy;
                        double dvyPrev = pVelHist[pIdx][0] - pVelHist[pIdx][1];

                        p->setPosition({
                            static_cast<float>(pos0.x + dxPre),
                            static_cast<float>(pos0.y + dyPre)
                        });
                        p->m_yVelocity = pVelHist[pIdx][0] + alpha * dvyPrev;

                        postFix[pIdx].active = true;
                        postFix[pIdx].alpha = alpha;
                        postFix[pIdx].wasOnGround = p->m_isOnGround;
                    }

                    if (ev.button == 1 && ev.down) tWasDashing[pIdx] = false;
                    pl->handleButton(ev.down, ev.button, !ev.player2);
                    if (ev.button == 1 && ev.down && p && p->m_isDashing) {
                        tWasDashing[pIdx] = true;
                    }

                    if (postFix[pIdx].active && ev.origIdx == k && p) {
                        postFix[pIdx].posClick = p->getPosition();
                        postFix[pIdx].vyClick = p->m_yVelocity;
                    }

                    ++tCur;
                }

                if (!done) {
                    Driver::stepOnce(pl, kSimFps);
                    ++tMf;

                    // Po pelnym kroku fizyki przycinamy ruch po kliknieciu do (1 - alpha) klatki
                    for (int pIdx = 0; pIdx < 2; ++pIdx) {
                        if (!postFix[pIdx].active) continue;
                        PlayerObject* p = (pIdx == 0) ? pl->m_player1 : pl->m_player2;
                        if (!p || p->m_isDead) continue;

                        CCPoint posAfter = p->getPosition();
                        double dxPost = posAfter.x - postFix[pIdx].posClick.x;
                        double dyPost = posAfter.y - postFix[pIdx].posClick.y;
                        bool landed = !postFix[pIdx].wasOnGround && p->m_isOnGround;
                        bool teleported = std::abs(dyPost) > 45.0 || std::abs(dxPost) > 45.0;

                        if (!landed && !teleported) {
                            double alpha = postFix[pIdx].alpha;
                            double rem = 1.0 - alpha;
                            double dvyPost = p->m_yVelocity - postFix[pIdx].vyClick;
                            double dyRem = rem * dyPost - 0.5 * alpha * rem * dvyPost * (1.0 / kSimFps);

                            p->setPosition({
                                static_cast<float>(postFix[pIdx].posClick.x + rem * dxPost),
                                static_cast<float>(postFix[pIdx].posClick.y + dyRem)
                            });
                            p->m_yVelocity = postFix[pIdx].vyClick + rem * dvyPost;
                        }
                    }

                    if (pl->m_player1 && pl->m_player1->m_isDashing) tWasDashing[0] = true;
                    if (pl->m_player2 && pl->m_player2->m_isDashing) tWasDashing[1] = true;

                    if (d.tpsMismatch) { trialOk = false; done = true; }
                    else if (Driver::isDead(pl)) { trialOk = false; done = true; }
                    else if (pl->m_hasCompletedLevel) { trialOk = true; done = true; }
                    else if (tMf >= tEnd) { trialOk = true; done = true; }
                }
            }

            if (!done && ((++iter & 31) == 0) && msSince(start) >= budgetMs) break;
        }

        d.raw = false;
        return done;
    }
};

// ============================================================================
// 8. HOOKI GRY
// ============================================================================

class $modify(FWCBaseGameLayer, GJBaseGameLayer) {
    void update(float dt) {
        auto& d = Driver::get();
        auto pl = PlayLayer::get();

        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this || d.raw || !d.activeFor(pl)) {
            GJBaseGameLayer::update(dt);
            return;
        }

        auto& S = ModSettings::get();
        if (S.isAnalysisScreenOpen) return;

        bool dead = Driver::isDead(this);
        if (dead || pl->m_hasCompletedLevel || !this->m_started) {
            if (S.autoPlayMacro && !S.macro.empty()) {
                if (dead && !d.deathHandled) {
                    d.deathHandled = true;
                    AutoFix::get().onDeath(pl);
                } else if (pl->m_hasCompletedLevel && !d.completionHandled) {
                    d.completionHandled = true;
                    AutoFix::get().onComplete(pl);
                }
            }
            GJBaseGameLayer::update(dt);
            return;
        }

        if (!S.autoPlayMacro || S.macro.empty()) {
            if (d.hud) d.hud->updateMacroStatus(0, S.macro.actions.size(), S.autoPlayMacro);
            GJBaseGameLayer::update(dt);
            return;
        }

        const double stepDt = 1.0 / S.macro.fps;
        d.acc += std::min(static_cast<double>(dt), 0.1);

        int guard = 0;
        while (d.acc >= stepDt - 1e-9 && guard++ < 64) {
            if (d.needBase) { d.mf = 0; d.needBase = false; }

            d.applyMacroInputs(this, d.mf);

            d.raw = true;
            Driver::stepOnce(this, S.macro.fps);
            d.raw = false;
            d.mf++;

            d.acc -= stepDt;

            if (Driver::isDead(this) || pl->m_hasCompletedLevel) break;
        }

        if (d.tpsMismatch && !d.tpsWarned) {
            d.tpsWarned = true;
            int macroTps = static_cast<int>(std::round(S.macro.fps));
            std::string msg = fmt::format(
                "Nieregularne tempo krokow gry (x{:.2f} wzgledem makra {} FPS). Sprawdz TPS bypass w Mega Hack ({}) i wylacz mody zmieniajace fizyke.",
                d.measuredRatio, macroTps, macroTps);
            if (d.hud) d.hud->setWarning("TPS?");
            Notification::create(msg, NotificationIcon::Warning, 6.f)->show();
        }

        if (d.monAnom >= 5 && !d.anomWarned) {
            d.anomWarned = true;
            if (d.hud) d.hud->setWarning(fmt::format("desync x{}", d.monAnom));
        }
    }
};

class $modify(FWCPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        auto& d = Driver::get();
        d.raw = false;
        d.hud = nullptr;
        d.worldOverlay = nullptr;
        d.resetState();

        if (!PlayLayer::init(level, dontCreateObjects)) return false;

        if (LevelEditorLayer::get()) return true;

        auto& S = ModSettings::get();
        S.loadFromSaved();
        S.isAnalysisScreenOpen = false;

        auto hud = CounterHUD::create();
        if (!hud) return true;
        hud->setID("frame-window-hud");
        this->addChild(hud);
        d.hud = hud;

        if (m_objectLayer) {
            if (auto overlay = OverlayNode::create()) {
                overlay->setID("frame-window-world-overlay");
                overlay->setZOrder(1500);
                m_objectLayer->addChild(overlay);
                d.worldOverlay = overlay;
            }
        }

        if (S.macro.empty() && !S.macroPath.empty()) {
            std::string err;
            Macro m;
            if (loadMacroFile(S.macroPath, S.macroFPS, m, err)) {
                S.macro = std::move(m);
                S.macroFPS = S.macro.fps;
            }
        }
        applyStoredFixes(this);
        LevelCache::restore(this);

        d.resetMonitor();
        d.resetState();
        hud->rebuildLayout(S.cbfEnabled);
        hud->updateMacroStatus(0, S.macro.actions.size(), S.autoPlayMacro);
        return true;
    }

    void levelComplete() {
        if (Driver::get().raw || ModSettings::get().isAnalysisScreenOpen) {
            this->m_hasCompletedLevel = true;
            return;
        }
        PlayLayer::levelComplete();
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        auto& d = Driver::get();
        if (!d.raw && d.activeFor(this)) d.onLevelReset(this);
    }

    void onQuit() {
        auto& d = Driver::get();
        d.hud = nullptr;
        d.worldOverlay = nullptr;
        d.raw = false;
        PlayLayer::onQuit();
    }
};

// ============================================================================
// 9. PELNOEKRANOWY EKRAN ANALIZY
// ============================================================================

class FullScreenAnalysisLayer : public FLAlertLayer {
private:
    CCLabelBMFont* m_titleLabel = nullptr;
    CCLabelBMFont* m_percentLabel = nullptr;
    CCLabelBMFont* m_subLabel = nullptr;
    CCLayerColor* m_barFill = nullptr;

    CCMenuItemSpriteExtra* m_abortBtn = nullptr;
    CCMenuItemSpriteExtra* m_replayBtn = nullptr;
    CCMenuItemSpriteExtra* m_exitBtn = nullptr;

    CCLayerColor* m_confirmBackdrop = nullptr;
    CCMenu* m_confirmMenu = nullptr;

    float m_barMaxWidth = 360.f;
    int m_initStage = 0;
    bool m_isFinished = false;
    bool m_isConfirmOpen = false;
    bool m_aborted = false;

public:
    static FullScreenAnalysisLayer* create() {
        auto ret = new FullScreenAnalysisLayer();
        if (ret && ret->init()) { ret->autorelease(); return ret; }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }

    ~FullScreenAnalysisLayer() override {
        AudioMute::get().restore();
        ModSettings::get().isAnalysisScreenOpen = false;
        Driver::get().raw = false;
    }

    void registerWithTouchDispatcher() override {
        auto dispatcher = CCDirector::sharedDirector()->getTouchDispatcher();
        int prio = dispatcher->getTargetPrio();
        dispatcher->addTargetedDelegate(this, prio, true);
        if (m_buttonMenu) m_buttonMenu->setTouchPriority(prio - 1);
        if (m_confirmMenu) m_confirmMenu->setTouchPriority(prio - 2);
    }

    bool init() override {
        if (!CCLayerColor::initWithColor({12, 15, 24, 255})) return false;

        ModSettings::get().isAnalysisScreenOpen = true;
        PlatformToolbox::showCursor();

        auto winSize = CCDirector::sharedDirector()->getWinSize();
        this->setContentSize(winSize);
        this->setID("fwc-fullscreen-analysis");
        this->setTouchEnabled(true);
        this->setKeypadEnabled(true);

        this->m_mainLayer = CCLayer::create();
        this->m_mainLayer->setContentSize(winSize);
        this->addChild(this->m_mainLayer);

        this->m_buttonMenu = CCMenu::create();
        this->m_buttonMenu->setPosition({0.f, 0.f});
        this->m_mainLayer->addChild(this->m_buttonMenu, 10);

        float cx = winSize.width / 2.f;
        float cy = winSize.height / 2.f;

        auto frame = CCScale9Sprite::create("GJ_square01.png");
        frame->setContentSize({winSize.width - 28.f, winSize.height - 28.f});
        frame->setPosition({cx, cy});
        this->m_mainLayer->addChild(frame, 1);

        m_titleLabel = CCLabelBMFont::create("Analiza klikow i puszczen (0.05f)...", "goldFont.fnt");
        m_titleLabel->setScale(0.74f);
        m_titleLabel->setPosition({cx, cy + 84.f});
        this->m_mainLayer->addChild(m_titleLabel, 2);

        m_percentLabel = CCLabelBMFont::create("0%", "bigFont.fnt");
        m_percentLabel->setScale(1.05f);
        m_percentLabel->setPosition({cx, cy + 32.f});
        this->m_mainLayer->addChild(m_percentLabel, 2);

        auto barBorder = CCScale9Sprite::create("GJ_square02.png");
        barBorder->setContentSize({m_barMaxWidth + 14.f, 30.f});
        barBorder->setPosition({cx, cy - 12.f});
        this->m_mainLayer->addChild(barBorder, 2);

        auto barTrack = CCLayerColor::create({25, 28, 38, 255}, m_barMaxWidth, 18.f);
        barTrack->setPosition({cx - m_barMaxWidth / 2.f, cy - 21.f});
        this->m_mainLayer->addChild(barTrack, 3);

        m_barFill = CCLayerColor::create({100, 235, 125, 255}, 0.f, 18.f);
        m_barFill->setPosition({cx - m_barMaxWidth / 2.f, cy - 21.f});
        this->m_mainLayer->addChild(m_barFill, 4);

        m_subLabel = CCLabelBMFont::create("Przygotowywanie symulacji poziomu...", "chatFont.fnt");
        m_subLabel->setScale(0.76f);
        m_subLabel->setPosition({cx, cy - 46.f});
        this->m_mainLayer->addChild(m_subLabel, 2);

        auto abortSpr = ButtonSprite::create("Przerwij", "goldFont.fnt", "GJ_button_06.png", 0.80f);
        m_abortBtn = CCMenuItemSpriteExtra::create(abortSpr, this, menu_selector(FullScreenAnalysisLayer::onAskAbort));
        m_abortBtn->setPosition({cx, cy - 94.f});
        this->m_buttonMenu->addChild(m_abortBtn);

        auto replaySpr = ButtonSprite::create("Powtorka", "goldFont.fnt", "GJ_button_01.png", 0.82f);
        m_replayBtn = CCMenuItemSpriteExtra::create(replaySpr, this, menu_selector(FullScreenAnalysisLayer::onReplayLevel));
        m_replayBtn->setPosition({cx - 86.f, cy - 94.f});
        m_replayBtn->setVisible(false);
        this->m_buttonMenu->addChild(m_replayBtn);

        auto exitSpr = ButtonSprite::create("Wyjdz", "goldFont.fnt", "GJ_button_06.png", 0.82f);
        m_exitBtn = CCMenuItemSpriteExtra::create(exitSpr, this, menu_selector(FullScreenAnalysisLayer::onExitToLobby));
        m_exitBtn->setPosition({cx + 86.f, cy - 94.f});
        m_exitBtn->setVisible(false);
        this->m_buttonMenu->addChild(m_exitBtn);

        this->scheduleUpdate();
        return true;
    }

    void keyDown(enumKeyCodes key, double timestamp) override {
        if (m_isConfirmOpen) { if (key == KEY_Escape) onCancelAbort(nullptr); return; }
        if (m_isFinished) {
            if (key == KEY_Enter || key == KEY_Space) { onReplayLevel(nullptr); return; }
            if (key == KEY_Escape) { onExitToLobby(nullptr); return; }
        } else if (key == KEY_Escape) {
            onAskAbort(nullptr);
            return;
        }
        FLAlertLayer::keyDown(key, timestamp);
    }

    void keyBackClicked() override {
        if (m_isConfirmOpen) { onCancelAbort(nullptr); return; }
        if (!m_isFinished) onAskAbort(nullptr);
        else onExitToLobby(nullptr);
    }

    void updateProgressUI() {
        auto& az = Analyzer::get();
        size_t total = std::max<size_t>(1, az.total);
        float ratio = std::min(1.f, static_cast<float>(az.k) / static_cast<float>(total));
        int pct = static_cast<int>(std::floor(ratio * 100.f));

        m_percentLabel->setString(fmt::format("{}%", pct).c_str());
        m_barFill->setContentSize({m_barMaxWidth * ratio, 18.f});

        double eta = az.etaSeconds();
        std::string etaStr = eta < 0 ? "liczenie..." : fmt::format("{}:{:02}", static_cast<int>(eta) / 60, static_cast<int>(eta) % 60);
        m_subLabel->setString(fmt::format("Akcja {} z {} | pozostalo ok. {}", az.k, az.total, etaStr).c_str());
    }

    void finishUI(bool ok, const std::string& msg) {
        AudioMute::get().restore();
        m_isFinished = true;
        m_abortBtn->setVisible(false);
        m_exitBtn->setVisible(true);
        PlatformToolbox::showCursor();

        auto winSize = CCDirector::sharedDirector()->getWinSize();
        float cx = winSize.width / 2.f, cy = winSize.height / 2.f;

        if (ok) {
            m_titleLabel->setString("Analiza zakonczona!");
            m_percentLabel->setString("100%");
            m_percentLabel->setColor({115, 245, 130});
            m_barFill->setContentSize({m_barMaxWidth, 18.f});
            m_subLabel->setString(msg.c_str());
            m_replayBtn->setVisible(true);
            m_replayBtn->setPosition({cx - 86.f, cy - 94.f});
            m_exitBtn->setPosition({cx + 86.f, cy - 94.f});
        } else {
            m_titleLabel->setString("Analiza nieudana");
            m_percentLabel->setColor({255, 110, 110});
            m_subLabel->setString(msg.c_str());
            m_replayBtn->setVisible(false);
            m_exitBtn->setPosition({cx, cy - 94.f});
        }
    }

    void unpausePlayLayerIfNeeded() {
        if (auto scene = CCDirector::sharedDirector()->getRunningScene()) {
            CCArrayExt<CCNode*> children = scene->getChildren();
            std::vector<PauseLayer*> pauseLayers;
            for (auto* child : children) {
                if (auto p = typeinfo_cast<PauseLayer*>(child)) pauseLayers.push_back(p);
            }
            for (auto* p : pauseLayers) p->onResume(nullptr);
        }
        PlatformToolbox::showCursor();
    }

    void cleanupEndScreens(PlayLayer* pl) {
        if (auto scene = CCDirector::sharedDirector()->getRunningScene()) {
            CCArrayExt<CCNode*> children = scene->getChildren();
            std::vector<CCNode*> toRemove;
            for (auto* child : children) {
                if (typeinfo_cast<EndLevelLayer*>(child)) toRemove.push_back(child);
            }
            for (auto* node : toRemove) node->removeFromParent();
        }
        if (pl) {
            CCArrayExt<CCNode*> plChildren = pl->getChildren();
            std::vector<CCNode*> toRemove;
            for (auto* child : plChildren) {
                if (typeinfo_cast<EndLevelLayer*>(child)) toRemove.push_back(child);
            }
            for (auto* node : toRemove) node->removeFromParent();
        }
    }

    void update(float) override {
        PlatformToolbox::showCursor();
        if (m_aborted || m_isFinished || m_isConfirmOpen) return;

        auto pl = PlayLayer::get();
        if (!pl) {
            m_aborted = true;
            ModSettings::get().isAnalysisScreenOpen = false;
            this->removeFromParent();
            return;
        }

        auto& S = ModSettings::get();
        auto& az = Analyzer::get();

        if (m_initStage == 0) { m_initStage = 1; return; }

        if (m_initStage == 1) {
            unpausePlayLayerIfNeeded();
            AudioMute::get().mute();
            az.begin(S.macro);
            if (az.total == 0) { finishUI(false, "Makro nie zawiera akcji."); return; }
            m_initStage = 2;
            return;
        }

        az.pump(pl, S.macro, 12.0);
        updateProgressUI();

        if (az.failed) {
            Driver::get().raw = false;
            finishUI(false, az.failMsg);
            return;
        }

        if (az.finished) {
            Driver::get().raw = false;
            S.windows = az.windows;

            size_t valid = 0;
            for (double w : S.windows) if (ModSettings::isValidWindow(w)) valid++;

            LevelCache::save(pl);
            Driver::get().refreshHud();

            double avgMs = 0.0, avgFrames = 0.0;
            size_t statCount = 0;
            std::string summary;
            if (S.cbfEnabled && S.computeCbfStats(avgMs, avgFrames, statCount)) {
                summary = fmt::format("Gotowe! Wykryto {} timingow | CBF: {:.2f} frame ({:.1f}ms)",
                    valid, avgFrames, avgMs);
            } else {
                summary = fmt::format("Gotowe! Wykryto {} timingow (kliki + puszczenia).", valid);
            }
            finishUI(valid > 0, summary);
        }
    }

    void onAskAbort(CCObject*) {
        if (m_isConfirmOpen || m_isFinished) return;
        m_isConfirmOpen = true;
        if (m_abortBtn) m_abortBtn->setEnabled(false);

        auto winSize = CCDirector::sharedDirector()->getWinSize();
        float cx = winSize.width / 2.f, cy = winSize.height / 2.f;

        m_confirmBackdrop = CCLayerColor::create({0, 0, 0, 205});
        m_confirmBackdrop->setContentSize(winSize);
        m_confirmBackdrop->setZOrder(50);
        this->m_mainLayer->addChild(m_confirmBackdrop);

        auto box = CCScale9Sprite::create("GJ_square02.png");
        box->setContentSize({360.f, 175.f});
        box->setPosition({cx, cy});
        m_confirmBackdrop->addChild(box, 1);

        auto t1 = CCLabelBMFont::create("Przerwac analize?", "goldFont.fnt");
        t1->setScale(0.68f);
        t1->setPosition({cx, cy + 54.f});
        m_confirmBackdrop->addChild(t1, 2);

        auto t2 = CCLabelBMFont::create("Stracisz caly dotychczasowy progres!", "chatFont.fnt");
        t2->setScale(0.68f);
        t2->setColor({255, 115, 115});
        t2->setPosition({cx, cy + 10.f});
        m_confirmBackdrop->addChild(t2, 2);

        m_confirmMenu = CCMenu::create();
        m_confirmMenu->setPosition({0.f, 0.f});
        m_confirmMenu->setTouchPriority(this->getTouchPriority() - 2);
        m_confirmBackdrop->addChild(m_confirmMenu, 3);

        auto yesSpr = ButtonSprite::create("Tak, wyjdz", "goldFont.fnt", "GJ_button_06.png", 0.65f);
        auto yesBtn = CCMenuItemSpriteExtra::create(yesSpr, this, menu_selector(FullScreenAnalysisLayer::onConfirmAbort));
        yesBtn->setPosition({cx - 78.f, cy - 50.f});
        m_confirmMenu->addChild(yesBtn);

        auto noSpr = ButtonSprite::create("Nie, wroc", "goldFont.fnt", "GJ_button_01.png", 0.65f);
        auto noBtn = CCMenuItemSpriteExtra::create(noSpr, this, menu_selector(FullScreenAnalysisLayer::onCancelAbort));
        noBtn->setPosition({cx + 78.f, cy - 50.f});
        m_confirmMenu->addChild(noBtn);
    }

    void onCancelAbort(CCObject*) {
        if (m_confirmBackdrop) {
            m_confirmBackdrop->removeFromParent();
            m_confirmBackdrop = nullptr;
            m_confirmMenu = nullptr;
        }
        if (m_abortBtn) m_abortBtn->setEnabled(true);
        m_isConfirmOpen = false;
    }

    void leave(bool quitLevel, bool replay) {
        m_aborted = true;
        this->unscheduleUpdate();
        AudioMute::get().restore();
        auto& S = ModSettings::get();
        S.isAnalysisScreenOpen = false;
        Driver::get().raw = false;

        auto pl = PlayLayer::get();
        if (replay) { S.autoPlayMacro = true; S.save(); }
        if (pl) {
            unpausePlayLayerIfNeeded();
            cleanupEndScreens(pl);
        }

        this->removeFromParent();

        if (pl) {
            if (quitLevel) pl->onQuit();
            else pl->resetLevel();
        }
    }

    void onConfirmAbort(CCObject*) { m_isConfirmOpen = false; leave(true, false); }
    void onReplayLevel(CCObject*) { leave(false, true); }
    void onExitToLobby(CCObject*) { leave(true, false); }
};

// ============================================================================
// 10. OKNO KONFIGURACJI (INSERT)
// ============================================================================

class ModPopup : public Popup {
private:
    TextInput* m_fpsInput = nullptr;
    CCLabelBMFont* m_macroLabel = nullptr;
    CCLabelBMFont* m_cacheInfoLabel = nullptr;
    CCLabelBMFont* m_keybindLabel = nullptr;
    CCLabelBMFont* m_statusLabel = nullptr;
    CCMenuItemToggler* m_cbfToggle = nullptr;
    CCMenuItemToggler* m_autoPlayToggle = nullptr;
    CCMenuItemToggler* m_ringsToggle = nullptr;
    CCMenuItemToggler* m_soundToggle = nullptr;
    CCMenuItemToggler* m_fixToggle = nullptr;
    bool m_listeningForKey = false;

public:
    static ModPopup* create() {
        auto ret = new ModPopup();
        if (ret && ret->init()) { ret->autorelease(); return ret; }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }

protected:
    bool init() override {
        if (!Popup::init(435.f, 345.f)) return false;

        PlatformToolbox::showCursor();
        this->setTitle("Frame Window Counter");
        this->setKeypadEnabled(true);

        auto& S = ModSettings::get();
        auto winSize = m_mainLayer->getContentSize();
        float cx = winSize.width / 2.f;

        m_macroLabel = CCLabelBMFont::create("Makro: brak", "goldFont.fnt");
        m_macroLabel->setScale(0.43f);
        m_macroLabel->setPosition({cx - 60.f, winSize.height - 48.f});
        m_mainLayer->addChild(m_macroLabel);

        auto pickSpr = ButtonSprite::create("Wybierz Makro", "goldFont.fnt", "GJ_button_01.png", 0.62f);
        auto pickBtn = CCMenuItemSpriteExtra::create(pickSpr, this, menu_selector(ModPopup::onPickMacro));
        pickBtn->setPosition({cx + 125.f, winSize.height - 48.f});
        m_buttonMenu->addChild(pickBtn);

        auto fpsTitle = CCLabelBMFont::create("TPS:", "bigFont.fnt");
        fpsTitle->setScale(0.40f);
        fpsTitle->setAnchorPoint({0.f, 0.5f});
        fpsTitle->setPosition({22.f, winSize.height - 82.f});
        m_mainLayer->addChild(fpsTitle);

        m_fpsInput = TextInput::create(56.f, "240");
        m_fpsInput->setCommonFilter(CommonFilter::Float);
        m_fpsInput->setString(fmt::format("{}", static_cast<int>(std::round(S.macroFPS))));
        m_fpsInput->setPosition({95.f, winSize.height - 82.f});
        m_mainLayer->addChild(m_fpsInput);

        int presets[] = {60, 144, 240, 360, 720};
        for (int i = 0; i < 5; ++i) {
            auto pSpr = ButtonSprite::create(std::to_string(presets[i]).c_str(), "bigFont.fnt", "GJ_button_04.png", 0.42f);
            auto pBtn = CCMenuItemSpriteExtra::create(pSpr, this, menu_selector(ModPopup::onPresetFPS));
            pBtn->setTag(presets[i]);
            pBtn->setPosition({156.f + i * 56.f, winSize.height - 82.f});
            m_buttonMenu->addChild(pBtn);
        }

        auto addToggle = [&](CCMenuItemToggler*& out, SEL_MenuHandler cb, bool value, float y, const char* text) {
            out = CCMenuItemToggler::createWithStandardSprites(this, cb, 0.68f);
            out->toggle(value);
            out->setPosition({36.f, winSize.height - y});
            m_buttonMenu->addChild(out);
            auto lbl = CCLabelBMFont::create(text, "bigFont.fnt");
            lbl->setScale(0.35f);
            lbl->setAnchorPoint({0.f, 0.5f});
            lbl->setPosition({58.f, winSize.height - y});
            m_mainLayer->addChild(lbl);
        };
        addToggle(m_cbfToggle, menu_selector(ModPopup::onToggleCBF), S.cbfEnabled, 116.f, "Tryb CBF (dokladnosc 0.05f, trudnosc 0.00)");
        addToggle(m_autoPlayToggle, menu_selector(ModPopup::onToggleAutoPlay), S.autoPlayMacro, 143.f, "Odtwarzaj makro automatycznie w grze");
        addToggle(m_ringsToggle, menu_selector(ModPopup::onToggleRings), S.showWorldRings, 170.f, "Pokazuj koleczka przy klikach i puszczeniach");
        addToggle(m_soundToggle, menu_selector(ModPopup::onToggleSounds), S.playClickSounds, 197.f, "Dzwieki przy kolkach framow");
        addToggle(m_fixToggle, menu_selector(ModPopup::onToggleFix), S.autoFixDeaths, 224.f, "Auto-naprawa smierci (+1..+3 / -1..-3 klatki)");

        m_cacheInfoLabel = CCLabelBMFont::create("", "goldFont.fnt");
        m_cacheInfoLabel->setScale(0.40f);
        m_cacheInfoLabel->setPosition({cx, 88.f});
        m_mainLayer->addChild(m_cacheInfoLabel);

        m_keybindLabel = CCLabelBMFont::create("Klawisz GUI: INSERT", "bigFont.fnt");
        m_keybindLabel->setScale(0.36f);
        m_keybindLabel->setAnchorPoint({0.f, 0.5f});
        m_keybindLabel->setPosition({22.f, 66.f});
        m_mainLayer->addChild(m_keybindLabel);

        auto keySpr = ButtonSprite::create("Zmien klawisz", "goldFont.fnt", "GJ_button_05.png", 0.52f);
        auto keyBtn = CCMenuItemSpriteExtra::create(keySpr, this, menu_selector(ModPopup::onChangeKeybind));
        keyBtn->setPosition({335.f, 66.f});
        m_buttonMenu->addChild(keyBtn);

        bool hasCache = LevelCache::has(PlayLayer::get());

        auto playNowSpr = ButtonSprite::create("Odtworz Teraz", "goldFont.fnt", "GJ_button_04.png", 0.58f);
        auto playNowBtn = CCMenuItemSpriteExtra::create(playNowSpr, this, menu_selector(ModPopup::onPlayMacroNow));
        playNowBtn->setPosition({hasCache ? 75.f : 95.f, 24.f});
        m_buttonMenu->addChild(playNowBtn);

        auto analyzeSpr = ButtonSprite::create("Analizuj Makro", "goldFont.fnt", "GJ_button_01.png", 0.62f);
        auto analyzeBtn = CCMenuItemSpriteExtra::create(analyzeSpr, this, menu_selector(ModPopup::onAnalyzeMacro));
        analyzeBtn->setPosition({hasCache ? 215.f : 285.f, 24.f});
        m_buttonMenu->addChild(analyzeBtn);

        if (hasCache) {
            auto cSpr = ButtonSprite::create("Zapisana", "goldFont.fnt", "GJ_button_04.png", 0.58f);
            auto cBtn = CCMenuItemSpriteExtra::create(cSpr, this, menu_selector(ModPopup::onLoadSavedCache));
            cBtn->setPosition({355.f, 24.f});
            m_buttonMenu->addChild(cBtn);
        }

        m_statusLabel = CCLabelBMFont::create("", "chatFont.fnt");
        m_statusLabel->setScale(0.54f);
        m_statusLabel->setPosition({cx, 46.f});
        m_mainLayer->addChild(m_statusLabel);

        if (!S.macro.empty()) {
            double dur = S.macro.actions.back().frame / S.macro.fps;
            m_statusLabel->setString(fmt::format("[{}] {} akcji | {} TPS | czas: {:.2f}s",
                S.macro.format, S.macro.actions.size(), static_cast<int>(std::round(S.macro.fps)), dur).c_str());
            m_statusLabel->setColor({115, 245, 130});
        }

        updateLabels();
        return true;
    }

    void updateLabels() {
        auto& S = ModSettings::get();
        if (S.macroPath.empty()) {
            m_macroLabel->setString("Makro: nie wybrano pliku");
        } else {
            size_t slash = S.macroPath.find_last_of("/\\");
            std::string name = slash == std::string::npos ? S.macroPath : S.macroPath.substr(slash + 1);
            m_macroLabel->setString(fmt::format("Makro: {}", name).c_str());
        }

        size_t savedValid = 0;
        if (auto pl = PlayLayer::get()) {
            if (LevelCache::has(pl, &savedValid)) {
                double avgMs = 0.0, avgFrames = 0.0;
                size_t statCount = 0;
                if (S.cbfEnabled && S.computeCbfStats(avgMs, avgFrames, statCount)) {
                    m_cacheInfoLabel->setString(fmt::format("Analiza: {} timingow | CBF: {:.2f} frame ({:.1f}ms)",
                        savedValid, avgFrames, avgMs).c_str());
                } else {
                    m_cacheInfoLabel->setString(fmt::format("Zapisana analiza dla tego poziomu: {} timingow", savedValid).c_str());
                }
                m_cacheInfoLabel->setColor({120, 245, 145});
            } else {
                m_cacheInfoLabel->setString("Brak zapisanej analizy dla tego poziomu");
                m_cacheInfoLabel->setColor({210, 210, 210});
            }
        } else {
            m_cacheInfoLabel->setString("Wejdz na poziom i kliknij Analizuj Makro");
            m_cacheInfoLabel->setColor({255, 225, 110});
        }

        if (m_listeningForKey) {
            m_keybindLabel->setString("Nacisnij dowolny klawisz...");
            m_keybindLabel->setColor({255, 220, 80});
        } else {
            const char* keyName = CCDirector::sharedDirector()->getKeyboardDispatcher()->keyToString(S.toggleKey);
            m_keybindLabel->setString(fmt::format("Klawisz GUI: {}", keyName ? keyName : "INS").c_str());
            m_keybindLabel->setColor({255, 255, 255});
        }
    }

    bool reloadMacro(double fpsHint, std::string* errOut = nullptr, bool keepFixes = true) {
        auto& S = ModSettings::get();
        std::string err;
        Macro m;
        if (!loadMacroFile(S.macroPath, fpsHint, m, err)) {
            if (errOut) *errOut = err;
            return false;
        }
        S.macro = std::move(m);
        S.macroFPS = S.macro.fps;
        if (keepFixes) applyStoredFixes(PlayLayer::get());
        else { AutoFix::get().resetAll(); Fixes::clear(PlayLayer::get()); }
        S.windows.clear();
        Driver::get().resetMonitor();
        LevelCache::restore(PlayLayer::get());
        m_fpsInput->setString(fmt::format("{}", static_cast<int>(std::round(S.macro.fps))));
        Driver::get().refreshHud();
        return true;
    }

    void showStatusOk() {
        auto& S = ModSettings::get();
        double dur = S.macro.actions.empty() ? 0.0 : S.macro.actions.back().frame / S.macro.fps;
        std::string msg = fmt::format("[{}] {} akcji | {} TPS | czas: {:.2f}s",
            S.macro.format, S.macro.actions.size(), static_cast<int>(std::round(S.macro.fps)), dur);
        m_statusLabel->setString(msg.c_str());
        m_statusLabel->setColor({115, 245, 130});
    }

    void onPresetFPS(CCObject* sender) {
        int fps = sender->getTag();
        m_fpsInput->setString(std::to_string(fps));
        auto& S = ModSettings::get();
        S.macroFPS = fps;
        S.save();
        if (!S.macroPath.empty()) {
            std::string err;
            if (reloadMacro(fps, &err)) showStatusOk();
            else { m_statusLabel->setString(err.c_str()); m_statusLabel->setColor({255, 100, 100}); }
        }
    }

    void onPickMacro(CCObject*) {
        file::FilePickOptions options;
        options.filters.push_back({"Makra Mega Hack", {"*.gdr2", "*.gdr", "*.mhr", "*.json", "*.txt", "*.*"}});

        Ref<ModPopup> self = this;
        async::spawn(
            file::pick(file::PickMode::OpenFile, options),
            [self](auto res) {
                if (!res.isOk()) return;
                auto picked = std::move(res).unwrap();
                if (!picked.has_value()) return;

                auto& S = ModSettings::get();
                S.macroPath = std::string(picked->string());

                double fps = numFromString<double>(self->m_fpsInput->getString()).unwrapOr(240.0);
                if (fps <= 0.0) fps = 240.0;

                std::string err;
                if (self->reloadMacro(fps, &err, false)) {
                    S.autoPlayMacro = true;
                    self->m_autoPlayToggle->toggle(true);
                    self->showStatusOk();
                    Notification::create("Wczytano makro", NotificationIcon::Success)->show();
                } else {
                    self->m_statusLabel->setString(err.c_str());
                    self->m_statusLabel->setColor({255, 100, 100});
                    Notification::create(err, NotificationIcon::Error)->show();
                }
                S.save();
                self->updateLabels();
            }
        );
    }

    void onToggleCBF(CCObject*) {
        auto& S = ModSettings::get();
        S.cbfEnabled = !m_cbfToggle->isToggled();
        S.save();
        Driver::get().refreshHud();
        updateLabels();
    }

    void onToggleAutoPlay(CCObject*) {
        auto& S = ModSettings::get();
        S.autoPlayMacro = !m_autoPlayToggle->isToggled();
        S.save();
        Driver::get().refreshHud();
    }

    void onToggleRings(CCObject*) {
        auto& S = ModSettings::get();
        S.showWorldRings = !m_ringsToggle->isToggled();
        S.save();
    }

    void onToggleSounds(CCObject*) {
        auto& S = ModSettings::get();
        S.playClickSounds = !m_soundToggle->isToggled();
        S.save();
    }

    void onToggleFix(CCObject*) {
        auto& S = ModSettings::get();
        S.autoFixDeaths = !m_fixToggle->isToggled();
        S.save();
        AutoFix::get().resetState();
    }

    void onChangeKeybind(CCObject*) {
        m_listeningForKey = true;
        updateLabels();
    }

    void keyDown(enumKeyCodes key, double p1) override {
        if (m_listeningForKey) {
            if (key != KEY_None && key != KEY_Unknown) {
                ModSettings::get().toggleKey = key;
                ModSettings::get().save();
                m_listeningForKey = false;
                updateLabels();
            }
            return;
        }
        if (key == KEY_Escape || key == ModSettings::get().toggleKey) {
            this->onClose(nullptr);
            return;
        }
        Popup::keyDown(key, p1);
    }

    bool prepareMacro() {
        auto& S = ModSettings::get();
        double fps = numFromString<double>(m_fpsInput->getString()).unwrapOr(240.0);
        if (fps <= 0.0) fps = 240.0;
        S.macroFPS = fps;
        S.save();

        if (!PlayLayer::get()) {
            Notification::create("Wejdz najpierw na poziom!", NotificationIcon::Warning)->show();
            return false;
        }
        if (!Driver::get().active()) {
            Notification::create("Mod nie dziala w edytorze - odpal poziom normalnie.", NotificationIcon::Warning)->show();
            return false;
        }
        if (S.macroPath.empty()) {
            Notification::create("Najpierw wybierz plik makra!", NotificationIcon::Error)->show();
            return false;
        }
        if (S.macro.empty() || std::abs(S.macro.fps - fps) > 0.5 || S.macro.path != S.macroPath) {
            std::string err;
            if (!reloadMacro(fps, &err)) {
                Notification::create(err, NotificationIcon::Error)->show();
                return false;
            }
        }
        return true;
    }

    void resumeGame() {
        if (auto scene = CCDirector::sharedDirector()->getRunningScene()) {
            CCArrayExt<CCNode*> children = scene->getChildren();
            std::vector<PauseLayer*> pauseLayers;
            for (auto* child : children) {
                if (auto p = typeinfo_cast<PauseLayer*>(child)) pauseLayers.push_back(p);
            }
            for (auto* p : pauseLayers) p->onResume(nullptr);
        }
    }

    void onPlayMacroNow(CCObject*) {
        if (!prepareMacro()) return;
        auto& S = ModSettings::get();
        S.autoPlayMacro = true;
        S.save();

        auto pl = PlayLayer::get();
        resumeGame();
        this->onClose(nullptr);
        pl->resetLevel();
    }

    void onLoadSavedCache(CCObject*) {
        auto pl = PlayLayer::get();
        if (!pl) return;
        if (!prepareMacro()) return;

        if (LevelCache::restore(pl)) {
            ModSettings::get().autoPlayMacro = true;
            ModSettings::get().save();
            Driver::get().refreshHud();
            resumeGame();
            this->onClose(nullptr);
            pl->resetLevel();
            Notification::create("Wczytano zapisana analize poziomu!", NotificationIcon::Success)->show();
        } else {
            Notification::create("Zapisana analiza nie pasuje do tego makra/poziomu.", NotificationIcon::Warning)->show();
        }
    }

    void onAnalyzeMacro(CCObject*) {
        if (!prepareMacro()) return;
        this->onClose(nullptr);
        auto fullScreen = FullScreenAnalysisLayer::create();
        fullScreen->show();
    }
};

// ============================================================================
// 11. SKROT KLAWISZOWY (INS)
// ============================================================================

class $modify(FWCKeyboardDispatcher, CCKeyboardDispatcher) {
    bool dispatchKeyboardMSG(enumKeyCodes key, bool isKeyDown, bool isKeyRepeat, double timestamp) {
        if (isKeyDown && !isKeyRepeat && key == ModSettings::get().toggleKey) {
            auto scene = CCDirector::sharedDirector()->getRunningScene();
            if (scene && !scene->getChildByID("fwc-settings-popup") && !ModSettings::get().isAnalysisScreenOpen) {
                auto popup = ModPopup::create();
                popup->setID("fwc-settings-popup");
                popup->show();
                return true;
            }
        }
        return CCKeyboardDispatcher::dispatchKeyboardMSG(key, isKeyDown, isKeyRepeat, timestamp);
    }
};

$on_mod(Loaded) {
    ModSettings::get().loadFromSaved();
}
