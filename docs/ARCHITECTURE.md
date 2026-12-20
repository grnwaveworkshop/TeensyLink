# TeensyLink: architecture

How the firmware and the PC tool work inside, and why. To use TeensyLink, read the
[user manual](USER_MANUAL.md); for wiring, [HARDWARE.md](HARDWARE.md).

## Overview

```
   PC / phone                        ESP32-S3 module                              Teensy 4.x

  link.py, page  --HTTP :80--->  WebApi --+-- ImageStore (2 image slots)
                                          +-- Updater ----+
                                          +-- MtpHost ----+                    +-- USB serial (the sketch)
                                          +-- TeensyProbe +--> UsbLink ==USB==>+-- MTP (the SD card)
  term, any tool --TCP :2323-->  Bridge ------------------+      |             +-- bootloader (HalfKay)
                                                                 |
                                          Updater ---------------+--GPIO4----> Program pin

                                 WifiLink, CaptiveDns, Console, LinkLog
```

The ESP32-S3 is a USB **host**, as a PC is. The Teensy shows it one of two devices: the running sketch
(USB serial, perhaps MTP beside it), or PJRC's bootloader. Every feature is a conversation with one of
those. The sketch needs no library and no change, except for the optional
[commands](USER_MANUAL.md#what-your-sketch-can-answer).

Three rules shape the design:

- **The Teensy never waits for Wi-Fi.** Its serial output is read all the time and dropped if nobody
  takes it.
- **A flash can always be undone.** The running image stays in the module until its replacement has
  proved itself.
- **The module must come back by itself.** It is meant to be built into things that have no other port.

## Source files

| File | Does |
|---|---|
| `src/main.c` | Start-up order |
| `src/LinkConfig.h` | Version, Program pin, port, names, the Teensy's flash constants; reads `src/LinkLocal.h` |
| `src/UsbLink.c` | The USB host: finds the Teensy, its serial (CDC-ACM), the MTP bulk pair, the bootloader's reports, the 134-baud request |
| `src/Updater.c` | Flash, rollback, restart, bootloader: the sequence and its checks |
| `src/ImageStore.c` | The two image slots and their metadata |
| `src/HexImage.c` | Intel HEX parser and CRC-32. Pure C, tested on the PC |
| `src/TeensyProbe.c` | Sends a `<...>` question and picks the reply out of the serial output |
| `src/MtpHost.c` | The SD card through MTP: open, list, read, write, delete |
| `src/Bridge.c` | TCP port 2323 |
| `src/WifiLink.c` | Saved networks, joining, the access point, mDNS, the gateway check |
| `src/CaptiveDns.c` | Answers every name with the module's address while the access point is up, so a phone opens the page by itself |
| `src/WebApi.c`, `src/index.html` | The HTTP API and the page |
| `src/Console.c` | The set-up console on the ESP32's UART |
| `src/LinkLog.c` | The log that survives a restart, the crash report, the reason for the last start |
| `tools/link.py` | The PC tool |
| `tools/test_hex_host.c`, `tools/test_com.py` | Tests that run on a PC |

Each header describes its module's interface in its first lines.

## Tasks

| Task | Priority | Started by | Job |
|---|---|---|---|
| `usb_lib`, `usb_client`, `usb_mgr` | 10, 9, 8 | UsbLink | The USB host library, its events, and attaching or detaching the Teensy |
| `mtp_read` | 7 | WebApi | Reads a download off USB into the PSRAM buffer |
| `bridge_tx` | 6 | Bridge | Teensy output to the TCP client |
| `bridge` | 5 | Bridge | Accepts clients; their bytes to the Teensy |
| `updater` | 4 | Updater | One job at a time |
| `wifi` | 4 | WifiLink | Scans, joins, the access point, the gateway check: all in one task, so they never overlap |
| `console`, `dns` | 3 | Console, CaptiveDns | The UART console; DNS on the access point |

ESP-IDF adds its own, among them the HTTP server's task. That server runs **one request at a time**, so a
download or an upload holds the page and the API until it ends. The bridge has its own tasks and is not
affected. USB runs above Wi-Fi's work, because the Teensy gives up quickly when the host is late.

**Start-up:** release the Program pin first, whatever else fails; then NVS, the log, the console, the
image store, USB, Wi-Fi, the bridge, the web server, DNS. A module that gets that far marks its own
firmware as good; an over-the-air update that does not is undone at the next restart.

## Storage

The flash is laid out for 8 MB (`partitions.csv`), so one table fits every board:

| Partition | Size | Holds |
|---|---|---|
| `nvs` | 24 KB | Namespace `wifi`: networks, hostname, transmit power. Namespace `img`: the slots' metadata, which slot runs |
| `otadata`, `phy_init` | 12 KB | ESP-IDF's own |
| `ota_0`, `ota_1` | 1.9 MB each | The module's firmware, current and previous |
| `teensy0`, `teensy1` | 2 MB each | Two Teensy images. 2 MB is the largest sketch TeensyLink takes |

The log and the crash note sit in RAM that start-up does not clear: they survive a restart, not a power
cut.

## The serial bridge

```
Teensy -> CDC driver's task -> 16 KB stream buffer -> bridge_tx -> TCP client
TCP client -> bridge -> USB write (1 s timeout) -> Teensy
```

- Raw bytes, no framing and no Telnet. One client at a time, and **a new one replaces the old**, so a
  client that vanished can never lock others out. Keepalive notices a vanished one in about 11 s.
- With no client, or one that falls behind, the Teensy's output is dropped and counted (`dropped`).
- Towards the Teensy, USB's own flow control applies: if the sketch does not read, the write waits up to
  1 s, then those bytes are lost.
- The TCP connection stays open while the Teensy restarts. What a client sends then is lost.
- `TeensyProbe` listens to the same output, so a question through `/api/teensy/query` works beside a
  client. Both write to one serial port, though: bytes typed at that moment can land inside a command.

**Reconnecting.** Two programs that both reconnect by themselves would throw each other out for ever.
`link.py com` therefore reconnects only when `/api/status` shows no client. Do the same in a program of
your own.

## How a flash works

1. **Upload.** The hex is parsed as it arrives, every line's checksum is checked, and the image goes to
   the slot the Teensy is *not* running. `link.py` then compares size, CRC-32 and block count with its
   own.
2. **Check.** If the Teensy's USB serial is open, the module asks `<KT>`.
   - State 1 (a loop running) or 2 (armed) refuses the flash. So does no reply, and no Teensy on the port.
   - `force` overrides all of these.
3. **Bootloader.** Each step runs only if the one before it failed:
   1. the 134-baud request, then 3 s;
   2. a Program pulse of 100 ms, then 3 s, twice;
   3. 30 s for a hand on the button.

   The write needs a bootloader session that **has not taken an image yet**. The bootloader erases the
   flash once per session, at its first write, so a second image in the same session would land on the
   first one's bits. A bootloader already running when the module starts counts as used.
4. **Write.** One 1088-byte HID report per 1024-byte block. Blank blocks after the first are skipped, as
   `teensy_loader_cli` does. The first five writes may take up to 45 s (the erase), the others 2 s. Then
   comes the boot command, retried if the bootloader is still there after 1.5 s, up to 3 times.
5. **Check after boot.** The USB serial must return within 15 s. With check `kp`, the sketch must also
   answer `<KP>` within 20 s. `auto` means `kp` if it answered `<KT>` in step 2, otherwise `serial`.
6. **Result.** On success, the slot becomes *good* and *running*. On failure it becomes *failed*, and the
   other good slot is written the same way. A bad image may not answer the 134-baud request, and a boot
   command that was not taken leaves a used session. In both cases the rollback needs the Program wire or
   the button; without either, it writes nothing.

A restart is steps 2 and 3 followed by the boot command, with no write, so nothing is erased.

**The 134-baud request** is how PJRC's own tools start the bootloader: the host sets the USB serial to
134 baud, and the Teensy's USB interrupt acts on it. It works even when `loop()` is stuck, but not when
interrupts are off or the sketch has no USB serial.

## How the SD card works

The module is an MTP initiator on the Teensy's MTP interface, and serves the files over HTTP. MTP_Teensy
has needs that were found on the bench:

- **Packets on time.** The Teensy queues four 64-byte packets and drops the next one if the host stops
  reading for 50 ms. So `mtp_read` takes a file off USB into a 4 MB buffer in PSRAM, and the web server
  sends from it. Past half full, it pauses before each 16 KB read, never past those 50 ms. Past three
  quarters it reads 4 KB at a time, past seven eighths 512 bytes, down to about 13 KB/s. If the buffer
  still fills, the download ends short with its start unbroken, and `link.py` goes on from there.
- **No GetPartialObject.** MTP_Teensy's version (as of 2024-09) sends the wrong bytes for an offset
  above 0. A download from byte B therefore reads the file from the start and drops the first B bytes,
  about 1 s per MB.
- **The file in memory first.** MTP_Teensy gives up on a file when a packet is more than 100 ms late, so
  an upload is held whole in PSRAM before it goes out over USB.
- **A listing before a write.** The library builds its index on a session's first listing. A write before
  that put the file at the top of the card instead of in its folder, so the module lists the top when it
  opens the card.
- **Store 0.** A second `addFilesystem` makes the card store 1, where a delete worked and the write after
  it failed. The module refuses to write there (`sd.fresh` in the status).
- **A delete before a replace.** The library reuses a same-named entry without opening the file for
  writing, and FAT ignores case. The module deletes the old file first.
- **SHA-256 to compare.** A file that ends with its own CRC-32 always has the same whole-file CRC, so CRC
  proves nothing there.
- **PSRAM at 40 MHz.** At 80 MHz, one N16R8 clone flipped bits in downloads passing through its PSRAM,
  where neither USB's nor TCP's checks look. At 40 MHz, four copies of a 12 MB file came through whole.

**Speed.** USB reads about 1,060 KB/s, about all that 12 Mbit/s carries. Wi-Fi is the slower side, at 620
to 940 KB/s. Writing runs at about 700 KB/s, plus the read-back check. A board without PSRAM has at most
56 KB to buffer with.

## Wi-Fi

One task does everything, so a scan, a join and the access point never run into each other.

- **Joining.** Scan, then try the saved networks it hears, strongest first, or every saved one if it
  hears none (a hidden network). After 15 s without an address the access point opens beside the client,
  and the module tries again every 30 s.
- **The access point** is WPA2, named after the hostname. It closes 2 min after its last client leaves,
  once the module is on a network.
- **A silent drop.** Some networks stop forwarding without sending a disconnect. The module pings its
  gateway every 5 s, and after 30 s without an answer it leaves and joins again.
- **Last resorts.** Off every network for 5 min: restart, unless a phone is on the access point or a
  flash runs. A task that holds a core for 5 s: restart, by the task watchdog.
- **mDNS** gives `<hostname>.local`. It answers IPv4 only. Windows waits 3 to 7 s for the IPv6 answer
  that never comes, so `link.py` asks for IPv4 alone.

## HTTP API

All on port 80, with no authentication. Replies are JSON unless noted: `{"ok": true, "message": ...}`, or
the data itself. The list is also at the top of `src/WebApi.h`.

| Request | Does |
|---|---|
| `GET /api/status` | Everything: `link`, `wifi`, `teensy`, `sd`, `bridge`, `slots`, `updater` |
| `GET /api/log` | The module's log, as text |
| `POST /api/teensy/upload?name=N` | Body: the hex. Parsed and stored in a slot |
| `POST /api/teensy/flash?slot=&force=&check=` | `check`: `auto`, `serial` or `kp`. Default slot: the last upload |
| `POST /api/teensy/rollback?force=` | Flash the previous good image |
| `POST /api/teensy/restart?force=` | Restart through the bootloader |
| `POST /api/teensy/bootloader?force=` | Enter the bootloader and stay |
| `GET /api/teensy/query?cmd=&reply=[&timeout=][&resend=]` | One question; `reply` is the start of the answer. Times in ms |
| `POST /api/teensy/sd/open`, `.../sd/close` | `<KM1>`, `<KM0>` |
| `GET /api/teensy/sd/list?path=/D` or `?parent=H` | A folder; default the top |
| `GET /api/teensy/sd/file?h=H[&from=B]` | The file's bytes. `Range: bytes=B-` works too (`curl -C -`) |
| `GET /api/teensy/sd/file?h=H&discard=1` | Reads the file over USB and drops it: a speed test |
| `GET /api/teensy/sd/hash?h=H` or `?path=` | Size, CRC-32 and SHA-256, read over USB by the module |
| `POST /api/teensy/sd/put?dir=&name=[&modified=]` | Body: the file. Written, read back, compared |
| `POST /api/teensy/sd/delete?h=H` or `?path=` | Deletes a file |
| `POST /api/wifi` | Form: `ssid`, `pass`, `host` |
| `GET /api/wifi/scan`, `POST /api/wifi/forget`, `.../ap`, `.../txpower` | Scan; forget (`ssid`); open the access point; transmit limit (`dbm`) |
| `GET /api/wifi/speed?kb=N[&psram=1]` | N KB of a pattern, for timing |
| `POST /api/ota` | Body: the module's `firmware.bin`; it restarts |
| `POST /api/restart` | Restarts the module (`?crash=1` through a crash, to test the report) |

A flash runs in the background: poll `/api/status` until `updater.busy` is false. While the SD card is
open, a flash is refused. From the access point's address, any other path redirects to the page, which is
what makes a phone open it.

## link.py

One file, standard library only, in four layers: the hex parser (the same rules as `HexImage.c`); `Link`
(HTTP, with the address looked up once); helpers such as `CardSession` and `download`; and one `cmd_...`
function per command, registered in `build_parser()`. It can be imported:
[LINK_PY.md](LINK_PY.md#adding-your-own-commands).

`com` carries bytes between the module and a serial port on the PC. `PtyPort` makes a pseudo-terminal on
Linux and macOS; `PairPort` opens one end of a virtual COM pair on Windows; `serve_port()` is the same
for both.

## When the module crashes

`LinkLog.c` wraps the panic handler. It notes the reason, the task on each core and a backtrace in RAM
that start-up keeps, and the next start logs them as two `crash:` lines. To read the backtrace, with the
xtensa toolchain's `addr2line` and the ELF **of the build that crashed**:

```
xtensa-esp32s3-elf-addr2line -pfiaC -e .pio/build/<env>/firmware.elf <addresses>
```

## Tests

**On a PC:**

```
python -m unittest tools/test_com.py
gcc -std=c11 -O2 -Wall -Wextra -Isrc tools/test_hex_host.c src/HexImage.c -o tools/build/test_hex
tools/build/test_hex path/to/firmware.hex
```

The hex test's size, CRC and block count must match `link.py info` on the same file.

**On the bench**, after changing USB or flash code:

1. **Enumerate.** The module's log shows `device 16c0:04xx`, then `Teensy: serial`.
2. **Bridge.** `link.py term`, then `link.py rate` with a stream running.
3. **Bootloader.** `link.py bootloader --force` gives `Teensy: bootloader`; `restart --force` leaves it.
4. **Flash.** A blink (`--force --check serial`), then a sketch that answers `<KT>` and `<KP>`.
5. **Recovery.** Flash a sketch whose USB is dead, such as `__disable_irq(); while (1) {}` at the top of
   `setup()`. The module must roll back, and it needs the Program wire for that.

**What has been run** (v0.6.3, a DevKitC clone with a Teensy 4.1):

| Test | Result |
|---|---|
| Flash over Wi-Fi, 334 KB | 11 s: 5.9 s to upload and store, 4.6 s to write, boot and answer `<KP>` |
| Serial bridge | 100 Hz telemetry at 11.4 KB/s, nothing lost; `<KP>` answered in 10-31 ms |
| Download, 51.1 MB | 67 s, identical to a copy over USB |
| Upload, 2 MB | 6.6 s, including the read-back |
| Download on a poor network, 31.3 MB | through two Wi-Fi drops in 283 s |
| The module's own update | 12 s |
| **Not run** | Recovery (bench step 5), the phone set-up page, the XIAO, Teensy 4.0 and MicroMod, `link.py com` with a Windows driver |

**An open problem:** one clone, on a busy channel with a strong signal, sends at anything from 17 to
1061 KB/s, and under load its network sometimes stops answering it. It rejoins by itself within 30 s, and
downloads go on.

## Limits

- USB runs at full speed, 12 Mbit/s: the ESP32-S3's host has no high speed.
- A Teensy image is at most 2 MB.
- An upload to the SD card is at most about 3.5 MB on a board with 8 MB of PSRAM, once a download has
  claimed its 4 MB buffer.
- There is no authentication. Anyone who can reach the module can use all of it.
