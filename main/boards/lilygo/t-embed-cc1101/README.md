# LilyGO T-Embed (original, PDM mic + MAX98357A (CC1101 version)) for xiaozhi-esp32

NOT compiled or tested on hardware (the build sandbox cannot reach components.espressif.com).
For the T-Embed CC1101 version.

Features: two round eyes (changes with emotion + blinks), rotary encoder = volume (+/-5, software volume),
encoder push = start/stop talking (during boot: Wi-Fi setup).

## Build (ESP-IDF 5.4+, on your PC)
    git clone https://github.com/78/xiaozhi-esp32.git && cd xiaozhi-esp32
    git apply /path/to/t-embed-kconfig-cmake.patch    # or copy the board folder and apply patch
    python scripts/release.py lilygo-t-embed-cc1101          # builds a merged .bin in releases/
    # or manually:
    idf.py set-target esp32s3 && idf.py menuconfig    # Xiaozhi Assistant -> Board Type -> LILYGO T-Embed CC1101
    idf.py build flash monitor

First boot: connect to the device Wi-Fi hotspot, enter your Wi-Fi, then enter the activation code
shown on screen at xiaozhi.me. No token goes into the code.

## If something is off
- Picture shifted / mirrored / wrong colors: DISPLAY_MIRROR_X/Y, DISPLAY_OFFSET_Y, DISPLAY_INVERT_COLOR in config.h
- Volume goes the wrong way: ENCODER_CLOCKWISE_IS_VOLUME_UP in config.h
- No / quiet mic: AUDIO_CODEC_ES7210_ADDR, input gain in tembed_audio_codec (Read() mixes all 4 ES7210 slots)
- Silence from speaker: check gpio 46 (power) and MAX98357A pins in config.h
