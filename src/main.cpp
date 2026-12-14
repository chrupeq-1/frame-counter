// ============================================================================
//  Frame Window Counter
//
//  Replay GDR jest liczony wlasnym, 0-based licznikiem krokow symulacji:
//  event z frame=N jest podawany przed N-tym krokiem. Nie uzywamy do tego
//  m_currentProgress, poniewaz silnik moze zwiekszac ten licznik o 1 albo 2.
//  Kazdy krok ma stale dt = 1 / TPS zapisane w makrze.
//
//  Jesli gra nie wykona kroku albo pierwsze wejscie nie uruchomi poziomu,
//  odtwarzanie jest zatrzymywane. Nie przesuwamy spoznionych inputow na pozniej.
//  Analizator oblicza lokalne okna przetrwania wokol pojedynczych eventow;
//  wyniki nie sa dowodem, ze caly poziom zostal ukonczony.
// ============================================================================

#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/CCKeyboardDispatcher.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/utils/file.hpp>
#include <fmt/format.h>

// Obsluga binarnych plikow .gdr jest opcjonalna i wymaga osobnej
// zaleznosci GDR dolaczonej do projektu (naglowek <gdr/gdr.hpp>).
// Domyslnie wylaczona, aby projekt Geode kompilowal sie bez tej biblioteki.
// Pliki Mega Hack .mhr.json oraz pozostale obslugiwane JSON/TXT nadal dzialaja.
// Aby wlaczyc binarne .gdr, dolacz biblioteke GDR w CMake i ustaw FWC_USE_GDR=1.
#ifndef FWC_USE_GDR
#define FWC_USE_GDR 0
#endif

#if FWC_USE_GDR
#include <gdr/gdr.hpp>
#endif

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

using namespace geode::prelude;

// ============================================================================
// 1. DANE I USTAWIENIA
// ============================================================================

struct MacroAction {
    uint64_t frame = 0;  // oryginalny licznik klatek GDR (0-based, bez obcinania do int)
    int button = 1;      // 1 = skok, 2 = lewo, 3 = prawo (platformer)
    bool down = true;
    bool player2 = false;
};

struct Macro {
    std::vector<MacroAction> actions;
    double fps = 240.0; // TPS: fizyczne ticki symulacji na sekunde (framerate pliku)
    std::string format;
    std::string path;
    uint64_t hash = 0;
    uint32_t levelId = 0;
    int gameVersion = 0;
    std::string levelName;
    bool hasLevelMetadata = false;
    int replaySeed = 0;
    bool hasReplaySeed = false;
    bool platformer = false;
    bool hasModeMetadata = false;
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
    double macroFPS = 240.0; // legacy name; wartosc jest TPS, nie monitorowym FPS
    bool autoPlayMacro = true;
    bool showWorldRings = true;
    bool playClickSounds = true;
    std::string macroPath;
    enumKeyCodes toggleKey = KEY_Insert;

    Macro macro;
    std::vector<double> windows;       // rownolegle do macro.actions; <0 = brak analizy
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
        macroFPS = mod->getSavedValue<double>("macro-tps", mod->getSavedValue<double>("macro-fps", 240.0));
        autoPlayMacro = mod->getSavedValue<bool>("auto-play", true);
        showWorldRings = mod->getSavedValue<bool>("show-rings", true);
        playClickSounds = mod->getSavedValue<bool>("play-sounds", true);
        macroPath = mod->getSavedValue<std::string>("macro-path", "");
        toggleKey = static_cast<enumKeyCodes>(
            mod->getSavedValue<int>("toggle-key", static_cast<int>(KEY_Insert))
        );
    }

    void save() {
        auto mod = Mod::get();
        mod->setSavedValue("cbf-enabled", cbfEnabled);
        mod->setSavedValue("macro-tps", macroFPS);
        mod->setSavedValue("auto-play", autoPlayMacro);
        mod->setSavedValue("show-rings", showWorldRings);
        mod->setSavedValue("play-sounds", playClickSounds);
        mod->setSavedValue("macro-path", macroPath);
        mod->setSavedValue("toggle-key", static_cast<int>(toggleKey));
    }

    static std::vector<TierDefinition> getCBFTiers() {
        return {
            {"<=12", 10.0001, 12.00, {185, 130, 255}},
            {"<10",   8.0001, 10.00, {135, 145, 255}},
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

    static bool isValidWindow(double w) { return w > 0.0 && w <= 12.0; }

    static int matchTierIndex(double window60Hz, bool cbf) {
        auto tiers = cbf ? getCBFTiers() : getNonCBFTiers();
        double val = cbf ? window60Hz : std::max(1.0, std::round(window60Hz));
        if (val > 12.0 || val <= 0.0) return -1;
        for (int i = 0; i < static_cast<int>(tiers.size()); ++i) {
            if (val >= tiers[i].minInclusive && val <= tiers[i].maxInclusive) return i;
        }
        return -1;
    }

    static ccColor3B getColorForWindow(double window60Hz, bool cbf) {
        auto tiers = cbf ? getCBFTiers() : getNonCBFTiers();
        int idx = matchTierIndex(window60Hz, cbf);
        if (idx >= 0 && idx < static_cast<int>(tiers.size())) return tiers[idx].color;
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

static int jInt(const matjson::Value& o, const char* k, int def) {
    if (!o.contains(k)) return def;
    auto value = o[k].asDouble();
    if (!value.isOk()) return def;
    const double number = value.unwrap();
    if (!std::isfinite(number) || std::floor(number) != number ||
        number < static_cast<double>(std::numeric_limits<int>::min()) ||
        number > static_cast<double>(std::numeric_limits<int>::max())) return def;
    return static_cast<int>(number);
}

static bool jFrame(const matjson::Value& o, const char* k, uint64_t& out) {
    if (!o.contains(k)) return false;
    auto value = o[k].asDouble();
    if (!value.isOk()) return false;
    const double frame = value.unwrap();
    // JSON numbers are IEEE-754 doubles: accept only exact, non-negative
    // integer frame values that can be represented safely.
    if (!std::isfinite(frame) || frame < 0.0 ||
        frame > 9007199254740991.0 || std::floor(frame) != frame) {
        return false;
    }
    out = static_cast<uint64_t>(frame);
    return true;
}

static bool jBool(const matjson::Value& o, const char* k, bool def) {
    if (!o.contains(k)) return def;
    const auto& value = o[k];
    if (value.isBool()) return value.asBool().unwrapOr(def);
    auto number = value.asDouble();
    if (!number.isOk() || !std::isfinite(number.unwrap())) return def;
    return number.unwrap() != 0.0;
}

#if FWC_USE_GDR
// Standardowy reader GDR2: Mega Hack zapisuje podstawowe eventy frame/button/player/down.
// Input<> nie deklaruje wlasnego rozszerzenia fizyki, ktorego tagu nie znamy z samego main.cpp.
using FWCInput = gdr::Input<>;

struct FWCReplay : gdr::Replay<FWCReplay, FWCInput> {
    FWCReplay() : Replay("FrameWindowCounter", 1) {}
};

template <class R>
static bool unwrapReplay(R&& r, FWCReplay& out) {
    if constexpr (requires { r.isOk(); }) {
        if (!r.isOk()) return false;
        out = std::move(r).unwrap();
        return true;
    } else {
        out = std::move(r);
        return true;
    }
}

static bool loadBinaryGDR(const std::vector<uint8_t>& bytes, double& fps, Macro& m, std::string& err) {
    FWCReplay replay;
    if (!unwrapReplay(FWCReplay::importData(bytes), replay)) {
        err = "Biblioteka GDR nie odczytala pliku (uszkodzony lub nieobslugiwana wersja).";
        return false;
    }
    if (std::isfinite(replay.framerate) && replay.framerate >= 1.f && replay.framerate <= 20000.f)
        fps = replay.framerate;
    m.levelId = replay.levelInfo.id;
    m.levelName = replay.levelInfo.name;
    m.gameVersion = replay.gameVersion;
    m.hasLevelMetadata = m.levelId > 0 || !m.levelName.empty();
    m.replaySeed = replay.seed;
    m.hasReplaySeed = replay.seed != 0;
    m.platformer = replay.platformer;
    m.hasModeMetadata = true;
    for (auto const& in : replay.inputs) {
        MacroAction a;
        a.frame = static_cast<uint64_t>(in.frame);
        a.button = static_cast<int>(in.button);
        if (a.button == 0) a.button = 1;
        a.down = in.down;
        a.player2 = in.player2;
        m.actions.push_back(a);
    }
    if (m.actions.empty()) { err = "Makro GDR nie zawiera inputow."; return false; }
    m.format = "GDR";
    return true;
}
#endif


// Native GDR2 reader. The GDR2 stream uses LEB128 integers, length-prefixed
// strings, big-endian float/double values, and delta-packed input frames.
// This implementation intentionally has no external <gdr/gdr.hpp> dependency.
static bool parseBinaryGDR2(const std::vector<uint8_t>& bytes, Macro& m, std::string& err) {
    size_t pos = 0;
    auto fail = [&](const char* message) {
        err = message;
        return false;
    };

    auto readVar = [&](uint64_t& out) -> bool {
        out = 0;
        unsigned shift = 0;
        for (unsigned n = 0; n < 10; ++n) {
            if (pos >= bytes.size() || shift >= 64) return false;
            uint8_t b = bytes[pos++];
            if (shift == 63 && (b & 0x7e)) return false;
            out |= static_cast<uint64_t>(b & 0x7f) << shift;
            if (!(b & 0x80)) return true;
            shift += 7;
        }
        return false;
    };

    auto readString = [&](std::string& out) -> bool {
        uint64_t len = 0;
        if (!readVar(len) || len > bytes.size() - pos) return false;
        out.assign(reinterpret_cast<const char*>(bytes.data() + pos), static_cast<size_t>(len));
        pos += static_cast<size_t>(len);
        return true;
    };

    auto readBigFloat = [&](float& out) -> bool {
        if (bytes.size() - pos < 4) return false;
        uint32_t bits = (static_cast<uint32_t>(bytes[pos]) << 24) |
                        (static_cast<uint32_t>(bytes[pos + 1]) << 16) |
                        (static_cast<uint32_t>(bytes[pos + 2]) << 8) |
                        static_cast<uint32_t>(bytes[pos + 3]);
        pos += 4;
        std::memcpy(&out, &bits, sizeof(out));
        return true;
    };

    auto readBigDouble = [&](double& out) -> bool {
        if (bytes.size() - pos < 8) return false;
        uint64_t bits = 0;
        for (int n = 0; n < 8; ++n) bits = (bits << 8) | bytes[pos++];
        std::memcpy(&out, &bits, sizeof(out));
        return true;
    };

    if (bytes.size() < 4 || bytes[0] != 'G' || bytes[1] != 'D' || bytes[2] != 'R')
        return fail("To nie jest plik GDR.");
    pos = 3;

    uint64_t version = 0;
    std::string inputTag, author, description, botName, levelName;
    if (!readVar(version) || version != 2)
        return fail("Nieobslugiwana wersja pliku GDR (wymagany GDR2).");
    if (!readString(inputTag) || !readString(author) || !readString(description))
        return fail("Uszkodzony naglowek/metadane GDR2.");

    float duration = 0.f;
    uint64_t gameVersion = 0, seed = 0, coins = 0, ldm = 0, platformer = 0;
    double framerate = 0.0;
    if (!readBigFloat(duration) || !readVar(gameVersion) || !readBigDouble(framerate) ||
        !readVar(seed) || !readVar(coins) || !readVar(ldm) || !readVar(platformer))
        return fail("Niekompletne metadane GDR2.");
    uint64_t botVersion = 0, levelId = 0;
    if (!readString(botName) || !readVar(botVersion) || !readVar(levelId) || !readString(levelName))
        return fail("Niekompletne informacje o bocie/poziomie w GDR2.");

    uint64_t replayExtensionSize = 0;
    if (!readVar(replayExtensionSize) || replayExtensionSize > bytes.size() - pos)
        return fail("Nieprawidlowy blok rozszerzen GDR2.");
    pos += static_cast<size_t>(replayExtensionSize);

    // Death frames are delta encoded. They are metadata only for this mod.
    uint64_t deathCount = 0;
    if (!readVar(deathCount) || deathCount > 10000000)
        return fail("Nieprawidlowa liczba death-frame w GDR2.");
    uint64_t deathFrame = 0;
    for (uint64_t n = 0; n < deathCount; ++n) {
        uint64_t delta = 0;
        if (!readVar(delta) || delta > UINT64_MAX - deathFrame)
            return fail("Uszkodzona lista death-frame w GDR2.");
        deathFrame += delta;
    }

    uint64_t inputCount = 0, p1Count = 0;
    if (!readVar(inputCount) || !readVar(p1Count) ||
        inputCount == 0 || inputCount > 10000000 || p1Count > inputCount)
        return fail("GDR2 nie zawiera poprawnej listy inputow.");

    m.actions.clear();
    m.actions.reserve(static_cast<size_t>(inputCount));
    uint64_t frame = 0;
    for (uint64_t n = 0; n < inputCount; ++n) {
        uint64_t packed = 0;
        if (!readVar(packed)) return fail("Niekompletny event input w GDR2.");

        MacroAction action;
        action.player2 = n >= p1Count;
        if (n == p1Count) frame = 0; // P2 frame deltas start from zero independently.

        if (platformer != 0) {
            const uint64_t delta = packed >> 3;
            if (delta > UINT64_MAX - frame) return fail("Przepelnienie numeru klatki w GDR2.");
            frame += delta;
            action.button = static_cast<int>((packed >> 1) & 0x3);
            action.down = (packed & 1) != 0;
            if (action.button < 1 || action.button > 3)
                return fail("Nieobslugiwany przycisk platformerowy w GDR2.");
        } else {
            const uint64_t delta = packed >> 1;
            if (delta > UINT64_MAX - frame) return fail("Przepelnienie numeru klatki w GDR2.");
            frame += delta;
            action.button = 1;
            action.down = (packed & 1) != 0;
        }
        action.frame = frame;
        m.actions.push_back(action);

        // GDR2 may append per-input extension blobs when an input tag is set.
        if (!inputTag.empty()) {
            uint64_t inputExtSize = 0;
            if (!readVar(inputExtSize) || inputExtSize > bytes.size() - pos)
                return fail("Nieprawidlowe rozszerzenie eventu GDR2.");
            pos += static_cast<size_t>(inputExtSize);
        }
    }

    if (!std::isfinite(framerate) || framerate < 1.0 || framerate > 20000.0)
        return fail("GDR2 zawiera nieprawidlowy TPS/framerate.");

    std::stable_sort(m.actions.begin(), m.actions.end(),
        [](const MacroAction& a, const MacroAction& b) { return a.frame < b.frame; });

    m.fps = framerate;
    m.gameVersion = static_cast<int>(std::min<uint64_t>(gameVersion, INT_MAX));
    m.levelId = static_cast<uint32_t>(std::min<uint64_t>(levelId, UINT32_MAX));
    m.levelName = levelName;
    m.hasLevelMetadata = m.levelId > 0 || !m.levelName.empty();
    m.replaySeed = static_cast<int>(std::min<uint64_t>(seed, INT_MAX));
    m.hasReplaySeed = seed != 0;
    m.platformer = platformer != 0;
    m.hasModeMetadata = true;
    m.format = "GDR2";
    return true;
}

static bool parseJsonMacro(const std::string& content, double& fps, Macro& m, std::string& err) {
    auto parsed = matjson::parse(content);
    if (!parsed.isOk()) { err = "Blad skladni JSON makra."; return false; }
    auto root = std::move(parsed).unwrap();

    if (root.isObject()) {
        m.levelId = static_cast<uint32_t>(std::max(0, jInt(root, "levelId", jInt(root, "level_id", 0))));
        m.gameVersion = jInt(root, "gameVersion", jInt(root, "game_version", 0));
        if (root.contains("levelName")) m.levelName = root["levelName"].asString().unwrapOr("");
        else if (root.contains("level_name")) m.levelName = root["level_name"].asString().unwrapOr("");
        m.hasLevelMetadata = m.levelId > 0 || !m.levelName.empty();
        if (root.contains("seed")) {
            m.replaySeed = jInt(root, "seed", 0);
            m.hasReplaySeed = m.replaySeed != 0;
        }
        if (root.contains("platformer")) {
            m.platformer = jBool(root, "platformer", false);
            m.hasModeMetadata = true;
        }

        double f = 0.0;
        if (root.contains("framerate")) f = root["framerate"].asDouble().unwrapOr(0.0);
        else if (root.contains("tps")) f = root["tps"].asDouble().unwrapOr(0.0);
        else if (root.contains("ticksPerSecond")) f = root["ticksPerSecond"].asDouble().unwrapOr(0.0);
        else if (root.contains("fps")) f = root["fps"].asDouble().unwrapOr(0.0);
        else if (root.contains("meta") && root["meta"].isObject()) {
            const auto& meta = root["meta"];
            if (meta.contains("framerate")) f = meta["framerate"].asDouble().unwrapOr(0.0);
            else if (meta.contains("tps")) f = meta["tps"].asDouble().unwrapOr(0.0);
            else if (meta.contains("fps")) f = meta["fps"].asDouble().unwrapOr(0.0);
        }
        if (std::isfinite(f) && f >= 1.0 && f <= 20000.0) fps = f;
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

    // Mega Hack mhr.json zawiera rowniez rekordy niebedace inputami (type != 45).
    // Jesli plik uzywa pola type i ma rekordy 45, bierzemy tylko je. Jesli type
    // w ogole nie wystepuje, traktujemy wszystkie obiekty jak zwykle eventy inputu.
    bool hasTypedInputs = false;
    bool hasAnyType = false;
    for (const auto& item : arr) {
        if (!item.isObject() || !item.contains("type")) continue;
        hasAnyType = true;
        if (jInt(item, "type", -1) == 45) hasTypedInputs = true;
    }

    // Jesli plik deklaruje typy zdarzen, nie zgadujemy ich znaczenia.
    // Mega Hack input ma type=45; inne typy nie sa kliknieciami.
    if (hasAnyType && !hasTypedInputs) {
        err = "JSON zawiera typowane eventy, ale nie znaleziono inputow type=45 (Mega Hack).";
        return false;
    }

    for (const auto& item : arr) {
        if (!item.isObject()) continue;
        if (hasAnyType && jInt(item, "type", -1) != 45) continue;

        int btn = jInt(item, "btn", jInt(item, "button", 1));
        if (btn == 0) btn = 1; // zwykly skok moze byc zapisany jako 0
        if (btn < 1 || btn > 3) continue;

        MacroAction a;
        a.button = btn;
        const bool hasFrame = item.contains("frame")
            ? jFrame(item, "frame", a.frame)
            : jFrame(item, "f", a.frame);
        if (!hasFrame) {
            err = "JSON zawiera input bez poprawnego, calkowitego numeru frame.";
            return false;
        }
        a.down = jBool(item, "down", jBool(item, "hold", true));
        a.player2 = jBool(item, "2p", jBool(item, "p2", jBool(item, "player2", false)));
        m.actions.push_back(a);
    }
    if (m.actions.empty()) { err = "JSON nie zawiera zadnych inputow."; return false; }
    m.format = "JSON";
    return true;
}

static bool parseTxtMacro(const std::string& content, double& fps, Macro& m, std::string& err) {
    std::istringstream iss(content);
    std::string line;
    bool firstMeaningfulLine = true;
    size_t lineNo = 0;

    while (std::getline(iss, line)) {
        ++lineNo;
        auto firstNonSpace = line.find_first_not_of(" \t\r");
        if (firstNonSpace == std::string::npos) continue;
        if (line[firstNonSpace] == '#' || line[firstNonSpace] == ';') continue;

        if (line[firstNonSpace] == '-') {
            err = fmt::format("Ujemna klatka w TXT (linia {}).", lineNo);
            return false;
        }

        std::istringstream ls(line);
        uint64_t frame = 0;
        int down = 0;
        int button = 1;
        int player1 = 1;

        if (!(ls >> frame)) continue;

        // Wspierany format tekstowy: frame down button player1.
        if (ls >> down) {
            if (ls >> button) {
                if (!(ls >> player1)) {
                    // Starszy wariant: frame down player2 (przycisk = jump).
                    player1 = button == 0 ? 1 : 0;
                    button = 1;
                }
                if (button < 1 || button > 3) {
                    err = fmt::format("Nieprawidlowy przycisk w TXT (linia {}).", lineNo);
                    return false;
                }
                MacroAction a;
                a.frame = frame;
                a.button = button;
                a.down = down != 0;
                // Czwarta kolumna tego formatu oznacza player1 (1 = P1, 0 = P2).
                a.player2 = player1 == 0;
                m.actions.push_back(a);
            } else {
                // Pierwsza linia moze zawierac tylko TPS.
                if (firstMeaningfulLine && frame >= 1 && frame <= 20000)
                    fps = static_cast<double>(frame);
                else {
                    err = fmt::format("Niepelny rekord TXT (linia {}).", lineNo);
                    return false;
                }
            }
        } else {
            // Linia skladajaca sie z samego TPS.
            if (firstMeaningfulLine && frame >= 1 && frame <= 20000)
                fps = static_cast<double>(frame);
            else {
                err = fmt::format("Nieprawidlowy rekord TXT (linia {}).", lineNo);
                return false;
            }
        }
        firstMeaningfulLine = false;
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

    // Rozpoznanie: JSON / TXT / binarny. Eksporty Windows moga miec UTF-8 BOM.
    if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF)
        bytes.erase(bytes.begin(), bytes.begin() + 3);
    size_t i = 0;
    while (i < bytes.size() && (bytes[i] == ' ' || bytes[i] == '\t' || bytes[i] == '\r' || bytes[i] == '\n')) ++i;
    bool isJson = i < bytes.size() && (bytes[i] == '{' || bytes[i] == '[');
    bool isText = true;
    for (size_t n = 0; n < std::min<size_t>(bytes.size(), 128); ++n) {
        uint8_t c = bytes[n];
        if (c < 9 || (c > 13 && c < 32) || c > 126) { isText = false; break; }
    }

    bool ok = false;
    if (isJson) {
        ok = parseJsonMacro(std::string(bytes.begin(), bytes.end()), m.fps, m, err);
    } else if (isText) {
        ok = parseTxtMacro(std::string(bytes.begin(), bytes.end()), m.fps, m, err);
    } else {
        if (bytes.size() >= 4 && bytes[0] == 'G' && bytes[1] == 'D' && bytes[2] == 'R' && bytes[3] == 2) {
            ok = parseBinaryGDR2(bytes, m, err);
        } else {
#if FWC_USE_GDR
            ok = loadBinaryGDR(bytes, m.fps, m, err);
#else
            err = "Nieobslugiwany format binarny. Ten plik nie jest GDR2.";
#endif
        }
    }
    if (!ok) return false;
    if (!std::isfinite(m.fps) || m.fps < 1.0 || m.fps > 20000.0) {
        err = "Nieprawidlowy TPS makra (dozwolone 1-20000).";
        return false;
    }
    for (const auto& action : m.actions) {
        if (action.button < 1 || action.button > 3) {
            err = "Makro zawiera nieobslugiwany przycisk.";
            return false;
        }
    }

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
        return (Mod::get()->getSaveDir() / "fwc_cache_v4.json").string();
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
            {"hash", fmt::format("{}", S.macro.hash)},
            {"count", static_cast<int>(S.macro.actions.size())},
            {"tps", S.macro.fps},
            {"cbf", S.cbfEnabled},
            {"syncVersion", 2},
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

        if (e["hash"].asString().unwrapOr("") != fmt::format("{}", S.macro.hash)) return false;
        if (e["count"].asInt().unwrapOr(-1) != static_cast<int>(S.macro.actions.size())) return false;
        if (e["syncVersion"].asInt().unwrapOr(-1) != 2) return false;
        const double cachedTps = e["tps"].asDouble().unwrapOr(-1.0);
        if (!std::isfinite(cachedTps) || std::abs(cachedTps - S.macro.fps) > 0.0001) return false;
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
        // sprawdza bez nadpisywania aktualnego stanu
        auto& S = ModSettings::get();
        auto backup = S.windows;
        bool ok = restore(pl, validOut);
        S.windows = std::move(backup);
        return ok;
    }
};

// ============================================================================
// 4. HUD
// ============================================================================

class CounterHUD : public CCNode {
private:
    bool m_currentCBF = true;
    std::vector<TierDefinition> m_tiers;
    std::vector<int> m_counts;
    std::vector<CCLabelBMFont*> m_countLabels;
    std::vector<CCSprite*> m_glowSprites;
    CCLabelBMFont* m_macroStatusLabel = nullptr;
    int m_lastHighlightedIdx = -1;

public:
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

    void rebuildLayout(bool cbfMode) {
        this->removeAllChildren();
        m_countLabels.clear();
        m_glowSprites.clear();

        m_currentCBF = cbfMode;
        m_tiers = cbfMode ? ModSettings::getCBFTiers() : ModSettings::getNonCBFTiers();
        m_counts.assign(m_tiers.size(), 0);
        m_lastHighlightedIdx = -1;

        float rowSpacing = cbfMode ? 17.5f : 21.0f;
        float fontScale = cbfMode ? 0.44f : 0.50f;

        for (size_t i = 0; i < m_tiers.size(); ++i) {
            float y = -static_cast<float>(i) * rowSpacing;
            const auto& tier = m_tiers[i];

            auto nameLbl = CCLabelBMFont::create(fmt::format("{}:", tier.label).c_str(), "bigFont.fnt");
            nameLbl->setAnchorPoint({1.f, 0.5f});
            nameLbl->setPosition({-28.f, y});
            nameLbl->setScale(fontScale);
            nameLbl->setColor(tier.color);
            this->addChild(nameLbl, 2);

            auto glow = CCSprite::createWithSpriteFrameName("shine.png");
            if (!glow) glow = CCSprite::createWithSpriteFrameName("particle_00_001.png");
            if (glow) {
                glow->setPosition({-11.f, y});
                glow->setScale(0.75f);
                glow->setOpacity(0);
                glow->setBlendFunc({GL_SRC_ALPHA, GL_ONE});
                this->addChild(glow, 1);
            }

            auto countLbl = CCLabelBMFont::create("0", "bigFont.fnt");
            countLbl->setPosition({-11.f, y});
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
        m_macroStatusLabel->setScale(0.55f);
        m_macroStatusLabel->setColor({180, 180, 180});
        this->addChild(m_macroStatusLabel, 3);
    }

    void updateMacroStatus(size_t executed, size_t total, bool active) {
        if (!m_macroStatusLabel) return;
        if (total == 0) {
            m_macroStatusLabel->setString("Makro: BRAK (INS)");
            m_macroStatusLabel->setColor({180, 180, 180});
        } else if (!active) {
            m_macroStatusLabel->setString(fmt::format("Makro: PAUZA ({})", total).c_str());
            m_macroStatusLabel->setColor({255, 210, 100});
        } else {
            m_macroStatusLabel->setString(fmt::format("Makro: ON ({}/{})", executed, total).c_str());
            m_macroStatusLabel->setColor({115, 245, 130});
        }
    }

    void registerAction(double window60Hz) {
        if (m_currentCBF != ModSettings::get().cbfEnabled) rebuildLayout(ModSettings::get().cbfEnabled);

        int idx = ModSettings::matchTierIndex(window60Hz, m_currentCBF);
        if (idx < 0 || idx >= static_cast<int>(m_counts.size())) return;

        m_counts[idx]++;
        m_countLabels[idx]->setString(std::to_string(m_counts[idx]).c_str());

        if (m_lastHighlightedIdx >= 0 && m_lastHighlightedIdx != idx) {
            int prev = m_lastHighlightedIdx;
            m_countLabels[prev]->setColor(m_tiers[prev].color);
            if (m_glowSprites[prev]) { m_glowSprites[prev]->stopAllActions(); m_glowSprites[prev]->setOpacity(0); }
        }

        float baseScale = m_currentCBF ? 0.44f : 0.50f;
        m_countLabels[idx]->stopAllActions();
        m_countLabels[idx]->setColor({245, 255, 245});
        m_countLabels[idx]->setScale(baseScale * 1.28f);
        m_countLabels[idx]->runAction(CCEaseBackOut::create(CCScaleTo::create(0.22f, baseScale)));

        if (m_glowSprites[idx]) {
            m_glowSprites[idx]->stopAllActions();
            m_glowSprites[idx]->setOpacity(195);
            m_glowSprites[idx]->setScale(0.85f);
            m_glowSprites[idx]->runAction(CCScaleTo::create(0.25f, 0.72f));
        }
        m_lastHighlightedIdx = idx;
    }

    void resetCounts() {
        for (size_t i = 0; i < m_counts.size(); ++i) {
            m_counts[i] = 0;
            m_countLabels[i]->setString("0");
            m_countLabels[i]->setColor(m_tiers[i].color);
            if (m_glowSprites[i]) { m_glowSprites[i]->stopAllActions(); m_glowSprites[i]->setOpacity(0); }
        }
        m_lastHighlightedIdx = -1;
    }
};

// ============================================================================
// 5. EFEKTY (dzwiek + kolko)
// ============================================================================

static void playClickSound(double w, bool cbf) {
    if (!ModSettings::get().playClickSounds) return;
    auto engine = FMODAudioEngine::sharedEngine();
    if (!engine) return;
    double val = cbf ? w : std::max(1.0, std::round(w));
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
    constexpr float radius = 7.5f;
    constexpr float pi = 3.14159265358979323846f;

    CCPoint verts[segments];
    for (int i = 0; i < segments; ++i) {
        float angle = (2.f * pi * i) / segments;
        verts[i] = ccp(std::cos(angle) * radius, std::sin(angle) * radius);
    }

    auto drawNode = CCDrawNode::create();
    ccColor4F transparent = {0.f, 0.f, 0.f, 0.f};
    ccColor4F black = {0.f, 0.f, 0.f, 1.f};
    ccColor4F inner = {color.r / 255.f, color.g / 255.f, color.b / 255.f, 1.f};
    drawNode->drawPolygon(verts, segments, transparent, 2.0f, black);
    drawNode->drawPolygon(verts, segments, transparent, 1.1f, inner);
    container->addChild(drawNode, 1);

    std::string text = cbf ? fmt::format("{:.2f}", w)
                           : fmt::format("{}", static_cast<int>(std::max(1.0, std::round(w))));
    auto label = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
    label->setAnchorPoint({1.f, 0.5f});
    label->setPosition({-12.f, 0.f});
    label->setScale(0.36f);
    label->setColor(color);
    container->addChild(label, 2);

    container->setScale(0.75f);
    container->runAction(CCSequence::create(
        CCEaseBackOut::create(CCScaleTo::create(0.12f, 1.0f)),
        CCDelayTime::create(2.0f),
        CCCallFunc::create(container, callfunc_selector(CCNode::removeFromParent)),
        nullptr
    ));
    parent->addChild(container);
}

// ============================================================================
// 6. DRIVER - jedno miejsce, ktore krokuje fizyke i podaje inputy
// ============================================================================

class Driver {
public:
    CounterHUD* hud = nullptr;
    CCNode* worldOverlay = nullptr;

    bool raw = false;                 // update uruchomiony wewnetrznie
    bool injectingMacroInput = false; // aktualnie podajemy event makra
    bool playbackInputLock = false;   // blokuje fizyczne inputy gracza
    bool playbackFailed = false;
    std::string playbackError;

    double acc = 0.0;
    bool needBase = true;
    uint64_t playbackFrame = 0;       // licznik klatek GDR, 0-based
    size_t cursor = 0;
    bool held[2][4] = {};             // [P1/P2][button]

    static Driver& get() {
        static Driver d;
        return d;
    }

    static bool isDead(GJBaseGameLayer* gl) {
        return (gl->m_player1 && gl->m_player1->m_isDead) ||
               (gl->m_player2 && gl->m_player2->m_isDead);
    }

    // Jeden krok osi czasu makra. Nie wolno oceniac kroku po m_currentProgress:
    // procent poziomu jest zaokraglany/aktualizowany rzadziej niz kazdy tick,
    // wiec przez wiele poprawnych klatek jego wartosc pozostaje taka sama.
    // Sukces oznacza, ze przekazalismy silnikowi poprawny dt i wywolalismy update.
    static int64_t stepOnce(GJBaseGameLayer* gl, double fps) {
        if (!gl || !std::isfinite(fps) || fps < 1.0 || fps > 20000.0) return -1;
        gl->update(static_cast<float>(1.0 / fps));
        return 1;
    }

    void releaseAll(GJBaseGameLayer* gl) {
        if (!gl) {
            for (auto& player : held) for (bool& down : player) down = false;
            return;
        }
        bool previousInjectionState = injectingMacroInput;
        injectingMacroInput = true;
        for (int player = 0; player < 2; ++player) {
            for (int button = 1; button <= 3; ++button) {
                if (!held[player][button]) continue;
                gl->handleButton(false, button, player == 0);
                held[player][button] = false;
            }
        }
        injectingMacroInput = previousInjectionState;
    }

    void onLevelReset(GJBaseGameLayer* gl) {
        (void)gl;
        acc = 0.0;
        needBase = true;
        playbackFrame = 0;
        cursor = 0;
        playbackFailed = false;
        playbackError.clear();
        injectingMacroInput = false;
        for (auto& player : held) for (bool& down : player) down = false;

        auto& S = ModSettings::get();
        playbackInputLock = S.autoPlayMacro && !S.macro.empty();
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
            hud->updateMacroStatus(cursor, S.macro.actions.size(), S.autoPlayMacro && !playbackFailed);
        }
    }

    void markDeath(GJBaseGameLayer* gl, uint64_t frame) {
        if (!gl || !worldOverlay) return;

        auto addMarker = [&](CCPoint pos, const char* playerName) {
            auto marker = CCNode::create();
            marker->setPosition(pos);
            marker->setZOrder(10000);

            constexpr int segments = 32;
            constexpr float radius = 10.f;
            constexpr float pi = 3.14159265358979323846f;
            CCPoint verts[segments];
            for (int i = 0; i < segments; ++i) {
                float angle = (2.f * pi * i) / segments;
                verts[i] = ccp(std::cos(angle) * radius, std::sin(angle) * radius);
            }

            auto draw = CCDrawNode::create();
            ccColor4F transparent = {0.f, 0.f, 0.f, 0.f};
            ccColor4F red = {1.f, 0.12f, 0.12f, 1.f};
            draw->drawPolygon(verts, segments, transparent, 3.5f, red);

            // Wyrazny krzyzyk w srodku znacznika.
            CCPoint crossA[4] = {ccp(-2.f, -8.f), ccp(2.f, -8.f), ccp(2.f, 8.f), ccp(-2.f, 8.f)};
            CCPoint crossB[4] = {ccp(-8.f, -2.f), ccp(8.f, -2.f), ccp(8.f, 2.f), ccp(-8.f, 2.f)};
            draw->drawPolygon(crossA, 4, red, 0.f, red);
            draw->drawPolygon(crossB, 4, red, 0.f, red);
            marker->addChild(draw);

            auto label = CCLabelBMFont::create(
                fmt::format("SMIERC {} | frame {}", playerName, frame).c_str(),
                "bigFont.fnt"
            );
            label->setAnchorPoint({0.f, 0.5f});
            label->setPosition({14.f, 12.f});
            label->setScale(0.42f);
            label->setColor({255, 75, 75});
            marker->addChild(label, 2);
            worldOverlay->addChild(marker);
        };

        if (gl->m_player1 && gl->m_player1->m_isDead)
            addMarker(gl->m_player1->getPosition(), "P1");
        if (gl->m_player2 && gl->m_player2->m_isDead)
            addMarker(gl->m_player2->getPosition(), "P2");
    }

    void failPlayback(GJBaseGameLayer* gl, const std::string& reason) {
        if (playbackFailed) return;
        playbackFailed = true;
        playbackError = reason;
        if (gl && isDead(gl)) markDeath(gl, playbackFrame);
        releaseAll(gl);
        playbackInputLock = false;
        ModSettings::get().autoPlayMacro = false;
        if (hud) hud->updateMacroStatus(cursor, ModSettings::get().macro.actions.size(), false);
        Notification::create(reason, NotificationIcon::Warning)->show();
    }

    bool matchesRecordedLevel(PlayLayer* pl) const {
        const auto& macro = ModSettings::get().macro;
        if (!pl || !pl->m_level || !macro.hasLevelMetadata) return true;

        int currentId = pl->m_level->m_levelID.value();
        if (macro.levelId > 0 && currentId > 0) {
            if (static_cast<uint32_t>(currentId) != macro.levelId) return false;
        } else if (!macro.levelName.empty() && !pl->m_level->m_levelName.empty()) {
            if (macro.levelName != pl->m_level->m_levelName) return false;
        }
        return true;
    }

    bool matchesRecordedMode(PlayLayer* pl) const {
        const auto& macro = ModSettings::get().macro;
        if (!pl || !macro.hasModeMetadata) return true;
        return static_cast<bool>(pl->m_isPlatformer) == macro.platformer;
    }

    bool startsAtLevelZero(PlayLayer* pl) const {
        // Makra przeznaczone do przejscia poziomu musza zaczynac sie w normalnym
        // trybie od 0%, a nie z checkpointu / Start Position.
        return pl && !pl->m_isPracticeMode && pl->m_startPosObject == nullptr;
    }

    bool matchesRecordedGameVersion() const {
#if defined(GEODE_COMP_GD_VERSION)
        const auto version = ModSettings::get().macro.gameVersion;
        return version <= 0 || version == GEODE_COMP_GD_VERSION;
#else
        return true;
#endif
    }

    // Event frame=N trafia tylko przed krokiem N. Nie ma fallbacku do <= frame.
    bool applyMacroInputs(GJBaseGameLayer* gl, uint64_t frame) {
        auto& S = ModSettings::get();
        auto& A = S.macro.actions;

        if (cursor < A.size() && A[cursor].frame < frame) {
            failPlayback(gl, fmt::format(
                "Pominieto klatke {} makra (aktualna klatka: {}). Replay zostal zatrzymany. Sprawdz TPS i zgodnosc wersji gry.",
                A[cursor].frame, frame));
            return false;
        }

        while (cursor < A.size() && A[cursor].frame == frame) {
            const auto& a = A[cursor];
            bool previousInjectionState = injectingMacroInput;
            injectingMacroInput = true;
            gl->handleButton(a.down, a.button, !a.player2);
            injectingMacroInput = previousInjectionState;
            held[a.player2 ? 1 : 0][a.button] = a.down;
            onActionPlayed(gl, cursor);
            ++cursor;
        }
        if (hud) hud->updateMacroStatus(cursor, A.size(), true);
        return true;
    }

    void onActionPlayed(GJBaseGameLayer* gl, size_t idx) {
        auto& S = ModSettings::get();
        if (!S.hasAnalysis() || idx >= S.windows.size()) return;
        double w = S.windows[idx];
        if (!ModSettings::isValidWindow(w)) return;

        if (hud) hud->registerAction(w);
        playClickSound(w, S.cbfEnabled);
        auto actionPlayer = S.macro.actions[idx].player2 ? gl->m_player2 : gl->m_player1;
        if (S.showWorldRings && worldOverlay && actionPlayer) {
            spawnActionCircle(worldOverlay, actionPlayer->getPosition(), w, S.cbfEnabled);
        }
    }
};

// ============================================================================
// 7. ANALIZATOR OKIEN KLATEK
//
//  Dla kazdej akcji k: przesuwamy ja o -1,-2,... i +1,+2,... tickow (reszta
//  makra bez zmian) i sprawdzamy, czy gracz przezyje do "endF". Okno =
//  (liczba dobrych przesuniec w obie strony + 1) tickow, przeliczone na 60 Hz.
//  Kazda proba odtwarza makro od poczatku i bada lokalny fragment po evencie.
//  Praca idzie w kawalkach (budzet ms na klatke), wiec UI sie nie zawiesza.
// ============================================================================

class Analyzer {
public:
    enum class Phase { Base, Early, Late };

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
        trialRunning = false;
        t0 = std::chrono::steady_clock::now();

        // Pierwszy press P1 na frame 0 uruchamia poziom, wiec nie ma sensownego
        // ujemnego/dodatniego przesuniecia w tej samej osi klatek. Pomijamy go.
        if (!finished && m.actions.front().frame == 0 && m.actions.front().button == 1 &&
            m.actions.front().down && !m.actions.front().player2) {
            windows[0] = -1.0;
            ++k;
            if (k >= total) finished = true;
        }
        if (!finished) setupAction(m);
    }

    void pump(PlayLayer* pl, const Macro& m, double budgetMs) {
        auto start = std::chrono::steady_clock::now();
        while (!finished && !failed) {
            if (!trialRunning) {
                startNextTrial(pl, m);
                // startNextTrial can close a window without starting a new
                // replay (for example when the next same-button event bounds it).
                if (!trialRunning) continue;
            }
            if (finished || failed) break;

            double used = msSince(start);
            if (!runTrial(pl, m, std::max(0.5, budgetMs - used))) return;
            onResult(trialOk, m);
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
    Phase phase = Phase::Base;
    int early = 0, late = 0;
    uint64_t lowF = 0;
    uint64_t highF = std::numeric_limits<uint64_t>::max();
    uint64_t endF = 0;
    int capTotal = 1;

    bool trialRunning = false;
    bool trialOk = false;
    std::vector<MacroAction> tIn;
    size_t tCur = 0;
    uint64_t trialFrame = 0;

    static double msSince(std::chrono::steady_clock::time_point s) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s).count();
    }

    static uint64_t safeAdd(uint64_t a, uint64_t b) {
        const auto max = std::numeric_limits<uint64_t>::max();
        return a > max - b ? max : a + b;
    }

    void setupAction(const Macro& m) {
        if (k >= m.actions.size()) { finished = true; return; }
        const auto& A = m.actions;
        const auto& a = A[k];

        lowF = 0;
        highF = std::numeric_limits<uint64_t>::max();
        for (size_t i = k; i > 0; --i) {
            if (A[i - 1].player2 == a.player2 && A[i - 1].button == a.button) {
                lowF = safeAdd(A[i - 1].frame, 1);
                break;
            }
        }
        for (size_t i = k + 1; i < A.size(); ++i) {
            if (A[i].player2 == a.player2 && A[i].button == a.button) {
                highF = A[i].frame > 0 ? A[i].frame - 1 : 0;
                break;
            }
        }

        capTotal = std::max(1, static_cast<int>(std::floor(12.0 * m.fps / 60.0)));
        uint64_t look = static_cast<uint64_t>(std::ceil(m.fps * 0.6));
        uint64_t nextF = (k + 1 < A.size()) ? A[k + 1].frame : safeAdd(a.frame, static_cast<uint64_t>(std::ceil(m.fps)));
        endF = std::max(safeAdd(std::max(a.frame, nextF), look), safeAdd(a.frame, static_cast<uint64_t>(capTotal + 2)));

        phase = Phase::Base;
        early = late = 0;
    }

    void nextAction(const Macro& m) {
        ++k;
        if (k >= total) finished = true;
        else setupAction(m);
    }

    void finishAction(const Macro& m) {
        int ticks = early + late + 1;
        windows[k] = (ticks > capTotal) ? 13.0 : static_cast<double>(ticks) * 60.0 / m.fps;
        nextAction(m);
    }

    void startTrial(PlayLayer* pl, const Macro& m, int shift) {
        tIn = m.actions;
        const uint64_t originalFrame = tIn[k].frame;
        if (shift < 0) {
            const uint64_t amount = static_cast<uint64_t>(-shift);
            tIn[k].frame = originalFrame > amount ? originalFrame - amount : 0;
        } else {
            tIn[k].frame = safeAdd(originalFrame, static_cast<uint64_t>(shift));
        }
        std::stable_sort(tIn.begin(), tIn.end(),
            [](const MacroAction& a, const MacroAction& b) { return a.frame < b.frame; });

        tCur = 0;
        trialFrame = 0;
        trialRunning = true;
        trialOk = false;

        auto& d = Driver::get();
        d.raw = true;
        d.releaseAll(pl);
        pl->resetLevel();
        d.raw = false;
    }

    void startNextTrial(PlayLayer* pl, const Macro& m) {
        const auto& a = m.actions[k];
        while (true) {
            switch (phase) {
                case Phase::Base:
                    startTrial(pl, m, 0);
                    return;
                case Phase::Early: {
                    const uint64_t shift = static_cast<uint64_t>(early + 1);
                    if (a.frame < shift || a.frame - shift < lowF || early + late + 1 > capTotal) {
                        phase = Phase::Late;
                        continue;
                    }
                    startTrial(pl, m, -static_cast<int>(shift));
                    return;
                }
                case Phase::Late: {
                    const uint64_t shift = static_cast<uint64_t>(late + 1);
                    if (safeAdd(a.frame, shift) > highF || early + late + 1 > capTotal) {
                        finishAction(m);
                        return;
                    }
                    startTrial(pl, m, static_cast<int>(shift));
                    return;
                }
            }
        }
    }

    void onResult(bool ok, const Macro& m) {
        switch (phase) {
            case Phase::Base:
                if (ok) {
                    phase = Phase::Early;
                } else {
                    failed = true;
                    failMsg = fmt::format(
                        "Makro bazowe nie przetrwalo testu w okolicy eventu {} (frame {}). Sprawdz poziom, TPS, tryb gry i wersje GD.",
                        k + 1, m.actions[k].frame);
                    return;
                }
                break;
            case Phase::Early:
                if (ok) {
                    ++early;
                    if (early + late + 1 > capTotal) finishAction(m);
                } else {
                    phase = Phase::Late;
                }
                break;
            case Phase::Late:
                if (ok) {
                    ++late;
                    if (early + late + 1 > capTotal) finishAction(m);
                } else {
                    finishAction(m);
                }
                break;
        }
        trialRunning = false;
    }

    // Lokalny test okna: eventy sa podawane przed krokiem o tym samym numerze,
    // dokladnie tak samo jak w glownym odtwarzaczu.
    bool runTrial(PlayLayer* pl, const Macro& m, double budgetMs) {
        auto& d = Driver::get();
        auto start = std::chrono::steady_clock::now();
        d.raw = true;

        bool done = false;
        int iter = 0;
        while (!done) {
            if (tCur < tIn.size() && tIn[tCur].frame < trialFrame) {
                trialOk = false;
                done = true;
            } else {
                while (tCur < tIn.size() && tIn[tCur].frame == trialFrame) {
                    const auto& a = tIn[tCur];
                    d.injectingMacroInput = true;
                    pl->handleButton(a.down, a.button, !a.player2);
                    d.injectingMacroInput = false;
                    d.held[a.player2 ? 1 : 0][a.button] = a.down;
                    ++tCur;
                }

                int64_t advanced = Driver::stepOnce(pl, m.fps);
                if (advanced <= 0) {
                    trialOk = false;
                    done = true;
                } else {
                    ++trialFrame;
                    if (!pl->m_started) {
                        trialOk = false;
                        done = true;
                    } else if (Driver::isDead(pl)) {
                        trialOk = false;
                        d.markDeath(pl, trialFrame);
                        done = true;
                    } else if (pl->m_hasCompletedLevel) {
                        trialOk = true;
                        done = true;
                    } else if (trialFrame >= endF) {
                        trialOk = true;
                        done = true;
                    }
                }
            }

            if (!done && ((++iter & 31) == 0) && msSince(start) >= budgetMs) break;
        }

        if (done) d.releaseAll(pl);
        d.raw = false;
        d.injectingMacroInput = false;
        return done;
    }
};

// ============================================================================
// 8. HOOKI GRY
// ============================================================================

class $modify(FWCBaseGameLayer, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool player1) {
        auto& d = Driver::get();
        auto pl = PlayLayer::get();
        bool isCurrentPlayLayer = pl && static_cast<GJBaseGameLayer*>(pl) == this;
        if (isCurrentPlayLayer && d.playbackInputLock && !d.injectingMacroInput) {
            return; // reczne kliki nie moga rozjechac osi czasu GDR
        }
        GJBaseGameLayer::handleButton(down, button, player1);
    }

    void update(float dt) {
        auto& d = Driver::get();
        auto pl = PlayLayer::get();

        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this || d.raw) {
            GJBaseGameLayer::update(dt);
            return;
        }

        auto& S = ModSettings::get();
        if (S.isAnalysisScreenOpen) return; // analizator sam krok po kroku aktualizuje PlayLayer

        if (!S.autoPlayMacro || S.macro.empty() || d.playbackFailed) {
            d.playbackInputLock = false;
            if (d.hud) d.hud->updateMacroStatus(0, S.macro.actions.size(), false);
            GJBaseGameLayer::update(dt);
            return;
        }

        if (pl->m_hasCompletedLevel) {
            d.playbackInputLock = false;
            GJBaseGameLayer::update(dt);
            return;
        }
        if (Driver::isDead(this)) {
            d.failPlayback(this, "Makro zakonczylo sie smiercia gracza. Sprawdz TPS, wersje gry i ustawienia fizyki.");
            GJBaseGameLayer::update(dt);
            return;
        }
        if (!std::isfinite(dt) || dt < 0.f) {
            d.failPlayback(this, "Silnik przekazal nieprawidlowy czas update; replay zostal zatrzymany.");
            return;
        }

        d.playbackInputLock = true;
        if (d.needBase) {
            d.playbackFrame = 0;
            d.needBase = false;
            if (!d.startsAtLevelZero(pl)) {
                d.failPlayback(this, "Replay wymaga normalnego trybu od 0%: wylacz Practice Mode i usun Start Position.");
                return;
            }
            if (!d.matchesRecordedLevel(pl)) {
                d.failPlayback(this, "To makro jest zapisane dla innego poziomu. Otworz dokladnie ten sam level, najlepiej z tej samej wersji.");
                return;
            }
            if (!d.matchesRecordedMode(pl)) {
                d.failPlayback(this, "Tryb gry nie zgadza sie z trybem zapisanym w makrze (platformer/normal). Replay zatrzymany.");
                return;
            }
            if (!d.matchesRecordedGameVersion()) {
                d.failPlayback(this, "Makro zostalo nagrane na innej wersji Geometry Dash. Replay zostal zablokowany, bo fizyka moze sie roznic.");
                return;
            }
        }

        const double stepDt = 1.0 / S.macro.fps;
        d.acc += static_cast<double>(dt);

        int steps = 0;
        while (d.acc + 1e-9 >= stepDt && steps < 512) {
            if (!d.applyMacroInputs(this, d.playbackFrame)) break;

            d.raw = true;
            int64_t advanced = Driver::stepOnce(this, S.macro.fps);
            d.raw = false;
            d.acc -= stepDt;
            if (d.acc < 0.0 && d.acc > -1e-7) d.acc = 0.0;

            if (advanced <= 0) {
                d.failPlayback(this, "Gra nie wykonala kroku fizyki dla klatki makra. Ustaw Physics/TPS zgodnie z TPS nagrania.");
                break;
            }

            ++d.playbackFrame;
            ++steps;

            if (!this->m_started) {
                d.failPlayback(this, "Po pierwszym kroku poziom nadal nie wystartowal. Makro nie zawiera eventu startowego zgodnego z tym poziomem.");
                break;
            }
            if (Driver::isDead(this)) {
                d.failPlayback(this, "Makro doprowadzilo do smierci gracza. Replay zatrzymany, aby nie kontynuowac desynchronizacji.");
                break;
            }
            if (pl->m_hasCompletedLevel) {
                d.releaseAll(this);
                d.playbackInputLock = false;
                d.acc = 0.0;
                break;
            }
        }
    }
};

class $modify(FWCPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) return false;

        auto& S = ModSettings::get();
        S.loadFromSaved();
        S.isAnalysisScreenOpen = false;

        auto& d = Driver::get();
        d.raw = false;

        auto hud = CounterHUD::create();
        hud->setID("frame-window-hud");
        this->addChild(hud);
        d.hud = hud;

        auto overlay = CCNode::create();
        overlay->setID("frame-window-world-overlay");
        overlay->setZOrder(999);
        if (m_objectLayer) m_objectLayer->addChild(overlay);
        d.worldOverlay = overlay;

        if (S.macro.empty() && !S.macroPath.empty()) {
            std::string err;
            Macro m;
            if (loadMacroFile(S.macroPath, S.macroFPS, m, err)) {
                S.macro = std::move(m);
                S.macroFPS = S.macro.fps;
            }
        }
        if (S.macro.hasReplaySeed) this->m_replayRandSeed = S.macro.replaySeed;
        LevelCache::restore(this);

        hud->rebuildLayout(S.cbfEnabled);
        d.onLevelReset(this);
        return true;
    }

    void resetLevel() {
        auto& d = Driver::get();
        const auto& macro = ModSettings::get().macro;
        if (macro.hasReplaySeed) this->m_replayRandSeed = macro.replaySeed;
        if (!d.raw) d.releaseAll(this);
        PlayLayer::resetLevel();
        if (!d.raw) d.onLevelReset(this);
    }

    void onQuit() {
        auto& d = Driver::get();
        d.releaseAll(this);
        d.playbackInputLock = false;
        d.injectingMacroInput = false;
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
        Driver::get().playbackInputLock = true; // analiza musi byc odizolowana od recznych klikniec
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

        m_titleLabel = CCLabelBMFont::create("Analiza klikow i puszczen...", "goldFont.fnt");
        m_titleLabel->setScale(0.78f);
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

    void update(float) override {
        PlatformToolbox::showCursor();
        if (m_aborted || m_isFinished || m_isConfirmOpen) return;

        auto pl = PlayLayer::get();
        if (!pl) {
            m_aborted = true;
            ModSettings::get().isAnalysisScreenOpen = false;
            Driver::get().playbackInputLock = false;
            this->removeFromParent();
            return;
        }

        auto& S = ModSettings::get();
        auto& az = Analyzer::get();

        if (m_initStage == 0) { m_initStage = 1; return; }

        if (m_initStage == 1) {
            auto& d = Driver::get();
            if (!d.startsAtLevelZero(pl)) {
                finishUI(false, "Analiza wymaga normalnego trybu od 0%: wylacz Practice Mode i usun Start Position.");
                return;
            }
            if (!d.matchesRecordedLevel(pl)) {
                finishUI(false, "Makro pochodzi z innego poziomu. Wczytaj dokladnie level zapisany w pliku.");
                return;
            }
            if (!d.matchesRecordedMode(pl)) {
                finishUI(false, "Tryb poziomu nie zgadza sie z trybem zapisanym w makrze.");
                return;
            }
            if (!d.matchesRecordedGameVersion()) {
                finishUI(false, "Makro nagrano na innej wersji Geometry Dash. Analiza timingow nie bylaby wiarygodna.");
                return;
            }
            unpausePlayLayerIfNeeded();
            az.begin(S.macro);
            if (az.total == 0) { finishUI(false, "Makro nie zawiera akcji."); return; }
            if (az.finished) {
                finishUI(false, "Brak klatek do analizy (makro zawiera tylko event startowy).");
                return;
            }
            m_initStage = 2;
            return;
        }

        az.pump(pl, S.macro, 10.0);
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
            finishUI(valid > 0, fmt::format("Gotowe! Zmierzono {} lokalnych okien (kliki + puszczenia).", valid));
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
        auto& S = ModSettings::get();
        S.isAnalysisScreenOpen = false;
        Driver::get().raw = false;

        auto pl = PlayLayer::get();
        if (replay) { S.autoPlayMacro = true; S.save(); }
        if (!pl) Driver::get().playbackInputLock = false;
        if (pl) unpausePlayLayerIfNeeded();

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
    TextInput* m_tpsInput = nullptr;
    CCLabelBMFont* m_macroLabel = nullptr;
    CCLabelBMFont* m_cacheInfoLabel = nullptr;
    CCLabelBMFont* m_keybindLabel = nullptr;
    CCLabelBMFont* m_statusLabel = nullptr;
    CCMenuItemToggler* m_cbfToggle = nullptr;
    CCMenuItemToggler* m_autoPlayToggle = nullptr;
    CCMenuItemToggler* m_ringsToggle = nullptr;
    CCMenuItemToggler* m_soundToggle = nullptr;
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
        if (!Popup::init(435.f, 315.f)) return false;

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

        auto tpsTitle = CCLabelBMFont::create("TPS:", "bigFont.fnt");
        tpsTitle->setScale(0.40f);
        tpsTitle->setAnchorPoint({0.f, 0.5f});
        tpsTitle->setPosition({22.f, winSize.height - 82.f});
        m_mainLayer->addChild(tpsTitle);

        m_tpsInput = TextInput::create(56.f, "240");
        m_tpsInput->setCommonFilter(CommonFilter::Float);
        m_tpsInput->setString(fmt::format("{}", static_cast<int>(std::round(S.macroFPS))));
        m_tpsInput->setPosition({95.f, winSize.height - 82.f});
        m_mainLayer->addChild(m_tpsInput);

        int presets[] = {60, 144, 240, 360, 720};
        for (int i = 0; i < 5; ++i) {
            auto pSpr = ButtonSprite::create(std::to_string(presets[i]).c_str(), "bigFont.fnt", "GJ_button_04.png", 0.42f);
            auto pBtn = CCMenuItemSpriteExtra::create(pSpr, this, menu_selector(ModPopup::onPresetTPS));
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
        addToggle(m_cbfToggle, menu_selector(ModPopup::onToggleCBF), S.cbfEnabled, 116.f, "Tryb CBF (okna ulamkowe, 2 miejsca po przecinku)");
        addToggle(m_autoPlayToggle, menu_selector(ModPopup::onToggleAutoPlay), S.autoPlayMacro, 143.f, "Odtwarzaj makro automatycznie w grze");
        addToggle(m_ringsToggle, menu_selector(ModPopup::onToggleRings), S.showWorldRings, 170.f, "Pokazuj koleczka przy klikach i puszczeniach");
        addToggle(m_soundToggle, menu_selector(ModPopup::onToggleSounds), S.playClickSounds, 197.f, "Dzwieki przy kolkach framow");

        auto tpsHint = CCLabelBMFont::create("TPS zgodne z nagraniem; bez Practice/StartPos; start 0%.", "chatFont.fnt");
        tpsHint->setScale(0.50f);
        tpsHint->setColor({255, 225, 110});
        tpsHint->setPosition({cx, winSize.height - 222.f});
        m_mainLayer->addChild(tpsHint);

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
                m_cacheInfoLabel->setString(fmt::format("Zapisana analiza dla tego poziomu: {} timingow", savedValid).c_str());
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

    // Przeladowuje makro z dysku (przy zmianie pliku / TPS) i probuje odtworzyc cache
    bool reloadMacro(double fpsHint, std::string* errOut = nullptr) {
        auto& S = ModSettings::get();
        std::string err;
        Macro m;
        if (!loadMacroFile(S.macroPath, fpsHint, m, err)) {
            if (errOut) *errOut = err;
            return false;
        }
        S.macro = std::move(m);
        S.macroFPS = S.macro.fps;
        S.windows.clear();
        LevelCache::restore(PlayLayer::get());
        m_tpsInput->setString(fmt::format("{}", static_cast<int>(std::round(S.macro.fps))));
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

    void onPresetTPS(CCObject* sender) {
        int fps = sender->getTag();
        m_tpsInput->setString(std::to_string(fps));
        auto& S = ModSettings::get();
        S.macroFPS = fps;
        S.save();
        if (!S.macroPath.empty()) {
            // GDR/JSON z wlasnym TPS w pliku nadpisze preset - to celowe
            std::string err;
            if (reloadMacro(fps, &err)) showStatusOk();
            else { m_statusLabel->setString(err.c_str()); m_statusLabel->setColor({255, 100, 100}); }
        }
    }

    void onPickMacro(CCObject*) {
        file::FilePickOptions options;
        options.filters.push_back({"Makra GD / Mega Hack (obslugiwane)", {"*.mhr.json", "*.gdr2", "*.gdr", "*.json", "*.txt"}});

        Ref<ModPopup> self = this;
        async::spawn(
            file::pick(file::PickMode::OpenFile, options),
            [self](auto res) {
                if (!res.isOk()) return;
                auto picked = std::move(res).unwrap();
                if (!picked.has_value()) return;

                auto& S = ModSettings::get();
                const std::string previousMacroPath = S.macroPath;
                S.macroPath = std::string(picked->string());

                double fps = numFromString<double>(self->m_tpsInput->getString()).unwrapOr(240.0);
                if (fps <= 0.0) fps = 240.0;

                std::string err;
                if (self->reloadMacro(fps, &err)) {
                    S.autoPlayMacro = true;
                    self->m_autoPlayToggle->toggle(true);
                    if (auto pl = PlayLayer::get()) pl->resetLevel();
                    self->showStatusOk();
                    Notification::create("Wczytano makro", NotificationIcon::Success)->show();
                } else {
                    S.macroPath = previousMacroPath; // nie podmieniaj poprawnego makra nieudanym plikiem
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
    }

    void onToggleAutoPlay(CCObject*) {
        auto& S = ModSettings::get();
        auto& d = Driver::get();
        S.autoPlayMacro = !m_autoPlayToggle->isToggled();
        if (!S.autoPlayMacro) {
            d.releaseAll(PlayLayer::get());
            d.playbackInputLock = false;
        } else if (auto pl = PlayLayer::get(); pl && !S.macro.empty()) {
            pl->resetLevel(); // start zawsze od frame 0, nie od srodka timeline'u
        }
        S.save();
        d.refreshHud();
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
        double fps = numFromString<double>(m_tpsInput->getString()).unwrapOr(240.0);
        if (fps <= 0.0) fps = 240.0;
        S.macroFPS = fps;
        S.save();

        if (!PlayLayer::get()) {
            Notification::create("Wejdz najpierw na poziom!", NotificationIcon::Warning)->show();
            return false;
        }
        if (S.macroPath.empty()) {
            Notification::create("Najpierw wybierz plik makra!", NotificationIcon::Error)->show();
            return false;
        }
        // Przeladowuj tylko, jesli trzeba (zeby nie tracic analizy bez powodu)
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
