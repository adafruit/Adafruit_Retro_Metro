<!--
SPDX-FileCopyrightText: 2026 John Park for Adafruit Industries
SPDX-License-Identifier: MIT
-->

# C6 programmer

`C6Programmer_MetroP4/` is Adafruit's C6 programmer sketch by ladyada, copied unchanged from [Adafruit_Learning_System_Guides](https://github.com/adafruit/Adafruit_Learning_System_Guides/tree/main/Adafruit_Metro_ESP32-P4/C6Programmer_MetroP4) (MIT). On the P4 it connects USB to the ESP32-C6's serial port, and puts the C6 in its bootloader when a flasher starts, so the C6 can be written from a computer. The README's [Wi-Fi](../../README.md#wi-fi) section uses it to put AirLift on the C6.

`extras/tools/release_bin.sh` builds it as `build/release/C6Programmer_MetroP4.bin`: one file to write at offset 0, like the console's, and the release carries it. Upstream's `.ino.bin` is the program alone (offset 0x10000), and its UF2 needs the TinyUF2 bootloader, which flashing Retro Metro replaces.
