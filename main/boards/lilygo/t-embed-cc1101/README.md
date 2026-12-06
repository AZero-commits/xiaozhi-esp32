# LilyGO T-Embed CC1101 (PDM mic + MAX98357A) for xiaozhi-esp32

NOT compiled or tested on hardware (the build sandbox has no ESP-IDF). Syntax/types were only checked against stub headers.

## Features
- Two eyes instead of the emoji. Eyes are **black on the light theme and white on the dark theme**
  (they follow the theme automatically, also when you switch it by voice).
- Emotions change the shape of the eyes (smooth transitions + a small "pop"). **No blinking**: springy gaze movement with
  squash & stretch, breathing, tiny jitter and a highlight dot in each eye. All motion is time based (no judder).
- **32Boot** is a separate firmware (folder `32boot/`, factory partition) that starts FIRST: small menu on the left,
  semi-transparent over `boot32.c`, BIOS pixel font (unscii-8). Turn = move, push = select, side button = back.
  Items: Xiaozhi AI / SD card .bin / Reboot / Deep sleep. Auto-start of Xiaozhi after 3 s (any touch stops it).
  SD card: put app images (`xiaozhi.bin`-style, NOT merged-binary) in the root of the card -> 32Boot flashes it into
  the free OTA slot and starts it.
- Encoder turn = volume (+/-5), encoder push = start/stop talking (during boot: Wi-Fi setup).
- **Side button (the second button, not the encoder) = settings menu.**

## Menu
Open/close: side button. Inside the menu:

| Control | Action |
|---|---|
| turn encoder | move up/down; in edit mode change the value |
| push encoder | edit the selected value (push again = done); on Deep sleep / Reboot / Power off: push twice to confirm (within 3 s) |
| side button | close the menu |

Items: **Eyes** (Round, Soft square, Tall oval, Wide oval, Small dots), **Animation** (Off, Breathe, Look around, Alive),
**Eye position** (Up, Center, Down), **Brightness**, **Screen** (Normal / Flipped = rotate 180 deg),
**Deep sleep**, **Reboot**, **Power off**. Settings are saved in NVS (namespace `eyes`). The menu closes itself after 30 s.

## Deep sleep / power off
- **Deep sleep**: LCD, CC1101, LEDs are powered off (`BOARD_PWR_EN` low). Wake up: press the side button or the encoder button.
- **Power off**: tells the BQ25896 charger chip to disconnect the battery ("ship mode"). Wake up: power button / plug in USB.
  If the device is on USB power (or the chip does not answer) it reconnects the battery and goes to deep sleep instead.

## Build (ESP-IDF 5.4+, on your PC)
    git clone https://github.com/78/xiaozhi-esp32.git && cd xiaozhi-esp32
    # copy this folder to main/boards/lilygo/t-embed-cc1101 (+ the Kconfig / CMakeLists changes from the first patch)
    python scripts/release.py lilygo-t-embed-cc1101
    # or manually:
    idf.py set-target esp32s3 && idf.py menuconfig    # Xiaozhi Assistant -> Board Type -> LILYGO T-Embed CC1101
    idf.py build flash monitor

First boot: connect to the device Wi-Fi hotspot, enter your Wi-Fi, then enter the activation code
shown on screen at xiaozhi.me. No token goes into the code.

## If something is off (all in config.h)
- Screen upside down / mirrored: `DISPLAY_MIRROR_X/Y` (or use menu: Screen -> Flipped). Colors wrong: `DISPLAY_INVERT_COLOR`.
- Side button does nothing: `MENU_BTN_GPIO` (GPIO 6 = LilyGO `BOARD_USER_KEY`).
- Wake-up buttons: `WAKEUP_BTN_1_GPIO`, `WAKEUP_BTN_2_GPIO` (must be GPIO 0..21).
- Power off only goes to deep sleep: check `BOARD_I2C_SDA/SCL` and `BQ25896_I2C_ADDR` (look at the log: "BQ25896 not reachable").
- Volume goes the wrong way: `ENCODER_CLOCKWISE_IS_VOLUME_UP`.
- Menu text is English only (the default LVGL font has no Cyrillic).

## 32Boot / flashing
Flash layout (`partitions.csv`): factory = 32Boot, ota_0/ota_1 = Xiaozhi and the SD-card app, `assets`.
CI builds both and merges them: **`releases/t-embed-32boot-full.bin`**, flash once at 0x0
(`esptool.py --chip esp32s3 write_flash 0x0 t-embed-32boot-full.bin`).
How it works: when Xiaozhi starts it wipes `otadata` (see `ArmBoot32()`), so every reset goes through 32Boot again.
A foreign app from the SD card stays the boot app until you hold the **side button for 3 s at power-on**
(bootloader "factory reset" on GPIO 6) - that brings 32Boot back. Your settings (NVS) are not erased.
Look & feel (font, row height, transparency, auto-boot time, encoder steps) = `#define`s on top of `32boot/main/main.c`.
NOT compiled on hardware here. If the display looks wrong change the swap/mirror/offset lines in `init_display()`.
