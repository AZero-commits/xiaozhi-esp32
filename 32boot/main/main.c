// 32Boot 1.0 - small boot manager for the LilyGO T-Embed CC1101.
// Runs from the "factory" partition, so it is the first thing that starts. Then it starts:
//   * Xiaozhi AI (the OTA slot that holds Xiaozhi), or
//   * a .bin file from the SD card (flashed into the other OTA slot, then started).
// Menu: encoder turn = move, encoder push = select, side button = back.
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#if __has_include("esp_lcd_st7789.h")
#include "esp_lcd_st7789.h"
#endif
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdmmc_cmd.h"

static const char *TAG = "32boot";

// ---------------------------------------------------------------- board (same pins as the Xiaozhi board)
#define PIN_POWER_ON 15
#define PIN_BL       21
#define PIN_SD_CS    13
#define PIN_LORA_CS  12
#define PIN_MOSI     9
#define PIN_MISO     10
#define PIN_SCLK     11
#define PIN_LCD_CS   41
#define PIN_LCD_DC   16
#define PIN_ENC_A    4
#define PIN_ENC_B    5
#define PIN_ENC_BTN  0
#define PIN_SIDE_BTN 6
#define LCD_W        320
#define LCD_H        170
#define LCD_OFFSET_X 0
#define LCD_OFFSET_Y 35
#define SPI_HOST_ID  SPI3_HOST

// ---------------------------------------------------------------- look & feel (change here)
#define MENU_FONT      (&lv_font_unscii_8)   // BIOS-like pixel font. Bigger: lv_font_unscii_16 (and ROW_H 20)
#define TITLE_FONT     (&lv_font_unscii_16)
#define ROW_H          12                    // row height in pixels
#define MAX_ROWS       10
#define PANEL_X        5
#define PANEL_Y        5
#define PANEL_W        150
#define PANEL_H        160
#define PANEL_OPA      LV_OPA_50             // how transparent the menu is (lower = more see-through)
#define BG_IMAGE_OPA   LV_OPA_60
#define AUTOBOOT_MS    3000                  // Xiaozhi starts alone after this time (0 = never)
#define ENC_STEPS      4                     // encoder transitions per click (use 2 if one click skips an entry)
#define ENC_INVERT     0                     // 1 = swap turn direction
#define XIAOZHI_NAME   "xiaozhi"             // project name inside the Xiaozhi .bin
#define MAX_FILES      48
#define FILE_NAME_LEN  64

LV_FONT_DECLARE(lv_font_unscii_8)
LV_FONT_DECLARE(lv_font_unscii_16)
extern const lv_image_dsc_t boot32;

// ---------------------------------------------------------------- state
typedef enum { EV_UP, EV_DOWN, EV_OK, EV_BACK } ev_t;
typedef enum { SCR_MAIN, SCR_SD } scr_t;
enum { M_XIAOZHI, M_SD, M_REBOOT, M_SLEEP, M_COUNT };

static QueueHandle_t g_q;
static scr_t g_scr = SCR_MAIN;
static int g_sel = 0, g_top = 0;
static bool g_auto = false;
static int64_t g_auto_end_us = 0;
static int g_auto_secs = -1;

static lv_display_t *g_disp;
static lv_obj_t *g_panel, *g_title, *g_sep, *g_foot, *g_info, *g_bar;
static lv_obj_t *g_row[MAX_ROWS];

static sdmmc_card_t *g_card;
static char g_files[MAX_FILES][FILE_NAME_LEN];
static int g_nfiles;
static const esp_partition_t *g_xz;  // slot with Xiaozhi (or NULL)

// ---------------------------------------------------------------- partitions
static const esp_partition_t *slot(int i) {
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_MIN + i, NULL);
}

static bool slot_valid(const esp_partition_t *p, bool *is_xz) {
    esp_app_desc_t d;
    if (!p || esp_ota_get_partition_description(p, &d) != ESP_OK) return false;
    if (is_xz) *is_xz = strncmp(d.project_name, XIAOZHI_NAME, sizeof(d.project_name)) == 0;
    return true;
}

static int xz_slot_index(void) {
    // Xiaozhi writes the slot it runs from into NVS "32boot"/"xz" (see ArmBoot32() in the board file).
    uint8_t pref = 255;
    nvs_handle_t h;
    if (nvs_open("32boot", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "xz", &pref);
        nvs_close(h);
    }
    if (pref < 2 && slot_valid(slot(pref), NULL)) return pref;
    for (int i = 0; i < 2; i++) {
        bool xz = false;
        if (slot_valid(slot(i), &xz) && xz) return i;
    }
    return -1;
}

// ---------------------------------------------------------------- SD card
static bool sd_mount(void) {
    if (g_card) return true;
    esp_vfs_fat_mount_config_t mc = {.format_if_mount_failed = false, .max_files = 4, .allocation_unit_size = 0};
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI_HOST_ID;
    host.max_freq_khz = 20000;
    sdspi_device_config_t sc = SDSPI_DEVICE_CONFIG_DEFAULT();
    sc.gpio_cs = PIN_SD_CS;
    sc.host_id = SPI_HOST_ID;
    esp_err_t e = esp_vfs_fat_sdspi_mount("/sdcard", &host, &sc, &mc, &g_card);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "SD mount failed: %s", esp_err_to_name(e));
        g_card = NULL;
        return false;
    }
    return true;
}

static void sd_scan(void) {
    g_nfiles = 0;
    if (!sd_mount()) return;
    DIR *d = opendir("/sdcard");
    if (!d) return;
    struct dirent *en;
    while ((en = readdir(d)) != NULL && g_nfiles < MAX_FILES) {
        size_t n = strlen(en->d_name);
        if (n < 5 || n >= FILE_NAME_LEN || en->d_name[0] == '.') continue;
        if (tolower((unsigned char)en->d_name[n - 4]) != '.' || tolower((unsigned char)en->d_name[n - 3]) != 'b' ||
            tolower((unsigned char)en->d_name[n - 2]) != 'i' || tolower((unsigned char)en->d_name[n - 1]) != 'n')
            continue;
        strcpy(g_files[g_nfiles++], en->d_name);
    }
    closedir(d);
}

// ---------------------------------------------------------------- black screen with a blinking "_" in the corner
#define CURSOR_BLINK_MS 500
static lv_obj_t *splash_create(void) {
    lvgl_port_lock(0);
    lv_obj_t *o = lv_obj_create(lv_layer_top());
    lv_obj_set_size(o, LCD_W, LCD_H);
    lv_obj_set_pos(o, 0, 0);
    lv_obj_set_style_bg_color(o, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *c = lv_label_create(o);
    lv_obj_set_style_text_font(c, &lv_font_unscii_16, 0);
    lv_obj_set_style_text_color(c, lv_color_white(), 0);
    lv_label_set_text(c, "_");
    lv_obj_set_pos(c, 4, 2);  // top-left corner
    lvgl_port_unlock();
    return o;
}

// blink the cursor for `ms` milliseconds (blocking); the cursor is the first child of the splash
static void splash_blink(lv_obj_t *o, int ms) {
    lv_obj_t *c = lv_obj_get_child(o, 0);
    bool on = true;
    for (int t = 0; t < ms; t += CURSOR_BLINK_MS) {
        lvgl_port_lock(0);
        if (on) lv_obj_remove_flag(c, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);
        lvgl_port_unlock();
        on = !on;
        vTaskDelay(pdMS_TO_TICKS(CURSOR_BLINK_MS));
    }
}

static void splash_delete(lv_obj_t *o) {
    lvgl_port_lock(0);
    lv_obj_delete(o);
    lvgl_port_unlock();
}

// ---------------------------------------------------------------- UI helpers
static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *f, lv_color_t c) {
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, c, 0);
    lv_label_set_text(l, "");
    return l;
}

static void build_ui(void) {
    lvgl_port_lock(0);
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *img = lv_image_create(scr);
    lv_image_set_src(img, &boot32);
    lv_obj_set_pos(img, 0, 0);
    lv_obj_set_style_image_opa(img, BG_IMAGE_OPA, 0);

    g_panel = lv_obj_create(scr);
    lv_obj_set_pos(g_panel, PANEL_X, PANEL_Y);
    lv_obj_set_size(g_panel, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(g_panel, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(g_panel, PANEL_OPA, 0);
    lv_obj_set_style_border_color(g_panel, lv_color_hex(0xC8C8C8), 0);
    lv_obj_set_style_border_opa(g_panel, LV_OPA_60, 0);
    lv_obj_set_style_border_width(g_panel, 1, 0);
    lv_obj_set_style_radius(g_panel, 0, 0);
    lv_obj_set_style_pad_all(g_panel, 0, 0);
    lv_obj_set_style_shadow_width(g_panel, 0, 0);
    lv_obj_remove_flag(g_panel, LV_OBJ_FLAG_SCROLLABLE);

    g_title = make_label(g_panel, TITLE_FONT, lv_color_white());
    lv_label_set_text(g_title, "32Boot");
    lv_obj_set_pos(g_title, 6, 3);

    g_sep = lv_obj_create(g_panel);
    lv_obj_set_size(g_sep, PANEL_W - 12, 1);
    lv_obj_set_pos(g_sep, 5, 22);
    lv_obj_set_style_bg_color(g_sep, lv_color_hex(0xC8C8C8), 0);
    lv_obj_set_style_bg_opa(g_sep, LV_OPA_70, 0);
    lv_obj_set_style_border_width(g_sep, 0, 0);
    lv_obj_set_style_radius(g_sep, 0, 0);

    for (int i = 0; i < MAX_ROWS; i++) {
        lv_obj_t *l = make_label(g_panel, MENU_FONT, lv_color_hex(0xE6E6E6));
        lv_obj_set_size(l, PANEL_W - 12, ROW_H);
        lv_obj_set_pos(l, 5, 27 + i * ROW_H);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        lv_obj_set_style_pad_left(l, 3, 0);
        lv_obj_set_style_pad_top(l, (ROW_H - 8) / 2, 0);
        lv_obj_set_style_bg_color(l, lv_color_hex(0xE6E6E6), 0);
        g_row[i] = l;
    }

    g_bar = lv_bar_create(g_panel);
    lv_obj_set_size(g_bar, PANEL_W - 16, 8);
    lv_obj_set_pos(g_bar, 8, 27 + 3 * ROW_H + 6);
    lv_bar_set_range(g_bar, 0, 100);
    lv_obj_set_style_radius(g_bar, 0, 0);
    lv_obj_set_style_radius(g_bar, 0, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(g_bar, lv_color_hex(0x404040), 0);
    lv_obj_set_style_bg_color(g_bar, lv_color_hex(0xE6E6E6), LV_PART_INDICATOR);
    lv_obj_add_flag(g_bar, LV_OBJ_FLAG_HIDDEN);

    g_foot = make_label(g_panel, MENU_FONT, lv_color_hex(0xB4C8FF));
    lv_obj_set_size(g_foot, PANEL_W - 12, 10);
    lv_obj_set_pos(g_foot, 6, PANEL_H - 14);
    lv_label_set_long_mode(g_foot, LV_LABEL_LONG_CLIP);

    g_info = make_label(scr, MENU_FONT, lv_color_hex(0xDDE6FF));
    lv_obj_set_style_bg_color(g_info, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(g_info, LV_OPA_60, 0);
    lv_obj_set_style_pad_all(g_info, 2, 0);
    lv_obj_align(g_info, LV_ALIGN_BOTTOM_RIGHT, -4, -4);
    lvgl_port_unlock();
}

static void set_row(int i, const char *text, bool sel, bool dim) {
    lv_obj_t *l = g_row[i];
    lv_label_set_text(l, text);
    lv_obj_set_style_bg_opa(l, sel ? LV_OPA_90 : LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(l, sel ? lv_color_black() : (dim ? lv_color_hex(0x808080) : lv_color_hex(0xE6E6E6)), 0);
}

static void set_info(void) {
    lv_label_set_text_fmt(g_info, "SD: %s   Xiaozhi: %s", g_card ? "ok" : "none", g_xz ? "ready" : "missing");
}

static void render(void) {
    char buf[FILE_NAME_LEN + 8];
    lvgl_port_lock(0);
    lv_obj_add_flag(g_bar, LV_OBJ_FLAG_HIDDEN);
    if (g_scr == SCR_MAIN) {
        lv_label_set_text(g_title, "32Boot");
        for (int i = 0; i < MAX_ROWS; i++) {
            if (i >= M_COUNT) { set_row(i, "", false, false); continue; }
            switch (i) {
                case M_XIAOZHI: set_row(i, "Xiaozhi AI", g_sel == i, g_xz == NULL); break;
                case M_SD:
                    snprintf(buf, sizeof(buf), g_card ? "SD card .bin (%d)" : "SD card .bin", g_nfiles);
                    set_row(i, buf, g_sel == i, false);
                    break;
                case M_REBOOT: set_row(i, "Reboot", g_sel == i, false); break;
                case M_SLEEP: set_row(i, "Deep sleep", g_sel == i, false); break;
            }
        }
        if (g_auto) {
            lv_label_set_text_fmt(g_foot, "Auto boot in %ds", g_auto_secs < 0 ? 0 : g_auto_secs);
        } else {
            lv_label_set_text(g_foot, "Turn:move Push:OK");
        }
    } else {
        lv_label_set_text(g_title, "SD card");
        const int total = g_nfiles + 1;  // + Back
        if (g_sel < g_top) g_top = g_sel;
        if (g_sel >= g_top + MAX_ROWS) g_top = g_sel - MAX_ROWS + 1;
        for (int i = 0; i < MAX_ROWS; i++) {
            int idx = g_top + i;
            if (idx >= total) { set_row(i, "", false, false); continue; }
            if (idx == 0) set_row(i, "<- Back", g_sel == idx, false);
            else set_row(i, g_files[idx - 1], g_sel == idx, false);
        }
        lv_label_set_text(g_foot, g_nfiles ? "Push: flash + boot" : "No .bin files");
    }
    set_info();
    lvgl_port_unlock();
}

static void show_msg(const char *l0, const char *l1, const char *foot, int percent) {
    lvgl_port_lock(0);
    for (int i = 0; i < MAX_ROWS; i++) set_row(i, i == 0 ? l0 : (i == 1 ? l1 : ""), false, false);
    lv_label_set_text(g_foot, foot);
    if (percent >= 0) {
        lv_obj_remove_flag(g_bar, LV_OBJ_FLAG_HIDDEN);
        lv_bar_set_value(g_bar, percent, LV_ANIM_OFF);
    } else {
        lv_obj_add_flag(g_bar, LV_OBJ_FLAG_HIDDEN);
    }
    lvgl_port_unlock();
}

// ---------------------------------------------------------------- actions
static void boot_slot(const esp_partition_t *p) {
    if (esp_ota_set_boot_partition(p) != ESP_OK) {
        show_msg("Boot failed", "", "", -1);
        vTaskDelay(pdMS_TO_TICKS(1500));
        return;
    }
    lv_obj_t *sp = splash_create();
    splash_blink(sp, 1000);
    esp_restart();
}

static const char *flash_file(const char *name) {
    int xi = xz_slot_index();
    const esp_partition_t *target = slot(xi == 0 ? 1 : (xi == 1 ? 0 : 1));
    if (!target) return "No OTA slot";

    char path[FILE_NAME_LEN + 16];
    snprintf(path, sizeof(path), "/sdcard/%s", name);
    FILE *f = fopen(path, "rb");
    if (!f) return "Cannot open file";
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 4096) { fclose(f); return "File too small"; }
    if ((uint32_t)size > target->size) { fclose(f); return "File too big"; }
    int magic = fgetc(f);
    fseek(f, 0, SEEK_SET);
    if (magic != 0xE9) { fclose(f); return "Not an ESP image"; }

    esp_ota_handle_t h;
    if (esp_ota_begin(target, size, &h) != ESP_OK) { fclose(f); return "OTA begin failed"; }
    static uint8_t buf[4096];
    long done = 0;
    int last = -1;
    const char *err = NULL;
    while (done < size) {
        size_t n = fread(buf, 1, sizeof(buf), f);
        if (n == 0) { err = "Read error"; break; }
        if (esp_ota_write(h, buf, n) != ESP_OK) { err = "Flash write error"; break; }
        done += n;
        int pct = (int)(done * 100 / size);
        if (pct != last) {
            last = pct;
            char t[24];
            snprintf(t, sizeof(t), "%d%%", pct);
            show_msg("Flashing...", t, "Do not power off", pct);
        }
    }
    fclose(f);
    if (err) { esp_ota_abort(h); return err; }
    if (esp_ota_end(h) != ESP_OK) return "Image check failed";
    if (!slot_valid(target, NULL)) return "Not an app .bin";
    boot_slot(target);
    return "Boot failed";
}

static void deep_sleep(void) {
    show_msg("Deep sleep", "", "", -1);
    vTaskDelay(pdMS_TO_TICKS(300));
    gpio_set_level(PIN_BL, 0);
    for (int i = 0; i < 150; i++) {  // wait until the buttons are released
        if (gpio_get_level(PIN_ENC_BTN) && gpio_get_level(PIN_SIDE_BTN)) break;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    const gpio_num_t off[] = {PIN_BL, PIN_SD_CS, PIN_LORA_CS, PIN_POWER_ON};
    for (int i = 0; i < 4; i++) {
        gpio_reset_pin(off[i]);
        gpio_set_direction(off[i], GPIO_MODE_OUTPUT);
        gpio_set_level(off[i], 0);
        gpio_hold_en(off[i]);
    }
    gpio_deep_sleep_hold_en();
    const gpio_num_t wake[] = {PIN_SIDE_BTN, PIN_ENC_BTN};
    for (int i = 0; i < 2; i++) {
        rtc_gpio_init(wake[i]);
        rtc_gpio_set_direction(wake[i], RTC_GPIO_MODE_INPUT_ONLY);
        rtc_gpio_pulldown_dis(wake[i]);
        rtc_gpio_pullup_en(wake[i]);
    }
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    esp_sleep_enable_ext0_wakeup(PIN_SIDE_BTN, 0);
    esp_sleep_enable_ext1_wakeup_io(1ULL << PIN_ENC_BTN, (esp_sleep_ext1_wakeup_mode_t)0);
    esp_deep_sleep_start();
}

static void stop_auto(void) {
    if (g_auto) {
        g_auto = false;
        render();
    }
}

static void handle_ok(void) {
    if (g_scr == SCR_MAIN) {
        switch (g_sel) {
            case M_XIAOZHI:
                if (g_xz) boot_slot(g_xz);
                else {
                    show_msg("No Xiaozhi image", "Flash the full", "firmware again", -1);
                    vTaskDelay(pdMS_TO_TICKS(2000));
                    render();
                }
                break;
            case M_SD:
                sd_scan();
                g_scr = SCR_SD;
                g_sel = 0;
                g_top = 0;
                render();
                break;
            case M_REBOOT: esp_restart(); break;
            case M_SLEEP: deep_sleep(); break;
        }
    } else {
        if (g_sel == 0) {
            g_scr = SCR_MAIN;
            g_sel = M_SD;
            render();
        } else {
            const char *err = flash_file(g_files[g_sel - 1]);
            show_msg("Error", err, "", -1);
            vTaskDelay(pdMS_TO_TICKS(2500));
            render();
        }
    }
}

static void ui_task(void *arg) {
    ev_t ev;
    while (1) {
        if (xQueueReceive(g_q, &ev, pdMS_TO_TICKS(100)) == pdTRUE) {
            stop_auto();
            int count = (g_scr == SCR_MAIN) ? M_COUNT : g_nfiles + 1;
            if (ev == EV_DOWN) { g_sel = (g_sel + 1) % count; render(); }
            else if (ev == EV_UP) { g_sel = (g_sel + count - 1) % count; render(); }
            else if (ev == EV_OK) handle_ok();
            else if (ev == EV_BACK && g_scr == SCR_SD) { g_scr = SCR_MAIN; g_sel = M_SD; render(); }
        } else if (g_auto) {
            int64_t left = g_auto_end_us - esp_timer_get_time();
            if (left <= 0) {
                g_auto = false;
                boot_slot(g_xz);
            } else {
                int secs = (int)((left + 999999) / 1000000);
                if (secs != g_auto_secs) {
                    g_auto_secs = secs;
                    render();
                }
            }
        }
    }
}

// ---------------------------------------------------------------- input (encoder + 2 buttons, polled)
static void input_task(void *arg) {
    const int pins[] = {PIN_ENC_A, PIN_ENC_B, PIN_ENC_BTN, PIN_SIDE_BTN};
    gpio_config_t io = {.mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    for (int i = 0; i < 4; i++) {
        io.pin_bit_mask = 1ULL << pins[i];
        gpio_config(&io);
    }
    static const int8_t tbl[16] = {0, -1, 1, 0, 1, 0, 0, -1, -1, 0, 0, 1, 0, 1, -1, 0};
    uint8_t prev = (gpio_get_level(PIN_ENC_A) << 1) | gpio_get_level(PIN_ENC_B);
    int acc = 0;
    int btn_cnt[2] = {0, 0};
    bool btn_down[2] = {false, false};
    const int bp[2] = {PIN_ENC_BTN, PIN_SIDE_BTN};
    const ev_t be[2] = {EV_OK, EV_BACK};
    while (1) {
        uint8_t cur = (gpio_get_level(PIN_ENC_A) << 1) | gpio_get_level(PIN_ENC_B);
        acc += tbl[(prev << 2) | cur];
        prev = cur;
        if (acc >= ENC_STEPS || acc <= -ENC_STEPS) {
            bool fwd = acc > 0;
            acc = 0;
            if (ENC_INVERT) fwd = !fwd;
            ev_t e = fwd ? EV_DOWN : EV_UP;
            xQueueSend(g_q, &e, 0);
        }
        for (int i = 0; i < 2; i++) {
            bool low = gpio_get_level(bp[i]) == 0;
            if (low != btn_down[i]) {
                if (++btn_cnt[i] >= 25) {  // 25 ms debounce
                    btn_down[i] = low;
                    btn_cnt[i] = 0;
                    if (low) xQueueSend(g_q, &be[i], 0);
                }
            } else {
                btn_cnt[i] = 0;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

// ---------------------------------------------------------------- init
static void init_board(void) {
    gpio_config_t o = {.mode = GPIO_MODE_OUTPUT,
                       .pin_bit_mask = (1ULL << PIN_POWER_ON) | (1ULL << PIN_SD_CS) | (1ULL << PIN_LORA_CS) | (1ULL << PIN_BL)};
    gpio_config(&o);
    gpio_set_level(PIN_POWER_ON, 1);
    gpio_set_level(PIN_SD_CS, 1);
    gpio_set_level(PIN_LORA_CS, 1);
    gpio_set_level(PIN_BL, 0);
    gpio_deep_sleep_hold_dis();
    gpio_hold_dis(PIN_POWER_ON);
    gpio_hold_dis(PIN_SD_CS);
    gpio_hold_dis(PIN_LORA_CS);
    gpio_hold_dis(PIN_BL);
    vTaskDelay(pdMS_TO_TICKS(50));
}

static void init_display(void) {
    spi_bus_config_t bus = {.mosi_io_num = PIN_MOSI, .miso_io_num = PIN_MISO, .sclk_io_num = PIN_SCLK,
                            .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = LCD_W * 40 * 2};
    ESP_ERROR_CHECK(spi_bus_initialize(SPI_HOST_ID, &bus, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_io_spi_config_t ic = {.cs_gpio_num = PIN_LCD_CS, .dc_gpio_num = PIN_LCD_DC, .spi_mode = 0,
                                        .pclk_hz = 40 * 1000 * 1000, .trans_queue_depth = 10,
                                        .lcd_cmd_bits = 8, .lcd_param_bits = 8};
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI_HOST_ID, &ic, &io));

    esp_lcd_panel_handle_t panel = NULL;
    esp_lcd_panel_dev_config_t pc = {.reset_gpio_num = -1, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB, .bits_per_pixel = 16};
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io, &pc, &panel));
    esp_lcd_panel_reset(panel);
    esp_lcd_panel_init(panel);
    esp_lcd_panel_invert_color(panel, true);
    esp_lcd_panel_swap_xy(panel, true);
    esp_lcd_panel_mirror(panel, false, true);  // same as the Xiaozhi board (DISPLAY_MIRROR_Y)

    const lvgl_port_cfg_t lc = ESP_LVGL_PORT_INIT_CONFIG();
    ESP_ERROR_CHECK(lvgl_port_init(&lc));
    const lvgl_port_display_cfg_t dc = {
        .io_handle = io, .panel_handle = panel, .buffer_size = LCD_W * 30, .double_buffer = true,
        .hres = LCD_W, .vres = LCD_H, .monochrome = false,
        .rotation = {.swap_xy = true, .mirror_x = false, .mirror_y = true},
        .flags = {.buff_dma = true, .swap_bytes = true},
    };
    g_disp = lvgl_port_add_disp(&dc);
    lv_display_set_offset(g_disp, LCD_OFFSET_X, LCD_OFFSET_Y);
    esp_lcd_panel_disp_on_off(panel, true);
}

void app_main(void) {
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    init_board();
    init_display();
    lv_obj_t *sp = splash_create();
    gpio_set_level(PIN_BL, 1);
    build_ui();

    int xi = xz_slot_index();
    g_xz = xi >= 0 ? slot(xi) : NULL;
    g_sel = g_xz ? M_XIAOZHI : M_SD;
    if (sd_mount()) sd_scan();
    if (AUTOBOOT_MS > 0 && g_xz) {
        g_auto = true;
        g_auto_end_us = esp_timer_get_time() + (int64_t)AUTOBOOT_MS * 1000;
        g_auto_secs = (AUTOBOOT_MS + 999) / 1000;
    }
    render();
    splash_blink(sp, 1500);  // black screen + blinking _ on power-on, then the menu
    splash_delete(sp);
    if (g_auto) g_auto_end_us = esp_timer_get_time() + (int64_t)AUTOBOOT_MS * 1000;

    g_q = xQueueCreate(16, sizeof(ev_t));
    xTaskCreate(input_task, "input", 3072, NULL, 5, NULL);
    xTaskCreate(ui_task, "ui", 6144, NULL, 4, NULL);
}
