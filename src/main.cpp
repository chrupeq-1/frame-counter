#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/CCKeyboardDispatcher.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/utils/file.hpp>
#include <fmt/format.h>

#include <algorithm>
#include <cmath>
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
    bool autoPlayMacro = false;
    bool showWorldRings = true;
    std::string macroPath = "";
    enumKeyCodes toggleKey = KEY_Insert;

    std::vector<MacroAction> loadedActions;
    std::vector<AnalyzedClick> analyzedClicks;
    bool hasAnalysis = false;

    static ModSettings& get() {
        static ModSettings instance;
        return instance;
    }

    void loadFromSaved() {
        auto mod = Mod::get();
        cbfEnabled = mod->getSavedValue<bool>("cbf-enabled", true);
        macroFPS = mod->getSavedValue<double>("macro-fps", 240.0);
        autoPlayMacro = mod->getSavedValue<bool>("auto-play", false);
        showWorldRings = mod->getSavedValue<bool>("show-rings", true);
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
// 2. SILNIK PARSOWANIA MAKR I SYMULACJI FIZYKI (CBF / NON-CBF)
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
        double fps,
        std::vector<MacroAction>& outActions,
        std::string& outError
    ) {
        outActions.clear();
        if (fps <= 0.0) fps = 240.0;

        std::ifstream file(path);
        if (!file.is_open()) {
            outError = "Nie udalo sie otworzyc pliku makra.";
            return false;
        }

        std::stringstream buffer;
        buffer << file.rdbuf();
        std::string content = buffer.str();

        size_t firstChar = content.find_first_not_of(" \t\r\n");
        if (firstChar == std::string::npos) {
            outError = "Plik makra jest pusty.";
            return false;
        }

        if (content[firstChar] == '{' || content[firstChar] == '[') {
            auto parsed = matjson::parse(content);
            if (!parsed.isOk()) {
                outError = "Blad parsowania JSON makra.";
                return false;
            }

            auto root = std::move(parsed).unwrap();
            matjson::Value inputsArray;

            if (root.isArray()) {
                inputsArray = root;
            } else if (root.contains("inputs") && root["inputs"].isArray()) {
                inputsArray = root["inputs"];
            } else if (root.contains("actions") && root["actions"].isArray()) {
                inputsArray = root["actions"];
            } else if (root.contains("macro") && root["macro"].isArray()) {
                inputsArray = root["macro"];
            } else {
                outError = "Nieznana struktura JSON (brak tablicy inputs/actions).";
                return false;
            }

            auto arrRes = inputsArray.asArray();
            if (!arrRes.isOk()) {
                outError = "Nieprawidlowy format tablicy akcji w JSON.";
                return false;
            }

            for (const auto& item : std::move(arrRes).unwrap()) {
                MacroAction act;
                if (item.contains("frame")) {
                    act.frame = item["frame"].asInt().unwrapOr(0);
                } else if (item.contains("f")) {
                    act.frame = item["f"].asInt().unwrapOr(0);
                }

                if (item.contains("down")) {
                    act.down = item["down"].asBool().unwrapOr(true);
                } else if (item.contains("hold")) {
                    act.down = item["hold"].asBool().unwrapOr(true);
                } else if (item.contains("push")) {
                    act.down = item["push"].asBool().unwrapOr(true);
                }

                if (item.contains("player2")) {
                    act.player2 = item["player2"].asBool().unwrapOr(false);
                } else if (item.contains("p2")) {
                    act.player2 = item["p2"].asBool().unwrapOr(false);
                }

                act.time = static_cast<double>(act.frame) / fps;
                outActions.push_back(act);
            }
        } else {
            std::istringstream stream(content);
            std::string line;
            while (std::getline(stream, line)) {
                if (line.empty() || line[0] == '#') continue;
                std::istringstream ls(line);
                int frame = 0;
                int hold = 1;
                int p2 = 0;
                if (ls >> frame) {
                    ls >> hold;
                    ls >> p2;
                    MacroAction act;
                    act.frame = frame;
                    act.down = (hold != 0);
                    act.player2 = (p2 != 0);
                    act.time = static_cast<double>(frame) / fps;
                    outActions.push_back(act);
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
        double evalEndTime,
        double simStepDt
    ) {
        std::vector<MacroAction> testActions = baseActions;
        testActions[targetActionIdx].time = std::max(0.0, shiftedTime);

        for (size_t i = targetActionIdx + 1; i < testActions.size(); ++i) {
            if (testActions[i].player2 == testActions[targetActionIdx].player2 && !testActions[i].down) {
                if (testActions[i].time <= testActions[targetActionIdx].time) {
                    testActions[i].time = testActions[targetActionIdx].time + simStepDt;
                }
                break;
            }
        }

        std::sort(testActions.begin(), testActions.end(), [](const MacroAction& a, const MacroAction& b) {
            return a.time < b.time;
        });

        playLayer->resetLevel();

        double simTime = 0.0;
        size_t actionCursor = 0;

        while (simTime <= evalEndTime) {
            while (actionCursor < testActions.size() && testActions[actionCursor].time <= simTime + 1e-7) {
                const auto& act = testActions[actionCursor];
                PlayerObject* player = act.player2 ? playLayer->m_player2 : playLayer->m_player1;
                if (player) {
                    if (act.down) {
                        player->pushButton(PlayerButton::Jump);
                    } else {
                        player->releaseButton(PlayerButton::Jump);
                    }
                }
                ++actionCursor;
            }

            playLayer->update(static_cast<float>(simStepDt));

            if (isPlayerDead(playLayer)) {
                return false;
            }
            if (playLayer->m_hasCompletedLevel) {
                return true;
            }

            simTime += simStepDt;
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
        if (!playLayer || actions.empty()) return results;

        if (macroFPS <= 0.0) macroFPS = 240.0;
        double simStepDt = cbfEnabled ? std::min(1.0 / macroFPS, 1.0 / 960.0) : (1.0 / macroFPS);

        std::vector<size_t> clickIndices;
        for (size_t i = 0; i < actions.size(); ++i) {
            if (actions[i].down) {
                clickIndices.push_back(i);
            }
        }

        playLayer->resetLevel();
        double maxTime = actions.back().time + 1.0;
        double simTime = 0.0;
        size_t cursor = 0;
        int clickCounter = 0;

        while (simTime <= maxTime) {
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

            playLayer->update(static_cast<float>(simStepDt));
            if (isPlayerDead(playLayer) || playLayer->m_hasCompletedLevel) break;
            simTime += simStepDt;
        }

        const double maxWindowSec = 12.5 / 60.0;

        for (size_t k = 0; k < results.size() && k < clickIndices.size(); ++k) {
            size_t actIdx = clickIndices[k];
            double baseTime = actions[actIdx].time;

            double nextClickTime = (k + 1 < results.size()) ? results[k + 1].time : (baseTime + 0.85);
            double evalEndTime = std::max(baseTime + 0.65, nextClickTime + 0.25);

            if (cbfEnabled) {
                double lowEarly = std::max(0.0, baseTime - maxWindowSec);
                double highEarly = baseTime;
                for (int iter = 0; iter < 13; ++iter) {
                    double mid = 0.5 * (lowEarly + highEarly);
                    if (simulateShiftedClick(playLayer, actions, actIdx, mid, evalEndTime, simStepDt)) {
                        highEarly = mid;
                    } else {
                        lowEarly = mid;
                    }
                }
                double earliestTime = highEarly;

                double lowLate = baseTime;
                double highLate = baseTime + maxWindowSec;
                for (int iter = 0; iter < 13; ++iter) {
                    double mid = 0.5 * (lowLate + highLate);
                    if (simulateShiftedClick(playLayer, actions, actIdx, mid, evalEndTime, simStepDt)) {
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
                    if (simulateShiftedClick(playLayer, actions, actIdx, tTest, evalEndTime, tickDt)) {
                        validTicks++;
                    } else {
                        break;
                    }
                }

                for (int step = 1; step <= maxTicks; ++step) {
                    double tTest = baseTime + step * tickDt;
                    if (simulateShiftedClick(playLayer, actions, actIdx, tTest, evalEndTime, tickDt)) {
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
// 3. PASEK ZAKRESÓW TRUDNOŚCI W PRAWYM GÓRNYM ROGU (HUD)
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
// 4. OKNO KONFIGURACJI GUI (OTWIERANE POD KLAWISZEM INS)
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
        if (!Popup::init(390.f, 275.f)) return false;

        this->setTitle("Frame Window Counter");
        this->setKeypadEnabled(true);

        auto& settings = ModSettings::get();
        auto winSize = m_mainLayer->getContentSize();
        float cx = winSize.width / 2.f;

        // 1. Wybór pliku makra
        m_macroLabel = CCLabelBMFont::create("Makro: brak", "goldFont.fnt");
        m_macroLabel->setScale(0.45f);
        m_macroLabel->setPosition({cx - 55.f, winSize.height - 52.f});
        m_mainLayer->addChild(m_macroLabel);

        auto pickSpr = ButtonSprite::create("Wybierz Makro", "goldFont.fnt", "GJ_button_01.png", 0.65f);
        auto pickBtn = CCMenuItemSpriteExtra::create(pickSpr, this, menu_selector(ModPopup::onPickMacro));
        pickBtn->setPosition({cx + 110.f, winSize.height - 52.f});
        m_buttonMenu->addChild(pickBtn);

        // 2. FPS makra + szybkie presety
        auto fpsTitle = CCLabelBMFont::create("FPS Makra:", "bigFont.fnt");
        fpsTitle->setScale(0.42f);
        fpsTitle->setAnchorPoint({0.f, 0.5f});
        fpsTitle->setPosition({24.f, winSize.height - 88.f});
        m_mainLayer->addChild(fpsTitle);

        m_fpsInput = TextInput::create(75.f, "240");
        m_fpsInput->setCommonFilter(CommonFilter::Float);
        m_fpsInput->setString(fmt::format("{}", static_cast<int>(settings.macroFPS)));
        m_fpsInput->setPosition({155.f, winSize.height - 88.f});
        m_mainLayer->addChild(m_fpsInput);

        int presets[] = {60, 240, 360, 1000};
        for (int i = 0; i < 4; ++i) {
            auto pSpr = ButtonSprite::create(std::to_string(presets[i]).c_str(), "bigFont.fnt", "GJ_button_04.png", 0.45f);
            auto pBtn = CCMenuItemSpriteExtra::create(pSpr, this, menu_selector(ModPopup::onPresetFPS));
            pBtn->setTag(presets[i]);
            pBtn->setPosition({222.f + i * 42.f, winSize.height - 88.f});
            m_buttonMenu->addChild(pBtn);
        }

        // 3. Przełącznik CBF
        m_cbfToggle = CCMenuItemToggler::createWithStandardSprites(
            this, menu_selector(ModPopup::onToggleCBF), 0.72f
        );
        m_cbfToggle->toggle(settings.cbfEnabled);
        m_cbfToggle->setPosition({40.f, winSize.height - 125.f});
        m_buttonMenu->addChild(m_cbfToggle);

        auto cbfLbl = CCLabelBMFont::create("Tryb CBF (dokladnosc do 0.01 klatki)", "bigFont.fnt");
        cbfLbl->setScale(0.36f);
        cbfLbl->setAnchorPoint({0.f, 0.5f});
        cbfLbl->setPosition({62.f, winSize.height - 125.f});
        m_mainLayer->addChild(cbfLbl);

        // 4. Auto-Play makra
        m_autoPlayToggle = CCMenuItemToggler::createWithStandardSprites(
            this, menu_selector(ModPopup::onToggleAutoPlay), 0.72f
        );
        m_autoPlayToggle->toggle(settings.autoPlayMacro);
        m_autoPlayToggle->setPosition({40.f, winSize.height - 155.f});
        m_buttonMenu->addChild(m_autoPlayToggle);

        auto autoLbl = CCLabelBMFont::create("Odtwarzaj makro automatycznie w grze", "bigFont.fnt");
        autoLbl->setScale(0.36f);
        autoLbl->setAnchorPoint({0.f, 0.5f});
        autoLbl->setPosition({62.f, winSize.height - 155.f});
        m_mainLayer->addChild(autoLbl);

        // 5. Okręgi w świecie poziomu
        m_ringsToggle = CCMenuItemToggler::createWithStandardSprites(
            this, menu_selector(ModPopup::onToggleRings), 0.72f
        );
        m_ringsToggle->toggle(settings.showWorldRings);
        m_ringsToggle->setPosition({40.f, winSize.height - 185.f});
        m_buttonMenu->addChild(m_ringsToggle);

        auto ringsLbl = CCLabelBMFont::create("Pokazuj okregi i wartosc klikniecia na ekranie", "bigFont.fnt");
        ringsLbl->setScale(0.36f);
        ringsLbl->setAnchorPoint({0.f, 0.5f});
        ringsLbl->setPosition({62.f, winSize.height - 185.f});
        m_mainLayer->addChild(ringsLbl);

        // 6. Klawisz otwierania GUI
        m_keybindLabel = CCLabelBMFont::create("Klawisz GUI: INSERT", "bigFont.fnt");
        m_keybindLabel->setScale(0.38f);
        m_keybindLabel->setAnchorPoint({0.f, 0.5f});
        m_keybindLabel->setPosition({24.f, 58.f});
        m_mainLayer->addChild(m_keybindLabel);

        auto keySpr = ButtonSprite::create("Zmien klawisz", "goldFont.fnt", "GJ_button_05.png", 0.55f);
        auto keyBtn = CCMenuItemSpriteExtra::create(keySpr, this, menu_selector(ModPopup::onChangeKeybind));
        keyBtn->setPosition({295.f, 58.f});
        m_buttonMenu->addChild(keyBtn);

        // 7. Przycisk analizy
        auto analyzeSpr = ButtonSprite::create("Analizuj Makro na Poziomie", "goldFont.fnt", "GJ_button_01.png", 0.75f);
        auto analyzeBtn = CCMenuItemSpriteExtra::create(analyzeSpr, this, menu_selector(ModPopup::onAnalyzeMacro));
        analyzeBtn->setPosition({cx, 25.f});
        m_buttonMenu->addChild(analyzeBtn);

        m_statusLabel = CCLabelBMFont::create("", "chatFont.fnt");
        m_statusLabel->setScale(0.55f);
        m_statusLabel->setPosition({cx, 42.f});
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
        ModSettings::get().macroFPS = static_cast<double>(fps);
        ModSettings::get().save();
    }

    void onPickMacro(CCObject*) {
        file::FilePickOptions options;
        options.filters.push_back({
            "Pliki Makr GD",
            {"*.json", "*.txt", "*.gdr"}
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
                settings.macroFPS = fps;

                std::string err;
                if (MacroAnalyzer::loadMacroFile(pathStr, fps, settings.loadedActions, err)) {
                    settings.hasAnalysis = false;
                    self->m_statusLabel->setString(fmt::format("Wczytano {} akcji z makra.", settings.loadedActions.size()).c_str());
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

    void onChangeKeybind(CCObject*) {
        m_listeningForKey = true;
        updateLabels();
    }

    void keyDown(enumKeyCodes key) override {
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

        Popup::keyDown(key);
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
        if (!MacroAnalyzer::loadMacroFile(settings.macroPath, fps, settings.loadedActions, err)) {
            Notification::create(err, NotificationIcon::Error)->show();
            return;
        }

        auto pl = PlayLayer::get();
        if (!pl) {
            Notification::create("Wejdz na poziom, aby przeanalizowac klikniecia!", NotificationIcon::Warning)->show();
            return;
        }

        settings.analyzedClicks = MacroAnalyzer::analyzeLevel(
            pl,
            settings.loadedActions,
            settings.macroFPS,
            settings.cbfEnabled
        );
        settings.hasAnalysis = !settings.analyzedClicks.empty();

        if (auto hud = typeinfo_cast<CounterHUD*>(pl->getChildByID("frame-window-hud"))) {
            hud->rebuildLayout(settings.cbfEnabled);
        }

        Notification::create(
            fmt::format("Przeanalizowano {} klikniec ({})",
                settings.analyzedClicks.size(),
                settings.cbfEnabled ? "CBF" : "Non-CBF"
            ),
            NotificationIcon::Success
        )->show();

        this->onClose(nullptr);
    }
};

// ============================================================================
// 5. RYSOWANIE OKRĘGÓW I HOOKI GEOMETRY DASH (PlayLayer + Klawiatura)
// ============================================================================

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
    };

    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;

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
                m_fields->m_isAnalyzing = true;
                settings.analyzedClicks = MacroAnalyzer::analyzeLevel(
                    this,
                    settings.loadedActions,
                    settings.macroFPS,
                    settings.cbfEnabled
                );
                settings.hasAnalysis = !settings.analyzedClicks.empty();
                m_fields->m_isAnalyzing = false;
            }
        }

        return true;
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
        PlayLayer::update(dt);

        bool dead = (m_player1 && m_player1->m_isDead) || (m_player2 && m_player2->m_isDead);
        if (m_fields->m_isAnalyzing || dead || m_hasCompletedLevel) return;

        auto& settings = ModSettings::get();
        if (!settings.hasAnalysis || settings.analyzedClicks.empty()) return;

        m_fields->m_runTime += static_cast<double>(dt);
        double t = m_fields->m_runTime;

        if (settings.autoPlayMacro) {
            while (m_fields->m_macroCursor < settings.loadedActions.size() &&
                   settings.loadedActions[m_fields->m_macroCursor].time <= t) {
                const auto& act = settings.loadedActions[m_fields->m_macroCursor];
                PlayerObject* p = act.player2 ? m_player2 : m_player1;
                if (p) {
                    if (act.down) p->pushButton(PlayerButton::Jump);
                    else p->releaseButton(PlayerButton::Jump);
                }
                m_fields->m_macroCursor++;
            }
        }

        while (m_fields->m_clickCursor < settings.analyzedClicks.size() &&
               settings.analyzedClicks[m_fields->m_clickCursor].time <= t) {
            auto& click = settings.analyzedClicks[m_fields->m_clickCursor];
            if (!click.triggered && click.valid) {
                click.triggered = true;

                if (m_fields->m_hud) {
                    m_fields->m_hud->registerClick(click.window60Hz);
                }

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
