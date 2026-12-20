# TeensyLink Changelog

All notable changes to TeensyLink, the ESP32-S3 firmware on a Teensy's USB port, are documented
in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/):
- Every firmware release bumps `LINK_VERSION` (`src/LinkConfig.h`) and adds an entry here, at the
  top, in the same commit.
- Tool-only and doc-only changes go under Unreleased, with no version bump.

---

## [Unreleased]

The firmware is still v0.6.3; these are the PC tool and the documentation.

### Added
- **`link.py com`: a serial port for programs that can't use the network.** On Linux and macOS it makes
  one (a pseudo-terminal; nothing to install). On Windows it feeds one end of a virtual COM port pair,
  which needs a driver and pyserial. It connects again by itself after a Wi-Fi drop or a restart of the
  module, but never takes the serial from another program that has connected meanwhile. Tested on Linux
  with a real pseudo-terminal and on Windows with a stand-in port, not yet with a Windows driver.
- **`tools/test_com.py`**, its test: every byte value both ways, a lost link, another program on the
  link, and output nobody reads.
- **Documentation in `docs/`:** a [user manual](docs/USER_MANUAL.md), a guide to every
  [`link.py`](docs/LINK_PY.md) command, [hardware](docs/HARDWARE.md) (which wire gives which feature, the
  Program pin, why there is no reset pin, the On/Off pin, power), and the
  [architecture](docs/ARCHITECTURE.md) (modules, tasks, storage, the HTTP API, tests).

### Changed
- **README:** now a one-page overview. Its details moved to the documents above.

---

## [2026-12-19] - v0.6.3

**A download that breaks off goes on from where it stopped.** On a network that drops the module
under load, v0.6.1 rejoins by itself, but a 31 MB download still started over each time and never
finished. Now a 31.3 MB file came through two rejoins in 283 s, with its SHA-256 matching the
card's.

### Added
- **Downloads from a byte on:** `GET /api/teensy/sd/file?h=H&from=B`, or `Range: bytes=B-` (answered
  with 206 and `Content-Range`), so `curl -C -` works too. Every download sends `X-From` (where it
  starts) and `Accept-Ranges: bytes`. MTP_Teensy's GetPartialObject sends the wrong bytes for an
  offset above 0 (its loop runs from the offset up to the byte count, upstream as of 2024-09), so
  the module reads the file from the start at full USB speed and drops the first B bytes: about 1 s
  per MB before the rest flows.
- **`link.py` goes on after a break.** It keeps the `.part` file and its running SHA-256, waits up to
  3 minutes for the module to take connections again (a rejoin takes 30-40 s), and asks for the
  rest, up to 30 times while each try brings bytes. If the module restarted meanwhile, it opens the
  card again and finds the file by name and size. Old firmware, which starts from byte 0, is caught
  by `X-From`, and the file starts over.
- **The access point's address.** `link.py status`, the page and `/api/status` (`wifi.bssid`,
  `wifi.ch`) name the access point the module is on and its channel. `wifi --scan` and
  `/api/wifi/scan` list each access point's address. On a network with repeaters, this tells which
  one the module is on.

### Changed
- The download log line says where a download started ("from byte B") and counts the bytes sent to
  the client, not those read over USB.

---

## [2026-12-19] - v0.6.2

**A crash reports itself over Wi-Fi.** v0.6.1 kept the log across a crash, but the crash's own
report (the reason and the backtrace) went only to the UART, which a module on a robot rarely has
plugged in. On the DevKitC clone, one crash came right after a rejoin while a download ran, and
there was nothing to decode.

### Added
- **The crash report in the next start's log.** `LinkLog.c` wraps the panic handler
  (`-Wl,--wrap=esp_panic_handler`, `src/CMakeLists.txt`). Before the usual report, it keeps the
  following in RAM that start-up doesn't clear:
  - the reason (and abort()'s details, such as `task_wdt`);
  - the task running on each core;
  - EXCCAUSE and EXCVADDR;
  - a 12-deep backtrace.

  The next start logs two `crash:` lines. `addr2line -pfiaC -e .pio/build/<env>/firmware.elf
  <addresses>` names the functions, from the same build, so keep its ELF. A deliberate crash
  decoded to the line that called `abort()`.
- **`POST /api/restart?crash=1`** restarts through a crash, to test the report.

---

## [2026-12-19] - v0.6.1

**A module that drops off Wi-Fi comes back, and says why.** A second ESP32-S3-DevKitC clone left the
network partway through big downloads (31 MB logs), then stayed off until it was powered off and
on, which also erased its log. The first clone, on the same network, had run downloads like these
at 620-940 KB/s.

### Added
- **The gateway is pinged every 5 s while joined.** Once it has answered, 30 s with no answer means
  the network dropped the module without telling it (the radio still hears the beacons): the
  module leaves and joins again. `wifi.rejoins` in `/api/status` counts these.
- **Off every network for 5 minutes, the module restarts**, unless a phone is on its access point
  or a flash is running.
- **The log survives a restart.** The ring sits in RAM that start-up doesn't clear. After a
  restart, crash, watchdog or brownout, `/api/log` still shows the lines that led up to it, then a
  line saying what restarted the module. A power-on starts it empty.
- **What started the module**: `link.reset` in `/api/status` (power-on, restart, crash, task
  watchdog, brownout, ...), the first log line, and `link.py status`.
- **A lost network logs its reason**, with the signal 5 s before and the uptime.
  `wifi.drops` counts losses since start-up.
- **A Wi-Fi speed test**: `GET /api/wifi/speed?kb=N`, `link.py speed [--mb N] [--psram]`. The module
  sends a pattern from RAM, or from the download buffer in PSRAM, with no USB or card involved. A
  download that is slow here too is slow on the radio.
- **A transmit power limit**: `POST /api/wifi/txpower` (`dbm=2..20`, 0 for the default 20), `link.py
  wifi --txpower N`. It is saved and applies at once. `wifi.txDbm` and `wifi.txSaved` are in the
  status. A lower limit can steady a board whose supply sags when it transmits.

### Changed
- **A task that holds a core for 5 s now restarts the module** (`CONFIG_ESP_TASK_WDT_PANIC`). Before,
  it only printed a warning on the UART, and a hung module stayed off the network.
- **`link.py` resolves a `.local` name in 70 ms, not 3-7 s.** Asked for any address, Windows also
  waits for an IPv6 one, which the module never gives. `link.py` now asks for IPv4 alone, once, and
  uses that address for every request and the bridge. A hostname is now as quick as an IP, and
  `TEENSYLINK_HOST` no longer needs to be one.

---

## [2026-12-17] - v0.6.0

**Set up from a phone.** Plugged into a unit, the module could already be set up from its access
point's page at http://192.168.4.1/, but you had to know the address, type the network's name,
and the page was lost when Save restarted the module onto the network. Every module's access point
was also called the same.

### Added
- **The page opens by itself** when a phone, tablet or laptop joins the access point.
  `CaptiveDns.c` answers every DNS name with the access point's address while it is up (the
  access point's DHCP already names the module as DNS server), and any page the module doesn't
  have, asked on 192.168.4.1, redirects there (`WebApi.c`'s 404 handler): the phone's "am I
  online?" check (`/generate_204`, `/hotspot-detect.html`, `/connecttest.txt`) lands on the page.
  Asked on the network's address, an unknown page is still a 404.
- **Scan on the page** (`GET /api/wifi/scan`, `link.py wifi --scan`): the networks the module
  hears, strongest first, one tap to pick.
- **Open the access point on request**, beside the network: a page button, `POST /api/wifi/ap`,
  the console's `ap`, `link.py wifi --ap`.
- **`wifi.apSsid` and `wifi.lastFail`** in `/api/status`: the access point's name, and why the last
  try failed in words (not found, check the password, security does not match), also shown by the
  console's `status` and `link.py status`.

### Changed
- **The access point is named after the hostname** (`teensylink` by default, `LINK_HOSTNAME_DEFAULT`
  in `LinkLocal.h`, or the page or console's hostname), taken when it opens. `LINK_AP_SSID` is gone.
- **A network saved while on none is joined at once, with no restart** (`Wifi_JoinNow`), the access
  point kept up, so the page shows where the module went (`http://<hostname>.local/` and its
  address) or why it failed. The console's `wifi` does the same.
- **A new hostname applies at once** to mDNS and DHCP, with no restart; the access point takes it
  the next time it opens.
- **The access point closes when unused**: once the module is on a network, 2 min
  (`kApIdleCloseMs`) after its last client leaves. Before, an access point opened because no saved
  network was in range stayed up after the module found one, until a restart.
- **On a network, the access point takes its channel** instead of asking for channel 6.
- **The page's title and heading are the hostname**, and opened from the access point it puts the
  Wi-Fi set-up first.

### Security
- **The log no longer shows the access point's password.** Every start of the access point logged
  it, and the page shows the log to anyone on the network.

---

## [2026-12-12] - v0.5.1

**Downloads arrive whole.** On an ESP32-S3-DevKitC N16R8 clone, a 12 MB log failed three times
with "data lost: Wi-Fi fell behind", and the two copies that did arrive were each corrupt (291 and
5 bytes) with no error anywhere.

### Why
- **The PSRAM at 80 MHz set bits.** The bytes that differed had a bit set, nearly always bit 2,
  sometimes bit 0, in clusters of up to 6 KB. The module's own SHA-256 of the file, read over USB
  into internal RAM, was the same twice, and the bitwise AND of the two copies matched it. So the
  bits were set in the download buffer, in PSRAM, which neither USB's CRC nor TCP's checksum covers.
- **Pacing had a floor.** A pause of at most 38 ms per 16 KB read cannot take USB below about
  300 KB/s, and Wi-Fi from that board ran at 50-200 KB/s for tens of seconds at a time.

### Fixed
- **PSRAM at 40 MHz** (`sdkconfig.defaults`). The buffer needs about 1 MB/s. Delete
  `sdkconfig.devkitc` / `sdkconfig.xiao` (gitignored) before building, so they are made again from
  the defaults.

### Changed
- **The download reader** (`WebApi.c`): past three quarters full it reads 4 KB at a time, past
  seven eighths 512 bytes, each followed by the 38 ms pause. That takes USB down to about 100 and
  13 KB/s, still inside the Teensy's 50 ms. `MtpHost_SetReadPiece` sets the size of a read's next
  USB transfers (`Usb_MtpInUpTo`). After a loss the reader passes no more data, so what was sent is
  the file's start, unbroken.

### Unreleased tool changes, in the same commit
- **`link.py fetch` checks every file:** after the download, the module reads it again over USB and
  hashes it (`/api/teensy/sd/hash`), and the file is kept only if the SHA-256s match. A mismatch is
  "it changed on the way" and tries again. The check takes about as long as the download;
  `--no-verify` skips it. Up to 3 tries per file, not 2.
- A refused download shows the module's reason ("refused, HTTP 400: ...") instead of "ended short
  after 0 B (HTTPError)".

### Checked
- `pio run -e devkitc`: no warnings. Installed on the DevKitC clone by `link.py ota`.
- At 40 MHz, 4 downloads of the 12 MB file (12-12): every byte matched the copy verified by the
  module's hash, at 520-930 KB/s. The first one's buffer passed three quarters (3.1 MB), so the
  4 KB reads ran. At 80 MHz with the same Wi-Fi, 2 of 2 copies were corrupt.
- Small reads: twice a slow client let the buffer pass seven eighths (3.7 MB). The module read all
  12,165,790 bytes off USB both times, so the Teensy dropped no packet at 512-byte reads.
- `link.py`'s check against a mock module, in one process: a good copy is kept, one with a set bit
  is refused and its `.part` removed, a refusal shows the module's message, and `--no-verify` keeps
  the unchecked copy.
- `link.py fetch` with the check, on the module (12-12, after a power cycle): 6 files, 26.6 MB,
  in 70.6 s including the checks, every SHA-256 matching the card's at the first try. The 25 MB
  file came down at about 665 KB/s and its check took 26 s. Two earlier tries that day ended short
  when Wi-Fi stalled (once with a 5 s send timeout, then 80 % ping loss), and the module dropped
  off the network until the power cycle.

---

## [2026-12-09] - v0.5.0

**Several Wi-Fi networks.** A module that travels between the office and home no longer has to be
told the network each time. Run on a DevKitC clone: from start-up it had the office network's
address in 8 s, and a second network was saved and a test one forgotten without a restart.

### Added
- **Up to 5 saved networks.** At start-up the module scans and joins the strongest saved network
  it hears, trying the others in turn if that one fails (a hidden network is tried too). With
  none joined within 15 s the access point comes up as before, and every 30 s it scans and tries
  again. A network it was on that is gone for 15 s starts the same search.
- **Console:** `networks` lists the saved networks, `forget <name>` removes one; `status` shows
  them.
- **Page:** the saved networks, each with a Forget button.
- **API:** `/api/status` has `wifi.saved` (names only) and `wifi.maxSaved`;
  `POST /api/wifi/forget` (`ssid`).
- **`link.py`:** `wifi --list`, `wifi --forget NAME`; `status` prints the saved networks.

### Changed
- **Adding a network keeps the others** (console `wifi`, the page, `link.py wifi`). Saving a name
  already saved changes its password. The module restarts only when it is on no network or the
  hostname changes; otherwise it stays where it is, and the new network is used the next time it
  looks.
- The console's hostname prompt says that Enter keeps the hostname.
- A network that has accepted the module gets 15 s more to give it an address before the access
  point comes up, at start-up and after a lost network. The office's DHCP server took 9 s, which
  left the 15 s limit under 1 s of margin.

### Fixed
- **A network with several access points:** the module joins the strongest one. It used to take
  the first it found, scanning up from channel 1: at the office that was an access point at
  -75 dBm on channel 1 rather than one at -49 dBm on channel 6, and the weak link dropped beacons
  and an over-the-air update.

### Compatibility
- The network saved by v0.4.0 or earlier is read and kept. The first saved network is still
  written where those versions look, so a rollback to one of them joins it.

---

## [2026-12-08] - v0.4.0

**The first public release.** TeensyLink no longer assumes one robot. It works with any Teensy
4.x sketch, and the few `<K…>` commands it uses are documented, so any firmware can answer them.

### Changed
- **Names.** It is `teensylink.local`, and its access point is `TeensyLink`. A gitignored
  `src/LinkLocal.h` sets your own hostname, access point, password and PROGRAM pin
  (README.md, "Your own settings").
- **`link.py`:**
  - A project keeps its settings in a `teensylink.ini`, found in the current folder or a parent:
    the module's host, where `fetch` puts files, `fetch`'s default patterns, and a reboot command
    sent after every session with the card.
  - `fetch` takes every file at the top of the card unless patterns are given, and puts them in the
    current folder unless `--dest` or `dest` says otherwise.
  - `logs` is now `ls` (`logs` still works).
  - `build_parser()` and `run()` let a project's own script add commands on top of `link.py`.
- **Removed from `link.py`:** `push-policy` and `sync-policies`, which knew one robot's file
  format and config keys. The project that needs them keeps them in its own script on top of
  `link.py`.
- **The page and the messages** speak of the Teensy and its firmware, not of a robot.

### Added
- **README:** what the Teensy's firmware can answer (`<KT>`, `<KP>`, `<KM1>` / `<KM0>`), project
  settings, security, and the license.
- **LICENSE.md:** the PolyForm Noncommercial License 1.0.0.

---

## [2026-12-08] - v0.3.1

**A boot command that is not taken no longer leaves a corrupt image behind.** After a flash wrote
every block, the one boot command went unanswered and the Teensy stayed in its bootloader. The
rollback then wrote the previous image into the same bootloader session. The bootloader erases the
flash once per session, at its first write, so the second image landed on the first one's bits.

### Changed
- **The boot command** is retried for 0.5 s, as teensy_loader_cli does. If the bootloader is still
  on the bus 1.5 s later, the command goes again, up to 3 times; a bootloader that stays fails the
  flash.
- **A fresh bootloader session for every image.** The updater counts the bootloader's attaches and
  writes only into a session that has not taken an image: one it entered by the 134-baud request,
  a PROGRAM pulse, or the button. Otherwise it pulses PROGRAM, then waits 30 s for the button, and
  without a fresh session it fails without writing.
- **`restart`** boots a Teensy already in its bootloader without asking for a fresh session.

---

## [2026-11-26] - v0.3.0

**Files onto the SD card.** The module writes and deletes files on the card through the same MTP
responder it reads from, then reads each file back and compares it by SHA-256.

### Added
- **MtpHost:** put (folders made, a same-named file replaced), delete, look up by path, digest
  (size, CRC-32, SHA-256).
- **HTTP:** `/api/teensy/sd/put`, `/sd/delete`, `/sd/hash`, `/sd/list?path=`, and
  `/api/teensy/query` for one `<K…>` question answered off the serial; `sd.fresh` in the status.
- **`link.py`:** `put`, `rm` (it asks first), `logs --dir`, `ask`.
- **The page:** an upload box.

### Changed
- USB OUT transfers carry up to 8 KB (512 B before). The probe's frame buffer is 256 B.

### Fixed (found on the bench before release)
- **MTP_Teensy's index** is built on a session's first listing; a write before it put the file at
  the top of the card. Open now lists the top once.
- **The card registered twice.** A second file mode without a reboot registers the card again as
  store 1, where a write failed after the delete had worked. Writes and deletes now need store 0.
- **Comparing files.** A file that ends with its own CRC-32 always has the whole-file CRC 2144df1c,
  so files compare by SHA-256.
- **Git Bash paths.** `link.py` refuses a `--dir` that Git Bash turned into a Windows path.

---

## [2026-11-26] - v0.2.0

**The SD card's files over Wi-Fi.** The module reads the Teensy's SD card through the Teensy's own
MTP responder (MTP_Teensy on the MTP + serial USB type) and serves it over HTTP. The four largest
files on the test card (51.1 MB) came across at 758 KB/s, byte-identical to cable copies.

### Added
- **The MTP reader** (`src/MtpHost.c`): `<KM1>`, an MTP session, a listing (GetObjectHandles,
  GetObjectInfo) and reads (GetObject), then `<KM0>`.
- **A paced reader:** a task takes the file off USB into a 4 MB PSRAM buffer that the web server
  sends from, pausing before each 16 KB read past half full, never past the Teensy's 50 ms.
- **HTTP:** `/api/teensy/sd/open`, `/sd/list`, `/sd/file`, `/sd/close`.
- **`link.py`:** `logs`, `fetch` (through a `.part` file, one retry), `sdtest`, `sd-open`,
  `sd-close`. **The page:** the card's files with a download link each.

---

## [2026-11-26] - v0.1.1

**A serial setup console and a Wi-Fi scan.** The first run on a bench board.

### Added
- **Setup console** (`src/Console.c`) on the ESP32's UART: `wifi [ssid]` (the password echoed as
  `*`, never logged), `scan`, `status`, `restart`, `help`.
- **The Wi-Fi failure reason** in the log, once per change (201 not found, 15 / 202 / 204 the
  password).
- **README:** how a clone DevKitC board can power the Teensy over the host port.

---

## [2026-11-24] - v0.1.0

**The first firmware.** An ESP32-S3 as the Teensy's USB host: the USB serial over Wi-Fi, and
firmware updates through PJRC's bootloader with a rollback.

### Added
- **USB host** (`src/UsbLink.c`): the Teensy's USB serial through the CDC-ACM driver, read all the
  time; the 134-baud reboot request; the bootloader's 1088-byte HID block writes.
- **Bridge** (`src/Bridge.c`): TCP port 2323 to the USB serial, raw, both ways.
- **Flashing** (`src/Updater.c`, `src/ImageStore.c`, `src/HexImage.c`): a hex uploaded over HTTP
  into one of two 2 MB slots; the `<KT>` check; the bootloader by the 134-baud request, PROGRAM
  pulses or the button; the blocks; the boot command; the check that the firmware comes back; the
  rollback to the previous good image.
- **Wi-Fi** (`src/WifiLink.c`): a saved network with mDNS; an access point when none is saved or
  found.
- **Web page and HTTP API** (`src/WebApi.c`, `src/index.html`), and the ESP32's own OTA update.
- **`tools/link.py`**, the PC side, and **`tools/test_hex_host.c`**, the parser's host test.
- **Envs:** `devkitc` (ESP32-S3-DevKitC-1 and clones) and `xiao` (Seeed XIAO ESP32S3).
