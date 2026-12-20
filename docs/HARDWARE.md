# TeensyLink: hardware

Boards, wiring and power. To set the module up and use it, see the [user manual](USER_MANUAL.md).

## What each feature needs

One USB cable gives you most of TeensyLink. One more wire, to the Teensy's **Program** pin, lets it
recover a Teensy that no longer answers over USB.

| Feature | USB cable | Program wire | In your sketch |
|---|---|---|---|
| USB serial over Wi-Fi | needed | - | USB serial, which most USB types have |
| Flash a new sketch | needed | - | nothing (`flash --force --check serial`) |
| Refuse a flash while busy, check it afterwards | needed | - | [`<KT>` and `<KP>`](USER_MANUAL.md#what-your-sketch-can-answer) |
| Restart the Teensy | needed | - | nothing (`restart --force`) |
| **Recover a Teensy whose USB is dead** | needed | **needed** | nothing |
| **Roll back by itself after a bad image** | needed | **needed if the bad image's USB is dead** | nothing |
| SD card over Wi-Fi | needed | - | [Serial + MTP Disk, and `<KM1>` / `<KM0>`](USER_MANUAL.md#the-sd-card-in-your-sketch) |
| Cut the Teensy's power and turn it on again | not supported | | see [the On/Off pin](#the-onoff-pin-not-used) |

Without the Program wire, the two cases in bold wait 30 s for someone to press the Teensy's button.

## Boards

| Build | Board | USB port to the Teensy | The module's own log and flashing |
|---|---|---|---|
| `devkitc` | ESP32-S3-DevKitC-1 and clones (tested on N16R8 clones) | the left USB-C, labelled USB or OTG | the right USB-C, labelled COM (a CH343 USB-serial chip) |
| `xiao` | Seeed XIAO ESP32S3, small enough to build in (not tested yet) | its only USB-C | flash by holding BOOT while plugging in; the log on GPIO43 (D6) or over Wi-Fi |

Any ESP32-S3 board with 8 MB of flash or more and its USB pins on a connector should work. Choose one
**with PSRAM**: without it, downloads from the SD card lose data whenever Wi-Fi stalls, and the
largest upload is far smaller.

Teensy 4.1 is tested. Teensy 4.0 and MicroMod use the same bootloader protocol and are not tested.

## Wiring

| From the ESP32 board | To the Teensy 4.x | For |
|---|---|---|
| The USB port in the table above | micro-USB, by a USB-C to micro-USB **data** cable | Everything. The cable also joins the grounds |
| GPIO4 | the pin labelled **Program** on PJRC's pinout card | Recovery (optional, recommended) |
| 5 V, [one of these ways](#power) | the cable's 5 V, or VIN | Power, unless the Teensy has its own |

### The Program pin

Pulling Program low for a moment is the same as pressing the Teensy's button: the Teensy stops the
sketch and enters PJRC's bootloader, whatever the sketch was doing [1][2].

- The module drives the pin open-drain: it pulls it low for 100 ms, and otherwise lets go. The
  Teensy's own pull-up keeps it high. No resistor or transistor is needed; both boards run at 3.3 V.
- **Never hold it low for long.** 13 to 17 s, then released, makes the Teensy erase itself and go
  back to the blink program [1].
- Before connecting the wire, measure GPIO4 with a meter while you reset the ESP32. It must never
  sit at 0 V.
- For another pin, or none, set `PIN_TEENSY_PROGRAM` in
  [your own settings](USER_MANUAL.md#your-own-settings) (-1 = not wired).

### There is no reset pin

A Teensy 4.x has no hardware reset signal to wire to [1][2]. The Program wire does the job instead:
`link.py restart --force` enters the bootloader and then tells it to start the sketch that is already
in the Teensy. Nothing is erased. It works in this order:

1. ask over USB (the "134-baud" request, which works as long as the Teensy's USB interrupt runs, even
   when `loop()` is stuck);
2. pulse Program, up to twice;
3. wait 30 s for a hand on the button.

### The On/Off pin (not used)

The Teensy's **On/Off** pin switches its 3.3 V supply: held to GND for about 4 s it turns the Teensy
off, and about 0.5 s while off turns it on again [1]. Wired to a second GPIO, it could power-cycle the
Teensy, along with anything running from its 3.3 V pin, which a restart does not do. TeensyLink does
not drive it.

### The module's own reset

The module restarts itself when it is stuck (see
[When Wi-Fi drops](USER_MANUAL.md#when-wi-fi-drops)), and `link.py reboot-link` or the page restarts
it. Neither restarts the Teensy. To reset it by hand, use the board's RST or EN button.

## Power

### On the bench

The DevKitC's USB port for the Teensy gives **no 5 V** as shipped, so a Teensy on it stays dark. The
clone boards (YD-ESP32-S3 style) have two pairs of solder pads for this, both open as shipped [3][4]:

| Pads | When bridged with solder |
|---|---|
| `USB-OTG` | Joins the 5 V of the two USB-C ports, so the COM port's 5 V also powers the Teensy through the cable [3][4] |
| `IN-OUT` | Bypasses the diode between USB 5 V and the 5V pin. Open, the 5V pin reads only 0.6-2.8 V when the board runs from USB [5] |

Pick one way:

1. **Bridge `USB-OTG`** (simplest). One cable then powers the Teensy, as a PC would. While it is
   bridged [3]:
   - never plug both USB-C ports into computers at once: they would feed each other;
   - remove the bridge before using that port as a USB device again.
2. **Bridge `IN-OUT`** and run a wire from the 5V pin to the Teensy's VIN. Nothing else may drive the
   5V pin while it is bridged [4].
3. **A separate 5 V supply** on the Teensy's VIN, its ground joined to the board's.

Check with a meter that 5 V reaches the Teensy before plugging it in. The PC's port then feeds both
boards: the ESP32's Wi-Fi peaks, and about 100 mA for a Teensy 4.1.

### A Teensy with its own power

A Teensy powered at VIN (a battery, say) needs none of the above. **Leave `USB-OTG` open.** The Teensy
puts its own 5 V on the cable, because its VIN and VUSB pads are joined as shipped. With the pads open,
the board's diode keeps that away from the PC's 5 V; bridged, the two supplies would be connected.

### Built into a project

Give the module its own 5 V:

- Run a small buck converter from the battery to the board's **5V pin** and GND. Anything rated for
  1 A or more at your battery's voltage will do, for example a Pololu D24V10F5. The 5V pin takes power
  *in* as shipped; `IN-OUT` only matters to take power *out*.
- Put 470 µF and 10 µF across 5V and GND at the board. Wi-Fi draws bursts of about 350 mA.
- Keep `USB-OTG` open, so the Teensy's 5 V on the cable stays behind the diode. Better still, use a
  USB lead without the 5 V wire.

Do not run the module from the Teensy's 5 V in a finished build. It works on the bench, but it puts
the Wi-Fi bursts on the Teensy's supply, behind one or two diodes.

## References

1. PJRC, Teensy 4.1 (Program, On/Off, "no hardware reset"): https://www.pjrc.com/store/teensy41.html
   and Teensy 4.0: https://www.pjrc.com/store/teensy40.html
2. PJRC forum, resetting a Teensy 4.1:
   https://forum.pjrc.com/threads/62989-How-to-reset-teensy-4-1 and
   https://forum.pjrc.com/threads/62944-Teensy-4-1-hard-reset
3. PlatformIO forum, "ESP32-S3 as USB host with TinyUSB?", the `USB-OTG` pads powering a keyboard:
   https://community.platformio.org/t/esp32-s3-as-usb-host-with-tinyusb/52691
4. YD-ESP32-S3 notes, the RGB, IN-OUT and USB-OTG jumpers: https://github.com/deepcoder/YD-ESP32-23
5. Arduino forum, "Chinese ESP32-S3 5V pin warning", measured 1.8 V, 2.8 V and 0.65 V:
   https://forum.arduino.cc/t/chinese-esp32-s3-5v-pin-warning/1192758
