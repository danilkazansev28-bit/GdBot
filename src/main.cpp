#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/utils/file.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <sstream>
#include <unordered_set>

using namespace geode::prelude;

enum class BotMode { Off, Search, Replay };
struct Spot { int from, to; float percent; };   // участок с noclip

constexpr int STEP = 2;        // решение каждые 2 тика (120 раз в секунду)

struct Bot {
    BotMode mode = BotMode::Off;
    // на каждом шаге маска кнопок: бит 0 = игрок 1, бит 1 = игрок 2
    std::vector<uint8_t> path, tried, best;
    std::unordered_set<uint64_t> visited;     // состояния, которые уже проверены
    std::vector<Spot> spots;
    int step = 0, held = 0, wall = 0, since = 0, tries = 0, deathTick = 0, preciseWall = 0;
    float wallPercent = 0.f;
    bool precise = false, injecting = false, died = false, won = false, driving = false, used = false;
    CCLabelBMFont* label = nullptr;
} g;

static int tickOf(GJBaseGameLayer* layer) {
    return static_cast<int>(layer->m_gameState.m_currentProgress);
}

static bool isPlay(GJBaseGameLayer* layer) {
    return static_cast<GJBaseGameLayer*>(PlayLayer::get()) == layer;
}

static uint64_t mix(uint64_t h, long long v) {
    return (h ^ static_cast<uint64_t>(v)) * 1099511628211ull;
}

static uint64_t addPlayer(uint64_t h, PlayerObject* p) {
    float pos = g.precise ? 8.f : 1.f;
    double vel = g.precise ? 50.0 : 4.0;
    h = mix(h, std::llround(p->getPositionX() / 4.f));
    h = mix(h, std::llround(p->getPositionY() * pos));
    h = mix(h, std::llround(p->m_yVelocity * vel));
    int flags = p->m_isUpsideDown | p->m_isShip << 1 | p->m_isBall << 2 | p->m_isBird << 3 |
        p->m_isDart << 4 | p->m_isRobot << 5 | p->m_isSpider << 6 | p->m_isSwing << 7 |
        p->m_isOnGround << 8;
    h = mix(h, flags);
    h = mix(h, std::llround(p->m_vehicleSize * 10));
    return mix(h, std::llround(p->m_playerSpeed * 10));
}

static uint64_t stateKey(PlayLayer* pl, int step, int held) {
    uint64_t h = mix(mix(1469598103934665603ull, step), held);
    h = addPlayer(h, pl->m_player1);
    if (pl->m_gameState.m_isDualMode) h = addPlayer(h, pl->m_player2);
    return h;
}

static auto macroPath(GJGameLevel* level) {
    return Mod::get()->getSaveDir() / (std::string(level->m_levelName) + ".path");
}

static void save(GJGameLevel* level) {
    std::ostringstream out;
    out << g.best.size() << ' ' << g.spots.size() << '\n';
    for (int m : g.best) out << m << ' ';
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
    for (auto& v : g.best) {
        int mask = 0;
        in >> mask;
        v = static_cast<uint8_t>(mask);
    }
    for (auto& s : g.spots) in >> s.from >> s.to >> s.percent;
    return true;
}

static void showLabel() {
    if (!g.label) return;
    std::string text;
    if (g.mode != BotMode::Off) {
        text = fmt::format("{}  tries {}  best {:.1f}%  noclip {}{}",
            g.mode == BotMode::Search ? "SEARCH" : "REPLAY",
            g.tries, g.wallPercent, g.spots.size(), g.precise ? "  precise" : "");
    }
    g.label->setString(text.c_str());
}

// начать перебор заново от самой дальней попытки
static void restartFromBest() {
    g.path = g.best;
    g.tried.clear();
    for (auto m : g.path) g.tried.push_back(1 << m);
    g.visited.clear();
    g.since = 0;
}

// меняет самое позднее решение, где ещё остался непроверенный вариант
static bool backtrack(int options) {
    int window = g.precise ? 1440 : 480;               // тиков назад от стены
    int floor = std::max(0, (g.wall - window) / STEP);
    while (!g.path.empty()) {
        int k = static_cast<int>(g.path.size()) - 1;
        if (k < floor) return false;
        int prev = k ? g.path[k - 1] : 0;
        for (int c = 0; c < options; c++) {
            int mask = prev ^ c;
            if (g.tried[k] & (1 << mask)) continue;
            g.path[k] = mask;
            g.tried[k] |= 1 << mask;
            return true;
        }
        g.path.pop_back();
        g.tried.pop_back();
    }
    return false;
}

static void onDeath(PlayLayer* pl, int tick) {
    g.tries++;
    g.since++;
    if (tick > g.wall + 2) {
        g.wall = tick;
        g.wallPercent = pl->getCurrentPercent();
        g.best = g.path;
        g.since = 0;
        if (g.precise && tick > g.preciseWall + 480) {  // трудное место позади
            g.precise = false;
            g.visited.clear();
        }
    }

    int limit = Mod::get()->getSettingValue<int64_t>("tries") * 20;
    int options = pl->m_level->m_twoPlayerMode ? 4 : 2;
    if (g.since < limit && backtrack(options)) return;

    if (!g.precise) {
        // сначала ещё раз, точнее и с большим отступом назад
        g.precise = true;
        g.preciseWall = g.wall;
    } else {
        // варианты кончились и при точном поиске: noclip только здесь
        if (!g.spots.empty() && g.wall - 4 <= g.spots.back().to + 8)
            g.spots.back().to = g.wall + 12;
        else
            g.spots.push_back({g.wall - 4, g.wall + 12, g.wallPercent});
        g.precise = false;
        save(pl->m_level);
    }
    restartFromBest();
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
                g.best = g.path;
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

        auto pl = PlayLayer::get();
        bool search = g.mode == BotMode::Search;
        auto& path = search ? g.path : g.best;
        int now = tickOf(this) / STEP;
        while (g.step <= now) {
            int k = g.step;
            if (search && k >= static_cast<int>(path.size())) {
                int prev = k ? path[k - 1] : 0;
                if (!g.visited.insert(stateKey(pl, k, prev)).second) {
                    g.died = true;              // тут уже были: эту ветку бросаем
                    g.deathTick = tickOf(this);
                    return;
                }
                path.push_back(prev);
                g.tried.push_back(1 << prev);
            }
            g.step++;
        }
        if (path.empty()) return;

        int mask = path[std::min(now, static_cast<int>(path.size()) - 1)];
        for (int i = 0; i < 2; i++) {
            if (!((mask ^ g.held) & (1 << i))) continue;
            g.injecting = true;
            this->handleButton(mask & (1 << i), 1, i == 0);
            g.injecting = false;
        }
        g.held = mask;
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
        g.died = g.won = false;
        g.step = g.held = 0;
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
        if (mode == BotMode::Search) {
            g.spots.clear();                 // уровень мог измениться
            restartFromBest();
        }

        g.wall = g.tries = g.preciseWall = 0;
        g.wallPercent = 0.f;
        g.precise = false;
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
