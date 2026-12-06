#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

// LilyGO T-Embed CC1101 (PN532/CC1101 version): PDM microphone + MAX98357A speaker.
// Pins from Xinyuan-LilyGO/T-Embed-CC1101 examples/utilities.h

#define BOARD_POWER_ON_GPIO GPIO_NUM_15   // BOARD_PWR_EN, must be HIGH (powers LCD/CC1101/LEDs)

#define AUDIO_INPUT_SAMPLE_RATE  32000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

// Speaker: MAX98357A (I2S)
#define AUDIO_SPKR_I2S_GPIO_BCLK  GPIO_NUM_46
#define AUDIO_SPKR_I2S_GPIO_LRCLK GPIO_NUM_40
#define AUDIO_SPKR_I2S_GPIO_DATA  GPIO_NUM_7

// Microphone: PDM MEMS
#define AUDIO_MIC_PDM_GPIO_CLK  GPIO_NUM_39
#define AUDIO_MIC_PDM_GPIO_DATA GPIO_NUM_42

// Rotary encoder (volume) + push button (talk)
#define ENCODER_A_GPIO   GPIO_NUM_4
#define ENCODER_B_GPIO   GPIO_NUM_5
#define ENCODER_BTN_GPIO GPIO_NUM_0
#define VOLUME_STEP 5
// Swap if turning right lowers the volume:
#define ENCODER_CLOCKWISE_IS_VOLUME_UP true

// Second (side) button of the T-Embed: opens / closes the settings menu.
// LilyGO calls it BOARD_USER_KEY (GPIO 6). If the menu does not react, check this pin.
#define MENU_BTN_GPIO GPIO_NUM_6

// Deep sleep: the device wakes up when ANY of these buttons is pressed (active low).
// Both pins must be RTC-capable (GPIO 0..21 on ESP32-S3).
#define WAKEUP_BTN_1_GPIO MENU_BTN_GPIO
#define WAKEUP_BTN_2_GPIO ENCODER_BTN_GPIO

// Power management chip BQ25896 (used for a real "Power off" = ship mode).
// If the I2C pins are wrong the code tries them swapped; if the chip does not answer,
// "Power off" falls back to deep sleep.
#define BOARD_I2C_SDA GPIO_NUM_8
#define BOARD_I2C_SCL GPIO_NUM_18
#define BQ25896_I2C_ADDR 0x6B

// Other devices on the shared SPI bus: keep their chip selects HIGH so they don't talk
#define BOARD_SD_CS_GPIO   GPIO_NUM_13
#define BOARD_LORA_CS_GPIO GPIO_NUM_12

#define BUILTIN_LED_GPIO GPIO_NUM_NC
#define BOOT_BUTTON_GPIO ENCODER_BTN_GPIO

// Display: ST7789 170x320, used landscape (320x170), shared SPI bus
#define DISPLAY_MOSI GPIO_NUM_9
#define DISPLAY_SCLK GPIO_NUM_11
#define DISPLAY_CS   GPIO_NUM_41
#define DISPLAY_DC   GPIO_NUM_16
#define DISPLAY_RST  GPIO_NUM_NC
#define DISPLAY_BL   GPIO_NUM_21

#define DISPLAY_WIDTH    320
#define DISPLAY_HEIGHT   170
// Default orientation (rotated 180 deg compared to the first version, which was upside down).
// In the menu: Screen -> Flipped turns it 180 deg again (saved in NVS).
#define DISPLAY_SWAP_XY  true
#define DISPLAY_MIRROR_X false
#define DISPLAY_MIRROR_Y true
#define DISPLAY_INVERT_COLOR true
#define DISPLAY_OFFSET_X 0
#define DISPLAY_OFFSET_Y 35

#define DISPLAY_BACKLIGHT_PIN DISPLAY_BL
#define DISPLAY_BACKLIGHT_OUTPUT_INVERT false

#endif // _BOARD_CONFIG_H_
