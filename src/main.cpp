#include <Geode/Geode.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <gdr/gdr.hpp>
#include <algorithm>
#include <ctime>
#include <map>
#include <unordered_map>

using namespace geode::prelude;

// ================= macro format =================
struct MozInput : gdr::Input {
    bool fix = false;
    float x = 0.f, y = 0.f;
    double vel = 0.0;

    MozInput() = default;
    MozInput(int f, int b, bool p2, bool d) : gdr::Input(f, b, p2, d) {}

    void parseExtension(gdr::json::object_t obj) override {
        if (!obj.contains("mozfix")) return;
        auto& j = obj["mozfix"];
        fix = true;
        x = j.value("x", 0.f);
        y = j.value("y", 0.f);
        vel = j.value("v", 0.0);
    }
    gdr::json::object_t saveExtension() const override {
        gdr::json::object_t obj;
        if (fix) obj["mozfix"] = { {"x", x}, {"y", y}, {"v", vel} };
        return obj;
    }
};

struct MozMacro : gdr::Replay<MozMacro, MozInput> {
    MozMacro() : Replay("MOZ Unit", "1.0.0") {}
};

// ================= state =================
enum class Mode { Idle, Record, Play };

struct Bot {
    Mode mode = Mode::Idle;
    int recSlot = 0;                  // 0 = P1, 1 = P2
    std::vector<MozInput> slot[2];
    bool playSlot[2] = {false, false};
    std::vector<MozInput> queue;
    size_t next = 0;
    bool injecting = false;
    bool resetting = false;
    int levelID = -1;
    float speed = 1.f;
    bool loaded = false;
    std::string levelName;
} g;

// separate sizing for mobile (bigger touch targets) and PC (compact)
#ifdef GEODE_IS_MOBILE
constexpr float UI_W = 450.f, UI_H = 290.f;
#else
constexpr float UI_W = 400.f, UI_H = 260.f;
#endif
constexpr float KX = UI_W / 420.f, KY = UI_H / 270.f;
static CCPoint at(float x, float y) { return {x * KX, y * KY}; }

static int frameOffset() {
    return Mod::get()->getSavedValue<int>("offset", 0);
}

static int curFrame(GJBaseGameLayer* l) {
    return static_cast<int>(l->m_gameState.m_currentProgress);
}

static bool byFrame(MozInput const& a, MozInput const& b) { return a.frame < b.frame; }

static std::vector<MozInput> merged(bool a, bool b) {
    std::vector<MozInput> out;
    if (a) out.insert(out.end(), g.slot[0].begin(), g.slot[0].end());
    if (b) out.insert(out.end(), g.slot[1].begin(), g.slot[1].end());
    std::stable_sort(out.begin(), out.end(), byFrame);
    return out;
}

static void toast(std::string const& msg) {
    Notification::create(msg, NotificationIcon::Info)->show();
}

// ================= files (.gdr) =================
static std::filesystem::path macroDir() {
    auto dir = Mod::get()->getSaveDir() / "macros";
    (void)file::createDirectoryAll(dir);
    return dir;
}

static void saveMacro(bool a, bool b, std::string const& tag) {
    MozMacro m;
    m.inputs = merged(a, b);
    if (m.inputs.empty()) return toast("Nothing to save");
    m.gameVersion = GEODE_COMP_GD_VERSION / 10000.f;
    m.duration = m.inputs.back().frame / m.framerate;
    m.levelInfo.id = g.levelID < 0 ? 0 : g.levelID;
    m.levelInfo.name = g.levelName.empty() ? "level" : g.levelName;
    auto name = fmt::format("{}_{}_{}.gdr", m.levelInfo.id, tag, static_cast<long long>(std::time(nullptr)));
    std::error_code ec;
    for (int n = 2; std::filesystem::exists(macroDir() / name, ec); n++)
        name = fmt::format("{}_{}_{}_{}.gdr", m.levelInfo.id, tag, static_cast<long long>(std::time(nullptr)), n);
    auto res = file::writeBinary(macroDir() / name, m.exportData(false));
    toast(res ? "Saved " + name : "Save failed");
}

static void loadMacro(std::filesystem::path const& path) {
    auto data = file::readBinary(path);
    if (!data) return toast("Cannot read file");
    try {
        std::vector<uint8_t> bytes = data.unwrap();
        auto m = MozMacro::importData(bytes);
        g.slot[0].clear();
        g.slot[1].clear();
        double scale = m.framerate > 0.f ? 240.0 / m.framerate : 1.0;
        std::stable_sort(m.inputs.begin(), m.inputs.end(), byFrame);
        for (auto& in : m.inputs) {
            if (in.button < 1 || in.button > 3) continue;
            in.frame = static_cast<uint32_t>(in.frame * scale + .5);
            g.slot[in.player2 ? 1 : 0].push_back(in);
        }
        g.playSlot[0] = g.playSlot[1] = false;
        g.levelName = m.levelInfo.name;
        g.levelID = m.levelInfo.id;
        g.loaded = true;
        g.mode = Mode::Idle;
        toast(fmt::format("Loaded: P1 {} / P2 {}", g.slot[0].size(), g.slot[1].size()));
    } catch (std::exception const&) {
        toast("Invalid .gdr file");
    }
}

// ================= game control =================
static void restartLevel() {
    auto pl = PlayLayer::get();
    if (!pl) return;
    if (auto pause = CCDirector::get()->getRunningScene()->getChildByType<PauseLayer>(0)) {
        pause->onResume(nullptr);
    }
    pl->resetLevelFromStart();
}

static bool startRecord(int slot) {
    auto pl = PlayLayer::get();
    if (!pl) return toast("Enter a level first"), false;
    if (slot == 1 && !pl->m_levelSettings->m_twoPlayerMode)
        return toast("P2 needs a 2-player level"), false;
    g.mode = Mode::Record;
    g.recSlot = slot;
    g.slot[slot].clear();
    g.playSlot[slot] = false;
    g.playSlot[1 - slot] = !g.slot[1 - slot].empty();
    restartLevel();
    return true;
}

static bool startPlay(bool a, bool b) {
    if (!PlayLayer::get()) return toast("Enter a level first"), false;
    if ((!a || g.slot[0].empty()) && (!b || g.slot[1].empty())) return toast("Macro is empty"), false;
    g.mode = Mode::Play;
    g.playSlot[0] = a;
    g.playSlot[1] = b;
    restartLevel();
    return true;
}

// ================= popup =================
#if GEODE_COMP_GD_VERSION >= 22081
class MozPopup : public Popup {
#else
class MozPopup : public Popup<> {
#endif
    CCNode* m_page = nullptr;
    CCMenu* m_menu = nullptr;
    int m_tab = 0;
    int m_fileP = 0;

public:
    static MozPopup* create() {
        auto p = new MozPopup();
#if GEODE_COMP_GD_VERSION >= 22081
        if (p->init()) {
#else
        if (p->initAnchored(UI_W, UI_H, "square02b_001.png")) {
#endif
            p->autorelease();
            return p;
        }
        delete p;
        return nullptr;
    }

protected:
#if GEODE_COMP_GD_VERSION >= 22081
    bool init() {
        if (!Popup::init(UI_W, UI_H, "square02b_001.png")) return false;
        return build();
    }
#else
    bool setup() override { return build(); }
#endif

    bool build() {
        m_bgSprite->setColor({255, 185, 0});
        this->setTitle("MOZ Unit");

        auto panel = CCScale9Sprite::create("square02b_001.png");
        panel->setColor({60, 40, 0});
        panel->setOpacity(190);
        panel->setContentSize({300.f * KX, 215.f * KY});
        panel->setPosition(at(255.f, 122.f));
        m_mainLayer->addChild(panel);

        rebuild(0.f);
        return true;
    }

    void button(CCMenu* menu, const char* text, CCPoint pos, float scale,
                std::function<void()> fn, const char* bg = "GJ_button_01.png") {
        auto spr = ButtonSprite::create(text, "goldFont.fnt", bg, .8f);
        spr->setScale(scale);
        auto item = CCMenuItemExt::createSpriteExtra(spr, [fn](CCMenuItemSpriteExtra*) { fn(); });
        item->setPosition(pos);
        menu->addChild(item);
    }

    // flat Mega Hack style sidebar tab
    void tabButton(const char* text, CCPoint pos, bool active, int index) {
        CCSize size{82.f * KX, 30.f * KY};
        auto node = CCNode::create();
        node->setContentSize(size);
        auto back = CCScale9Sprite::create("square02b_001.png");
        back->setContentSize({size.width * 2.f, size.height * 2.f});
        back->setScale(.5f);
        back->setPosition({size.width / 2, size.height / 2});
        back->setColor(active ? ccColor3B{255, 240, 120} : ccColor3B{60, 40, 0});
        node->addChild(back);
        auto l = CCLabelBMFont::create(text, "bigFont.fnt");
        l->setPosition({size.width / 2, size.height / 2 + 1.f});
        l->limitLabelWidth(size.width - 10.f, .45f, .1f);
        node->addChild(l);
        auto item = CCMenuItemExt::createSpriteExtra(node, [this, index](CCMenuItemSpriteExtra*) {
            m_tab = index;
            refresh();
        });
        item->setPosition(pos);
        m_menu->addChild(item);
    }

    void label(std::string const& text, CCPoint pos, float scale = .45f) {
        auto l = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
        l->setPosition(pos);
        l->limitLabelWidth(280.f, scale, .1f);
        m_page->addChild(l);
    }

    // rebuild on the next frame so a button never deletes itself while clicked
    void refresh() { this->scheduleOnce(schedule_selector(MozPopup::rebuild), 0.f); }

    void close() { this->onClose(nullptr); }

    void rebuild(float) {
        if (m_page) m_page->removeFromParent();
        m_page = CCNode::create();
        m_mainLayer->addChild(m_page, 5);
        m_menu = CCMenu::create();
        m_menu->setPosition({0.f, 0.f});
        m_page->addChild(m_menu);

        const char* tabs[] = {"Macro", "Players", "Saved", "Tools", "Soon"};
        for (int i = 0; i < 5; i++)
            tabButton(tabs[i], at(52.f, 205.f - i * 40.f), m_tab == i, i);

        if (m_tab == 0) macroTab();
        else if (m_tab == 1) playersTab();
        else if (m_tab == 2) savedTab();
        else if (m_tab == 3) toolsTab();
        else label("Coming Soon", at(255.f, 122.f), .8f);
    }

    void macroTab() {
        label(fmt::format("P1: {} inputs   P2: {} inputs", g.slot[0].size(), g.slot[1].size()), at(255.f, 210.f));
        for (int s = 0; s < 2; s++) {
            float x = s == 0 ? 180.f : 330.f;
            button(m_menu, s ? "Record P2" : "Record P1", at(x, 175.f), .7f, [this, s] {
                if (startRecord(s)) close();
            }, "GJ_button_06.png");
            button(m_menu, s ? "Play P2" : "Play P1", at(x, 138.f), .7f, [this, s] {
                if (startPlay(s == 0, s == 1)) close();
            });
            button(m_menu, s ? "Save P2" : "Save P1", at(x, 101.f), .7f, [s] {
                saveMacro(s == 0, s == 1, s ? "P2" : "P1");
            });
        }
        button(m_menu, "Play Both", at(180.f, 62.f), .65f, [this] {
            if (startPlay(true, true)) close();
        });
        button(m_menu, "Merge + Save", at(330.f, 62.f), .65f, [] {
            if (g.slot[0].empty() || g.slot[1].empty()) return toast("Record P1 and P2 first");
            saveMacro(true, true, "FINAL");
        });
        button(m_menu, "Stop", at(205.f, 30.f), .55f, [] {
            g.mode = Mode::Idle;
            toast("Stopped");
        }, "GJ_button_06.png");
        button(m_menu, fmt::format("Speed x{}", g.speed).c_str(), at(315.f, 30.f), .55f, [this] {
            g.speed = g.speed >= 2.f ? .25f : g.speed * 2.f;
            refresh();
        });
    }

    void toolsTab() {
        label(fmt::format("Playback offset: {}", frameOffset()), at(255.f, 200.f));
        for (int d : {-1, 1}) {
            button(m_menu, d < 0 ? "-1" : "+1", at(255.f + d * 50.f, 170.f), .7f, [this, d] {
                Mod::get()->setSavedValue<int>("offset", std::clamp(frameOffset() + d, -10, 10));
                refresh();
            });
        }
        toggle("Auto Save", "autosave", 125.f);
        toggle("Position Fix", "posfix", 90.f);
        toggle("HUD Label", "hud", 55.f);
    }

    void toggle(const char* name, const char* key, float y) {
        bool on = Mod::get()->getSavedValue<bool>(key, true);
        auto text = fmt::format("{}: {}", name, on ? "ON" : "OFF");
        std::string k = key;
        button(m_menu, text.c_str(), at(255.f, y), .65f, [this, k, on] {
            Mod::get()->setSavedValue<bool>(k, !on);
            refresh();
        }, on ? "GJ_button_01.png" : "GJ_button_06.png");
    }

    void playersTab() {
        bool two = PlayLayer::get() && PlayLayer::get()->m_levelSettings->m_twoPlayerMode;
        label(two ? "2-Player level" : "Not in a 2-Player level", at(255.f, 205.f), .5f);
        for (int s = 0; s < 2; s++) {
            label(fmt::format("Slot {} = player {}: {}", s + 1, s + 1,
                g.slot[s].empty() ? "empty" : fmt::format("{} inputs", g.slot[s].size())),
                at(255.f, 170.f - s * 30.f));
        }
        button(m_menu, "Swap P1 / P2", at(255.f, 90.f), .7f, [this] {
            std::swap(g.slot[0], g.slot[1]);
            for (int s = 0; s < 2; s++)
                for (auto& in : g.slot[s]) {
                    in.player2 = s == 1;
                    in.fix = false; // positions belong to the other player
                }
            g.mode = Mode::Idle;
            g.playSlot[0] = g.playSlot[1] = false;
            refresh();
        });
    }

    void savedTab() {
        std::vector<std::filesystem::path> files;
        std::error_code ec;
        for (auto const& e : std::filesystem::directory_iterator(macroDir(), ec))
            if (e.path().extension() == ".gdr") files.push_back(e.path());
        if (files.empty()) return label("No saved macros", at(255.f, 122.f), .6f);

        std::sort(files.begin(), files.end(), [](auto const& a, auto const& b) {
            std::error_code e1, e2;
            return std::filesystem::last_write_time(a, e1) > std::filesystem::last_write_time(b, e2);
        });
        int pages = (static_cast<int>(files.size()) + 4) / 5;
        m_fileP = std::clamp(m_fileP, 0, pages - 1);
        for (int row = 0; row < 5; row++) {
            size_t i = m_fileP * 5 + row;
            if (i >= files.size()) break;
            float y = 195.f - row * 33.f;
            auto path = files[i];
            auto name = CCLabelBMFont::create(utils::string::pathToString(path.stem()).c_str(), "chatFont.fnt");
            name->setAnchorPoint({0.f, .5f});
            name->setPosition(at(112.f, y));
            name->limitLabelWidth(170.f * KX, .7f, .1f);
            m_page->addChild(name);
            button(m_menu, "Load", at(320.f, y), .5f, [this, path] {
                loadMacro(path);
                m_tab = 0;
                refresh();
            });
            button(m_menu, "X", at(378.f, y), .5f, [this, path] {
                createQuickPopup("Delete", "Delete this macro?", "No", "Yes",
                    [self = Ref(this), path](FLAlertLayer*, bool yes) {
                        if (!yes) return;
                        std::error_code err;
                        std::filesystem::remove(path, err);
                        if (self->getParent()) self->refresh();
                    });
            }, "GJ_button_06.png");
        }
        label(fmt::format("{} / {}", m_fileP + 1, pages), at(255.f, 28.f), .4f);
        for (int d : {-1, 1}) {
            button(m_menu, d < 0 ? "<" : ">", at(255.f + d * 80.f, 28.f), .5f, [this, d] {
                m_fileP += d;
                refresh();
            });
        }
    }
};

static void openMoz() {
    if (auto p = MozPopup::create()) p->show();
}

static void addMozButton(CCNode* layer, char const* menuID) {
    if (layer->getChildByIDRecursive("moz-button"_spr)) return;
    auto menu = layer->getChildByID(menuID);
    bool own = !menu;
    if (own) {
        menu = CCMenu::create();
        menu->setPosition({28.f, CCDirector::get()->getWinSize().height / 2});
        layer->addChild(menu, 50);
    }
    // same size as the neighbouring buttons
    float size = 40.f;
    if (auto first = menu->getChildByType<CCMenuItemSpriteExtra>(0))
        size = first->getScaledContentSize().height;
    auto spr = CCSprite::create("moz.png"_spr);
    if (!spr) return;
    spr->setScale(size / spr->getContentSize().height);
    auto btn = CCMenuItemExt::createSpriteExtra(spr, [](CCMenuItemSpriteExtra*) { openMoz(); });
    btn->setID("moz-button"_spr);
    menu->addChild(btn);
    if (!own) menu->updateLayout();
}

// ================= hooks =================
class $modify(PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        addMozButton(this, "right-button-menu");
    }
};

class $modify(MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        addMozButton(this, "bottom-menu");
        return true;
    }
};

class $modify(CCScheduler) {
    void update(float dt) {
        auto pl = PlayLayer::get();
        CCScheduler::update(pl && !pl->m_isPaused ? dt * g.speed : dt);
    }
};

class $modify(GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        auto pl = PlayLayer::get();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this || g.injecting || g.resetting)
            return GJBaseGameLayer::handleButton(down, button, isPlayer1);

        bool two = m_levelSettings->m_twoPlayerMode;
        if (g.mode == Mode::Record && two) isPlayer1 = g.recSlot == 0;
        int slot = (two && !isPlayer1) ? 1 : 0;

        // ignore real input for a player the macro controls
        if (g.mode != Mode::Idle && g.playSlot[slot]) return;

        if (g.mode == Mode::Record && slot == g.recSlot) {
            MozInput in(curFrame(this), button, slot == 1, down);
            if (auto p = slot ? m_player2 : m_player1) {
                in.fix = true;
                in.x = p->m_position.x;
                in.y = p->m_position.y;
                in.vel = p->m_yVelocity;
            }
            g.slot[slot].push_back(in);
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void playDue() {
        auto pl = PlayLayer::get();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this || g.mode == Mode::Idle) return;
        int frame = curFrame(this);
        int offset = frameOffset();
        while (g.next < g.queue.size() && static_cast<int>(g.queue[g.next].frame) + offset <= frame) {
            auto const& in = g.queue[g.next++];
            auto p = in.player2 ? m_player2 : m_player1;
            if (in.fix && p && offset == 0 && Mod::get()->getSavedValue<bool>("posfix", true)) { // position / velocity fix
                p->m_position = CCPoint{in.x, in.y};
                p->setPosition(CCPoint{in.x, in.y});
                p->m_yVelocity = in.vel;
            }
            g.injecting = true;
            this->handleButton(in.down, in.button, !in.player2);
            g.injecting = false;
        }
    }

#if GEODE_COMP_GD_VERSION >= 22081
    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        this->playDue();
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }
#else
    void processCommands(float dt) {
        this->playDue();
        GJBaseGameLayer::processCommands(dt);
    }
#endif
};

class $modify(MozPlayLayer, PlayLayer) {
    struct Fields {
        std::unordered_map<CheckpointObject*, std::pair<double, double>> vel;
        CCLabelBMFont* hud = nullptr;
    };

    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        int id = level->m_levelID.value();
        // a loaded macro (same id) stays; another level starts clean
        if (g.levelID != id && !g.loaded) {
            g.slot[0].clear();
            g.slot[1].clear();
        }
        g.levelID = id;
        g.levelName = std::string(level->m_levelName);
        g.loaded = false;
        g.mode = Mode::Idle;
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;

        auto hud = CCLabelBMFont::create("", "bigFont.fnt");
        hud->setAnchorPoint({0.f, 1.f});
        hud->setScale(.3f);
        hud->setOpacity(170);
        hud->setPosition({6.f, CCDirector::get()->getWinSize().height - 6.f});
        m_uiLayer->addChild(hud, 100);
        m_fields->hud = hud;
        this->schedule(schedule_selector(MozPlayLayer::updateHud), .1f);
        return true;
    }

    void updateHud(float) {
        std::string text;
        if (!Mod::get()->getSavedValue<bool>("hud", true)) {}
        else if (g.mode == Mode::Record) text = fmt::format("REC P{}", g.recSlot + 1);
        else if (g.mode == Mode::Play) text = "PLAY";
        if (m_fields->hud) m_fields->hud->setString(text.c_str());
    }

    CheckpointObject* createCheckpoint() {
        auto cp = PlayLayer::createCheckpoint();
        if (cp && m_player1 && m_player2)
            m_fields->vel[cp] = {m_player1->m_yVelocity, m_player2->m_yVelocity};
        return cp;
    }

    void resetLevel() {
        g.resetting = true;
        PlayLayer::resetLevel();
        g.resetting = false;

        // practice fix: restore exact velocity of the checkpoint
        if (m_checkpointArray && m_checkpointArray->count() > 0) {
            auto cp = static_cast<CheckpointObject*>(m_checkpointArray->lastObject());
            auto it = m_fields->vel.find(cp);
            if (it != m_fields->vel.end()) {
                m_player1->m_yVelocity = it->second.first;
                m_player2->m_yVelocity = it->second.second;
            }
        }
        if (g.mode == Mode::Idle) return;

        int frame = m_checkpointArray && m_checkpointArray->count() ? curFrame(this) : 0;
        if (g.mode == Mode::Record) {
            auto& s = g.slot[g.recSlot];
            std::erase_if(s, [frame](MozInput const& in) { return static_cast<int>(in.frame) >= frame; });
            // release anything still held at the checkpoint
            std::unordered_map<int, bool> held;
            for (auto const& in : s) held[in.button] = in.down;
            for (auto [button, down] : held)
                if (down) s.emplace_back(frame, button, g.recSlot == 1, false);
        }
        if (g.mode == Mode::Record) {
            // record buttons the game still holds after the respawn
            auto p = g.recSlot ? m_player2 : m_player1;
            if (frame > 0 && p) {
                for (int button = 1; button <= 3; button++) {
                    if (p->m_holdingButtons[button])
                        g.slot[g.recSlot].emplace_back(frame, button, g.recSlot == 1, true);
                }
            }
        }
        g.queue = merged(g.playSlot[0], g.playSlot[1]);
        g.next = 0;
        std::map<std::pair<bool, int>, bool> down;
        while (g.next < g.queue.size() && static_cast<int>(g.queue[g.next].frame) + frameOffset() < frame) {
            auto const& in = g.queue[g.next++];
            down[{in.player2, in.button}] = in.down;
        }
        for (auto const& [key, pressed] : down) {
            if (!pressed) continue;
            g.injecting = true;
            this->handleButton(true, key.second, !key.first);
            g.injecting = false;
        }
    }

    void levelComplete() {
        if (g.mode == Mode::Record) {
            toast(fmt::format("P{} recorded", g.recSlot + 1));
            if (Mod::get()->getSavedValue<bool>("autosave", true))
                saveMacro(g.recSlot == 0, g.recSlot == 1, g.recSlot ? "P2_auto" : "P1_auto");
        }
        g.mode = Mode::Idle;
        PlayLayer::levelComplete();
    }

    void onQuit() {
        g.mode = Mode::Idle;
        PlayLayer::onQuit();
    }
};
