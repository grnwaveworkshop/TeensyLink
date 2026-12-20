# TeensyLink: user manual

TeensyLink is a small ESP32-S3 board that plugs into a Teensy 4.x's USB port, where a PC would go.
From then on you reach that Teensy over Wi-Fi. It does three things:

1. **Flash the Teensy** with a new sketch, and go back to the previous one if the new one does not
   start.
2. **Use the Teensy's USB serial** from any computer on the network: see what it prints, send it
   commands.
3. **Reach the Teensy's SD card**: download, upload and delete files without pulling the card. Your
   sketch has to help with this one.

You can work in two ways:

| | What it is | Good for |
|---|---|---|
| **The web page** | http://teensylink.local/, served by the module | a phone, a quick look, first set-up |
| **`link.py`** | a command-line program on your PC, in this repository's `tools` folder | everyday use and scripts; it also has the serial terminal. Its own guide: [LINK_PY.md](LINK_PY.md) |

Contents: [quick start](#quick-start) · [Wi-Fi](#wi-fi) · [the web page](#the-web-page) ·
[flashing](#flashing-the-teensy) · [the serial port](#the-teensys-serial-port) ·
[the SD card](#the-sd-card) · [your sketch](#what-your-sketch-can-answer) ·
[updating the module](#updating-the-module-itself) · [your own settings](#your-own-settings) ·
[problems](#when-something-goes-wrong) · [security](#security)

## Quick start

You need an ESP32-S3 board, a USB-C to micro-USB data cable, and
[PlatformIO](https://platformio.org/) and Python 3.8 or later on your PC.

1. **Wire it.** Connect the board's USB / OTG port to the Teensy's USB. Make sure the Teensy gets 5 V:
   most boards do not supply it as shipped. [HARDWARE.md](HARDWARE.md) has the boards, the 5 V options
   and the optional recovery wire.
2. **Flash the module.** Connect the board's COM port to your PC, then, in this repository's folder:

   ```
   pio run -e devkitc -t upload
   ```

   The first build downloads ESP-IDF, so it takes a while. For a XIAO ESP32S3, use `-e xiao` and hold
   BOOT while plugging it in.
3. **Put it on your Wi-Fi.** On your phone, join the Wi-Fi network **teensylink** (password
   `teensylink`). The set-up page opens by itself. Tap your network, give its password, and press
   **Save and join**.
4. **Check it.** Back on your normal Wi-Fi:

   ```
   py tools/link.py status
   ```

   `Teensy: serial` means it sees your Teensy.
5. **Flash a sketch:**

   ```
   py tools/link.py flash path\to\firmware.hex --force --check serial
   ```

   `--force --check serial` is for a sketch that knows nothing about TeensyLink.
   [Later](#what-your-sketch-can-answer) you can leave them out.

PlatformIO writes a sketch's hex to `.pio/build/<board>/firmware.hex`. In the Arduino IDE, use
**Sketch > Export Compiled Binary**.

## Wi-Fi

The module joins **2.4 GHz** networks only. If your router's main name is 5 GHz only, it usually has a
second name for 2.4 GHz.

### From a phone or laptop

A module that knows no network opens its own access point at once. One whose saved networks are all out
of range opens it after 15 s. The access point has the module's hostname as its name.

1. Join it. The page should open by itself, as at a hotel. If it doesn't, browse to
   http://192.168.4.1/.
2. Tap your network, or type a hidden one's name, and give its password.
3. Check the **hostname**. It names this unit: `<hostname>.local` on your network, and the access point
   from then on. Give each module its own if you have more than one.
4. Press **Save and join**. The page shows where the module went. Your phone may drop off the access
   point for a few seconds meanwhile. A wrong password is shown on the page.
5. Go back to your own Wi-Fi. The access point closes 2 minutes after the last device leaves it.

To open it again later, use the page's **Open the access point** button, or `link.py wifi --ap`.

### From a PC on the USB cable

On the DevKitC's COM port, the module has a small console:

```
pio device monitor -e devkitc
```

Type `scan` to see the networks, then `wifi <name>`; it asks for the password and the hostname. Other
commands: `networks`, `forget <name>`, `ap`, `status`, `restart`, `help`.

### Several networks

The module remembers up to 5 networks, for example home and office, and joins the strongest one it
hears. Adding one keeps the others. `link.py wifi --list` shows them and `wifi --forget <name>` removes
one. They survive power cuts and updates; only `pio run -t erase` clears them.

While it is on a network it stays there. It looks for a better one only when it restarts or when the
network has been gone for 15 s.

### When Wi-Fi drops

The module recovers by itself:

| What happened | What it does |
|---|---|
| The network is gone | after 15 s it tries every saved network, every 30 s, and opens its access point too |
| The network stopped answering without saying so | after 30 s it leaves and joins again |
| Off every network for 5 minutes | it restarts, unless a phone is on its access point or a flash is running |
| The module's own firmware hangs or crashes | it restarts, and its log keeps the reason |

Its log survives all of these, so `link.py log` afterwards shows what led up to it. Only a power cut
clears it.

## The web page

http://teensylink.local/ (or your hostname, or the module's IP address) shows:

- **Teensy**: whether it is connected, who uses its serial port, and the two stored sketches;
- **Flash**: upload and flash a `.hex`, roll back, restart the Teensy, enter the bootloader;
- **SD card**: open, list, download, upload;
- **Wi-Fi**: the network it is on, the saved ones, a scan, the hostname;
- **This module**: its own update, its restart, and its log.

In Windows, the first load of a `.local` address takes 3 to 7 s, because Windows also asks for an IPv6
address. Bookmark the IP address if that bothers you. `link.py` does not have this wait.

## Flashing the Teensy

```
py tools/link.py flash firmware.hex
```

or use **Upload and flash** on the page. A 334 KB sketch takes about 11 s.

1. The module stores the new sketch beside the one that is running.
2. It asks the sketch whether it is busy, and stops here if it is.
3. It puts the Teensy into its bootloader and writes the sketch.
4. It waits for the Teensy to come back. If it does not, the module writes the **previous** sketch
   again.

`link.py rollback` goes back to the previous sketch whenever you like. The first time you use a module
there is none yet.

**"refused: no `<KT>` reply"** means the sketch did not answer the question in step 2. That is normal
for a sketch that doesn't know TeensyLink: add `--force --check serial`, or tick **force** on the page.
To get the check, [teach your sketch to answer](#what-your-sketch-can-answer).

**A Teensy that does not respond at all** needs either the [Program wire](HARDWARE.md#the-program-pin)
or a press on the Teensy's button. The module waits 30 s for one.

The Arduino IDE's and PlatformIO's Upload buttons, and Teensy Loader, need the Teensy on a USB cable;
they cannot flash through the module. In PlatformIO, build there and run `link.py flash` on the result.

## The Teensy's serial port

The module offers the Teensy's USB serial on **TCP port 2323**: exactly the bytes a USB cable would
carry, both ways. There are four ways to use it:

| You have | Do this |
|---|---|
| Just want to look and type | `py tools/link.py term` |
| A terminal such as PuTTY | connection type **Raw** (not Telnet), host `teensylink.local`, port 2323 |
| A program that can open a network connection | connect it to `teensylink.local:2323`; with pyserial, `serial.serial_for_url("socket://teensylink.local:2323")` |
| A program that insists on a COM port | `py tools/link.py com`, which makes a serial port for it: [how](LINK_PY.md#com-a-serial-port-for-other-programs) |

Good to know:

- **One program at a time.** A new connection takes over from the old one. `link.py status` shows who
  is connected.
- **Nothing connected** means the Teensy's output is thrown away. The Teensy never waits.
- **A restart of the Teensy** does not close the connection: what it prints after the restart just
  arrives. The module needs a moment to open the Teensy's USB again, so the very first lines can be
  missing. Let your sketch wait for `Serial` for a second or two if they matter.
- **Baud rate** means nothing here, as on the Teensy's own USB serial.

## The SD card

Your sketch must support this: see [the SD card in your sketch](#the-sd-card-in-your-sketch).

```
py tools/link.py ls                       list the card
py tools/link.py fetch --new              download the files you don't have yet
py tools/link.py put settings.ini         copy a file onto the card
py tools/link.py rm "old_*"               delete files (asks first)
```

While the card is open, your sketch leaves it alone. `link.py` opens and closes it for each command. On
the page you do both yourself: **Open and list**, then **Close** when you have finished.

Every download is checked against the card, and one that Wi-Fi interrupts goes on from where it
stopped. Expect 600 to 900 KB/s on good Wi-Fi. The card does not show up as a drive in your file
manager.

**"holds the card from an earlier file mode, where writes fail"**: the Teensy can write to its card
only the first time you open it after it starts. Restart the Teensy, then try again.
A [`teensylink.ini`](LINK_PY.md#project-settings-teensylinkini) can do that for you each time.

## What your sketch can answer

Any sketch can be flashed and used over serial as it is. If it also answers a few short commands on
its USB serial, TeensyLink can do more. The commands are text such as `<KP>`:

| TeensyLink sends | Your sketch replies | What you gain |
|---|---|---|
| `<KT>` | `<KT,ms,state>`: state 1 (a control loop is running) or 2 (armed) means busy, anything else means ready | A flash or restart is refused while busy, and you no longer need `--force` |
| `<KP>` | `<KP,version>`, a whole number | After a flash, proof that the sketch really runs, not only its USB |
| `<KM1>` | `<KM,1>` when its SD card is free to use, `<KM,0>` to refuse | The SD card |
| `<KM0>` | `<KM,0>` | Closing the SD card |

Answer promptly, from the same place you read other serial input. Other text around the replies does no
harm.

```cpp
// Call this on every pass of loop(). busy is yours: true while a flash would be unsafe
void answerTeensyLink() {
  static char cmd[16];
  static uint8_t n = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '<') { n = 0; continue; }
    if (c != '>') { if (n < sizeof(cmd) - 1) cmd[n++] = c; continue; }
    cmd[n] = 0;
    n = 0;
    if (!strcmp(cmd, "KP")) Serial.printf("<KP,%d>\r\n", 100);                      // your version
    if (!strcmp(cmd, "KT")) Serial.printf("<KT,%lu,%d>\r\n", millis(), busy ? 1 : 0);
  }
}
```

You can send any other command of your own through the module, even while a terminal is connected:
`link.py ask "<KX>" "<KX,"` sends the first text and prints the reply that starts with the second.

### The SD card in your sketch

Build with the USB type **Serial + MTP Disk** and the
[MTP_Teensy](https://github.com/KurtE/MTP_Teensy) library, then:

- call `MTP.begin()` in `setup()`, and `MTP.loop()` on every pass of `loop()`;
- on `<KM1>`: close your own files, add the card with `MTP.addFilesystem(SD, "SD")`, reply `<KM,1>`;
- on `<KM0>`: take the card back, reply `<KM,0>`;
- add the card **once** per start. A second `addFilesystem` without a restart makes the library treat
  it as a second card, where writes fail. If your sketch adds it on every `<KM1>`, restart it after
  each session: set `reboot` in [`teensylink.ini`](LINK_PY.md#project-settings-teensylinkini).

## Updating the module itself

Over Wi-Fi, from this repository's folder:

```
pio run -e devkitc
py tools/link.py ota .pio/build/devkitc/firmware.bin
```

It takes about 12 s and the module restarts. If the new version cannot reach the network, the module
goes back to the old one at its next restart. Your networks and the stored sketches are kept.
`link.py status` shows the version; [CHANGELOG.md](../CHANGELOG.md) says what changed.

## Your own settings

The hostname can be set on the page or with `link.py wifi --hostname`. The rest is compiled in. Put
your own values in a new file, **`src/LinkLocal.h`**, which git ignores:

```c
#define LINK_HOSTNAME_DEFAULT "mybot"     // mybot.local and the access point "mybot"
#define LINK_AP_PASS "a-long-passphrase"  // the access point's password: 8 to 63 characters
#define PIN_TEENSY_PROGRAM 5              // the GPIO on the Program wire; -1 when not wired
```

| Setting | Default |
|---|---|
| Hostname | `teensylink` |
| Access-point password | `teensylink`, which everyone can read here: **set your own** |
| Program pin | GPIO4 |

Build clean once after adding the file (`pio run -t clean`).

## When something goes wrong

Start with `py tools/link.py status`, then `py tools/link.py log`.

| What you see | Likely cause and fix |
|---|---|
| `no answer from teensylink.local` | The module is off, on another network, or has another hostname. Try its IP address with `--host`; look for its access point |
| `Teensy: none` | No power at the Teensy, or a charge-only USB cable. See [Power](HARDWARE.md#power) |
| `Teensy: bootloader` and it stays there | `link.py restart --force`, or flash again |
| `refused: no <KT> reply` | The sketch doesn't answer, or a program is typing on the serial. Add `--force` |
| `refused: the firmware says it is ARMED` (or `LOOP-ON`) | Stop the machine first |
| A flash fails, and so does the rollback | The Teensy needs a press on its button, or the [Program wire](HARDWARE.md#the-program-pin) |
| The terminal closes by itself | Another program connected, or the module lost Wi-Fi |
| The SD card won't open, or `no MTP interface` | The sketch isn't built with Serial + MTP Disk, or refused |
| The sketch stays off its card after an interrupted command | `link.py sd-close` |
| Wi-Fi failure 201 | Network not found: out of range, 5 GHz only, or a wrong name |
| Wi-Fi failure 15, 202 or 204 | Wrong password |
| Wi-Fi failure 210 or 211 | Security does not match, for example WPA3 only |

**Slow or dropping under load?** `link.py speed --mb 30` times Wi-Fi alone, with no Teensy involved. If
that is slow as well, the radio is the limit: move the module, or use a less busy channel if your
router lets you choose. On a board whose 3.3 V supply is weak, less transmit power can help:
`link.py wifi --txpower 13` (saved; 0 goes back to the default).

**Repeaters.** `link.py status` shows the address and channel of the access point the module is on, and
`wifi --scan` lists what it hears. The module joins the strongest one.

**After a crash**, the log has two `crash:` lines. [ARCHITECTURE.md](ARCHITECTURE.md#when-the-module-crashes)
says how to turn them into function names.

## Security

- **There is no password on the module itself.** Anyone on the same network can flash the Teensy, use
  its serial port, and read and change its SD card. Use it only on a network you trust.
- **Set your own access-point password** ([your own settings](#your-own-settings)): the default is
  public.
- Saved Wi-Fi passwords are stored in the module unencrypted. Nothing shows them, but someone holding
  the board could read them out. Forget a network before giving the board away.
