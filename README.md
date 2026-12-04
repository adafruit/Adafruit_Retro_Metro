<!--
SPDX-FileCopyrightText: 2026 John Park for Adafruit Industries
SPDX-License-Identifier: MIT
-->

# Retro_Metro

A multi-system retro game console with an EmulationStation-style launcher, for the [Adafruit Metro ESP32-P4 Hydra](https://www.adafruit.com/product/6536), in Arduino.

Games come from a microSD card laid out like RetroPie's, with box art, screenshots and game details, which the console can also scrape over [Wi-Fi](#wi-fi) (it needs a firmware update on the Wi-Fi chip). USB gamepads plug into the USB-A port. The launcher has themes, favorites, sorting, folders, save states, bezels around the game, and a web page for copying files to the card from a computer.

**Systems:** NES, Super Nintendo, Game Boy, Game Boy Color, Sega Genesis / Mega Drive, Master System, Game Gear, PC Engine / TurboGrafx-16, Atari 2600, and six arcade games (Pac-Man, Ms. Pac-Man, Galaga, Donkey Kong, BurgerTime, Space Invaders) from MAME ROM sets.

## Hardware

- Adafruit Metro ESP32-P4 Hydra
- A display: a Raspberry Pi Touch Display 2 on the DSI connector, or an HDMI monitor through the LT8912B DSI-to-HDMI adapter (found at start, no setting)
- A microSD card (FAT32)
- USB gamepads: DualShock 4, Xbox-style (XInput, including 8BitDo's 2.4 GHz receivers in X mode), Retro-Bit and many generic USB pads
- Sound: a MAX98357 I2S amplifier and speaker on D2/D3/D4, or the HDMI monitor's speakers

## Installing

Three ways, from simplest:

| | You need | Speed |
|---|---|---|
| [Flash the release](#flash-the-release) | Chrome or Firefox | Full |
| [Build with arduino-cli or the Arduino IDE](#build-it) | esp32 4.0.0 | SNES, Genesis and PC Engine below full speed |
| [Build the fast way](#build-it-the-fast-way) | arduino-cli, esp32 3.3.11 and the board files here | Full |

Why two speeds: esp32 4.0.0's prebuilt libraries give the P4 half the L2 cache 3.3.11's had, and the emulators run up to 45% slower on it ([DEVNOTES #80 and #83](extras/DEVNOTES.md)). The release is built on 3.3.11.

### Flash the release

Want Wi-Fi? On a new Metro, set it up first: see [Wi-Fi](#wi-fi). It's quicker before Retro Metro is on.

1. Download `RetroMetro-<version>.bin` from the [Releases](https://github.com/adafruit/Adafruit_Retro_Metro/releases) page.
2. Plug the Metro into your computer by its USB-C port, with a data cable.
3. Put it in its ROM bootloader: hold **BOOT**, press and release **RESET**, then let go of BOOT. No drive appears; that's normal.
4. Open [Adafruit WebSerial ESPTool](https://adafruit.github.io/Adafruit_WebSerial_ESPTool/) in Chrome or Firefox, click **Connect** and pick the Metro's port.
5. Choose the `.bin` file, leave its offset at **0**, and click **Program** (about 30 seconds). You don't need to Erase first.
6. When it's done, click **Disconnect** and press **RESET**. Clicking Disconnect may log `Error: Failed to execute 'close' on 'SerialPort': The port is already closed.` That's harmless. Then set up [the SD card](#the-sd-card).

This replaces the TinyUF2 bootloader the Metro ships with (the firmware is too big for it). The guide's [Factory Reset](https://learn.adafruit.com/adafruit-metro-esp32-p4-hydra/factory-reset) page puts it back.

The release is for the Metro ESP32-P4 Hydra boards so far, whose chips are older than revision 3.00.

### Build it

1. Set up the Arduino IDE for the Metro: [Arduino IDE Setup](https://learn.adafruit.com/adafruit-metro-esp32-p4-hydra/arduino-ide-setup) in the board's guide. You need **esp32 by Espressif 4.0.0 or later** from the Boards Manager, which includes the Metro.
2. Install this library: download it from GitHub (Code > Download ZIP) and add it with Sketch > Include Library > Add .ZIP Library, or `git clone` it into your Arduino `libraries/` folder.
3. From the Library Manager, install **lvgl 9.6.0** and **Adafruit LT8912B** (1.1.0 or later).
4. Open `File > Examples > Retro Metro > RetroMetro` and choose these settings:
   - **Board:** Adafruit Metro ESP32-P4
   - **Partition Scheme:** Default (6.25MB APP/3.43MB SPIFFS). The firmware is about 4.7 MB, too big for the board's default TinyUF2 scheme (4 MB). This replaces the TinyUF2 bootloader (see the guide to put it back).
   - **Chip Variant:** Before v3.00
   - **PSRAM:** Enabled
   - **USB Mode:** Hardware CDC and JTAG (USB-C)
5. Upload. The first build takes several minutes (the emulators and LVGL); later ones are quicker.
6. **Press the Metro's RESET button after the upload finishes.** Until you do, the board waits in its bootloader and the screen stays dark.
7. Open Serial Monitor at 115200 for the log, then set up [the SD card](#the-sd-card).

LVGL is configured by the sketch's `build_opt.h`, so there's no `lv_conf.h` to copy. `examples/SelfTest/` has one sketch per part (display, card, gamepads, sound, Wi-Fi, each emulator) for checking hardware.

With arduino-cli, the sketch's [build profile](examples/RetroMetro/sketch.yaml) has the core, board settings and libraries, at the versions we test with, and downloads them the first time:

```sh
git clone https://github.com/adafruit/Adafruit_Retro_Metro.git
cd Adafruit_Retro_Metro
arduino-cli compile --profile metro_p4 examples/RetroMetro
arduino-cli upload --profile metro_p4 -p <port> examples/RetroMetro
```

### Build it the fast way

The `metro_p4_fast` profile builds on esp32 3.3.11, which runs the emulators at full speed. 3.3.11 is older than the Metro's board definition, so this repository carries it in [`extras/board_support/`](extras/board_support). arduino-cli keeps a profile's core in a folder of its own, so this leaves an Arduino IDE install of 4.0.0 alone.

```sh
arduino-cli compile --profile metro_p4_fast examples/RetroMetro   # downloads 3.3.11, then stops: "board not found"
extras/board_support/install.sh                                    # adds the Metro to that 3.3.11
arduino-cli compile --profile metro_p4_fast examples/RetroMetro
arduino-cli upload --profile metro_p4_fast -p <port> examples/RetroMetro
```

Press RESET after the upload. `extras/tools/release_bin.sh` builds the release `.bin` this way.

## The SD card

See [`extras/SD_CARD_LAYOUT.md`](extras/SD_CARD_LAYOUT.md): one folder per system under `/roms` (`nes`, `snes`, `gb`, `megadrive`, `arcade`, ...) with RetroPie's names and `gamelist.xml`, so RetroPie and Skyscraper folders copy straight over. The console keeps its settings, saves and a cache in `/retro_metro`.

After adding games, art, themes or bezels, **prepare the card on a computer**. It converts pictures in seconds that the board would convert slowly, or not at all:

```sh
extras/tools/launcher_host/build.sh
extras/tools/launcher_host/launcher_host /Volumes/<card> --prepare
```

`launcher_host` is also a preview of the console on a computer (macOS, SDL2): the same launcher and emulators, played with the keyboard or a gamepad.

## Wi-Fi

Wi-Fi is optional: the scraper, the clock and the web file manager use it, and the games don't. It needs Adafruit's AirLift firmware ([nina-fw](https://github.com/adafruit/nina-fw)) on the Metro's ESP32-C6, the chip that does the Wi-Fi. The C6 comes with Espressif's ESP-Hosted firmware instead, which would take about 140 KB of the P4's internal memory the console needs ([DEVNOTES #70](extras/DEVNOTES.md)). Until the C6 has AirLift, Network settings shows **Wi-Fi didn't start** under Status.

You put AirLift on the C6 once, in three steps: load a programmer onto the P4 that connects the C6 to USB, write AirLift to the C6 through it, then flash Retro Metro.

**On a new Metro, do this before flashing Retro Metro.** The board still has its TinyUF2 bootloader, so the programmer goes on by drag and drop, and you flash Retro Metro once, at the end. It all works after Retro Metro is on too: the programmer is flashed like the console instead.

**What you need**

| File | From | For |
|---|---|---|
| `NINA_ADAFRUIT-metro_p4_c6-<version>.bin` | [nina-fw Releases](https://github.com/adafruit/nina-fw/releases) (the first release with it is the one after 3.3.0) | the C6 |
| `C6_Programmer_MetroP4.UF2` | the board guide's [Update ESP32-C6 Wireless Coprocessor](https://learn.adafruit.com/adafruit-metro-esp32-p4-hydra/update-esp32-c6-wireless-coprocessor) page | the P4, new Metro |
| `C6Programmer_MetroP4.bin` | this project's [Releases](https://github.com/adafruit/Adafruit_Retro_Metro/releases) | the P4, Retro Metro already on it |
| `RetroMetro-<version>.bin` | this project's [Releases](https://github.com/adafruit/Adafruit_Retro_Metro/releases) | the P4 |

Plug the Metro into your computer by its USB-C port with a data cable, and unplug other USB serial devices, so the Metro's port is easy to pick. The programmer is [Adafruit's sketch](extras/c6_programmer) for this; the UF2 and the `.bin` are the same program.

**1. Load the C6 programmer onto the P4.**

- **A new Metro:** press **RESET**, wait for the RGB LED to turn purple, then press **BOOT**. A drive named **METROP4BOOT** appears. Copy `C6_Programmer_MetroP4.UF2` to it; the Metro restarts into the programmer. The drive goes away when it does, and macOS may say the copy couldn't be completed (error -36). That's normal, and so is the RGB LED staying lit (yellow, say): the programmer leaves it as the bootloader set it.
- **Retro Metro already on it:** flash `C6Programmer_MetroP4.bin` as in [Flash the release](#flash-the-release), steps 3 to 6.

**2. Write AirLift to the C6.** With the programmer running, don't press BOOT or RESET: the programmer puts the C6 in its bootloader when the flashing starts. Open [Adafruit WebSerial ESPTool](https://adafruit.github.io/Adafruit_WebSerial_ESPTool/) in Chrome or Firefox:

1. Turn on **No reset for Passthrough updates**.
2. Click **Connect** and pick the Metro's port. It should say it's connected to an **ESP32-C6**. If it finds the ESP32-P4 instead, the programmer isn't running.
3. Choose the `NINA_ADAFRUIT-metro_p4_c6` file, leave its offset at **0x0**, and click **Program**. The programmer runs at 115200 baud, so this takes about 90 seconds.
   When it's done, the log ends with `To run the new firmware, please reset your device.` You don't need that reset yet: flashing Retro Metro next does one.
4. Click **Disconnect**, and turn **No reset for Passthrough updates** off again. The log may then show `Error: Failed to execute 'close' on 'SerialPort': The port is already closed.` That's harmless.

Or with [esptool](https://docs.espressif.com/projects/esptool/) on the command line (`pip3 install esptool`):

```sh
esptool --chip esp32c6 --port <port> -b 115200 --before no-reset --after no-reset write-flash 0x0 NINA_ADAFRUIT-metro_p4_c6-<version>.bin
```

**3. Flash Retro Metro** as in [Flash the release](#flash-the-release) (or upload the sketch if you build it). Reload the WebSerial ESPTool page first: after the C6 it can hold on to the old connection, and then won't connect to the P4. The reload clears its log, which then shows `ESP Web Flasher loaded.` Then turn Wi-Fi on in Network settings and choose your network. Status should go to **Connected**, and the console joins it by itself at every start.

The C6's ESP-Hosted firmware is what CircuitPython's own `wifi` module and Arduino's `WiFi` library use. To put it back, do steps 1 and 2 with `c6_hosted_2.12.11_full.bin` from the guide's C6 page.

## Themes

The launcher has a built-in look. More themes go in `/themes` on the card; pick one under START > User interface settings > Theme.

- **Desk of Ladyada** is included, in [`extras/themes/`](extras/themes). Copy its folder to `/themes/` on the card. It has an animated splash, a panning city and a mascot.
- **EmulationStation and Batocera themes** (Carbon, Pixel, Art Book Next, ...) convert with `extras/tools/theme_convert.py`. See [Themes](extras/SD_CARD_LAYOUT.md#themes) in `SD_CARD_LAYOUT.md`.
- **Making your own:** [`extras/THEMES.md`](extras/THEMES.md) covers every file and setting, and how to keep a theme fast on the board.

## Bezels

Artwork around the game, in Batocera's "decorations" layout, in `/bezels` on the card. None are included. Batocera sets copy straight over, and [The Bezel Project](https://github.com/thebezelproject)'s RetroPie packs convert with `extras/tools/bezel_convert.py`, which picks the bezels for the games on your card. See [Bezels](extras/SD_CARD_LAYOUT.md#bezels) in `SD_CARD_LAYOUT.md`.

## Layout

```
src/Retro_Metro.h              umbrella header; every sketch includes it first
src/hal/                       board-agnostic contracts (display, storage, input, audio, network)
src/boards/metro_p4/           the Metro ESP32-P4's implementation
src/machines/<system>/         each system; core/ holds its vendored emulator (see its VENDORED.md)
src/cpu/                       CPU cores for the arcade machines
src/launcher/                  the launcher (LVGL)
src/catalog/ src/net/ ...      the card scan, Wi-Fi, scraper, web page, settings
examples/RetroMetro/           the console
examples/SelfTest/             one sketch per part
extras/tools/                  computer tools: preview, card preparation, theme and bezel converters, release_bin.sh
extras/board_support/          the Metro's board files for esp32 3.3.11 (the fast build)
extras/c6_programmer/          Adafruit's C6 programmer, built for the release (Wi-Fi setup)
extras/themes/                 themes to copy to the card
extras/DEVNOTES.md             numbered notes on what we found and why things are the way they are
retro_metro_plan.md            the plan: what's done and what's next
```

## Licenses

The library's own code is MIT. Licensing is per file, recorded with [REUSE](https://reuse.software) in [`REUSE.toml`](REUSE.toml) and file headers, with the license texts in [`LICENSES/`](LICENSES). The exceptions:

- **The emulators keep their own licenses.** NES (nofrendo), Game Boy (gnuboy), PC Engine (PCE-GO) and Atari 2600 (Stella): GPL-2.0-only. Master System / Game Gear (SMS Plus): GPL-2.0-or-later, with an MIT Z80. Genesis (GwENESIS): GPL-3.0-or-later, with the Musashi 68000 and Marat Fayzullin's Z80 under **non-commercial** terms. SNES (snes9x): the **non-commercial** Snes9x license. Each core's `VENDORED.md` says where it came from and what was changed. Because of the non-commercial parts, don't sell anything with this firmware on it.
- `src/boards/metro_p4/pi_display2/pi_display2_init_tables.h` is GPL-2.0-only: panel register values from the Raspberry Pi Linux driver.
- The launcher's fonts are OFL-1.1 and Bitstream-Vera.
- The board files in `extras/board_support/` (the variant and `boards.local.txt`) are LGPL-2.1-or-later, like arduino-esp32 they belong to.

Games, BIOS files, scraped art, converted themes and bezel art are not included and keep their own terms.
