#include "wifi_board.h"
#include "tembed_audio_codec.h"
#include "display/lcd_display.h"
#include "application.h"
#include "button.h"
#include "knob.h"
#include "config.h"

#include <esp_log.h>
#include <string>
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <lvgl.h>

#define TAG "LilygoTEmbedBoard"

// Display with a simple "two round eyes" face instead of emoji images.
class EyesDisplay : public SpiLcdDisplay {
private:
    lv_obj_t* eyes_layer_ = nullptr;
    lv_obj_t* left_eye_ = nullptr;
    lv_obj_t* right_eye_ = nullptr;
    lv_timer_t* blink_timer_ = nullptr;
    int eye_w_ = 62;
    int eye_h_ = 62;
    lv_color_t eye_color_ = lv_color_white();

    void ApplyShape(int w, int h, int radius, int gap_shift_y) {
        eye_w_ = w;
        eye_h_ = h;
        for (auto* eye : {left_eye_, right_eye_}) {
            lv_obj_set_size(eye, w, h);
            lv_obj_set_style_radius(eye, radius, 0);
            lv_obj_set_style_bg_color(eye, eye_color_, 0);
        }
        lv_obj_align(left_eye_, LV_ALIGN_CENTER, -52, gap_shift_y);
        lv_obj_align(right_eye_, LV_ALIGN_CENTER, 52, gap_shift_y);
    }

    static void BlinkCb(lv_timer_t* t) {
        auto* self = static_cast<EyesDisplay*>(lv_timer_get_user_data(t));
        // Quick blink: squash both eyes, then restore.
        lv_obj_set_height(self->left_eye_, 6);
        lv_obj_set_height(self->right_eye_, 6);
        static lv_timer_t* restore = nullptr;
        restore = lv_timer_create(
            [](lv_timer_t* rt) {
                auto* s = static_cast<EyesDisplay*>(lv_timer_get_user_data(rt));
                lv_obj_set_height(s->left_eye_, s->eye_h_);
                lv_obj_set_height(s->right_eye_, s->eye_h_);
                lv_timer_delete(rt);
            },
            120, self);
        lv_timer_set_repeat_count(restore, 1);
        lv_timer_set_period(t, 2500 + (esp_random() % 3000));
    }

public:
    using SpiLcdDisplay::SpiLcdDisplay;

    virtual void SetupUI() override {
        SpiLcdDisplay::SetupUI();
        DisplayLockGuard lock(this);

        // Hide the stock emoji, draw two circles instead.
        if (emoji_box_ != nullptr) {
            lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        }
        eyes_layer_ = lv_obj_create(lv_screen_active());
        lv_obj_set_size(eyes_layer_, LV_HOR_RES, LV_VER_RES);
        lv_obj_set_style_bg_opa(eyes_layer_, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(eyes_layer_, 0, 0);
        lv_obj_set_style_pad_all(eyes_layer_, 0, 0);
        lv_obj_remove_flag(eyes_layer_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(eyes_layer_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_move_background(eyes_layer_);

        left_eye_ = lv_obj_create(eyes_layer_);
        right_eye_ = lv_obj_create(eyes_layer_);
        for (auto* eye : {left_eye_, right_eye_}) {
            lv_obj_set_style_border_width(eye, 0, 0);
            lv_obj_set_style_pad_all(eye, 0, 0);
            lv_obj_remove_flag(eye, LV_OBJ_FLAG_SCROLLABLE);
        }
        ApplyShape(62, 62, LV_RADIUS_CIRCLE, 0);
        blink_timer_ = lv_timer_create(BlinkCb, 3000, this);
    }

    virtual bool SetEmotion(const char* emotion) override {
        if (left_eye_ == nullptr) {
            return false;
        }
        std::string e = emotion ? emotion : "neutral";
        DisplayLockGuard lock(this);
        if (e == "happy" || e == "laughing" || e == "funny" || e == "loving" || e == "kissy" ||
            e == "delicious" || e == "cool" || e == "winking") {
            ApplyShape(62, 34, LV_RADIUS_CIRCLE, 0);   // squinting, "smiling" eyes
        } else if (e == "sad" || e == "crying") {
            ApplyShape(56, 44, LV_RADIUS_CIRCLE, 12);  // lower, droopy
        } else if (e == "angry") {
            ApplyShape(62, 38, 10, 0);                 // flat, hard-edged
        } else if (e == "surprised" || e == "shocked") {
            ApplyShape(76, 76, LV_RADIUS_CIRCLE, 0);   // big
        } else if (e == "thinking" || e == "confused" || e == "embarrassed") {
            ApplyShape(54, 54, LV_RADIUS_CIRCLE, -10);
        } else if (e == "sleepy") {
            ApplyShape(62, 12, LV_RADIUS_CIRCLE, 0);
        } else {                                       // neutral, relaxed, confident, silly, ...
            ApplyShape(62, 62, LV_RADIUS_CIRCLE, 0);
        }
        return true;
    }
};

class LilygoTEmbedBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_ = nullptr;
    EyesDisplay* display_ = nullptr;
    Button button_;
    Knob* knob_ = nullptr;

    void InitializePower() {
        gpio_config_t io = {};
        io.pin_bit_mask = 1ULL << BOARD_POWER_ON_GPIO;
        io.mode = GPIO_MODE_OUTPUT;
        gpio_config(&io);
        gpio_set_level(BOARD_POWER_ON_GPIO, 1);
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    void InitializeI2c() {
        i2c_master_bus_config_t cfg = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = BOARD_I2C_SDA,
            .scl_io_num = BOARD_I2C_SCL,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = { .enable_internal_pullup = 1 },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&cfg, &i2c_bus_));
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

    void InitializeDisplay() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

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
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel));

        esp_lcd_panel_reset(panel);
        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, DISPLAY_INVERT_COLOR);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);

        display_ = new EyesDisplay(panel_io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                   DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X,
                                   DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    void InitializeButtons() {
        // Encoder push = start/stop talking (also enters Wi-Fi setup during boot).
        button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
    }

    void InitializeKnob() {
        knob_ = new Knob(ENCODER_A_GPIO, ENCODER_B_GPIO);
        knob_->OnRotate([this](bool clockwise) {
            auto codec = GetAudioCodec();
            bool up = (clockwise == ENCODER_CLOCKWISE_IS_VOLUME_UP);
            int volume = codec->output_volume() + (up ? VOLUME_STEP : -VOLUME_STEP);
            if (volume > 100) volume = 100;
            if (volume < 0) volume = 0;
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(std::string("Volume ") + std::to_string(volume), 1000);
        });
    }

public:
    LilygoTEmbedBoard() : button_(BOOT_BUTTON_GPIO) {
        InitializePower();
        InitializeI2c();
        InitializeSpi();
        InitializeDisplay();
        InitializeButtons();
        InitializeKnob();
        GetBacklight()->RestoreBrightness();
    }

    virtual AudioCodec* GetAudioCodec() override {
        static TEmbedAudioCodec audio_codec(
            i2c_bus_, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_SPKR_I2S_GPIO_BCLK, AUDIO_SPKR_I2S_GPIO_LRCLK, AUDIO_SPKR_I2S_GPIO_DATA,
            AUDIO_MIC_I2S_GPIO_MCLK, AUDIO_MIC_I2S_GPIO_BCLK, AUDIO_MIC_I2S_GPIO_WS,
            AUDIO_MIC_I2S_GPIO_DIN, AUDIO_CODEC_ES7210_ADDR);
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

DECLARE_BOARD(LilygoTEmbedBoard);
