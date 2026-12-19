# TeensyLink

Wi-Fi for a Teensy 4.x, through its USB port. An ESP32-S3 module plugs into the Teensy's USB and
acts as its USB host, as a PC would. Over Wi-Fi it then gives you:

- **The USB serial.** TCP port 2323 carries the Teensy's USB serial, raw, both ways: a console,
  a command protocol, telemetry. USB's flow control means no byte is lost, and the module reads
  the serial all the time, so the Teensy never waits on Wi-Fi.
- **Firmware updates, with a rollback.**
  - It takes a `firmware.hex` over HTTP and keeps it in its own flash, beside the previous image.
  - It enters PJRC's bootloader by the 134-baud request, then by a pulse on the PROGRAM pad.
  - It writes the image and checks that the firmware comes back.
  - If the firmware does not come back, it writes the previous image again.
- **The SD card.** It lists, reads, writes and deletes files on the Teensy's SD card through the
  Teensy's own MTP responder, so files come off and go on without pulling the card.

Any sketch gets the serial bridge and the updates. A sketch that answers a few short
[serial commands](#what-the-teensys-firmware-can-answer) also gets safer updates (refused while it
is busy, checked after boot) and the SD card.

There is a web page for people, an HTTP API, and a PC tool (`tools/link.py`, Python standard
library only).

**Status (v0.6.3; history in [CHANGELOG.md](CHANGELOG.md)).** Run on an ESP32-S3-DevKitC clone
with a Teensy 4.1 in a robot controller:
- The 134-baud request brings up the bootloader in 0.5 s. A 334 KB image went in 11 s over Wi-Fi:
  5.9 s to upload and store, then 4.6 s to write 323 blocks, boot and answer `<KP>`.
- The serial bridge carried 100 Hz telemetry whole at 11.4 KB/s; `<KP>` and `<KT>` answered in
  10-31 ms.
- Files came off the card at 620-940 KB/s (51.1 MB in 67 s), byte-identical to cable copies. A 2 MB
  file went on in 6.6 s, read back and compared.
- The ESP32's own update over the air took 12 s.
- **Open:** a second DevKitC clone, at -50 dBm on a busy channel, sent at 17-1061 KB/s in
  `link.py speed` (Wi-Fi alone), and under load its network stopped answering it. It rejoins by
  itself within 30 s (v0.6.1), and downloads go on from where they stopped (v0.6.3): 31.3 MB came
  through two rejoins in 283 s, at 111 KB/s overall. The phone set-up of v0.6.0 is not tested yet.
- **Not run yet:** recovery from an image that never starts USB (bench step 5), the XIAO board, and
  the Teensy 4.0 and MicroMod, which use the same bootloader protocol.

## Boards

| Env | Board | Host port to the Teensy | The ESP32's own log and flashing |
|---|---|---|---|
| `devkitc` | ESP32-S3-DevKitC-1 and clones (tested on an N16R8 clone) | the left USB-C, labelled USB / OTG | the right USB-C, labelled COM (a CH343 USB-serial) |
| `xiao` | Seeed XIAO ESP32S3 (small enough to build in) | its only USB-C | flash by holding BOOT while plugging in; the log on GPIO43 (D6) or `/api/log` |

One partition table fits both: 8 MB, holding two ESP32 app slots (for its own OTA) and two Teensy
image slots of 2 MB each. A board with PSRAM is strongly recommended (see
[the SD card](#the-sd-card)).

## Wiring

| From the ESP32 board | To the Teensy 4.x | Why |
|---|---|---|
| The host USB-C | micro-USB, by a USB-C to micro-USB data cable | The link. The cable also carries GND |
| GPIO4 (optional) | PROGRAM pin | Driven open-drain, it pulses for 100 ms and is otherwise released. Held low for 13-17 s and released, the line would start the Teensy's restore |
| 5 V, one of the options below | the micro-USB's VBUS, or VIN | The Teensy's power, unless it has its own |

The PROGRAM wire is what brings back a Teensy whose firmware never starts USB. Without it, that
case needs a hand on the Teensy's button. The pin is `PIN_TEENSY_PROGRAM` (-1 when not wired; see
[your own settings](#your-own-settings)). Check with a meter that it stays high through an ESP32
reset before wiring it.

**The Teensy's power.** The DevKitC's host port puts no 5 V on its VBUS as shipped, so a Teensy on
it stays dark. The clone boards (YD-ESP32-S3 style) have two solder pads for this, both open as
shipped [1][2]:

| Pad | When bridged |
|---|---|
| `USB-OTG` | Joins the two USB-C ports' VBUS: the 5 V from the COM port powers the host port, so the cable powers the Teensy [1][2] |
| `IN-OUT` | Bypasses the diode between USB VBUS and the 5V pin. Open, the 5V pin reads 0.6-2.8 V when the board runs from USB [3] |

Ways to power the Teensy, the first preferred on the bench:
1. **Bridge `USB-OTG`.** One cable then powers the Teensy, as a PC's port would. While it is
   bridged [1]:
   - never plug both USB-C ports into computers at once, because they would back-feed each other;
   - remove the bridge before using the host port as a USB device again.
2. **Bridge `IN-OUT`**, then run a wire from the 5V pin to the Teensy's VIN. With the Teensy's
   VIN-VUSB link intact, VUSB follows VIN. Nothing else may drive the 5V pin while it is bridged [2].
3. **A separate 5 V supply** on the Teensy's VIN, its ground joined to the board's.

Check with a meter that 5 V reaches the Teensy before plugging it in. The PC's port then feeds both
boards: the ESP32's Wi-Fi peaks plus a Teensy 4.1 at about 100 mA.

**A Teensy with power of its own** (a battery on VIN) needs none of these. Its VUSB follows its VIN
while the VIN-VUSB link is intact, so it drives the cable's VBUS.
- With `USB-OTG` open, a diode keeps that VBUS from reaching the PC's.
- With `USB-OTG` bridged, it would be joined to the PC's 5 V. Keep the pad open for such a Teensy.

**Built into a project, without the PC.** Give the module its own 5 V:
- A small buck converter from the battery into the board's **5V pin** and GND. Any module rated for
  1 A or more and the battery's voltage in will do, for example a Pololu D24V10F5.
- The 5V pin takes power in as shipped. The `IN-OUT` pad only matters to take power *out* of it.
- Put 470 µF + 10 µF across 5V and GND at the board, for the Wi-Fi bursts of about 350 mA.
- Keep `USB-OTG` open, so the Teensy's VUSB on the cable stays behind the board's diode and the two
  5 V sources never meet. Better still, use a USB lead without VBUS.

Running the module off the Teensy's VBUS works on the bench, but puts its Wi-Fi bursts on the
Teensy's 5 V rail, behind one or two diodes. Do not rely on it in a build.

[1] PlatformIO forum, "ESP32-S3 as USB host with TinyUSB?", the `USB-OTG` pad powering a keyboard on
the USB port: https://community.platformio.org/t/esp32-s3-as-usb-host-with-tinyusb/52691
[2] YD-ESP32-S3 notes, the RGB, IN-OUT and USB-OTG jumpers: https://github.com/deepcoder/YD-ESP32-23
[3] Arduino forum, "Chinese ESP32-S3 5V pin warning", measured 1.8 V, 2.8 V and 0.65 V:
https://forum.arduino.cc/t/chinese-esp32-s3-5v-pin-warning/1192758

## Build and flash the ESP32

From this folder, with [PlatformIO](https://platformio.org/):

```
pio run -e devkitc -t upload        # build and flash over the COM port
pio device monitor -e devkitc       # its log, 115200
```

The first build downloads ESP-IDF and the two components in `src/idf_component.yml`
(`usb_host_cdc_acm` and `mdns`). Once Wi-Fi works, later updates of the ESP32 go over the air:
`py tools/link.py ota .pio/build/devkitc/firmware.bin`. A new build that fails to reach the network
reverts to the previous one on its next restart.

## Your own settings

The defaults are compiled in (`src/LinkConfig.h`):

| Setting | Default |
|---|---|
| Hostname (mDNS) | `teensylink`, so `teensylink.local` |
| Access point | named after the hostname, password `teensylink` |
| PROGRAM pin | GPIO4 |

Everyone can read those defaults, so set your own in **`src/LinkLocal.h`**, which git ignores and
`LinkConfig.h` reads first when it exists:

```c
#define LINK_HOSTNAME_DEFAULT "mybot"     // mybot.local and the access point "mybot", until the
                                          // page or console sets another
#define LINK_AP_PASS "a-long-passphrase"  // WPA2: 8 to 63 characters
#define PIN_TEENSY_PROGRAM 5              // -1 when not wired
```

Build clean after adding the file (`pio run -t clean`), because the build does not know it yet.
The hostname can also be set at run time, on the page or the console; that is kept in NVS. Since
v0.6.0 the access point takes the hostname as its name (`LINK_AP_SSID` is gone).

## First start: Wi-Fi

The ESP32 joins **2.4 GHz** networks only. A router whose main name is 5 GHz only usually has a
second name for 2.4 GHz.

**From a phone, tablet or laptop (the access point).** A module with no network saved opens its
own access point at once; one whose saved networks are all out of range opens it after 15 s. The
access point is named after the module's hostname (`teensylink` unless you
[set another](#your-own-settings)), with the access-point password.
1. Join that access point. The page opens by itself, as at a hotel's Wi-Fi: the module answers
   every name with its own address and sends the phone's "am I online?" check to its page. If
   nothing opens, browse to http://192.168.4.1/.
2. The Wi-Fi part comes first there, with the networks it hears. Tap one (or type a hidden
   network's name), give its password, and check the hostname: it names this unit,
   `<hostname>.local` on the network and the access point's name from then on.
3. **Save and join.** The module joins with its access point still up, and the page shows where
   it went: `http://<hostname>.local/` and its address on that network. The phone may drop off the
   access point for a few seconds while the module moves to that network's channel; it joins it
   again by itself. A wrong password shows on the page, and the module tries again every 30 s.
4. Switch the phone back to your network. Once the module is on a network, its access point closes
   2 min after the last device leaves it.

`py tools/link.py --host 192.168.4.1 wifi --ssid … --password …` does the same from a laptop on
the access point, and `wifi --scan` lists what it hears.

**Over the serial console** (the DevKitC's COM port, 115200):
1. Open it with `pio device monitor -e devkitc` from this folder. Opening it does not reset the
   board.
2. Type `scan` to list the 2.4 GHz networks the module hears.
3. Type `wifi <name>`, then the password (echoed as `*`, never logged). Press Enter at the
   hostname prompt to keep the current hostname; whatever you type there becomes the new one.
4. The module saves the network, joins it if it is on none, and logs
   `wifi: joined <name> as <ip> (<hostname>.local)`.

Other console commands: `networks` (the saved ones), `forget <name>`, `ap` (open the access
point), `status`, `restart`, `help`.

**Setting it up again later.** On a network, the page's **Open the access point** button (or
`ap` on the console, or `link.py wifi --ap`) opens the access point beside the network, for a
phone, until 2 min after its last device leaves. A new hostname applies at once to `.local`; the
access point takes it the next time it opens.

**Several networks.** Up to 5 are kept, say the office and home. At start-up the module scans and
joins the strongest saved network it hears, trying the others in turn if that fails; a hidden
network, which a scan doesn't name, is tried too. Of a network with several access points (an
office), it joins the strongest one. Adding a network keeps the others, and while
the module is on one it stays there: the new one is used the next time it looks (a restart, or a
network gone for 15 s). Saving the same name again changes its password. `wifi --list` and
`wifi --forget <name>` manage them from a PC.

**What is kept.** The networks stay in the ESP32's NVS through power cycles, `pio run -t upload`
and over-the-air updates; only `pio run -t erase` clears them.

**When it fails.** If no saved network is joined within 15 s (15 s more once a network has
accepted the module and its DHCP server is slow to give an address), the access point comes up
beside the client and the module tries again every 30 s, with a new scan each round. A network it was on
that is gone for 15 s starts the same search. The page, `status` and the log give the reason:
- 201: the network is not found (5 GHz, out of range, or the name is wrong);
- 15, 202 or 204: the password is wrong;
- 210 or 211: the network's security does not match (an open network given a password, or WPA3 only).

**When it drops off.** While joined, the module pings its gateway every 5 s. If the gateway stops
answering for 30 s, the network has dropped the module without telling it, and the module leaves
and joins again. Off every network for 5 minutes, it restarts, unless a phone is on its access
point or a flash is running. A task that holds a core for 5 s restarts it too (the task
watchdog). The log survives all of these restarts, so `link.py log` afterwards shows what led up
to one, and `link.py status` says what started the module. Only a power-on clears the log. After a
crash, the log also has two `crash:` lines: the reason, the task on each core, and a backtrace.
`addr2line -pfiaC -e .pio/build/<env>/firmware.elf <addresses>` (the xtensa toolchain's, from the
build that crashed) names the functions.

**Which access point.** `link.py status`, the page and `/api/status` give the access point's
address (BSSID) and channel, and `wifi --scan` lists every access point it hears. On a network with
repeaters, that tells which one the module is on. An address whose first byte ends in 2, 6, A or E
is locally administered, which repeaters and second network names often use. The module joins the
strongest access point of a network it hears, and again whenever it rejoins.

**Slow or dropping under load.** `link.py speed --mb 30` times Wi-Fi alone: the module sends a
pattern from RAM, with no USB or card involved (`--psram` sends from the download buffer, as a
download does). If that is slow too, the radio is the limit. On a board whose 3.3 V supply sags
when it transmits, a lower transmit power can steady it: `link.py wifi --txpower 13` (saved; 0
returns to the default, 20 dBm). A strong signal (-60 dBm or better) loses little by it.

**Windows and `.local` names.** Asked for any address, Windows also waits for an IPv6 one, which
the module never gives: 2.7-7.3 s for a `.local` name. `link.py` asks for IPv4 alone, once (70 ms),
and uses that address for the whole command, so `teensylink.local` is as quick as an IP and follows
the module to a new address. A browser still waits those seconds on the first page; bookmark the
address if that matters.

## What the Teensy's firmware can answer

TeensyLink speaks to the Teensy's firmware in short text frames over the USB serial: `<` a letter
pair and fields separated by commas `>`, such as `<KP,732>`. It sends a command, then looks for a
reply that starts with the right prefix among whatever else the sketch prints. All of these are
optional:

| Command | Reply | Used for |
|---|---|---|
| `<KT>` | `<KT,ms,state,...>`: field 1 is the state; 1 (a loop running) or 2 (armed) means busy | Before a flash: busy refuses it unless forced. No reply refuses it too, unless forced |
| `<KP>` | `<KP,version>`, an integer | After a flash, with check `kp`: the firmware must answer within 20 s. The version is stored with the slot |
| `<KM1>` | `<KM,1>` once in MTP file mode; anything else is a refusal | Opening the SD card |
| `<KM0>` | `<KM,0>` once out of it | Closing the SD card |

A sketch that answers none of them still flashes with `--force --check serial`: the module then
waits only for its USB serial to come back.

**For the SD card**, build the sketch with the USB type *Serial + MTP Disk* (`USB_MTPDISK_SERIAL`)
and the [MTP_Teensy](https://github.com/KurtE/MTP_Teensy) library:
- Call `MTP.begin()` in `setup()` and `MTP.loop()` on every pass of `loop()`, so the responder
  answers from boot.
- On `<KM1>`: close your own files, add the card (`MTP.addFilesystem(SD, "SD")`), and reply
  `<KM,1>`. Refuse with `<KM,0>` when the sketch cannot let go of the card.
- On `<KM0>`: take the card back and reply `<KM,0>`.
- **Add the card once per boot.** A second `addFilesystem` without a reboot makes the card store
  1. Writes failed there, so the module refuses them unless the
  card is store 0 (`sd.fresh` in the status). A sketch that adds it on every `<KM1>` must be
  rebooted between sessions that write; a project's `teensylink.ini` can do that for you
  ([project settings](#project-settings)).

**Any other command** can be sent through the module: `link.py ask "<KX>" "<KX,"`, or
`GET /api/teensy/query?cmd=<KX>&reply=<KX,`. The reply is taken off the serial as it passes, so a
terminal on the bridge stays connected.

## Use

**The page**, http://teensylink.local/, shows:
- the Teensy's state, the bridge and the two image slots;
- upload and flash, roll back, restart the Teensy, and enter the bootloader;
- the SD card: a download link per file, and an upload box;
- Wi-Fi: where it is, the networks it hears, the saved ones, the hostname, and a button that
  opens the access point;
- the ESP32's own update, and its log.

Opened from the access point (http://192.168.4.1/), the page puts the Wi-Fi set-up first.

**The PC tool**, `tools/link.py` (Python 3.8 or later, standard library only):

```
py tools/link.py status
py tools/link.py flash <project>/.pio/build/teensy41/firmware.hex
py tools/link.py flash blink.hex --force --check serial    # a sketch that answers no <K…> command
py tools/link.py rollback
py tools/link.py info firmware.hex                         # size, CRC, blocks: as the module computes them
py tools/link.py term                                      # the USB serial as a terminal; Ctrl-] quits
py tools/link.py rate --seconds 10                         # Teensy -> PC throughput over the bridge
py tools/link.py speed --mb 30                             # Wi-Fi alone, module -> PC, no USB
py tools/link.py log                                       # the module's own log (kept across restarts)
```

`flash` parses the hex itself, uploads it, and checks the module's size, CRC and block count
against its own before flashing.

**A terminal** on port 2323 works too: PuTTY with connection type *Raw*, not Telnet, because
Telnet's option bytes would reach the Teensy. A new client replaces the old one.

**The HTTP API** is listed in `src/WebApi.h`.

### The SD card

```
py tools/link.py ls                        # the card's files, sizes and dates
py tools/link.py ls --dir /data            # a folder
py tools/link.py fetch --new               # the files missing here
py tools/link.py fetch "*.csv"             # by name or pattern
py tools/link.py put settings.ini --dir /  # replaces a file of the same name (in any case)
py tools/link.py rm "old_*" --dir /        # lists the files, asks, then deletes them
py tools/link.py sd-close                  # after an interrupted command: the card back to the sketch
```

- Each command asks for MTP file mode (`<KM1>`) and leaves it (`<KM0>`) at the end.
- `fetch` takes the files at the top of the card (all, unless patterns are given) into the current
  folder (`--dest` changes it). `--new` skips the files already here; a file here of another size
  is kept and listed, and `--replace` fetches it.
- A file arrives through a `.part` file and is kept only if its size matches the card's and its
  SHA-256 matches the module's own, read over USB again into the module's RAM (about as long as the
  download; `--no-verify` skips it).
- A download that stops partway (a Wi-Fi stall, the module rejoining or restarting) goes on from
  where it stopped. `link.py` waits up to 3 minutes for the module and asks for the rest; after a
  restart it opens the card again. Before the rest flows, the module reads the file over USB again
  up to that point (about 1 s per MB). A changed download is tried again from the start, up to 3
  times. Any client can do the same with `Range: bytes=B-` (`curl -C -`) or `?from=B`.
- `put` holds the file in the module's memory, writes it, reads it back and compares it by SHA-256.
- The page has the same under "SD card".

The card is not an MTP device on the PC over Wi-Fi: the files come through `link.py` or the page.

**Git Bash** turns `/data` into `C:/Program Files/Git/data`: write `//data` there, or use
PowerShell. `link.py` refuses such a path rather than looking for it on the card.

### Project settings

A project can keep its settings in a **`teensylink.ini`**. `link.py` uses the nearest one: in the
current folder, else in a parent.

```ini
[teensylink]
host = mybot.local          ; the module (after --host and TEENSYLINK_HOST)
dest = logs                 ; where fetch puts files, from this file's folder
fetch = LOG_*.csv *.txt     ; fetch's patterns when none are given (default: all)
reboot = <KA,reboot>        ; sent after every session with the card
```

`reboot` is a command that restarts the Teensy's firmware. After closing the card, `link.py` sends
it and waits until the firmware answers `<KP>` again; `--no-reboot` skips it. A reply whose first
field is 0 is taken as a refusal. Use it when the sketch must start fresh after a session with the
card, or when it adds the card to MTP on every `<KM1>`.

**A project's own commands.** `link.py` can be imported: `load_project()`, `use_project()`,
`build_parser()` and `run()` let a script of your own add commands to `link.py`'s, and reuse its
`ask()`, `put_file()`, `sd_list()` and `CardSession`.

## How a flash works

1. **Upload.** Every line's checksum is checked. The image goes into the slot the Teensy is not
   running, so the running image stays for the rollback.
2. **Check.** If the Teensy's USB serial is open, the module asks `<KT>`.
   - It refuses if the reply's state is 1 (a loop running) or 2 (armed).
   - It refuses if there is no reply: a sketch that does not answer `<KT>`, or a terminal that
     holds the serial.
   - `force` overrides both.
   - With no Teensy on the port at all, it also needs `force`, and then tries the PROGRAM pulse.
3. **Bootloader.** The write needs a session that has not taken an image yet: the bootloader
   erases the flash once per session, at its first write, so a second image in the same session
   would land on the first one's bits. A bootloader already on the bus when the module starts
   counts as used.
   1. The 134-baud request; wait 3 s.
   2. Then up to two PROGRAM pulses, each followed by a 3 s wait.
   3. Then a 30 s wait for a hand on the button. Pressed while the bootloader is up, it starts a
      fresh session.
4. **Write.** One 1088-byte HID report per 1024-byte block; blank blocks after the first are
   skipped, as `teensy_loader_cli` does. The first five writes may take up to 45 s (the erase),
   the rest up to 2 s.
   - Then the boot command, retried for 0.5 s as `teensy_loader_cli` does.
   - If the bootloader is still on the bus 1.5 s later, the command goes again, up to 3 times.
   - If it still stays, the flash fails.
5. **Check after boot.**
   - The USB serial must return within 15 s.
   - With check `kp`, the firmware must also answer `<KP>` within 20 s; its version is recorded
     with the slot.
   - Check `auto` (the default) means `kp` if the Teensy answered `<KT>` in step 2, otherwise
     `serial`.
6. **Result.** On success the slot is *good* and *running*. On failure it is marked *failed*, and
   the module writes the other good slot the same way.
   - The old image may not answer the 134-baud request, so step 3 falls through to the PROGRAM
     pulse.
   - If the boot command was not taken, the bootloader session has taken the failed image already.
     The rollback then needs the PROGRAM pulse or the button, and without either it writes nothing.

## How the SD card works

The module is an MTP initiator on the Teensy's MTP interface (interface 2 of the MTP + serial USB
type), and serves the files over HTTP. What MTP_Teensy needs, found on the bench:
- **Packets on time.** The Teensy queues only four 64-byte packets, and drops the next one if the
  host stops reading for 50 ms (`usb_mtp_send`'s timeout in the Teensy core). So a reader task takes
  a file off USB into a 4 MB buffer in PSRAM, and the web server sends from it. Past half full, the
  reader pauses before each 16 KB read, never past the Teensy's 50 ms; past three quarters it also
  reads 4 KB, and past seven eighths 512 bytes, which takes USB down to about 13 KB/s. If the buffer
  still fills, the download ends short with the file's start unbroken, the log says "data lost",
  and `link.py` goes on from there.
- **No GetPartialObject.** MTP_Teensy's (as of 2024-09) sends the wrong bytes for an offset above
  0: its loop runs from the offset up to the byte count. So a download that goes on from byte B
  reads the file from the start and drops the first B bytes.
- **PSRAM at 40 MHz.** At 80 MHz an N16R8 clone set bits in downloads passing through its PSRAM
  (296 bytes in two copies of a 12 MB file, mostly bit 2), where neither USB's nor TCP's checks
  see it. At 40 MHz four copies came through whole, and `link.py fetch` checks every file anyway.
- **The file in memory first.** Going the other way, MTP_Teensy gives up on a file when a packet
  is over 100 ms late. So the module takes the whole upload into PSRAM before it starts over USB.
- **A listing before a write.** It builds its object index on a session's first listing. A write
  before that put a file at the top of the card instead of its folder. The module lists the top
  when it opens the card.
- **Store 0.** A second `addFilesystem` makes the card store 1, where a write failed after the
  delete had worked. The module refuses writes there.
- **A delete before a replace.** It reuses a same-named entry without opening the file for
  writing, and FAT ignores case. So the module deletes the old file first.
- **SHA-256 to compare.** A file that ends with its own CRC-32 always has the whole-file CRC
  2144df1c, so the module and `link.py` compare SHA-256s.

**Speed.** USB alone reads about 1,060 KB/s (`link.py sdtest`), about all that full-speed USB
carries; Wi-Fi is the slower side, at 620-940 KB/s. Writing over USB runs at about 700 KB/s, and
the read-back check adds about as long again. A board without PSRAM uses at most 56 KB of internal
RAM, and loses data whenever Wi-Fi stalls.

## Bench test

1. **Enumerate.** Flash the ESP32, plug in the Teensy, and watch the log: `device 16c0:04xx`, then
   `Teensy: serial`.
2. **Bridge.** Run `py tools/link.py term` and use the sketch's console, then `py tools/link.py
   rate` with a stream running.
3. **Bootloader.** `py tools/link.py bootloader --force` must bring up `Teensy: bootloader` (PID
   0478). `restart --force` leaves the bootloader.
4. **Flash.**
   1. A blink hex: `flash blink.hex --force --check serial`.
   2. Then a sketch that answers `<KT>` and `<KP>`: `flash firmware.hex --force` (forced, because
      blink does not answer `<KT>`).
   3. Time both against `teensy_loader_cli`.
5. **Recovery.**
   1. Flash a sketch that hangs at boot with its USB dead, e.g. `__disable_irq(); while (1) {}` at
      the top of `setup()`.
   2. Its serial never returns, so the module rolls back. The bad image does not answer the
      134-baud request, so the PROGRAM pulse brings the bootloader up.
   3. `status` then shows the previous image running.

The hex parser's host test:
`gcc -std=c11 -O2 -Wall -Wextra -Isrc tools/test_hex_host.c src/HexImage.c -o tools/build/test_hex`,
then `tools/build/test_hex <project>/.pio/build/teensy41/firmware.hex`. Its size, CRC and block
count must match `py tools/link.py info` on the same file.

## Security and limits

- **No authentication.** Anyone who can reach the module can flash the Teensy, read and write its
  card, and use its serial. Use it on a network you trust, and set your own access-point password
  ([your own settings](#your-own-settings)): the default one is public.
- **The access point** is WPA2. While it is up, the module answers every DNS name with its own
  address on UDP port 53 (devices on the access point ask it because its DHCP names it; nothing on
  your network does), and any page it doesn't have, asked on 192.168.4.1, redirects to its own. On a network, it closes 2 min after its
  last device leaves.
- **Image size.** At most 2 MB per slot.
- **The `<KT>` check** shares the serial with a connected terminal. A client typing at that moment
  can corrupt the frame, and the check then needs `force`.
- **Full speed only.** USB runs at 12 Mbit/s: the S3's host has no high speed, and the Teensy uses
  its 12 Mbit/s descriptors.
- **Upload size.** An upload to the card is held whole in PSRAM: about 3.5 MB once a download has
  run, since the 4 MB download buffer stays allocated.

## Files

| File | Does |
|---|---|
| `src/main.c` | Start-up order |
| `src/LinkConfig.h` | The PROGRAM pin, ports, names, the Teensy 4.x's flash constants; reads `src/LinkLocal.h` |
| `src/UsbLink.c` | The USB host: the serial (CDC-ACM driver), the MTP interface's bulk pair, the bootloader's reports, the 134-baud request |
| `src/Updater.c` | The flash sequence, the checks and the rollback |
| `src/ImageStore.c` | The two image slots and their metadata (NVS) |
| `src/HexImage.c` | The Intel HEX parser and CRC-32 (pure C; host-tested) |
| `src/TeensyProbe.c` | `<K…>` questions over the serial: `<KT>`, `<KP>`, `<KM>`, and `/api/teensy/query` |
| `src/MtpHost.c` | The SD card over the Teensy's MTP interface: open, list, read, write, delete |
| `src/Bridge.c` | TCP port 2323 |
| `src/WifiLink.c` | Wi-Fi client of up to 5 saved networks (the strongest heard), the access point (named after the hostname; fallback, set-up, closes when unused), mDNS, the scan, the gateway check and restart when off the network, the transmit power limit |
| `src/CaptiveDns.c` | While the access point is up: every DNS name is the module, so a phone opens its page by itself |
| `src/Console.c` | The setup console on the ESP32's UART: `wifi`, `networks`, `forget`, `scan`, `ap`, `status`, `restart` |
| `src/WebApi.c`, `src/index.html` | The HTTP API and the page |
| `src/LinkLog.c` | The log kept for `/api/log`, across restarts; what started the module |
| `tools/link.py` | The PC side |
| `tools/test_hex_host.c` | The parser's host test |

## License

TeensyLink is source-available for **noncommercial use** under the
[PolyForm Noncommercial License 1.0.0](LICENSE.md): personal projects, hobby builds, research,
education and noncommercial organizations may use, change and share it. Commercial use needs a
separate license; ask through the repository's issues.

Built with [ESP-IDF](https://github.com/espressif/esp-idf) and its `usb_host_cdc_acm` and `mdns`
components (Apache-2.0). The bootloader and hex handling follow the behaviour of PJRC's
[teensy_loader_cli](https://github.com/PaulStoffregen/teensy_loader_cli), written anew here; the SD
card relies on [MTP_Teensy](https://github.com/KurtE/MTP_Teensy) running in the Teensy's sketch.
Teensy is a trademark of PJRC.COM, LLC; TeensyLink is not affiliated with PJRC.
