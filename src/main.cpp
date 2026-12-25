#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <algorithm>
#include <sstream>
#include <Geode/utils/file.hpp>
#include <random>

using namespace geode::prelude;

enum class BotMode { Off, Search, Replay };
struct Ghost { int from, to; float percent; };   // участок с noclip

struct Bot {
    BotMode mode = BotMode::Off;
    std::vector<int> cur, best;                  // 1 = кнопка зажата, по шагам
    std::vector<Ghost> ghosts;
    int bestTick = 0, stuck = 0, attempts = 0, step = 4;
    float bestPercent = 0.f;
    bool held = false, injecting = false, needReset = false, used = false;
    std::mt19937 rng{std::random_device{}()};
    CCLabelBMFont* label = nullptr;

    int random(int a, int b) { return std::uniform_int_distribution<int>(a, b)(rng); }
} g;

static void setSpeed(float s) {
    CCDirector::get()->getScheduler()->setTimeScale(s);
}

static auto macroPath(GJGameLevel* level) {
    return Mod::get()->getSaveDir() / (std::string(level->m_levelName) + ".macro");
}

static void save(GJGameLevel* level) {
    std::ostringstream f;
    f << g.step << ' ' << g.best.size() << ' ' << g.ghosts.size() << '\n';
    for (int v : g.best) f << v << ' ';
    for (auto& x : g.ghosts) f << '\n' << x.from << ' ' << x.to << ' ' << x.percent;

    auto result = geode::utils::file::writeString(macroPath(level), f.str());
    if (!result) geode::log::warn("Could not save the macro");
}

static bool load(GJGameLevel* level) {
    auto result = geode::utils::file::readString(macroPath(level));
    if (!result) return false;

    std::istringstream f(std::move(result).unwrap());
    size_t n = 0, m = 0;
    if (!(f >> g.step >> n >> m)) return false;
    g.best.assign(n, 0);
    g.ghosts.assign(m, {});
    for (auto& v : g.best) f >> v;
    for (auto& x : g.ghosts) f >> x.from >> x.to >> x.percent;
    return true;
}

static bool inGhost(int tick) {
    for (auto& x : g.ghosts)
        if (tick >= x.from && tick <= x.to) return true;
    return false;
}

static void showLabel() {
    if (!g.label) return;
    auto text = g.mode == BotMode::Off ? std::string() : fmt::format(
        "{}  try {}  best {:.1f}%  noclip spots {}",
        g.mode == BotMode::Search ? "SEARCH" : "REPLAY",
        g.attempts, g.bestPercent, g.ghosts.size());
    g.label->setString(text.c_str());
}

static void stopBot() {
    g.mode = BotMode::Off;
    g.needReset = false;
    setSpeed(1.f);
    showLabel();
}

// Новый вариант: начало лучшей попытки сохраняется, конец переписывается случайно
static void mutate() {
    int end = g.bestTick / g.step + 4;
    int window = 40 << std::min(g.stuck / 40, 5);        // чем дольше застрял, тем дальше назад
    int start = std::max(0, (g.bestTick - g.random(4, window)) / g.step);

    g.cur = g.best;
    g.cur.resize(start, 0);

    int lengths[] = {2, 6, 16, 40};
    int maxLen = lengths[g.random(0, 3)];
    int hold = g.random(0, 1);
    while ((int)g.cur.size() < end) {
        g.cur.insert(g.cur.end(), g.random(1, maxLen), hold);
        hold = !hold;
    }
}

static void onDeath(PlayLayer* pl, int tick) {
    if (tick > g.bestTick + 2) g.stuck = 0;
    else g.stuck++;

    if (tick >= g.bestTick) {
        g.best = g.cur;
        g.bestTick = tick;
        g.bestPercent = pl->getCurrentPercent();
    }

    int limit = Mod::get()->getSettingValue<int64_t>("tries");
    bool nextToGhost = !g.ghosts.empty() && g.bestTick - g.ghosts.back().to < 30;
    if (nextToGhost) limit = std::max(20, limit / 8);    // длинное невозможное место

    if (g.stuck >= limit) {
        // прохода не нашли: включаем noclip только здесь
        if (nextToGhost) g.ghosts.back().to = g.bestTick + 24;
        else g.ghosts.push_back({g.bestTick - 1, g.bestTick + 12, g.bestPercent});
        g.stuck = 0;
        g.cur = g.best;
        save(pl->m_level);
    } else {
        mutate();
    }
}

class $modify(BotGame, GJBaseGameLayer) {
    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        if (g.mode != BotMode::Off && !g.needReset && static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this) {
            int i = static_cast<int>(m_gameState.m_currentProgress) / g.step;
            auto& macro = g.mode == BotMode::Search ? g.cur : g.best;
            bool want = i < (int)macro.size() && macro[i];
            if (want != g.held) {
                g.held = want;
                g.injecting = true;
                this->handleButton(want, 1, true);
                g.injecting = false;
            }
        }
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        // пока играет бот, твои нажатия не мешают
        if (g.mode != BotMode::Off && !g.injecting && static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this) return;
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }
};

class $modify(BotPlay, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        g.mode = BotMode::Off;
        g.used = false;
        g.label = nullptr;
        if (!PlayLayer::init(level, dontCreateObjects)) return false;

        auto size = CCDirector::get()->getWinSize();
        g.label = CCLabelBMFont::create("", "bigFont.fnt");
        g.label->setScale(0.35f);
        g.label->setPosition({size.width / 2, size.height - 30});
        this->addChild(g.label, 1000);
        return true;
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        g.held = false;
        g.needReset = false;
        if (g.used) m_isTestMode = true;   // результат не засчитывается
        if (g.mode != BotMode::Off) g.attempts++;
        showLabel();
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (g.mode == BotMode::Off || object == m_anticheatSpike)
            return PlayLayer::destroyPlayer(player, object);

        if (g.needReset) return;
        int tick = static_cast<int>(m_gameState.m_currentProgress);
        if (inGhost(tick)) return;                       // noclip

        if (g.mode == BotMode::Search) {
            onDeath(this, tick);
            g.needReset = true;                          // перезапуск после кадра
        } else {
            stopBot();                                   // повтор разошёлся с уровнем
            PlayLayer::destroyPlayer(player, object);
        }
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        if (g.needReset) this->resetLevel();
    }

    void levelComplete() {
        if (g.needReset) return;
        if (g.used) m_isTestMode = true;
        bool searched = g.mode == BotMode::Search;
        if (searched) {
            g.best = g.cur;
            g.bestPercent = 100.f;
            save(m_level);
        }
        stopBot();
        PlayLayer::levelComplete();

        if (searched) {
            std::string text = g.ghosts.empty() ? "Passed without noclip!" : "Noclip used at:";
            for (size_t i = 0; i < g.ghosts.size() && i < 8; i++)
                text += fmt::format("\n{:.1f}%", g.ghosts[i].percent);
            FLAlertLayer::create("Solver Bot", text, "OK")->show();
        }
    }

    void onQuit() {
        if (g.mode == BotMode::Search) save(m_level);
        stopBot();
        g.label = nullptr;
        PlayLayer::onQuit();
    }
};

class $modify(BotPause, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto pl = PlayLayer::get();
        if (!pl) return;

        auto menu = CCMenu::create();
        menu->setPosition({60.f, CCDirector::get()->getWinSize().height / 2});

        auto add = [&](char const* name, SEL_MenuHandler callback, float y) {
            auto sprite = ButtonSprite::create(name);
            sprite->setScale(0.6f);
            auto button = CCMenuItemSpriteExtra::create(sprite, this, callback);
            button->setPosition({0.f, y});
            menu->addChild(button);
        };
        add("Search", menu_selector(BotPause::onBotSearch), 35.f);
        add("Replay", menu_selector(BotPause::onBotReplay), 0.f);
        add("Stop", menu_selector(BotPause::onBotStop), -35.f);
        this->addChild(menu, 100);
    }

    void start(BotMode mode) {
        auto pl = PlayLayer::get();
        // только свои уровни из редактора, без practice и platformer
        if (pl->m_level->m_levelType != GJLevelType::Editor ||
            pl->m_isPracticeMode || pl->m_isPlatformer) {
            FLAlertLayer::create("Solver Bot",
                "Only your own editor levels, normal mode, not platformer.", "OK")->show();
            return;
        }

        g.best.clear();
        g.ghosts.clear();
        bool found = load(pl->m_level);
        if (mode == BotMode::Replay && !found) {
            FLAlertLayer::create("Solver Bot", "No macro yet. Press Search.", "OK")->show();
            return;
        }
        if (mode == BotMode::Search) {
            g.step = Mod::get()->getSettingValue<int64_t>("step");
            g.ghosts.clear();      // уровень мог измениться, noclip ищем заново
        }

        g.cur = g.best;
        g.bestTick = g.stuck = g.attempts = 0;
        g.bestPercent = 0.f;
        g.mode = mode;
        g.used = true;

        this->onResume(nullptr);
        pl->resetLevel();
        setSpeed(mode == BotMode::Search ? Mod::get()->getSettingValue<int64_t>("speed") : 1);
    }

    void onBotSearch(CCObject*) { start(BotMode::Search); }
    void onBotReplay(CCObject*) { start(BotMode::Replay); }
    void onBotStop(CCObject*) {
        if (g.mode == BotMode::Search) save(PlayLayer::get()->m_level);
        stopBot();
        this->onResume(nullptr);
    }
};
