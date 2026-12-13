#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/CCKeyboardDispatcher.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/utils/file.hpp>
#include <fmt/format.h>

#include <algorithm>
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

struct AnalyzedClick {
    int clickIndex = 0;
    int frame = 0;
    double time = 0.0;
    double window60Hz = 0.0;
    CCPoint worldPos = {0.f, 0.f};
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
    enumKeyCodes toggleKey = KEY_Insert;

    std::vector<MacroAction> loadedActions;
    std::vector<AnalyzedClick> analyzedClicks;
    bool hasAnalysis = false;
    bool needsAnalysis = false;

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
// 2. DECODER BINARNYCH PLIKÓW .GDR (MESSAGEPACK)
// ============================================================================

class MsgPackGDRReader {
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
        for (int i = 0; i < 8; ++i) {
            out = (out << 8) | m_buf[m_pos + i];
        }
        m_pos += 8;
        return true;
    }

public:
    explicit MsgPackGDRReader(const std::vector<uint8_t>& buf) : m_buf(buf) {}

    bool readString(std::string& out) {
        uint8_t b = 0;
        if (!readU8(b)) return false;
        size_t len = 0;
        if ((b & 0xe0) == 0xa0) {
            len = b & 0x1f;
        } else if (b == 0xd9) {
            uint8_t l = 0;
            if (!readU8(l)) return false;
            len = l;
        } else if (b == 0xda) {
            uint16_t l = 0;
            if (!readU16(l)) return false;
            len = l;
        } else if (b == 0xdb) {
            uint32_t l = 0;
            if (!readU32(l)) return false;
            len = l;
        } else {
            return false;
        }
        if (m_pos + len > m_buf.size()) return false;
        out.assign(reinterpret_cast<const char*>(&m_buf[m_pos]), len);
        m_pos += len;
        return true;
    }

    bool readInt(int64_t& out) {
        uint8_t b = 0;
        if (!readU8(b)) return false;
        if (b <= 0x7f) {
            out = b;
            return true;
        }
        if (b >= 0xe0) {
            out = static_cast<int8_t>(b);
            return true;
        }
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
        if (b == 0xdc) { uint16_t c; if (!readU16(c)) return false; for (size_t i = 0; i < c; ++i) if (!skipValue()) return false; return true; }
        if (b == 0xdd) { uint32_t c; if (!readU32(c)) return false; for (size_t i = 0; i < c; ++i) if (!skipValue()) return false; return true; }
        if (b == 0xde) { uint16_t c; if (!readU16(c)) return false; for (size_t i = 0; i < c; ++i) if (!skipValue() || !skipValue()) return false; return true; }
        if (b == 0xdf) { uint32_t c; if (!readU32(c)) return false; for (size_t i = 0; i < c; ++i) if (!skipValue() || !skipValue()) return false; return true; }
        return false;
    }

    bool parseGDR(double& fps, std::vector<MacroAction>& outActions) {
        size_t mapCount = 0;
        if (!readMapHeader(mapCount)) return false;

        for (size_t i = 0; i < mapCount; ++i) {
            std::string key;
            if (!readString(key)) return false;

            if (key == "framerate" || key == "fps") {
                double f = 0.0;
                if (readNumber(f) && f > 0.0) {
                    fps = f;
                } else {
                    return false;
                }
            } else if (key == "inputs") {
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
                        if (fKey == "frame") {
                            int64_t fr = 0;
                            if (!readInt(fr)) return false;
                            act.frame = static_cast<int>(fr);
                        } else if (fKey == "down") {
                            if (!readBool(act.down)) return false;
                        } else if (fKey == "2p" || fKey == "player2") {
                            if (!readBool(act.player2)) return false;
                        } else if (fKey == "btn") {
                            if (!readInt(btn)) return false;
                        } else {
                            if (!skipValue()) return false;
                        }
                    }
                    if (btn == 1) {
                        outActions.push_back(act);
                    }
                }
            } else {
                if (!skipValue()) return false;
            }
        }

        for (auto& act : outActions) {
            act.time = static_cast<double>(act.frame) / fps;
        }
        return !outActions.empty();
    }
};

// ============================================================================
// 3. SILNIK PARSOWANIA MAKR I SYMULACJI FIZYKI (CBF / NON-CBF)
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

        // 1. Próba odczytu binarnego pliku .gdr (MessagePack)
        if ((bytes[0] & 0xf0) == 0x80 || bytes[0] == 0xde || bytes[0] == 0xdf) {
            MsgPackGDRReader reader(bytes);
            if (reader.parseGDR(fpsInOut, outActions)) {
                std::sort(outActions.begin(), outActions.end(), [](const MacroAction& a, const MacroAction& b) {
                    if (a.frame != b.frame) return a.frame < b.frame;
                    return a.down && !b.down;
                });
                return true;
            }
        }

        std::string content(bytes.begin(), bytes.end());
        size_t firstChar = content.find_first_not_of(" \t\r\n");
        if (firstChar == std::string::npos) {
            outError = "Plik makra jest pusty.";
            return false;
        }

        // 2. Obsługa wszystkich formatów JSON (GDR JSON, MegaHack, yBot, xdBot, Silicate)
        if (content[firstChar] == '{' || content[firstChar] == '[') {
            auto parsed = matjson::parse(content);
            if (!parsed.isOk()) {
                outError = "Nieobslugiwany format binarny lub bledny JSON.";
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
            } else if (root.contains("macro") && root["macro"].isArray()) {
                inputsArray = root["macro"];
            } else if (root.contains("clicks") && root["clicks"].isArray()) {
                inputsArray = root["clicks"];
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
                if (btn != 1) continue;

                MacroAction act;
                if (item.contains("frame")) act.frame = item["frame"].asInt().unwrapOr(0);
                else if (item.contains("f")) act.frame = item["f"].asInt().unwrapOr(0);
                else if (item.contains("tick")) act.frame = item["tick"].asInt().unwrapOr(0);

                if (item.contains("down")) {
                    act.down = item["down"].isBool() ? item["down"].asBool().unwrapOr(true) : (item["down"].asInt().unwrapOr(1) != 0);
                } else if (item.contains("hold")) {
                    act.down = item["hold"].isBool() ? item["hold"].asBool().unwrapOr(true) : (item["hold"].asInt().unwrapOr(1) != 0);
                } else if (item.contains("push")) {
                    act.down = item["push"].isBool() ? item["push"].asBool().unwrapOr(true) : (item["push"].asInt().unwrapOr(1) != 0);
                } else if (item.contains("pressed")) {
                    act.down = item["pressed"].isBool() ? item["pressed"].asBool().unwrapOr(true) : (item["pressed"].asInt().unwrapOr(1) != 0);
                }

                if (item.contains("player2")) {
                    act.player2 = item["player2"].isBool() ? item["player2"].asBool().unwrapOr(false) : (item["player2"].asInt().unwrapOr(0) != 0);
                } else if (item.contains("2p")) {
                    act.player2 = item["2p"].isBool() ? item["2p"].asBool().unwrapOr(false) : (item["2p"].asInt().unwrapOr(0) != 0);
                } else if (item.contains("p2")) {
                    act.player2 = item["p2"].isBool() ? item["p2"].asBool().unwrapOr(false) : (item["p2"].asInt().unwrapOr(0) != 0);
                }

                act.time = static_cast<double>(act.frame) / fpsInOut;
                outActions.push_back(act);
            }
        } else {
            // 3. Obsługa plików tekstowych .txt ("frame hold [p2]" lub pojedyncze klatki)
            std::istringstream stream(content);
            std::string line;
            bool firstLineChecked = false;

            while (std::getline(stream, line)) {
                if (line.empty() || line[0] == '#') continue;
                std::istringstream ls(line);
                int frame = 0;
                int hold = -1;
                int p2 = 0;
                if (ls >> frame) {
                    if (!(ls >> hold)) {
                        // Jeśli pierwsza linia ma tylko jedną liczbę i potem są kolejne linie z 2 liczbami, może to być FPS
                        if (!firstLineChecked && (frame == 60 || frame == 144 || frame == 240 || frame == 360 || frame == 720)) {
                            firstLineChecked = true;
                            continue;
                        }
                        // Pojedyncza klatka kliknięcia -> generujemy wciśnięcie i puszczenie po 1 klatce
                        MacroAction pressAct{frame, static_cast<double>(frame) / fpsInOut, true, false};
                        MacroAction releaseAct{frame + 1, static_cast<double>(frame + 1) / fpsInOut, false, false};
                        outActions.push_back(pressAct);
                        outActions.push_back(releaseAct);
                    } else {
                        ls >> p2;
                        MacroAction act;
                        act.frame = frame;
                        act.down = (hold != 0);
                        act.player2 = (p2 != 0);
                        act.time = static_cast<double>(frame) / fpsInOut;
                        outActions.push_back(act);
                    }
                    firstLineChecked = true;
                }
            }
        }

        if (outActions.empty()) {
            outError = "Nie znaleziono zadnych klikniec w pliku makra.";
            return false;
        }

        std::sort(outActions.begin(), outActions.end(), [](const MacroAction& a, const MacroAction& b) {
            if (a.frame != b.frame) return a.frame < b.frame;
            return a.down && !b.down;
        });

        return true;
    }

    static bool simulateShiftedClick(
        PlayLayer* playLayer,
        const std::vector<MacroAction>& baseActions,
        size_t targetActionIdx,
        double shiftedTime,
        double evalEndTime
    ) {
        std::vector<MacroAction> testActions = baseActions;
        testActions[targetActionIdx].time = std::max(0.0, shiftedTime);

        for (size_t i = targetActionIdx + 1; i < testActions.size(); ++i) {
            if (testActions[i].player2 == testActions[targetActionIdx].player2 && !testActions[i].down) {
                if (testActions[i].time <= testActions[targetActionIdx].time) {
                    testActions[i].time = testActions[targetActionIdx].time + (1.0 / 240.0);
                }
                break;
            }
        }

        std::sort(testActions.begin(), testActions.end(), [](const MacroAction& a, const MacroAction& b) {
            return a.time < b.time;
        });

        playLayer->resetLevel();

        constexpr double baseStep = 1.0 / 240.0;
        double simTime = 0.0;
        size_t actionCursor = 0;

        while (simTime < evalEndTime) {
            double nextTarget = std::min(evalEndTime, simTime + baseStep);
            if (actionCursor < testActions.size() && testActions[actionCursor].time < nextTarget) {
                nextTarget = std::max(simTime, testActions[actionCursor].time);
            }

            double stepDt = nextTarget - simTime;
            if (stepDt > 1e-7) {
                playLayer->update(static_cast<float>(stepDt));
                simTime = nextTarget;
            }

            if (isPlayerDead(playLayer)) return false;
            if (playLayer->m_hasCompletedLevel) return true;

            while (actionCursor < testActions.size() && testActions[actionCursor].time <= simTime + 1e-7) {
                const auto& act = testActions[actionCursor];
                PlayerObject* player = act.player2 ? playLayer->m_player2 : playLayer->m_player1;
                if (player) {
                    if (act.down) player->pushButton(PlayerButton::Jump);
                    else player->releaseButton(PlayerButton::Jump);
                }
                ++actionCursor;
            }
        }

        return !isPlayerDead(playLayer);
    }

    static std::vector<AnalyzedClick> analyzeLevel(
        PlayLayer* playLayer,
        const std::vector<MacroAction>& actions,
        double macroFPS,
        bool cbfEnabled
    ) {
        std::vector<AnalyzedClick> results;
        if (!playLayer || !playLayer->m_player1 || actions.empty()) return results;

        if (macroFPS <= 0.0) macroFPS = 240.0;

        std::vector<size_t> clickIndices;
        for (size_t i = 0; i < actions.size(); ++i) {
            if (actions[i].down) {
                clickIndices.push_back(i);
            }
        }

        // 1. Szybki przebieg bazowy w celu pobrania dokładnych współrzędnych każdego kliknięcia
        playLayer->resetLevel();
        constexpr double baseStep = 1.0 / 240.0;
        double maxTime = actions.back().time + 0.6;
        double simTime = 0.0;
        size_t cursor = 0;
        int clickCounter = 0;

        while (simTime < maxTime) {
            double nextTarget = std::min(maxTime, simTime + baseStep);
            if (cursor < actions.size() && actions[cursor].time < nextTarget) {
                nextTarget = std::max(simTime, actions[cursor].time);
            }

            double stepDt = nextTarget - simTime;
            if (stepDt > 1e-7) {
                playLayer->update(static_cast<float>(stepDt));
                simTime = nextTarget;
            }

            if (isPlayerDead(playLayer) || playLayer->m_hasCompletedLevel) break;

            while (cursor < actions.size() && actions[cursor].time <= simTime + 1e-7) {
                const auto& act = actions[cursor];
                PlayerObject* player = act.player2 ? playLayer->m_player2 : playLayer->m_player1;
                if (player) {
                    if (act.down) {
                        AnalyzedClick ac;
                        ac.clickIndex = clickCounter++;
                        ac.frame = act.frame;
                        ac.time = act.time;
                        ac.worldPos = player->getPosition();
                        ac.valid = true;
                        results.push_back(ac);

                        player->pushButton(PlayerButton::Jump);
                    } else {
                        player->releaseButton(PlayerButton::Jump);
                    }
                }
                ++cursor;
            }
        }

        // 2. Wyznaczenie szerokości okna czasowego (frame window) dla każdego kliknięcia
        const double maxWindowSec = 12.5 / 60.0;

        for (size_t k = 0; k < results.size() && k < clickIndices.size(); ++k) {
            size_t actIdx = clickIndices[k];
            double baseTime = actions[actIdx].time;
            double nextClickTime = (k + 1 < results.size()) ? results[k + 1].time : (baseTime + 0.45);
            double evalEndTime = std::min(maxTime, std::max(baseTime + 0.40, nextClickTime + 0.15));

            if (cbfEnabled) {
                double lowEarly = std::max(0.0, baseTime - maxWindowSec);
                double highEarly = baseTime;
                for (int iter = 0; iter < 10; ++iter) {
                    double mid = 0.5 * (lowEarly + highEarly);
                    if (simulateShiftedClick(playLayer, actions, actIdx, mid, evalEndTime)) {
                        highEarly = mid;
                    } else {
                        lowEarly = mid;
                    }
                }
                double earliestTime = highEarly;

                double lowLate = baseTime;
                double highLate = baseTime + maxWindowSec;
                for (int iter = 0; iter < 10; ++iter) {
                    double mid = 0.5 * (lowLate + highLate);
                    if (simulateShiftedClick(playLayer, actions, actIdx, mid, evalEndTime)) {
                        lowLate = mid;
                    } else {
                        highLate = mid;
                    }
                }
                double latestTime = lowLate;

                double rawWindow60 = (latestTime - earliestTime) * 60.0;
                if (rawWindow60 < 0.01) rawWindow60 = 0.01;
                results[k].window60Hz = std::round(rawWindow60 * 100.0) / 100.0;
            } else {
                double tickDt = 1.0 / macroFPS;
                int maxTicks = static_cast<int>(std::ceil(maxWindowSec / tickDt));
                int validTicks = 1;

                for (int step = 1; step <= maxTicks; ++step) {
                    double tTest = baseTime - step * tickDt;
                    if (tTest < 0.0) break;
                    if (simulateShiftedClick(playLayer, actions, actIdx, tTest, evalEndTime)) {
                        validTicks++;
                    } else {
                        break;
                    }
                }

                for (int step = 1; step <= maxTicks; ++step) {
                    double tTest = baseTime + step * tickDt;
                    if (simulateShiftedClick(playLayer, actions, actIdx, tTest, evalEndTime)) {
                        validTicks++;
                    } else {
                        break;
                    }
                }

                double frames60 = static_cast<double>(validTicks) * (60.0 / macroFPS);
                results[k].window60Hz = std::max(1.0, std::round(frames60));
            }
        }

        playLayer->resetLevel();
        return results;
    }
};

// ============================================================================
// 4. PASEK ZAKRESÓW TRUDNOŚCI W PRAWYM GÓRNYM ROGU (HUD)
// ============================================================================

class CounterHUD : public CCNode {
private:
    bool m_currentCBF = true;
    std::vector<TierDefinition> m_tiers;
    std::vector<int> m_counts;
    std::vector<CCLabelBMFont*> m_nameLabels;
    std::vector<CCLabelBMFont*> m_countLabels;
    std::vector<CCSprite*> m_glowSprites;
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
    }

    void registerClick(double window60Hz) {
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
// 5. OKNO KONFIGURACJI GUI (OTWIERANE POD KLAWISZEM INS)
// ============================================================================

class ModPopup : public Popup {
private:
    TextInput* m_fpsInput = nullptr;
    CCLabelBMFont* m_macroLabel = nullptr;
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
        if (!Popup::init(415.f, 295.f)) return false;

        this->setTitle("Frame Window Counter");
        this->setKeypadEnabled(true);

        auto& settings = ModSettings::get();
        auto winSize = m_mainLayer->getContentSize();
        float cx = winSize.width / 2.f;

        // 1. Wybór pliku makra
        m_macroLabel = CCLabelBMFont::create("Makro: brak", "goldFont.fnt");
        m_macroLabel->setScale(0.45f);
        m_macroLabel->setPosition({cx - 58.f, winSize.height - 52.f});
        m_mainLayer->addChild(m_macroLabel);

        auto pickSpr = ButtonSprite::create("Wybierz Makro", "goldFont.fnt", "GJ_button_01.png", 0.65f);
        auto pickBtn = CCMenuItemSpriteExtra::create(pickSpr, this, menu_selector(ModPopup::onPickMacro));
        pickBtn->setPosition({cx + 120.f, winSize.height - 52.f});
        m_buttonMenu->addChild(pickBtn);

        // 2. FPS makra + szybkie presety: 60, 144, 240, 360, 720
        auto fpsTitle = CCLabelBMFont::create("FPS:", "bigFont.fnt");
        fpsTitle->setScale(0.42f);
        fpsTitle->setAnchorPoint({0.f, 0.5f});
        fpsTitle->setPosition({22.f, winSize.height - 88.f});
        m_mainLayer->addChild(fpsTitle);

        m_fpsInput = TextInput::create(58.f, "240");
        m_fpsInput->setCommonFilter(CommonFilter::Float);
        m_fpsInput->setString(fmt::format("{}", static_cast<int>(settings.macroFPS)));
        m_fpsInput->setPosition({98.f, winSize.height - 88.f});
        m_mainLayer->addChild(m_fpsInput);

        int presets[] = {60, 144, 240, 360, 720};
        for (int i = 0; i < 5; ++i) {
            auto pSpr = ButtonSprite::create(std::to_string(presets[i]).c_str(), "bigFont.fnt", "GJ_button_04.png", 0.42f);
            auto pBtn = CCMenuItemSpriteExtra::create(pSpr, this, menu_selector(ModPopup::onPresetFPS));
            pBtn->setTag(presets[i]);
            pBtn->setPosition({158.f + i * 54.f, winSize.height - 88.f});
            m_buttonMenu->addChild(pBtn);
        }

        // 3. Przełącznik CBF
        m_cbfToggle = CCMenuItemToggler::createWithStandardSprites(
            this, menu_selector(ModPopup::onToggleCBF), 0.70f
        );
        m_cbfToggle->toggle(settings.cbfEnabled);
        m_cbfToggle->setPosition({38.f, winSize.height - 124.f});
        m_buttonMenu->addChild(m_cbfToggle);

        auto cbfLbl = CCLabelBMFont::create("Tryb CBF (dokladnosc do 0.01 klatki)", "bigFont.fnt");
        cbfLbl->setScale(0.36f);
        cbfLbl->setAnchorPoint({0.f, 0.5f});
        cbfLbl->setPosition({60.f, winSize.height - 124.f});
        m_mainLayer->addChild(cbfLbl);

        // 4. Auto-Play makra
        m_autoPlayToggle = CCMenuItemToggler::createWithStandardSprites(
            this, menu_selector(ModPopup::onToggleAutoPlay), 0.70f
        );
        m_autoPlayToggle->toggle(settings.autoPlayMacro);
        m_autoPlayToggle->setPosition({38.f, winSize.height - 152.f});
        m_buttonMenu->addChild(m_autoPlayToggle);

        auto autoLbl = CCLabelBMFont::create("Odtwarzaj makro automatycznie w grze", "bigFont.fnt");
        autoLbl->setScale(0.36f);
        autoLbl->setAnchorPoint({0.f, 0.5f});
        autoLbl->setPosition({60.f, winSize.height - 152.f});
        m_mainLayer->addChild(autoLbl);

        // 5. Okręgi w świecie poziomu
        m_ringsToggle = CCMenuItemToggler::createWithStandardSprites(
            this, menu_selector(ModPopup::onToggleRings), 0.70f
        );
        m_ringsToggle->toggle(settings.showWorldRings);
        m_ringsToggle->setPosition({38.f, winSize.height - 180.f});
        m_buttonMenu->addChild(m_ringsToggle);

        auto ringsLbl = CCLabelBMFont::create("Pokazuj okregi i wartosc klikniecia na ekranie", "bigFont.fnt");
        ringsLbl->setScale(0.36f);
        ringsLbl->setAnchorPoint({0.f, 0.5f});
        ringsLbl->setPosition({60.f, winSize.height - 180.f});
        m_mainLayer->addChild(ringsLbl);

        // 6. Dźwięki kliknięć (styl nan_gd)
        m_soundToggle = CCMenuItemToggler::createWithStandardSprites(
            this, menu_selector(ModPopup::onToggleSounds), 0.70f
        );
        m_soundToggle->toggle(settings.playClickSounds);
        m_soundToggle->setPosition({38.f, winSize.height - 208.f});
        m_buttonMenu->addChild(m_soundToggle);

        auto soundLbl = CCLabelBMFont::create("Dzwieki przy kolkach framow (nan_gd)", "bigFont.fnt");
        soundLbl->setScale(0.36f);
        soundLbl->setAnchorPoint({0.f, 0.5f});
        soundLbl->setPosition({60.f, winSize.height - 208.f});
        m_mainLayer->addChild(soundLbl);

        // 7. Klawisz otwierania GUI
        m_keybindLabel = CCLabelBMFont::create("Klawisz GUI: INSERT", "bigFont.fnt");
        m_keybindLabel->setScale(0.38f);
        m_keybindLabel->setAnchorPoint({0.f, 0.5f});
        m_keybindLabel->setPosition({24.f, 56.f});
        m_mainLayer->addChild(m_keybindLabel);

        auto keySpr = ButtonSprite::create("Zmien klawisz", "goldFont.fnt", "GJ_button_05.png", 0.55f);
        auto keyBtn = CCMenuItemSpriteExtra::create(keySpr, this, menu_selector(ModPopup::onChangeKeybind));
        keyBtn->setPosition({320.f, 56.f});
        m_buttonMenu->addChild(keyBtn);

        // 8. Przycisk analizy
        auto analyzeSpr = ButtonSprite::create("Analizuj i Odpal Makro", "goldFont.fnt", "GJ_button_01.png", 0.75f);
        auto analyzeBtn = CCMenuItemSpriteExtra::create(analyzeSpr, this, menu_selector(ModPopup::onAnalyzeMacro));
        analyzeBtn->setPosition({cx, 24.f});
        m_buttonMenu->addChild(analyzeBtn);

        m_statusLabel = CCLabelBMFont::create("", "chatFont.fnt");
        m_statusLabel->setScale(0.55f);
        m_statusLabel->setPosition({cx, 41.f});
        m_mainLayer->addChild(m_statusLabel);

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
            std::string err;
            MacroAnalyzer::loadMacroFile(settings.macroPath, settings.macroFPS, settings.loadedActions, err);
            settings.needsAnalysis = true;
        }
        settings.save();
    }

    void onPickMacro(CCObject*) {
        file::FilePickOptions options;
        options.filters.push_back({
            "Pliki Makr GD",
            {"*.gdr", "*.json", "*.txt", "*.*"}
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

                std::string err;
                if (MacroAnalyzer::loadMacroFile(pathStr, fps, settings.loadedActions, err)) {
                    settings.macroFPS = fps;
                    self->m_fpsInput->setString(fmt::format("{}", static_cast<int>(fps)));

                    // Automatycznie włączamy odtwarzanie makra po jego wybraniu
                    settings.autoPlayMacro = true;
                    self->m_autoPlayToggle->toggle(true);
                    settings.hasAnalysis = false;
                    settings.needsAnalysis = true;

                    size_t clickCount = 0;
                    for (const auto& a : settings.loadedActions) if (a.down) clickCount++;

                    self->m_statusLabel->setString(
                        fmt::format("Wczytano {} klikniec ({} FPS)!", clickCount, static_cast<int>(fps)).c_str()
                    );
                    self->m_statusLabel->setColor({115, 245, 130});
                } else {
                    self->m_statusLabel->setString(err.c_str());
                    self->m_statusLabel->setColor({255, 100, 100});
                }

                settings.save();
                self->updateLabels();
            }
        );
    }

    void onToggleCBF(CCObject*) {
        auto& settings = ModSettings::get();
        settings.cbfEnabled = !m_cbfToggle->isToggled();
        settings.hasAnalysis = false;
        settings.needsAnalysis = !settings.loadedActions.empty();
        settings.save();

        if (auto pl = PlayLayer::get()) {
            if (auto hud = typeinfo_cast<CounterHUD*>(pl->getChildByID("frame-window-hud"))) {
                hud->rebuildLayout(settings.cbfEnabled);
            }
        }
    }

    void onToggleAutoPlay(CCObject*) {
        auto& settings = ModSettings::get();
        settings.autoPlayMacro = !m_autoPlayToggle->isToggled();
        settings.save();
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

    void onAnalyzeMacro(CCObject*) {
        auto& settings = ModSettings::get();
        double fps = numFromString<double>(m_fpsInput->getString()).unwrapOr(240.0);
        if (fps <= 0.0) fps = 240.0;
        settings.macroFPS = fps;
        settings.save();

        if (settings.macroPath.empty()) {
            Notification::create("Najpierw wybierz plik makra!", NotificationIcon::Error)->show();
            return;
        }

        std::string err;
        if (!MacroAnalyzer::loadMacroFile(settings.macroPath, settings.macroFPS, settings.loadedActions, err)) {
            Notification::create(err, NotificationIcon::Error)->show();
            return;
        }

        settings.needsAnalysis = true;

        if (auto pl = PlayLayer::get()) {
            // Jeśli jesteśmy już na poziomie, wyzwalamy bezpieczną analizę w kolejnej klatce update()
            Notification::create("Analizuje makro na poziomie...", NotificationIcon::Info)->show();
        } else {
            Notification::create("Makro gotowe! Wejdz na poziom, a uruchomi sie automatycznie.", NotificationIcon::Success)->show();
        }

        this->onClose(nullptr);
    }
};

// ============================================================================
// 6. RYSOWANIE OKRĘGÓW, DŹWIĘKI NAN_GD I HOOKI PLAYLAYER
// ============================================================================

static void playNanGDClickSound(double window60Hz, bool cbfEnabled) {
    if (!ModSettings::get().playClickSounds) return;

    auto engine = FMODAudioEngine::sharedEngine();
    if (!engine) return;

    double val = cbfEnabled ? window60Hz : std::round(window60Hz);

    if (val <= 1.0001) {
        // Frame perfect (0-1 / 1) - wyrazisty dźwięk kryształu
        engine->playEffect("crystal01.ogg", 1.15f, 1.0f, 1.0f);
    } else if (val <= 2.0001) {
        // Bardzo trudny click (1-2 / 2) - złoty dźwięk
        engine->playEffect("gold01.ogg", 1.05f, 1.0f, 0.90f);
    } else if (val <= 4.0001) {
        // Średnio-trudny click (2-4 / 3-4) - wysoki tick licznika
        engine->playEffect("counter003.ogg", 1.30f, 1.0f, 0.70f);
    } else {
        // Łatwiejszy click (> 4) - subtelny tick licznika
        engine->playEffect("counter003.ogg", 1.00f, 1.0f, 0.40f);
    }
}

static void spawnClickIndicator(CCNode* parentLayer, CCPoint pos, double window60Hz, bool cbfEnabled) {
    if (!parentLayer) return;

    ccColor3B color = ModSettings::getColorForWindow(window60Hz, cbfEnabled);
    auto container = CCNode::create();
    container->setPosition(pos);
    container->setZOrder(500);

    auto drawNode = CCDrawNode::create();
    constexpr int segments = 48;
    constexpr float radius = 15.5f;
    constexpr float pi = 3.14159265358979323846f;

    ccColor4F blackBorder = {0.f, 0.f, 0.f, 1.f};
    ccColor4F innerColor = {color.r / 255.f, color.g / 255.f, color.b / 255.f, 1.f};

    for (int i = 0; i < segments; ++i) {
        float a1 = (2.f * pi * i) / segments;
        float a2 = (2.f * pi * (i + 1)) / segments;
        CCPoint p1 = {std::cos(a1) * radius, std::sin(a1) * radius};
        CCPoint p2 = {std::cos(a2) * radius, std::sin(a2) * radius};

        drawNode->drawSegment(p1, p2, 3.6f, blackBorder);
        drawNode->drawSegment(p1, p2, 2.1f, innerColor);
    }
    container->addChild(drawNode, 1);

    std::string text = cbfEnabled
        ? fmt::format("{:.2f}", window60Hz)
        : fmt::format("{}", static_cast<int>(std::round(window60Hz)));

    auto label = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
    label->setAnchorPoint({1.f, 0.5f});
    label->setPosition({-22.f, 0.f});
    label->setScale(0.45f);
    label->setColor(color);
    container->addChild(label, 2);

    container->setScale(0.75f);
    container->runAction(CCSequence::create(
        CCEaseBackOut::create(CCScaleTo::create(0.14f, 1.0f)),
        CCDelayTime::create(2.0f),
        CCCallFunc::create(container, callfunc_selector(CCNode::removeFromParent)),
        nullptr
    ));

    parentLayer->addChild(container);
}

class $modify(FWCPlayLayer, PlayLayer) {
    struct Fields {
        CounterHUD* m_hud = nullptr;
        CCNode* m_worldOverlay = nullptr;
        double m_runTime = 0.0;
        size_t m_macroCursor = 0;
        size_t m_clickCursor = 0;
        bool m_isAnalyzing = false;
        bool m_levelReady = false;
    };

    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) return false;

        ModSettings::get().loadFromSaved();

        auto hud = CounterHUD::create();
        hud->setID("frame-window-hud");
        this->addChild(hud);
        m_fields->m_hud = hud;

        auto overlay = CCNode::create();
        overlay->setID("frame-window-world-overlay");
        overlay->setZOrder(999);
        if (m_objectLayer) {
            m_objectLayer->addChild(overlay);
        }
        m_fields->m_worldOverlay = overlay;

        auto& settings = ModSettings::get();
        if (!settings.macroPath.empty()) {
            std::string err;
            if (MacroAnalyzer::loadMacroFile(settings.macroPath, settings.macroFPS, settings.loadedActions, err)) {
                settings.needsAnalysis = true;
            }
        }

        return true;
    }

    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        m_fields->m_levelReady = true;
    }

    void resetLevel() {
        PlayLayer::resetLevel();

        if (m_fields->m_isAnalyzing) return;

        m_fields->m_runTime = 0.0;
        m_fields->m_macroCursor = 0;
        m_fields->m_clickCursor = 0;

        for (auto& click : ModSettings::get().analyzedClicks) {
            click.triggered = false;
        }

        if (m_fields->m_hud) {
            m_fields->m_hud->resetCounts();
        }
        if (m_fields->m_worldOverlay) {
            m_fields->m_worldOverlay->removeAllChildren();
        }
    }

    void update(float dt) {
        if (m_fields->m_isAnalyzing) {
            PlayLayer::update(dt);
            return;
        }

        auto& settings = ModSettings::get();

        // Bezpieczne wykonanie analizy dopiero po pełnym załadowaniu poziomu
        if (m_fields->m_levelReady && settings.needsAnalysis && !settings.loadedActions.empty() && m_player1) {
            settings.needsAnalysis = false;
            m_fields->m_isAnalyzing = true;

            settings.analyzedClicks = MacroAnalyzer::analyzeLevel(
                this,
                settings.loadedActions,
                settings.macroFPS,
                settings.cbfEnabled
            );
            settings.hasAnalysis = !settings.analyzedClicks.empty();

            m_fields->m_isAnalyzing = false;

            if (m_fields->m_hud) {
                m_fields->m_hud->rebuildLayout(settings.cbfEnabled);
            }

            // Resetujemy poziom po analizie, aby makro ruszyło od 0.00s
            this->resetLevel();
            return;
        }

        bool dead = (m_player1 && m_player1->m_isDead) || (m_player2 && m_player2->m_isDead);
        if (dead || m_hasCompletedLevel) {
            PlayLayer::update(dt);
            return;
        }

        // Odtwarzanie makra z precyzyjnym dzieleniem klatki (sub-stepping), aby żaden klik nie przepadł
        if (settings.autoPlayMacro && !settings.loadedActions.empty()) {
            double frameEndTime = m_fields->m_runTime + static_cast<double>(dt);

            while (m_fields->m_macroCursor < settings.loadedActions.size() &&
                   settings.loadedActions[m_fields->m_macroCursor].time <= frameEndTime + 1e-7) {
                const auto& act = settings.loadedActions[m_fields->m_macroCursor];
                double targetTime = std::max(m_fields->m_runTime, act.time);
                double subDt = targetTime - m_fields->m_runTime;

                if (subDt > 1e-7) {
                    PlayLayer::update(static_cast<float>(subDt));
                    m_fields->m_runTime = targetTime;
                    if ((m_player1 && m_player1->m_isDead) || (m_player2 && m_player2->m_isDead)) {
                        return;
                    }
                }

                PlayerObject* p = act.player2 ? m_player2 : m_player1;
                if (p) {
                    if (act.down) p->pushButton(PlayerButton::Jump);
                    else p->releaseButton(PlayerButton::Jump);
                }

                m_fields->m_macroCursor++;
            }

            double remainingDt = frameEndTime - m_fields->m_runTime;
            if (remainingDt > 1e-7) {
                PlayLayer::update(static_cast<float>(remainingDt));
            }
            m_fields->m_runTime = frameEndTime;
        } else {
            PlayLayer::update(dt);
            m_fields->m_runTime += static_cast<double>(dt);
        }

        // Wyświetlanie kółek trudności, dźwięków nan_gd oraz aktualizacja licznika w prawym górnym rogu
        if (settings.hasAnalysis && !settings.analyzedClicks.empty()) {
            double t = m_fields->m_runTime;
            while (m_fields->m_clickCursor < settings.analyzedClicks.size() &&
                   settings.analyzedClicks[m_fields->m_clickCursor].time <= t + 1e-7) {
                auto& click = settings.analyzedClicks[m_fields->m_clickCursor];
                if (!click.triggered && click.valid) {
                    click.triggered = true;

                    if (m_fields->m_hud) {
                        m_fields->m_hud->registerClick(click.window60Hz);
                    }

                    playNanGDClickSound(click.window60Hz, settings.cbfEnabled);

                    if (settings.showWorldRings && m_fields->m_worldOverlay) {
                        CCPoint renderPos = m_player1 ? m_player1->getPosition() : click.worldPos;
                        spawnClickIndicator(
                            m_fields->m_worldOverlay,
                            renderPos,
                            click.window60Hz,
                            settings.cbfEnabled
                        );
                    }
                }
                m_fields->m_clickCursor++;
            }
        }
    }
};

class $modify(FWCKeyboardDispatcher, CCKeyboardDispatcher) {
    bool dispatchKeyboardMSG(enumKeyCodes key, bool isKeyDown, bool isKeyRepeat, double timestamp) {
        if (isKeyDown && !isKeyRepeat && key == ModSettings::get().toggleKey) {
            auto scene = CCDirector::sharedDirector()->getRunningScene();
            if (scene && !scene->getChildByID("fwc-settings-popup")) {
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
