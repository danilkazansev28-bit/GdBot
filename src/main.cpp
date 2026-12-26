#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/utils/file.hpp>
#include <Geode/utils/Keyboard.hpp>

using namespace geode::prelude;

enum class EdMode { Off, Edit, Play };

struct Editor {
    EdMode mode = EdMode::Off;
    std::vector<uint8_t> held;          // по тику: бит 0 = игрок 1, бит 1 = игрок 2
    int cursor = 0, block = 2, period = 6, slot = 1, player = 0, applied = 0, deadTick = -1;
    bool noclip = false, dirty = false, injecting = false, rendering = false;
    bool dead = false, won = false, flying = false, used = false;
    std::string modeName = "CUBE";
    std::vector<CCPoint> trail[2], lands, hits;
    std::vector<bool> trailHeld[2];
    std::vector<CCRect> boxes, cursorBoxes;
    CCDrawNode* draw = nullptr;
    CCLabelBMFont* label = nullptr;
} ed;

constexpr int BLOCKS[] = {1, 4, 12, 48, 240};   // шаг в тиках (240 тиков = 1 секунда)

static int tickOf(GJBaseGameLayer* layer) {
    return static_cast<int>(layer->m_gameState.m_currentProgress);
}

static bool isPlay(GJBaseGameLayer* layer) {
    return static_cast<GJBaseGameLayer*>(PlayLayer::get()) == layer;
}

static int heldAt(int t) {
    return t >= 0 && t < static_cast<int>(ed.held.size()) ? ed.held[t] : 0;
}

static void setRange(int from, int to, bool down) {
    if (to > static_cast<int>(ed.held.size())) ed.held.resize(to, 0);
    for (int t = std::max(0, from); t < to; t++) {
        if (down) ed.held[t] |= 1 << ed.player;
        else ed.held[t] &= ~(1 << ed.player);
    }
}

static auto macroPath(GJGameLevel* level) {
    return Mod::get()->getSaveDir() /
        fmt::format("{}_{}.macro2", std::string(level->m_levelName), ed.slot);
}

static void save(GJGameLevel* level) {
    std::string out;
    out.reserve(ed.held.size());
    for (auto v : ed.held) out += static_cast<char>('0' + v);
    if (!geode::utils::file::writeString(macroPath(level), out))
        geode::log::warn("could not save the macro");
}

static void load(GJGameLevel* level) {
    ed.held.clear();
    auto result = geode::utils::file::readString(macroPath(level));
    if (!result) return;
    for (char c : std::move(result).unwrap())
        if (c >= '0' && c <= '3') ed.held.push_back(c - '0');
}

static void showLabel() {
    if (!ed.label) return;
    std::string text;
    if (ed.mode == EdMode::Edit) {
        text = fmt::format(
            "MACRO {}   t={} ({:.2f}s)   {}   step {}   spam {}   noclip {}   player {}{}\n"
            "{}\n"
            "Left/Right move   Up hold+move   Down release+move   F spam   Q/E step   Z/X spam speed\n"
            "R cut after cursor   N new   C noclip   1-3 macro   Tab player   Enter play   M exit",
            ed.slot, ed.cursor, ed.cursor / 240.0, ed.modeName, BLOCKS[ed.block], ed.period,
            ed.noclip ? "ON" : "off", ed.player + 1,
            ed.deadTick >= 0 ? fmt::format("   DIES at t={}", ed.deadTick) : std::string(),
            ed.flying ? "SPACE: turn point (hold/release from here)" : "SPACE: add or remove a click");
    } else if (ed.mode == EdMode::Play) {
        text = "PLAY   Enter or M = back to editor";
    }
    ed.label->setString(text.c_str());
}

static void drawRectLines(CCRect const& r, float width, ccColor4F color) {
    CCPoint a = {r.getMinX(), r.getMinY()}, b = {r.getMaxX(), r.getMinY()};
    CCPoint c = {r.getMaxX(), r.getMaxY()}, d = {r.getMinX(), r.getMaxY()};
    ed.draw->drawSegment(a, b, width, color);
    ed.draw->drawSegment(b, c, width, color);
    ed.draw->drawSegment(c, d, width, color);
    ed.draw->drawSegment(d, a, width, color);
}

static void redraw() {
    if (!ed.draw) return;
    ed.draw->clear();
    for (int p = 0; p < 2; p++) {
        for (size_t i = 1; i < ed.trail[p].size(); i++) {
            // зелёный = кнопка зажата, белый = отпущена
            ccColor4F color = ed.trailHeld[p][i] ? ccColor4F{0.2f, 1.f, 0.2f, 1.f}
                                                 : ccColor4F{1.f, 1.f, 1.f, 0.9f};
            ed.draw->drawSegment(ed.trail[p][i - 1], ed.trail[p][i], 0.8f, color);
        }
    }
    for (auto& r : ed.boxes) drawRectLines(r, 0.25f, {1.f, 1.f, 0.f, 0.45f});
    for (auto& r : ed.cursorBoxes) drawRectLines(r, 0.9f, {0.f, 1.f, 1.f, 1.f});
    for (auto& p : ed.lands)                      // место приземления
        ed.draw->drawSegment({p.x - 8.f, p.y}, {p.x + 8.f, p.y}, 1.5f, {1.f, 0.6f, 0.f, 1.f});
    for (auto& p : ed.hits) {                     // удар о препятствие
        ed.draw->drawSegment({p.x - 9.f, p.y - 9.f}, {p.x + 9.f, p.y + 9.f}, 1.5f, {1.f, 0.f, 0.f, 1.f});
        ed.draw->drawSegment({p.x - 9.f, p.y + 9.f}, {p.x + 9.f, p.y - 9.f}, 1.5f, {1.f, 0.f, 0.f, 1.f});
    }
}

static void readMode(PlayerObject* p) {
    ed.flying = p->m_isDart || p->m_isShip || p->m_isSwing;
    ed.modeName = p->m_isDart ? "WAVE" : p->m_isShip ? "SHIP" : p->m_isSwing ? "SWING"
        : p->m_isBall ? "BALL" : p->m_isBird ? "UFO" : p->m_isRobot ? "ROBOT"
        : p->m_isSpider ? "SPIDER" : "CUBE";
}

// прогоняет уровень до нужного тика; record = запоминать траекторию
static void simulate(PlayLayer* pl, int target, bool record) {
    ed.dead = ed.won = false;
    pl->resetLevelFromStart();
    bool dual = false, ground[2] = {true, true};
    for (int i = 0; i < target * 2 + 600 && tickOf(pl) < target; i++) {
        pl->GJBaseGameLayer::update(1.f / 240.f);
        if (record) {
            dual = pl->m_gameState.m_isDualMode;
            PlayerObject* players[] = {pl->m_player1, pl->m_player2};
            for (int p = 0; p < (dual ? 2 : 1); p++) {
                auto pos = players[p]->getPosition();
                ed.trail[p].push_back(pos);
                ed.trailHeld[p].push_back(ed.applied & (pl->m_level->m_twoPlayerMode ? 1 << p : 1));
                bool now = players[p]->m_isOnGround;
                if (now && !ground[p]) ed.lands.push_back({pos.x, players[p]->getObjectRect().getMinY()});
                ground[p] = now;
                if (i % 12 == 0) ed.boxes.push_back(players[p]->getObjectRect());
            }
        }
        if (ed.dead || ed.won || pl->m_levelEndAnimationStarted) break;
    }
}

static void render(PlayLayer* pl) {
    ed.dirty = false;
    ed.rendering = true;
    for (int p = 0; p < 2; p++) {
        ed.trail[p].clear();
        ed.trailHeld[p].clear();
    }
    ed.boxes.clear();
    ed.cursorBoxes.clear();
    ed.lands.clear();
    ed.hits.clear();
    ed.deadTick = -1;

    simulate(pl, ed.cursor + 720, true);          // траектория на 3 секунды вперёд
    int stop = ed.deadTick >= 0 ? std::min(ed.cursor, ed.deadTick) : ed.cursor;
    int dead = ed.deadTick;
    auto hits = ed.hits;
    simulate(pl, stop, false);                    // замираем на курсоре
    ed.deadTick = dead;
    ed.hits = hits;

    readMode(pl->m_player1);
    ed.cursorBoxes.push_back(pl->m_player1->getObjectRect());
    if (pl->m_gameState.m_isDualMode) ed.cursorBoxes.push_back(pl->m_player2->getObjectRect());
    ed.rendering = false;
    FMODAudioEngine::sharedEngine()->stopAllMusic(false);
    redraw();
    showLabel();
}

static void closeEditor(PlayLayer* pl) {
    ed.mode = EdMode::Off;
    if (ed.draw) ed.draw->clear();
    showLabel();
    pl->resetLevelFromStart();
}

static bool onKey(KeyboardInputData& data) {
    auto pl = PlayLayer::get();
    if (!pl || pl->m_isPaused || data.action == KeyboardInputData::Action::Release)
        return ListenerResult::Propagate;

    if (ed.mode == EdMode::Off) {
        if (data.key != KEY_M) return ListenerResult::Propagate;
        // только свои уровни из редактора
        if (pl->m_level->m_levelType != GJLevelType::Editor ||
            pl->m_isPracticeMode || pl->m_isPlatformer) return ListenerResult::Propagate;
        ed.mode = EdMode::Edit;
        ed.used = true;
        ed.cursor = 0;
        load(pl->m_level);
        ed.dirty = true;
        return ListenerResult::Stop;
    }
    if (ed.mode == EdMode::Play) {
        if (data.key != KEY_Enter && data.key != KEY_M) return ListenerResult::Propagate;
        ed.mode = EdMode::Edit;
        ed.dirty = true;
        return ListenerResult::Stop;
    }

    int step = BLOCKS[ed.block];
    bool changed = false;
    switch (data.key) {
        case KEY_M: closeEditor(pl); return ListenerResult::Stop;
        case KEY_Left: ed.cursor = std::max(0, ed.cursor - step); break;
        case KEY_Right: ed.cursor += step; break;
        case KEY_Up: setRange(ed.cursor, ed.cursor + step, true); ed.cursor += step; changed = true; break;
        case KEY_Down: setRange(ed.cursor, ed.cursor + step, false); ed.cursor += step; changed = true; break;
        case KEY_Space: {
            int bit = 1 << ed.player;
            if (ed.flying) {
                // точка поворота: всё после курсора меняется на противоположное
                if (static_cast<int>(ed.held.size()) < ed.cursor + 4800) ed.held.resize(ed.cursor + 4800, 0);
                for (size_t t = ed.cursor; t < ed.held.size(); t++) ed.held[t] ^= bit;
            } else if (heldAt(ed.cursor) & bit) {
                int from = ed.cursor, to = ed.cursor;
                while (heldAt(from - 1) & bit) from--;
                while (heldAt(to) & bit) to++;
                setRange(from, to, false);
            } else {
                setRange(ed.cursor, ed.cursor + 4, true);
            }
            changed = true;
            break;
        }
        case KEY_F: {
            int len = std::max(step, 48);
            for (int t = 0; t < len; t++)
                setRange(ed.cursor + t, ed.cursor + t + 1, (t / ed.period) % 2 == 0);
            ed.cursor += len;
            changed = true;
            break;
        }
        case KEY_Q: ed.block = std::max(0, ed.block - 1); break;
        case KEY_E: ed.block = std::min(4, ed.block + 1); break;
        case KEY_Z: ed.period = std::max(1, ed.period - 1); break;
        case KEY_X: ed.period = std::min(60, ed.period + 1); break;
        case KEY_R:
            if (static_cast<int>(ed.held.size()) > ed.cursor) ed.held.resize(ed.cursor);
            changed = true;
            break;
        case KEY_N: ed.held.clear(); ed.cursor = 0; changed = true; break;
        case KEY_C: ed.noclip = !ed.noclip; break;
        case KEY_One: ed.slot = 1; load(pl->m_level); ed.cursor = 0; break;
        case KEY_Two: ed.slot = 2; load(pl->m_level); ed.cursor = 0; break;
        case KEY_Three: ed.slot = 3; load(pl->m_level); ed.cursor = 0; break;
        case KEY_Tab: ed.player = pl->m_level->m_twoPlayerMode ? 1 - ed.player : 0; break;
        case KEY_Enter:
            ed.mode = EdMode::Play;
            if (ed.draw) ed.draw->clear();
            showLabel();
            pl->resetLevelFromStart();
            return ListenerResult::Stop;
        default: return ListenerResult::Propagate;
    }
    if (changed) save(pl->m_level);              // сохраняется само
    ed.dirty = true;
    return ListenerResult::Stop;
}

$execute {
    KeyboardInputEvent().listen(&onKey).leak();
}

class $modify(EdGame, GJBaseGameLayer) {
    void update(float dt) {
        if (ed.mode == EdMode::Off || ed.rendering || !isPlay(this))
            return GJBaseGameLayer::update(dt);

        auto pl = PlayLayer::get();
        if (ed.mode == EdMode::Edit) {
            if (ed.dirty) render(pl);
            return;                                // стоим на месте
        }
        GJBaseGameLayer::update(dt);
        if (ed.dead) {                             // при проигрывании врезался
            ed.mode = EdMode::Edit;
            ed.cursor = std::max(0, ed.deadTick - 48);
            ed.dirty = true;
        }
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        if (ed.mode == EdMode::Off || !isPlay(this)) return;

        auto pl = PlayLayer::get();
        int mask = heldAt(tickOf(this));
        for (int p = 0; p < 2; p++) {
            if (p == 1 && !pl->m_level->m_twoPlayerMode) break;
            if (!((mask ^ ed.applied) & (1 << p))) continue;
            ed.injecting = true;
            this->handleButton(mask & (1 << p), 1, p == 0);
            ed.injecting = false;
        }
        ed.applied = mask;
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        if (ed.mode != EdMode::Off && !ed.injecting && isPlay(this)) return;
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }
};

class $modify(EdPlay, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        ed.mode = EdMode::Off;
        ed.used = false;
        ed.draw = nullptr;
        ed.label = nullptr;
        if (!PlayLayer::init(level, dontCreateObjects)) return false;

        ed.draw = CCDrawNode::create();
        m_objectLayer->addChild(ed.draw, 10000);
        ed.label = CCLabelBMFont::create("", "chatFont.fnt");
        ed.label->setScale(0.55f);
        ed.label->setAnchorPoint({0.f, 1.f});
        ed.label->setPosition({5.f, CCDirector::get()->getWinSize().height - 5.f});
        this->addChild(ed.label, 10000);
        return true;
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        ed.applied = 0;
        ed.dead = false;
        if (ed.used) m_isTestMode = true;          // прохождение не засчитывается
        if (ed.mode != EdMode::Off) {
            m_player1->releaseAllButtons();
            m_player2->releaseAllButtons();
            GameToolbox::fast_srand(1);
        }
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (ed.mode == EdMode::Off || object == m_anticheatSpike)
            return PlayLayer::destroyPlayer(player, object);

        if (ed.noclip) {
            if (ed.rendering && ed.hits.size() < 200) ed.hits.push_back(player->getPosition());
            return;
        }
        if (ed.dead) return;
        ed.dead = true;
        ed.deadTick = tickOf(this);
        if (ed.rendering) ed.hits.push_back(player->getPosition());
    }

    void levelComplete() {
        if (ed.rendering) {
            ed.won = true;
            return;
        }
        if (ed.used) m_isTestMode = true;
        ed.mode = EdMode::Off;
        showLabel();
        PlayLayer::levelComplete();
    }

    void onQuit() {
        ed.mode = EdMode::Off;
        ed.draw = nullptr;
        ed.label = nullptr;
        PlayLayer::onQuit();
    }
};
