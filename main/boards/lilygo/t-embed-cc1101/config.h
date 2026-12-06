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
#define DISPLAY_SWAP_XY  true
#define DISPLAY_MIRROR_X true
#define DISPLAY_MIRROR_Y false
#define DISPLAY_INVERT_COLOR true
#define DISPLAY_OFFSET_X 0
#define DISPLAY_OFFSET_Y 35

#define DISPLAY_BACKLIGHT_PIN DISPLAY_BL
#define DISPLAY_BACKLIGHT_OUTPUT_INVERT false

#endif // _BOARD_CONFIG_H_
