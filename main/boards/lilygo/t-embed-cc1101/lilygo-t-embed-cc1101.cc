#include "wifi_board.h"
#include "audio/codecs/no_audio_codec.h"
#include "display/lcd_display.h"
#include "application.h"
#include "button.h"
#include "knob.h"
#include "settings.h"
#include "config.h"

#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <atomic>
#include <cmath>
#include <functional>
#include <string>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <lvgl.h>

#define TAG "LilygoTEmbedCc1101Board"

extern "C" const lv_image_dsc_t boot32;  // 32Boot background (boot32.c, 320x170 RGB565)

// Ventoy-like pixel font (unscii-16). Needs CONFIG_LV_FONT_UNSCII_16=y (set in config.json).
#if LV_FONT_UNSCII_16
#define BOOT_FONT (&lv_font_unscii_16)
#else
#define BOOT_FONT LV_FONT_DEFAULT
#endif

#define ARRAY_LEN(a) (static_cast<int>(sizeof(a) / sizeof((a)[0])))

// ---------------------------------------------------------------------------------------------
// Menu / eyes configuration tables
// ---------------------------------------------------------------------------------------------

enum MenuItem {
    kItemEyes = 0,
    kItemAnim,
    kItemPosition,
    kItemBrightness,
    kItemScreen,
    kItemSleep,
    kItemReboot,
    kItemPowerOff,
    kItemCount
};

static const char* const kItemNames[kItemCount] = {
    "Eyes", "Animation", "Eye position", "Brightness", "Screen", "Deep sleep", "Reboot", "Power off",
};

struct EyeStyleDef {
    const char* name;
    int w;
    int h;
    int radius;   // percent of half the shorter side (100 = full circle)
    int spacing;  // distance from the screen centre to the centre of each eye
};

static const EyeStyleDef kEyeStyles[] = {
    {"Round",       62, 62, 100, 52},
    {"Soft square", 60, 60, 53,  52},
    {"Tall oval",   46, 78, 100, 56},
    {"Wide oval",   80, 52, 100, 62},
    {"Small dots",  36, 36, 100, 46},
};

enum EyeAnim { kAnimOff = 0, kAnimBreathe, kAnimLook, kAnimAlive };
static const char* const kAnimNames[] = {"Off", "Breathe", "Look around", "Alive"};

enum BootItem { kBootStart = 0, kBootWifi, kBootSettings, kBootReboot, kBootSleep, kBootCount };
static const char* const kBootNames[kBootCount] = {"Start Xiaozhi AI", "Wi-Fi setup", "Settings", "Reboot", "Deep sleep"};

static const char* const kPosNames[] = {"Up", "Center", "Down"};
static const int kPosOffsets[] = {-18, 0, 16};

static const char* const kBrightNames[] = {"20%", "40%", "60%", "80%", "100%"};
static const int kBrightValues[] = {20, 40, 60, 80, 100};

static const char* const kScreenNames[] = {"Normal", "Flipped"};

// Shape modifiers for the emotions (percent of the base eye size).
struct EmoMod {
    int w_pct;
    int h_pct;
    int dy;
    int radius;  // percent (see above), -1 = keep the radius of the selected eye style
};

static EmoMod EmotionToMod(const std::string& e) {
    if (e == "happy" || e == "laughing" || e == "funny" || e == "loving" || e == "kissy" ||
        e == "delicious" || e == "cool" || e == "winking") {
        return {100, 55, 0, -1};   // squinting, "smiling" eyes
    } else if (e == "sad" || e == "crying") {
        return {90, 71, 12, -1};   // lower, droopy
    } else if (e == "angry") {
        return {100, 61, 0, 35};   // flat, hard-edged
    } else if (e == "surprised" || e == "shocked") {
        return {123, 123, 0, -1};  // big
    } else if (e == "thinking" || e == "confused" || e == "embarrassed") {
        return {87, 87, -10, -1};
    } else if (e == "sleepy") {
        return {100, 19, 0, -1};
    }
    return {100, 100, 0, -1};      // neutral, relaxed, confident, silly, ...
}

static bool TimeReached(uint32_t now, uint32_t deadline) {
    return static_cast<int32_t>(now - deadline) >= 0;
}

// ---------------------------------------------------------------------------------------------
// Display: two eyes (black on light theme, white on dark theme) + settings menu
// ---------------------------------------------------------------------------------------------
class EyesDisplay : public SpiLcdDisplay {
private:
    static constexpr int kVisibleRows = 5;
    static constexpr int kRowHeight = 26;
    static constexpr int kBlinkHeight = 6;
    static constexpr uint32_t kTickMs = 33;
    static constexpr uint32_t kMenuIdleMs = 30000;
    static constexpr uint32_t kArmMs = 3000;

    static constexpr uint32_t kBootMs = 6000;

    // --- eyes ---
    lv_obj_t* eyes_layer_ = nullptr;
    lv_obj_t* left_eye_ = nullptr;
    lv_obj_t* right_eye_ = nullptr;
    lv_obj_t* left_glint_ = nullptr;
    lv_obj_t* right_glint_ = nullptr;
    lv_timer_t* tick_timer_ = nullptr;

    EmoMod emo_ = {100, 100, 0, -1};
    float cur_w_ = 100, cur_h_ = 100, cur_dy_ = 0, cur_r_ = 100;  // smoothed emotion shape
    bool eyes_black_ = false;       // true on a light theme
    uint32_t next_theme_check_ = 0;

    // Motion is time based (dt in seconds), so uneven frame pacing does not cause judder.
    uint32_t last_tick_ = 0;
    float gx_ = 0, gy_ = 0, gvx_ = 0, gvy_ = 0;   // gaze spring (px)
    float gtx_ = 0, gty_ = 0;                       // gaze target
    float micro_x_ = 0, micro_y_ = 0;               // tiny eye jitter
    float pop_ = 0.04f, pop_v_ = 0;                 // scale spring: "wake up" and emotion pop
    float phase_ = 0;                               // seconds, wraps at 120
    uint32_t next_look_ = 0;
    uint32_t next_micro_ = 0;

    struct EyeGeom {
        int x = -9999, y = -9999, w = -1, h = -1, r = -1, gx = -9999, gy = -9999, gd = -1, gshow = -1;
    };
    EyeGeom applied_[2];
    int applied_black_ = -1;

    // --- 32Boot screen ---
    lv_obj_t* boot_root_ = nullptr;
    lv_obj_t* boot_row_[kBootCount] = {};
    lv_obj_t* boot_lbl_[kBootCount] = {};
    lv_obj_t* boot_count_ = nullptr;
    std::atomic<bool> boot_open_{false};
    int boot_sel_ = 0;
    bool boot_auto_ = true;
    uint32_t boot_deadline_ = 0;
    int boot_secs_ = -1;

    // --- settings (saved in NVS namespace "eyes") ---
    int style_ = 0;
    int anim_ = kAnimAlive;
    int pos_ = 1;
    int bright_idx_ = 3;
    int flip_ = 0;

    // --- menu ---
    lv_obj_t* menu_panel_ = nullptr;
    lv_obj_t* row_[kVisibleRows] = {};
    lv_obj_t* row_name_[kVisibleRows] = {};
    lv_obj_t* row_value_[kVisibleRows] = {};
    std::atomic<bool> menu_open_{false};
    int menu_sel_ = 0;
    bool editing_ = false;
    int armed_item_ = -1;
    uint32_t armed_until_ = 0;
    uint32_t menu_deadline_ = 0;

    std::function<void(int)> on_action_;
    std::function<void(int)> on_brightness_;
    std::function<void(bool)> on_flip_;

    // ----------------------------------------------------------------------------------------
    void LoadSettings() {
        Settings s("eyes", false);
        style_ = s.GetInt("style", 0);
        anim_ = s.GetInt("anim", kAnimAlive);
        pos_ = s.GetInt("pos", 1);
        bright_idx_ = s.GetInt("bright", 3);
        flip_ = s.GetInt("flip", 0);
        if (style_ < 0 || style_ >= ARRAY_LEN(kEyeStyles)) style_ = 0;
        if (anim_ < 0 || anim_ >= ARRAY_LEN(kAnimNames)) anim_ = kAnimAlive;
        if (pos_ < 0 || pos_ >= ARRAY_LEN(kPosNames)) pos_ = 1;
        if (bright_idx_ < 0 || bright_idx_ >= ARRAY_LEN(kBrightNames)) bright_idx_ = 3;
        flip_ = flip_ ? 1 : 0;
    }

    void SaveSettings() {
        Settings s("eyes", true);
        s.SetInt("style", style_);
        s.SetInt("anim", anim_);
        s.SetInt("pos", pos_);
        s.SetInt("bright", bright_idx_);
        s.SetInt("flip", flip_);
    }

    // ----------------------------------------------------------------------------------------
    // Eyes
    // ----------------------------------------------------------------------------------------
    void UpdateThemeColor() {
        // The eyes follow the theme: look at the screen background set by the current theme.
        lv_color_t bg = lv_obj_get_style_bg_color(lv_screen_active(), LV_PART_MAIN);
        int lum = (bg.red * 299 + bg.green * 587 + bg.blue * 114) / 1000;
        eyes_black_ = lum >= 128;  // light background -> black eyes, dark background -> white eyes
    }

    static float Clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

    // Exponential smoothing = ease-out, independent of the frame rate.
    static float Smooth(float cur, float target, float dt, float tau) {
        return cur + (target - cur) * (1.0f - expf(-dt / tau));
    }

    // Damped spring (zeta < 1 = a little overshoot), sub-stepped so any dt is stable.
    static void Spring(float& x, float& v, float target, float k, float zeta, float dt) {
        const float c = 2.0f * zeta * sqrtf(k);
        const int n = static_cast<int>(dt / 0.008f) + 1;
        const float h = dt / n;
        for (int i = 0; i < n; i++) {
            v += (k * (target - x) - c * v) * h;
            x += v * h;
        }
    }

    void ApplyEye(int i, lv_obj_t* eye, lv_obj_t* glint, const EyeGeom& g) {
        EyeGeom& a = applied_[i];
        if (g.w != a.w || g.h != a.h) lv_obj_set_size(eye, g.w, g.h);
        if (g.x != a.x || g.y != a.y) lv_obj_set_pos(eye, g.x, g.y);
        if (g.r != a.r) lv_obj_set_style_radius(eye, g.r, 0);
        if (g.gshow != a.gshow) {
            if (g.gshow) lv_obj_remove_flag(glint, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(glint, LV_OBJ_FLAG_HIDDEN);
        }
        if (g.gshow) {
            if (g.gd != a.gd) lv_obj_set_size(glint, g.gd, g.gd);
            if (g.gx != a.gx || g.gy != a.gy || g.gd != a.gd) lv_obj_set_pos(glint, g.gx, g.gy);
        }
        a = g;
    }

    // Geometry from the current animation state. Only properties that really changed are touched,
    // so LVGL invalidates (and redraws) as little as possible.
    void Layout() {
        if (left_eye_ == nullptr) return;
        const EyeStyleDef& st = kEyeStyles[style_];
        const int W = LV_HOR_RES, H = LV_VER_RES;
        const bool breathe = (anim_ == kAnimBreathe || anim_ == kAnimAlive);

        // squash & stretch along the direction of the gaze movement
        const float vx = fabsf(gvx_), vy = fabsf(gvy_);
        const float sx = 1.0f + Clampf(vx * 0.0008f, 0, 0.15f) - Clampf(vy * 0.0006f, 0, 0.08f);
        const float sy = 1.0f + Clampf(vy * 0.0008f, 0, 0.15f) - Clampf(vx * 0.0006f, 0, 0.08f);
        const float br = breathe ? sinf(phase_ * 1.5708f) : 0.0f;   // 4 s period
        const float bob = breathe ? sinf(phase_ * 1.0472f) : 0.0f;  // 6 s period
        const float s = pop_ < 0.04f ? 0.04f : pop_;

        const float bw = st.w * cur_w_ * 0.01f * s * sx * (1.0f - 0.015f * br);
        const float bh = st.h * cur_h_ * 0.01f * s * sy * (1.0f + 0.035f * br);
        const float verg = Clampf(gx_ / 30.0f, -1.0f, 1.0f) * 0.06f;  // far eye a bit smaller = depth
        const float cy = H * 0.5f + kPosOffsets[pos_] + cur_dy_ + gy_ + 2.0f * bob;

        for (int i = 0; i < 2; i++) {
            const float k = 1.0f + (i == 0 ? verg : -verg);
            EyeGeom g;
            g.w = static_cast<int>(lroundf(bw * k));
            g.h = static_cast<int>(lroundf(bh));
            if (g.w < 2) g.w = 2;
            if (g.h < 2) g.h = 2;
            const int cx = static_cast<int>(lroundf(W * 0.5f + (i == 0 ? -st.spacing : st.spacing) + gx_));
            g.x = cx - g.w / 2;
            g.y = static_cast<int>(lroundf(cy)) - g.h / 2;
            const int mn = g.w < g.h ? g.w : g.h;
            g.r = static_cast<int>(lroundf(mn * 0.5f * cur_r_ * 0.01f));
            int gd = static_cast<int>(lroundf(mn * 0.26f));
            g.gd = gd < 4 ? 4 : (gd > 16 ? 16 : gd);
            g.gshow = (mn >= 24 && s > 0.6f) ? 1 : 0;
            // the highlight moves less than the eye, which gives a feeling of depth
            g.gx = g.w / 2 - g.gd / 2 + static_cast<int>(lroundf(g.w * 0.17f - gx_ * 0.2f));
            g.gy = g.h / 2 - g.gd / 2 + static_cast<int>(lroundf(-g.h * 0.2f - gy_ * 0.2f));
            ApplyEye(i, i == 0 ? left_eye_ : right_eye_, i == 0 ? left_glint_ : right_glint_, g);
        }

        const int black = eyes_black_ ? 1 : 0;
        if (black != applied_black_) {
            lv_color_t c = eyes_black_ ? lv_color_black() : lv_color_white();
            lv_color_t gc = eyes_black_ ? lv_color_white() : lv_color_black();
            lv_obj_set_style_bg_color(left_eye_, c, 0);
            lv_obj_set_style_bg_color(right_eye_, c, 0);
            lv_obj_set_style_bg_color(left_glint_, gc, 0);
            lv_obj_set_style_bg_color(right_glint_, gc, 0);
            applied_black_ = black;
        }
    }

    void ResetAnimation() {
        uint32_t now = lv_tick_get();
        gtx_ = gty_ = micro_x_ = micro_y_ = 0;
        next_look_ = now + 1200;
        next_micro_ = now + 200;
    }

    void PickGaze(uint32_t now) {
        if (esp_random() % 100 < 28) {
            gtx_ = 0;
            gty_ = 0;
        } else {
            gtx_ = static_cast<float>(static_cast<int>(esp_random() % 61) - 30);
            gty_ = static_cast<float>(static_cast<int>(esp_random() % 25) - 12);
        }
        next_look_ = now + 700 + (esp_random() % 2600);
    }

    void Animate(uint32_t now, float dt) {
        // emotion shape glides to its target instead of snapping
        cur_w_ = Smooth(cur_w_, static_cast<float>(emo_.w_pct), dt, 0.09f);
        cur_h_ = Smooth(cur_h_, static_cast<float>(emo_.h_pct), dt, 0.09f);
        cur_dy_ = Smooth(cur_dy_, static_cast<float>(emo_.dy), dt, 0.09f);
        cur_r_ = Smooth(cur_r_, static_cast<float>(emo_.radius >= 0 ? emo_.radius : kEyeStyles[style_].radius), dt, 0.09f);
        Spring(pop_, pop_v_, 1.0f, 260.0f, 0.38f, dt);

        phase_ += dt;
        if (phase_ >= 120.0f) phase_ -= 120.0f;

        if (anim_ == kAnimLook || anim_ == kAnimAlive) {
            if (TimeReached(now, next_look_)) PickGaze(now);
            if (anim_ == kAnimAlive && TimeReached(now, next_micro_)) {
                micro_x_ = (static_cast<int>(esp_random() % 7) - 3) * 0.5f;
                micro_y_ = (static_cast<int>(esp_random() % 5) - 2) * 0.5f;
                next_micro_ = now + 150 + (esp_random() % 350);
            }
        } else {
            gtx_ = gty_ = micro_x_ = micro_y_ = 0;
        }
        Spring(gx_, gvx_, gtx_ + micro_x_, 420.0f, 0.62f, dt);
        Spring(gy_, gvy_, gty_ + micro_y_, 420.0f, 0.62f, dt);
    }

    static void TickCb(lv_timer_t* t) {
        static_cast<EyesDisplay*>(lv_timer_get_user_data(t))->Tick();
    }

    void Tick() {
        const uint32_t now = lv_tick_get();
        float dt = static_cast<float>(now - last_tick_) * 0.001f;
        last_tick_ = now;
        if (dt > 0.1f) dt = 0.1f;

        if (TimeReached(now, next_theme_check_)) {
            UpdateThemeColor();
            next_theme_check_ = now + 300;
        }

        // The boot screen covers everything: the eyes sleep under it (no redraw, no flicker).
        if (boot_open_) {
            BootTick(now);
            return;
        }

        if (dt > 0.0f) {
            Animate(now, dt);
            Layout();
        }

        // menu housekeeping
        if (menu_open_) {
            if (TimeReached(now, menu_deadline_)) {
                CloseMenuLocked();
                SaveSettings();
            } else if (armed_item_ >= 0 && TimeReached(now, armed_until_)) {
                armed_item_ = -1;
                MenuRefresh();
            }
        }
    }

    // ----------------------------------------------------------------------------------------
    // 32Boot screen (Ventoy-like): 32boot image as a half transparent background + text menu
    // ----------------------------------------------------------------------------------------
    void BuildBoot() {
        boot_root_ = lv_obj_create(lv_layer_top());
        lv_obj_set_size(boot_root_, LV_HOR_RES, LV_VER_RES);
        lv_obj_set_pos(boot_root_, 0, 0);
        lv_obj_set_style_bg_color(boot_root_, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(boot_root_, LV_OPA_COVER, 0);  // opaque: nothing below is redrawn
        lv_obj_set_style_border_width(boot_root_, 0, 0);
        lv_obj_set_style_radius(boot_root_, 0, 0);
        lv_obj_set_style_pad_all(boot_root_, 0, 0);
        lv_obj_set_style_shadow_width(boot_root_, 0, 0);
        lv_obj_remove_flag(boot_root_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(boot_root_, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t* img = lv_image_create(boot_root_);
        lv_image_set_src(img, &boot32);
        lv_obj_set_pos(img, 0, 0);
        lv_obj_set_style_image_opa(img, LV_OPA_50, 0);  // transparent, but not fully

        auto make_label = [&](lv_obj_t* parent, const char* text, lv_color_t col) {
            lv_obj_t* l = lv_label_create(parent);
            lv_obj_set_style_text_font(l, BOOT_FONT, 0);
            lv_obj_set_style_text_color(l, col, 0);
            lv_label_set_text(l, text);
            return l;
        };
        lv_obj_align(make_label(boot_root_, "32Boot 1.0", lv_color_white()), LV_ALIGN_TOP_LEFT, 8, 5);
        boot_count_ = make_label(boot_root_, "", lv_color_hex(0xDDE6FF));
        lv_obj_align(boot_count_, LV_ALIGN_TOP_RIGHT, -8, 5);
        lv_obj_align(make_label(boot_root_, "Enter:Boot  Turn:Move  Side:Skip", lv_color_hex(0xDDE6FF)),
                     LV_ALIGN_BOTTOM_LEFT, 8, -3);

        for (int y : {25, 147}) {  // thin Ventoy-like separators
            lv_obj_t* line = lv_obj_create(boot_root_);
            lv_obj_set_size(line, LV_HOR_RES - 16, 1);
            lv_obj_set_pos(line, 8, y);
            lv_obj_set_style_bg_color(line, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(line, LV_OPA_70, 0);
            lv_obj_set_style_border_width(line, 0, 0);
            lv_obj_set_style_radius(line, 0, 0);
            lv_obj_remove_flag(line, LV_OBJ_FLAG_SCROLLABLE);
        }

        for (int i = 0; i < kBootCount; i++) {
            lv_obj_t* row = lv_obj_create(boot_root_);
            lv_obj_set_size(row, LV_HOR_RES - 16, 20);
            lv_obj_set_pos(row, 8, 30 + i * 23);
            lv_obj_set_style_radius(row, 0, 0);
            lv_obj_set_style_border_width(row, 0, 0);
            lv_obj_set_style_pad_all(row, 0, 0);
            lv_obj_set_style_shadow_width(row, 0, 0);
            lv_obj_set_style_bg_color(row, lv_color_hex(0xF2F2F2), 0);
            lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_t* l = make_label(row, kBootNames[i], lv_color_white());
            lv_obj_align(l, LV_ALIGN_LEFT_MID, 8, 0);
            boot_row_[i] = row;
            boot_lbl_[i] = l;
        }
        boot_sel_ = 0;
        boot_auto_ = true;
        boot_deadline_ = lv_tick_get() + kBootMs;
        boot_secs_ = -1;
        boot_open_ = true;
        BootRefresh();
    }

    void BootRefresh() {
        for (int i = 0; i < kBootCount; i++) {
            const bool sel = (i == boot_sel_);
            lv_obj_set_style_bg_opa(boot_row_[i], sel ? LV_OPA_90 : LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(boot_lbl_[i], sel ? lv_color_black() : lv_color_white(), 0);
        }
    }

    void BootCloseLocked() {
        lv_obj_add_flag(boot_root_, LV_OBJ_FLAG_HIDDEN);
        boot_open_ = false;
        pop_ = 0.04f;  // the eyes "wake up": grow from nothing with a small overshoot
        pop_v_ = 0;
        last_tick_ = lv_tick_get();
    }

    void BootTick(uint32_t now) {
        if (!boot_auto_) return;
        const int32_t left = static_cast<int32_t>(boot_deadline_ - now);
        if (left <= 0) {
            BootCloseLocked();
            return;
        }
        const int secs = (left + 999) / 1000;
        if (secs != boot_secs_) {
            boot_secs_ = secs;
            lv_label_set_text_fmt(boot_count_, "Boot in %ds", secs);
        }
    }

    // ----------------------------------------------------------------------------------------
    // Menu
    // ----------------------------------------------------------------------------------------
    static bool IsOptionItem(int item) { return item >= kItemEyes && item <= kItemScreen; }

    int* OptionRef(int item) {
        switch (item) {
            case kItemEyes: return &style_;
            case kItemAnim: return &anim_;
            case kItemPosition: return &pos_;
            case kItemBrightness: return &bright_idx_;
            case kItemScreen: return &flip_;
            default: return nullptr;
        }
    }

    int OptionCount(int item) {
        switch (item) {
            case kItemEyes: return ARRAY_LEN(kEyeStyles);
            case kItemAnim: return ARRAY_LEN(kAnimNames);
            case kItemPosition: return ARRAY_LEN(kPosNames);
            case kItemBrightness: return ARRAY_LEN(kBrightNames);
            case kItemScreen: return ARRAY_LEN(kScreenNames);
            default: return 0;
        }
    }

    const char* OptionText(int item, int idx) {
        switch (item) {
            case kItemEyes: return kEyeStyles[idx].name;
            case kItemAnim: return kAnimNames[idx];
            case kItemPosition: return kPosNames[idx];
            case kItemBrightness: return kBrightNames[idx];
            case kItemScreen: return kScreenNames[idx];
            default: return "";
        }
    }

    void BuildMenu() {
        menu_panel_ = lv_obj_create(lv_layer_top());
        lv_obj_set_size(menu_panel_, 300, 158);
        lv_obj_align(menu_panel_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(menu_panel_, lv_color_hex(0x15171C), 0);
        lv_obj_set_style_bg_opa(menu_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(menu_panel_, lv_color_hex(0x3C4250), 0);
        lv_obj_set_style_border_width(menu_panel_, 1, 0);
        lv_obj_set_style_radius(menu_panel_, 12, 0);
        lv_obj_set_style_pad_all(menu_panel_, 0, 0);
        lv_obj_set_style_shadow_width(menu_panel_, 0, 0);
        lv_obj_remove_flag(menu_panel_, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* title = lv_label_create(menu_panel_);
        lv_label_set_text(title, "Menu");
        lv_obj_set_style_text_color(title, lv_color_hex(0x9AA3B5), 0);
        lv_obj_align(title, LV_ALIGN_TOP_LEFT, 12, 4);

        lv_obj_t* hint = lv_label_create(menu_panel_);
        lv_label_set_text(hint, "click: edit   side key: close");
        lv_obj_set_style_text_color(hint, lv_color_hex(0x6F788A), 0);
        lv_obj_align(hint, LV_ALIGN_TOP_RIGHT, -12, 4);

        for (int i = 0; i < kVisibleRows; i++) {
            lv_obj_t* row = lv_obj_create(menu_panel_);
            lv_obj_set_size(row, 288, kRowHeight);
            lv_obj_set_pos(row, 5, 24 + i * kRowHeight);
            lv_obj_set_style_radius(row, 6, 0);
            lv_obj_set_style_border_width(row, 0, 0);
            lv_obj_set_style_pad_all(row, 0, 0);
            lv_obj_set_style_shadow_width(row, 0, 0);
            lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
            lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);

            lv_obj_t* name = lv_label_create(row);
            lv_label_set_text(name, "");
            lv_obj_set_style_text_color(name, lv_color_hex(0xE8EAF0), 0);
            lv_obj_align(name, LV_ALIGN_LEFT_MID, 10, 0);

            lv_obj_t* value = lv_label_create(row);
            lv_label_set_text(value, "");
            lv_obj_set_style_text_color(value, lv_color_hex(0xE8EAF0), 0);
            lv_obj_align(value, LV_ALIGN_RIGHT_MID, -10, 0);

            row_[i] = row;
            row_name_[i] = name;
            row_value_[i] = value;
        }
        lv_obj_add_flag(menu_panel_, LV_OBJ_FLAG_HIDDEN);
    }

    void MenuRefresh() {
        if (menu_panel_ == nullptr) return;
        int start = menu_sel_ - kVisibleRows / 2;
        if (start > kItemCount - kVisibleRows) start = kItemCount - kVisibleRows;
        if (start < 0) start = 0;

        for (int r = 0; r < kVisibleRows; r++) {
            int item = start + r;
            if (item >= kItemCount) {
                lv_obj_add_flag(row_[r], LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            lv_obj_remove_flag(row_[r], LV_OBJ_FLAG_HIDDEN);
            bool selected = (item == menu_sel_);
            bool editing = selected && editing_;
            bool armed = (item == armed_item_);

            std::string value;
            if (IsOptionItem(item)) {
                value = OptionText(item, *OptionRef(item));
                if (editing) value = "<  " + value + "  >";
            } else if (armed) {
                value = "click again to confirm";
            }

            lv_label_set_text(row_name_[r], kItemNames[item]);
            lv_label_set_text(row_value_[r], value.c_str());

            if (!selected) {
                lv_obj_set_style_bg_opa(row_[r], LV_OPA_TRANSP, 0);
                lv_obj_set_style_text_color(row_name_[r], lv_color_hex(0xC9CED9), 0);
                lv_obj_set_style_text_color(row_value_[r], lv_color_hex(0x9AA3B5), 0);
            } else {
                uint32_t bg = editing ? 0x1E7A4A : (armed ? 0xA83A2A : 0x2A4FA8);
                lv_obj_set_style_bg_color(row_[r], lv_color_hex(bg), 0);
                lv_obj_set_style_bg_opa(row_[r], LV_OPA_COVER, 0);
                lv_obj_set_style_text_color(row_name_[r], lv_color_white(), 0);
                lv_obj_set_style_text_color(row_value_[r], lv_color_white(), 0);
            }
        }
    }

    void TouchMenuLocked() { menu_deadline_ = lv_tick_get() + kMenuIdleMs; }

    void OpenMenuLocked() {
        menu_sel_ = 0;
        editing_ = false;
        armed_item_ = -1;
        TouchMenuLocked();
        MenuRefresh();
        lv_obj_remove_flag(menu_panel_, LV_OBJ_FLAG_HIDDEN);
        menu_open_ = true;
    }

    void CloseMenuLocked() {
        editing_ = false;
        armed_item_ = -1;
        lv_obj_add_flag(menu_panel_, LV_OBJ_FLAG_HIDDEN);
        menu_open_ = false;
    }

public:
    using SpiLcdDisplay::SpiLcdDisplay;

    // Called by the board
    void OnAction(std::function<void(int)> cb) { on_action_ = cb; }
    void OnBrightness(std::function<void(int)> cb) { on_brightness_ = cb; }
    void OnFlip(std::function<void(bool)> cb) { on_flip_ = cb; }

    bool IsMenuOpen() const { return menu_open_; }
    bool IsBootOpen() const { return boot_open_; }

    // Encoder turned while the 32Boot screen is open
    void BootRotate(bool up) {
        DisplayLockGuard lock(this);
        if (!boot_open_) return;
        if (boot_auto_) {
            boot_auto_ = false;
            lv_label_set_text(boot_count_, "Auto boot off");
        }
        boot_sel_ = (boot_sel_ + (up ? 1 : kBootCount - 1)) % kBootCount;
        BootRefresh();
    }

    // Encoder pressed: returns the chosen BootItem (the board runs Wi-Fi setup / reboot / sleep), -1 if none
    int BootClick() {
        int item;
        {
            DisplayLockGuard lock(this);
            if (!boot_open_) return -1;
            item = boot_sel_;
            BootCloseLocked();
        }
        if (item == kBootSettings) ToggleMenu();
        return item;
    }

    // Side button: skip the boot screen
    void BootSkip() {
        DisplayLockGuard lock(this);
        if (boot_open_) BootCloseLocked();
    }

    int SavedBrightness() {
        Settings s("eyes", false);
        int idx = s.GetInt("bright", 3);
        if (idx < 0 || idx >= ARRAY_LEN(kBrightValues)) idx = 3;
        return kBrightValues[idx];
    }

    void ToggleMenu() {
        bool save = false;
        {
            DisplayLockGuard lock(this);
            if (menu_panel_ == nullptr) return;
            if (menu_open_) {
                CloseMenuLocked();
                save = true;
            } else {
                OpenMenuLocked();
            }
        }
        if (save) SaveSettings();
    }

    // Encoder turned while the menu is open: up = next item / next value
    void MenuRotate(bool up) {
        int changed_item = -1;
        {
            DisplayLockGuard lock(this);
            if (!menu_open_) return;
            TouchMenuLocked();
            armed_item_ = -1;
            if (editing_) {
                int n = OptionCount(menu_sel_);
                int* ref = OptionRef(menu_sel_);
                *ref = (*ref + (up ? 1 : n - 1)) % n;
                changed_item = menu_sel_;
                if (changed_item == kItemEyes || changed_item == kItemAnim || changed_item == kItemPosition) {
                    if (changed_item == kItemAnim) ResetAnimation();
                    Layout();
                }
            } else {
                menu_sel_ = (menu_sel_ + (up ? 1 : kItemCount - 1)) % kItemCount;
            }
            MenuRefresh();
        }
        if (changed_item == kItemBrightness && on_brightness_) on_brightness_(kBrightValues[bright_idx_]);
        if (changed_item == kItemScreen && on_flip_) on_flip_(flip_ != 0);
    }

    // Encoder pressed while the menu is open
    void MenuClick() {
        bool save = false;
        int run_item = -1;
        {
            DisplayLockGuard lock(this);
            if (!menu_open_) return;
            TouchMenuLocked();
            if (IsOptionItem(menu_sel_)) {
                editing_ = !editing_;
                armed_item_ = -1;
                if (!editing_) save = true;
            } else {
                uint32_t now = lv_tick_get();
                if (armed_item_ == menu_sel_ && !TimeReached(now, armed_until_)) {
                    run_item = menu_sel_;
                    CloseMenuLocked();
                } else {
                    armed_item_ = menu_sel_;
                    armed_until_ = now + kArmMs;
                    editing_ = false;
                }
            }
            MenuRefresh();
        }
        if (save || run_item >= 0) SaveSettings();
        if (run_item >= 0 && on_action_) on_action_(run_item);
    }

    // ----------------------------------------------------------------------------------------
    virtual void SetupUI() override {
        if (eyes_layer_ != nullptr) {  // already built
            SpiLcdDisplay::SetupUI();
            return;
        }
        SpiLcdDisplay::SetupUI();
        DisplayLockGuard lock(this);

        LoadSettings();

        // Hide the stock emoji, draw two eyes instead.
        if (emoji_box_ != nullptr) {
            lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        }
        eyes_layer_ = lv_obj_create(lv_screen_active());
        lv_obj_set_size(eyes_layer_, LV_HOR_RES, LV_VER_RES);
        lv_obj_set_pos(eyes_layer_, 0, 0);
        lv_obj_set_style_bg_opa(eyes_layer_, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(eyes_layer_, 0, 0);
        lv_obj_set_style_pad_all(eyes_layer_, 0, 0);
        lv_obj_set_style_radius(eyes_layer_, 0, 0);
        lv_obj_set_style_shadow_width(eyes_layer_, 0, 0);
        lv_obj_remove_flag(eyes_layer_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(eyes_layer_, LV_OBJ_FLAG_CLICKABLE);
        // The layer is created last, so it stays above the normal UI. It is transparent except
        // for the eyes, so they are always visible no matter how the theme paints its background.

        left_eye_ = lv_obj_create(eyes_layer_);
        right_eye_ = lv_obj_create(eyes_layer_);
        for (auto* eye : {left_eye_, right_eye_}) {
            lv_obj_set_style_border_width(eye, 0, 0);
            lv_obj_set_style_pad_all(eye, 0, 0);
            lv_obj_set_style_shadow_width(eye, 0, 0);
            lv_obj_set_style_outline_width(eye, 0, 0);
            lv_obj_set_style_bg_opa(eye, LV_OPA_COVER, 0);
            lv_obj_remove_flag(eye, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(eye, LV_OBJ_FLAG_CLICKABLE);
        }

        // highlight dots inside the eyes
        left_glint_ = lv_obj_create(left_eye_);
        right_glint_ = lv_obj_create(right_eye_);
        for (auto* g : {left_glint_, right_glint_}) {
            lv_obj_set_style_border_width(g, 0, 0);
            lv_obj_set_style_pad_all(g, 0, 0);
            lv_obj_set_style_shadow_width(g, 0, 0);
            lv_obj_set_style_outline_width(g, 0, 0);
            lv_obj_set_style_radius(g, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_opa(g, LV_OPA_COVER, 0);
            lv_obj_remove_flag(g, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(g, LV_OBJ_FLAG_CLICKABLE);
        }

        BuildBoot();   // before the menu panel, so the settings menu can be drawn above it
        BuildMenu();
        UpdateThemeColor();
        ResetAnimation();
        last_tick_ = lv_tick_get();
        Layout();
        tick_timer_ = lv_timer_create(TickCb, kTickMs, this);
    }

    virtual bool SetEmotion(const char* emotion) override {
        if (left_eye_ == nullptr) {
            return false;
        }
        DisplayLockGuard lock(this);
        EmoMod m = EmotionToMod(emotion ? emotion : "neutral");
        if (m.w_pct != emo_.w_pct || m.h_pct != emo_.h_pct || m.dy != emo_.dy || m.radius != emo_.radius) {
            pop_v_ += 2.2f;  // little "pop" when the expression changes
        }
        emo_ = m;
        return true;
    }
};

// ---------------------------------------------------------------------------------------------
// Board
// ---------------------------------------------------------------------------------------------
class LilygoTEmbedCc1101Board : public WifiBoard {
private:
    EyesDisplay* display_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Button button_;        // encoder push
    Button menu_button_;   // side button
    Knob* knob_ = nullptr;
    bool woke_from_sleep_ = false;
    volatile int pending_action_ = -1;

    // After waking from deep sleep the finger is usually still on the button:
    // ignore button events for the first seconds so that it doesn't start Wi-Fi setup / the menu.
    bool IgnoreEarlyInput() const {
        return woke_from_sleep_ && esp_timer_get_time() < 5000000;
    }

    void InitializePower() {
        woke_from_sleep_ = (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_UNDEFINED);

        gpio_config_t io = {};
        io.pin_bit_mask = 1ULL << BOARD_POWER_ON_GPIO;
        io.mode = GPIO_MODE_OUTPUT;
        gpio_config(&io);
        gpio_set_level(BOARD_POWER_ON_GPIO, 1);

        // SD card and CC1101 share the display SPI bus: hold their CS lines high.
        gpio_config_t cs = {};
        cs.pin_bit_mask = (1ULL << BOARD_SD_CS_GPIO) | (1ULL << BOARD_LORA_CS_GPIO);
        cs.mode = GPIO_MODE_OUTPUT;
        gpio_config(&cs);
        gpio_set_level(BOARD_SD_CS_GPIO, 1);
        gpio_set_level(BOARD_LORA_CS_GPIO, 1);

        // Release the pins that were held during deep sleep (the new levels are already set above).
        gpio_deep_sleep_hold_dis();
        gpio_hold_dis(BOARD_POWER_ON_GPIO);
        gpio_hold_dis(BOARD_SD_CS_GPIO);
        gpio_hold_dis(BOARD_LORA_CS_GPIO);
        gpio_hold_dis(DISPLAY_BL);
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_MOSI;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_SCLK;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    static void ActionTask(void* arg) {
        auto* self = static_cast<LilygoTEmbedCc1101Board*>(arg);
        switch (self->pending_action_) {
            case kItemSleep: self->EnterDeepSleep(); break;
            case kItemReboot: self->Reboot(); break;
            case kItemPowerOff: self->PowerOff(); break;
            default: break;
        }
        vTaskDelete(nullptr);
    }

    void RunAction(int item) {
        // Own task: the button / knob callbacks run in a timer task that must not block.
        pending_action_ = item;
        xTaskCreate(ActionTask, "tembed_action", 4096, this, 5, nullptr);
    }

    void ShowGoodbye(const char* text) {
        if (display_ != nullptr) {
            display_->SetEmotion("sleepy");
            display_->ShowNotification(text, 2000);
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    void Reboot() {
        ESP_LOGI(TAG, "Reboot");
        ShowGoodbye("Rebooting...");
        esp_restart();
    }

    // Deep sleep: LCD / CC1101 / LEDs are switched off. Wake up: side button or encoder button.
    void EnterDeepSleep() {
        ESP_LOGI(TAG, "Entering deep sleep");
        ShowGoodbye("Deep sleep");

        GetBacklight()->SetBrightness(0);
        vTaskDelay(pdMS_TO_TICKS(400));

        // Wait until the buttons are released, otherwise we would wake up immediately.
        for (int i = 0; i < 150; i++) {
            if (gpio_get_level(WAKEUP_BTN_1_GPIO) != 0 && gpio_get_level(WAKEUP_BTN_2_GPIO) != 0) break;
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        vTaskDelay(pdMS_TO_TICKS(100));

        // Everything powered from BOARD_PWR_EN goes off; keep these pins low during sleep.
        const gpio_num_t off_pins[] = {DISPLAY_BL, BOARD_SD_CS_GPIO, BOARD_LORA_CS_GPIO, BOARD_POWER_ON_GPIO};
        for (gpio_num_t pin : off_pins) {
            gpio_reset_pin(pin);
            gpio_set_direction(pin, GPIO_MODE_OUTPUT);
            gpio_set_level(pin, 0);
            gpio_hold_en(pin);
        }
        gpio_deep_sleep_hold_en();

        // Wake-up buttons are active low and need pull-ups in the RTC domain.
        const gpio_num_t wake_pins[] = {WAKEUP_BTN_1_GPIO, WAKEUP_BTN_2_GPIO};
        for (gpio_num_t pin : wake_pins) {
            rtc_gpio_init(pin);
            rtc_gpio_set_direction(pin, RTC_GPIO_MODE_INPUT_ONLY);
            rtc_gpio_pulldown_dis(pin);
            rtc_gpio_pullup_en(pin);
        }
        esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
        // One pin per wake-up source, so "level 0" means the same thing on every chip.
        esp_err_t err = esp_sleep_enable_ext0_wakeup(WAKEUP_BTN_1_GPIO, 0);
        if (err != ESP_OK) ESP_LOGE(TAG, "ext0 wakeup failed: %s", esp_err_to_name(err));
        err = esp_sleep_enable_ext1_wakeup_io(1ULL << WAKEUP_BTN_2_GPIO,
                                              static_cast<esp_sleep_ext1_wakeup_mode_t>(0));
        if (err != ESP_OK) ESP_LOGE(TAG, "ext1 wakeup failed: %s", esp_err_to_name(err));
        esp_deep_sleep_start();
    }

    // BQ25896: REG09 bit5 = BATFET_DIS ("ship mode": the battery gets disconnected = real power off).
    // Returns true if the register was written.
    bool Bq25896BatfetDisable(bool disable) {
        const gpio_num_t pins[2][2] = {{BOARD_I2C_SDA, BOARD_I2C_SCL}, {BOARD_I2C_SCL, BOARD_I2C_SDA}};
        for (int attempt = 0; attempt < 2; attempt++) {
            i2c_master_bus_config_t cfg = {};
            cfg.i2c_port = I2C_NUM_0;
            cfg.sda_io_num = pins[attempt][0];
            cfg.scl_io_num = pins[attempt][1];
            cfg.clk_source = I2C_CLK_SRC_DEFAULT;
            cfg.glitch_ignore_cnt = 7;
            cfg.flags.enable_internal_pullup = 1;
            i2c_master_bus_handle_t bus = nullptr;
            if (i2c_new_master_bus(&cfg, &bus) != ESP_OK) continue;

            bool ok = false;
            i2c_device_config_t dev_cfg = {};
            dev_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
            dev_cfg.device_address = BQ25896_I2C_ADDR;
            dev_cfg.scl_speed_hz = 100000;
            i2c_master_dev_handle_t dev = nullptr;
            if (i2c_master_bus_add_device(bus, &dev_cfg, &dev) == ESP_OK) {
                uint8_t reg = 0x09;
                uint8_t val = 0;
                if (i2c_master_transmit_receive(dev, &reg, 1, &val, 1, 100) == ESP_OK) {
                    uint8_t nv = disable ? static_cast<uint8_t>(val | 0x20) : static_cast<uint8_t>(val & ~0x20);
                    uint8_t buf[2] = {reg, nv};
                    ok = (i2c_master_transmit(dev, buf, 2, 100) == ESP_OK);
                }
                i2c_master_bus_rm_device(dev);
            }
            i2c_del_master_bus(bus);
            if (ok) return true;
        }
        return false;
    }

    // Real power off: on battery the BQ25896 disconnects the battery (wake up: power button or USB).
    // On USB power the device stays alive, so we reconnect the battery and use deep sleep instead.
    void PowerOff() {
        ESP_LOGI(TAG, "Power off");
        ShowGoodbye("Power off");
        GetBacklight()->SetBrightness(0);
        vTaskDelay(pdMS_TO_TICKS(400));

        if (Bq25896BatfetDisable(true)) {
            vTaskDelay(pdMS_TO_TICKS(1500));
            ESP_LOGW(TAG, "Still powered (USB?), reconnecting the battery and going to deep sleep");
            Bq25896BatfetDisable(false);
        } else {
            ESP_LOGW(TAG, "BQ25896 not reachable, using deep sleep instead");
        }
        EnterDeepSleep();
    }

    void ApplyFlip(bool flipped) {
        if (panel_ == nullptr || display_ == nullptr) return;
        bool mx = flipped ? !DISPLAY_MIRROR_X : DISPLAY_MIRROR_X;
        bool my = flipped ? !DISPLAY_MIRROR_Y : DISPLAY_MIRROR_Y;
        DisplayLockGuard lock(display_);
        esp_lcd_panel_mirror(panel_, mx, my);
        lv_obj_invalidate(lv_screen_active());
    }

    void InitializeDisplay() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;

        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_CS;
        io_config.dc_gpio_num = DISPLAY_DC;
        io_config.spi_mode = 0;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io));

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RST;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel_));

        // Saved orientation: "Screen -> Flipped" in the menu turns the picture by 180 deg.
        bool flipped = false;
        {
            Settings s("eyes", false);
            flipped = s.GetInt("flip", 0) != 0;
        }
        bool mirror_x = flipped ? !DISPLAY_MIRROR_X : DISPLAY_MIRROR_X;
        bool mirror_y = flipped ? !DISPLAY_MIRROR_Y : DISPLAY_MIRROR_Y;

        esp_lcd_panel_reset(panel_);
        esp_lcd_panel_init(panel_);
        esp_lcd_panel_invert_color(panel_, DISPLAY_INVERT_COLOR);
        esp_lcd_panel_swap_xy(panel_, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel_, mirror_x, mirror_y);

        display_ = new EyesDisplay(panel_io, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                   DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, mirror_x,
                                   mirror_y, DISPLAY_SWAP_XY);

        display_->OnFlip([this](bool f) { ApplyFlip(f); });
        display_->OnBrightness([this](int percent) { GetBacklight()->SetBrightness(percent, true); });
        display_->OnAction([this](int item) { RunAction(item); });
    }

    void InitializeButtons() {
        // Encoder push = start/stop talking (also enters Wi-Fi setup during boot).
        // While the menu is open it selects / edits the menu item instead.
        button_.OnClick([this]() {
            if (IgnoreEarlyInput()) return;
            if (display_->IsBootOpen()) {
                int item = display_->BootClick();
                if (item == kBootWifi) EnterWifiConfigMode();
                else if (item == kBootReboot) RunAction(kItemReboot);
                else if (item == kBootSleep) RunAction(kItemSleep);
                return;
            }
            if (display_->IsMenuOpen()) {
                display_->MenuClick();
                return;
            }
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });

        // Side button = open / close the menu.
        menu_button_.OnClick([this]() {
            if (IgnoreEarlyInput()) return;
            if (display_->IsBootOpen()) {
                display_->BootSkip();
                return;
            }
            display_->ToggleMenu();
        });
    }

    void InitializeKnob() {
        knob_ = new Knob(ENCODER_A_GPIO, ENCODER_B_GPIO);
        knob_->OnRotate([this](bool clockwise) {
            bool up = (clockwise == ENCODER_CLOCKWISE_IS_VOLUME_UP);
            if (display_->IsBootOpen()) {
                display_->BootRotate(up);
                return;
            }
            if (display_->IsMenuOpen()) {
                display_->MenuRotate(up);
                return;
            }
            auto codec = GetAudioCodec();
            int volume = codec->output_volume() + (up ? VOLUME_STEP : -VOLUME_STEP);
            if (volume > 100) volume = 100;
            if (volume < 0) volume = 0;
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(std::string("Volume ") + std::to_string(volume), 1000);
        });
    }

public:
    LilygoTEmbedCc1101Board() : button_(BOOT_BUTTON_GPIO), menu_button_(MENU_BTN_GPIO) {
        InitializePower();
        InitializeSpi();
        InitializeDisplay();
        InitializeButtons();
        InitializeKnob();
        GetBacklight()->RestoreBrightness();
        GetBacklight()->SetBrightness(display_->SavedBrightness(), true);
    }

    virtual AudioCodec* GetAudioCodec() override {
        static NoAudioCodecSimplexPdm audio_codec(
            AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_SPKR_I2S_GPIO_BCLK, AUDIO_SPKR_I2S_GPIO_LRCLK, AUDIO_SPKR_I2S_GPIO_DATA,
            AUDIO_MIC_PDM_GPIO_CLK, AUDIO_MIC_PDM_GPIO_DATA);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }
};

DECLARE_BOARD(LilygoTEmbedCc1101Board);
