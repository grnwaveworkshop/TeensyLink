# TeensyLink

Wi-Fi for a Teensy 4.x. A small ESP32-S3 board plugs into the Teensy's USB port, where a PC would go.
From then on, over Wi-Fi, you can:

- **Flash the Teensy.** If the new sketch doesn't start, the previous one is put back.
- **Use its USB serial.** Read what it prints and send it commands, from a terminal or any program.
- **Reach its SD card.** Download, upload and delete files without pulling the card.

Flashing and serial work with any sketch. The SD card, and a check that the sketch isn't busy before a
flash, need a [few lines in your sketch](docs/USER_MANUAL.md#what-your-sketch-can-answer).

```
  your PC  ~~~ Wi-Fi ~~~  ESP32-S3 (TeensyLink)  --- USB cable ---  Teensy 4.x
```

There are two ways to use it: a **web page** the module serves, and **`link.py`**, a command-line program
you run on your PC:

```
py tools/link.py status                 what is connected
py tools/link.py flash firmware.hex     flash the Teensy
py tools/link.py term                   its serial port, as a terminal
py tools/link.py fetch --new            new files from its SD card
```

## What you need

- An ESP32-S3 board with 8 MB of flash, and PSRAM if you want the SD card. An ESP32-S3-DevKitC-1 (N16R8)
  or a clone is tested.
- A USB-C to micro-USB **data** cable, and [5 V for the Teensy](docs/HARDWARE.md#power): most boards don't
  supply it as shipped.
- Optional, recommended: [one wire to the Teensy's Program pin](docs/HARDWARE.md#the-program-pin), so the
  module can also rescue a Teensy whose USB no longer responds.
- [PlatformIO](https://platformio.org/) to build it, and Python 3.8 or later for `link.py`.

## Get started

```
pio run -e devkitc -t upload
```

Then join the Wi-Fi network `teensylink` with your phone (password `teensylink`) and pick your own network
on the page that opens. The [quick start](docs/USER_MANUAL.md#quick-start) has each step.

> **There is no password on the module.** Anyone on the same network can flash the Teensy and read its SD
> card. Use it on a network you trust, and
> [set your own access-point password](docs/USER_MANUAL.md#your-own-settings).

## Documentation

| Document | Read it to |
|---|---|
| [User manual](docs/USER_MANUAL.md) | Set it up, use it, teach your sketch the extra commands, fix problems |
| [link.py guide](docs/LINK_PY.md) | Look up every command of the PC tool, and get a COM port for other programs |
| [Hardware](docs/HARDWARE.md) | Choose a board, wire it and power it; which wire gives which feature |
| [Architecture](docs/ARCHITECTURE.md) | Understand or change the firmware; the HTTP API; tests and limits |
| [Changelog](CHANGELOG.md) | See what each version changed |

**Status:** version 0.6.3, in use on a robot with a Teensy 4.1. Teensy 4.0, MicroMod and the XIAO ESP32S3
are not tested yet. [What has been tested](docs/ARCHITECTURE.md#tests).

## License

TeensyLink is source-available for **noncommercial use** under the
[PolyForm Noncommercial License 1.0.0](LICENSE.md): personal projects, hobby builds, research, education
and noncommercial organizations may use, change and share it. Commercial use needs a separate license; ask
through the repository's issues.

Built with [ESP-IDF](https://github.com/espressif/esp-idf) and its `usb_host_cdc_acm` and `mdns`
components (Apache-2.0). The bootloader and hex handling follow the behaviour of PJRC's
[teensy_loader_cli](https://github.com/PaulStoffregen/teensy_loader_cli), written anew here; the SD card
relies on [MTP_Teensy](https://github.com/KurtE/MTP_Teensy) running in the Teensy's sketch. Teensy is a
trademark of PJRC.COM, LLC; TeensyLink is not affiliated with PJRC.
