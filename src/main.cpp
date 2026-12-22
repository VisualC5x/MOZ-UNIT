#include <Geode/Geode.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/PlayerObject.hpp>
#if GEODE_COMP_GD_VERSION >= 22090
#include <Geode/utils/Keyboard.hpp>
#else
#include <Geode/modify/CCKeyboardDispatcher.hpp>
#endif
#include <Geode/utils/web.hpp>
#if GEODE_COMP_GD_VERSION >= 22081
#include <Geode/utils/async.hpp>
#endif
#include <Geode/binding/FMODAudioEngine.hpp>
#include <chrono>
#include <cmath>
#include <Geode/modify/EditorUI.hpp>
#include <Geode/ui/ScrollLayer.hpp>
#include <Geode/ui/TextInput.hpp>
#include <gdr/gdr.hpp>
#include <algorithm>
#include <cctype>
#include <ctime>
#include <map>
#include <unordered_map>

using namespace geode::prelude;

// Geode v6 uses asp::fs paths, older versions use std::filesystem
#if GEODE_COMP_GD_VERSION >= 22090
#include <asp/fs/std.hpp>
static auto toGeode(std::filesystem::path const& p) { return asp::fs::Path::fromStdPath(p); }
static std::filesystem::path toStd(asp::fs::Path const& p) { return p.toStdPath().unwrapOr(std::filesystem::path{}); }
#else
static std::filesystem::path const& toGeode(std::filesystem::path const& p) { return p; }
static std::filesystem::path toStd(std::filesystem::path const& p) { return p; }
#endif
static std::string pathText(std::filesystem::path const& p) {
    auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

// video encoder: ffmpeg.exe on Windows 2.207 / 2.209, the FFmpeg API mod elsewhere
#if defined(GEODE_IS_ANDROID)
#define MOZ_NO_RENDER
#elif defined(GEODE_IS_WINDOWS) && GEODE_COMP_GD_VERSION != 22081
#define MOZ_FFMPEG_EXE
#include <Windows.h>
#elif GEODE_COMP_GD_VERSION >= 22090
#include "ffmpeg/events.hpp"
#else
#include <eclipse.ffmpeg-api/include/events.hpp>
#endif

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

struct Pt { int frame; float x, y; double vel; float rot = -100000.f; }; // rot unset in old files

struct MozMacro : gdr::Replay<MozMacro, MozInput> {
    std::vector<Pt> path[2];
    MozMacro() : Replay("MOZ Unit", "1.0.0") {}

    void parseExtension(gdr::json::object_t obj) override {
        if (!obj.contains("mozpath")) return;
        auto& all = obj["mozpath"];
        for (size_t sl = 0; sl < 2 && sl < all.size(); sl++)
            for (auto& e : all[sl])
                if (e.is_array() && e.size() >= 4)
                    path[sl].push_back({e[0].get<int>(), e[1].get<float>(), e[2].get<float>(), e[3].get<double>(),
                        e.size() > 4 ? e[4].get<float>() : -100000.f});
    }
    gdr::json::object_t saveExtension() const override {
        gdr::json::object_t obj;
        if (path[0].empty() && path[1].empty()) return obj;
        auto all = gdr::json::array();
        for (int sl = 0; sl < 2; sl++) {
            auto list = gdr::json::array();
            for (auto const& p : path[sl]) list.push_back({p.frame, p.x, p.y, p.vel, p.rot});
            all.push_back(list);
        }
        obj["mozpath"] = all;
        return obj;
    }
};

// a replay may only correct small drift, never carry a player across the screen
static bool closeTo(PlayerObject* p, float x, float y) {
    return std::abs(p->m_position.x - x) < 30.f && std::abs(p->m_position.y - y) < 30.f;
}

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
    bool held = false;                // jump held by the user (Auto Swift)
    bool autoInput = false;
    bool autoHeld = false;            // Auto Clicker is holding the button
    int autoFrame = -1;               // last frame Auto Clicker / Auto Swift acted on
    int swiftFrame[2] = {-100, -100}; // frame of the last swift release
    int lastClick = -1;               // frame of the last press
    std::string death;                // last death info
    float slow = 1.f;                 // section slowmo factor
    bool pressed = false;             // click overlay state
    int source[4] = {-1, -1, -1, -1}; // side holding each button while recording
    bool lead = false;                // P1 is replayed only until the dual part starts
    bool fillP1 = false;              // P2 recording without a P1: keep the clicks before the split
    std::vector<int> presses;         // frames of recent presses
    bool simple = false;              // Simple Macro: both players as they are played
    std::vector<MozInput> best[2];    // longest attempt, so a death does not lose it
    bool inTick = false;              // inside processCommands
    int tickFrame = 0;                // frame at the start of that tick
    std::vector<Pt> path[2], bestPath[2];
    int stepKey = 0;                  // frame step keys being held
    int session = 0;                  // changes with every new recording or loaded file
    float stepWait = 0.f;
} g;

// the content is laid out on 360 x 230, the window adds a margin around it
constexpr float UI_W = 396.f, UI_H = 256.f;
constexpr float KX = 1.f, KY = 1.f;
static CCPoint at(float x, float y) { return {x + 18.f, y + 12.f}; }

// ================= theme =================
static ccColor3B YELLOW{255, 240, 0};       // accent, chosen in Tools
struct Accent { const char* name; ccColor3B color; };
static const Accent ACCENTS[] = {
    {"Banana", {255, 240, 0}}, {"Sky", {90, 200, 255}}, {"Mint", {90, 235, 170}},
    {"Pink", {255, 130, 190}}, {"Orange", {255, 165, 70}},
};
constexpr ccColor3B DARK{8, 8, 8};
constexpr ccColor3B PANEL{18, 18, 18};
constexpr ccColor3B BUTTON{30, 30, 30};
constexpr ccColor3B RED{255, 110, 80};
constexpr ccColor3B GREY{160, 160, 160};
constexpr ccColor3B EDGE{48, 48, 48};      // pale banana orange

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

// soft top-to-bottom shine over a rounded box
static CCLayerGradient* shade(CCSize size, ccColor4B top, ccColor4B bottom, CCPoint mid) {
    auto l = CCLayerGradient::create(top, bottom);
    l->setContentSize(size);
    l->setPosition({mid.x - size.width / 2, mid.y - size.height / 2});
    return l;
}

// frame window analyzer: replays the macro with one click shifted at a time
struct Mark { CCPoint pos; int frame = 0; int window = 0; bool p2 = false; };
struct Analyzer {
    bool on = false, died = false, waiting = false;
    std::vector<size_t> clicks;     // indices of presses in the merged macro
    CCPoint pos;                    // where the tested click happened
    size_t i = 0;
    int d = 0, phase = 0, good = 0, target = 0;
    float oldSpeed = 1.f;
    std::vector<Mark> marks;
    int level = -1;
} an;

static constexpr int MAX_SHIFT = 12;

static void stopAnalysis(std::string const& msg);

static int frameOffset() {
    return an.on ? 0 : Mod::get()->getSavedValue<int>("offset", 0);
}

static int curFrame(GJBaseGameLayer* l) {
    return static_cast<int>(l->m_gameState.m_currentProgress);
}

// Frame Fix: the replayed player is locked onto the recorded path, on any level
static bool pathMode() {
    return g.mode == Mode::Play && !an.on && frameOffset() == 0 &&
        Mod::get()->getSavedValue<bool>("framefix", true);
}

// is this icon (0 = P1, 1 = P2) being carried by the path right now?
static bool pathLocked(GJBaseGameLayer* l, int sl) {
    if (!pathMode()) return false;
    int own = l->m_levelSettings->m_twoPlayerMode ? sl : 0;
    auto const& path = g.path[sl];
    int frame = curFrame(l);
    return g.playSlot[own] && !path.empty() && frame >= path.front().frame && frame <= path.back().frame + 1;
}

// inputs are stamped with the same clock the playback reads them with
static int recFrame(GJBaseGameLayer* l) { return g.inTick ? g.tickFrame : curFrame(l); }

static bool byFrame(MozInput const& a, MozInput const& b) { return a.frame < b.frame; }

static int lastFrame(std::vector<MozInput> const& v) { return v.empty() ? -1 : static_cast<int>(v.back().frame); }

static int reach(std::vector<MozInput> const& v, std::vector<Pt> const& path) {
    return std::max(lastFrame(v), path.empty() ? -1 : path.back().frame);
}

// a longer attempt that was lost by dying wins over the current one
static bool useBest(int sl) {
    return reach(g.best[sl], g.bestPath[sl]) > reach(g.slot[sl], g.path[sl]);
}
static std::vector<MozInput> const& kept(int sl) { return useBest(sl) ? g.best[sl] : g.slot[sl]; }
static std::vector<Pt> const& keptPath(int sl) { return useBest(sl) ? g.bestPath[sl] : g.path[sl]; }
static size_t shownCount(int sl) {
    // in Practice a death never lowers the count: the longest attempt is shown
    auto pl = PlayLayer::get();
    if (g.mode == Mode::Record && !(pl && pl->m_isPracticeMode)) return g.slot[sl].size();
    return kept(sl).size();
}

static void keepBest(bool a, bool b) {
    bool const use[2] = {a && useBest(0), b && useBest(1)}; // decided before anything is copied
    for (int sl = 0; sl < 2; sl++)
        if (use[sl]) {
            g.slot[sl] = g.best[sl];
            g.path[sl] = g.bestPath[sl];
        }
}

static void clearSlot(int sl) {
    if (!g.slot[sl].empty()) geode::log::info("clear P{}: {} inputs", sl + 1, g.slot[sl].size());
    g.slot[sl].clear();
    g.best[sl].clear();
    g.path[sl].clear();
    g.bestPath[sl].clear();
}

static void clearPaths() {
    for (int sl = 0; sl < 2; sl++) {
        g.path[sl].clear();
        g.bestPath[sl].clear();
        for (auto& in : g.slot[sl]) in.fix = false;
    }
}

static std::vector<MozInput> merged(bool a, bool b) {
    std::vector<MozInput> out;
    if (a) out.insert(out.end(), g.slot[0].begin(), g.slot[0].end());
    if (b) out.insert(out.end(), g.slot[1].begin(), g.slot[1].end());
    std::stable_sort(out.begin(), out.end(), byFrame);
    return out;
}

static void toast(std::string const& msg) {
    // the same message is not stacked again and again
    static std::string last;
    static auto when = std::chrono::steady_clock::time_point{};
    auto now = std::chrono::steady_clock::now();
    if (msg == last && now - when < std::chrono::milliseconds(1500)) return;
    last = msg;
    when = now;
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
    for (auto k : {"swift", "autoswift", "clicker", "wavelock", "gravlock", "padfreeze",
                   "frameadv", "noclip-all", "autocp", "hitboxes", "layout", "section", "startpos"})
        if (opt(k)) return true;
    return g.speed < 1.f;
}

static int saved(const char* key, int def) { return Mod::get()->getSavedValue<int>(key, def); }
static void store(const char* key, int v) { Mod::get()->setSavedValue<int>(key, v); }
static int macroTps() { return std::clamp(saved("tps", 240), 60, 10000); }

// layout mode palette
struct Swatch { const char* name; ccColor3B color; };
static const Swatch SWATCHES[] = {
    {"Blue", {40, 125, 255}}, {"Dark Blue", {0, 80, 205}}, {"Black", {0, 0, 0}},
    {"White", {255, 255, 255}}, {"Banana", {255, 240, 0}}, {"Orange", {255, 160, 50}},
    {"Green", {60, 200, 100}}, {"Purple", {130, 80, 220}}, {"Grey", {90, 90, 100}},
};
static int swatchIndex(const char* key, int def) { return std::clamp(saved(key, def), 0, 8); }
static ccColor3B swatch(const char* key, int def) { return SWATCHES[swatchIndex(key, def)].color; }

static void applyFps() {
    static double original = 0.0;
    auto director = CCDirector::get();
    if (opt("fps-on")) {
        if (original == 0.0) original = director->getAnimationInterval();
        director->setAnimationInterval(1.0 / std::clamp(saved("fps", 240), 30, 1000));
    } else if (original != 0.0) {
        director->setAnimationInterval(original);
        original = 0.0;
    }
}

// ================= files (.gdr) =================
static std::filesystem::path macroDir() {
    auto dir = toStd(Mod::get()->getSaveDir()) / "macros";
    (void)file::createDirectoryAll(toGeode(dir));
    return dir;
}

static std::filesystem::path saveMacro(bool a, bool b, std::string const& tag) {
    MozMacro m;
    if (a) m.inputs = kept(0);
    if (b) m.inputs.insert(m.inputs.end(), kept(1).begin(), kept(1).end());
    std::stable_sort(m.inputs.begin(), m.inputs.end(), byFrame);
    if (a) m.path[0] = keptPath(0);
    // outside 2-player levels the second dual icon follows the first one
    if (b || (a && kept(1).empty())) m.path[1] = keptPath(1);
    if (m.inputs.empty() && m.path[0].empty() && m.path[1].empty()) { toast("Nothing to save"); return {}; }
    m.gameVersion = GEODE_COMP_GD_VERSION / 10000.f;
    m.framerate = static_cast<float>(macroTps());
    m.duration = std::max({lastFrame(m.inputs), m.path[0].empty() ? 0 : m.path[0].back().frame,
        m.path[1].empty() ? 0 : m.path[1].back().frame, 0}) / m.framerate;
    m.levelInfo.id = g.levelID < 0 ? 0 : g.levelID;
    m.levelInfo.name = g.levelName.empty() ? "level" : g.levelName;
    std::string title;
    for (char c : g.levelName)
        if (std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '-' || c == '_') title += c;
    if (title.empty()) title = "level";
    std::string kind = tag.starts_with("P1") ? "P1" : tag.starts_with("P2") ? "P2" : "FULL";
    auto name = fmt::format("{} [ID {}] {} Bot.gdr", title, m.levelInfo.id, kind == "FULL" ? "Full" : kind);
    std::error_code ec;
    for (int n = 2; std::filesystem::exists(macroDir() / name, ec); n++)
        name = fmt::format("{} [ID {}] {} Bot ({}).gdr", title, m.levelInfo.id, kind == "FULL" ? "Full" : kind, n);
    auto res = file::writeBinary(toGeode(macroDir() / name), m.exportData(false));
    toast(res ? "Saved " + name : "Save failed");
    return res ? macroDir() / name : std::filesystem::path();
}

// releases whatever the bot itself is holding, so no icon stays stuck
static void releaseBot() {
    auto pl = PlayLayer::get();
    if (!pl || g.mode == Mode::Idle || !pl->m_player1 || !pl->m_player2) return;
    bool two = pl->m_levelSettings->m_twoPlayerMode;
    bool flip = two && GameManager::sharedState()->getGameVariable("0010");
    for (int sl = 0; sl < 2; sl++) {
        // while recording only the replayed player is released
        if (g.mode == Mode::Record && !g.playSlot[sl]) continue;
        auto p = sl ? pl->m_player2 : pl->m_player1;
        for (int button = 1; button <= 3; button++)
            if (p->m_holdingButtons[button]) {
                g.injecting = true;
                pl->handleButton(false, button, (sl == 0) != flip);
                g.injecting = false;
            }
    }
}

// drops the old playback queue until the level restarts
static void clearQueue() {
    g.queue.clear();
    g.next = 0;
}

static void loadMacro(std::filesystem::path const& path) {
    auto data = file::readBinary(toGeode(path));
    if (!data) return toast("Cannot read file");
    try {
        std::vector<uint8_t> bytes = data.unwrap();
        auto m = MozMacro::importData(bytes);
        stopAnalysis("Analysis stopped");
        releaseBot();
        clearQueue();
        // a P1 file only replaces P1, so P1 and P2 files can be loaded and merged
        for (int sl = 0; sl < 2; sl++)
            if (!m.path[sl].empty() || std::any_of(m.inputs.begin(), m.inputs.end(),
                    [sl](MozInput const& in) { return in.player2 == (sl == 1); }))
                clearSlot(sl);
        g.session++;
        double scale = m.framerate > 0.f ? macroTps() / static_cast<double>(m.framerate) : 1.0;
        std::stable_sort(m.inputs.begin(), m.inputs.end(), byFrame);
        for (auto& in : m.inputs) {
            if (in.button < 1 || in.button > 3) continue;
            in.frame = static_cast<uint32_t>(in.frame * scale + .5);
            g.slot[in.player2 ? 1 : 0].push_back(in);
        }
        for (int sl = 0; sl < 2; sl++) {
            for (auto& p : m.path[sl]) p.frame = static_cast<int>(p.frame * scale + .5);
            std::stable_sort(m.path[sl].begin(), m.path[sl].end(),
                [](Pt const& a, Pt const& b) { return a.frame < b.frame; });
            if (!m.path[sl].empty()) g.path[sl] = std::move(m.path[sl]);
        }
        g.playSlot[0] = g.playSlot[1] = false;
        // inside a level the macro belongs to that level; outside, it waits for the next one
        if (!PlayLayer::get()) {
            g.levelName = m.levelInfo.name;
            g.levelID = m.levelInfo.id;
            g.loaded = true;
        }
        g.mode = Mode::Idle;
        toast(fmt::format("Loaded: P1 {} / P2 {}", g.slot[0].size(), g.slot[1].size()));
    } catch (std::exception const&) {
        toast("Invalid .gdr file");
    }
}

// ================= game control =================
static bool s_hasStartPos = false;

static void restartLevel() {
    // runs next frame, after the popup is fully closed, so its touch lock
    // is gone before the pause layer is removed
    queueInMainThread([] {
        auto pl = PlayLayer::get();
        if (!pl) return;
        if (auto pause = CCDirector::get()->getRunningScene()->getChildByType<PauseLayer>(0)) {
            pause->onResume(nullptr);
        }
        // no old checkpoint may survive: the run has to begin at the start
        while (pl->m_checkpointArray && pl->m_checkpointArray->count() > 0) {
            auto before = pl->m_checkpointArray->count();
            pl->removeCheckpoint(false);
            if (pl->m_checkpointArray->count() >= before) break;
        }
        // a StartPos would make the run begin in the middle of the level
        if (s_hasStartPos) {
#if GEODE_COMP_GD_VERSION >= 22090
            pl->removeAllCheckpoints();
            pl->m_startPosObject = nullptr;
#else
            pl->m_currentCheckpoint = nullptr;
            pl->setStartPosObject(nullptr);
#endif
            pl->m_isTestMode = true;
        }
        pl->resetLevelFromStart();
        pl->startMusic();
    });
}

static bool startRecord(int slot) {
    stopAnalysis("Analysis stopped");
    auto pl = PlayLayer::get();
    if (!pl) return toast("Enter a level first"), false;
    if (slot == 1 && !pl->m_levelSettings->m_twoPlayerMode)
        return toast("P2 needs a 2-player level"), false;
    bool two = pl->m_levelSettings->m_twoPlayerMode;
    int other = 1 - slot;
    if (two) keepBest(other == 0, other == 1);
    releaseBot();
    clearQueue();
    g.session++;
    g.mode = Mode::Record;
    g.simple = false;
    g.recSlot = slot;
    clearSlot(slot);
    if (!pl->m_levelSettings->m_twoPlayerMode) g.path[1].clear();
    g.slot[slot].reserve(8192); // no reallocation hitches while recording
    g.playSlot[slot] = false;
    // the other player plays its recorded run, before and after the dual portal
    g.playSlot[other] = two && !g.slot[other].empty();
    if (g.playSlot[other]) {
        g.best[other].clear();
        g.bestPath[other].clear();
    }
    g.lead = false;
    g.fillP1 = slot == 1 && g.slot[0].empty();
    restartLevel();
    return true;
}

static bool startSimple() {
    stopAnalysis("Analysis stopped");
    if (!PlayLayer::get()) return toast("Enter a level first"), false;
    releaseBot();
    clearQueue();
    g.session++;
    g.mode = Mode::Record;
    g.simple = true;
    g.recSlot = 0;
    g.lead = g.fillP1 = false;
    for (int sl = 0; sl < 2; sl++) {
        clearSlot(sl);
        g.slot[sl].reserve(8192);
        g.playSlot[sl] = false;
    }
    restartLevel();
    return true;
}

static bool startPlay(bool a, bool b) {
    stopAnalysis("Analysis stopped");
    if (!PlayLayer::get()) return toast("Enter a level first"), false;
    keepBest(a || b, b);
    if ((!a || (g.slot[0].empty() && g.path[0].empty())) && (!b || (g.slot[1].empty() && g.path[1].empty())))
        return toast("Macro is empty"), false;
    releaseBot();
    clearQueue();
    g.mode = Mode::Play;
    g.playSlot[0] = a;
    g.playSlot[1] = b;
    g.fillP1 = false;
    g.lead = !a && b && !g.slot[0].empty() && PlayLayer::get()->m_levelSettings->m_twoPlayerMode;
    if (g.lead) g.playSlot[0] = true;
    restartLevel();
    return true;
}

static void stopBot() {
    stopAnalysis("Analysis stopped");
    if (g.mode == Mode::Idle) return;
    releaseBot();
    clearQueue();
    if (g.mode == Mode::Record) keepBest(g.simple || g.recSlot == 0, g.simple || g.recSlot == 1);
    g.mode = Mode::Idle;
    toast("Stopped");
}

static ccColor3B windowColor(int w) {
    if (w <= 0) return {150, 150, 150};
    if (w == 1) return {255, 60, 60};
    if (w == 2) return {255, 140, 40};
    if (w <= 4) return {255, 220, 50};
    if (w <= 8) return {80, 220, 100};
    return {70, 170, 255};
}

static std::string windowText(int w) {
    if (w <= 0) return "?";
    return w >= MAX_SHIFT * 2 + 1 ? "24+" : std::to_string(w);
}

static void stopAnalysis(std::string const& msg) {
    if (!an.on) return;
    an.on = false;
    g.speed = an.oldSpeed;
    g.mode = Mode::Idle;
    toast(msg);
}

// nearest event of the same player and button, before (-1) or after (+1); -1 = none
static int neighbour(std::vector<MozInput> const& list, size_t index, int step) {
    for (int j = static_cast<int>(index) + step; j >= 0 && j < static_cast<int>(list.size()); j += step)
        if (list[j].player2 == list[index].player2 && list[j].button == list[index].button) return j;
    return -1;
}

static void startAnalysis() {
    auto pl = PlayLayer::get();
    if (!pl) return toast("Enter a level first");
    if (pl->m_isPracticeMode) return toast("Leave practice mode first");
    stopAnalysis("Analysis restarted");
    keepBest(true, true);
    auto all = merged(true, true);
    std::vector<size_t> clicks;
    for (size_t i = 0; i < all.size(); i++)
        if (all[i].down && all[i].button == 1) clicks.push_back(i);
    if (clicks.empty()) return toast("Record or load a bot first");
    if (!startPlay(true, true)) return;
    an.clicks = std::move(clicks);
    an.marks.clear();
    an.level = g.levelID;
    an.i = 0;
    an.d = an.phase = an.good = 0;
    an.died = false;
    an.waiting = true; // until the level has restarted
    an.oldSpeed = g.speed;
    g.speed = 4.f;
    an.on = true;
}

// moves the tested click (and its release) in the playback queue
static void shiftQueue() {
    size_t index = an.clicks[an.i];
    if (index >= g.queue.size()) return;
    int press = static_cast<int>(g.queue[index].frame);
    int next = press + 120;
    if (an.i + 1 < an.clicks.size() && an.clicks[an.i + 1] < g.queue.size())
        next = static_cast<int>(g.queue[an.clicks[an.i + 1]].frame);
    an.target = std::max(next, press + an.d + 10);
    int release = neighbour(g.queue, index, 1);
    g.queue[index].frame = std::max(0, press + an.d);
    if (release >= 0 && !g.queue[release].down)
        g.queue[release].frame = std::max(0, static_cast<int>(g.queue[release].frame) + an.d);
    std::stable_sort(g.queue.begin(), g.queue.end(), byFrame);
}

// can the tested click be moved by d without crossing its own neighbours?
static bool canShift(std::vector<MozInput> const& list, size_t index, int d) {
    int moved = static_cast<int>(list[index].frame) + d;
    if (moved < 0) return false;
    int before = neighbour(list, index, -1);
    if (before >= 0 && moved <= static_cast<int>(list[before].frame)) return false;
    int release = neighbour(list, index, 1);
    if (d > 0 && release >= 0) {
        int after = neighbour(list, release, 1);
        if (after >= 0 && static_cast<int>(list[release].frame) + d >= static_cast<int>(list[after].frame)) return false;
    }
    return true;
}

// one attempt ended: pick the next shift or the next click
static void advanceAnalysis(bool ok) {
    auto all = merged(true, true);
    size_t index = an.clicks[an.i];
    if (index >= all.size()) return stopAnalysis("Macro changed, analysis stopped");
    bool finished = false;
    if (an.phase == 0) {
        if (!ok) finished = true; // the bot itself does not survive here
        else { an.good = 1; an.phase = 1; an.d = -1; }
    } else {
        if (ok) an.good++;
        if (ok && std::abs(an.d) < MAX_SHIFT) an.d += an.phase == 1 ? -1 : 1;
        else if (an.phase == 1) { an.phase = 2; an.d = 1; }
        else finished = true;
    }
    if (!finished && an.phase == 1 && !canShift(all, index, an.d)) { an.phase = 2; an.d = 1; }
    if (!finished && an.phase == 2 && !canShift(all, index, an.d)) finished = true;
    if (!finished) return;
    an.marks.push_back({an.pos, static_cast<int>(all[index].frame), an.good, all[index].player2});
    an.i++;
    an.d = an.phase = an.good = 0;
}

// ================= video render (FFmpeg API mod) =================
static struct Render {
    bool pending = false, on = false;
    float tail = -1.f;      // seconds left after the level is finished
    int w = 1280, h = 720, fps = 60;
    GLuint fbo = 0, tex = 0;
    std::vector<uint8_t> pixels;
    std::filesystem::path file, song;
    float songStart = 0.f;
#ifdef MOZ_FFMPEG_EXE
    HANDLE pipe = nullptr, process = nullptr;
#elif !defined(MOZ_NO_RENDER)
    std::unique_ptr<ffmpeg::events::Recorder> rec;
#endif
} rd;

static std::filesystem::path renderDir() {
    auto dir = toStd(Mod::get()->getSaveDir()) / "renders";
    (void)file::createDirectoryAll(toGeode(dir));
    return dir;
}

// level song as a real file (built-in songs are copied out of the game assets)
static std::filesystem::path levelSong() {
    auto pl = PlayLayer::get();
    if (!pl) return {};
    auto level = pl->m_level;
    std::string name = level->m_songID
        ? std::string(MusicDownloadManager::sharedState()->pathForSong(level->m_songID))
        : std::string(LevelTools::getAudioFileName(level->m_audioTrack));
    std::string full = std::string(CCFileUtils::sharedFileUtils()->fullPathForFilename(name.c_str(), false));
    std::filesystem::path path(std::u8string(full.begin(), full.end()));
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) return path;

    unsigned long size = 0;
    auto data = CCFileUtils::sharedFileUtils()->getFileData(name.c_str(), "rb", &size);
    if (!data) return {};
    auto copy = renderDir() / "song.mp3";
    bool ok = static_cast<bool>(file::writeBinary(toGeode(copy), ByteVector(data, data + size)));
    delete[] data;
    return ok ? copy : std::filesystem::path();
}

#ifdef MOZ_FFMPEG_EXE
static void videoClose() {
    if (rd.pipe) CloseHandle(rd.pipe);
    if (rd.process) {
        WaitForSingleObject(rd.process, 30000); // ffmpeg finishes the file
        CloseHandle(rd.process);
    }
    rd.pipe = rd.process = nullptr;
}

static std::string videoOpen(bool hd) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE read = nullptr, write = nullptr;
    if (!CreatePipe(&read, &write, &sa, 0)) return "Could not start FFmpeg";
    SetHandleInformation(write, HANDLE_FLAG_INHERIT, 0);

    // ffmpeg.exe next to the mod's saves wins, otherwise the one in PATH
    auto local = toStd(Mod::get()->getSaveDir()) / "ffmpeg.exe";
    std::error_code ec;
    std::wstring exe = std::filesystem::exists(local, ec) ? local.wstring() : std::wstring(L"ffmpeg.exe");
    std::wstring cmd = L"\"" + exe + L"\" -y -loglevel quiet -f rawvideo -pix_fmt rgba -s "
        + std::to_wstring(rd.w) + L"x" + std::to_wstring(rd.h) + L" -r " + std::to_wstring(rd.fps)
        + L" -i - " + (rd.song.empty() ? std::wstring()
            : L"-ss " + std::to_wstring(rd.songStart) + L" -i \"" + rd.song.wstring()
              + L"\" -map 0:v -map 1:a -c:a aac -b:a 192k -af apad -shortest ")
        + L"-vf vflip -c:v libx264 -preset veryfast -pix_fmt yuv420p -b:v "
        + (hd ? L"20M" : L"10M") + L" \"" + rd.file.wstring() + L"\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = read;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(read);
    if (!ok) {
        CloseHandle(write);
        return "ffmpeg.exe not found";
    }
    CloseHandle(pi.hThread);
    rd.pipe = write;
    rd.process = pi.hProcess;
    return "";
}

static bool videoWrite() {
    size_t done = 0;
    while (done < rd.pixels.size()) {
        DWORD n = 0;
        if (!WriteFile(rd.pipe, rd.pixels.data() + done, static_cast<DWORD>(rd.pixels.size() - done), &n, nullptr) || !n)
            return false;
        done += n;
    }
    return true;
}
#elif defined(MOZ_NO_RENDER)
static void videoClose() {}
static std::string videoOpen(bool) { return "Render is not available on Android"; }
static bool videoWrite() { return false; }
#else
// FFmpeg API 1.x returns bool, 2.x returns Result
template <class T> static bool worked(T const& r) {
    if constexpr (std::is_same_v<T, bool>) return r;
    else return r.isOk();
}

static void videoClose() {
    if (!rd.rec) return;
    rd.rec->stop();
    rd.rec.reset();
    std::error_code ec;
    if (rd.song.empty() || !std::filesystem::exists(rd.file, ec)) return;
    auto mixed = rd.file;
    mixed.replace_filename("mixing.mp4");
    if (worked(ffmpeg::events::AudioMixer::mixVideoAudio(rd.file, rd.song, mixed))) {
        std::filesystem::remove(rd.file, ec);
        std::filesystem::rename(mixed, rd.file, ec);
    } else {
        std::filesystem::remove(mixed, ec);
        toast("Song could not be added");
    }
}

static std::string videoOpen(bool hd) {
    auto codecs = ffmpeg::events::Recorder::getAvailableCodecs();
    std::string codec;
    for (auto want : {"libx264", "h264_mediacodec", "h264_nvenc", "mpeg4"})
        if (std::find(codecs.begin(), codecs.end(), want) != codecs.end()) { codec = want; break; }
    if (codec.empty()) return "Install the FFmpeg API mod";

    ffmpeg::RenderSettings set;
    set.m_pixelFormat = ffmpeg::PixelFormat::RGB0;
    set.m_codec = codec;
    set.m_bitrate = hd ? 20000000 : 10000000;
    set.m_width = rd.w;
    set.m_height = rd.h;
    set.m_fps = rd.fps;
    set.m_outputFile = rd.file;
    rd.rec = std::make_unique<ffmpeg::events::Recorder>();
    if (!worked(rd.rec->init(set))) {
        rd.rec.reset();
        return "Could not start FFmpeg";
    }
    return "";
}

static bool videoWrite() { return rd.rec && worked(rd.rec->writeFrame(rd.pixels)); }
#endif

static void finishRender(std::string const& msg) {
    if (!rd.on && !rd.pending) return;
    if (rd.pending) rd.song.clear(); // nothing was captured, so there is nothing to mix
    rd.on = rd.pending = false;
    videoClose();
    if (rd.fbo) glDeleteFramebuffers(1, &rd.fbo);
    if (rd.tex) ccGLDeleteTexture(rd.tex);
    rd.fbo = rd.tex = 0;
    rd.pixels = {};
    g.mode = Mode::Idle;
    toast(msg);
    if (msg.starts_with("Render saved")) (void)utils::file::openFolder(toGeode(renderDir()));
}

static void startRender() {
#ifdef MOZ_NO_RENDER
    return toast("Render is not available on Android");
#endif
    if (rd.on || rd.pending) return toast("Already rendering");
    if (!PlayLayer::get()) return toast("Enter a level first");
    if (g.slot[0].empty() && g.slot[1].empty()) return toast("Record or load a bot first");
    bool hd = saved("render-hd", 0) == 1;
    rd.w = hd ? 1920 : 1280;
    rd.h = hd ? 1080 : 720;
    rd.fps = saved("render-fps", 60);

    std::error_code ec;
    int n = 1;
    do rd.file = renderDir() / fmt::format("level {} ({}).mp4", g.levelID, n++);
    while (std::filesystem::exists(rd.file, ec));

    rd.song = levelSong();
    rd.songStart = std::max(0.f, static_cast<float>(PlayLayer::get()->m_levelSettings->m_songOffset));
    if (rd.song.empty()) toast("Song not found, rendering without it");
    auto error = videoOpen(hd);
    if (!error.empty()) return toast(error);
    if (!startPlay(true, true)) return videoClose();
    g.speed = 1.f;
    rd.tail = -1.f;
    rd.pending = true; // capture starts when the level restarts
}

static void captureFrame() {
    auto director = CCDirector::get();
    auto pl = PlayLayer::get();
    if (!pl) return;
    GLint oldFbo = 0, view[4];
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &oldFbo);
    glGetIntegerv(GL_VIEWPORT, view);
    if (!rd.fbo) {
        glGenTextures(1, &rd.tex);
        ccGLBindTexture2D(rd.tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, rd.w, rd.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glGenFramebuffers(1, &rd.fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, rd.fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rd.tex, 0);
        rd.pixels.resize(static_cast<size_t>(rd.w) * rd.h * 4);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, rd.fbo);
    glViewport(0, 0, rd.w, rd.h);
    glClear(GL_COLOR_BUFFER_BIT);
    // hide every UI piece for this frame only
    CCNode* ui[] = {pl->m_uiLayer, pl->m_progressBar, pl->m_percentageLabel, pl->m_attemptLabel,
                    pl->getChildByType<EndLevelLayer>(0)};
    bool was[5] = {};
    for (int i = 0; i < 5; i++)
        if (ui[i]) { was[i] = ui[i]->isVisible(); ui[i]->setVisible(false); }
    pl->visit(); // only the level: no pause menu or notifications
    for (int i = 0; i < 5; i++)
        if (ui[i]) ui[i]->setVisible(was[i]);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, rd.w, rd.h, GL_RGBA, GL_UNSIGNED_BYTE, rd.pixels.data());
    glBindFramebuffer(GL_FRAMEBUFFER, oldFbo);
    glViewport(view[0], view[1], view[2], view[3]);
    if (!videoWrite()) finishRender("Render failed");
}

// hides the pause menu for 2 seconds and tags each player
static void markPlayers() {
    auto pl = PlayLayer::get();
    auto scene = CCDirector::get()->getRunningScene();
    if (!pl || !scene) return toast("Enter a level first");
    Ref<PauseLayer> pause = scene->getChildByType<PauseLayer>(0);
    if (pause) pause->setVisible(false);
    auto overlay = CCNode::create();
    scene->addChild(overlay, 1000);
    for (int i = 0; i < 2; i++) {
        if (i == 1 && !pl->m_gameState.m_isDualMode) continue;
        auto p = i ? pl->m_player2 : pl->m_player1;
        if (!p || !p->getParent()) continue;
        auto pos = p->getParent()->convertToWorldSpace(p->getPosition());
        auto ring = CCDrawNode::create();
        ccColor4F c = i ? ccColor4F{.2f, .7f, 1.f, .45f} : ccColor4F{1.f, .85f, .2f, .45f};
        ring->drawDot(pos, 22.f, c);
        overlay->addChild(ring);
        auto l = CCLabelBMFont::create(i ? "P2" : "P1", "bigFont.fnt");
        l->setScale(.8f);
        l->setPosition({pos.x, pos.y + 34.f});
        overlay->addChild(l, 1);
    }
    overlay->runAction(CCSequence::create(
        CCDelayTime::create(2.f),
        CallFuncExt::create([pause, overlay] {
            if (pause) pause->setVisible(true);
            overlay->removeFromParent();
        }),
        nullptr));
}

// ================= keybinds =================
struct Bind { const char* name; const char* key; };
static const Bind BINDS[] = {
    {"Open Menu", "k-menu"}, {"Speedhack", "k-speed"}, {"Record P1", "k-rec1"},
    {"Record P2", "k-rec2"}, {"Play P1", "k-play1"}, {"Play P2", "k-play2"},
    {"Play Full Bot", "k-full"}, {"Stop Bot", "k-stop"}, {"Save Full Bot", "k-save"},
    {"Noclip", "k-noclip"}, {"Hitboxes", "k-hit"}, {"Layout Mode", "k-layout"},
    {"Frame Step", "k-step"}, {"Render", "k-render"}, {"Frame Counter", "k-frames"},
    {"Frame Advance", "k-frameadv"}, {"Simple Record", "k-srec"}, {"Simple Play", "k-splay"},
};
constexpr int BIND_COUNT = 18;
constexpr int BIND_PAGES = (BIND_COUNT + 4) / 5;
// actions that only run once have no Hold type
static bool canHold(int i) { return i != 8 && i != 13 && i != 14; }
static bool isHold(int i) {
    // frame keys repeat while held unless the user picks Toggle
    return canHold(i) && Mod::get()->getSavedValue<bool>(std::string(BINDS[i].key) + "-hold", i == 12 || i == 15);
}
static int s_waiting = -1;                 // action waiting for a key
static std::function<void()> s_bound;      // redraws the menu after binding

static std::string keyName(int key) {
    if (!key) return "-";
    auto name = CCDirector::get()->getKeyboardDispatcher()->keyToString(static_cast<enumKeyCodes>(key));
    return name ? std::string(name) : fmt::format("Key {}", key);
}

// ================= self update =================
#ifndef MOZ_REPO
#define MOZ_REPO ""
#endif
#if GEODE_COMP_GD_VERSION >= 22090
#define MOZ_ASSET "LNTB017.MOZ-UNIT.2.209.geode"
#elif GEODE_COMP_GD_VERSION >= 22081
#define MOZ_ASSET "LNTB017.MOZ-UNIT.2.208.geode"
#else
#define MOZ_ASSET "LNTB017.MOZ-UNIT.2.207.geode"
#endif

static void httpGet(std::string const& url, std::function<void(web::WebResponse const&)> done) {
    auto req = web::WebRequest();
    req.userAgent("MOZ-Unit");
#if GEODE_COMP_GD_VERSION >= 22081
    static async::TaskHolder<web::WebResponse> task;
    task.spawn(req.get(url), [done](web::WebResponse res) { done(res); });
#else
    static EventListener<web::WebTask> listener;
    static std::function<void(web::WebResponse const&)> next;
    next = done;
    listener.bind([](web::WebTask::Event* e) {
        if (auto res = e->getValue()) {
            auto fn = next; // the callback may start another request
            fn(*res);
        }
    });
    listener.setFilter(req.get(url));
#endif
}

static bool s_downloading = false;
static std::string s_installed; // version downloaded in this session

// replaces this mod's own .geode file, same place and same name
static void downloadUpdate(std::string const& url, std::string const& tag) {
    s_downloading = true;
    toast("Downloading " + tag + "...");
    queueInMainThread([url, tag] {
        httpGet(url, [tag](web::WebResponse const& res) {
            s_downloading = false;
            if (!res.ok()) return toast("Download failed");
            ByteVector data = res.data();
            if (data.size() < 1000 || data[0] != 'P' || data[1] != 'K') return toast("Bad update file");
            if (!file::writeBinary(Mod::get()->getPackagePath(), data)) return toast("Could not replace the mod");
            s_installed = tag;
            toast("Installed " + tag + "! Restart the game");
        });
    });
}

static void offerUpdate(std::string const& tag, std::string const& url, bool manual) {
    auto latest = VersionInfo::parse(tag);
    if (!latest || url.empty()) {
        if (manual) toast("Bad release: " + tag);
        return;
    }
    if (!(latest.unwrap() > Mod::get()->getVersion())) {
        if (manual) toast("You already have this version (" + Mod::get()->getVersion().toVString() + ")");
        return;
    }
    if (tag == s_installed) {
        if (manual) toast("You already installed " + tag + ". Restart the game");
        return;
    }
    // automatic checks ask once per version, and never in the middle of a level
    static std::string asked;
    if (!manual && (asked == tag || PlayLayer::get())) return;
    asked = tag;
    createQuickPopup("New Update", "Version " + tag + " is here", "Later", "Update",
        [url, tag](FLAlertLayer*, bool yes) { if (yes && !s_downloading && s_installed != tag) downloadUpdate(url, tag); });
}

static void checkFromApi(std::string const& repo, bool manual) {
    httpGet("https://api.github.com/repos/" + repo + "/releases/latest", [manual](web::WebResponse const& res) {
        auto json = res.json();
        if (!res.ok() || !json) {
            if (manual) toast(fmt::format("Could not check for updates (error {})", res.code()));
            return;
        }
        auto root = json.unwrap();
        auto title = root["name"].asString().unwrapOr("");
        auto tag = title.substr(title.find_last_of(' ') + 1); // "MOZ Unit v1.6.12"
        std::string url;
        if (auto assets = root["assets"].asArray())
            for (auto const& a : assets.unwrap())
                if (a["name"].asString().unwrapOr("") == MOZ_ASSET)
                    url = a["browser_download_url"].asString().unwrapOr("");
        offerUpdate(tag, url, manual);
    });
}

static void checkUpdate(bool manual) {
    std::string repo = MOZ_REPO;
    if (repo.empty()) {
        if (manual) toast("Updates work in GitHub release builds");
        return;
    }
    // a new request would cancel a running download
    if (s_downloading) {
        if (manual) toast("Still downloading...");
        return;
    }
    std::string home = "https://github.com/" + repo + "/releases/";
    httpGet(home + "latest/download/version.txt", [repo, home, manual](web::WebResponse const& res) {
        auto text = res.string();
        std::string tag = res.ok() && text ? text.unwrap() : std::string();
        while (!tag.empty() && std::isspace(static_cast<unsigned char>(tag.back()))) tag.pop_back();
        if (tag.empty() || !VersionInfo::parse(tag)) {
            queueInMainThread([repo, manual] { checkFromApi(repo, manual); });
            return;
        }
        offerUpdate(tag, home + "download/" + tag + "/" + MOZ_ASSET, manual);
    });
}

// ================= popup =================
// ================= mod page stats =================
// Geode shows N/A for mods outside its index, so they are filled from GitHub releases
struct Stats { int64_t downloads = 0; std::string first, firstTag, last, lastTag; };
static Stats s_count; // being collected

static void fetchStats(std::string const& repo, int page) {
    auto url = fmt::format("https://api.github.com/repos/{}/releases?per_page=100&page={}", repo, page);
    auto done = [repo, page](web::WebResponse const& res) {
        auto json = res.json();
        if (!res.ok() || !json) return; // the last good values stay
        auto root = json.unwrap();
        auto list = root.asArray();
        if (!list) return;
        size_t n = 0;
        for (auto const& r : list.unwrap()) {
            n++;
            auto date = r["published_at"].asString().unwrapOr("");
            if (date.size() < 10) continue;
            auto title = r["name"].asString().unwrapOr("");
            auto tag = title.substr(title.find_last_of(' ') + 1);
            if (s_count.first.empty() || date < s_count.first) { s_count.first = date; s_count.firstTag = tag; }
            if (date > s_count.last) { s_count.last = date; s_count.lastTag = tag; }
            if (auto assets = r["assets"].asArray())
                for (auto const& a : assets.unwrap()) {
                    auto name = a["name"].asString().unwrapOr("");
                    if (name.ends_with(".geode") || name.ends_with(".zip"))
                        s_count.downloads += a["download_count"].asInt().unwrapOr(0);
                }
        }
        if (n == 100 && page < 10)
            return queueInMainThread([repo, page] { fetchStats(repo, page + 1); });
        if (s_count.first.empty()) return;
        auto mod = Mod::get();
        mod->setSavedValue<std::string>("stat-downloads", std::to_string(s_count.downloads));
        mod->setSavedValue<std::string>("stat-released", s_count.first.substr(0, 10) + " (" + s_count.firstTag + ")");
        mod->setSavedValue<std::string>("stat-updated", s_count.last.substr(0, 10) + " (" + s_count.lastTag + ")");
    };
    // its own request holder, so an update check or download is never cancelled
    auto req = web::WebRequest();
    req.userAgent("MOZ-Unit");
#if GEODE_COMP_GD_VERSION >= 22081
    static async::TaskHolder<web::WebResponse> task;
    task.spawn(req.get(url), [done](web::WebResponse res) { done(res); });
#else
    static EventListener<web::WebTask> listener;
    static std::function<void(web::WebResponse const&)> next;
    next = done;
    listener.bind([](web::WebTask::Event* e) {
        if (auto res = e->getValue()) {
            auto fn = next;
            fn(*res);
        }
    });
    listener.setFilter(req.get(url));
#endif
}

static void collectLabels(CCNode* node, std::vector<CCLabelBMFont*>& out) {
    if (!node || !node->isVisible()) return;
    if (auto label = typeinfo_cast<CCLabelBMFont*>(node)) out.push_back(label);
    if (node->getChildrenCount() == 0) return;
    for (auto child : CCArrayExt<CCNode*>(node->getChildren())) collectLabels(child, out);
}

// writes the values into the open MOZ Unit page
static void fillModPage(CCNode* scene) {
    if (!scene || scene->getChildrenCount() == 0) return;
    for (auto layer : CCArrayExt<CCNode*>(scene->getChildren())) {
        std::vector<CCLabelBMFont*> labels;
        collectLabels(layer, labels);
        bool ours = std::any_of(labels.begin(), labels.end(), [](CCLabelBMFont* l) {
            return std::string_view(l->getString()).find("lntb017.mozunit") != std::string_view::npos;
        });
        if (!ours) continue;
        for (auto label : labels) {
            if (std::string_view(label->getString()) != "N/A") continue;
            // the row's title is next to the value, one or two levels up
            CCNode* row = label->getParent();
            for (int up = 0; up < 2 && row; up++, row = row->getParent()) {
                std::vector<CCLabelBMFont*> around;
                collectLabels(row, around);
                char const* key = nullptr;
                int titles = 0;
                for (auto l : around) {
                    std::string_view t = l->getString();
                    if (t.starts_with("Downloads")) key = "stat-downloads", titles++;
                    else if (t.starts_with("Released")) key = "stat-released", titles++;
                    else if (t.starts_with("Updated")) key = "stat-updated", titles++;
                }
                if (titles == 0) continue;
                if (titles == 1) {
                    auto value = Mod::get()->getSavedValue<std::string>(key, "");
                    if (!value.empty()) {
                        label->setString(value.c_str());
                        label->getParent()->updateLayout();
                    }
                }
                break;
            }
        }
    }
}

static void statsTick() {
    static auto nextFetch = std::chrono::steady_clock::time_point{};
    static auto nextFill = std::chrono::steady_clock::time_point{};
    auto now = std::chrono::steady_clock::now();
    if (now >= nextFill) {
        nextFill = now + std::chrono::milliseconds(300);
        fillModPage(CCDirector::get()->getRunningScene());
    }
    std::string repo = MOZ_REPO;
    if (!repo.empty() && now >= nextFetch) {
        nextFetch = now + std::chrono::minutes(10);
        s_count = {};
        fetchStats(repo, 1);
    }
}

#if GEODE_COMP_GD_VERSION >= 22081
class MozBase : public Popup {
#else
class MozBase : public Popup<> {
#endif
protected:
    CCLayerGradient* m_glow = nullptr; // accent colored gradient of the background

    // recolors the gradient when the theme changes
    void tintGlow() {
        if (!m_glow) return;
        m_glow->setStartColor(YELLOW);
        m_glow->setEndColor(YELLOW);
    }

    virtual bool build() = 0;
#if GEODE_COMP_GD_VERSION >= 22081
    bool start(float w, float h) { return Popup::init(w, h, "square02b_001.png") && build(); }
#else
    bool setup() override { return build(); }
    bool start(float w, float h) { return this->initAnchored(w, h, "square02b_001.png"); }
#endif
    void skin(const char* title, float w, float h) {
        YELLOW = ACCENTS[std::clamp(Mod::get()->getSavedValue<int>("accent", 0), 0, 4)].color;
        this->setTitle(title, "bigFont.fnt", .6f);
        m_title->setColor(YELLOW);
        m_bgSprite->setVisible(false);
        CCPoint mid{w / 2, h / 2};
        CCSize in{w - 6.f, h - 6.f};
        // solid panel: nothing behind the menu shows through
        m_mainLayer->addChild(box({w, h}, EDGE, mid), -4);
        m_mainLayer->addChild(box(in, {25, 25, 25}, mid), -3);
        m_mainLayer->addChild(shade({w - 10.f, h - 10.f}, {45, 45, 45, 80}, {0, 0, 0, 120}, mid), -2);
        // soft diagonal gradient: accent color in the top left, fading out to the bottom right
        m_glow = CCLayerGradient::create({YELLOW.r, YELLOW.g, YELLOW.b, 55}, {YELLOW.r, YELLOW.g, YELLOW.b, 0}, {.7f, -1.f});
        m_glow->setContentSize({w - 10.f, h - 10.f});
        m_glow->setPosition({5.f, 5.f});
        m_mainLayer->addChild(m_glow, -2);
        m_mainLayer->addChild(shade({w - 16.f, 1.2f}, {255, 255, 255, 110}, {255, 255, 255, 110}, {w / 2, h - 3.5f}), -1);
    }
};

// explanation window, closed with its X button
class InfoPopup : public MozBase {
    std::string m_heading, m_text;
    bool build() override {
        skin(m_heading.c_str(), 300.f, 180.f);
        auto l = CCLabelBMFont::create(m_text.c_str(), "chatFont.fnt", 270.f / .8f, kCCTextAlignmentCenter);
        l->setScale(.8f);
        l->setPosition({150.f, 80.f});
        m_mainLayer->addChild(l);
        return true;
    }
public:
    static void open(std::string const& title, std::string const& text) {
        auto p = new InfoPopup();
        p->m_heading = title;
        p->m_text = text;
        if (p->start(300.f, 180.f)) {
            p->autorelease();
            p->show();
        } else delete p;
    }
};

// settings of layout mode
class LayoutPopup : public MozBase {
    CCMenu* m_list = nullptr;
    bool build() override {
        skin("Layout Mode", 300.f, 220.f);
        rebuild(0.f);
        return true;
    }
    void row(int i, std::string const& text, std::function<void()> fn) {
        auto spr = ButtonSprite::create(text.c_str(), 230, true, "bigFont.fnt", "GJ_button_02.png", 28.f, .6f);
        auto item = CCMenuItemExt::createSpriteExtra(spr, [this, fn](CCMenuItemSpriteExtra*) {
            fn();
            this->scheduleOnce(schedule_selector(LayoutPopup::rebuild), 0.f);
        });
        item->setPosition({150.f, 160.f - i * 32.f});
        m_list->addChild(item);
    }
    void rebuild(float) {
        if (m_list) m_list->removeFromParent();
        m_list = CCMenu::create();
        m_list->setPosition({0.f, 0.f});
        m_mainLayer->addChild(m_list, 3);
        struct C { const char* name; const char* key; int def; };
        static const C colors[] = {{"Background", "lay-bg", 0}, {"Ground", "lay-ground", 1}, {"Objects", "lay-obj", 3}};
        for (int i = 0; i < 3; i++) {
            auto c = colors[i];
            row(i, fmt::format("{}: {}", c.name, SWATCHES[swatchIndex(c.key, c.def)].name),
                [c] { store(c.key, (swatchIndex(c.key, c.def) + 1) % 9); });
        }
        row(3, opt("lay-keep") ? "Orbs / Portals: original" : "Orbs / Portals: colored",
            [] { Mod::get()->setSavedValue<bool>("lay-keep", !opt("lay-keep")); });
        row(4, "Reset colors", [] {
            store("lay-bg", 0); store("lay-ground", 1); store("lay-obj", 3);
            Mod::get()->setSavedValue<bool>("lay-keep", false);
        });
    }
public:
    static void open() {
        auto p = new LayoutPopup();
        if (p->start(300.f, 220.f)) {
            p->autorelease();
            p->show();
        } else delete p;
    }
};

// results of the frame counter, side by side
class FramePopup : public MozBase {
    bool build() override {
        skin("Frame Counter", 360.f, 250.f);
        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        m_mainLayer->addChild(menu, 3);
        auto start = ButtonSprite::create("Analyze", "bigFont.fnt", "GJ_button_02.png", .8f);
        start->setScale(.65f);
        auto go = CCMenuItemExt::createSpriteExtra(start, [this](CCMenuItemSpriteExtra*) {
            this->onClose(nullptr);
            startAnalysis();
        });
        go->setPosition({130.f, 22.f});
        menu->addChild(go);
        auto clear = ButtonSprite::create("Clear", "bigFont.fnt", "GJ_button_06.png", .8f);
        clear->setScale(.65f);
        auto wipe = CCMenuItemExt::createSpriteExtra(clear, [this](CCMenuItemSpriteExtra*) {
            an.marks.clear();
            this->onClose(nullptr);
        });
        wipe->setPosition({240.f, 22.f});
        menu->addChild(wipe);

        if (an.marks.empty()) {
            auto l = CCLabelBMFont::create("Record a bot, then press Analyze", "bigFont.fnt");
            l->setScale(.4f);
            l->setPosition({180.f, 130.f});
            m_mainLayer->addChild(l);
            return true;
        }
        int rows = (static_cast<int>(an.marks.size()) + 4) / 5;
        float height = std::max(170.f, rows * 52.f);
        auto scroll = ScrollLayer::create({330.f, 170.f});
        scroll->setPosition({15.f, 45.f});
        scroll->m_contentLayer->setContentSize({330.f, height});
        for (size_t i = 0; i < an.marks.size(); i++) {
            auto const& m = an.marks[i];
            float x = 33.f + (i % 5) * 66.f, y = height - 22.f - (i / 5) * 52.f;
            auto c = windowColor(m.window);
            auto dot = CCDrawNode::create();
            dot->drawDot({x, y}, 18.f, {c.r / 255.f, c.g / 255.f, c.b / 255.f, 1.f});
            dot->drawDot({x, y}, 14.f, {.05f, .05f, .05f, 1.f});
            scroll->m_contentLayer->addChild(dot);
            auto n = CCLabelBMFont::create(windowText(m.window).c_str(), "bigFont.fnt");
            n->setScale(.45f);
            n->setColor(c);
            n->setPosition({x, y + 1.f});
            scroll->m_contentLayer->addChild(n, 1);
            auto f = CCLabelBMFont::create(fmt::format("#{} P{} f{}", i + 1, m.p2 ? 2 : 1, m.frame).c_str(), "chatFont.fnt");
            f->setScale(.45f);
            f->setPosition({x, y - 24.f});
            scroll->m_contentLayer->addChild(f, 1);
        }
        scroll->scrollToTop();
        m_mainLayer->addChild(scroll, 2);
        return true;
    }
public:
    static void open() {
        auto p = new FramePopup();
        if (p->start(360.f, 250.f)) {
            p->autorelease();
            p->show();
        } else delete p;
    }
};

// rename a saved bot and edit its clicks
class EditPopup : public MozBase {
    std::filesystem::path m_path;
    MozMacro m_macro;
    std::function<void()> m_changed;
    TextInput* m_name = nullptr;
    CCNode* m_list = nullptr;
    int m_page = 0;

    static std::string kindOf(std::string const& stem) {
        if (stem.find("P1 Bot") != std::string::npos || stem.find("] P1") != std::string::npos ||
            stem.find("_P1") != std::string::npos) return "P1 Bot";
        if (stem.find("P2 Bot") != std::string::npos || stem.find("] P2") != std::string::npos ||
            stem.find("_P2") != std::string::npos) return "P2 Bot";
        return "Full Bot";
    }

    bool build() override {
        skin("Edit Bot", 360.f, 270.f);
        m_name = TextInput::create(230.f, "Bot name");
        m_name->setMaxCharCount(40);
        m_name->setFilter("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789 -_[]()");
        auto stem = pathText(m_path.stem());
        auto tail = " - " + kindOf(stem);
        if (stem.ends_with(tail)) stem.resize(stem.size() - tail.size());
        m_name->setString(stem.substr(0, 40));
        m_name->setPosition({140.f, 222.f});
        m_mainLayer->addChild(m_name, 3);
        rebuild(0.f);
        return true;
    }

    void smallButton(CCMenu* menu, const char* text, float x, float y, float w, std::function<void()> fn) {
        CCSize size{w, 20.f};
        auto node = frame(size, EDGE, BUTTON, 1.f);
        auto l = CCLabelBMFont::create(text, "bigFont.fnt");
        l->setPosition({w / 2, 11.f});
        l->limitLabelWidth(w - 6.f, .4f, .1f);
        node->addChild(l);
        auto item = CCMenuItemExt::createSpriteExtra(node, [fn](CCMenuItemSpriteExtra*) { fn(); });
        item->setPosition({x, y});
        menu->addChild(item);
    }

    void later() { this->scheduleOnce(schedule_selector(EditPopup::rebuild), 0.f); }

    void cut(int from) {
        for (auto& path : m_macro.path)
            std::erase_if(path, [from](Pt const& p) { return p.frame >= from; });
        for (auto& in : m_macro.inputs)
            if (static_cast<int>(in.frame) >= from) in.fix = false;
    }

    // moves press and release, staying between the neighbouring events
    void move(size_t press, int d) {
        auto& in = m_macro.inputs;
        if (!canShift(in, press, d)) return;
        int release = neighbour(in, press, 1);
        cut(static_cast<int>(in[press].frame) - 1);
        in[press].frame += d;
        in[press].fix = false;
        if (release >= 0 && !in[release].down) { in[release].frame += d; in[release].fix = false; }
        std::stable_sort(in.begin(), in.end(), byFrame);
        later();
    }

    void hold(size_t press, int d) {
        auto& in = m_macro.inputs;
        int release = neighbour(in, press, 1);
        if (release < 0 || in[release].down) return;
        int moved = static_cast<int>(in[release].frame) + d;
        int after = neighbour(in, release, 1);
        if (moved < static_cast<int>(in[press].frame) || (after >= 0 && moved >= static_cast<int>(in[after].frame))) return;
        in[release].frame = moved;
        in[release].fix = false;
        cut(std::min(moved, static_cast<int>(in[release].frame) - d) - 1);
        std::stable_sort(in.begin(), in.end(), byFrame);
        later();
    }

    void remove(size_t press) {
        auto& in = m_macro.inputs;
        int release = neighbour(in, press, 1);
        cut(static_cast<int>(in[press].frame) - 1);
        if (release >= 0 && !in[release].down) in.erase(in.begin() + release);
        in.erase(in.begin() + press);
        later();
    }

    void save() {
        std::string name = m_name->getString();
        if (name.empty()) return toast("Type a name");
        auto tail = " - " + kindOf(pathText(m_path.stem()));
        auto target = macroDir() / (name + tail + ".gdr");
        std::error_code ec;
        if (target != m_path && std::filesystem::exists(target, ec)) return toast("That name is taken");
        if (!file::writeBinary(toGeode(target), m_macro.exportData(false))) return toast("Save failed");
        if (target != m_path) std::filesystem::remove(m_path, ec);
        m_path = target;
        toast("Saved");
        if (m_changed) m_changed();
    }

    void rebuild(float) {
        if (m_list) m_list->removeFromParent();
        m_list = CCNode::create();
        m_mainLayer->addChild(m_list, 4);
        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        m_list->addChild(menu, 2);
        smallButton(menu, "Save", 312.f, 222.f, 60.f, [this] { save(); });

        std::vector<size_t> presses;
        for (size_t i = 0; i < m_macro.inputs.size(); i++)
            if (m_macro.inputs[i].down) presses.push_back(i);
        int pages = std::max(1, (static_cast<int>(presses.size()) + 5) / 6);
        m_page = std::clamp(m_page, 0, pages - 1);
        for (int row = 0; row < 6; row++) {
            size_t n = m_page * 6 + row;
            if (n >= presses.size()) break;
            size_t i = presses[n];
            auto const& in = m_macro.inputs[i];
            int release = neighbour(m_macro.inputs, i, 1);
            int held = release >= 0 && !m_macro.inputs[release].down ? m_macro.inputs[release].frame - in.frame : 0;
            float y = 190.f - row * 26.f;
            auto l = CCLabelBMFont::create(
                fmt::format("#{} P{}  f{}  hold {}", n + 1, in.player2 ? 2 : 1, in.frame, held).c_str(), "chatFont.fnt");
            l->setAnchorPoint({0.f, .5f});
            l->setScale(.65f);
            l->setPosition({14.f, y});
            m_list->addChild(l);
            smallButton(menu, "< f", 188.f, y, 30.f, [this, i] { move(i, -1); });
            smallButton(menu, "f >", 222.f, y, 30.f, [this, i] { move(i, 1); });
            smallButton(menu, "H-", 262.f, y, 28.f, [this, i] { hold(i, -1); });
            smallButton(menu, "H+", 294.f, y, 28.f, [this, i] { hold(i, 1); });
            smallButton(menu, "X", 334.f, y, 24.f, [this, i] { remove(i); });
        }
        auto count = CCLabelBMFont::create(fmt::format("{} / {}", m_page + 1, pages).c_str(), "bigFont.fnt");
        count->setScale(.4f);
        count->setPosition({180.f, 22.f});
        m_list->addChild(count);
        smallButton(menu, "<<", 80.f, 22.f, 36.f, [this] { m_page -= 10; later(); });
        smallButton(menu, "<", 122.f, 22.f, 36.f, [this] { m_page--; later(); });
        smallButton(menu, ">", 238.f, 22.f, 36.f, [this] { m_page++; later(); });
        smallButton(menu, ">>", 280.f, 22.f, 36.f, [this] { m_page += 10; later(); });
    }
public:
    static void open(std::filesystem::path const& path, std::function<void()> changed) {
        auto data = file::readBinary(toGeode(path));
        if (!data) return toast("Cannot read file");
        auto p = new EditPopup();
        try {
            std::vector<uint8_t> bytes = data.unwrap();
            p->m_macro = MozMacro::importData(bytes);
        } catch (std::exception const&) {
            delete p;
            return toast("Invalid .gdr file");
        }
        std::stable_sort(p->m_macro.inputs.begin(), p->m_macro.inputs.end(), byFrame);
        p->m_path = path;
        p->m_changed = std::move(changed);
        if (p->start(360.f, 270.f)) {
            p->autorelease();
            p->show();
        } else delete p;
    }
};

class MozPopup : public MozBase {
    CCNode* m_page = nullptr;
    CCMenu* m_menu = nullptr;
    // static: the menu opens again where it was closed
    static inline int m_tab = 0;
    static inline int m_player = 0;
    static inline int m_fileP = 0;
    static inline int m_superP = 0;
    static inline int m_kind = 0; // saved list: 0 full, 1 p1, 2 p2

public:
    static MozPopup* create() {
        auto p = new MozPopup();
        if (p->start(UI_W, UI_H)) {
            p->autorelease();
            return p;
        }
        delete p;
        return nullptr;
    }

protected:
    bool build() override {
        skin("MOZ Unit", UI_W, UI_H);
        line(m_mainLayer, at(12.f, 171.f), 336.f);
        rebuild(0.f);
        return true;
    }

    static void line(CCNode* parent, CCPoint pos, float width) {
        auto l = CCLayerGradient::create({YELLOW.r, YELLOW.g, YELLOW.b, 0}, {YELLOW.r, YELLOW.g, YELLOW.b, 200}, {1.f, 0.f});
        l->setContentSize({width, 1.2f});
        l->setPosition(pos);
        parent->addChild(l, 1);
    }

    // small "i" button that explains a feature
    void info(float x, float y, const char* title, const char* text) {
        auto spr = CCSprite::createWithSpriteFrameName("GJ_infoIcon_001.png");
        if (!spr) return;
        spr->setScale(.4f);
        auto item = CCMenuItemExt::createSpriteExtra(spr, [title, text](CCMenuItemSpriteExtra*) {
            InfoPopup::open(title, text);
        });
        item->setPosition(at(x, y));
        m_menu->addChild(item);
    }

    void card(float x, float y, float w, float h) {
        CCSize size{w, h};
        CCPoint mid{w / 2, h / 2};
        auto c = CCNode::create();
        c->setContentSize(size);
        c->setAnchorPoint({.5f, .5f});
        auto rim = box(size, {255, 255, 255}, mid);
        rim->setOpacity(22);
        c->addChild(rim);
        auto fill = box({w - 2.f, h - 2.f}, {0, 0, 0}, mid);
        fill->setOpacity(95);
        c->addChild(fill);
        c->addChild(shade({w - 5.f, h - 5.f}, {255, 255, 255, 10}, {255, 255, 255, 2}, mid));
        c->setPosition(at(x, y));
        m_page->addChild(c, -1);
    }

    void button(const char* text, float x, float y, float w, std::function<void()> fn,
                ccColor3B edge = EDGE, ccColor3B fill = BUTTON, ccColor3B textColor = {255, 255, 255}) {
        CCSize size{w * KX, 19.f * KY};
        auto node = frame(size, edge, fill, 1.f);
        node->addChild(shade({size.width - 4.f, size.height - 4.f}, {255, 255, 255, 24}, {0, 0, 0, 45},
            {size.width / 2, size.height / 2}));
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

public:
    void shut() { this->onClose(nullptr); }
protected:

    void rebuild(float) {
        if (m_page) m_page->removeFromParent();
        m_page = CCNode::create();
        m_mainLayer->addChild(m_page, 5);
        m_menu = CCMenu::create();
        m_menu->setPosition({0.f, 0.f});
        m_page->addChild(m_menu, 1);

        // tab bar
        const char* tabs[] = {"Macro", "Players", "Saved", "SuperTools", "Tools", "Render", "Keys"};
        for (int i = 0; i < 7; i++) {
            bool on = m_tab == i;
            button(tabs[i], 27.f + i * 51.f, 184.f, 49.f, [this, i] {
                m_tab = i;
                refresh();
            }, on ? YELLOW : EDGE, on ? YELLOW : BUTTON, on ? DARK : ccColor3B{235, 235, 235});
        }

        if (m_tab == 0) macroTab();
        else if (m_tab == 1) playersTab();
        else if (m_tab == 2) savedTab();
        else if (m_tab == 3) superTab();
        else if (m_tab == 4) toolsTab();
        else if (m_tab == 5) renderTab();
        else keysTab();
    }

    static inline int m_keyPage = 0;

    void keysTab() {
#ifdef GEODE_IS_WINDOWS
        s_bound = [self = Ref(this)] { if (self->getParent()) self->refresh(); };
        for (int row = 0; row < 5; row++) {
            int i = m_keyPage * 5 + row;
            if (i >= BIND_COUNT) break;
            float y = 157.f - row * 24.f;
            card(180.f, y, 336.f, 22.f);
            label(BINDS[i].name, 90.f, y, .34f, {255, 255, 255}, 140.f);
            auto text = s_waiting == i ? std::string("Press a key...") : keyName(saved(BINDS[i].key, 0));
            button(text.c_str(), 230.f, y, 108.f, [this, i] { s_waiting = i; refresh(); },
                s_waiting == i ? YELLOW : EDGE);
            if (canHold(i)) button(isHold(i) ? "Hold" : "Toggle", 315.f, y, 52.f, [this, i] {
                Mod::get()->setSavedValue<bool>(std::string(BINDS[i].key) + "-hold", !isHold(i));
                refresh();
            }, isHold(i) ? YELLOW : EDGE);
        }
        int v = saved("hack-speed", 50);
        label(fmt::format("Speedhack x{}", v / 100.f), 90.f, 36.f, .34f, YELLOW, 140.f);
        for (int d : {-1, 1}) {
            button(d < 0 ? "-" : "+", 225.f + (d > 0 ? 90.f : 0.f), 36.f, 40.f, [this, v, d] {
                store("hack-speed", std::clamp(v + d * 5, 5, 500));
                if (g.speed != 1.f) g.speed = saved("hack-speed", 50) / 100.f;
                refresh();
            }, YELLOW);
        }
        button("<", 140.f, 14.f, 40.f, [this] { s_waiting = -1; m_keyPage = (m_keyPage + BIND_PAGES - 1) % BIND_PAGES; refresh(); });
        label(fmt::format("{} / {}", m_keyPage + 1, BIND_PAGES), 180.f, 14.f, .3f, GREY);
        button(">", 220.f, 14.f, 40.f, [this] { s_waiting = -1; m_keyPage = (m_keyPage + 1) % BIND_PAGES; refresh(); });
        label("Esc = clear", 310.f, 14.f, .26f, GREY, 80.f);
#else
        label("Keybinds are for PC", 180.f, 100.f, .45f, GREY);
#endif
    }

    void onClose(CCObject* sender) override {
        s_waiting = -1;
        s_bound = nullptr;
        MozBase::onClose(sender);
    }

    void renderTab() {
        bool hd = saved("render-hd", 0) == 1;
        int fps = saved("render-fps", 60);
        card(180.f, 110.f, 336.f, 110.f);
        button(hd ? "1080p" : "720p", 98.f, 145.f, 150.f, [this, hd] { store("render-hd", hd ? 0 : 1); refresh(); });
        button(fmt::format("{} FPS", fps).c_str(), 262.f, 145.f, 150.f, [this, fps] {
            store("render-fps", fps == 60 ? 30 : 60);
            refresh();
        });
#ifdef MOZ_NO_RENDER
        button("Not on Android", 98.f, 115.f, 150.f, [] { startRender(); });
#else
        button("Render Full Bot", 98.f, 115.f, 150.f, [this] { close(); startRender(); }, YELLOW);
#endif
        button("Stop Render", 262.f, 115.f, 150.f, [] { finishRender("Render saved"); }, RED);
        button("Frame Counter", 98.f, 85.f, 150.f, [this] { close(); FramePopup::open(); });
        button("Open Folder", 262.f, 85.f, 150.f, [] { (void)utils::file::openFolder(toGeode(renderDir())); });
        button("Check Update", 180.f, 30.f, 160.f, [] { checkUpdate(true); });
        label("No UI, with level song", 180.f, 62.f, .3f, GREY);
    }

    static inline bool m_simple = false;

    void simpleView() {
        card(180.f, 100.f, 336.f, 128.f);
        label(fmt::format("Simple Macro: {} inputs", shownCount(0) + shownCount(1)), 180.f, 148.f, .36f, YELLOW);
        label("No player selection, records what you play", 180.f, 130.f, .27f, GREY);
        button("Record", 98.f, 101.f, 150.f, [this] { if (startSimple()) close(); }, RED);
        button("Play", 262.f, 101.f, 150.f, [this] { if (startPlay(true, true)) close(); }, YELLOW);
        button("Save", 98.f, 70.f, 150.f, [] {
            auto path = saveMacro(true, true, "FINAL");
            if (!path.empty()) EditPopup::open(path, nullptr);
        });
        button("Stop", 262.f, 70.f, 150.f, [] { stopBot(); });
        button("< Player Macro", 180.f, 20.f, 140.f, [this] { m_simple = false; refresh(); });
    }

    void macroTab() {
        if (m_simple) return simpleView();
        button("Simple Macro", 310.f, 150.f, 66.f, [this] { m_simple = true; refresh(); }, YELLOW);
        bool two = PlayLayer::get() && PlayLayer::get()->m_levelSettings->m_twoPlayerMode;
        int s = m_player;
        card(180.f, 112.f, 336.f, 104.f);

        for (int i = 0; i < 2; i++) {
            bool on = s == i;
            button(i ? "P2" : "P1", 120.f + i * 70.f, 150.f, 64.f, [this, i] { m_player = i; refresh(); },
                on ? YELLOW : EDGE, on ? YELLOW : BUTTON, on ? DARK : GREY);
        }
        label(fmt::format("{} inputs{}", shownCount(s), s && !two ? " (needs 2-player)" : ""), 180.f, 128.f, .3f, GREY);
        button("Record", 98.f, 101.f, 150.f, [this, s] { if (startRecord(s)) close(); }, RED);
        button("Play", 262.f, 101.f, 150.f, [this, s] { if (startPlay(s == 0, s == 1)) close(); }, YELLOW);
        button("Save", 98.f, 75.f, 150.f, [s] {
            auto path = saveMacro(s == 0, s == 1, s ? "P2" : "P1");
            if (!path.empty()) EditPopup::open(path, nullptr);
        });
        button("Stop", 262.f, 75.f, 150.f, [] { stopBot(); });
        button("Play Both", 66.f, 30.f, 104.f, [this] { if (startPlay(true, true)) close(); });
        button("Merge+Save", 180.f, 30.f, 104.f, [] {
            if (kept(0).empty() || kept(1).empty()) return toast("Record P1 and P2 first");
            auto path = saveMacro(true, true, "FINAL");
            if (!path.empty()) EditPopup::open(path, nullptr);
        });
        button(fmt::format("Speed x{}", g.speed).c_str(), 294.f, 30.f, 104.f, [this] {
            static const float steps[] = {.1f, .25f, .5f, .75f, 1.f, 1.5f, 2.f};
            float next = steps[0];
            for (float v : steps)
                if (v > g.speed + .001f) { next = v; break; }
            g.speed = next;
            refresh();
        });
    }

    void stepper(const char* text, const char* key, int def, int step, int lo, int hi,
                 float x, float y, const char* title, const char* help) {
        card(x, y, 162.f, 22.f);
        int v = saved(key, def);
        label(fmt::format("{} {}", text, v), x - 5.f, y, .3f, {255, 255, 255}, 78.f);
        for (int d : {-1, 1}) {
            button(d < 0 ? "-" : "+", x - 5.f + d * 52.f, y, 22.f, [this, key, v, d, step, lo, hi] {
                store(key, std::clamp(v + d * step, lo, hi));
                applyFps();
                refresh();
            }, YELLOW);
        }
        info(x + 71.f, y, title, help);
    }

    void toolsTab() {
        stepper("Offset", "offset", 0, 1, -10, 10, 95.f, 152.f, "Playback offset",
            "Shifts every replayed click by some frames. Position fix is off while it is not 0.");
        stepper("Macro TPS", "tps", 240, 60, 240, 2400, 265.f, 152.f, "Macro TPS",
            "Set this to the TPS you use in a TPS bypass mod. Saved files store it and loaded files are converted to it. This mod does not change TPS itself.");
        toggle("FPS Bypass", "fps-on", 95.f, 123.f, false,
            "Asks the game for the FPS set on the right. VSync or your screen may still limit it.");
        stepper("FPS", "fps", 240, 30, 60, 960, 265.f, 123.f, "FPS value", "Frame rate used by FPS Bypass.");
        toggle("Auto Save", "autosave", 95.f, 94.f, true, "Saves your recording when you finish or leave the level.");
        toggle("Position Fix", "posfix", 265.f, 94.f, true, "Puts the player back on the recorded position at every click so the replay does not drift.");
        toggle("HUD Label", "hud", 95.f, 65.f, true, "Shows REC, PLAY, noclip hits and death info in the top left corner.");
        toggle("Protect Other", "noclip", 265.f, 65.f, true, "2-player levels: the player the bot is not using cannot die.");
        toggle("MOZ Dash Orb", "mozorb", 265.f, 36.f, true,
            "It is the MOZ item in the editor orb tab. Cube: jumps on touch. Wave: toggles hold at the middle. Other shapes: fly the way the orb points until you click.");
        toggle("Sync Speedhack", "musicsync", 95.f, 36.f, false,
            "Follows the speed of another speedhack mod with the music pitch. Turn it off if that mod already does this.");
        bool fix = Mod::get()->getSavedValue<bool>("framefix", true);
        button(fix ? "Frame Fix: ON" : "Frame Fix: OFF", 95.f, 10.f, 162.f, [this, fix] {
            Mod::get()->setSavedValue<bool>("framefix", !fix);
            refresh();
        }, fix ? YELLOW : EDGE);
        int accent = std::clamp(saved("accent", 0), 0, 4);
        button(fmt::format("Theme: {}", ACCENTS[accent].name).c_str(), 265.f, 10.f, 162.f, [this, accent] {
            store("accent", (accent + 1) % 5);
            YELLOW = ACCENTS[(accent + 1) % 5].color;
            m_title->setColor(YELLOW);
            tintGlow();
            refresh();
        }, YELLOW);
    }

    void superTab() {
        struct Tool { const char* name; const char* key; const char* help; };
        button(m_superP ? "< Page 1" : "Page 2 >", 45.f, 13.f, 62.f, [this] {
            m_superP = 1 - m_superP;
            refresh();
        }, YELLOW);
        if (m_superP) {
            toggle("StartPos Switch", "startpos", 95.f, 150.f, false,
                "Adds < > buttons in the level to jump between start positions (PC: Q and E). Record and play a bot from the same one.");
            toggle("Click Overlay", "overlay", 265.f, 150.f, false,
                "Shows clicks, CPS and the frame number at the bottom left. Nice for showcase videos.");
            toggle("Section Slowmo", "section", 95.f, 115.f, false,
                "Slows the game and music only between the two percentages, then goes back to normal.");
            stepper("Speed %", "sec-speed", 50, 5, 10, 100, 265.f, 115.f, "Slow speed", "Speed inside the section.");
            stepper("From %", "sec-from", 50, 1, 0, 99, 95.f, 85.f, "From", "Where the slow part starts.");
            stepper("To %", "sec-to", 60, 1, 1, 100, 265.f, 85.f, "To", "Where the slow part ends.");
            return;
        }
        static const Tool tools[] = {
            {"Swift Click", "swift", "Every press is released on the same frame."},
            {"Auto Swift", "autoswift", "Hold your click and it repeats swift clicks at the click interval."},
            {"Auto Clicker", "clicker", "Clicks by itself at the click interval. Recorded like real clicks."},
            {"Gravity Lock", "gravlock", "No portal, pad or orb can flip gravity, in any game mode. For levels with very fast gravity changes."},
            {"Wave Lock", "wavelock", "Same as Gravity Lock, but only while you are the wave."},
            {"Pad Freeze", "padfreeze", "Stacked blue pad and orb are hit together but the icon does not move. Without multi activate they work only once."},
            {"Frame Advance", "frameadv", "FRAME in the level turns it on and off, STEP moves one frame. On PC enable Show Cursor In-Game in the game options."},
            {"Noclip", "noclip-all", "You cannot die. The HUD counts hits."},
            {"Hitboxes", "hitboxes", "Draws hitboxes and your icon's recent path: solids blue, hazards red, orbs and pads green."},
            {"Auto Checkpoint", "autocp", "Practice mode: places a checkpoint every second."},
            {"Death Info", "deathinfo", "HUD shows where you died and how many frames passed since your last click."},
            {"Layout Mode", "layout", "Hides decoration, plain background, white hitbox objects. Restart the level after switching. Gear = colors."},
        };
        for (int i = 0; i < 12; i++) {
            float x = i % 2 ? 265.f : 95.f;
            float y = 156.f - (i / 2) * 23.f;
            toggle(tools[i].name, tools[i].key, x, y, false, tools[i].help);
        }
        if (auto gear = CCSprite::createWithSpriteFrameName("GJ_optionsBtn_001.png")) {
            gear->setScale(.28f);
            auto item = CCMenuItemExt::createSpriteExtra(gear, [](CCMenuItemSpriteExtra*) { LayoutPopup::open(); });
            item->setPosition(at(310.f, 13.f));
            m_menu->addChild(item);
        }
        stepper("Interval", "cps-frames", 12, 2, 2, 120, 180.f, 13.f, "Click interval",
            "Frames between clicks for Auto Clicker and Auto Swift.");
    }

    void toggle(const char* name, const char* key, float x, float y, bool def, const char* help) {
        bool on = Mod::get()->getSavedValue<bool>(key, def);
        card(x, y, 162.f, 22.f);
        label(name, x - 30.f, y, .32f, {255, 255, 255}, 88.f);
        std::string k = key;
        button(on ? "ON" : "OFF", x + 38.f, y, 34.f, [this, k, on] {
            Mod::get()->setSavedValue<bool>(k, !on);
            applyFps();
            refresh();
        }, on ? YELLOW : GREY, on ? YELLOW : BUTTON, on ? DARK : GREY);
        info(x + 68.f, y, name, help);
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
        button("Show Players 2s", 180.f, 52.f, 160.f, [this] { close(); markPlayers(); });
        button("Swap P1 / P2", 180.f, 30.f, 160.f, [this] {
            stopAnalysis("Analysis stopped");
            releaseBot();
            clearQueue();
            keepBest(true, true);
            g.best[0].clear();
            g.best[1].clear();
            std::swap(g.slot[0], g.slot[1]);
            clearPaths();
            for (int s = 0; s < 2; s++)
                for (auto& in : g.slot[s]) {
                    in.player2 = s == 1;
                    in.fix = false; // positions belong to the other player
                }
            g.mode = Mode::Idle;
            g.playSlot[0] = g.playSlot[1] = false;
            refresh();
        }, YELLOW);
        info(270.f, 30.f, "Swap", "Exchanges the clicks of Player 1 and Player 2.");
    }

    void savedTab() {
        std::vector<std::filesystem::path> files;
        std::error_code ec;
        for (auto const& e : std::filesystem::directory_iterator(macroDir(), ec))
            if (e.path().extension() == ".gdr" || e.path().extension() == ".json") files.push_back(e.path());
        const char* kinds[] = {"Full Bot", "P1 Bot", "P2 Bot"};
        for (int k = 0; k < 3; k++) {
            bool on = m_kind == k;
            button(kinds[k], 80.f + k * 100.f, 157.f, 92.f, [this, k] {
                m_kind = k;
                m_fileP = 0;
                refresh();
            }, YELLOW, on ? YELLOW : BUTTON, on ? DARK : ccColor3B{255, 255, 255});
        }
        info(354.f, 157.f, "Saved bots",
            "Full Bot: both players. P1 Bot / P2 Bot: one player. Loading P1 then P2 keeps both. .gdr and .gdr.json files from other bots can be put in the folder.");
        button("Folder", 325.f, 14.f, 52.f, [] { (void)utils::file::openFolder(toGeode(macroDir())); });
        std::erase_if(files, [this](std::filesystem::path const& path) {
            auto stem = pathText(path.stem());
            auto has = [&stem](const char* a, const char* b) {
                return stem.find(a) != std::string::npos || stem.find(b) != std::string::npos;
            };
            // new names end in "] P1", old ones look like "id_P1_time"
            int kind = has("] P1", "_P1") || has("P1 Bot", "P1 Bot") ? 1
                : has("] P2", "_P2") || has("P2 Bot", "P2 Bot") ? 2 : 0;
            return kind != m_kind;
        });
        if (files.empty()) {
            m_fileP = 0;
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
            auto name = CCLabelBMFont::create(pathText(path.stem()).c_str(), "chatFont.fnt");
            name->setAnchorPoint({0.f, .5f});
            name->setPosition(at(22.f, y));
            name->limitLabelWidth(170.f * KX, .65f, .1f);
            m_page->addChild(name);
            button("Edit", 224.f, y, 44.f, [this, path] {
                EditPopup::open(path, [self = Ref(this)] { if (self->getParent()) self->refresh(); });
            });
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

#ifdef GEODE_IS_WINDOWS
static void setOpt(const char* key, const char* name, bool on) {
    Mod::get()->setSavedValue<bool>(key, on);
    toast(fmt::format("{}: {}", name, on ? "ON" : "OFF"));
}

// down = false only arrives for Hold binds
static void runBind(int id, bool down) {
    auto pl = PlayLayer::get();
    bool hold = isHold(id);
    if (id == 0) {
        auto scene = CCDirector::get()->getRunningScene();
        auto open = scene ? scene->getChildByType<MozPopup>(0) : nullptr;
        if (open && (!down || !hold)) return open->shut();
        if (!down) return;
        if (pl && !pl->m_isPaused) pl->pauseGame(false);
        return openMoz();
    }
    if (!pl) return;
    auto flip = [&](const char* key, const char* name) { setOpt(key, name, hold ? down : !opt(key)); };
    auto bot = [&](auto start) {
        if (down) start();
        else stopBot();
    };
    switch (id) {
        case 1: {
            float v = saved("hack-speed", 50) / 100.f;
            g.speed = (hold ? down : g.speed == 1.f) ? v : 1.f;
            toast(fmt::format("Speed x{}", g.speed));
            break;
        }
        case 2: bot([] { startRecord(0); }); break;
        case 3: bot([] { startRecord(1); }); break;
        case 4: bot([] { startPlay(true, false); }); break;
        case 5: bot([] { startPlay(false, true); }); break;
        case 6: bot([] { startPlay(true, true); }); break;
        case 7: if (down) { finishRender("Render saved"); stopBot(); } break;
        case 8: saveMacro(true, true, "FINAL"); break;
        case 9: flip("noclip-all", "Noclip"); break;
        case 10: flip("hitboxes", "Hitboxes"); break;
        case 11: flip("layout", "Layout (restart level)"); break;
        case 12:
        case 15:
            // Frame Advance in Toggle type only freezes / unfreezes the level
            if (id == 15 && !hold) { flip("frameadv", "Frame Advance"); break; }
            if (down) {
                if (id == 15 && !opt("frameadv")) setOpt("frameadv", "Frame Advance", true);
                g.stepOnce = true;
                if (hold) { g.stepKey++; g.stepWait = .25f; }
            } else if (g.stepKey > 0) g.stepKey--;
            break;
        case 13: startRender(); break;
        case 14: startAnalysis(); break;
        case 16: bot([] { startSimple(); }); break;
        case 17: bot([] { startPlay(true, true); }); break;
    }
}

static bool stepStartPos(int step);

// key that is down for each action, so a release is matched even after a rebind
static std::map<int, int> s_down;

static bool handleKey(int key, bool down, bool repeat) {
    if (key <= 0) return false;
    if (!down) {
        auto it = s_down.find(key);
        if (it != s_down.end()) {
            int id = it->second;
            s_down.erase(it);
            runBind(id, false);
        }
        return false; // the game must see releases too
    }
    if (repeat) return s_down.contains(key);
    if (s_waiting >= 0) {
        // Escape clears the bind
        if (key != static_cast<int>(KEY_Escape))
            for (auto const& bind : BINDS)
                if (saved(bind.key, 0) == key) store(bind.key, 0);
        store(BINDS[s_waiting].key, key == static_cast<int>(KEY_Escape) ? 0 : key);
        s_waiting = -1;
        if (s_bound) s_bound();
        return true;
    }
    auto scene = CCDirector::get()->getRunningScene();
    if (!scene || scene->getChildByType<EditPopup>(0)) return false; // typing a name
    bool playing = PlayLayer::get() != nullptr;
    for (int i = 0; i < BIND_COUNT; i++)
        if (saved(BINDS[i].key, 0) == key) {
            // outside a level only the menu key, so search boxes keep working
            if (!playing && i != 0) return false;
            if (isHold(i)) s_down[key] = i;
            runBind(i, true);
            return true;
        }
    // StartPos Switch: Q previous, E next (a keybind on these keys wins)
    if (key == static_cast<int>(KEY_Q)) return stepStartPos(-1);
    if (key == static_cast<int>(KEY_E)) return stepStartPos(1);
    return false;
}

#if GEODE_COMP_GD_VERSION >= 22090
$execute {
    KeyboardInputEvent().listen([](KeyboardInputData& data) {
        return handleKey(static_cast<int>(data.key), data.action != KeyboardInputData::Action::Release,
            data.action == KeyboardInputData::Action::Repeat);
    }).leak();
}
#else
class $modify(CCKeyboardDispatcher) {
#if GEODE_COMP_GD_VERSION >= 22081
    bool dispatchKeyboardMSG(enumKeyCodes key, bool down, bool repeat, double time) {
        if (handleKey(static_cast<int>(key), down, repeat)) return true;
        return CCKeyboardDispatcher::dispatchKeyboardMSG(key, down, repeat, time);
    }
#else
    bool dispatchKeyboardMSG(enumKeyCodes key, bool down, bool repeat) {
        if (handleKey(static_cast<int>(key), down, repeat)) return true;
        return CCKeyboardDispatcher::dispatchKeyboardMSG(key, down, repeat);
    }
#endif
};
#endif
#endif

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
    if (auto first = menu->getChildByType<CCMenuItemSpriteExtra>(0)) // ignore a press animation in progress
        size = first->getContentSize().height * first->m_baseScale;
    auto spr = CCSprite::create("moz.png"_spr);
    if (!spr) return;
    spr->setScale(size / spr->getContentSize().height);
    auto btn = CCMenuItemExt::createSpriteExtra(spr, [](CCMenuItemSpriteExtra*) { openMoz(); });
    btn->setID("moz-button"_spr);
    menu->addChild(btn);
    if (!own) menu->updateLayout();
    // the layout rescales the buttons: without this they jump in size when touched
    for (auto child : CCArrayExt<CCNode*>(menu->getChildren()))
        if (auto item = typeinfo_cast<CCMenuItemSpriteExtra*>(child)) item->m_baseScale = item->getScale();
}

// the slot the bot is not using in a 2-player level (-1 = none)
static int unusedSlot(GJBaseGameLayer* l) {
    // one player on screen: it is never hidden or protected
    if (g.mode == Mode::Idle || (g.mode == Mode::Record && g.simple) || !l->m_levelSettings->m_twoPlayerMode || !l->m_gameState.m_isDualMode) return -1;
    if (g.mode == Mode::Record) return 1 - g.recSlot;
    if (g.lead) return 0;
    if (!Mod::get()->getSavedValue<bool>("noclip", true)) return -1;
    if (g.playSlot[0] != g.playSlot[1]) return g.playSlot[0] ? 1 : 0;
    return -1;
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
        applyFps();
        return true;
    }
};

class $modify(PlayerObject) {
    void flipGravity(bool flip, bool noEffects) {
        auto pl = PlayLayer::get();
        if (pl && !g.resetting && (opt("gravlock") || (m_isDart && opt("wavelock"))) &&
            (this == pl->m_player1 || this == pl->m_player2)) return;
        PlayerObject::flipGravity(flip, noEffects);
    }
};

class $modify(CCScheduler) {
    void update(float dt) {
        auto pl = PlayLayer::get();
        bool running = pl && !pl->m_isPaused;
        if (!running) g.stepKey = 0;
        else if (g.stepKey > 0 && (g.stepWait -= std::min(dt, .1f)) <= 0.f) {
            g.stepOnce = true; // one frame per rendered frame while held
            g.stepWait = 1.f / 30.f;
        }
        // look for a new release on the main menu: right away, then every 3 minutes
        static auto nextCheck = std::chrono::steady_clock::time_point{};
        if (!pl && std::chrono::steady_clock::now() >= nextCheck) {
            auto scene = CCDirector::get()->getRunningScene();
            if (scene && scene->getChildByType<MenuLayer>(0)) {
                nextCheck = std::chrono::steady_clock::now() + std::chrono::minutes(3);
                checkUpdate(false);
            }
        }
        if (!pl) statsTick();
        // music follows the speed; only touched when it has to change
        static float applied = 1.f;
        static float external = 1.f;
        static auto last = std::chrono::steady_clock::now();
        auto now = std::chrono::steady_clock::now();
        float real = std::chrono::duration<float>(now - last).count();
        last = now;
        // another speedhack shows up as dt differing from real time
        if (running && opt("musicsync") && real > .001f && real < .25f)
            external += (std::clamp(dt / real, .1f, 4.f) - external) * .05f;
        else external = 1.f;
        float outside = std::abs(external - 1.f) > .08f ? std::round(external * 20.f) / 20.f : 1.f;
        bool hold = running && opt("frameadv") && !rd.on && !an.on;
        static bool held = false;
        if (hold != held) {
            if (auto audio = FMODAudioEngine::sharedEngine()) {
                FMOD::ChannelGroup* master = nullptr;
                if (audio->m_system && audio->m_system->getMasterChannelGroup(&master) == FMOD_OK && master) {
                    master->setPaused(hold);
                    held = hold;
                }
            }
        }
        float mine = g.speed * (running ? g.slow : 1.f);
        float want = running ? mine * outside : 1.f;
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
        if (rd.on && running) {
            float step = 1.f / rd.fps;
            CCScheduler::update(step);
            captureFrame();
            if (rd.tail >= 0.f && (rd.tail -= step) < 0.f) finishRender("Render saved: " + pathText(rd.file.filename()));
            return;
        }
        CCScheduler::update(running && mine != 1.f ? dt * mine : dt);
    }
};

// blue pads and orbs of the current level
static std::vector<GameObject*> s_bluePads, s_blueOrbs;
// pads / orbs a player is currently "ghost touching"
static std::vector<std::pair<EffectGameObject*, PlayerObject*>> s_touching;

// MOZ Dash Orb = green dash orb carrying this group
static constexpr int MOZ_GROUP = 9999;
static std::vector<GameObject*> s_mozOrbs;
struct OrbState {
    std::vector<std::pair<GameObject*, PlayerObject*>> used;
    struct Glide { bool on = false; CCPoint from; float slope = 0.f; } glide[2];
    bool holding[2] = {false, false};
} s_orb;

static bool isMozOrb(GameObject* o) {
    if (!o || o->m_objectID != 1704 || !o->m_groups) return false;
    for (int i = 0; i < o->m_groupCount && i < 10; i++)
        if (o->m_groups->at(i) == MOZ_GROUP) return true;
    return false;
}

// counts the pad or orb as used (animation + activation) without moving the player
static void ghostHit(PlayerObject* player, EffectGameObject* object) {
    auto key = std::make_pair(object, player);
    if (std::find(s_touching.begin(), s_touching.end(), key) != s_touching.end()) return;
    s_touching.push_back(key);
    // a used object without multi activate stays dead
    if (!object->m_isMultiActivate && object->hasBeenActivatedByPlayer(player)) return;
    object->activatedByPlayer(player);
    object->triggerActivated(player->getPositionX());
    if (object->m_objectType == GameObjectType::GravityRing)
        static_cast<RingObject*>(object)->spawnCircle();
    player->spawnCircle();
}

#ifdef GEODE_IS_WINDOWS
static bool mouseOnFrameButton();
#endif

class $modify(MozGameLayer, GJBaseGameLayer) {
    void note(bool down, int button) {
        if (button != 1) return;
        g.pressed = down;
        if (down) g.presses.push_back(curFrame(this));
    }

    // the game swaps the two sides itself when this option is on
    bool flipped() {
        return m_levelSettings->m_twoPlayerMode && GameManager::sharedState()->getGameVariable("0010");
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        auto pl = PlayLayer::get();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this || g.injecting || g.resetting) {
            if (g.injecting && !g.resetting) this->note(down, button);
            if (g.injecting && down) s_orb.glide[isPlayer1 ? 0 : 1].on = false;
            return GJBaseGameLayer::handleButton(down, button, isPlayer1);
        }

#ifdef GEODE_IS_WINDOWS
        if (down && button == 1 && !g.autoInput && mouseOnFrameButton()) return;
#endif

        // until the split, every click belongs to the only player (P1)
        bool two = m_levelSettings->m_twoPlayerMode && m_gameState.m_isDualMode;
        // Scarlet Utils (Maintain Gravity) re-sends clicks every tick from the key each
        // side is holding, so with it installed every side stays with its own player
        static bool const scarlet = Loader::get()->isModLoaded("scarlet.utils");
        if (g.mode == Mode::Record && two && !g.simple && !scarlet) {
            // either side's key plays the recorded player. The newest press owns the button,
            // so a press or release sent by another mod can never lock the input
            if (button >= 0 && button < 4) {
                int side = isPlayer1 ? 0 : 1;
                auto target = g.recSlot ? m_player2 : m_player1;
                if (down) {
                    g.source[button] = side;
                    if (target && target->m_holdingButtons[button]) return;
                } else {
                    if (g.source[button] >= 0 && g.source[button] != side) return;
                    g.source[button] = -1;
                }
            }
            isPlayer1 = (g.recSlot == 0) != this->flipped();
        }
        int slot = (two && isPlayer1 == this->flipped()) ? 1 : 0;

        // ignore real input for a player the macro controls. This comes first: mods like
        // Maintain Gravity send such inputs every tick and they must not count as clicks
        if (g.mode != Mode::Idle && g.playSlot[slot]) return;

        if (button == 1 && !g.autoInput) g.held = down;
        if (down) g.lastClick = recFrame(this);
        if (down && !g.autoInput) s_orb.glide[slot].on = false; // a click ends the flight

        bool record = g.mode == Mode::Record && (g.simple || slot == g.recSlot || (g.fillP1 && slot == 0));
        if (record) {
            // a repeated press or release (other mods re-send them) is not a new input
            for (auto it = g.slot[slot].rbegin(); it != g.slot[slot].rend(); ++it)
                if (it->button == button) {
                    record = it->down != down;
                    break;
                }
        }
        if (record) {
            MozInput in(recFrame(this), button, slot == 1, down);
            if (auto p = slot ? m_player2 : m_player1) {
                in.fix = true;
                in.x = p->m_position.x;
                in.y = p->m_position.y;
                in.vel = p->m_yVelocity;
            }
            g.slot[slot].push_back(in);
        }
        this->note(down, button);
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
        // Swift Click only releases jumps. A press coming right back after a swift release
        // is Maintain Gravity wanting the button held: releasing it again would loop forever
        if (down && button == 1 && opt("swift")) {
            int now = curFrame(this);
            int gap = now - g.swiftFrame[slot];
            if (scarlet && gap >= 0 && gap <= 1) return;
            g.swiftFrame[slot] = now;
            bool was = g.autoInput;
            g.autoInput = true;
            this->handleButton(false, button, isPlayer1);
            g.autoInput = was;
        }
    }

    // Maintain Gravity (Scarlet Utils) queues its own clicks every tick. For a player
    // the bot controls they are removed from the queue, so they never reach the game
    void dropBotInputs() {
        auto pl = PlayLayer::get();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this || g.mode == Mode::Idle) return;
        if (!g.playSlot[0] && !g.playSlot[1]) return;
        bool two = m_levelSettings->m_twoPlayerMode && m_gameState.m_isDualMode;
        bool flip = this->flipped();
        m_queuedButtons.erase(std::remove_if(m_queuedButtons.begin(), m_queuedButtons.end(),
            [two, flip](PlayerButtonCommand const& c) {
                return g.playSlot[two && c.m_isPlayer2 != flip ? 1 : 0];
            }), m_queuedButtons.end());
    }

#if GEODE_COMP_GD_VERSION >= 22081
    void processQueuedButtons(float dt, bool clearInputQueue) {
        this->dropBotInputs();
        GJBaseGameLayer::processQueuedButtons(dt, clearInputQueue);
    }
#else
    void processQueuedButtons() {
        this->dropBotInputs();
        GJBaseGameLayer::processQueuedButtons();
    }
#endif

    void playDue() {
        auto pl = PlayLayer::get();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this || g.mode == Mode::Idle || g.resetting) return;
        int frame = curFrame(this);
        int offset = frameOffset();
        while (g.next < g.queue.size() && static_cast<int>(g.queue[g.next].frame) + offset <= frame) {
            auto const& in = g.queue[g.next++];
            if (g.lead && !in.player2 && m_gameState.m_isDualMode) continue;
            // a dual macro on a normal level: P1 keeps its own clicks only
            if (in.player2 && !m_levelSettings->m_twoPlayerMode && g.playSlot[0] && !g.slot[0].empty()) continue;
            auto p = in.player2 ? m_player2 : m_player1;
            if (in.fix && p && !p->m_isDead && offset == 0 && (!in.player2 || m_gameState.m_isDualMode) && closeTo(p, in.x, in.y) && (!an.on || an.d == 0 || g.next - 1 < an.clicks[an.i]) && Mod::get()->getSavedValue<bool>("posfix", true)) { // position / velocity fix
                p->m_position = CCPoint{in.x, in.y};
                p->setPosition(CCPoint{in.x, in.y});
                p->m_yVelocity = in.vel;
            }
            if (an.on && an.phase == 0 && p && g.next - 1 == an.clicks[an.i]) an.pos = p->m_position;
            g.injecting = true;
            this->handleButton(in.down, in.button, in.player2 == this->flipped());
            g.injecting = false;
        }
    }

    void autoInput(bool down) {
        g.autoInput = true;
        this->handleButton(down, 1, true);
        g.autoInput = false;
    }

    void autoClick() {
        auto pl = PlayLayer::get();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this) return;
        // turned off (or the bot took over) in the middle of a click: let go
        if (g.autoHeld && (!opt("clicker") || g.mode == Mode::Play)) {
            g.autoHeld = false;
            if (!g.held) this->autoInput(false);
        }
        if (g.mode == Mode::Play || m_player1->m_isDead) return;
        int frame = curFrame(this);
        // half ticks run the same frame twice: act once
        if (frame == g.autoFrame) return;
        g.autoFrame = frame;
        int every = clickInterval();
        int step = frame % every;
        if (opt("autoswift") && g.held && step == 0) {
            this->autoInput(false);
            this->autoInput(true);
        } else if (opt("clicker")) {
            if (step == 0) {
                g.autoHeld = !opt("swift");
                this->autoInput(true);
            } else if (g.autoHeld && step >= every / 2) {
                g.autoHeld = false;
                this->autoInput(false);
            }
        }
    }

    // blue pad and blue orb stacked on each other
    static bool stacked(GameObject* object) {
        if (!object || !PlayLayer::get()) return false;
        bool pad = object->m_objectType == GameObjectType::GravityPad;
        if (!pad && object->m_objectType != GameObjectType::GravityRing) return false;
        auto rect = object->getObjectRect();
        for (auto other : pad ? s_blueOrbs : s_bluePads)
            if (rect.intersectsRect(other->getObjectRect())) return true;
        return false;
    }

    void bumpPlayer(PlayerObject* player, EffectGameObject* object) {
        if (opt("padfreeze") && stacked(object)) {
            // the pad and the orb on it are hit in the same tick
            ghostHit(player, object);
            auto rect = object->getObjectRect();
            for (auto orb : s_blueOrbs)
                if (rect.intersectsRect(orb->getObjectRect()))
                    ghostHit(player, static_cast<EffectGameObject*>(orb));
            return;
        }
        GJBaseGameLayer::bumpPlayer(player, object);
    }

    void orbTick(PlayerObject* p, int side) {
        if (!p || p->m_isDead || !Mod::get()->getSavedValue<bool>("mozorb", true)) return;
        auto rect = p->getObjectRect();
        bool cube = !(p->m_isShip || p->m_isBall || p->m_isBird || p->m_isDart ||
                      p->m_isRobot || p->m_isSpider || p->m_isSwing);
        for (auto orb : s_mozOrbs) {
            auto key = std::make_pair(orb, p);
            auto it = std::find(s_orb.used.begin(), s_orb.used.end(), key);
            if (!rect.intersectsRect(orb->getObjectRect())) {
                if (it != s_orb.used.end()) s_orb.used.erase(it);
                continue;
            }
            if (it != s_orb.used.end()) continue;
            if (p->m_isDart && p->getPositionX() < orb->getPositionX()) continue; // wait for the middle
            s_orb.used.push_back(key);
            if (cube) {
                p->propellPlayer(1.f, false, static_cast<int>(GameObjectType::YellowJumpPad));
            } else if (p->m_isDart) {
                s_orb.holding[side] = !(s_orb.holding[side] || p->m_holdingButtons[1]);
                g.injecting = true;
                this->handleButton(s_orb.holding[side], 1, (side == 0) != this->flipped());
                g.injecting = false;
            } else {
                float angle = std::clamp(-orb->getRotation(), -70.f, 70.f) * 3.14159265f / 180.f;
                s_orb.glide[side] = {true, p->m_position, std::tan(angle)};
            }
        }
        auto& glide = s_orb.glide[side];
        if (glide.on) {
            float y = glide.from.y + std::abs(p->m_position.x - glide.from.x) * glide.slope;
            p->m_position.y = y;
            p->setPosition(p->m_position);
            p->m_yVelocity = 0.0;
        }
    }

    void mozOrbs() {
        auto pl = PlayLayer::get();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this || s_mozOrbs.empty()) return;
        this->orbTick(m_player1, 0);
        if (m_gameState.m_isDualMode) this->orbTick(m_player2, 1);
    }

    void framePath() {
        auto pl = PlayLayer::get();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this || g.mode == Mode::Idle || an.on || g.resetting) return;
        bool two = m_levelSettings->m_twoPlayerMode;
        int frame = g.tickFrame;
        for (int sl = 0; sl < 2; sl++) {
            if (sl == 1 && !m_gameState.m_isDualMode) continue;
            int own = two ? sl : 0; // the slot whose clicks move this icon
            auto p = sl ? m_player2 : m_player1;
            if (!p || p->m_isDead) continue;
            auto& path = g.path[sl];
            if (g.mode == Mode::Record && (g.simple || own == g.recSlot || (g.fillP1 && own == 0))) {
                Pt now{frame, p->m_position.x, p->m_position.y, p->m_yVelocity, p->getRotation()};
                if (!path.empty() && path.back().frame == frame) path.back() = now;
                else if (path.empty() || path.back().frame < frame) path.push_back(now);
            } else if (g.playSlot[own] && frameOffset() == 0 && Mod::get()->getSavedValue<bool>("framefix", true)) {
                auto it = std::lower_bound(path.begin(), path.end(), frame,
                    [](Pt const& a, int f) { return a.frame < f; });
                if (it == path.end() || (it->frame != frame && it == path.begin())) continue;
                Pt to = *it;
                if (to.frame != frame) { // a converted TPS leaves gaps between points
                    auto const& from = *(it - 1);
                    float t = static_cast<float>(frame - from.frame) / static_cast<float>(to.frame - from.frame);
                    to.x = from.x + (to.x - from.x) * t;
                    to.y = from.y + (to.y - from.y) * t;
                    to.vel = from.vel;
                    to.rot = from.rot;
                }
                if (!closeTo(p, to.x, to.y)) continue; // small drift only
                p->m_position = CCPoint{to.x, to.y};
                p->setPosition(CCPoint{to.x, to.y});
                p->m_yVelocity = to.vel;
                if (to.rot > -99999.f) p->setRotation(to.rot);
            }
        }
    }

    void playerTouchedRing(PlayerObject* player, RingObject* object) {
        if (isMozOrb(object)) return; // never behaves as a normal dash orb
        if (opt("padfreeze") && stacked(object)) return;
        GJBaseGameLayer::playerTouchedRing(player, object);
    }

    void update(float dt) {
        auto pl = PlayLayer::get();
        if (pl && static_cast<GJBaseGameLayer*>(pl) == this && opt("frameadv") && !rd.on && !an.on) {
            if (!g.stepOnce) return;
            g.stepOnce = false;
            dt = 1.01f / static_cast<float>(macroTps());
        }
        GJBaseGameLayer::update(dt);
    }

#if GEODE_COMP_GD_VERSION >= 22081
    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        this->autoClick();
        this->playDue();
        g.tickFrame = curFrame(this);
        g.inTick = true;
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        g.inTick = false;
        this->mozOrbs();
        if (!isHalfTick) this->framePath();
    }
#else
    void processCommands(float dt) {
        this->autoClick();
        this->playDue();
        g.tickFrame = curFrame(this);
        g.inTick = true;
        GJBaseGameLayer::processCommands(dt);
        g.inTick = false;
        this->mozOrbs();
        this->framePath();
    }
#endif
};

class $modify(MozPlayLayer, PlayLayer) {
    struct Fields {
        // what the game was doing when each checkpoint was placed
        struct Side { double yVel = 0.0, xVel = 0.0; bool ground = false, buffered = false; };
        struct Saved {
            int frame = 0; Side p1, p2;
            int session = -1;                  // recording these sizes belong to
            size_t inputs[2] = {0, 0}, points[2] = {0, 0};
        };
        std::unordered_map<CheckpointObject*, Saved> checkpoints;
        CCLabelBMFont* hud = nullptr;
        CCLabelBMFont* state = nullptr;
        bool noclipped = false; // this attempt used noclip: don't save progress
        bool ownMusic = false;  // song / time warp triggers: leave the music to the level
        float syncWait = 0.f;
        CCMenu* step = nullptr;                  // frame advance buttons
        CCMenuItemSpriteExtra* stepItem = nullptr;
        ButtonSprite* frameSprite = nullptr;
        std::vector<GameObject*> solid;   // objects that have a hitbox
        std::vector<GameObject*> removed; // layout mode: decoration and no-touch
        CCDrawNode* outline = nullptr;    // hitboxes of hidden objects
        CCDrawNode* floor = nullptr;      // flat ground
        CCDrawNode* draw = nullptr;
        std::vector<CCRect> trail;
        CCLayerColor* flat = nullptr;
        bool layout = false;              // fixed when the level is loaded
        int lastCheckpoint = 0;
        std::vector<StartPosObject*> starts;
        int start = -1;                   // -1 = beginning
        CCMenu* switcher = nullptr;
        CCLabelBMFont* startLabel = nullptr;
        CCLabelBMFont* clicks = nullptr;
        CCNode* marks = nullptr;
        size_t shown = 0;
    };

    void drawMarks() {
        auto node = m_fields->marks;
        if (!node) return;
        size_t count = an.level == g.levelID ? an.marks.size() : 0;
        if (count == m_fields->shown) return;
        m_fields->shown = count;
        node->removeAllChildren();
        for (size_t i = 0; i < count; i++) {
            auto const& m = an.marks[i];
            auto c = windowColor(m.window);
            ccColor4F f{c.r / 255.f, c.g / 255.f, c.b / 255.f, 1.f};
            CCPoint up{m.pos.x, m.pos.y + 32.f};
            auto d = CCDrawNode::create();
            d->drawDot(m.pos, 2.5f, f);
            d->drawDot(up, 11.f, {f.r, f.g, f.b, .35f});
            d->drawDot(up, 9.f, f);
            d->drawDot(up, 7.f, {.12f, .09f, .02f, 1.f});
            node->addChild(d);
            auto l = CCLabelBMFont::create(windowText(m.window).c_str(), "bigFont.fnt");
            l->setScale(.3f);
            l->setColor(c);
            l->setPosition(up);
            node->addChild(l, 1);
        }
    }

    void switchStart(int step) {
        auto& list = m_fields->starts;
        if (list.empty()) return;
        std::sort(list.begin(), list.end(), [](auto a, auto b) { return a->getPositionX() < b->getPositionX(); });
        int count = static_cast<int>(list.size()) + 1;
        m_fields->start = (m_fields->start + 1 + step + count) % count - 1;
        stopBot(); // macros belong to one starting point; a recording is kept, not dropped
        m_isTestMode = true;
        auto target = m_fields->start < 0 ? nullptr : list[m_fields->start];
#if GEODE_COMP_GD_VERSION >= 22090
        this->removeAllCheckpoints();
        m_startPosObject = target;
        if (target) this->loadStartPosObject(target);
#else
        m_currentCheckpoint = nullptr;
        this->setStartPosObject(target);
#endif
        this->resetLevelFromStart();
        this->startMusic();
    }


    void addObject(GameObject* object) {
        PlayLayer::addObject(object);
        if (!object) return;
        if (object->m_objectID == 1934 || object->m_objectID == 3605 || object->m_objectID == 1935)
            m_fields->ownMusic = true;
        if (object->m_objectID == 31) s_hasStartPos = true;
        if (object->m_objectID == 31)
            m_fields->starts.push_back(static_cast<StartPosObject*>(object));
        auto type = object->m_objectType;
        if (isMozOrb(object)) {
            s_mozOrbs.push_back(object);
            object->m_isHide = true; // visible in the editor only
            return;
        }
        if (m_fields->layout && (type == GameObjectType::Decoration || object->m_isNoTouch)) {
            object->m_isHide = true;
            m_fields->removed.push_back(object);
            return;
        }
        if (type == GameObjectType::Decoration || type == GameObjectType::Modifier) return;
        if (m_fields->layout) object->m_isHide = false;
        m_fields->solid.push_back(object);
        if (type == GameObjectType::GravityPad) s_bluePads.push_back(object);
        if (type == GameObjectType::GravityRing) s_blueOrbs.push_back(object);
    }

    static bool isOrbOrPortal(GameObject* o) {
        switch (o->m_objectType) {
            case GameObjectType::Solid:
            case GameObjectType::Slope:
            case GameObjectType::Hazard:
            case GameObjectType::AnimatedHazard: return false;
            default: return true;
        }
    }

    void updateVisibility(float dt) {
        PlayLayer::updateVisibility(dt);
        if (!m_fields->layout) return;
        auto color = swatch("lay-obj", 3);
        bool keep = opt("lay-keep");
        for (auto o : m_fields->removed) o->setVisible(false);
        auto outline = m_fields->outline;
        if (outline) outline->clear();
        float px = m_player1 ? m_player1->getPositionX() : 0.f;
        ccColor4F line{color.r / 255.f, color.g / 255.f, color.b / 255.f, 1.f};
        for (auto o : m_fields->solid) {
            auto type = o->m_objectType;
            bool block = type == GameObjectType::Solid;
            bool hazard = type == GameObjectType::Hazard || type == GameObjectType::AnimatedHazard;
            // outline blocks and hazards so invisible ones are seen too
            if (outline && (block || hazard) && !o->m_isGroupDisabled && std::abs(o->getPositionX() - px) < 700.f) {
                auto r = o->getObjectRect();
                CCPoint v[4] = {{r.getMinX(), r.getMinY()}, {r.getMinX(), r.getMaxY()},
                                {r.getMaxX(), r.getMaxY()}, {r.getMaxX(), r.getMinY()}};
                outline->drawPolygon(v, 4, {0.f, 0.f, 0.f, 0.f}, .5f, hazard ? ccColor4F{1.f, .25f, .25f, 1.f} : line);
            }
            if (!o->getParent()) continue;
            o->setVisible(true);
            o->setOpacity(255);
            if (keep && isOrbOrPortal(o)) continue;
            o->setObjectColor(color);
            if (o->m_colorSprite) o->m_colorSprite->setColor(color);
            if (o->m_glowSprite) o->m_glowSprite->setVisible(false);
        }
        if (m_background) m_background->setVisible(false);
        if (m_middleground) m_middleground->setVisible(false);
        if (m_fields->flat) m_fields->flat->setColor(swatch("lay-bg", 0));

        // plain ground instead of the textured one
        auto floor = m_fields->floor;
        if (!floor) return;
        floor->clear();
        auto ground = swatch("lay-ground", 1);
        ccColor4F fill{ground.r / 255.f, ground.g / 255.f, ground.b / 255.f, 1.f};
        auto win = CCDirector::get()->getWinSize();
        for (auto layer : {m_groundLayer, m_groundLayer2}) {
            if (!layer) continue;
            bool top = layer == m_groundLayer2;
            bool shown = layer->isVisible() || layer->getTag() == 7001;
            if (layer->isVisible()) layer->setTag(7001);
            layer->setVisible(false);
            if (!shown) continue;
            float y = layer->getPositionY();
            float from = top ? y : 0.f, to = top ? win.height : y;
            if (to <= from) continue;
            CCPoint v[4] = {{0.f, from}, {0.f, to}, {win.width, to}, {win.width, from}};
            floor->drawPolygon(v, 4, fill, .5f, {1.f, 1.f, 1.f, 1.f});
        }
    }

    void drawHitboxes() {
        auto draw = m_fields->draw;
        if (!draw) return;
        draw->clear();
        if (!opt("hitboxes") || !m_player1) {
            m_fields->trail.clear();
            return;
        }
        auto add = [draw](CCRect const& r, ccColor4F c) {
            CCPoint v[4] = {{r.getMinX(), r.getMinY()}, {r.getMinX(), r.getMaxY()},
                            {r.getMaxX(), r.getMaxY()}, {r.getMaxX(), r.getMinY()}};
            draw->drawPolygon(v, 4, {c.r, c.g, c.b, .12f}, .5f, c);
        };
        float px = m_player1->getPositionX();
        for (auto o : m_fields->solid) {
            if (!o->getParent() || std::abs(o->getPositionX() - px) > 600.f) continue;
            auto type = o->m_objectType;
            ccColor4F c{0.f, 1.f, 0.f, 1.f};
            if (type == GameObjectType::Solid || type == GameObjectType::Slope) c = {0.f, .4f, 1.f, 1.f};
            if (type == GameObjectType::Hazard || type == GameObjectType::AnimatedHazard) c = {1.f, .1f, .1f, 1.f};
            add(o->getObjectRect(), c);
        }
        auto& trail = m_fields->trail;
        trail.push_back(m_player1->getObjectRect());
        bool dual = m_gameState.m_isDualMode && m_player2;
        if (dual) trail.push_back(m_player2->getObjectRect());
        while (trail.size() > (dual ? 80u : 40u)) trail.erase(trail.begin());
        for (auto const& r : trail) add(r, {1.f, 1.f, 0.f, .5f});
    }

#if GEODE_COMP_GD_VERSION >= 22090
    bool init(GJGameLevel* level, bool dontCreateObjects) {
#else
    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
#endif
        int id = level->m_levelID.value();
        // a loaded macro (same id) stays; another level starts clean
        if (g.levelID != id && !g.loaded) {
            clearSlot(0);
            clearSlot(1);
        }
        g.levelID = id;
        g.levelName = std::string(level->m_levelName);
        g.loaded = false;
        g.mode = Mode::Idle;
        g.death.clear();
        g.held = false;
        g.autoHeld = false;
        g.inTick = false;
        g.stepKey = 0;
        s_bluePads.clear();
        s_blueOrbs.clear();
        s_touching.clear();
        s_mozOrbs.clear();
        s_hasStartPos = false;
        s_orb = {};
        stopAnalysis("Analysis stopped");
        m_fields->layout = opt("layout"); // addObject runs inside init
#if GEODE_COMP_GD_VERSION >= 22090
        if (!PlayLayer::init(level, dontCreateObjects)) return false;
#else
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;
#endif

        if (m_fields->layout) {
            auto flat = CCLayerColor::create({40, 125, 255, 255});
            this->addChild(flat, -100);
            m_fields->flat = flat;
            auto outline = CCDrawNode::create();
            m_objectLayer->addChild(outline, 999);
            m_fields->outline = outline;
            if (m_groundLayer && m_groundLayer->getParent()) {
                auto floor = CCDrawNode::create();
                m_groundLayer->getParent()->addChild(floor, m_groundLayer->getZOrder());
                m_fields->floor = floor;
            }
        }
        auto draw = CCDrawNode::create();
        m_objectLayer->addChild(draw, 1000);
        m_fields->draw = draw;
        auto marks = CCNode::create();
        m_objectLayer->addChild(marks, 1001);
        m_fields->marks = marks;

        auto win = CCDirector::get()->getWinSize();
        auto sw = CCMenu::create();
        sw->setPosition({0.f, 0.f});
        for (int d : {-1, 1}) {
            auto arrow = ButtonSprite::create(d < 0 ? "<" : ">", "bigFont.fnt", "GJ_button_02.png", .8f);
            arrow->setScale(.6f);
            auto button = CCMenuItemExt::createSpriteExtra(arrow, [this, d](CCMenuItemSpriteExtra*) { this->switchStart(d); });
            button->setPosition({win.width / 2 + d * 70.f, 22.f});
            sw->addChild(button);
        }
        auto startText = CCLabelBMFont::create("", "bigFont.fnt");
        startText->setScale(.35f);
        startText->setPosition({win.width / 2, 22.f});
        sw->addChild(startText);
        sw->setVisible(false);
        m_uiLayer->addChild(sw, 100);
        m_fields->switcher = sw;
        m_fields->startLabel = startText;

        auto clicks = CCLabelBMFont::create("", "bigFont.fnt");
        clicks->setAnchorPoint({0.f, 0.f});
        clicks->setScale(.35f);
        clicks->setPosition({8.f, 8.f});
        m_uiLayer->addChild(clicks, 100);
        m_fields->clicks = clicks;

        auto hud = CCLabelBMFont::create("", "bigFont.fnt");
        hud->setAnchorPoint({0.f, 1.f});
        hud->setScale(.3f);
        hud->setOpacity(170);
        hud->setPosition({6.f, CCDirector::get()->getWinSize().height - 6.f});
        m_uiLayer->addChild(hud, 100);
        m_fields->hud = hud;
        auto state = CCLabelBMFont::create("STOP", "bigFont.fnt");
        state->setScale(.4f);
        state->setOpacity(200);
        state->setPosition({CCDirector::get()->getWinSize().width / 2, CCDirector::get()->getWinSize().height - 24.f});
        m_uiLayer->addChild(state, 100);
        m_fields->state = state;
        this->schedule(schedule_selector(MozPlayLayer::updateHud), .1f);

        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        auto spr = ButtonSprite::create("STEP", "bigFont.fnt", "GJ_button_02.png", .8f);
        spr->setScale(.42f);
        spr->setOpacity(180);
        auto item = CCMenuItemExt::createSpriteExtra(spr, [](CCMenuItemSpriteExtra*) { g.stepOnce = true; });
        item->setPosition({30.f, 44.f});
        menu->addChild(item);
        m_fields->stepItem = item;
        auto frameSpr = ButtonSprite::create("FRAME", "bigFont.fnt", "GJ_button_02.png", .8f);
        frameSpr->setScale(.42f);
        frameSpr->setOpacity(180);
        auto toggle = CCMenuItemExt::createSpriteExtra(frameSpr, [this](CCMenuItemSpriteExtra*) {
            Mod::get()->setSavedValue<bool>("frameadv", !opt("frameadv"));
            g.stepOnce = false;
            this->showFrameButtons();
        });
        toggle->setPosition({30.f, 72.f});
        menu->addChild(toggle);
        m_fields->frameSprite = frameSpr;
        m_uiLayer->addChild(menu, 100);
        m_fields->step = menu;
        this->showFrameButtons();
        return true;
    }

    // FRAME is yellow while frame advance is on, STEP only shows then
    void showFrameButtons() {
        bool on = opt("frameadv");
        if (m_fields->stepItem) m_fields->stepItem->setVisible(on);
        if (m_fields->frameSprite) m_fields->frameSprite->setColor(on ? YELLOW : ccColor3B{255, 255, 255});
    }

    void updateHud(float) {
        std::string text;
        if (!Mod::get()->getSavedValue<bool>("hud", true)) {}
        else if (g.mode == Mode::Record) {}
        else if (g.mode == Mode::Play) text = fmt::format("PLAY {}/{}", g.next, g.queue.size());
        if (g.mode != Mode::Record && opt("noclip-all") && Mod::get()->getSavedValue<bool>("hud", true))
            text += fmt::format("  NOCLIP hits: {}", g.deaths);
        if (an.on) text = fmt::format("ANALYZING {}/{}", an.i + 1, an.clicks.size());
        if (g.mode != Mode::Record && opt("deathinfo") && !g.death.empty()) text += "  " + g.death;
        if (m_fields->hud) m_fields->hud->setString(text.c_str());
        if (auto state = m_fields->state) {
            if (g.mode == Mode::Record) {
                size_t count = g.simple ? shownCount(0) + shownCount(1) : shownCount(g.recSlot);
                state->setString(fmt::format("REC {}  {} inputs", g.simple ? "" : g.recSlot ? "P2" : "P1", count).c_str());
                state->setColor({255, 80, 80});
            } else if (g.mode == Mode::Play) {
                state->setString("PLAY");
                state->setColor({90, 255, 120});
            } else {
                state->setString("STOP");
                state->setColor({255, 255, 255});
            }
        }
        this->showFrameButtons();
    }

    void storeCheckpoint(CheckpointObject* cp) {
        if (g.mode == Mode::Play) return;
        // createCheckpoint can be inlined by the game, so it is remembered here too.
        // always overwritten: a new checkpoint may reuse the address of a removed one
        if (cp) this->remember(cp);
        PlayLayer::storeCheckpoint(cp);
    }

    void remember(CheckpointObject* cp) {
        if (!m_player1 || !m_player2) return;
        auto side = [](PlayerObject* p) {
            return Fields::Side{p->m_yVelocity, p->m_platformerXVelocity, p->m_isOnGround, p->m_jumpBuffered};
        };
        m_fields->checkpoints[cp] = {curFrame(this), side(m_player1), side(m_player2), g.session,
            {g.slot[0].size(), g.slot[1].size()}, {g.path[0].size(), g.path[1].size()}};
    }

    CheckpointObject* createCheckpoint() {
        auto cp = PlayLayer::createCheckpoint();
        if (cp) this->remember(cp);
        return cp;
    }

    void syncMusic(float dt) {
        if ((m_fields->syncWait -= dt) > 0.f) return;
        m_fields->syncWait = .5f;
        if (g.mode == Mode::Idle || rd.on || an.on || opt("frameadv") || m_fields->ownMusic ||
            m_isPracticeMode || m_isTestMode || m_levelSettings->m_platformerMode ||
            !m_player1 || m_player1->m_isDead || m_gameState.m_levelTime < .5) return;
        auto audio = FMODAudioEngine::sharedEngine();
        if (!audio) return;
        double want = (m_levelSettings->m_songOffset + m_gameState.m_levelTime) * 1000.0;
        double have = audio->getMusicTimeMS(0);
        // small differences are left alone: jumping in the song is audible
        if (have > 0.0 && std::abs(have - want) > 150.0)
            audio->setMusicTimeMS(static_cast<unsigned int>(want), true, 0);
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        this->syncMusic(dt);
        if (toolsActive()) m_fields->noclipped = true;
        this->drawHitboxes();
        this->drawMarks();
        if (!s_mozOrbs.empty() && Mod::get()->getSavedValue<bool>("mozorb", true)) m_fields->noclipped = true;
        if (an.on) {
            m_fields->noclipped = true;
            if (!an.waiting && (an.died || curFrame(this) >= an.target || this->getCurrentPercent() >= 99.f)) {
                advanceAnalysis(!an.died);
                if (!an.on) {}
                else if (an.i >= an.clicks.size()) {
                    stopAnalysis("Analysis done");
                    queueInMainThread([] {
                        auto pl = PlayLayer::get();
                        if (!pl) return;
                        pl->resetLevelFromStart();
                        pl->pauseGame(false);
                        FramePopup::open(); // show the results right away
                    });
                }
                else {
                    an.waiting = true;
                    queueInMainThread([] {
                        if (auto pl = PlayLayer::get(); pl && an.on) pl->resetLevel();
                    });
                }
            }
        }
        // leaving the object allows a multi activate one to be hit again
        std::erase_if(s_touching, [](auto const& t) {
            return !t.first->getObjectRect().intersectsRect(t.second->getObjectRect());
        });

        g.slow = 1.f;
        if (opt("section")) {
            float at = this->getCurrentPercent();
            if (at >= saved("sec-from", 50) && at < saved("sec-to", 60))
                g.slow = saved("sec-speed", 50) / 100.f;
        }
        if (auto label = m_fields->clicks) {
            if (opt("overlay") && g.mode != Mode::Record) {
                int frame = curFrame(this);
                std::erase_if(g.presses, [frame](int f) { return f > frame || f <= frame - macroTps(); });
                label->setString(fmt::format("{}  CPS {}  F {}", g.pressed ? "[CLICK]" : "[     ]",
                    g.presses.size(), frame).c_str());
                label->setColor(g.pressed ? YELLOW : ccColor3B{255, 255, 255});
            } else {
                g.presses.clear();
                label->setString("");
            }
        }
        if (auto sw = m_fields->switcher) {
            bool show = opt("startpos") && !m_fields->starts.empty();
            sw->setVisible(show);
            if (show) m_fields->startLabel->setString(
                fmt::format("{}/{}", m_fields->start + 1, m_fields->starts.size()).c_str());
        }
        if (opt("autocp") && g.mode != Mode::Play && m_isPracticeMode && m_player1 && !m_player1->m_isDead) {
            int frame = curFrame(this);
            if (frame - m_fields->lastCheckpoint >= macroTps()) {
                m_fields->lastCheckpoint = frame;
                this->markCheckpoint();
            }
        }
    }

    // the unused player can't die either
    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (an.on && object != m_anticheatSpike) {
            an.died = true; // next attempt starts from postUpdate
            return;
        }
        if (object != m_anticheatSpike && (player == m_player1 || player == m_player2) &&
            pathLocked(this, player == m_player2 ? 1 : 0)) {
            m_fields->noclipped = true;
            return;
        }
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
        if (object != m_anticheatSpike)
            g.death = g.lastClick < 0 ? fmt::format("Died {:.2f}%", this->getCurrentPercent())
                : fmt::format("Died {:.2f}%, {}f after click", this->getCurrentPercent(), curFrame(this) - g.lastClick);
        if (rd.on) finishRender("Bot died, render stopped");
        bool test = m_isTestMode;
        if (m_fields->noclipped || toolsActive()) m_isTestMode = true;
        PlayLayer::destroyPlayer(player, object);
        m_isTestMode = test;
    }

    void resetLevel() {
        // checkpoints of a noclipped run stay marked until a restart from zero
        if (!m_checkpointArray || m_checkpointArray->count() == 0) m_fields->noclipped = false;
        g.resetting = true;
        std::fill(std::begin(g.source), std::end(g.source), -1);
        g.deaths = 0;
        g.held = false;
        g.autoHeld = false;
        g.autoFrame = -1;
        g.swiftFrame[0] = g.swiftFrame[1] = -100;
        g.lastClick = -1;
        g.pressed = false;
        g.presses.clear();
        g.slow = 1.f;
        s_touching.clear();
        s_orb = {};
        m_fields->trail.clear();
        PlayLayer::resetLevel();
        g.resetting = false;

        // practice fix: the frame clock continues exactly from the checkpoint,
        // otherwise everything recorded before it gets cut off
        int frame = 0;
        Fields::Saved const* mark = nullptr; // checkpoint of this recording
        bool unknown = false; // respawned at a checkpoint whose frame we don't have
        if (m_checkpointArray && m_checkpointArray->count() > 0) {
            auto cp = static_cast<CheckpointObject*>(m_checkpointArray->lastObject());
            auto it = m_fields->checkpoints.find(cp);
            if (it != m_fields->checkpoints.end()) {
                auto const& saved = it->second;
                if (saved.session == g.session) mark = &saved;
                m_gameState.m_currentProgress = saved.frame;
                auto restore = [](PlayerObject* p, Fields::Side const& v) {
                    p->m_yVelocity = v.yVel;
                    p->m_platformerXVelocity = v.xVel;
                    p->m_isOnGround = v.ground;
                    p->m_jumpBuffered = v.buffered;
                };
                restore(m_player1, saved.p1);
                restore(m_player2, saved.p2);
            }
            frame = curFrame(this);
            unknown = it == m_fields->checkpoints.end() && frame <= 0;
        } else {
            m_gameState.m_currentProgress = 0;
            m_fields->checkpoints.clear();
        }
        m_fields->lastCheckpoint = frame;
        g.tickFrame = frame;

        if (rd.pending && g.mode == Mode::Play) { rd.pending = false; rd.on = true; }
        if (g.mode == Mode::Idle) return;
        // never cut a recording when the respawn frame is unknown
        if (g.mode == Mode::Record && unknown) return;

        if (g.mode == Mode::Record && frame == 0 && g.simple) {
            if (std::max(reach(g.slot[0], g.path[0]), reach(g.slot[1], g.path[1])) >
                std::max(reach(g.best[0], g.bestPath[0]), reach(g.best[1], g.bestPath[1])))
                for (int sl = 0; sl < 2; sl++) {
                    g.best[sl] = g.slot[sl];
                    g.bestPath[sl] = g.path[sl];
                }
        } else if (g.mode == Mode::Record && frame == 0)
            for (int sl = 0; sl < 2; sl++) {
                bool mine = g.simple || sl == g.recSlot || (g.fillP1 && sl == 0) || (sl == 1 && !m_levelSettings->m_twoPlayerMode);
                if (mine && reach(g.slot[sl], g.path[sl]) > reach(g.best[sl], g.bestPath[sl])) {
                    g.best[sl] = g.slot[sl];
                    g.bestPath[sl] = g.path[sl];
                }
            }
        if (g.mode == Mode::Record)
            for (int sl = 0; sl < 2; sl++) {
                int own = m_levelSettings->m_twoPlayerMode ? sl : 0;
                if (g.simple || own == g.recSlot || (g.fillP1 && own == 0))
                {
                    if (mark) g.path[sl].resize(std::min(g.path[sl].size(), mark->points[sl]));
                    else std::erase_if(g.path[sl], [frame](Pt const& p) { return p.frame >= frame; });
                }
            }
        if (g.mode == Mode::Record)
            for (int sl = 0; sl < 2; sl++) {
                if (!g.simple && sl != g.recSlot && !(g.fillP1 && sl == 0)) continue;
                auto& s = g.slot[sl];
                // everything recorded before the checkpoint stays, exactly
                if (mark) s.erase(s.begin() + std::min(s.size(), mark->inputs[sl]), s.end());
                else std::erase_if(s, [frame](MozInput const& in) { return static_cast<int>(in.frame) >= frame; });
                // release anything still held at the checkpoint
                std::unordered_map<int, bool> held;
                for (auto const& in : s) held[in.button] = in.down;
                for (auto [button, down] : held)
                    if (down) s.emplace_back(frame, button, sl == 1, false);
                // record buttons the game still holds after the respawn
                auto p = sl ? m_player2 : m_player1;
                // a second icon outside 2-player levels has no input of its own
                if (p && (sl == 0 || (m_levelSettings->m_twoPlayerMode && m_gameState.m_isDualMode)))
                    for (int button = 1; button <= 3; button++)
                        if (p->m_holdingButtons[button])
                            s.emplace_back(frame, button, sl == 1, true);
            }
        if (g.mode == Mode::Record)
            geode::log::info("respawn: frame {} checkpoints {} known {} inputs {}/{} best {}/{}",
                frame, m_checkpointArray ? m_checkpointArray->count() : 0, mark != nullptr,
                g.slot[0].size(), g.slot[1].size(), g.best[0].size(), g.best[1].size());
        g.queue = merged(g.playSlot[0], g.playSlot[1]);
        g.next = 0;
        if (an.on) {
            an.died = an.waiting = false;
            shiftQueue();
        }
        std::map<std::pair<bool, int>, bool> down;
        while (g.next < g.queue.size() && static_cast<int>(g.queue[g.next].frame) + frameOffset() < frame) {
            auto const& in = g.queue[g.next++];
            down[{in.player2, in.button}] = in.down;
        }
        for (auto const& [key, pressed] : down) {
            if (!pressed) continue;
            g.injecting = true;
            this->handleButton(true, key.second, key.first == (m_levelSettings->m_twoPlayerMode && GameManager::sharedState()->getGameVariable("0010")));
            g.injecting = false;
        }
    }

    void levelComplete() {
        stopAnalysis("Level ended, analysis stopped");
        if (g.mode == Mode::Record) {
            geode::log::info("level complete: frame {} inputs {}/{} best {}/{}", curFrame(this),
                g.slot[0].size(), g.slot[1].size(), g.best[0].size(), g.best[1].size());
            // the longest attempt wins; nothing is thrown away before it is saved
            keepBest(g.simple || g.recSlot == 0, g.simple || g.recSlot == 1);
            toast(g.simple ? std::string("Macro recorded") : fmt::format("P{} recorded", g.recSlot + 1));
            if (Mod::get()->getSavedValue<bool>("autosave", true)) {
                if (g.simple) saveMacro(true, true, "FINAL");
                else if (!g.slot[1 - g.recSlot].empty()) saveMacro(true, true, "FINAL");
                else saveMacro(g.recSlot == 0, g.recSlot == 1, g.recSlot ? "P2_auto" : "P1_auto");
            }
        }
        if (rd.on) rd.tail = 3.f; // keep the end screen in the video
        g.mode = Mode::Idle;
        bool test = m_isTestMode;
        if (m_fields->noclipped || toolsActive()) m_isTestMode = true;
        PlayLayer::levelComplete();
        m_isTestMode = test;
    }

    void onQuit() {
        finishRender("Render saved");
        stopAnalysis("Analysis stopped");
        // an unfinished recording is kept too
        if (g.mode == Mode::Record && Mod::get()->getSavedValue<bool>("autosave", true)) {
            if (g.simple) saveMacro(true, true, "FINAL");
            else if (!g.slot[1 - g.recSlot].empty()) saveMacro(true, true, "FINAL");
            else saveMacro(g.recSlot == 0, g.recSlot == 1, g.recSlot ? "P2_auto" : "P1_auto");
        }
        g.mode = Mode::Idle;
        PlayLayer::onQuit();
    }
};

#ifdef GEODE_IS_WINDOWS
static bool stepStartPos(int step) {
    auto pl = PlayLayer::get();
    if (!pl || pl->m_isPaused || !opt("startpos")) return false;
    auto scene = CCDirector::get()->getRunningScene();
    if (scene && scene->getChildByType<MozPopup>(0)) return false;
    auto layer = static_cast<MozPlayLayer*>(pl);
    if (layer->m_fields->starts.empty()) return false;
    layer->switchStart(step);
    return true;
}
#endif

#ifdef GEODE_IS_WINDOWS
static bool mouseOnFrameButton() {
    auto pl = PlayLayer::get();
    if (!pl) return false;
    auto menu = static_cast<MozPlayLayer*>(pl)->m_fields->step;
    if (!menu || !menu->isVisible()) return false;
    auto mouse = menu->convertToNodeSpace(geode::cocos::getMousePos());
    for (auto item : CCArrayExt<CCNode*>(menu->getChildren()))
        if (item->isVisible() && item->boundingBox().containsPoint(mouse)) return true;
    return false;
}
#endif

// MOZ DASH ORB as a real item in the editor's orb tab
static bool s_mozPicked = false;

static void tintPreview(CCNode* node) {
    if (auto object = typeinfo_cast<GameObject*>(node)) {
        object->setColor({255, 190, 30});
        return;
    }
    for (auto child : CCArrayExt<CCNode*>(node->getChildren())) tintPreview(child);
}

class $modify(MozEditorUI, EditorUI) {
    bool init(LevelEditorLayer* layer) {
        if (!EditorUI::init(layer)) return false;
        for (auto bar : CCArrayExt<EditButtonBar*>(m_createButtonBars)) {
            bool orbs = false;
            for (auto node : CCArrayExt<CCNode*>(bar->m_buttonArray))
                if (auto btn = typeinfo_cast<CreateMenuItem*>(node))
                    if (btn->m_objectID == 1704) orbs = true;
            if (!orbs) continue;
            auto item = this->getCreateBtn(1704, 4);
            item->setID("moz-orb-item"_spr);
            tintPreview(item);
            auto tag = CCLabelBMFont::create("MOZ", "bigFont.fnt");
            tag->setScale(.3f);
            tag->setColor({255, 240, 0});
            tag->setPosition({item->getContentSize().width / 2, 7.f});
            item->addChild(tag, 10);
            bar->m_buttonArray->insertObject(item, 0);
            m_createButtonArray->addObject(item); // so it highlights when picked
            auto manager = GameManager::get();
            bar->loadFromItems(bar->m_buttonArray, manager->getIntGameVariable("0049"),
                manager->getIntGameVariable("0050"), true);
            break;
        }
        s_mozPicked = false;
        return true;
    }

    void onCreateButton(CCObject* sender) {
        auto node = typeinfo_cast<CCNode*>(sender);
        bool moz = node && node->getID() == "moz-orb-item"_spr;
        // switching between the normal and the MOZ orb must not deselect
        if (moz != s_mozPicked && m_selectedObjectIndex == 1704) m_selectedObjectIndex = 0;
        s_mozPicked = moz;
        EditorUI::onCreateButton(sender);
    }

    GameObject* createObject(int objectID, CCPoint position) {
        auto object = EditorUI::createObject(objectID, position);
        if (object && s_mozPicked && objectID == 1704) {
            object->addToGroup(MOZ_GROUP);
            object->setObjectColor({255, 190, 30});
        }
        return object;
    }
};
