#include <Geode/Geode.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <gdr/gdr.hpp>
#include <algorithm>
#include <cctype>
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
    bool freeze = false;              // frame advance
    bool stepOnce = false;
    int deaths = 0;                   // deaths ignored by noclip
} g;

// separate sizing for mobile (bigger touch targets) and PC (compact)
#ifdef GEODE_IS_MOBILE
constexpr float UI_W = 440.f, UI_H = 281.f;
#else
constexpr float UI_W = 400.f, UI_H = 255.f;
#endif
constexpr float KX = UI_W / 360.f, KY = UI_H / 230.f;
static CCPoint at(float x, float y) { return {x * KX, y * KY}; }

// ================= theme =================
constexpr ccColor3B YELLOW{255, 204, 56};
constexpr ccColor3B DARK{24, 19, 8};
constexpr ccColor3B PANEL{42, 33, 14};
constexpr ccColor3B BUTTON{68, 52, 18};
constexpr ccColor3B RED{255, 80, 80};
constexpr ccColor3B GREY{170, 155, 115};
constexpr ccColor3B EDGE{150, 112, 30};

// rounded box with small corners
static CCScale9Sprite* box(CCSize size, ccColor3B color, CCPoint pos) {
    auto b = CCScale9Sprite::create("square02b_001.png");
    b->setContentSize({size.width * 4.f, size.height * 4.f});
    b->setScale(.25f);
    b->setColor(color);
    b->setPosition(pos);
    return b;
}

// rounded box with a colored outline
static CCNode* frame(CCSize size, ccColor3B edge, ccColor3B fill, float border = 1.2f) {
    auto node = CCNode::create();
    node->setContentSize(size);
    node->setAnchorPoint({.5f, .5f});
    CCPoint mid{size.width / 2, size.height / 2};
    node->addChild(box(size, edge, mid));
    node->addChild(box({size.width - border * 2, size.height - border * 2}, fill, mid));
    return node;
}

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

static bool opt(const char* key) {
    return Mod::get()->getSavedValue<bool>(key, false);
}

static int clickInterval() {
    return std::clamp(Mod::get()->getSavedValue<int>("cps-frames", 12), 2, 120);
}

// any tool that changes how the level plays: progress is not saved then
static bool toolsActive() {
    return opt("swift") || opt("clicker") || opt("wavelock") || opt("frameadv") ||
           opt("noclip-all") || g.speed < 1.f;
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
    std::string title;
    for (char c : g.levelName)
        if (std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '-' || c == '_') title += c;
    if (title.empty()) title = "level";
    std::string kind = tag.starts_with("P1") ? "P1" : tag.starts_with("P2") ? "P2" : "FULL";
    auto name = fmt::format("{} [{}] {}.gdr", title, m.levelInfo.id, kind);
    std::error_code ec;
    for (int n = 2; std::filesystem::exists(macroDir() / name, ec); n++)
        name = fmt::format("{} [{}] {} ({}).gdr", title, m.levelInfo.id, kind, n);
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
    // runs next frame, after the popup is fully closed, so its touch lock
    // is gone before the pause layer is removed
    queueInMainThread([] {
        auto pl = PlayLayer::get();
        if (!pl) return;
        if (auto pause = CCDirector::get()->getRunningScene()->getChildByType<PauseLayer>(0)) {
            pause->onResume(nullptr);
        }
        pl->resetLevelFromStart();
    });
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
    int m_kind = 0; // saved list: 0 full, 1 p1, 2 p2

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
        this->setTitle("MOZ Unit", "bigFont.fnt", .65f);
        m_title->setColor(YELLOW);
        m_bgSprite->setVisible(false);

        auto bg = frame({UI_W, UI_H}, YELLOW, DARK, 1.5f);
        bg->setPosition({UI_W / 2, UI_H / 2});
        m_mainLayer->addChild(bg, -2);

        line(m_mainLayer, at(12.f, 170.f), 336.f * KX);
        rebuild(0.f);
        return true;
    }

    static void line(CCNode* parent, CCPoint pos, float width) {
        auto l = CCLayerColor::create({255, 190, 40, 170}, width, 1.f);
        l->setPosition(pos);
        parent->addChild(l, 1);
    }

    // small "i" button that explains a feature
    void info(float x, float y, const char* title, const char* text) {
        auto spr = CCSprite::createWithSpriteFrameName("GJ_infoIcon_001.png");
        if (!spr) return;
        spr->setScale(.45f);
        auto item = CCMenuItemExt::createSpriteExtra(spr, [title, text](CCMenuItemSpriteExtra*) {
            createQuickPopup(title, text, "Close", nullptr, [](FLAlertLayer*, bool) {});
        });
        item->setPosition(at(x, y));
        m_menu->addChild(item);
    }

    void card(float x, float y, float w, float h) {
        auto c = frame({w * KX, h * KY}, EDGE, PANEL, 1.f);
        c->setPosition(at(x, y));
        m_page->addChild(c, -1);
    }

    void button(const char* text, float x, float y, float w, std::function<void()> fn,
                ccColor3B edge = EDGE, ccColor3B fill = BUTTON, ccColor3B textColor = {255, 255, 255}) {
        CCSize size{w * KX, 21.f * KY};
        auto node = frame(size, edge, fill, 1.f);
        auto l = CCLabelBMFont::create(text, "bigFont.fnt");
        l->setPosition({size.width / 2, size.height / 2 + 1.f});
        l->limitLabelWidth(size.width - 10.f, .4f, .1f);
        l->setColor(textColor);
        node->addChild(l);
        auto item = CCMenuItemExt::createSpriteExtra(node, [fn](CCMenuItemSpriteExtra*) { fn(); });
        item->setPosition(at(x, y));
        m_menu->addChild(item);
    }

    CCLabelBMFont* label(std::string const& text, float x, float y, float scale = .4f,
                         ccColor3B color = {255, 255, 255}, float maxW = 320.f) {
        auto l = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
        l->setPosition(at(x, y));
        l->limitLabelWidth(maxW * KX, scale, .1f);
        l->setColor(color);
        m_page->addChild(l);
        return l;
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
        m_page->addChild(m_menu, 1);

        // tab bar
        const char* tabs[] = {"Macro", "Players", "Saved", "Super", "Tools"};
        for (int i = 0; i < 5; i++) {
            bool on = m_tab == i;
            button(tabs[i], 46.f + i * 67.f, 184.f, 63.f, [this, i] {
                m_tab = i;
                refresh();
            }, on ? YELLOW : EDGE, on ? YELLOW : ccColor3B{105, 78, 22}, on ? DARK : ccColor3B{255, 236, 170});
        }

        if (m_tab == 0) macroTab();
        else if (m_tab == 1) playersTab();
        else if (m_tab == 2) savedTab();
        else if (m_tab == 3) superTab();
        else toolsTab();
    }

    void macroTab() {
        for (int s = 0; s < 2; s++) {
            float x = s == 0 ? 95.f : 265.f;
            card(x, 101.f, 162.f, 124.f);
            label(s ? "PLAYER 2" : "PLAYER 1", x, 150.f, .42f, YELLOW, 140.f);
            info(x + 68.f, 150.f, s ? "Player 2" : "Player 1",
                "<cy>Record</c>: restarts and records this player's clicks.\n"
                "<cy>Play</c>: replays them.\n<cy>Save</c>: writes a .gdr file.");
            label(fmt::format("{} inputs", g.slot[s].size()), x, 134.f, .28f, GREY, 140.f);
            button("Record", x, 112.f, 136.f, [this, s] {
                if (startRecord(s)) close();
            }, RED);
            button("Play", x, 86.f, 136.f, [this, s] {
                if (startPlay(s == 0, s == 1)) close();
            }, YELLOW);
            button("Save", x, 60.f, 136.f, [s] {
                saveMacro(s == 0, s == 1, s ? "P2" : "P1");
            });
        }
        info(348.f, 22.f, "Bottom buttons",
            "<cy>Play Both</c>: replays P1 and P2 together.\n<cy>Merge+Save</c>: saves one full bot.\n"
            "<cy>Stop</c>: turns the bot off.\n<cy>Speed</c>: game and music speed.");
        button("Play Both", 53.f, 22.f, 80.f, [this] {
            if (startPlay(true, true)) close();
        }, YELLOW);
        button("Merge+Save", 138.f, 22.f, 80.f, [] {
            if (g.slot[0].empty() || g.slot[1].empty()) return toast("Record P1 and P2 first");
            saveMacro(true, true, "FINAL");
        });
        button("Stop", 223.f, 22.f, 80.f, [] {
            g.mode = Mode::Idle;
            toast("Stopped");
        }, RED);
        button(fmt::format("Speed x{}", g.speed).c_str(), 308.f, 22.f, 80.f, [this] {
            g.speed = g.speed >= 2.f ? .25f : g.speed * 2.f;
            refresh();
        });
    }

    void toolsTab() {
        card(180.f, 138.f, 336.f, 46.f);
        label(fmt::format("Playback offset: {}", frameOffset()), 180.f, 138.f, .38f, {255, 255, 255}, 190.f);
        for (int d : {-1, 1}) {
            button(d < 0 ? "-1" : "+1", 180.f + d * 135.f, 138.f, 44.f, [this, d] {
                Mod::get()->setSavedValue<int>("offset", std::clamp(frameOffset() + d, -10, 10));
                refresh();
            }, YELLOW);
        }
        info(245.f, 152.f, "Playback offset", "Shifts every replayed click by some frames. Use it if the bot clicks early or late. Position fix is off while it is not 0.");
        info(168.f, 100.f, "Auto Save", "Saves your recording when you finish the level.");
        info(338.f, 100.f, "Position Fix", "Puts the player back on the recorded position at every click so the replay does not drift.");
        info(168.f, 52.f, "HUD Label", "Shows REC or PLAY in the top left corner.");
        info(338.f, 52.f, "Hide Other", "2-player levels: the player the bot is not using is hidden and cannot die.");
        toggle("Auto Save", "autosave", 95.f, 88.f);
        toggle("Position Fix", "posfix", 265.f, 88.f);
        toggle("HUD Label", "hud", 95.f, 40.f);
        toggle("Hide Other", "noclip", 265.f, 40.f);
    }

    // setting card with its name on the left and an ON / OFF switch on the right
    void superTab() {
        struct Tool { const char* name; const char* key; const char* help; };
        static const Tool tools[] = {
            {"Swift Click", "swift", "Every press is released on the same frame. Makes swift clicks easy."},
            {"Auto Clicker", "clicker", "Clicks by itself at a fixed frame interval. Set the interval below. Recorded like real clicks."},
            {"Wave Gravity Lock", "wavelock", "While you are the wave, gravity portals, pads and orbs cannot flip gravity. Keep it on when replaying."},
            {"Frame Advance", "frameadv", "The level is frozen. Tap STEP on the left to move one frame. Hold your click while stepping."},
            {"Noclip", "noclip-all", "You cannot die. The HUD counts ignored hits so you can find the hard spots."},
        };
        for (int i = 0; i < 5; i++) {
            float x = i % 2 ? 265.f : 95.f;
            float y = 147.f - (i / 2) * 42.f;
            toggle(tools[i].name, tools[i].key, x, y, false);
            info(x - 72.f, y + 14.f, tools[i].name, tools[i].help);
        }
        card(265.f, 63.f, 162.f, 38.f);
        label(fmt::format("Every {}f", clickInterval()), 265.f, 63.f, .3f, {255, 255, 255}, 70.f);
        for (int d : {-1, 1}) {
            button(d < 0 ? "-" : "+", 265.f + d * 58.f, 63.f, 30.f, [this, d] {
                Mod::get()->setSavedValue<int>("cps-frames", std::clamp(clickInterval() + d * 2, 2, 120));
                refresh();
            }, YELLOW);
        }
        label("Using any tool = progress is not saved", 180.f, 18.f, .28f, GREY);
    }

    void toggle(const char* name, const char* key, float x, float y, bool def = true) {
        bool on = Mod::get()->getSavedValue<bool>(key, def);
        card(x, y, 162.f, 38.f);
        label(name, x - 24.f, y, .34f, {255, 255, 255}, 98.f);
        std::string k = key;
        button(on ? "ON" : "OFF", x + 53.f, y, 44.f, [this, k, on] {
            Mod::get()->setSavedValue<bool>(k, !on);
            refresh();
        }, on ? YELLOW : GREY, on ? YELLOW : BUTTON, on ? DARK : GREY);
    }

    void playersTab() {
        bool two = PlayLayer::get() && PlayLayer::get()->m_levelSettings->m_twoPlayerMode;
        label(two ? "2-Player level" : "Not in a 2-Player level", 180.f, 148.f, .4f, two ? YELLOW : GREY);
        for (int s = 0; s < 2; s++) {
            float y = 115.f - s * 36.f;
            card(180.f, y, 336.f, 30.f);
            label(fmt::format("Player {}: {}", s + 1,
                g.slot[s].empty() ? "empty" : fmt::format("{} inputs", g.slot[s].size())),
                180.f, y, .38f);
        }
        button("Swap P1 / P2", 180.f, 30.f, 160.f, [this] {
            std::swap(g.slot[0], g.slot[1]);
            for (int s = 0; s < 2; s++)
                for (auto& in : g.slot[s]) {
                    in.player2 = s == 1;
                    in.fix = false; // positions belong to the other player
                }
            g.mode = Mode::Idle;
            g.playSlot[0] = g.playSlot[1] = false;
            refresh();
        }, YELLOW);
    }

    void savedTab() {
        std::vector<std::filesystem::path> files;
        std::error_code ec;
        for (auto const& e : std::filesystem::directory_iterator(macroDir(), ec))
            if (e.path().extension() == ".gdr") files.push_back(e.path());
        const char* kinds[] = {"Full Bot", "P1 Bot", "P2 Bot"};
        for (int k = 0; k < 3; k++) {
            bool on = m_kind == k;
            button(kinds[k], 80.f + k * 100.f, 157.f, 92.f, [this, k] {
                m_kind = k;
                m_fileP = 0;
                refresh();
            }, YELLOW, on ? YELLOW : BUTTON, on ? DARK : ccColor3B{255, 255, 255});
        }
        std::erase_if(files, [this](std::filesystem::path const& path) {
            auto stem = utils::string::pathToString(path.stem());
            auto has = [&stem](const char* a, const char* b) {
                return stem.find(a) != std::string::npos || stem.find(b) != std::string::npos;
            };
            // new names end in "] P1", old ones look like "id_P1_time"
            int kind = has("] P1", "_P1") ? 1 : has("] P2", "_P2") ? 2 : 0;
            return kind != m_kind;
        });
        if (files.empty()) {
            label("No saved macros here", 180.f, 90.f, .45f, GREY);
            return;
        }

        std::sort(files.begin(), files.end(), [](auto const& a, auto const& b) {
            std::error_code e1, e2;
            return std::filesystem::last_write_time(a, e1) > std::filesystem::last_write_time(b, e2);
        });
        int pages = (static_cast<int>(files.size()) + 3) / 4;
        m_fileP = std::clamp(m_fileP, 0, pages - 1);
        for (int row = 0; row < 4; row++) {
            size_t i = m_fileP * 4 + row;
            if (i >= files.size()) break;
            float y = 128.f - row * 27.f;
            auto path = files[i];
            card(180.f, y, 336.f, 24.f);
            auto name = CCLabelBMFont::create(utils::string::pathToString(path.stem()).c_str(), "chatFont.fnt");
            name->setAnchorPoint({0.f, .5f});
            name->setPosition(at(22.f, y));
            name->limitLabelWidth(210.f * KX, .65f, .1f);
            m_page->addChild(name);
            button("Load", 280.f, y, 52.f, [this, path] {
                loadMacro(path);
                m_tab = 0;
                refresh();
            }, YELLOW);
            button("X", 328.f, y, 28.f, [this, path] {
                createQuickPopup("Delete", "Delete this macro?", "No", "Yes",
                    [self = Ref(this), path](FLAlertLayer*, bool yes) {
                        if (!yes) return;
                        std::error_code err;
                        std::filesystem::remove(path, err);
                        if (self->getParent()) self->refresh();
                    });
            }, RED);
        }
        label(fmt::format("{} / {}", m_fileP + 1, pages), 180.f, 20.f, .35f, GREY);
        for (int d : {-1, 1}) {
            button(d < 0 ? "<" : ">", 180.f + d * 70.f, 20.f, 40.f, [this, d] {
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
    // GD's creator hammer on the orange badge of the banana
    if (auto hammer = CCSprite::createWithSpriteFrameName("GJ_hammerIcon_001.png")) {
        auto area = spr->getContentSize();
        hammer->setScale(area.height * .22f / hammer->getContentSize().height);
        hammer->setPosition({area.width * .3125f, area.height * .225f});
        spr->addChild(hammer);
    }
    spr->setScale(size / spr->getContentSize().height);
    auto btn = CCMenuItemExt::createSpriteExtra(spr, [](CCMenuItemSpriteExtra*) { openMoz(); });
    btn->setID("moz-button"_spr);
    menu->addChild(btn);
    if (!own) menu->updateLayout();
}

// the slot the bot is not using in a 2-player level (-1 = none)
static int unusedSlot(GJBaseGameLayer* l) {
    if (g.mode == Mode::Idle || !l->m_levelSettings->m_twoPlayerMode) return -1;
    if (!Mod::get()->getSavedValue<bool>("noclip", true)) return -1;
    if (g.mode == Mode::Record) return 1 - g.recSlot;
    if (g.playSlot[0] != g.playSlot[1]) return g.playSlot[0] ? 1 : 0;
    return -1;
}

// trails and particles are separate nodes, so they are hidden one by one
static void showPlayer(PlayerObject* p, bool show) {
    CCNode* nodes[] = {
        p, p->m_regularTrail, p->m_shipStreak, p->m_waveTrail, p->m_ghostTrail,
        p->m_playerGroundParticles, p->m_trailingParticles, p->m_shipClickParticles,
        p->m_vehicleGroundParticles, p->m_ufoClickParticles, p->m_robotBurstParticles,
        p->m_dashParticles, p->m_swingBurstParticles1, p->m_swingBurstParticles2,
        p->m_landParticles0, p->m_landParticles1
    };
    for (auto node : nodes)
        if (node) node->setVisible(show);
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

class $modify(PlayerObject) {
    void flipGravity(bool flip, bool noEffects) {
        auto pl = PlayLayer::get();
        if (pl && m_isDart && opt("wavelock") && (this == pl->m_player1 || this == pl->m_player2)) return;
        PlayerObject::flipGravity(flip, noEffects);
    }
};

class $modify(CCScheduler) {
    void update(float dt) {
        auto pl = PlayLayer::get();
        bool running = pl && !pl->m_isPaused;
        // music follows the speed; only touched when it has to change
        static float applied = 1.f;
        float want = running ? g.speed : 1.f;
        if (want != applied) {
            if (auto audio = FMODAudioEngine::sharedEngine()) {
                FMOD::ChannelGroup* master = nullptr;
                if (audio->m_system && audio->m_system->getMasterChannelGroup(&master) == FMOD_OK && master) {
                    master->setPitch(want);
                    applied = want;
                }
            }
        }
        // at 1x leave dt alone so external speedhacks keep working
        CCScheduler::update(running && g.speed != 1.f ? dt * g.speed : dt);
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
        if (down && opt("swift")) this->handleButton(false, button, isPlayer1);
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

    void autoClick() {
        auto pl = PlayLayer::get();
        if (!opt("clicker") || !pl || static_cast<GJBaseGameLayer*>(pl) != this) return;
        if (g.mode == Mode::Play || m_player1->m_isDead) return;
        int every = clickInterval();
        int step = curFrame(this) % every;
        if (step == 0) this->handleButton(true, 1, true);
        else if (step == every / 2 && !opt("swift")) this->handleButton(false, 1, true);
    }

    void update(float dt) {
        auto pl = PlayLayer::get();
        if (pl && static_cast<GJBaseGameLayer*>(pl) == this && opt("frameadv")) {
            if (!g.stepOnce) return;
            g.stepOnce = false;
            dt = 1.01f / 240.f;
        }
        GJBaseGameLayer::update(dt);
    }

#if GEODE_COMP_GD_VERSION >= 22081
    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        this->autoClick();
        this->playDue();
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }
#else
    void processCommands(float dt) {
        this->autoClick();
        this->playDue();
        GJBaseGameLayer::processCommands(dt);
    }
#endif
};

class $modify(MozPlayLayer, PlayLayer) {
    struct Fields {
        std::unordered_map<CheckpointObject*, std::pair<double, double>> vel;
        CCLabelBMFont* hud = nullptr;
        bool noclipped = false; // this attempt used noclip: don't save progress
        int hidden = -1;        // player slot currently hidden
        CCMenu* step = nullptr;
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

        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        auto spr = ButtonSprite::create("STEP", "bigFont.fnt", "GJ_button_02.png", .8f);
        spr->setScale(.7f);
        auto item = CCMenuItemExt::createSpriteExtra(spr, [](CCMenuItemSpriteExtra*) { g.stepOnce = true; });
        item->setPosition({40.f, CCDirector::get()->getWinSize().height * .65f});
        menu->addChild(item);
        menu->setVisible(opt("frameadv"));
        m_uiLayer->addChild(menu, 100);
        m_fields->step = menu;
        return true;
    }

    void updateHud(float) {
        std::string text;
        if (!Mod::get()->getSavedValue<bool>("hud", true)) {}
        else if (g.mode == Mode::Record) text = fmt::format("REC P{}", g.recSlot + 1);
        else if (g.mode == Mode::Play) text = "PLAY";
        if (opt("noclip-all") && Mod::get()->getSavedValue<bool>("hud", true))
            text += fmt::format("  NOCLIP hits: {}", g.deaths);
        if (m_fields->hud) m_fields->hud->setString(text.c_str());
        if (m_fields->step) m_fields->step->setVisible(opt("frameadv"));
    }

    CheckpointObject* createCheckpoint() {
        auto cp = PlayLayer::createCheckpoint();
        if (cp && m_player1 && m_player2)
            m_fields->vel[cp] = {m_player1->m_yVelocity, m_player2->m_yVelocity};
        return cp;
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        if (toolsActive()) m_fields->noclipped = true;
        int slot = unusedSlot(this);
        int old = m_fields->hidden;
        if (old >= 0 && old != slot) {
            // player 2 only exists on screen during dual mode
            if (auto p = old ? m_player2 : m_player1)
                showPlayer(p, old == 0 || m_gameState.m_isDualMode);
        }
        if (slot >= 0) {
            if (auto p = slot ? m_player2 : m_player1) showPlayer(p, false);
        }
        m_fields->hidden = slot;
    }

    // the unused player can't die either
    void destroyPlayer(PlayerObject* player, GameObject* object) {
        int slot = unusedSlot(this);
        if (slot >= 0 && object != m_anticheatSpike &&
            player == (slot ? m_player2 : m_player1)) {
            m_fields->noclipped = true;
            return;
        }
        if (opt("noclip-all") && object != m_anticheatSpike) {
            // count new hits, not every frame spent inside a hazard
            static int lastHit = -100;
            int now = curFrame(this);
            if (now - lastHit > 1 || now < lastHit) g.deaths++;
            lastHit = now;
            m_fields->noclipped = true;
            return;
        }
        bool test = m_isTestMode;
        if (m_fields->noclipped || toolsActive()) m_isTestMode = true;
        PlayLayer::destroyPlayer(player, object);
        m_isTestMode = test;
    }

    void resetLevel() {
        // checkpoints of a noclipped run stay marked until a restart from zero
        if (!m_checkpointArray || m_checkpointArray->count() == 0) m_fields->noclipped = false;
        g.resetting = true;
        g.deaths = 0;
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
        bool test = m_isTestMode;
        if (m_fields->noclipped || toolsActive()) m_isTestMode = true;
        PlayLayer::levelComplete();
        m_isTestMode = test;
    }

    void onQuit() {
        g.mode = Mode::Idle;
        PlayLayer::onQuit();
    }
};
