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
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace geode::prelude;

// ============================================================================
// 1. STRUKTURY DANYCH I USTAWIENIA MODA
// ============================================================================

struct MacroAction {
    int frame = 0;
    double time = 0.0;
    bool down = true;
    bool player2 = false;
};

struct AnalyzedAction {
    int actionIndex = 0;
    int frame = 0;
    double time = 0.0;
    double window60Hz = 0.0;
    CCPoint worldPos = {0.f, 0.f};
    bool isRelease = false;
    bool valid = false;
    bool triggered = false;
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
    std::string macroPath = "";
    std::string detectedFormat = "";
    enumKeyCodes toggleKey = KEY_Insert;

    std::vector<MacroAction> loadedActions;
    std::vector<AnalyzedAction> analyzedActions;
    bool hasAnalysis = false;
    bool isAnalysisScreenOpen = false;

    static ModSettings& get() {
        static ModSettings instance;
        return instance;
    }

    void loadFromSaved() {
        auto mod = Mod::get();
        cbfEnabled = mod->getSavedValue<bool>("cbf-enabled", true);
        macroFPS = mod->getSavedValue<double>("macro-fps", 240.0);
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
        mod->setSavedValue("macro-fps", macroFPS);
        mod->setSavedValue("auto-play", autoPlayMacro);
        mod->setSavedValue("show-rings", showWorldRings);
        mod->setSavedValue("play-sounds", playClickSounds);
        mod->setSavedValue("macro-path", macroPath);
        mod->setSavedValue("toggle-key", static_cast<int>(toggleKey));
    }

    static std::vector<TierDefinition> getCBFTiers() {
        return {
            {"≤12", 10.0001, 12.00, {185, 130, 255}},
            {"<10",  8.0001, 10.00, {135, 145, 255}},
            {"6-8",  6.0001,  8.00, {115, 180, 255}},
            {"5-6",  5.0001,  6.00, {110, 240, 255}},
            {"4-5",  4.0001,  5.00, {115, 245, 130}},
            {"3-4",  3.0001,  4.00, {255, 245, 105}},
            {"2-3",  2.0001,  3.00, {255, 175,  65}},
            {"1-2",  1.0001,  2.00, {255, 100,  75}},
            {"0-1",  0.0000,  1.00, {255,  95, 125}}
        };
    }

    static std::vector<TierDefinition> getNonCBFTiers() {
        return {
            {"≤12", 9.0, 12.0, {135, 145, 255}},
            {"7-8", 7.0,  8.0, {115, 180, 255}},
            {"5-6", 5.0,  6.0, {115, 245, 130}},
            {"4",   4.0,  4.0, {255, 255, 255}},
            {"3",   3.0,  3.0, {255, 245, 105}},
            {"2",   2.0,  2.0, {255, 175,  65}},
            {"1",   1.0,  1.0, {255,  95,  85}}
        };
    }

    static int matchTierIndex(double window60Hz, bool cbf) {
        auto tiers = cbf ? getCBFTiers() : getNonCBFTiers();
        double val = cbf ? window60Hz : std::round(window60Hz);
        if (val > 12.0 || val <= 0.0) return -1;

        for (int i = 0; i < static_cast<int>(tiers.size()); ++i) {
            if (val >= tiers[i].minInclusive && val <= tiers[i].maxInclusive) {
                return i;
            }
        }
        return -1;
    }

    static ccColor3B getColorForWindow(double window60Hz, bool cbf) {
        auto tiers = cbf ? getCBFTiers() : getNonCBFTiers();
        int idx = matchTierIndex(window60Hz, cbf);
        if (idx >= 0 && idx < static_cast<int>(tiers.size())) {
            return tiers[idx].color;
        }
        return {200, 200, 200};
    }
};

// ============================================================================
// 2. ZAPISYWANIE I ODCZYT ANALIZY DLA KONKRETNEGO POZIOMU (CACHE v2)
// ============================================================================

class LevelCacheManager {
public:
    static std::string getLevelKey(PlayLayer* pl) {
        if (!pl || !pl->m_level) return "unknown";
        int id = pl->m_level->m_levelID.value();
        if (id > 0) {
            return fmt::format("id_{}", id);
        }
        return fmt::format("local_{}", pl->m_level->m_levelName);
    }

    static std::string getCacheFilePath() {
        return std::string((Mod::get()->getSaveDir() / "fwc_level_cache_v2.json").string());
    }

    static matjson::Value loadRoot() {
        auto path = getCacheFilePath();
        std::ifstream f(path);
        if (!f.is_open()) return matjson::makeObject({});
        std::stringstream ss;
        ss << f.rdbuf();
        auto parsed = matjson::parse(ss.str());
        if (!parsed.isOk()) return matjson::makeObject({});
        auto val = std::move(parsed).unwrap();
        if (!val.isObject()) return matjson::makeObject({});
        return val;
    }

    static void saveCompletedLevelAnalysis(PlayLayer* pl) {
        auto& settings = ModSettings::get();
        if (!pl || !settings.hasAnalysis || settings.analyzedActions.empty() || settings.loadedActions.empty()) {
            return;
        }

        std::string key = getLevelKey(pl);
        matjson::Value root = loadRoot();

        std::vector<matjson::Value> actionsArr;
        actionsArr.reserve(settings.loadedActions.size());
        for (const auto& a : settings.loadedActions) {
            actionsArr.push_back(matjson::makeObject({
                {"frame", a.frame},
                {"time", a.time},
                {"down", a.down},
                {"player2", a.player2}
            }));
        }

        std::vector<matjson::Value> analyzedArr;
        analyzedArr.reserve(settings.analyzedActions.size());
        for (const auto& c : settings.analyzedActions) {
            analyzedArr.push_back(matjson::makeObject({
                {"actionIndex", c.actionIndex},
                {"frame", c.frame},
                {"time", c.time},
                {"window60Hz", c.window60Hz},
                {"x", static_cast<double>(c.worldPos.x)},
                {"y", static_cast<double>(c.worldPos.y)},
                {"isRelease", c.isRelease},
                {"valid", c.valid}
            }));
        }

        root[key] = matjson::makeObject({
            {"macroPath", settings.macroPath},
            {"macroFPS", settings.macroFPS},
            {"cbfEnabled", settings.cbfEnabled},
            {"actions", matjson::Value(actionsArr)},
            {"analyzed", matjson::Value(analyzedArr)}
        });

        std::ofstream out(getCacheFilePath());
        if (out.is_open()) {
            out << root.dump(2);
        }
    }

    static bool hasSavedForLevel(PlayLayer* pl, size_t* outValidCount = nullptr) {
        if (!pl) return false;
        std::string key = getLevelKey(pl);
        matjson::Value root = loadRoot();
        if (!root.contains(key) || !root[key].isObject()) return false;
        auto& entry = root[key];
        if (!entry.contains("analyzed") || !entry["analyzed"].isArray()) return false;
        auto arr = entry["analyzed"].asArray();
        if (!arr.isOk()) return false;
        auto vec = std::move(arr).unwrap();
        if (vec.empty()) return false;

        size_t validCount = 0;
        for (const auto& item : vec) {
            if (item["valid"].asBool().unwrapOr(false)) validCount++;
        }
        if (outValidCount) *outValidCount = validCount;
        return validCount > 0;
    }

    static bool restoreSavedForLevel(PlayLayer* pl) {
        if (!pl) return false;
        std::string key = getLevelKey(pl);
        matjson::Value root = loadRoot();
        if (!root.contains(key) || !root[key].isObject()) return false;

        auto& entry = root[key];
        if (!entry.contains("actions") || !entry["actions"].isArray() ||
            !entry.contains("analyzed") || !entry["analyzed"].isArray()) {
            return false;
        }

        auto actRes = entry["actions"].asArray();
        auto anRes = entry["analyzed"].asArray();
        if (!actRes.isOk() || !anRes.isOk()) return false;

        std::vector<MacroAction> restoredActions;
        for (const auto& item : std::move(actRes).unwrap()) {
            MacroAction a;
            a.frame = item["frame"].asInt().unwrapOr(0);
            a.time = item["time"].asDouble().unwrapOr(0.0);
            a.down = item["down"].asBool().unwrapOr(true);
            a.player2 = item["player2"].asBool().unwrapOr(false);
            restoredActions.push_back(a);
        }

        std::vector<AnalyzedAction> restoredAnalyzed;
        for (const auto& item : std::move(anRes).unwrap()) {
            AnalyzedAction c;
            c.actionIndex = item["actionIndex"].asInt().unwrapOr(0);
            c.frame = item["frame"].asInt().unwrapOr(0);
            c.time = item["time"].asDouble().unwrapOr(0.0);
            c.window60Hz = item["window60Hz"].asDouble().unwrapOr(1.0);
            c.worldPos.x = static_cast<float>(item["x"].asDouble().unwrapOr(0.0));
            c.worldPos.y = static_cast<float>(item["y"].asDouble().unwrapOr(0.0));
            c.isRelease = item["isRelease"].asBool().unwrapOr(false);
            c.valid = item["valid"].asBool().unwrapOr(false);
            c.triggered = false;
            restoredAnalyzed.push_back(c);
        }

        if (restoredActions.empty() || restoredAnalyzed.empty()) return false;

        auto& settings = ModSettings::get();
        settings.macroPath = entry["macroPath"].asString().unwrapOr(settings.macroPath);
        settings.macroFPS = entry["macroFPS"].asDouble().unwrapOr(settings.macroFPS);
        settings.cbfEnabled = entry["cbfEnabled"].asBool().unwrapOr(settings.cbfEnabled);
        settings.detectedFormat = "Zapisana analiza";
        settings.loadedActions = std::move(restoredActions);
        settings.analyzedActions = std::move(restoredAnalyzed);
        settings.hasAnalysis = true;
        return true;
    }
};

// ============================================================================
// 3. DEKODERY MAKR MEGA HACK: GDR2, GDR1 (MSGPACK), MHR, JSON, TXT
// ============================================================================

class BinaryGDR2Reader {
private:
    const std::vector<uint8_t>& m_buf;
    size_t m_pos = 0;

    bool readU8(uint8_t& out) {
        if (m_pos >= m_buf.size()) return false;
        out = m_buf[m_pos++];
        return true;
    }

    bool readVarint(uint64_t& out) {
        out = 0;
        int shift = 0;
        while (true) {
            uint8_t b = 0;
            if (!readU8(b)) return false;
            out |= static_cast<uint64_t>(b & 0x7F) << shift;
            if ((b & 0x80) == 0) break;
            shift += 7;
            if (shift > 63) return false;
        }
        return true;
    }

    bool readString(std::string& out) {
        uint64_t len = 0;
        if (!readVarint(len)) return false;
        if (len > 1000000 || m_pos + len > m_buf.size()) return false;
        out.assign(reinterpret_cast<const char*>(&m_buf[m_pos]), static_cast<size_t>(len));
        m_pos += static_cast<size_t>(len);
        return true;
    }

    bool readF32(float& out) {
        if (m_pos + 4 > m_buf.size()) return false;
        uint32_t raw = static_cast<uint32_t>(m_buf[m_pos]) |
                       (static_cast<uint32_t>(m_buf[m_pos + 1]) << 8) |
                       (static_cast<uint32_t>(m_buf[m_pos + 2]) << 16) |
                       (static_cast<uint32_t>(m_buf[m_pos + 3]) << 24);
        m_pos += 4;
        std::memcpy(&out, &raw, sizeof(float));
        return true;
    }

    bool readF64(double& out) {
        if (m_pos + 8 > m_buf.size()) return false;
        uint64_t raw = 0;
        for (int i = 0; i < 8; ++i) {
            raw |= static_cast<uint64_t>(m_buf[m_pos + i]) << (i * 8);
        }
        m_pos += 8;
        std::memcpy(&out, &raw, sizeof(double));
        return true;
    }

    bool testPackedVarintLayout(
        size_t startPos,
        uint64_t count,
        int bitMode,
        size_t extraBytes,
        bool isPlatformer,
        double fps,
        float headerDuration,
        std::vector<MacroAction>& outActions,
        double& outScore
    ) {
        if (count < 1 || count > 2000000) return false;

        size_t pos = startPos;
        std::vector<MacroAction> candidate;
        candidate.reserve(static_cast<size_t>(count));

        uint64_t currentFrame = 0;
        int downCount = 0;
        int upCount = 0;

        for (uint64_t i = 0; i < count; ++i) {
            uint64_t packed = 0;
            int shift = 0;
            while (true) {
                if (pos >= m_buf.size()) return false;
                uint8_t b = m_buf[pos++];
                packed |= static_cast<uint64_t>(b & 0x7F) << shift;
                if ((b & 0x80) == 0) break;
                shift += 7;
                if (shift > 63) return false;
            }

            if (pos + extraBytes > m_buf.size()) return false;
            pos += extraBytes;

            bool down = false;
            bool isP2 = false;
            uint64_t btn = 1;
            uint64_t delta = 0;

            switch (bitMode) {
                case 0: // Standard GDR2 Classic (non-platformer): bit 0 = down, bit 1 = p2, bits 2+ = delta
                    down = (packed & 1) != 0;
                    isP2 = ((packed >> 1) & 1) != 0;
                    btn = 1;
                    delta = packed >> 2;
                    break;
                case 1: // Standard GDR2 Platformer: bit 0 = down, bit 1 = p2, bits 2..3 = btn, bits 4+ = delta
                    down = (packed & 1) != 0;
                    isP2 = ((packed >> 1) & 1) != 0;
                    btn = (packed >> 2) & 3;
                    delta = packed >> 4;
                    break;
                case 2: // Wariant: bit 0 = down, bits 1..2 = btn, bit 3 = p2, bits 4+ = delta
                    down = (packed & 1) != 0;
                    btn = (packed >> 1) & 3;
                    isP2 = ((packed >> 3) & 1) != 0;
                    delta = packed >> 4;
                    break;
                case 3: // Wariant: bit 0 = down, bits 1+ = delta
                    down = (packed & 1) != 0;
                    isP2 = false;
                    btn = 1;
                    delta = packed >> 1;
                    break;
                default:
                    return false;
            }

            if (delta > 50000000ULL) return false;
            currentFrame += delta;

            if (btn == 0 || btn == 1) {
                if (down) downCount++;
                else upCount++;

                MacroAction act;
                act.frame = static_cast<int>(currentFrame);
                act.time = static_cast<double>(currentFrame) / fps;
                act.down = down;
                act.player2 = isP2;
                candidate.push_back(act);
            }
        }

        if (downCount == 0 || candidate.empty()) return false;
        if (std::abs(downCount - upCount) > 2) return false;

        double lastTime = candidate.back().time;
        if (headerDuration > 0.25f) {
            if (lastTime > static_cast<double>(headerDuration) + 3.0) return false;
            if (lastTime < static_cast<double>(headerDuration) * 0.15) return false;
        }

        double score = 100.0;
        // Kluczowe: w GDR2 strumien inputow konczy sie dokladnie na koncu pliku!
        if (pos == m_buf.size()) {
            score += 1000.0;
        } else {
            return false;
        }

        // Dopasowanie trybu platformer/classic z naglowka
        if (!isPlatformer && bitMode == 0) score += 250.0;
        if (isPlatformer && bitMode == 1) score += 250.0;

        if (headerDuration > 0.25f) {
            score -= std::abs(lastTime - static_cast<double>(headerDuration)) * 10.0;
        }

        outActions = std::move(candidate);
        outScore = score;
        return true;
    }

    bool testByteFlagsLayout(
        size_t startPos,
        uint64_t count,
        int flagMode,
        size_t extraBytes,
        double fps,
        float headerDuration,
        std::vector<MacroAction>& outActions,
        double& outScore
    ) {
        if (count < 1 || count > 2000000) return false;

        size_t pos = startPos;
        std::vector<MacroAction> candidate;
        candidate.reserve(static_cast<size_t>(count));

        uint64_t currentFrame = 0;
        int downCount = 0;
        int upCount = 0;

        for (uint64_t i = 0; i < count; ++i) {
            if (pos >= m_buf.size()) return false;
            uint8_t flags = m_buf[pos++];

            uint64_t delta = 0;
            int shift = 0;
            while (true) {
                if (pos >= m_buf.size()) return false;
                uint8_t b = m_buf[pos++];
                delta |= static_cast<uint64_t>(b & 0x7F) << shift;
                if ((b & 0x80) == 0) break;
                shift += 7;
                if (shift > 63) return false;
            }

            if (pos + extraBytes > m_buf.size()) return false;
            pos += extraBytes;

            if (delta > 50000000ULL) return false;
            currentFrame += delta;

            bool down = false;
            bool isP2 = false;
            uint8_t btn = 1;

            if (flagMode == 0) {
                down = (flags & 1) != 0;
                isP2 = ((flags >> 1) & 1) != 0;
                btn = (flags >> 2) & 3;
            } else {
                down = (flags & 1) != 0;
                btn = (flags >> 1) & 3;
                isP2 = ((flags >> 3) & 1) != 0;
            }

            if (btn == 0 || btn == 1) {
                if (down) downCount++;
                else upCount++;

                MacroAction act;
                act.frame = static_cast<int>(currentFrame);
                act.time = static_cast<double>(currentFrame) / fps;
                act.down = down;
                act.player2 = isP2;
                candidate.push_back(act);
            }
        }

        if (downCount == 0 || candidate.empty()) return false;
        if (std::abs(downCount - upCount) > 2) return false;
        if (pos != m_buf.size()) return false;

        double lastTime = candidate.back().time;
        if (headerDuration > 0.25f) {
            if (lastTime > static_cast<double>(headerDuration) + 3.0) return false;
            if (lastTime < static_cast<double>(headerDuration) * 0.15) return false;
        }

        double score = 950.0;
        if (headerDuration > 0.25f) {
            score -= std::abs(lastTime - static_cast<double>(headerDuration)) * 10.0;
        }

        outActions = std::move(candidate);
        outScore = score;
        return true;
    }

public:
    explicit BinaryGDR2Reader(const std::vector<uint8_t>& buf) : m_buf(buf) {}

    bool parse(double& fpsInOut, std::vector<MacroAction>& outActions, std::string& outError) {
        if (m_buf.size() < 16) {
            outError = "Plik GDR2 jest za krotki.";
            return false;
        }
        if (m_buf[0] != 'G' || m_buf[1] != 'D' || m_buf[2] != 'R') return false;
        m_pos = 3;

        uint64_t version = 0;
        if (!readVarint(version)) { outError = "GDR2: blad wersji."; return false; }

        std::string inputTag;
        if (!readString(inputTag)) { outError = "GDR2: blad tagu wejscia."; return false; }

        std::string author, desc;
        float duration = 0.f;
        uint64_t gameVersion = 0;
        double framerate = 240.0;
        uint64_t seed = 0, coins = 0;
        uint8_t ldm = 0, platformer = 0;
        std::string botName;
        uint64_t botVersion = 0;
        uint64_t levelId = 0;
        std::string levelName;

        if (!readString(author) ||
            !readString(desc) ||
            !readF32(duration) ||
            !readVarint(gameVersion) ||
            !readF64(framerate) ||
            !readVarint(seed) ||
            !readVarint(coins) ||
            !readU8(ldm) ||
            !readU8(platformer) ||
            !readString(botName) ||
            !readVarint(botVersion) ||
            !readVarint(levelId) ||
            !readString(levelName)) {
            outError = "GDR2: blad naglowka metadanych.";
            return false;
        }

        if (framerate > 1.0 && framerate <= 20000.0) {
            fpsInOut = framerate;
        }

        size_t afterMetaPos = m_pos;
        std::vector<size_t> candidateOffsets;

        // Wariant 1: Extensions + Deaths + Inputs
        {
            m_pos = afterMetaPos;
            uint64_t extCount = 0;
            bool ok = readVarint(extCount) && extCount <= 256;
            for (uint64_t i = 0; ok && i < extCount; ++i) {
                std::string extTag;
                uint64_t extLen = 0;
                if (!readString(extTag) || !readVarint(extLen) || m_pos + extLen > m_buf.size()) {
                    ok = false;
                    break;
                }
                m_pos += static_cast<size_t>(extLen);
            }
            uint64_t deathCount = 0;
            if (ok && readVarint(deathCount) && deathCount <= 1000000) {
                for (uint64_t i = 0; ok && i < deathCount; ++i) {
                    uint64_t dDelta = 0;
                    if (!readVarint(dDelta)) ok = false;
                }
                if (ok) candidateOffsets.push_back(m_pos);
            }
        }

        // Wariant 2: Deaths + Inputs
        {
            m_pos = afterMetaPos;
            uint64_t deathCount = 0;
            bool ok = readVarint(deathCount) && deathCount <= 1000000;
            for (uint64_t i = 0; ok && i < deathCount; ++i) {
                uint64_t dDelta = 0;
                if (!readVarint(dDelta)) ok = false;
            }
            if (ok) candidateOffsets.push_back(m_pos);
        }

        // Wariant 3: Bezposrednio Inputs
        candidateOffsets.push_back(afterMetaPos);

        const size_t extraBytesCandidates[] = {
            0, 17, 16, 18, 20, 21, 24, 25, 28, 32, 33, 36, 40, 41, 48
        };

        bool foundBest = false;
        double bestScore = -1e9;
        std::vector<MacroAction> bestActions;

        for (size_t off : candidateOffsets) {
            m_pos = off;
            uint64_t inputCount = 0;
            if (!readVarint(inputCount)) continue;
            size_t streamStart = m_pos;

            for (size_t extra : extraBytesCandidates) {
                for (int bitMode = 0; bitMode <= 3; ++bitMode) {
                    std::vector<MacroAction> actions;
                    double score = 0.0;
                    if (testPackedVarintLayout(streamStart, inputCount, bitMode, extra, platformer != 0, fpsInOut, duration, actions, score)) {
                        if (score > bestScore) {
                            bestScore = score;
                            bestActions = std::move(actions);
                            foundBest = true;
                        }
                    }
                }
                for (int flagMode = 0; flagMode <= 1; ++flagMode) {
                    std::vector<MacroAction> actions;
                    double score = 0.0;
                    if (testByteFlagsLayout(streamStart, inputCount, flagMode, extra, fpsInOut, duration, actions, score)) {
                        if (score > bestScore) {
                            bestScore = score;
                            bestActions = std::move(actions);
                            foundBest = true;
                        }
                    }
                }
            }
        }

        if (foundBest && !bestActions.empty()) {
            outActions = std::move(bestActions);
            return true;
        }

        outError = fmt::format("GDR2 (v{}): nie udalo sie odczytac klikniec.", version);
        return false;
    }
};

class MsgPackGDR1Reader {
private:
    const std::vector<uint8_t>& m_buf;
    size_t m_pos = 0;

    bool readU8(uint8_t& out) {
        if (m_pos >= m_buf.size()) return false;
        out = m_buf[m_pos++];
        return true;
    }

    bool readU16(uint16_t& out) {
        if (m_pos + 2 > m_buf.size()) return false;
        out = (static_cast<uint16_t>(m_buf[m_pos]) << 8) | m_buf[m_pos + 1];
        m_pos += 2;
        return true;
    }

    bool readU32(uint32_t& out) {
        if (m_pos + 4 > m_buf.size()) return false;
        out = (static_cast<uint32_t>(m_buf[m_pos]) << 24) |
              (static_cast<uint32_t>(m_buf[m_pos + 1]) << 16) |
              (static_cast<uint32_t>(m_buf[m_pos + 2]) << 8) |
              static_cast<uint32_t>(m_buf[m_pos + 3]);
        m_pos += 4;
        return true;
    }

    bool readU64(uint64_t& out) {
        if (m_pos + 8 > m_buf.size()) return false;
        out = 0;
        for (int i = 0; i < 8; ++i) out = (out << 8) | m_buf[m_pos + i];
        m_pos += 8;
        return true;
    }

public:
    explicit MsgPackGDR1Reader(const std::vector<uint8_t>& buf) : m_buf(buf) {}

    bool readString(std::string& out) {
        uint8_t b = 0;
        if (!readU8(b)) return false;
        size_t len = 0;
        if ((b & 0xe0) == 0xa0) len = b & 0x1f;
        else if (b == 0xd9) { uint8_t l; if (!readU8(l)) return false; len = l; }
        else if (b == 0xda) { uint16_t l; if (!readU16(l)) return false; len = l; }
        else if (b == 0xdb) { uint32_t l; if (!readU32(l)) return false; len = l; }
        else return false;

        if (m_pos + len > m_buf.size()) return false;
        out.assign(reinterpret_cast<const char*>(&m_buf[m_pos]), len);
        m_pos += len;
        return true;
    }

    bool readInt(int64_t& out) {
        uint8_t b = 0;
        if (!readU8(b)) return false;
        if (b <= 0x7f) { out = b; return true; }
        if (b >= 0xe0) { out = static_cast<int8_t>(b); return true; }
        if (b == 0xcc) { uint8_t v; if (!readU8(v)) return false; out = v; return true; }
        if (b == 0xcd) { uint16_t v; if (!readU16(v)) return false; out = v; return true; }
        if (b == 0xce) { uint32_t v; if (!readU32(v)) return false; out = v; return true; }
        if (b == 0xcf) { uint64_t v; if (!readU64(v)) return false; out = static_cast<int64_t>(v); return true; }
        if (b == 0xd0) { uint8_t v; if (!readU8(v)) return false; out = static_cast<int8_t>(v); return true; }
        if (b == 0xd1) { uint16_t v; if (!readU16(v)) return false; out = static_cast<int16_t>(v); return true; }
        if (b == 0xd2) { uint32_t v; if (!readU32(v)) return false; out = static_cast<int32_t>(v); return true; }
        if (b == 0xd3) { uint64_t v; if (!readU64(v)) return false; out = static_cast<int64_t>(v); return true; }
        return false;
    }

    bool readNumber(double& out) {
        if (m_pos >= m_buf.size()) return false;
        uint8_t b = m_buf[m_pos];
        if (b == 0xca) {
            m_pos++;
            uint32_t raw = 0;
            if (!readU32(raw)) return false;
            float f = 0.f;
            std::memcpy(&f, &raw, sizeof(float));
            out = f;
            return true;
        }
        if (b == 0xcb) {
            m_pos++;
            uint64_t raw = 0;
            if (!readU64(raw)) return false;
            double d = 0.0;
            std::memcpy(&d, &raw, sizeof(double));
            out = d;
            return true;
        }
        int64_t iv = 0;
        if (readInt(iv)) {
            out = static_cast<double>(iv);
            return true;
        }
        return false;
    }

    bool readBool(bool& out) {
        uint8_t b = 0;
        if (!readU8(b)) return false;
        if (b == 0xc3) { out = true; return true; }
        if (b == 0xc2) { out = false; return true; }
        m_pos--;
        int64_t iv = 0;
        if (readInt(iv)) {
            out = (iv != 0);
            return true;
        }
        return false;
    }

    bool readMapHeader(size_t& count) {
        uint8_t b = 0;
        if (!readU8(b)) return false;
        if ((b & 0xf0) == 0x80) { count = b & 0x0f; return true; }
        if (b == 0xde) { uint16_t c; if (!readU16(c)) return false; count = c; return true; }
        if (b == 0xdf) { uint32_t c; if (!readU32(c)) return false; count = c; return true; }
        return false;
    }

    bool readArrayHeader(size_t& count) {
        uint8_t b = 0;
        if (!readU8(b)) return false;
        if ((b & 0xf0) == 0x90) { count = b & 0x0f; return true; }
        if (b == 0xdc) { uint16_t c; if (!readU16(c)) return false; count = c; return true; }
        if (b == 0xdd) { uint32_t c; if (!readU32(c)) return false; count = c; return true; }
        return false;
    }

    bool skipValue() {
        uint8_t b = 0;
        if (!readU8(b)) return false;
        if (b <= 0x7f || b >= 0xe0) return true;
        if (b == 0xc0 || b == 0xc2 || b == 0xc3) return true;
        if ((b & 0xe0) == 0xa0) { size_t l = b & 0x1f; if (m_pos + l > m_buf.size()) return false; m_pos += l; return true; }
        if ((b & 0xf0) == 0x90) { size_t c = b & 0x0f; for (size_t i = 0; i < c; ++i) if (!skipValue()) return false; return true; }
        if ((b & 0xf0) == 0x80) { size_t c = b & 0x0f; for (size_t i = 0; i < c; ++i) if (!skipValue() || !skipValue()) return false; return true; }
        if (b == 0xcc || b == 0xd0) { if (m_pos + 1 > m_buf.size()) return false; m_pos += 1; return true; }
        if (b == 0xcd || b == 0xd1) { if (m_pos + 2 > m_buf.size()) return false; m_pos += 2; return true; }
        if (b == 0xce || b == 0xd2 || b == 0xca) { if (m_pos + 4 > m_buf.size()) return false; m_pos += 4; return true; }
        if (b == 0xcf || b == 0xd3 || b == 0xcb) { if (m_pos + 8 > m_buf.size()) return false; m_pos += 8; return true; }
        if (b == 0xd9 || b == 0xc4) { uint8_t l; if (!readU8(l) || m_pos + l > m_buf.size()) return false; m_pos += l; return true; }
        if (b == 0xda || b == 0xc5) { uint16_t l; if (!readU16(l) || m_pos + l > m_buf.size()) return false; m_pos += l; return true; }
        if (b == 0xdb || b == 0xc6) { uint32_t l; if (!readU32(l) || m_pos + l > m_buf.size()) return false; m_pos += l; return true; }
        if (b == 0xd4) { if (m_pos + 2 > m_buf.size()) return false; m_pos += 2; return true; }
        if (b == 0xd5) { if (m_pos + 3 > m_buf.size()) return false; m_pos += 3; return true; }
        if (b == 0xd6) { if (m_pos + 5 > m_buf.size()) return false; m_pos += 5; return true; }
        if (b == 0xd7) { if (m_pos + 9 > m_buf.size()) return false; m_pos += 9; return true; }
        if (b == 0xd8) { if (m_pos + 17 > m_buf.size()) return false; m_pos += 17; return true; }
        if (b == 0xc7) { uint8_t l; if (!readU8(l) || m_pos + 1 + l > m_buf.size()) return false; m_pos += 1 + l; return true; }
        if (b == 0xc8) { uint16_t l; if (!readU16(l) || m_pos + 1 + l > m_buf.size()) return false; m_pos += 1 + l; return true; }
        if (b == 0xc9) { uint32_t l; if (!readU32(l) || m_pos + 1 + l > m_buf.size()) return false; m_pos += 1 + l; return true; }
        if (b == 0xdc) { uint16_t c; if (!readU16(c)) return false; for (size_t i = 0; i < c; ++i) if (!skipValue()) return false; return true; }
        if (b == 0xdd) { uint32_t c; if (!readU32(c)) return false; for (size_t i = 0; i < c; ++i) if (!skipValue()) return false; return true; }
        if (b == 0xde) { uint16_t c; if (!readU16(c)) return false; for (size_t i = 0; i < c; ++i) if (!skipValue() || !skipValue()) return false; return true; }
        if (b == 0xdf) { uint32_t c; if (!readU32(c)) return false; for (size_t i = 0; i < c; ++i) if (!skipValue() || !skipValue()) return false; return true; }
        return false;
    }

    bool parse(double& fpsInOut, std::vector<MacroAction>& outActions) {
        size_t mapCount = 0;
        if (!readMapHeader(mapCount)) return false;

        for (size_t i = 0; i < mapCount; ++i) {
            std::string key;
            if (!readString(key)) return false;

            if (key == "framerate" || key == "fps") {
                double f = 0.0;
                if (readNumber(f) && f > 0.0) fpsInOut = f;
                else return false;
            } else if (key == "inputs" || key == "actions") {
                size_t arrLen = 0;
                if (!readArrayHeader(arrLen)) return false;
                for (size_t j = 0; j < arrLen; ++j) {
                    size_t entryFields = 0;
                    if (!readMapHeader(entryFields)) return false;
                    MacroAction act;
                    int64_t btn = 1;
                    for (size_t k = 0; k < entryFields; ++k) {
                        std::string fKey;
                        if (!readString(fKey)) return false;
                        if (fKey == "frame" || fKey == "f") {
                            int64_t fr = 0;
                            if (!readInt(fr)) return false;
                            act.frame = static_cast<int>(fr);
                        } else if (fKey == "down" || fKey == "hold") {
                            if (!readBool(act.down)) return false;
                        } else if (fKey == "2p" || fKey == "player2") {
                            if (!readBool(act.player2)) return false;
                        } else if (fKey == "btn" || fKey == "button") {
                            if (!readInt(btn)) return false;
                        } else {
                            if (!skipValue()) return false;
                        }
                    }
                    if (btn == 0 || btn == 1) outActions.push_back(act);
                }
            } else {
                if (!skipValue()) return false;
            }
        }

        for (auto& act : outActions) {
            act.time = static_cast<double>(act.frame) / fpsInOut;
        }
        return !outActions.empty();
    }
};

// ============================================================================
// 4. SILNIK ANALIZY FIZYKI (KLIKI ORAZ PUSZCZENIA - CBF / NON-CBF)
// ============================================================================

class MacroAnalyzer {
public:
    static bool isPlayerDead(PlayLayer* pl) {
        if (!pl) return true;
        if (pl->m_player1 && pl->m_player1->m_isDead) return true;
        if (pl->m_player2 && pl->m_player2->m_isDead) return true;
        return false;
    }

    static bool loadMacroFile(
        const std::string& path,
        double& fpsInOut,
        std::vector<MacroAction>& outActions,
        std::string& outFormat,
        std::string& outError
    ) {
        outActions.clear();
        if (fpsInOut <= 0.0) fpsInOut = 240.0;

        std::ifstream file(path, std::ios::binary);
        if (!file.is_open()) {
            outError = "Nie udalo sie otworzyc pliku makra.";
            return false;
        }

        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (bytes.empty()) {
            outError = "Plik makra jest pusty.";
            return false;
        }

        // 1. Format binarny GDR2 (Mega Hack v8/v9 - naglowek "GDR")
        if (bytes.size() >= 4 && bytes[0] == 'G' && bytes[1] == 'D' && bytes[2] == 'R') {
            BinaryGDR2Reader gdr2(bytes);
            if (gdr2.parse(fpsInOut, outActions, outError)) {
                outFormat = "GDR2";
                std::sort(outActions.begin(), outActions.end(), [](const MacroAction& a, const MacroAction& b) {
                    if (a.frame != b.frame) return a.frame < b.frame;
                    return a.down && !b.down;
                });
                return true;
            }
            return false;
        }

        // 2. Format binarny GDR1 (MessagePack z Mega Hacka)
        if ((bytes[0] & 0xf0) == 0x80 || bytes[0] == 0xde || bytes[0] == 0xdf) {
            MsgPackGDR1Reader gdr1(bytes);
            if (gdr1.parse(fpsInOut, outActions)) {
                outFormat = "GDR1";
                std::sort(outActions.begin(), outActions.end(), [](const MacroAction& a, const MacroAction& b) {
                    if (a.frame != b.frame) return a.frame < b.frame;
                    return a.down && !b.down;
                });
                return true;
            }
        }

        // 3. Format binarny Mega Hack Replay (.mhr - naglowek "MHR")
        if (bytes.size() >= 12 && bytes[0] == 'M' && bytes[1] == 'H' && bytes[2] == 'R') {
            float mhrFps = 0.f;
            uint32_t eventCount = 0;
            std::memcpy(&mhrFps, &bytes[4], sizeof(float));
            std::memcpy(&eventCount, &bytes[8], sizeof(uint32_t));
            if (mhrFps > 1.f && mhrFps <= 20000.f) fpsInOut = mhrFps;

            size_t offset = 12;
            for (uint32_t i = 0; i < eventCount && offset + 8 <= bytes.size(); ++i) {
                uint32_t frame = 0;
                std::memcpy(&frame, &bytes[offset], sizeof(uint32_t));
                uint8_t down = bytes[offset + 4];
                uint8_t p2 = bytes[offset + 5];
                offset += 8;

                MacroAction act;
                act.frame = static_cast<int>(frame);
                act.time = static_cast<double>(frame) / fpsInOut;
                act.down = (down != 0);
                act.player2 = (p2 != 0);
                outActions.push_back(act);
            }
            if (!outActions.empty()) {
                outFormat = "MHR";
                std::sort(outActions.begin(), outActions.end(), [](const MacroAction& a, const MacroAction& b) {
                    if (a.frame != b.frame) return a.frame < b.frame;
                    return a.down && !b.down;
                });
                return true;
            }
        }

        // 4. Formaty JSON Mega Hacka (.mhr.json, .gdr.json)
        std::string content(bytes.begin(), bytes.end());
        size_t firstChar = content.find_first_not_of(" \t\r\n");
        if (firstChar == std::string::npos) {
            outError = "Plik makra jest pusty.";
            return false;
        }

        if (content[firstChar] == '{' || content[firstChar] == '[') {
            auto parsed = matjson::parse(content);
            if (!parsed.isOk()) {
                outError = "Blad skladni pliku JSON makra.";
                return false;
            }

            auto root = std::move(parsed).unwrap();
            matjson::Value inputsArray;

            if (root.isObject()) {
                if (root.contains("framerate")) {
                    double f = root["framerate"].asDouble().unwrapOr(fpsInOut);
                    if (f > 0.0) fpsInOut = f;
                } else if (root.contains("fps")) {
                    double f = root["fps"].asDouble().unwrapOr(fpsInOut);
                    if (f > 0.0) fpsInOut = f;
                } else if (root.contains("meta") && root["meta"].isObject() && root["meta"].contains("fps")) {
                    double f = root["meta"]["fps"].asDouble().unwrapOr(fpsInOut);
                    if (f > 0.0) fpsInOut = f;
                }
            }

            if (root.isArray()) {
                inputsArray = root;
            } else if (root.contains("inputs") && root["inputs"].isArray()) {
                inputsArray = root["inputs"];
            } else if (root.contains("events") && root["events"].isArray()) {
                inputsArray = root["events"];
            } else if (root.contains("actions") && root["actions"].isArray()) {
                inputsArray = root["actions"];
            } else {
                outError = "Nieznana struktura JSON (brak tablicy inputs/events).";
                return false;
            }

            auto arrRes = inputsArray.asArray();
            if (!arrRes.isOk()) {
                outError = "Nieprawidlowy format tablicy akcji w JSON.";
                return false;
            }

            for (const auto& item : std::move(arrRes).unwrap()) {
                if (!item.isObject()) continue;

                int btn = 1;
                if (item.contains("btn")) btn = item["btn"].asInt().unwrapOr(1);
                else if (item.contains("button")) btn = item["button"].asInt().unwrapOr(1);
                if (btn != 0 && btn != 1) continue;

                MacroAction act;
                if (item.contains("frame")) act.frame = item["frame"].asInt().unwrapOr(0);
                else if (item.contains("f")) act.frame = item["f"].asInt().unwrapOr(0);

                if (item.contains("down")) {
                    act.down = item["down"].isBool() ? item["down"].asBool().unwrapOr(true) : (item["down"].asInt().unwrapOr(1) != 0);
                } else if (item.contains("hold")) {
                    act.down = item["hold"].isBool() ? item["hold"].asBool().unwrapOr(true) : (item["hold"].asInt().unwrapOr(1) != 0);
                }

                if (item.contains("player2")) {
                    act.player2 = item["player2"].isBool() ? item["player2"].asBool().unwrapOr(false) : (item["player2"].asInt().unwrapOr(0) != 0);
                } else if (item.contains("2p")) {
                    act.player2 = item["2p"].isBool() ? item["2p"].asBool().unwrapOr(false) : (item["2p"].asInt().unwrapOr(0) != 0);
                }

                act.time = static_cast<double>(act.frame) / fpsInOut;
                outActions.push_back(act);
            }

            if (outActions.empty()) {
                outError = "Plik JSON nie zawiera zadnych akcji skoku.";
                return false;
            }

            outFormat = "JSON";
            std::sort(outActions.begin(), outActions.end(), [](const MacroAction& a, const MacroAction& b) {
                if (a.frame != b.frame) return a.frame < b.frame;
                return a.down && !b.down;
            });
            return true;
        }

        // 5. Format tekstowy (.txt: "frame down [p2]")
        {
            std::istringstream iss(content);
            std::string line;
            bool firstLine = true;
            while (std::getline(iss, line)) {
                if (line.empty()) continue;
                std::istringstream ls(line);
                int f = 0, d = 0, p2 = 0;
                if (ls >> f) {
                    if (!(ls >> d)) {
                        if (firstLine && f >= 30 && f <= 20000) {
                            fpsInOut = static_cast<double>(f);
                        }
                        firstLine = false;
                        continue;
                    }
                    ls >> p2;
                    MacroAction act;
                    act.frame = f;
                    act.time = static_cast<double>(f) / fpsInOut;
                    act.down = (d != 0);
                    act.player2 = (p2 != 0);
                    outActions.push_back(act);
                }
                firstLine = false;
            }
            if (!outActions.empty()) {
                outFormat = "TXT";
                std::sort(outActions.begin(), outActions.end(), [](const MacroAction& a, const MacroAction& b) {
                    if (a.frame != b.frame) return a.frame < b.frame;
                    return a.down && !b.down;
                });
                return true;
            }
        }

        outError = "Nieobslugiwany format makra (uzyj .gdr2, .gdr, .mhr, .json lub .txt).";
        return false;
    }

    static bool simulateShiftedAction(
        PlayLayer* playLayer,
        const std::vector<MacroAction>& baseActions,
        size_t targetActionIdx,
        double shiftedTime,
        double evalEndTime
    ) {
        std::vector<MacroAction> testActions = baseActions;
        bool isDown = testActions[targetActionIdx].down;
        bool isP2 = testActions[targetActionIdx].player2;
        testActions[targetActionIdx].time = std::max(0.0, shiftedTime);

        if (isDown) {
            for (size_t i = targetActionIdx + 1; i < testActions.size(); ++i) {
                if (testActions[i].player2 == isP2 && !testActions[i].down) {
                    if (testActions[i].time <= testActions[targetActionIdx].time) {
                        testActions[i].time = testActions[targetActionIdx].time + (1.0 / 240.0);
                    }
                    break;
                }
            }
        } else {
            for (size_t i = targetActionIdx; i > 0; --i) {
                size_t prevIdx = i - 1;
                if (testActions[prevIdx].player2 == isP2 && testActions[prevIdx].down) {
                    if (testActions[targetActionIdx].time <= testActions[prevIdx].time) {
                        testActions[targetActionIdx].time = testActions[prevIdx].time + (1.0 / 240.0);
                    }
                    break;
                }
            }
            for (size_t i = targetActionIdx + 1; i < testActions.size(); ++i) {
                if (testActions[i].player2 == isP2 && testActions[i].down) {
                    if (testActions[targetActionIdx].time >= testActions[i].time) {
                        testActions[targetActionIdx].time = std::max(0.0, testActions[i].time - (1.0 / 240.0));
                    }
                    break;
                }
            }
        }

        std::sort(testActions.begin(), testActions.end(), [](const MacroAction& a, const MacroAction& b) {
            return a.time < b.time;
        });

        playLayer->handleButton(false, 1, true);
        playLayer->handleButton(false, 1, false);
        playLayer->resetLevel();

        constexpr double physStep = 1.0 / 240.0;
        uint64_t tick = 0;
        size_t actionCursor = 0;

        while (true) {
            double simTime = static_cast<double>(tick) * physStep;
            if (simTime > evalEndTime) break;

            while (actionCursor < testActions.size() && testActions[actionCursor].time <= simTime + 1e-7) {
                const auto& act = testActions[actionCursor];
                playLayer->handleButton(act.down, 1, !act.player2);
                ++actionCursor;
            }

            playLayer->update(static_cast<float>(physStep));

            if (isPlayerDead(playLayer)) return false;
            if (playLayer->m_hasCompletedLevel) return true;

            ++tick;
        }

        return !isPlayerDead(playLayer);
    }

    static std::vector<AnalyzedAction> collectBaseActions(
        PlayLayer* playLayer,
        const std::vector<MacroAction>& actions
    ) {
        std::vector<AnalyzedAction> results;
        if (!playLayer || !playLayer->m_player1 || actions.empty()) return results;

        playLayer->handleButton(false, 1, true);
        playLayer->handleButton(false, 1, false);
        playLayer->resetLevel();

        constexpr double physStep = 1.0 / 240.0;
        double maxTime = actions.back().time + 1.5;
        uint64_t tick = 0;
        size_t cursor = 0;
        int actionCounter = 0;

        while (true) {
            double simTime = static_cast<double>(tick) * physStep;
            if (simTime > maxTime) break;

            while (cursor < actions.size() && actions[cursor].time <= simTime + 1e-7) {
                const auto& act = actions[cursor];
                PlayerObject* player = act.player2 ? playLayer->m_player2 : playLayer->m_player1;
                if (player) {
                    AnalyzedAction aa;
                    aa.actionIndex = actionCounter++;
                    aa.frame = act.frame;
                    aa.time = act.time;
                    aa.worldPos = player->getPosition();
                    aa.isRelease = !act.down;
                    aa.valid = true;
                    results.push_back(aa);
                }
                playLayer->handleButton(act.down, 1, !act.player2);
                ++cursor;
            }

            playLayer->update(static_cast<float>(physStep));
            if (isPlayerDead(playLayer) || playLayer->m_hasCompletedLevel) break;
            ++tick;
        }

        return results;
    }

    static double evaluateSingleActionWindow(
        PlayLayer* playLayer,
        const std::vector<MacroAction>& actions,
        size_t actIdx,
        double nextActionTime,
        double maxTime,
        double macroFPS,
        bool cbfEnabled
    ) {
        const double maxWindowSec = 12.5 / 60.0;
        double baseTime = actions[actIdx].time;
        bool isDown = actions[actIdx].down;
        bool isP2 = actions[actIdx].player2;
        double evalEndTime = std::min(maxTime, std::max(baseTime + 1.5, nextActionTime + 0.8));

        double earliestBound = std::max(0.0, baseTime - maxWindowSec);
        double latestBound = baseTime + maxWindowSec;

        if (!isDown) {
            for (size_t i = actIdx; i > 0; --i) {
                size_t prevIdx = i - 1;
                if (actions[prevIdx].player2 == isP2 && actions[prevIdx].down) {
                    earliestBound = std::max(earliestBound, actions[prevIdx].time + (1.0 / 240.0));
                    break;
                }
            }
            for (size_t i = actIdx + 1; i < actions.size(); ++i) {
                if (actions[i].player2 == isP2 && actions[i].down) {
                    latestBound = std::min(latestBound, std::max(earliestBound, actions[i].time - (1.0 / 240.0)));
                    break;
                }
            }
        }

        if (cbfEnabled) {
            double earliestTime = earliestBound;
            if (!simulateShiftedAction(playLayer, actions, actIdx, earliestBound, evalEndTime)) {
                double lowEarly = earliestBound;
                double highEarly = baseTime;
                for (int iter = 0; iter < 11; ++iter) {
                    double mid = 0.5 * (lowEarly + highEarly);
                    if (simulateShiftedAction(playLayer, actions, actIdx, mid, evalEndTime)) {
                        highEarly = mid;
                    } else {
                        lowEarly = mid;
                    }
                }
                earliestTime = highEarly;
            }

            double latestTime = latestBound;
            if (!simulateShiftedAction(playLayer, actions, actIdx, latestBound, evalEndTime)) {
                double lowLate = baseTime;
                double highLate = latestBound;
                for (int iter = 0; iter < 11; ++iter) {
                    double mid = 0.5 * (lowLate + highLate);
                    if (simulateShiftedAction(playLayer, actions, actIdx, mid, evalEndTime)) {
                        lowLate = mid;
                    } else {
                        highLate = mid;
                    }
                }
                latestTime = lowLate;
            }

            double rawWindow60 = (latestTime - earliestTime) * 60.0;
            if (rawWindow60 < 0.01) rawWindow60 = 0.01;
            return std::round(rawWindow60 * 100.0) / 100.0;
        } else {
            double tickDt = 1.0 / macroFPS;
            int maxTicks = static_cast<int>(std::ceil(maxWindowSec / tickDt));
            int validTicks = 1;

            for (int step = 1; step <= maxTicks; ++step) {
                double tTest = baseTime - step * tickDt;
                if (tTest < earliestBound) break;
                if (simulateShiftedAction(playLayer, actions, actIdx, tTest, evalEndTime)) {
                    validTicks++;
                } else {
                    break;
                }
            }

            for (int step = 1; step <= maxTicks; ++step) {
                double tTest = baseTime + step * tickDt;
                if (tTest > latestBound) break;
                if (simulateShiftedAction(playLayer, actions, actIdx, tTest, evalEndTime)) {
                    validTicks++;
                } else {
                    break;
                }
            }

            double frames60 = static_cast<double>(validTicks) * (60.0 / macroFPS);
            return std::max(1.0, std::round(frames60));
        }
    }
};

// ============================================================================
// 5. PASEK ZAKRESÓW TRUDNOŚCI + STATUS MAKRA W PRAWYM GÓRNYM ROGU (HUD)
// ============================================================================

class CounterHUD : public CCNode {
private:
    bool m_currentCBF = true;
    std::vector<TierDefinition> m_tiers;
    std::vector<int> m_counts;
    std::vector<CCLabelBMFont*> m_nameLabels;
    std::vector<CCLabelBMFont*> m_countLabels;
    std::vector<CCSprite*> m_glowSprites;
    CCLabelBMFont* m_macroStatusLabel = nullptr;
    int m_lastHighlightedIdx = -1;

public:
    static CounterHUD* create() {
        auto ret = new CounterHUD();
        if (ret && ret->init()) {
            ret->autorelease();
            return ret;
        }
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
        m_nameLabels.clear();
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
            if (!glow) {
                glow = CCSprite::createWithSpriteFrameName("particle_00_001.png");
            }
            if (glow) {
                glow->setPosition({-11.f, y});
                glow->setScale(0.75f);
                glow->setColor({255, 255, 255});
                glow->setOpacity(0);
                glow->setBlendFunc({GL_SRC_ALPHA, GL_ONE});
                this->addChild(glow, 1);
            }

            auto countLbl = CCLabelBMFont::create("0", "bigFont.fnt");
            countLbl->setAnchorPoint({0.5f, 0.5f});
            countLbl->setPosition({-11.f, y});
            countLbl->setScale(fontScale);
            countLbl->setColor(tier.color);
            this->addChild(countLbl, 3);

            m_nameLabels.push_back(nameLbl);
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
        if (m_currentCBF != ModSettings::get().cbfEnabled) {
            rebuildLayout(ModSettings::get().cbfEnabled);
        }

        int idx = ModSettings::matchTierIndex(window60Hz, m_currentCBF);
        if (idx < 0 || idx >= static_cast<int>(m_counts.size())) return;

        m_counts[idx]++;
        m_countLabels[idx]->setString(std::to_string(m_counts[idx]).c_str());

        if (m_lastHighlightedIdx >= 0 && m_lastHighlightedIdx != idx) {
            int prev = m_lastHighlightedIdx;
            m_countLabels[prev]->setColor(m_tiers[prev].color);
            if (m_glowSprites[prev]) {
                m_glowSprites[prev]->stopAllActions();
                m_glowSprites[prev]->setOpacity(0);
            }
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
            if (m_glowSprites[i]) {
                m_glowSprites[i]->stopAllActions();
                m_glowSprites[i]->setOpacity(0);
            }
        }
        m_lastHighlightedIdx = -1;
    }
};

// ============================================================================
// 6. RYSOWANIE GŁADKICH, MAŁYCH KÓŁEK (KLIK I PUSZCZENIE), DŹWIĘKI I KONTROLER
// ============================================================================

static void playNanGDClickSound(double window60Hz, bool cbfEnabled) {
    if (!ModSettings::get().playClickSounds) return;

    auto engine = FMODAudioEngine::sharedEngine();
    if (!engine) return;

    double val = cbfEnabled ? window60Hz : std::round(window60Hz);

    if (val <= 1.0001) {
        engine->playEffect("crystal01.ogg", 1.15f, 1.0f, 1.0f);
    } else if (val <= 2.0001) {
        engine->playEffect("gold01.ogg", 1.05f, 1.0f, 0.90f);
    } else if (val <= 4.0001) {
        engine->playEffect("counter003.ogg", 1.30f, 1.0f, 0.70f);
    } else {
        engine->playEffect("counter003.ogg", 1.00f, 1.0f, 0.40f);
    }
}

static void spawnActionCircle(CCNode* parentLayer, CCPoint pos, double window60Hz, bool cbfEnabled) {
    if (!parentLayer) return;

    ccColor3B color = ModSettings::getColorForWindow(window60Hz, cbfEnabled);
    auto container = CCNode::create();
    container->setPosition(pos);
    container->setZOrder(500);

    // Male, idealnie gladkie koleczko (zarowno dla klikniecia jak i puszczenia)
    constexpr int segments = 48;
    constexpr float radius = 7.5f;
    constexpr float pi = 3.14159265358979323846f;

    CCPoint verts[segments];
    for (int i = 0; i < segments; ++i) {
        float angle = (2.f * pi * i) / segments;
        verts[i] = {std::cos(angle) * radius, std::sin(angle) * radius};
    }

    auto drawNode = CCDrawNode::create();
    ccColor4F transparent = {0.f, 0.f, 0.f, 0.f};
    ccColor4F blackBorder = {0.f, 0.f, 0.f, 1.f};
    ccColor4F innerColor = {color.r / 255.f, color.g / 255.f, color.b / 255.f, 1.f};

    // Ciagly zamkniety wielokat: najpierw czarna obwodka, potem kolorowy srodek
    drawNode->drawPolygon(verts, segments, transparent, 2.0f, blackBorder);
    drawNode->drawPolygon(verts, segments, transparent, 1.1f, innerColor);
    container->addChild(drawNode, 1);

    std::string text = cbfEnabled
        ? fmt::format("{:.2f}", window60Hz)
        : fmt::format("{}", static_cast<int>(std::round(window60Hz)));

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

    parentLayer->addChild(container);
}

class PlaybackController {
public:
    CounterHUD* hud = nullptr;
    CCNode* worldOverlay = nullptr;

    double stepAccumulator = 0.0;
    uint64_t simTick = 0;
    size_t macroCursor = 0;
    size_t analyzedCursor = 0;
    bool simInternalCall = false;

    static PlaybackController& get() {
        static PlaybackController instance;
        return instance;
    }

    void refreshHud() {
        auto& settings = ModSettings::get();
        if (hud) {
            hud->rebuildLayout(settings.cbfEnabled);
            hud->updateMacroStatus(macroCursor, settings.loadedActions.size(), settings.autoPlayMacro);
        }
    }

    void reset(GJBaseGameLayer* gameLayer) {
        stepAccumulator = 0.0;
        simTick = 0;
        macroCursor = 0;
        analyzedCursor = 0;

        if (gameLayer) {
            gameLayer->handleButton(false, 1, true);
            gameLayer->handleButton(false, 1, false);
        }

        auto& settings = ModSettings::get();
        for (auto& item : settings.analyzedActions) {
            item.triggered = false;
        }

        if (hud) {
            hud->resetCounts();
            hud->updateMacroStatus(0, settings.loadedActions.size(), settings.autoPlayMacro);
        }
        if (worldOverlay) {
            worldOverlay->removeAllChildren();
        }
    }
};

class $modify(FWCBaseGameLayer, GJBaseGameLayer) {
    void update(float dt) {
        auto& ctrl = PlaybackController::get();
        auto pl = PlayLayer::get();

        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this) {
            GJBaseGameLayer::update(dt);
            return;
        }

        if (ctrl.simInternalCall) {
            GJBaseGameLayer::update(dt);
            return;
        }

        auto& settings = ModSettings::get();
        if (settings.isAnalysisScreenOpen) {
            return;
        }

        if (!this->m_started) {
            GJBaseGameLayer::update(dt);
            return;
        }

        bool dead = (this->m_player1 && this->m_player1->m_isDead) ||
                    (this->m_player2 && this->m_player2->m_isDead);
        if (dead || pl->m_hasCompletedLevel) {
            GJBaseGameLayer::update(dt);
            return;
        }

        bool hasWork = (settings.autoPlayMacro && !settings.loadedActions.empty()) ||
                       (settings.hasAnalysis && !settings.analyzedActions.empty());

        if (!hasWork) {
            if (ctrl.hud) {
                ctrl.hud->updateMacroStatus(0, settings.loadedActions.size(), settings.autoPlayMacro);
            }
            GJBaseGameLayer::update(dt);
            return;
        }

        constexpr double physStep = 1.0 / 240.0;
        double clampedDt = std::min(static_cast<double>(dt), 0.05);
        ctrl.stepAccumulator += clampedDt;

        while (ctrl.stepAccumulator >= physStep - 1e-8) {
            double simTime = static_cast<double>(ctrl.simTick) * physStep;

            if (settings.autoPlayMacro && !settings.loadedActions.empty()) {
                while (ctrl.macroCursor < settings.loadedActions.size() &&
                       settings.loadedActions[ctrl.macroCursor].time <= simTime + 1e-7) {
                    const auto& act = settings.loadedActions[ctrl.macroCursor];
                    this->handleButton(act.down, 1, !act.player2);
                    ctrl.macroCursor++;
                }
                if (ctrl.hud) {
                    ctrl.hud->updateMacroStatus(ctrl.macroCursor, settings.loadedActions.size(), true);
                }
            }

            if (settings.hasAnalysis && !settings.analyzedActions.empty()) {
                while (ctrl.analyzedCursor < settings.analyzedActions.size() &&
                       settings.analyzedActions[ctrl.analyzedCursor].time <= simTime + 1e-7) {
                    auto& item = settings.analyzedActions[ctrl.analyzedCursor];
                    if (!item.triggered && item.valid) {
                        item.triggered = true;

                        if (ctrl.hud) {
                            ctrl.hud->registerAction(item.window60Hz);
                        }

                        playNanGDClickSound(item.window60Hz, settings.cbfEnabled);

                        if (settings.showWorldRings && ctrl.worldOverlay) {
                            CCPoint renderPos = this->m_player1 ? this->m_player1->getPosition() : item.worldPos;
                            spawnActionCircle(
                                ctrl.worldOverlay,
                                renderPos,
                                item.window60Hz,
                                settings.cbfEnabled
                            );
                        }
                    }
                    ctrl.analyzedCursor++;
                }
            }

            ctrl.simInternalCall = true;
            GJBaseGameLayer::update(static_cast<float>(physStep));
            ctrl.simInternalCall = false;

            ctrl.stepAccumulator -= physStep;
            ctrl.simTick++;

            if ((this->m_player1 && this->m_player1->m_isDead) ||
                (this->m_player2 && this->m_player2->m_isDead) ||
                pl->m_hasCompletedLevel) {
                break;
            }
        }
    }
};

class $modify(FWCPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) return false;

        auto& settings = ModSettings::get();
        settings.loadFromSaved();
        settings.isAnalysisScreenOpen = false;

        auto& ctrl = PlaybackController::get();

        auto hud = CounterHUD::create();
        hud->setID("frame-window-hud");
        this->addChild(hud);
        ctrl.hud = hud;

        auto overlay = CCNode::create();
        overlay->setID("frame-window-world-overlay");
        overlay->setZOrder(999);
        if (m_objectLayer) {
            m_objectLayer->addChild(overlay);
        }
        ctrl.worldOverlay = overlay;

        if (LevelCacheManager::restoreSavedForLevel(this)) {
            hud->rebuildLayout(settings.cbfEnabled);
        } else {
            settings.hasAnalysis = false;
            settings.analyzedActions.clear();
            if (!settings.macroPath.empty() && settings.loadedActions.empty()) {
                std::string err, fmtName;
                MacroAnalyzer::loadMacroFile(settings.macroPath, settings.macroFPS, settings.loadedActions, fmtName, err);
                settings.detectedFormat = fmtName;
            }
        }

        ctrl.reset(this);
        return true;
    }

    void resetLevel() {
        PlayLayer::resetLevel();

        if (!PlaybackController::get().simInternalCall) {
            PlaybackController::get().reset(this);
        }
    }

    void onQuit() {
        auto& ctrl = PlaybackController::get();
        ctrl.hud = nullptr;
        ctrl.worldOverlay = nullptr;
        PlayLayer::onQuit();
    }
};

// ============================================================================
// 7. PEŁNOEKRANOWY EKRAN ANALIZY (WIDOCZNY KURSOR + % + POWTÓRKA)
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

    std::vector<AnalyzedAction> m_workingActions;
    size_t m_evalCursor = 0;
    double m_evalMaxTime = 0.0;

public:
    static FullScreenAnalysisLayer* create() {
        auto ret = new FullScreenAnalysisLayer();
        if (ret && ret->init()) {
            ret->autorelease();
            return ret;
        }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }

    ~FullScreenAnalysisLayer() override {
        ModSettings::get().isAnalysisScreenOpen = false;
    }

    void registerWithTouchDispatcher() override {
        auto dispatcher = CCDirector::sharedDirector()->getTouchDispatcher();
        int prio = dispatcher->getTargetPrio();
        dispatcher->addTargetedDelegate(this, prio, true);
        if (m_buttonMenu) {
            m_buttonMenu->setTouchPriority(prio - 1);
        }
        if (m_confirmMenu) {
            m_confirmMenu->setTouchPriority(prio - 2);
        }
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

        auto outerFrame = CCScale9Sprite::create("GJ_square01.png");
        outerFrame->setContentSize({winSize.width - 28.f, winSize.height - 28.f});
        outerFrame->setPosition({cx, cy});
        this->m_mainLayer->addChild(outerFrame, 1);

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

        auto abortSpr = ButtonSprite::create("Wyjdz", "goldFont.fnt", "GJ_button_06.png", 0.80f);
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
        if (m_isConfirmOpen) {
            if (key == KEY_Escape) onCancelAbort(nullptr);
            return;
        }
        if (m_isFinished) {
            if (key == KEY_Enter || key == KEY_Space) {
                onReplayLevel(nullptr);
                return;
            }
            if (key == KEY_Escape) {
                onExitToLobby(nullptr);
                return;
            }
        } else if (key == KEY_Escape) {
            onAskAbort(nullptr);
            return;
        }
        FLAlertLayer::keyDown(key, timestamp);
    }

    void keyBackClicked() override {
        if (m_isConfirmOpen) {
            onCancelAbort(nullptr);
            return;
        }
        if (!m_isFinished) {
            onAskAbort(nullptr);
        } else {
            onExitToLobby(nullptr);
        }
    }

    void updateProgressUI(size_t current, size_t total) {
        if (total == 0) total = 1;
        float ratio = std::min(1.f, static_cast<float>(current) / static_cast<float>(total));
        int pct = static_cast<int>(std::round(ratio * 100.f));

        m_percentLabel->setString(fmt::format("{}%", pct).c_str());
        m_barFill->setContentSize({m_barMaxWidth * ratio, 18.f});
        m_subLabel->setString(fmt::format("Przeanalizowano {} z {} akcji (kliki + puszczenia)", current, total).c_str());
    }

    void finishUI(size_t validCount, size_t totalActions, bool hasValid) {
        m_isFinished = true;
        m_abortBtn->setVisible(false);
        m_exitBtn->setVisible(true);
        PlatformToolbox::showCursor();

        if (hasValid && totalActions > 0) {
            m_titleLabel->setString("Analiza zakonczona!");
            m_percentLabel->setString("100%");
            m_percentLabel->setColor({115, 245, 130});
            m_barFill->setContentSize({m_barMaxWidth, 18.f});
            m_subLabel->setString(
                fmt::format("Gotowe! Wykryto {} timingow (kliki + puszczenia). Kliknij Powtorka:", validCount).c_str()
            );
            m_replayBtn->setVisible(true);
            auto winSize = CCDirector::sharedDirector()->getWinSize();
            m_replayBtn->setPosition({winSize.width / 2.f - 86.f, winSize.height / 2.f - 94.f});
            m_exitBtn->setPosition({winSize.width / 2.f + 86.f, winSize.height / 2.f - 94.f});
        } else {
            m_titleLabel->setString("Brak akcji do analizy");
            m_percentLabel->setString("0%");
            m_percentLabel->setColor({255, 110, 110});
            m_subLabel->setString("Nie wykryto skokow na tym poziomie (sprawdz FPS lub plik makra).");
            m_replayBtn->setVisible(false);
            auto winSize = CCDirector::sharedDirector()->getWinSize();
            m_exitBtn->setPosition({winSize.width / 2.f, winSize.height / 2.f - 94.f});
        }
    }

    void unpausePlayLayerIfNeeded() {
        if (auto scene = CCDirector::sharedDirector()->getRunningScene()) {
            CCArrayExt<CCNode*> children = scene->getChildren();
            std::vector<PauseLayer*> pauseLayers;
            for (auto* child : children) {
                if (auto plPause = typeinfo_cast<PauseLayer*>(child)) {
                    pauseLayers.push_back(plPause);
                }
            }
            for (auto* p : pauseLayers) {
                p->onResume(nullptr);
            }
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
            this->removeFromParent();
            return;
        }
        auto& ctrl = PlaybackController::get();
        auto& settings = ModSettings::get();

        if (m_initStage == 0) {
            m_initStage = 1;
            return;
        }

        if (m_initStage == 1) {
            unpausePlayLayerIfNeeded();
            ctrl.simInternalCall = true;

            m_workingActions = MacroAnalyzer::collectBaseActions(pl, settings.loadedActions);
            m_evalCursor = 0;
            m_evalMaxTime = settings.loadedActions.empty() ? 0.0 : (settings.loadedActions.back().time + 1.5);

            pl->handleButton(false, 1, true);
            pl->handleButton(false, 1, false);
            pl->resetLevel();
            ctrl.simInternalCall = false;

            size_t total = std::min(m_workingActions.size(), settings.loadedActions.size());
            if (total == 0) {
                finishUI(0, 0, false);
                return;
            }

            updateProgressUI(0, total);
            m_initStage = 2;
            return;
        }

        size_t total = std::min(m_workingActions.size(), settings.loadedActions.size());
        size_t maxPerFrame = std::max<size_t>(1, total / 35);
        size_t processedThisFrame = 0;
        auto frameStart = std::chrono::steady_clock::now();

        ctrl.simInternalCall = true;
        while (m_evalCursor < total && processedThisFrame < maxPerFrame) {
            size_t k = m_evalCursor;
            double nextActTime = (k + 1 < total)
                ? m_workingActions[k + 1].time
                : (settings.loadedActions[k].time + 0.50);

            double win60 = MacroAnalyzer::evaluateSingleActionWindow(
                pl,
                settings.loadedActions,
                k,
                nextActTime,
                m_evalMaxTime,
                settings.macroFPS,
                settings.cbfEnabled
            );

            m_workingActions[k].window60Hz = win60;
            m_workingActions[k].valid = (win60 > 0.0 && win60 <= 12.0);

            m_evalCursor++;
            processedThisFrame++;

            auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - frameStart
            ).count();
            if (elapsedMs >= 12) break;
        }

        updateProgressUI(m_evalCursor, total);

        if (m_evalCursor >= total) {
            pl->handleButton(false, 1, true);
            pl->handleButton(false, 1, false);
            pl->resetLevel();
            ctrl.simInternalCall = false;

            size_t validCount = 0;
            for (const auto& item : m_workingActions) {
                if (item.valid) validCount++;
            }

            settings.analyzedActions = m_workingActions;
            settings.hasAnalysis = !settings.analyzedActions.empty();
            LevelCacheManager::saveCompletedLevelAnalysis(pl);
            ctrl.refreshHud();

            finishUI(validCount, settings.analyzedActions.size(), settings.hasAnalysis);
        } else {
            ctrl.simInternalCall = false;
        }
    }

    void onAskAbort(CCObject*) {
        if (m_isConfirmOpen || m_isFinished) return;
        m_isConfirmOpen = true;
        if (m_abortBtn) m_abortBtn->setEnabled(false);

        auto winSize = CCDirector::sharedDirector()->getWinSize();
        float cx = winSize.width / 2.f;
        float cy = winSize.height / 2.f;

        m_confirmBackdrop = CCLayerColor::create({0, 0, 0, 205});
        m_confirmBackdrop->setContentSize(winSize);
        m_confirmBackdrop->setZOrder(50);
        this->m_mainLayer->addChild(m_confirmBackdrop);

        auto box = CCScale9Sprite::create("GJ_square02.png");
        box->setContentSize({360.f, 175.f});
        box->setPosition({cx, cy});
        m_confirmBackdrop->addChild(box, 1);

        auto warnTitle = CCLabelBMFont::create("Przerwac analize?", "goldFont.fnt");
        warnTitle->setScale(0.68f);
        warnTitle->setPosition({cx, cy + 54.f});
        m_confirmBackdrop->addChild(warnTitle, 2);

        auto warnText1 = CCLabelBMFont::create("Czy na pewno chcesz wyjsc?", "bigFont.fnt");
        warnText1->setScale(0.38f);
        warnText1->setPosition({cx, cy + 18.f});
        m_confirmBackdrop->addChild(warnText1, 2);

        auto warnText2 = CCLabelBMFont::create("Stracisz caly dotychczasowy progres!", "chatFont.fnt");
        warnText2->setScale(0.68f);
        warnText2->setColor({255, 115, 115});
        warnText2->setPosition({cx, cy - 6.f});
        m_confirmBackdrop->addChild(warnText2, 2);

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

    void onConfirmAbort(CCObject*) {
        m_aborted = true;
        m_isConfirmOpen = false;
        this->unscheduleUpdate();
        ModSettings::get().isAnalysisScreenOpen = false;

        auto pl = PlayLayer::get();
        if (pl) {
            PlaybackController::get().simInternalCall = false;
            unpausePlayLayerIfNeeded();
        }

        this->removeFromParent();

        if (pl) {
            pl->onQuit();
        }
    }

    void onReplayLevel(CCObject*) {
        this->unscheduleUpdate();
        ModSettings::get().autoPlayMacro = true;
        ModSettings::get().save();
        ModSettings::get().isAnalysisScreenOpen = false;

        auto pl = PlayLayer::get();
        if (pl) {
            PlaybackController::get().simInternalCall = false;
            PlaybackController::get().refreshHud();
            unpausePlayLayerIfNeeded();
        }

        this->removeFromParent();

        if (pl) {
            pl->resetLevel();
        }
    }

    void onExitToLobby(CCObject*) {
        this->unscheduleUpdate();
        ModSettings::get().isAnalysisScreenOpen = false;

        auto pl = PlayLayer::get();
        if (pl) {
            PlaybackController::get().simInternalCall = false;
            unpausePlayLayerIfNeeded();
        }

        this->removeFromParent();

        if (pl) {
            pl->onQuit();
        }
    }
};

// ============================================================================
// 8. OKNO KONFIGURACJI GUI (OTWIERANE POD KLAWISZEM INS)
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
    bool m_listeningForKey = false;

public:
    static ModPopup* create() {
        auto ret = new ModPopup();
        if (ret && ret->init()) {
            ret->autorelease();
            return ret;
        }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }

protected:
    bool init() override {
        if (!Popup::init(435.f, 315.f)) return false;

        PlatformToolbox::showCursor();
        this->setTitle("Frame Window Counter");
        this->setKeypadEnabled(true);

        auto& settings = ModSettings::get();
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

        auto fpsTitle = CCLabelBMFont::create("FPS:", "bigFont.fnt");
        fpsTitle->setScale(0.40f);
        fpsTitle->setAnchorPoint({0.f, 0.5f});
        fpsTitle->setPosition({22.f, winSize.height - 82.f});
        m_mainLayer->addChild(fpsTitle);

        m_fpsInput = TextInput::create(56.f, "240");
        m_fpsInput->setCommonFilter(CommonFilter::Float);
        m_fpsInput->setString(fmt::format("{}", static_cast<int>(std::round(settings.macroFPS))));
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

        m_cbfToggle = CCMenuItemToggler::createWithStandardSprites(
            this, menu_selector(ModPopup::onToggleCBF), 0.68f
        );
        m_cbfToggle->toggle(settings.cbfEnabled);
        m_cbfToggle->setPosition({36.f, winSize.height - 116.f});
        m_buttonMenu->addChild(m_cbfToggle);

        auto cbfLbl = CCLabelBMFont::create("Tryb CBF (dokladnosc do 0.01 klatki)", "bigFont.fnt");
        cbfLbl->setScale(0.35f);
        cbfLbl->setAnchorPoint({0.f, 0.5f});
        cbfLbl->setPosition({58.f, winSize.height - 116.f});
        m_mainLayer->addChild(cbfLbl);

        m_autoPlayToggle = CCMenuItemToggler::createWithStandardSprites(
            this, menu_selector(ModPopup::onToggleAutoPlay), 0.68f
        );
        m_autoPlayToggle->toggle(settings.autoPlayMacro);
        m_autoPlayToggle->setPosition({36.f, winSize.height - 143.f});
        m_buttonMenu->addChild(m_autoPlayToggle);

        auto autoLbl = CCLabelBMFont::create("Odtwarzaj makro automatycznie w grze", "bigFont.fnt");
        autoLbl->setScale(0.35f);
        autoLbl->setAnchorPoint({0.f, 0.5f});
        autoLbl->setPosition({58.f, winSize.height - 143.f});
        m_mainLayer->addChild(autoLbl);

        m_ringsToggle = CCMenuItemToggler::createWithStandardSprites(
            this, menu_selector(ModPopup::onToggleRings), 0.68f
        );
        m_ringsToggle->toggle(settings.showWorldRings);
        m_ringsToggle->setPosition({36.f, winSize.height - 170.f});
        m_buttonMenu->addChild(m_ringsToggle);

        auto ringsLbl = CCLabelBMFont::create("Pokazuj koleczka przy klikach i puszczeniach", "bigFont.fnt");
        ringsLbl->setScale(0.35f);
        ringsLbl->setAnchorPoint({0.f, 0.5f});
        ringsLbl->setPosition({58.f, winSize.height - 170.f});
        m_mainLayer->addChild(ringsLbl);

        m_soundToggle = CCMenuItemToggler::createWithStandardSprites(
            this, menu_selector(ModPopup::onToggleSounds), 0.68f
        );
        m_soundToggle->toggle(settings.playClickSounds);
        m_soundToggle->setPosition({36.f, winSize.height - 197.f});
        m_buttonMenu->addChild(m_soundToggle);

        auto soundLbl = CCLabelBMFont::create("Dzwieki przy kolkach framow (nan_gd)", "bigFont.fnt");
        soundLbl->setScale(0.35f);
        soundLbl->setAnchorPoint({0.f, 0.5f});
        soundLbl->setPosition({58.f, winSize.height - 197.f});
        m_mainLayer->addChild(soundLbl);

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

        size_t savedValidCount = 0;
        bool hasCache = LevelCacheManager::hasSavedForLevel(PlayLayer::get(), &savedValidCount);

        auto playNowSpr = ButtonSprite::create("Odtworz Teraz", "goldFont.fnt", "GJ_button_04.png", 0.58f);
        auto playNowBtn = CCMenuItemSpriteExtra::create(playNowSpr, this, menu_selector(ModPopup::onPlayMacroNow));
        playNowBtn->setPosition({hasCache ? 75.f : 95.f, 24.f});
        m_buttonMenu->addChild(playNowBtn);

        auto analyzeSpr = ButtonSprite::create("Analizuj Makro", "goldFont.fnt", "GJ_button_01.png", 0.62f);
        auto analyzeBtn = CCMenuItemSpriteExtra::create(analyzeSpr, this, menu_selector(ModPopup::onAnalyzeMacro));
        analyzeBtn->setPosition({hasCache ? 215.f : 285.f, 24.f});
        m_buttonMenu->addChild(analyzeBtn);

        if (hasCache) {
            auto loadCacheSpr = ButtonSprite::create("Zapisana", "goldFont.fnt", "GJ_button_04.png", 0.58f);
            auto loadCacheBtn = CCMenuItemSpriteExtra::create(loadCacheSpr, this, menu_selector(ModPopup::onLoadSavedCache));
            loadCacheBtn->setPosition({355.f, 24.f});
            m_buttonMenu->addChild(loadCacheBtn);
        }

        m_statusLabel = CCLabelBMFont::create("", "chatFont.fnt");
        m_statusLabel->setScale(0.54f);
        m_statusLabel->setPosition({cx, 46.f});
        m_mainLayer->addChild(m_statusLabel);

        if (!settings.macroPath.empty()) {
            std::string err, fmtName;
            double fps = settings.macroFPS;
            if (MacroAnalyzer::loadMacroFile(settings.macroPath, fps, settings.loadedActions, fmtName, err)) {
                settings.macroFPS = fps;
                settings.detectedFormat = fmtName;
                m_fpsInput->setString(fmt::format("{}", static_cast<int>(std::round(fps))));
                double dur = settings.loadedActions.empty() ? 0.0 : settings.loadedActions.back().time;
                m_statusLabel->setString(
                    fmt::format("[{}] {} akcji | {} FPS | czas: {:.2f}s", fmtName, settings.loadedActions.size(), static_cast<int>(std::round(fps)), dur).c_str()
                );
                m_statusLabel->setColor({115, 245, 130});
                PlaybackController::get().refreshHud();
            } else {
                m_statusLabel->setString(err.c_str());
                m_statusLabel->setColor({255, 100, 100});
            }
        }

        updateLabels();
        return true;
    }

    void updateLabels() {
        auto& settings = ModSettings::get();
        if (settings.macroPath.empty()) {
            m_macroLabel->setString("Makro: nie wybrano pliku");
        } else {
            size_t slash = settings.macroPath.find_last_of("/\\");
            std::string fileName = (slash == std::string::npos)
                ? settings.macroPath
                : settings.macroPath.substr(slash + 1);
            m_macroLabel->setString(fmt::format("Makro: {}", fileName).c_str());
        }

        size_t savedValid = 0;
        if (auto pl = PlayLayer::get()) {
            if (LevelCacheManager::hasSavedForLevel(pl, &savedValid)) {
                m_cacheInfoLabel->setString(
                    fmt::format("Zapisana analiza dla tego poziomu: {} timingow", savedValid).c_str()
                );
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
            const char* keyName = CCDirector::sharedDirector()->getKeyboardDispatcher()->keyToString(settings.toggleKey);
            m_keybindLabel->setString(fmt::format("Klawisz GUI: {}", keyName ? keyName : "INS").c_str());
            m_keybindLabel->setColor({255, 255, 255});
        }
    }

    void onPresetFPS(CCObject* sender) {
        int fps = sender->getTag();
        m_fpsInput->setString(std::to_string(fps));
        auto& settings = ModSettings::get();
        settings.macroFPS = static_cast<double>(fps);
        if (!settings.macroPath.empty()) {
            std::string err, fmtName;
            MacroAnalyzer::loadMacroFile(settings.macroPath, settings.macroFPS, settings.loadedActions, fmtName, err);
            settings.detectedFormat = fmtName;
            PlaybackController::get().refreshHud();
        }
        settings.save();
    }

    void onPickMacro(CCObject*) {
        file::FilePickOptions options;
        options.filters.push_back({
            "Makra Mega Hack",
            {"*.gdr2", "*.gdr", "*.mhr", "*.json", "*.txt", "*.*"}
        });

        Ref<ModPopup> self = this;
        async::spawn(
            file::pick(file::PickMode::OpenFile, options),
            [self](auto res) {
                if (!res.isOk()) return;
                auto picked = std::move(res).unwrap();
                if (!picked.has_value()) return;

                std::string pathStr(picked->string());
                auto& settings = ModSettings::get();
                settings.macroPath = pathStr;

                double fps = numFromString<double>(self->m_fpsInput->getString()).unwrapOr(240.0);
                if (fps <= 0.0) fps = 240.0;

                std::string err, fmtName;
                if (MacroAnalyzer::loadMacroFile(pathStr, fps, settings.loadedActions, fmtName, err)) {
                    settings.macroFPS = fps;
                    settings.detectedFormat = fmtName;
                    self->m_fpsInput->setString(fmt::format("{}", static_cast<int>(std::round(fps))));

                    settings.autoPlayMacro = true;
                    self->m_autoPlayToggle->toggle(true);

                    double dur = settings.loadedActions.empty() ? 0.0 : settings.loadedActions.back().time;
                    std::string msg = fmt::format(
                        "[{}] {} akcji | {} FPS | czas: {:.2f}s",
                        fmtName, settings.loadedActions.size(), static_cast<int>(std::round(fps)), dur
                    );
                    self->m_statusLabel->setString(msg.c_str());
                    self->m_statusLabel->setColor({115, 245, 130});
                    Notification::create(msg, NotificationIcon::Success)->show();

                    PlaybackController::get().refreshHud();
                } else {
                    self->m_statusLabel->setString(err.c_str());
                    self->m_statusLabel->setColor({255, 100, 100});
                    Notification::create(err, NotificationIcon::Error)->show();
                }

                settings.save();
                self->updateLabels();
            }
        );
    }

    void onToggleCBF(CCObject*) {
        auto& settings = ModSettings::get();
        settings.cbfEnabled = !m_cbfToggle->isToggled();
        settings.save();
        PlaybackController::get().refreshHud();
    }

    void onToggleAutoPlay(CCObject*) {
        auto& settings = ModSettings::get();
        settings.autoPlayMacro = !m_autoPlayToggle->isToggled();
        settings.save();
        PlaybackController::get().refreshHud();
    }

    void onToggleRings(CCObject*) {
        auto& settings = ModSettings::get();
        settings.showWorldRings = !m_ringsToggle->isToggled();
        settings.save();
    }

    void onToggleSounds(CCObject*) {
        auto& settings = ModSettings::get();
        settings.playClickSounds = !m_soundToggle->isToggled();
        settings.save();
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

    void onPlayMacroNow(CCObject*) {
        auto& settings = ModSettings::get();
        double fps = numFromString<double>(m_fpsInput->getString()).unwrapOr(240.0);
        if (fps <= 0.0) fps = 240.0;
        settings.macroFPS = fps;
        settings.autoPlayMacro = true;
        settings.save();

        auto pl = PlayLayer::get();
        if (!pl) {
            Notification::create("Wejdz najpierw na poziom!", NotificationIcon::Warning)->show();
            return;
        }

        if (settings.macroPath.empty()) {
            Notification::create("Najpierw wybierz plik makra!", NotificationIcon::Error)->show();
            return;
        }

        std::string err, fmtName;
        if (!MacroAnalyzer::loadMacroFile(settings.macroPath, settings.macroFPS, settings.loadedActions, fmtName, err)) {
            Notification::create(err, NotificationIcon::Error)->show();
            return;
        }
        settings.detectedFormat = fmtName;

        if (auto scene = CCDirector::sharedDirector()->getRunningScene()) {
            CCArrayExt<CCNode*> children = scene->getChildren();
            std::vector<PauseLayer*> pauseLayers;
            for (auto* child : children) {
                if (auto plPause = typeinfo_cast<PauseLayer*>(child)) {
                    pauseLayers.push_back(plPause);
                }
            }
            for (auto* p : pauseLayers) {
                p->onResume(nullptr);
            }
        }

        this->onClose(nullptr);
        pl->resetLevel();
    }

    void onLoadSavedCache(CCObject*) {
        auto pl = PlayLayer::get();
        if (!pl) return;

        if (LevelCacheManager::restoreSavedForLevel(pl)) {
            ModSettings::get().autoPlayMacro = true;
            ModSettings::get().save();
            PlaybackController::get().refreshHud();
            pl->resetLevel();
            Notification::create("Wczytano zapisana analize poziomu!", NotificationIcon::Success)->show();
            this->onClose(nullptr);
        }
    }

    void onAnalyzeMacro(CCObject*) {
        auto& settings = ModSettings::get();
        double fps = numFromString<double>(m_fpsInput->getString()).unwrapOr(240.0);
        if (fps <= 0.0) fps = 240.0;
        settings.macroFPS = fps;
        settings.save();

        auto pl = PlayLayer::get();
        if (!pl) {
            Notification::create("Wejdz najpierw na poziom, a nastepnie odpal analize!", NotificationIcon::Warning)->show();
            return;
        }

        if (settings.macroPath.empty()) {
            Notification::create("Najpierw wybierz plik makra!", NotificationIcon::Error)->show();
            return;
        }

        std::string err, fmtName;
        if (!MacroAnalyzer::loadMacroFile(settings.macroPath, settings.macroFPS, settings.loadedActions, fmtName, err)) {
            Notification::create(err, NotificationIcon::Error)->show();
            return;
        }
        settings.detectedFormat = fmtName;

        this->onClose(nullptr);

        auto fullScreen = FullScreenAnalysisLayer::create();
        fullScreen->show();
    }
};

// ============================================================================
// 9. SKRÓT KLAWISZOWY OTWIERAJĄCY GUI (INS)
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
