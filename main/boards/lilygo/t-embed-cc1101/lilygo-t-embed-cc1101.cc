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
    int radius;
    int spacing;  // distance from the screen centre to the centre of each eye
};

static const EyeStyleDef kEyeStyles[] = {
    {"Round",       62, 62, LV_RADIUS_CIRCLE, 52},
    {"Soft square", 60, 60, 16,               52},
    {"Tall oval",   46, 78, LV_RADIUS_CIRCLE, 56},
    {"Wide oval",   80, 52, LV_RADIUS_CIRCLE, 62},
    {"Small dots",  36, 36, LV_RADIUS_CIRCLE, 46},
};

enum EyeAnim { kAnimOff = 0, kAnimBlink, kAnimLook, kAnimBreathe };
static const char* const kAnimNames[] = {"Off", "Blink", "Look around", "Breathe"};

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
    int radius;  // -1 = keep the radius of the selected eye style
};

static EmoMod EmotionToMod(const std::string& e) {
    if (e == "happy" || e == "laughing" || e == "funny" || e == "loving" || e == "kissy" ||
        e == "delicious" || e == "cool" || e == "winking") {
        return {100, 55, 0, -1};   // squinting, "smiling" eyes
    } else if (e == "sad" || e == "crying") {
        return {90, 71, 12, -1};   // lower, droopy
    } else if (e == "angry") {
        return {100, 61, 0, 10};   // flat, hard-edged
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

static int Approach(int cur, int target) {
    int d = target - cur;
    if (d == 0) return cur;
    int step = d / 3;
    if (step == 0) step = d > 0 ? 1 : -1;
    return cur + step;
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

    // --- eyes ---
    lv_obj_t* eyes_layer_ = nullptr;
    lv_obj_t* left_eye_ = nullptr;
    lv_obj_t* right_eye_ = nullptr;
    lv_timer_t* tick_timer_ = nullptr;

    EmoMod emo_ = {100, 100, 0, -1};
    bool eyes_black_ = false;       // true on a light theme
    uint32_t next_theme_check_ = 0;

    bool blinking_ = false;
    uint32_t next_blink_ = 0;
    uint32_t blink_end_ = 0;
    uint32_t next_look_ = 0;
    int look_x_ = 0, look_y_ = 0, look_tx_ = 0, look_ty_ = 0;
    int breathe_pct_ = 100;
    uint32_t breathe_phase_ms_ = 0;

    struct Applied {
        int w = -1, h = -1, radius = -1, lx = -9999, rx = -9999, dy = -9999;
        int black = -1;
    } applied_;

    // --- settings (saved in NVS namespace "eyes") ---
    int style_ = 0;
    int anim_ = kAnimBlink;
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
        anim_ = s.GetInt("anim", kAnimBlink);
        pos_ = s.GetInt("pos", 1);
        bright_idx_ = s.GetInt("bright", 3);
        flip_ = s.GetInt("flip", 0);
        if (style_ < 0 || style_ >= ARRAY_LEN(kEyeStyles)) style_ = 0;
        if (anim_ < 0 || anim_ >= ARRAY_LEN(kAnimNames)) anim_ = kAnimBlink;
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

    void Layout() {
        if (left_eye_ == nullptr) return;
        const EyeStyleDef& st = kEyeStyles[style_];
        int w = st.w * emo_.w_pct * breathe_pct_ / 10000;
        int h = st.h * emo_.h_pct * breathe_pct_ / 10000;
        if (blinking_ && h > kBlinkHeight) h = kBlinkHeight;
        int radius = emo_.radius >= 0 ? emo_.radius : st.radius;
        int dy = kPosOffsets[pos_] + emo_.dy + look_y_;
        int lx = -st.spacing + look_x_;
        int rx = st.spacing + look_x_;

        if (w != applied_.w || h != applied_.h) {
            lv_obj_set_size(left_eye_, w, h);
            lv_obj_set_size(right_eye_, w, h);
        }
        if (radius != applied_.radius) {
            lv_obj_set_style_radius(left_eye_, radius, 0);
            lv_obj_set_style_radius(right_eye_, radius, 0);
        }
        if (w != applied_.w || h != applied_.h || lx != applied_.lx || rx != applied_.rx || dy != applied_.dy) {
            lv_obj_align(left_eye_, LV_ALIGN_CENTER, lx, dy);
            lv_obj_align(right_eye_, LV_ALIGN_CENTER, rx, dy);
        }
        if ((eyes_black_ ? 1 : 0) != applied_.black) {
            lv_color_t c = eyes_black_ ? lv_color_black() : lv_color_white();
            lv_obj_set_style_bg_color(left_eye_, c, 0);
            lv_obj_set_style_bg_color(right_eye_, c, 0);
        }
        applied_.w = w;
        applied_.h = h;
        applied_.radius = radius;
        applied_.lx = lx;
        applied_.rx = rx;
        applied_.dy = dy;
        applied_.black = eyes_black_ ? 1 : 0;
    }

    void ResetAnimation() {
        uint32_t now = lv_tick_get();
        blinking_ = false;
        look_x_ = look_y_ = look_tx_ = look_ty_ = 0;
        breathe_pct_ = 100;
        breathe_phase_ms_ = 0;
        next_blink_ = now + 1500;
        next_look_ = now + 1000;
    }

    static void TickCb(lv_timer_t* t) {
        static_cast<EyesDisplay*>(lv_timer_get_user_data(t))->Tick();
    }

    void Tick() {
        uint32_t now = lv_tick_get();

        if (TimeReached(now, next_theme_check_)) {
            UpdateThemeColor();
            next_theme_check_ = now + 300;
        }

        if (anim_ != kAnimOff) {
            // blink
            if (!blinking_ && TimeReached(now, next_blink_)) {
                blinking_ = true;
                blink_end_ = now + 130;
            } else if (blinking_ && TimeReached(now, blink_end_)) {
                blinking_ = false;
                next_blink_ = now + 2500 + (esp_random() % 3000);
            }
            // look around
            if (anim_ == kAnimLook) {
                if (TimeReached(now, next_look_)) {
                    if (esp_random() % 100 < 30) {
                        look_tx_ = 0;
                        look_ty_ = 0;
                    } else {
                        look_tx_ = static_cast<int>(esp_random() % 41) - 20;
                        look_ty_ = static_cast<int>(esp_random() % 17) - 8;
                    }
                    next_look_ = now + 1200 + (esp_random() % 2800);
                }
                look_x_ = Approach(look_x_, look_tx_);
                look_y_ = Approach(look_y_, look_ty_);
            }
            // breathe
            if (anim_ == kAnimBreathe) {
                breathe_phase_ms_ = (breathe_phase_ms_ + kTickMs) % 3200;
                int s = lv_trigo_sin(static_cast<int16_t>(breathe_phase_ms_ * 360 / 3200));
                breathe_pct_ = 100 + ((s + 32768) * 9) / 65536;  // 100..109 %
            }
        }
        Layout();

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

        BuildMenu();
        UpdateThemeColor();
        ResetAnimation();
        Layout();
        tick_timer_ = lv_timer_create(TickCb, kTickMs, this);
    }

    virtual bool SetEmotion(const char* emotion) override {
        if (left_eye_ == nullptr) {
            return false;
        }
        DisplayLockGuard lock(this);
        emo_ = EmotionToMod(emotion ? emotion : "neutral");
        Layout();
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
            display_->ToggleMenu();
        });
    }

    void InitializeKnob() {
        knob_ = new Knob(ENCODER_A_GPIO, ENCODER_B_GPIO);
        knob_->OnRotate([this](bool clockwise) {
            bool up = (clockwise == ENCODER_CLOCKWISE_IS_VOLUME_UP);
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
