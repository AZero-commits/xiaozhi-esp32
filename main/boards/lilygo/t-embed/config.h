#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

// LilyGO T-Embed (original, ES7210 mic + MAX98357A speaker, NOT the CC1101 version)
// Pins from Xinyuan-LilyGO/T-Embed examples/*/pin_config.h

#define BOARD_POWER_ON_GPIO GPIO_NUM_46   // must be HIGH to power peripherals

#define AUDIO_INPUT_SAMPLE_RATE  16000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

// Speaker: MAX98357A on its own I2S bus
#define AUDIO_SPKR_I2S_GPIO_BCLK GPIO_NUM_7
#define AUDIO_SPKR_I2S_GPIO_LRCLK GPIO_NUM_5
#define AUDIO_SPKR_I2S_GPIO_DATA GPIO_NUM_6

// Microphones: ES7210 ADC (I2C control + I2S data) on a second I2S bus
#define AUDIO_MIC_I2S_GPIO_MCLK GPIO_NUM_48
#define AUDIO_MIC_I2S_GPIO_BCLK GPIO_NUM_47
#define AUDIO_MIC_I2S_GPIO_WS   GPIO_NUM_21
#define AUDIO_MIC_I2S_GPIO_DIN  GPIO_NUM_14
#define AUDIO_CODEC_ES7210_ADDR ES7210_CODEC_DEFAULT_ADDR

// I2C
#define BOARD_I2C_SDA GPIO_NUM_18
#define BOARD_I2C_SCL GPIO_NUM_8

// Rotary encoder (volume) + push button (talk)
#define ENCODER_A_GPIO   GPIO_NUM_2
#define ENCODER_B_GPIO   GPIO_NUM_1
#define ENCODER_BTN_GPIO GPIO_NUM_0
#define VOLUME_STEP 5
// Swap if turning right lowers the volume:
#define ENCODER_CLOCKWISE_IS_VOLUME_UP true

#define BUILTIN_LED_GPIO GPIO_NUM_NC
#define BOOT_BUTTON_GPIO ENCODER_BTN_GPIO

// Display: ST7789 170x320, used landscape (320x170)
#define DISPLAY_MOSI GPIO_NUM_11
#define DISPLAY_SCLK GPIO_NUM_12
#define DISPLAY_CS   GPIO_NUM_10
#define DISPLAY_DC   GPIO_NUM_13
#define DISPLAY_RST  GPIO_NUM_9
#define DISPLAY_BL   GPIO_NUM_15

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
