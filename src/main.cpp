#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/utils/file.hpp>
#include <algorithm>
#include <chrono>
#include <random>
#include <sstream>

using namespace geode::prelude;

enum class BotMode { Off, Search, Replay };
struct Spot { int from, to; float percent; };   // участок с noclip

struct Bot {
    BotMode mode = BotMode::Off;
    std::vector<int> cur, best;    // тики, на которых кнопка переключается
    std::vector<Spot> spots;
    size_t next = 0;
    int wall = 0, stall = 0, tries = 0, deathTick = 0;
    float wallPercent = 0.f;
    bool held = false, injecting = false, died = false, won = false, driving = false, used = false;
    std::mt19937 rng{std::random_device{}()};
    CCLabelBMFont* label = nullptr;

    int random(int a, int b) { return std::uniform_int_distribution<int>(a, b)(rng); }
} g;

static int tickOf(GJBaseGameLayer* layer) {
    return static_cast<int>(layer->m_gameState.m_currentProgress);
}

static bool isPlay(GJBaseGameLayer* layer) {
    return static_cast<GJBaseGameLayer*>(PlayLayer::get()) == layer;
}

static auto macroPath(GJGameLevel* level) {
    return Mod::get()->getSaveDir() / (std::string(level->m_levelName) + ".flips");
}

static void save(GJGameLevel* level) {
    std::ostringstream out;
    out << g.best.size() << ' ' << g.spots.size() << '\n';
    for (int t : g.best) out << t << ' ';
    for (auto& s : g.spots) out << '\n' << s.from << ' ' << s.to << ' ' << s.percent;
    if (!geode::utils::file::writeString(macroPath(level), out.str()))
        geode::log::warn("could not save the macro");
}

static bool load(GJGameLevel* level) {
    auto result = geode::utils::file::readString(macroPath(level));
    if (!result) return false;
    std::istringstream in(std::move(result).unwrap());
    size_t n = 0, m = 0;
    if (!(in >> n >> m)) return false;
    g.best.assign(n, 0);
    g.spots.assign(m, {});
    for (auto& t : g.best) in >> t;
    for (auto& s : g.spots) in >> s.from >> s.to >> s.percent;
    return true;
}

static void showLabel() {
    if (!g.label) return;
    std::string text;
    if (g.mode != BotMode::Off) {
        text = fmt::format("{}  tries {}  best {:.1f}%  noclip {}",
            g.mode == BotMode::Search ? "SEARCH" : "REPLAY",
            g.tries, g.wallPercent, g.spots.size());
    }
    g.label->setString(text.c_str());
}

// новый вариант: начало лучшей попытки остаётся, конец меняется
static void mutate() {
    g.cur = g.best;
    int window = 30 << std::min(g.stall / 50, 5);   // чем дольше застрял, тем дальше назад
    int from = std::max(1, g.wall - g.random(2, window));
    auto first = std::lower_bound(g.cur.begin(), g.cur.end(), from);

    // иногда просто чуть сдвигаем одно нажатие
    if (first != g.cur.end() && g.random(0, 9) < 4) {
        auto it = first + g.random(0, static_cast<int>(g.cur.end() - first) - 1);
        *it = std::max(1, *it + g.random(-6, 6));
        std::sort(g.cur.begin(), g.cur.end());
        return;
    }

    g.cur.erase(first, g.cur.end());
    int style = g.random(0, 3);                     // 0 = ровный спам
    int press = g.random(1, 10), release = g.random(1, 10);
    int gaps[] = {6, 24, 90};
    int t = from;
    while (t <= g.wall + 120) {
        if (style == 0) t += (g.cur.size() % 2) ? press : release;
        else t += g.random(1, gaps[style - 1]);
        g.cur.push_back(t);
    }
}

static void onDeath(PlayLayer* pl, int tick) {
    g.tries++;
    if (tick > g.wall + 2) g.stall = 0;
    else g.stall++;

    if (tick >= g.wall) {
        g.best = g.cur;
        g.wall = tick;
        g.wallPercent = pl->getCurrentPercent();
    }

    int limit = Mod::get()->getSettingValue<int64_t>("tries");
    bool adjacent = !g.spots.empty() && g.wall - g.spots.back().to < 40;
    if (adjacent) limit = std::max(30, limit / 8);  // длинное непроходимое место

    if (g.stall < limit) return mutate();

    // прохода не нашли: noclip только здесь
    if (adjacent) g.spots.back().to = g.wall + 24;
    else g.spots.push_back({g.wall - 6, g.wall + 16, g.wallPercent});
    g.stall = 0;
    g.cur = g.best;
    save(pl->m_level);
}

static void stopBot(PlayLayer* pl) {
    if (g.mode == BotMode::Search) save(pl->m_level);
    g.mode = BotMode::Off;
    showLabel();
}

class $modify(BotGame, GJBaseGameLayer) {
    void update(float dt) {
        if (g.mode != BotMode::Search || g.driving || !isPlay(this))
            return GJBaseGameLayer::update(dt);

        auto pl = PlayLayer::get();
        auto start = std::chrono::steady_clock::now();
        g.driving = true;
        // считаем как можно больше тиков за один кадр: картинка "зависает"
        while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(100)) {
            GJBaseGameLayer::update(1.f / 240.f);

            if (g.won || pl->m_levelEndAnimationStarted) {
                g.best = g.cur;
                g.wallPercent = 100.f;
                save(pl->m_level);
                g.mode = BotMode::Replay;            // нашли: сразу показываем
                pl->resetLevelFromStart();
                break;
            }
            if (g.died) {
                onDeath(pl, g.deathTick);
                pl->resetLevelFromStart();
            }
        }
        g.driving = false;
        showLabel();
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        if (g.mode == BotMode::Off || g.died || !isPlay(this)) return;

        auto& flips = g.mode == BotMode::Search ? g.cur : g.best;
        while (g.next < flips.size() && flips[g.next] <= tickOf(this)) {
            g.held = !g.held;
            g.next++;
            g.injecting = true;
            this->handleButton(g.held, 1, true);
            g.injecting = false;
        }
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        // пока играет бот, твои нажатия не мешают
        if (g.mode != BotMode::Off && !g.injecting && isPlay(this)) return;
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
        this->addChild(g.label, 10000);
        return true;
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        g.held = g.died = g.won = false;
        g.next = 0;
        if (g.used) m_isTestMode = true;             // прохождение не засчитывается
        if (g.mode != BotMode::Off) {
            m_player1->releaseAllButtons();
            m_player2->releaseAllButtons();
            GameToolbox::fast_srand(1);              // одинаковые случайные триггеры
        }
        showLabel();
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (g.mode == BotMode::Off || object == m_anticheatSpike)
            return PlayLayer::destroyPlayer(player, object);

        int tick = tickOf(this);
        for (auto& s : g.spots)
            if (tick >= s.from && tick <= s.to) return;   // noclip

        if (g.mode == BotMode::Search) {
            if (!g.died) g.deathTick = tick;
            g.died = true;
        } else {
            stopBot(this);                           // повтор разошёлся с уровнем
            PlayLayer::destroyPlayer(player, object);
        }
    }

    void levelComplete() {
        if (g.mode == BotMode::Search) {
            g.won = true;
            return;
        }
        if (g.used) m_isTestMode = true;
        g.mode = BotMode::Off;
        showLabel();
        PlayLayer::levelComplete();
    }

    void onQuit() {
        stopBot(this);
        g.label = nullptr;
        PlayLayer::onQuit();
    }
};

class $modify(BotPause, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        if (!PlayLayer::get()) return;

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

    void startBot(BotMode mode) {
        auto pl = PlayLayer::get();
        // только свои уровни из редактора
        if (pl->m_level->m_levelType != GJLevelType::Editor ||
            pl->m_isPracticeMode || pl->m_isPlatformer) {
            FLAlertLayer::create("Bot",
                "Only your own editor levels, normal mode, not platformer.", "OK")->show();
            return;
        }

        g.best.clear();
        g.spots.clear();
        bool found = load(pl->m_level);
        if (mode == BotMode::Replay && !found) {
            FLAlertLayer::create("Bot", "No macro yet. Press Search.", "OK")->show();
            return;
        }
        if (mode == BotMode::Search) g.spots.clear();   // уровень мог измениться

        g.cur = g.best;
        g.wall = g.stall = g.tries = 0;
        g.wallPercent = 0.f;
        g.used = true;
        g.mode = mode;

        this->onResume(nullptr);
        pl->resetLevelFromStart();
        if (mode == BotMode::Search) FMODAudioEngine::sharedEngine()->stopAllMusic(false);
    }

    void onBotSearch(CCObject*) { startBot(BotMode::Search); }
    void onBotReplay(CCObject*) { startBot(BotMode::Replay); }
    void onBotStop(CCObject*) {
        auto pl = PlayLayer::get();
        stopBot(pl);
        this->onResume(nullptr);
        pl->resetLevelFromStart();
    }
};
