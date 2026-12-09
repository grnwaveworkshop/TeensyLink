# TeensyLink Changelog

All notable changes to TeensyLink, the ESP32-S3 firmware on a Teensy's USB port, are documented
in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/):
- Every firmware release bumps `LINK_VERSION` (`src/LinkConfig.h`) and adds an entry here, at the
  top, in the same commit.
- Tool-only and doc-only changes go under Unreleased, with no version bump.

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
