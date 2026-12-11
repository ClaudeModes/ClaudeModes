// Input Buffer for Geometry Dash (Geode v6 / GD 2.2091)
//
// How it works: when you tap (press + release) in a gamemode that can't act
// yet, e.g. a cube still in the air, the release is held back for up to N
// ticks or frames. GD keeps treating the button as held, so if you land or
// touch an orb inside that window, the jump happens. The held-back release is
// sent the moment the player actually does something, so robot jumps and
// dash orbs stay short like a real tap.

#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>

using namespace geode::prelude;

// =====================================================================
//  Settings
// =====================================================================

namespace cfg {
    static bool enabled()   { return Mod::get()->getSettingValue<bool>("enabled"); }
    static bool useFrames() { return Mod::get()->getSettingValue<std::string>("unit") == "Frames"; }
    static int  ticks()     { return static_cast<int>(Mod::get()->getSettingValue<int64_t>("buffer-ticks")); }
    static int  frames()    { return static_cast<int>(Mod::get()->getSettingValue<int64_t>("buffer-frames")); }
    static int  window()    { return useFrames() ? frames() : ticks(); }
    static int  maxWindow() { return useFrames() ? 20 : 120; }
    static bool showHud()   { return Mod::get()->getSettingValue<bool>("show-hud"); }
    static bool flag(char const* key) { return Mod::get()->getSettingValue<bool>(key); }
}

// =====================================================================
//  Buffer state
// =====================================================================

namespace {
    enum class Mode { Cube, Ship, Ball, UFO, Wave, Robot, Spider, Swing };

    struct Snapshot {
        bool valid = false;
        bool onGround = false;
        bool upsideDown = false;
        bool dashing = false;
        double yVel = 0.0;
        Mode mode = Mode::Cube;
    };

    struct Slot {
        bool held = false;      // finger/key is physically down
        bool deferred = false;  // we swallowed the release and are waiting
        bool acted = false;     // player jumped/flipped/hit an orb since the press
        int pressTick = 0;
        int pressFrame = 0;
        Snapshot last;
    };

    enum class Event { None, Saved, Expired };

    Slot  g_slots[2];           // 0 = player 1 input, 1 = player 2 input
    int   g_tick = 0;           // physics ticks (240/s)
    int   g_frame = 0;          // rendered frames
    bool  g_injecting = false;  // true while we send our own button events
    void* g_owner = nullptr;    // which game layer the state belongs to
    Event g_event = Event::None;
    int   g_eventSeq = 0;

    Mode modeOf(PlayerObject* p) {
        if (p->m_isShip)   return Mode::Ship;
        if (p->m_isBird)   return Mode::UFO;
        if (p->m_isBall)   return Mode::Ball;
        if (p->m_isDart)   return Mode::Wave;
        if (p->m_isRobot)  return Mode::Robot;
        if (p->m_isSpider) return Mode::Spider;
        if (p->m_isSwing)  return Mode::Swing;
        return Mode::Cube;
    }

    // Ship and wave: holding longer changes how you fly, so never touch them.
    // UFO and swing: every press acts instantly, so there's nothing to buffer.
    bool modeBuffered(Mode m) {
        switch (m) {
            case Mode::Cube:   return cfg::flag("mode-cube");
            case Mode::Robot:  return cfg::flag("mode-robot");
            case Mode::Ball:   return cfg::flag("mode-ball");
            case Mode::Spider: return cfg::flag("mode-spider");
            default:           return false;
        }
    }

    Snapshot snapshot(PlayerObject* p) {
        Snapshot s;
        s.valid = true;
        s.onGround = p->m_isOnGround;
        s.upsideDown = p->m_isUpsideDown;
        s.dashing = p->m_isDashing;
        s.yVel = p->m_yVelocity;
        s.mode = modeOf(p);
        return s;
    }

    // Did the player do something between two ticks?
    bool didAct(Snapshot const& a, Snapshot const& b) {
        if (!a.valid) return false;
        if (a.upsideDown != b.upsideDown) return true;  // ball/spider flip, gravity orb
        if (!a.dashing && b.dashing) return true;       // dash orb
        if (a.mode != b.mode) return true;              // went through a portal
        double dv = b.yVel - a.yVel;
        // A big velocity kick that leaves you moving fast = jump or orb.
        // Landing doesn't count because your speed drops to about zero.
        return std::abs(dv) > 3.0 && std::abs(b.yVel) > 3.0;
    }

    int elapsed(Slot const& s) {
        return cfg::useFrames() ? g_frame - s.pressFrame : g_tick - s.pressTick;
    }

    bool inWindow(Slot const& s) {
        int w = cfg::window();
        int e = elapsed(s);
        return w > 0 && e >= 0 && e <= w;
    }

    void resetAll() {
        for (auto& s : g_slots) s = Slot{};
    }

    void pushEvent(Event e) {
        g_event = e;
        ++g_eventSeq;
    }

    void sendButton(GJBaseGameLayer* layer, bool down, int slot) {
        g_injecting = true;
        layer->handleButton(down, 1, slot == 0);
        g_injecting = false;
    }

    void flushDeferred(GJBaseGameLayer* layer) {
        for (int i = 0; i < 2; ++i) {
            if (g_slots[i].deferred) {
                g_slots[i].deferred = false;
                sendButton(layer, false, i);
            }
        }
    }
}

// =====================================================================
//  In-level HUD
// =====================================================================

class BufferHud : public CCNode {
public:
    static BufferHud* create() {
        auto ret = new BufferHud();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    void refresh(float dt) {
        bool on = cfg::enabled() && cfg::showHud();
        this->setVisible(on);
        if (!on) return;

        int win = cfg::window();
        bool frames = cfg::useFrames();
        m_value->setString(fmt::format("{}{}", win, frames ? "f" : "t").c_str());
        m_sub->setString(frames
            ? fmt::format("~{}ms", win * 1000 / 60).c_str()
            : fmt::format("{}ms", win * 1000 / 240).c_str());

        if (m_seenSeq != g_eventSeq) {
            m_seenSeq = g_eventSeq;
            m_flash = 0.45f;
            m_flashEvent = g_event;
        }

        Slot const* active = nullptr;
        for (auto const& s : g_slots) {
            if (s.deferred) { active = &s; break; }
        }

        char const* status = "READY";
        ccColor3B color = {150, 150, 150};
        float fill = 0.f;

        if (m_flash > 0.f) {
            m_flash -= dt;
            bool saved = m_flashEvent == Event::Saved;
            status = saved ? "SAVED" : "EXPIRED";
            color = saved ? ccColor3B{90, 255, 130} : ccColor3B{255, 95, 95};
            fill = saved ? 1.f : 0.f;
        }
        else if (active) {
            status = "BUFFERING";
            color = {255, 210, 70};
            fill = win > 0 ? 1.f - std::clamp(float(elapsed(*active)) / float(win), 0.f, 1.f) : 0.f;
        }

        m_status->setString(status);
        m_status->setColor(color);
        m_fill->setColor(color);
        m_fill->setContentSize({kBarW * fill, kBarH});
    }

protected:
    static constexpr float kW = 96.f, kH = 38.f, kBarW = 84.f, kBarH = 3.f;

    CCLabelBMFont* m_value = nullptr;
    CCLabelBMFont* m_sub = nullptr;
    CCLabelBMFont* m_status = nullptr;
    CCLayerColor* m_fill = nullptr;
    float m_flash = 0.f;
    Event m_flashEvent = Event::None;
    int m_seenSeq = 0;

    bool init() override {
        if (!CCNode::init()) return false;
        this->setContentSize({kW, kH});
        this->setAnchorPoint({0.f, 1.f});

        auto bg = CCScale9Sprite::create("square02b_001.png", {0, 0, 80, 80});
        bg->setContentSize({kW * 2.f, kH * 2.f});
        bg->setScale(.5f);
        bg->setColor({0, 0, 0});
        bg->setOpacity(130);
        bg->setPosition({kW / 2.f, kH / 2.f});
        this->addChild(bg);

        auto title = CCLabelBMFont::create("BUFFER", "goldFont.fnt");
        title->setScale(.35f);
        title->setAnchorPoint({0.f, .5f});
        title->setPosition({6.f, kH - 8.f});
        this->addChild(title);

        m_value = CCLabelBMFont::create("24t", "bigFont.fnt");
        m_value->setScale(.33f);
        m_value->setAnchorPoint({1.f, .5f});
        m_value->setPosition({kW - 6.f, kH - 8.f});
        this->addChild(m_value);

        m_status = CCLabelBMFont::create("READY", "bigFont.fnt");
        m_status->setScale(.28f);
        m_status->setAnchorPoint({0.f, .5f});
        m_status->setPosition({6.f, 16.f});
        this->addChild(m_status);

        m_sub = CCLabelBMFont::create("100ms", "chatFont.fnt");
        m_sub->setScale(.45f);
        m_sub->setAnchorPoint({1.f, .5f});
        m_sub->setPosition({kW - 6.f, 16.f});
        m_sub->setOpacity(170);
        this->addChild(m_sub);

        auto track = CCLayerColor::create({255, 255, 255, 40}, kBarW, kBarH);
        track->setPosition({6.f, 5.f});
        this->addChild(track);

        m_fill = CCLayerColor::create({255, 255, 255, 255}, 0.f, kBarH);
        m_fill->setPosition({6.f, 5.f});
        this->addChild(m_fill);

        return true;
    }
};

// =====================================================================
//  Settings popup (opened from the pause menu)
// =====================================================================

class BufferPopup : public Popup {
public:
    static BufferPopup* create() {
        auto ret = new BufferPopup();
        if (ret->initPopup()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

protected:
    static constexpr float kW = 340.f, kH = 270.f, kMeterW = 220.f, kMeterH = 6.f;
    static constexpr std::array<char const*, 6> kKeys = {
        "enabled", "show-hud", "mode-cube", "mode-robot", "mode-ball", "mode-spider"
    };

    CCLabelBMFont* m_valueLabel = nullptr;
    CCLabelBMFont* m_infoLabel = nullptr;
    CCLayerColor* m_meterFill = nullptr;
    ButtonSprite* m_ticksSpr = nullptr;
    ButtonSprite* m_framesSpr = nullptr;
    ButtonSprite* m_bigDownSpr = nullptr;
    ButtonSprite* m_bigUpSpr = nullptr;

    // Not named init() on purpose: overriding CCLayer::init() here could recurse.
    bool initPopup() {
        if (!Popup::init(kW, kH)) return false;
        this->setTitle("Input Buffer");

        // --- top row: enabled + HUD ---
        this->addToggle(0, "Enabled", {-130.f, 80.f});
        this->addToggle(1, "Show HUD", {30.f, 80.f});

        // --- unit switch ---
        m_ticksSpr = ButtonSprite::create("Ticks", "bigFont.fnt", "GJ_button_01.png", .8f);
        m_ticksSpr->setScale(.7f);
        auto ticksBtn = CCMenuItemSpriteExtra::create(m_ticksSpr, this, menu_selector(BufferPopup::onUnit));
        ticksBtn->setTag(0);
        m_buttonMenu->addChildAtPosition(ticksBtn, Anchor::Center, {-50.f, 42.f});

        m_framesSpr = ButtonSprite::create("Frames", "bigFont.fnt", "GJ_button_01.png", .8f);
        m_framesSpr->setScale(.7f);
        auto framesBtn = CCMenuItemSpriteExtra::create(m_framesSpr, this, menu_selector(BufferPopup::onUnit));
        framesBtn->setTag(1);
        m_buttonMenu->addChildAtPosition(framesBtn, Anchor::Center, {55.f, 42.f});

        // --- value row: -10 -1 [value] +1 +10 ---
        m_bigDownSpr = this->addStep(-2, "-10", -135.f);
        this->addStep(-1, "-1", -88.f);
        this->addStep(1, "+1", 88.f);
        m_bigUpSpr = this->addStep(2, "+10", 135.f);

        m_valueLabel = CCLabelBMFont::create("24 ticks", "bigFont.fnt");
        m_valueLabel->setScale(.6f);
        m_mainLayer->addChildAtPosition(m_valueLabel, Anchor::Center, {0.f, 2.f});

        // --- meter showing how much of the max you're using ---
        auto track = CCLayerColor::create({0, 0, 0, 90}, kMeterW, kMeterH);
        m_mainLayer->addChildAtPosition(track, Anchor::Center, {-kMeterW / 2.f, -28.f});
        m_meterFill = CCLayerColor::create({90, 255, 130, 255}, 0.f, kMeterH);
        m_mainLayer->addChildAtPosition(m_meterFill, Anchor::Center, {-kMeterW / 2.f, -28.f});

        m_infoLabel = CCLabelBMFont::create("100 ms", "chatFont.fnt");
        m_infoLabel->setScale(.6f);
        m_mainLayer->addChildAtPosition(m_infoLabel, Anchor::Center, {0.f, -42.f});

        // --- gamemodes ---
        auto modesTitle = CCLabelBMFont::create("Buffer in", "goldFont.fnt");
        modesTitle->setScale(.5f);
        m_mainLayer->addChildAtPosition(modesTitle, Anchor::Center, {0.f, -66.f});

        this->addModeToggle(2, "Cube",   -120.f);
        this->addModeToggle(3, "Robot",   -40.f);
        this->addModeToggle(4, "Ball",     40.f);
        this->addModeToggle(5, "Spider",  120.f);

        this->refresh();
        return true;
    }

    void addToggle(int tag, char const* text, CCPoint pos) {
        auto t = CCMenuItemToggler::createWithStandardSprites(this, menu_selector(BufferPopup::onToggle), .7f);
        t->setTag(tag);
        t->toggle(cfg::flag(kKeys[tag]));
        m_buttonMenu->addChildAtPosition(t, Anchor::Center, pos);

        auto label = CCLabelBMFont::create(text, "bigFont.fnt");
        label->setScale(.45f);
        label->setAnchorPoint({0.f, .5f});
        m_mainLayer->addChildAtPosition(label, Anchor::Center, {pos.x + 18.f, pos.y});
    }

    void addModeToggle(int tag, char const* text, float x) {
        auto t = CCMenuItemToggler::createWithStandardSprites(this, menu_selector(BufferPopup::onToggle), .65f);
        t->setTag(tag);
        t->toggle(cfg::flag(kKeys[tag]));
        m_buttonMenu->addChildAtPosition(t, Anchor::Center, {x, -90.f});

        auto label = CCLabelBMFont::create(text, "bigFont.fnt");
        label->setScale(.35f);
        m_mainLayer->addChildAtPosition(label, Anchor::Center, {x, -112.f});
    }

    ButtonSprite* addStep(int tag, char const* text, float x) {
        auto spr = ButtonSprite::create(text, "bigFont.fnt", "GJ_button_04.png", .8f);
        spr->setScale(.6f);
        auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(BufferPopup::onStep));
        btn->setTag(tag);
        m_buttonMenu->addChildAtPosition(btn, Anchor::Center, {x, 2.f});
        return spr;
    }

    void styleUnit(ButtonSprite* spr, bool selected) {
        spr->setCascadeColorEnabled(true);
        spr->setColor(selected ? ccColor3B{255, 255, 255} : ccColor3B{105, 105, 105});
    }

    void refresh() {
        bool frames = cfg::useFrames();
        int v = cfg::window();
        int max = cfg::maxWindow();

        m_valueLabel->setString(fmt::format("{} {}", v, frames ? "frames" : "ticks").c_str());
        m_infoLabel->setString(frames
            ? fmt::format("about {} ms at 60 FPS   (max 20)", v * 1000 / 60).c_str()
            : fmt::format("{:.1f} ms at 240 TPS   (max 120)", v * 1000.0 / 240.0).c_str());
        m_meterFill->setContentSize({kMeterW * float(v) / float(max), kMeterH});

        styleUnit(m_ticksSpr, !frames);
        styleUnit(m_framesSpr, frames);
        m_bigDownSpr->setString(frames ? "-5" : "-10");
        m_bigUpSpr->setString(frames ? "+5" : "+10");
    }

    void onToggle(CCObject* sender) {
        auto t = static_cast<CCMenuItemToggler*>(sender);
        // The callback runs before the toggler flips, so the new value is the opposite.
        Mod::get()->setSettingValue<bool>(kKeys[t->getTag()], !t->isToggled());
    }

    void onUnit(CCObject* sender) {
        Mod::get()->setSettingValue<std::string>("unit", sender->getTag() == 1 ? "Frames" : "Ticks");
        this->refresh();
    }

    void onStep(CCObject* sender) {
        int tag = sender->getTag();  // -2, -1, 1, 2
        bool frames = cfg::useFrames();
        int big = frames ? 5 : 10;
        int step = (std::abs(tag) == 2 ? big : 1) * (tag < 0 ? -1 : 1);
        int v = std::clamp(cfg::window() + step, 0, cfg::maxWindow());
        Mod::get()->setSettingValue<int64_t>(frames ? "buffer-frames" : "buffer-ticks", static_cast<int64_t>(v));
        this->refresh();
    }
};

// =====================================================================
//  Hooks
// =====================================================================

class $modify(BufferGameLayer, GJBaseGameLayer) {
    struct Fields {
        BufferHud* hud = nullptr;
    };

    void handleButton(bool down, int button, bool isPlayer1) {
        // Only the jump button (1) is buffered; left/right in platformer pass through.
        if (g_injecting || button != 1 || !cfg::enabled()) {
            GJBaseGameLayer::handleButton(down, button, isPlayer1);
            return;
        }

        int i = isPlayer1 ? 0 : 1;
        auto& slot = g_slots[i];
        PlayerObject* p = isPlayer1 ? m_player1 : m_player2;

        if (down) {
            // New press while an old one is still buffered: finish the old tap first.
            if (slot.deferred) {
                slot.deferred = false;
                sendButton(this, false, i);
            }
            slot.held = true;
            slot.acted = false;
            slot.pressTick = g_tick;
            slot.pressFrame = g_frame;
            GJBaseGameLayer::handleButton(down, button, isPlayer1);
            return;
        }

        slot.held = false;

        // The tap didn't do anything yet: keep it "held" a little longer.
        if (!slot.acted && p && modeBuffered(modeOf(p)) && inWindow(slot)) {
            slot.deferred = true;
            return;
        }

        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        if (g_owner != this) {
            resetAll();
            g_owner = this;
        }
        if (!isHalfTick) ++g_tick;

        if (cfg::enabled()) this->tickBuffer();
        else flushDeferred(this);

        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }

    void tickBuffer() {
        for (int i = 0; i < 2; ++i) {
            PlayerObject* p = i == 0 ? m_player1 : m_player2;
            if (!p) continue;

            auto& slot = g_slots[i];
            auto now = snapshot(p);

            if ((slot.held || slot.deferred) && didAct(slot.last, now)) {
                slot.acted = true;
            }

            // Ball and spider need a fresh click on the ground, so re-tap on landing.
            bool justLanded = slot.last.valid && now.onGround && !slot.last.onGround;
            if (slot.deferred && !slot.acted && justLanded &&
                (now.mode == Mode::Ball || now.mode == Mode::Spider)) {
                sendButton(this, false, i);
                sendButton(this, true, i);
            }

            slot.last = now;

            if (slot.deferred && (slot.acted || !inWindow(slot))) {
                slot.deferred = false;
                pushEvent(slot.acted ? Event::Saved : Event::Expired);
                sendButton(this, false, i);
            }
        }
    }

    void update(float dt) {
        ++g_frame;
        GJBaseGameLayer::update(dt);
        this->updateHud(dt);
    }

    void updateHud(float dt) {
        if (!typeinfo_cast<PlayLayer*>(this)) return;
        auto& hud = m_fields->hud;
        if (!hud) {
            hud = BufferHud::create();
            auto win = CCDirector::get()->getWinSize();
            hud->setPosition({8.f, win.height - 8.f});
            hud->setID("buffer-hud"_spr);
            this->addChild(hud, 1001);
        }
        hud->refresh(dt);
    }
};

class $modify(BufferPlayLayer, PlayLayer) {
    void resetLevel() {
        // Let go of anything we're holding so you don't auto-jump on respawn.
        flushDeferred(this);
        resetAll();
        PlayLayer::resetLevel();
    }
};

class $modify(BufferPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();

        auto spr = ButtonSprite::create("Buffer", "bigFont.fnt", "GJ_button_04.png", .8f);
        spr->setScale(.6f);
        auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(BufferPauseLayer::onBufferSettings));

        auto menu = CCMenu::create();
        menu->setID("input-buffer-menu"_spr);
        menu->addChild(btn);
        menu->setPosition({45.f, 28.f});  // bottom-left corner
        this->addChild(menu, 10);
    }

    void onBufferSettings(CCObject*) {
        BufferPopup::create()->show();
    }
};
