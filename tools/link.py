"""link.py - the PC side of TeensyLink: flash a Teensy 4.x over Wi-Fi, use its USB serial over
TCP, and reach its SD card through MTP. Python 3.8 or later, standard library only (but `com` on
Windows needs pyserial).

    py tools/link.py status                               the module, the Teensy, the image slots
    py tools/link.py flash firmware.hex                   upload, flash, check; rolls back on failure
    py tools/link.py flash firmware.hex --force --check serial   a sketch that does not answer <KT>
    py tools/link.py rollback                             the previous good image
    py tools/link.py restart | bootloader                 through the bootloader
    py tools/link.py info firmware.hex                    size, CRC, blocks (computed here)
    py tools/link.py term                                 the USB serial as a terminal (Ctrl-] quits)
    py tools/link.py com [COM21]                          the USB serial as a serial port, for other programs
    py tools/link.py rate --seconds 10                    Teensy -> PC throughput
    py tools/link.py speed [--mb 30] [--psram]            Wi-Fi alone: the module sends, timed here
    py tools/link.py wifi --txpower 13                    limit the transmit power (saved; 0: default)
    py tools/link.py log | ota firmware.bin                the module itself
    py tools/link.py wifi --ssid S --password P            add a network (up to 5 are kept)
    py tools/link.py wifi --list | wifi --forget S         the saved networks
    py tools/link.py wifi --scan | wifi --ap               the networks it hears; open its access point
    py tools/link.py ls [--dir /data]                     list the SD card
    py tools/link.py fetch [--new] ["*.csv"]              download files
    py tools/link.py put settings.ini [--dir /]           copy files onto the card
    py tools/link.py rm "old_*" [--dir /]                 delete files (asks first)
    py tools/link.py ask "<KP>" "<KP,"                    one question to the Teensy's firmware

Settings come from the command line, then the environment (TEENSYLINK_HOST), then the nearest
teensylink.ini (this folder or a parent), then the defaults: teensylink.local, files into the
current folder. The guide to every command is docs/LINK_PY.md.
"""

import argparse
import configparser
import fnmatch
import http.client
import json
import os
import re
import hashlib
import socket
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import zlib

FLASH_BASE = 0x60000000
CODE_SIZE = 8126464
BLOCK = 1024
BRIDGE_PORT = 2323


# ---- the image, by the same rules as the module (src/HexImage.c) ----

def parse_hex(path):
    """Returns (image bytes from offset 0, blocks the flash writes). Raises ValueError."""
    image = bytearray(b"\xff" * CODE_SIZE)
    end = 0
    ext = 0
    eof = False
    with open(path, "r", encoding="ascii", errors="replace") as f:
        for lineno, line in enumerate(f, 1):
            line = line.strip()
            if not line:
                continue
            if eof:
                break
            if not line.startswith(":") or len(line) < 11 or len(line) % 2 == 0:
                raise ValueError(f"line {lineno}: not an Intel HEX line")
            try:
                rec = bytes.fromhex(line[1:])
            except ValueError:
                raise ValueError(f"line {lineno}: not an Intel HEX line") from None
            n, addr, rtype, data = rec[0], (rec[1] << 8) | rec[2], rec[3], rec[4:-1]
            if len(rec) != n + 5:
                raise ValueError(f"line {lineno}: length byte does not match")
            if sum(rec) & 0xFF:
                raise ValueError(f"line {lineno}: checksum wrong")
            if rtype == 0x00:
                off = ext + addr
                if off + n > CODE_SIZE:
                    raise ValueError(f"line {lineno}: data outside the Teensy's flash")
                image[off:off + n] = data
                end = max(end, off + n)
            elif rtype == 0x01:
                eof = True
            elif rtype == 0x02:
                ext = ((data[0] << 8) | data[1]) << 4
            elif rtype == 0x04:
                ext = ((data[0] << 8) | data[1]) << 16
                if FLASH_BASE <= ext < FLASH_BASE + CODE_SIZE:
                    ext -= FLASH_BASE
            elif rtype in (0x03, 0x05):
                pass
            else:
                raise ValueError(f"line {lineno}: unknown record type {rtype:02x}")
    if not eof:
        raise ValueError("no end-of-file record (file cut short?)")
    if end == 0:
        raise ValueError("no data in the file")
    image = bytes(image[:end])
    blocks = sum(1 for a in range(0, end, BLOCK)
                 if a == 0 or image[a:a + BLOCK].strip(b"\xff"))
    return image, blocks


# ---- HTTP ----

def resolve(host):
    """host's IPv4 address, looked up once. Asked for any address, Windows also waits for an IPv6
    one, which the module never gives: 2.7-7.3 s for a .local name, against none for IPv4 alone.
    An address, or a name that does not resolve, comes back as it is."""
    try:
        socket.inet_pton(socket.AF_INET, host)
        return host
    except OSError:
        pass
    try:
        return socket.getaddrinfo(host, None, socket.AF_INET, socket.SOCK_STREAM)[0][4][0]
    except OSError:
        return host


class Link:
    def __init__(self, host):
        self.host = host
        self.addr = resolve(host)  # every request and the bridge go here
        self.base = f"http://{self.addr}"

    def post(self, path, body=b"", timeout=30):
        req = urllib.request.Request(self.base + path, data=body, method="POST")
        try:
            with urllib.request.urlopen(req, timeout=timeout) as r:
                return json.loads(r.read())
        except urllib.error.HTTPError as e:
            try:
                return json.loads(e.read())
            except ValueError:
                return {"ok": False, "message": f"HTTP {e.code}"}
        except (urllib.error.URLError, socket.timeout, ConnectionError) as e:
            sys.exit(f"no answer from {self.host}: {e}")

    def get(self, path, timeout=10):
        try:
            with urllib.request.urlopen(self.base + path, timeout=timeout) as r:
                data = r.read()
        except (urllib.error.URLError, socket.timeout, ConnectionError) as e:
            sys.exit(f"no answer from {self.host}: {e}")
        return json.loads(data) if path == "/api/status" else data.decode("utf-8", "replace")

    def status(self):
        return self.get("/api/status")

    def get_json(self, path, timeout=60):
        try:
            with urllib.request.urlopen(self.base + path, timeout=timeout) as r:
                return json.loads(r.read())
        except urllib.error.HTTPError as e:
            try:
                return json.loads(e.read())
            except ValueError:
                return {"ok": False, "message": f"HTTP {e.code}"}
        except (urllib.error.URLError, socket.timeout, ConnectionError) as e:
            sys.exit(f"no answer from {self.host}: {e}")


def job_query(args):
    q = {"force": int(getattr(args, "force", False))}
    if getattr(args, "check", None):
        q["check"] = args.check
    return urllib.parse.urlencode(q)


def wait_for_job(link):
    """Prints the updater's progress until it is idle. Returns its result (True = ok)."""
    last = None
    on_bar = False  # the cursor is on the progress bar's line
    time.sleep(0.3)
    while True:
        u = link.status()["updater"]
        if not u["busy"]:
            if on_bar:
                print()
            msg = u["message"]
            if not msg.endswith(" s)"):  # a flash's message carries its own time
                msg += f" ({u['elapsedMs'] / 1000:.1f} s)"
            print(f"{'ok' if u['ok'] else 'FAILED'}: {msg}")
            return u["ok"]
        writing = u["phase"] == "writing" and u["blocksTotal"] > 0
        if writing:
            done, total = u["blocksDone"], u["blocksTotal"]
            line = f"writing [{'#' * int(30 * done / total):<30}] {done}/{total}"
        else:
            line = f"{u['phase']}: {u['message']}"
        if line != last:
            if on_bar and not writing:
                print()
            print(f"  {line:<70}", end="\r" if writing else "\n", flush=True)
            on_bar = writing
            last = line
        time.sleep(0.25)


# ---- commands ----

def cmd_status(link, args):
    s = link.status()
    w, t, b, u = s["wifi"], s["teensy"], s["bridge"], s["updater"]
    started = f", started by {s['link']['reset']}" if s["link"].get("reset") else ""
    print(f"TeensyLink {s['link']['version']}, up {s['link']['uptimeS']} s{started}, {w['hostname']}.local")
    via = f", access point {w['bssid']} on channel {w['ch']}" if w.get("bssid") else ""
    net = f"on {w['ssid']} as {w['ip']} ({w['rssi']} dBm{via})" if w["connected"] else \
        (f"not on {w['ssid']}" if w["ssid"] else "no network saved")
    ap = (f", access point {w['apSsid']} on" if w.get("apSsid") else ", access point on") if w["ap"] else ""
    print(f"Wi-Fi:   {net}{ap}")
    if "txDbm" in w:
        limit = "saved" if w["txSaved"] else "the default"
        print(f"         transmit at most {w['txDbm']} dBm ({limit}); {w['drops']} drops since start-up"
              + (f", {w['rejoins']} of them for a silent gateway" if w["rejoins"] else ""))
    if not w["connected"] and w.get("lastFail"):
        print(f"         {w['lastFail']}")
    if "saved" in w:
        print(f"Saved:   {', '.join(w['saved']) or 'none'}")
    print(f"Teensy:  {t['state']}" + (f" (PID {t['pid']})" if t["pid"] != "0000" else ""))
    sd = s.get("sd", {})
    if sd:
        print(f"SD card: {'open (MTP file mode)' if sd['open'] else 'closed'}"
              f"{'' if sd['mtp'] else '; no MTP interface'}")
    print(f"Bridge:  port {b['port']}, {b['client'] or 'no client'}; in {b['toTeensy']} B, "
          f"out {b['fromTeensy']} B, dropped {b['dropped']} B")
    for sl in s["slots"]:
        if sl["state"] == "empty":
            print(f"Slot {sl['slot']}:  empty")
            continue
        kp = f", <KP> {sl['fwVersion']}" if sl["fwVersion"] else ""
        print(f"Slot {sl['slot']}:  {sl['name']}: {sl['state']}, {sl['size']} bytes, {sl['blocks']} blocks, "
              f"crc {sl['crc']}{kp}{'  <- running' if sl['current'] else ''}")
    last = f"{u['job']} {'ok' if u['ok'] else 'failed'}: {u['message']}" if u["message"] else "none"
    print(f"Updater: {'busy, ' + u['phase'] if u['busy'] else 'idle'}; last {last}")
    return 0


def cmd_info(link, args):
    image, blocks = parse_hex(args.hex)
    print(f"{args.hex}: {len(image)} bytes, crc32 {zlib.crc32(image):08x}, {blocks} blocks to write")
    return 0


def upload(link, path):
    image, blocks = parse_hex(path)
    crc = zlib.crc32(image)
    with open(path, "rb") as f:
        body = f.read()
    name = os.path.basename(path)
    print(f"upload {name}: {len(image)} bytes, crc32 {crc:08x}, {blocks} blocks")
    t0 = time.time()
    r = link.post("/api/teensy/upload?" + urllib.parse.urlencode({"name": name}), body, timeout=120)
    if not r.get("ok"):
        sys.exit(f"upload refused: {r.get('message')}")
    if r["size"] != len(image) or int(r["crc"], 16) != crc or r["blocks"] != blocks:
        sys.exit(f"the module stored a different image (size {r['size']}, crc {r['crc']}, "
                 f"blocks {r['blocks']}): not flashed")
    print(f"  stored in slot {r['slot']} ({time.time() - t0:.1f} s)")
    return r["slot"]


def cmd_upload(link, args):
    upload(link, args.hex)
    return 0


def cmd_flash(link, args):
    slot = upload(link, args.hex) if args.hex else None
    q = job_query(args) + (f"&slot={slot}" if slot is not None else "")
    r = link.post("/api/teensy/flash?" + q)
    if not r.get("ok"):
        sys.exit(f"flash refused: {r.get('message')}")
    return 0 if wait_for_job(link) else 1


def simple_job(kind):
    def run(link, args):
        r = link.post(f"/api/teensy/{kind}?" + job_query(args))
        if not r.get("ok"):
            sys.exit(f"{kind} refused: {r.get('message')}")
        return 0 if wait_for_job(link) else 1
    return run


def cmd_log(link, args):
    sys.stdout.write(link.get("/api/log"))
    return 0


def cmd_ota(link, args):
    with open(args.bin, "rb") as f:
        body = f.read()
    print(f"send {args.bin} ({len(body)} bytes) to the ESP32")
    r = link.post("/api/ota", body, timeout=120)
    print(r.get("message"))
    return 0 if r.get("ok") else 1


def cmd_wifi(link, args):
    if args.scan:
        r = link.get_json("/api/wifi/scan")
        if not r.get("ok"):
            print(r.get("message"))
            return 1
        seen = set()
        for n in r["networks"]:  # strongest first: one line per name
            if n["ssid"] in seen:
                continue
            seen.add(n["ssid"])
            print(f"{n['rssi']:5d} dBm  ch {n['ch']:2d}  {n.get('bssid', ''):17}  {n['auth']:<16} "
                  f"{n['ssid'] or '(hidden)'}")
        return 0
    if args.ap:
        r = link.post("/api/wifi/ap")
        print(r.get("message"))
        return 0 if r.get("ok") else 1
    if args.list:
        w = link.status()["wifi"]
        if "saved" not in w:
            print("this module keeps one network (TeensyLink 0.4.0 or earlier):", w["ssid"] or "none")
            return 0
        for name in w["saved"]:
            print(name + ("   <- joined" if w["connected"] and w["ssid"] == name else ""))
        print(f"{len(w['saved'])} of {w.get('maxSaved', 5)} saved")
        return 0
    if args.forget:
        r = link.post("/api/wifi/forget", urllib.parse.urlencode({"ssid": args.forget}).encode())
        print(r.get("message"))
        return 0 if r.get("ok") else 1
    if args.txpower is not None:
        r = link.post("/api/wifi/txpower", urllib.parse.urlencode({"dbm": args.txpower}).encode())
        print(r.get("message"))
        return 0 if r.get("ok") else 1
    if not args.ssid and not args.hostname:
        print("wifi: give --ssid (and --password), --hostname, --list, --forget, --scan, --ap or --txpower",
              file=sys.stderr)
        return 2
    form = {"ssid": args.ssid or "", "pass": args.password or ""}
    if args.hostname:
        form["host"] = args.hostname
    r = link.post("/api/wifi", urllib.parse.urlencode(form).encode())
    print(r.get("message"))
    return 0 if r.get("ok") else 1


def cmd_speed(link, args):
    """The module sends args.mb MB from RAM (or PSRAM): KB/s each second, the slowest second, the total.
    A download that is slow here too is slow on the radio, not on USB or the card."""
    kb = max(1, int(args.mb * 1024))
    url = f"{link.base}/api/wifi/speed?kb={kb}" + ("&psram=1" if args.psram else "")
    total = kb * 1024
    got = 0
    t0 = time.time()
    last_t, last_got = t0, 0
    rates = []
    err = None
    try:
        with urllib.request.urlopen(url, timeout=30) as r:
            while True:
                chunk = r.read(65536)
                if not chunk:
                    break
                got += len(chunk)
                now = time.time()
                if now - last_t >= 1.0:
                    rate = (got - last_got) / 1e3 / (now - last_t)
                    rates.append(rate)
                    print(f"  {now - t0:6.1f} s  {got / 1e6:7.2f} MB  {rate:6.0f} KB/s", flush=True)
                    last_t, last_got = now, got
    except (urllib.error.URLError, socket.timeout, ConnectionError, OSError, http.client.HTTPException) as e:
        err = type(e).__name__
    dt = time.time() - t0
    slowest = f", slowest second {min(rates):.0f} KB/s" if rates else ""
    print(f"{'from PSRAM' if args.psram else 'from RAM'}: {got / 1e6:.2f} of {total / 1e6:.2f} MB in {dt:.1f} s, "
          f"{got / 1e3 / max(dt, 1e-3):.0f} KB/s{slowest}" + (f"; ended short ({err})" if err or got != total else ""))
    return 0 if got == total else 1


def cmd_restart_esp(link, args):
    r = link.post("/api/restart")
    print(r.get("message"))
    return 0 if r.get("ok") else 1


def connect(host):
    try:
        return socket.create_connection((host, BRIDGE_PORT), timeout=5)
    except OSError as e:
        sys.exit(f"cannot reach {host}:{BRIDGE_PORT}: {e}")


def cmd_term(link, args):
    s = connect(link.addr)
    s.settimeout(None)
    if os.name == "nt":
        os.system("")  # VT100 sequences in the Windows console
    print(f"connected to {link.host}:{BRIDGE_PORT}; Ctrl-] quits")
    stop = threading.Event()

    def reader():
        while not stop.is_set():
            try:
                data = s.recv(4096)
            except OSError:
                break
            if not data:
                break
            sys.stdout.write(data.decode("utf-8", "replace"))
            sys.stdout.flush()
        stop.set()

    threading.Thread(target=reader, daemon=True).start()
    try:
        if os.name == "nt":
            import msvcrt
            while not stop.is_set():
                if not msvcrt.kbhit():
                    time.sleep(0.01)
                    continue
                ch = msvcrt.getwch()
                if ch == "\x1d":
                    break
                if ch in ("\x00", "\xe0"):  # arrow and function keys: not sent
                    msvcrt.getwch()
                    continue
                s.sendall(ch.encode("utf-8"))
        else:
            for line in sys.stdin:
                s.sendall(line.replace("\n", "\r\n").encode())
    except KeyboardInterrupt:
        pass
    stop.set()
    s.close()
    print("\nclosed")
    return 0


# ---- the USB serial as a serial port on this computer ----

class PtyPort:
    """Linux and macOS: a new serial port of our own, a pseudo-terminal. No driver needed."""

    def __init__(self, alias=None):
        import tty
        self.master, self.slave = os.openpty()
        tty.setraw(self.slave)               # bytes as they are: no echo, no line editing
        os.set_blocking(self.master, False)
        self.name = os.ttyname(self.slave)   # our own hold on it keeps it alive between programs
        self.alias = None
        if alias:
            if os.path.islink(alias):
                os.unlink(alias)
            os.symlink(self.name, alias)
            self.alias = alias
        self.where = f"open {alias or self.name} in your program"

    def read(self):
        """What the program sent; b"" after a short wait with nothing."""
        import select
        if not select.select([self.master], [], [], 0.2)[0]:
            return b""
        return os.read(self.master, 4096)

    def write(self, data):
        """Gives data to the program. Returns the bytes taken: fewer when nobody reads."""
        try:
            return os.write(self.master, data)
        except BlockingIOError:
            return 0

    def close(self):
        if self.alias and os.path.islink(self.alias):
            os.unlink(self.alias)
        os.close(self.master)
        os.close(self.slave)


class PairPort:
    """Windows: one end of a virtual COM port pair (a driver makes the pair); the program opens the
    other end."""

    def __init__(self, port):
        try:
            import serial
        except ImportError:
            raise ValueError("this command needs pyserial on Windows: py -m pip install pyserial") from None
        self.errors = serial.SerialException
        self.timeout_error = serial.SerialTimeoutException
        try:
            self.ser = serial.serial_for_url(port, baudrate=115200, timeout=0.2, write_timeout=0.1)
        except serial.SerialException as e:
            raise ValueError(f"cannot open {port}: {e}") from None
        self.where = f"open the other port of {port}'s pair in your program"

    def read(self):
        return self.ser.read(self.ser.in_waiting or 1)

    def write(self, data):
        try:
            return self.ser.write(data)
        except self.timeout_error:           # no program has the other end open
            return 0

    def close(self):
        self.ser.close()


def bridge_client(link):
    """The address of whoever holds the module's port 2323, "" if nobody, None if it does not say."""
    try:
        with urllib.request.urlopen(link.base + "/api/status", timeout=5) as r:
            return json.loads(r.read())["bridge"]["client"]
    except (OSError, ValueError, KeyError, http.client.HTTPException):
        return None


def keepalive(s):
    """Notices a module that lost power or Wi-Fi: asks after 5 s of silence, gives up ~11 s in."""
    s.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
    for name, value in (("TCP_KEEPIDLE", 5), ("TCP_KEEPINTVL", 2), ("TCP_KEEPCNT", 3)):
        if hasattr(socket, name):
            try:
                s.setsockopt(socket.IPPROTO_TCP, getattr(socket, name), value)
            except OSError:
                pass


def serve_port(link, port, stop, say=print, retry_s=3.0, port_number=BRIDGE_PORT):
    """Carries bytes between `port` and the module until `stop` is set. A lost link is taken up
    again by itself, but never from another program: the module serves one client at a time and a
    new one replaces the old, so two that both reconnect would throw each other out for ever."""
    current = {"sock": None}

    def to_module():
        while not stop.is_set():
            try:
                data = port.read()
            except Exception as e:  # noqa: BLE001 - pyserial and the OS raise their own kinds
                if not stop.is_set():
                    say(f"the serial port failed: {e}")
                    stop.set()
                break
            s = current["sock"]
            if data and s is not None:       # with no link, what the program sends is lost
                try:
                    s.sendall(data)
                except OSError:
                    pass                     # the receiving side sees it too

    sender = threading.Thread(target=to_module, daemon=True)
    sender.start()
    first, told = True, None
    while not stop.is_set():
        holder = "" if first else bridge_client(link)
        if holder == "":
            try:
                s = socket.create_connection((link.addr, port_number), timeout=5)
            except OSError as e:
                if first:
                    say(f"cannot reach {link.host}:{port_number}: {e}; trying until it answers")
                holder = None
        first = False
        if holder != "":
            why = f"{holder} uses the Teensy's serial; waiting until it is free" if holder else None
            if why and why != told:
                say(why)
            told = why or told
            stop.wait(retry_s)
            continue
        told = None
        s.settimeout(0.5)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        keepalive(s)
        current["sock"] = s
        say(f"connected to {link.host}")
        while not stop.is_set():
            try:
                data = s.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                data = b""
            if not data:
                say("link lost (the module restarted or dropped off Wi-Fi, or another program took it)")
                break
            try:
                port.write(data)             # what nobody reads is dropped, as on a real port
            except Exception as e:  # noqa: BLE001
                say(f"the serial port failed: {e}")
                stop.set()
        current["sock"] = None
        s.close()
        if not stop.is_set():
            stop.wait(1.0)                   # the module counts the old client out first
    sender.join(timeout=1.0)


def cmd_com(link, args):
    if os.name == "nt":
        if not args.port:
            raise ValueError("give the COM port of a virtual pair: link.py com COM21, then open the pair's "
                             "other port in your program. Windows has no virtual COM ports without a "
                             "driver: docs/LINK_PY.md, \"com\", names two")
        port = PairPort(args.port)
    else:
        port = PtyPort(args.port)
    print(f"{port.where}; Ctrl-C ends the bridge", flush=True)
    stop = threading.Event()
    t = threading.Thread(target=serve_port, args=(link, port, stop),
                         kwargs={"say": lambda m: print(m, flush=True)}, daemon=True)
    t.start()
    try:
        while t.is_alive():
            t.join(0.3)                      # a plain join would not take Ctrl-C on Windows
    except KeyboardInterrupt:
        print("\nclosed")
    stop.set()
    t.join(timeout=3)
    port.close()
    return 0


def cmd_rate(link, args):
    s = connect(link.addr)
    s.settimeout(0.5)
    if args.send:
        s.sendall(args.send.encode())
    total = 0
    t0 = time.time()
    last = t0
    while time.time() - t0 < args.seconds:
        try:
            data = s.recv(65536)
            if not data:
                print("the module closed the connection")
                break
        except socket.timeout:
            data = b""
        total += len(data)
        now = time.time()
        if now - last >= 1.0:
            print(f"  {total / (now - t0) / 1024:8.1f} KB/s  ({total} bytes)", flush=True)
            last = now
    if args.stop:
        s.sendall(args.stop.encode())
    s.close()
    dt = time.time() - t0
    print(f"{total} bytes in {dt:.1f} s: {total / dt / 1024:.1f} KB/s")
    return 0


# ---- a project's settings: teensylink.ini ----

PROJECT_FILE = "teensylink.ini"
PROJECT = {}  # the [teensylink] section in use, plus "dir": the folder of its file


def load_project(start=None):
    """The [teensylink] section of the nearest teensylink.ini, looking in `start` (default: the
    current folder) and then its parents. A dict with "dir" set to the file's folder; {} if none.

        [teensylink]
        host = mybot.local                 ; the module, when TEENSYLINK_HOST and --host are not set
        dest = logs                        ; where fetch puts files, from this file's folder
        fetch = *.csv *.txt                ; fetch's patterns when none are given (default: *)
        reboot = <KA,reboot>               ; sent after every session with the card (see reboot_firmware)
    """
    d = os.path.abspath(start or os.getcwd())
    while True:
        path = os.path.join(d, PROJECT_FILE)
        if os.path.isfile(path):
            cp = configparser.ConfigParser(inline_comment_prefixes=(";", "#"), interpolation=None)
            cp.read(path, encoding="utf-8")
            conf = dict(cp["teensylink"]) if cp.has_section("teensylink") else {}
            conf["dir"], conf["file"] = d, path
            return conf
        parent = os.path.dirname(d)
        if parent == d:
            return {}
        d = parent


def use_project(conf):
    global PROJECT
    PROJECT = conf or {}


def project_dest():
    """fetch's folder: teensylink.ini's dest (from the file's folder), else the current folder."""
    dest = PROJECT.get("dest")
    return os.path.join(PROJECT["dir"], dest) if dest else os.getcwd()


# ---- the Teensy's SD card, through the module's MTP host ----


def ask(link, cmd, reply, timeout_ms=3000, resend_ms=None):
    """One <K...> question to the Teensy's firmware through the module. Returns the reply frame, or None."""
    q = {"cmd": cmd, "reply": reply, "timeout": int(timeout_ms)}
    if resend_ms:
        q["resend"] = int(resend_ms)
    r = link.get_json("/api/teensy/query?" + urllib.parse.urlencode(q), timeout=timeout_ms / 1000 + 10)
    return r.get("frame") if r.get("ok") else None


def fields(frame):
    """'<KX3,a,b,c>' -> ['a', 'b', 'c']."""
    return frame.strip().lstrip("<").rstrip(">").split(",")[1:]


def reboot_firmware(link):
    """The project's reboot command (teensylink.ini: reboot = <...>), then a wait for the firmware's
    <KP>. True when it is back, or when no command is set.

    Its reply starts like the command ("<KA,reboot>" -> "<KA,"); a first field of 0 is a refusal,
    and the rest says why. A reboot also gives MTP a fresh card, which writes need (MtpHost.c)."""
    cmd = PROJECT.get("reboot")
    if not cmd:
        return True
    head = re.match(r"<[^,>]*", cmd)
    f = ask(link, cmd, (head.group(0) if head else cmd) + ",", timeout_ms=4000)
    if not f or fields(f)[:1] == ["0"]:
        why = ";".join(fields(f)[1:]) if f else "no answer"
        print(f"reboot ({cmd}): {why}; restart the Teensy yourself")
        return False
    print(f"rebooting the Teensy ({cmd})...", end=" ", flush=True)
    time.sleep(2)  # it answers, then goes; its USB comes back a second or two later
    f = ask(link, "<KP>", "<KP,", timeout_ms=25000, resend_ms=1000)
    if not f:
        print("it did not answer <KP> within 25 s")
        return False
    print(f"back, <KP> {fields(f)[0]}")
    return True


def sd_open(link):
    print("opening the SD card (the Teensy enters MTP file mode)...", flush=True)
    r = link.post("/api/teensy/sd/open", timeout=40)
    if not r.get("ok"):
        sys.exit(f"SD card: {r.get('message')}")


def sd_close(link, reboot=True):
    r = link.post("/api/teensy/sd/close", timeout=40)
    print(f"SD card: {r.get('message')}")
    ok = r.get("ok", False)
    if ok and reboot:
        ok = reboot_firmware(link)
    return ok


def card_dir(path):
    """A folder on the card as given; refuses one a shell has turned into a Windows path."""
    if path and re.match(r"^[A-Za-z]:[/\\]", path):
        raise ValueError(f"{path}: a Windows path, not a folder on the card. Git Bash turns /data "
                         "into one: write //data there, or use PowerShell")
    return path


def sd_list(link, path=None, missing_ok=False):
    path = card_dir(path)
    q = "?" + urllib.parse.urlencode({"path": path}) if path else ""
    r = link.get_json("/api/teensy/sd/list" + q, timeout=120)
    if not r.get("ok"):
        if missing_ok and r.get("message") == "no such folder":
            return []
        raise ValueError(f"SD card: {r.get('message', 'listing failed')}")
    return r["entries"]


class CardSession:
    """with CardSession(link, args): the card open inside, then closed and the project's reboot
    command sent (unless --keep-open or --no-reboot). .ok is the close's result.

    writes=True: the Teensy's MTP must hold the card as store 0, which is so only in the first file
    mode since it booted (src/MtpHost.c says why); otherwise it is rebooted first, when the project
    has a reboot command."""

    def __init__(self, link, args, writes=False):
        self.link, self.args, self.writes, self.ok = link, args, writes, True

    def __enter__(self):
        sd_open(self.link)
        if self.writes and not self.link.status().get("sd", {}).get("fresh", True):
            if not PROJECT.get("reboot"):
                sd_close(self.link, reboot=False)
                sys.exit("the Teensy's MTP holds the card from an earlier file mode, where writes fail: "
                         "restart the Teensy (link.py restart --force), or set reboot = in teensylink.ini")
            print("the Teensy's MTP holds the card from an earlier file mode: rebooting it before writing")
            if not sd_close(self.link, reboot=True):
                sys.exit("the Teensy did not come back; nothing was written")
            sd_open(self.link)
        return self

    def __exit__(self, *exc):
        if not getattr(self.args, "keep_open", False):
            self.ok = sd_close(self.link, reboot=not getattr(self.args, "no_reboot", False))
        return False


def human(n):
    return f"{n / 1e6:.1f} MB" if n >= 1e6 else f"{n / 1e3:.0f} KB" if n >= 1e3 else f"{n} B"


def stamp(t):
    return time.strftime("%Y%m%dT%H%M%S", time.localtime(t))


def cmd_ls(link, args):
    card_dir(args.dir)
    with CardSession(link, args):
        entries = sd_list(link, args.dir)
    pats = args.pattern or ["*"]
    shown = [e for e in entries if any(fnmatch.fnmatch(e["name"], p) for p in pats)]
    for e in sorted(shown, key=lambda e: (not e["dir"], e["name"])):
        when = e["modified"]
        when = f"{when[0:4]}-{when[4:6]}-{when[6:8]} {when[9:11]}:{when[11:13]}" if len(when) >= 13 else ""
        size = "<dir>" if e["dir"] else human(e["size"])
        print(f"  {e['name']:<28} {size:>9}  {when}")
    files = [e for e in shown if not e["dir"]]
    print(f"{len(files)} files, {human(sum(e['size'] for e in files))}")
    return 0


class Broken(Exception):
    """A download that stopped partway: it can go on from where it stopped."""


def module_reachable(link, wait_s):
    """True once the module takes a TCP connection on port 80 (a busy server still does), within
    wait_s: after a Wi-Fi stall it may be rejoining (~30-40 s) or restarting."""
    end = time.time() + wait_s
    while True:
        try:
            socket.create_connection((link.addr, 80), timeout=3).close()
            return True
        except OSError:
            if time.time() >= end:
                return False
            time.sleep(3)


def reopen_card(link, entry):
    """After the module restarted, its MTP session is gone: open the card again and find the file
    (its handle may differ). False if the card won't open or the file isn't there any more."""
    try:
        with urllib.request.urlopen(urllib.request.Request(link.base + "/api/teensy/sd/open", data=b"",
                                                           method="POST"), timeout=40) as r:
            if not json.loads(r.read()).get("ok"):
                return False
        with urllib.request.urlopen(link.base + "/api/teensy/sd/list", timeout=120) as r:
            entries = json.loads(r.read()).get("entries", [])
    except (urllib.error.URLError, socket.timeout, ConnectionError, OSError, ValueError, http.client.HTTPException):
        return False
    for e in entries:
        if not e["dir"] and e["name"] == entry["name"] and e["size"] == entry["size"]:
            entry["h"] = e["h"]
            return True
    return False


def receive(link, entry, f, sha, got, t0):
    """One request for the file from byte got on; appends to f and sha. Returns the new byte count
    when the module ends the file properly; raises Broken (with .got) when it stops short, ValueError
    when it refuses (.code, .why)."""
    total = entry["size"]
    url = f"{link.base}/api/teensy/sd/file?h={entry['h']}" + (f"&from={got}" if got else "")
    # Before its first byte the module may finish reading a broken download off USB, then reads
    # this one up to got: ~1 MB/s for both
    first_byte_s = 30 + (total / 500e3 if got else 0)
    try:
        with urllib.request.urlopen(url, timeout=first_byte_s) as r:
            if int(r.headers.get("X-From") or 0) != got:
                raise ValueError(f"{entry['name']}: the module sent the file from the start, not from "
                                 f"byte {got} (TeensyLink 0.6.3 or later goes on from where it stopped)")
            try:
                r.fp.raw._sock.settimeout(30)  # then a stall of 30 s counts as broken
            except AttributeError:
                pass
            while True:
                chunk = r.read(65536)
                if not chunk:
                    return got
                f.write(chunk)
                sha.update(chunk)
                got += len(chunk)
                dt = time.time() - t0
                pct = 100 * got / total if total else 100
                print(f"  {entry['name']:<16} {pct:5.1f} %  {human(got):>9}  {got / 1e3 / max(dt, 1e-3):6.0f} KB/s",
                      end="\r", flush=True)
    except urllib.error.HTTPError as e:  # refused before any data: the module says why
        try:
            why = json.loads(e.read()).get("message", "")
        except (ValueError, OSError):
            why = ""
        err = ValueError(f"{entry['name']}: refused, HTTP {e.code}" + (f": {why}" if why else ""))
        err.code, err.why = e.code, why
        raise err from None
    except (urllib.error.URLError, socket.timeout, ConnectionError, OSError, http.client.HTTPException) as e:
        # The module ends a download without its last chunk when data was lost on the way
        err = Broken(f"{type(e).__name__}")
        err.got = got
        raise err from None


def download(link, entry, dest, verify=True, resumes=30):
    """Writes one file to dest/<name> (through a .part file). A download that stops partway (a
    Wi-Fi stall, the module rejoining or restarting) goes on from where it stopped, up to `resumes`
    times, while each try brings bytes: the module reads the file over USB again and drops what
    arrived already (~1 s per MB before the rest flows).

    With verify, the module then reads the file over USB again into its own RAM, and its SHA-256
    must match what arrived: a download passes through the module's PSRAM, where nothing checks it
    (an 80 MHz clone set bits in 2 of 2 copies of a 12 MB log). Returns bytes per second."""
    path = os.path.join(dest, entry["name"])
    part = path + ".part"
    total = entry["size"]
    t0 = time.time()
    got = 0
    sha = hashlib.sha256()
    resumed = idle = 0
    try:
        with open(part, "wb") as f:
            while True:
                before = got
                try:
                    got = receive(link, entry, f, sha, got, t0)
                    break
                except Broken as e:
                    got = e.got
                    idle = 0 if got > before else idle + 1
                    print()
                    if resumed >= resumes or idle >= 3:
                        raise ValueError(f"{entry['name']}: ended short after {human(got)} ({e}), "
                                         f"{resumed} times resumed; `link.py log` says why") from None
                    resumed += 1
                    print(f"  {entry['name']:<16} stopped at {human(got)} ({e}): going on from there "
                          f"(resume {resumed})", flush=True)
                    if not module_reachable(link, 180):
                        raise ValueError(f"{entry['name']}: stopped at {human(got)} and the module "
                                         "did not come back in 3 minutes") from None
                except ValueError as e:
                    # A module that restarted meanwhile has closed the card: open it again
                    if got and getattr(e, "code", 0) == 400 and "not open" in getattr(e, "why", ""):
                        print(f"\n  {entry['name']:<16} the module restarted: opening the card again",
                              flush=True)
                        resumed += 1
                        if resumed <= resumes and reopen_card(link, entry):
                            continue
                    raise
    except ValueError:
        print()
        if os.path.exists(part):
            os.remove(part)
        raise
    dt = time.time() - t0
    print()
    if got != total:
        os.remove(part)
        raise ValueError(f"{entry['name']}: {got} bytes arrived, the card says {total}")
    if resumed:
        print(f"  {entry['name']:<16} complete after {resumed} resume{'s' if resumed > 1 else ''}")
    if verify:
        t1 = time.time()
        print(f"  {entry['name']:<16} checking: the module reads it again over USB...", end="\r", flush=True)
        r = link.get_json(f"/api/teensy/sd/hash?h={entry['h']}", timeout=60 + total / 300e3)
        if not r.get("ok") or r.get("sha256") != sha.hexdigest():
            print()
            os.remove(part)
            why = r.get("message") if not r.get("ok") else "it changed on the way (SHA-256 differs from the card's)"
            raise ValueError(f"{entry['name']}: {why}")
        print(f"  {entry['name']:<16} checked: SHA-256 {r['sha256'][:12]} matches the card's ({time.time() - t1:.1f} s)")
    os.replace(part, path)
    return got / max(dt, 1e-3)


def download_retry(link, entry, dest, tries=3, verify=True):
    for attempt in range(1, tries + 1):
        try:
            return download(link, entry, dest, verify)
        except ValueError as e:
            if attempt == tries:
                raise
            print(f"{e}; trying again")


def cmd_sdtest(link, args):
    """USB only: the module reads each file off the Teensy and drops it."""
    with CardSession(link, args):
        entries = [e for e in sd_list(link) if not e["dir"]]
        want = sorted((e for e in entries if any(fnmatch.fnmatch(e["name"], p) for p in args.names)),
                      key=lambda e: e["name"])
        for e in want:
            r = link.get_json(f"/api/teensy/sd/file?h={e['h']}&discard=1", timeout=600)
            ms = max(r.get("ms", 0), 1)
            print(f"  {e['name']:<16} {human(e['size']):>9} in {ms / 1000:5.1f} s over USB: "
                  f"{e['size'] / ms:4.0f} KB/s{'' if r.get('ok') else '  FAILED'}")
    return 0


def cmd_fetch(link, args):
    dest = os.path.abspath(args.dest)
    os.makedirs(dest, exist_ok=True)
    pats = args.names or PROJECT.get("fetch", "*").split()
    failed = []
    got = []
    with CardSession(link, args) as card:
        entries = [e for e in sd_list(link) if not e["dir"]]
        want = [e for e in entries if any(fnmatch.fnmatch(e["name"], p) for p in pats)]
        if args.new:
            # A copy here of another size is kept unless --replace: it may be one already analysed
            def here(e):
                p = os.path.join(dest, e["name"])
                return os.path.getsize(p) if os.path.exists(p) else None
            for e in want:
                n = here(e)
                if n is not None and n != e["size"] and not args.replace:
                    print(f"  {e['name']}: {human(n)} here, {human(e['size'])} on the card: kept (--replace fetches it)")
            want = [e for e in want if here(e) is None or (args.replace and here(e) != e["size"])]
        want.sort(key=lambda e: e["name"])
        if not want:
            print("nothing to fetch" + (" (all present in " + dest + ")" if args.new else ""))
        total = sum(e["size"] for e in want)
        if want:
            print(f"fetching {len(want)} files, {human(total)}, into {dest}")
        t0 = time.time()
        for e in want:
            try:
                download_retry(link, e, dest, verify=not args.no_verify)
                got.append(os.path.join(dest, e["name"]))
            except ValueError as err:
                print(err)
                failed.append(e["name"])
        if want:
            dt = time.time() - t0
            print(f"done: {human(total)} in {dt:.1f} s ({total / 1e3 / max(dt, 1e-3):.0f} KB/s)"
                  + (f"; FAILED: {' '.join(failed)}" if failed else ""))
    args.fetched = got  # for a project's own script around this command
    return 0 if card.ok and not failed else 1


def put_file(link, data, folder, name, mtime=None):
    """Uploads data as folder/name; the module writes it, reads it back and compares. Returns its reply."""
    q = {"dir": card_dir(folder), "name": name}
    if mtime:
        q["modified"] = stamp(mtime)
    t0 = time.time()
    r = link.post("/api/teensy/sd/put?" + urllib.parse.urlencode(q), data, timeout=120)
    if not r.get("ok"):
        raise ValueError(f"{name}: {r.get('message')}")
    if r["sha256"] != hashlib.sha256(data).hexdigest() or r["size"] != len(data):
        raise ValueError(f"{name}: the card has {r['size']} bytes, sha256 {r['sha256'][:12]}: not what was sent")
    print(f"  {folder.rstrip('/')}/{r['name']}: {human(r['size'])}, sha256 {r['sha256'][:12]}, "
          f"written and read back in {time.time() - t0:.1f} s")
    return r


def cmd_put(link, args):
    card_dir(args.dir)
    files = []
    for path in args.files:
        with open(path, "rb") as f:
            files.append((path, f.read()))
    if args.name and len(files) != 1:
        raise ValueError("--name takes one file")
    ok = True
    with CardSession(link, args, writes=True) as card:
        for path, data in files:
            try:
                put_file(link, data, args.dir, args.name or os.path.basename(path), os.path.getmtime(path))
            except ValueError as e:
                print(e)
                ok = False
    return 0 if ok and card.ok else 1


def cmd_rm(link, args):
    card_dir(args.dir)
    with CardSession(link, args, writes=True) as card:
        entries = [e for e in sd_list(link, args.dir) if not e["dir"]]
        gone = sorted((e for e in entries if any(fnmatch.fnmatch(e["name"], p) for p in args.names)),
                      key=lambda e: e["name"])
        if not gone:
            print("no file matches")
        else:
            print(f"{len(gone)} files, {human(sum(e['size'] for e in gone))}: "
                  + " ".join(e["name"] for e in gone[:12]) + (" ..." if len(gone) > 12 else ""))
            if args.yes or input("delete them from the card for good? [y/N] ").strip().lower() == "y":
                for e in gone:
                    r = link.post(f"/api/teensy/sd/delete?h={e['h']}")
                    print(f"  {r.get('message')}")
            else:
                print("nothing deleted")
    return 0 if card.ok else 1


def build_parser():
    """link.py's commands, with defaults from PROJECT: (parser, subparsers), so a project's own
    script can add commands of its own."""
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--host", help="the module's name or address (default: $TEENSYLINK_HOST, "
                                  "teensylink.ini's host, else teensylink.local)")
    sub = p.add_subparsers(dest="cmd", required=True)

    sub.add_parser("status", help="the module, the Teensy, the slots").set_defaults(fn=cmd_status)

    sp = sub.add_parser("info", help="size, CRC and blocks of a hex, computed here")
    sp.add_argument("hex")
    sp.set_defaults(fn=cmd_info)

    sp = sub.add_parser("upload", help="store a hex in the module without flashing it")
    sp.add_argument("hex")
    sp.set_defaults(fn=cmd_upload)

    def job_args(sp, check=True):
        sp.add_argument("--force", action="store_true",
                        help="go ahead although the Teensy does not answer <KT>, or its loop runs")
        if check:
            sp.add_argument("--check", choices=("auto", "serial", "kp"),
                            help="after boot: the USB serial, or a <KP> reply (auto: <KP> if it answered before)")

    sp = sub.add_parser("flash", help="upload a hex (or take the last upload) and flash it")
    sp.add_argument("hex", nargs="?")
    job_args(sp)
    sp.set_defaults(fn=cmd_flash)

    sp = sub.add_parser("rollback", help="flash the previous good image")
    job_args(sp)
    sp.set_defaults(fn=simple_job("rollback"))

    sp = sub.add_parser("restart", help="restart the Teensy through its bootloader")
    job_args(sp, check=False)
    sp.set_defaults(fn=simple_job("restart"))

    sp = sub.add_parser("bootloader", help="put the Teensy in its bootloader and leave it there")
    job_args(sp, check=False)
    sp.set_defaults(fn=simple_job("bootloader"))

    sub.add_parser("log", help="the module's recent log").set_defaults(fn=cmd_log)

    sp = sub.add_parser("ota", help="update the module's own firmware (.pio/build/<env>/firmware.bin)")
    sp.add_argument("bin")
    sp.set_defaults(fn=cmd_ota)

    sp = sub.add_parser("wifi", help="add a Wi-Fi network (the others stay saved), list or forget them")
    sp.add_argument("--ssid", help="add this network, or change its password")
    sp.add_argument("--password")
    sp.add_argument("--hostname", help="a new hostname: <name>.local at once, the access point's name when it next opens")
    sp.add_argument("--list", action="store_true", help="the saved networks")
    sp.add_argument("--forget", metavar="SSID", help="forget a saved network")
    sp.add_argument("--scan", action="store_true", help="the 2.4 GHz networks the module hears")
    sp.add_argument("--ap", action="store_true", help="open the access point beside the network")
    sp.add_argument("--txpower", type=int, metavar="DBM",
                    help="limit the transmit power, 2-20 dBm, saved (0: the default, 20)")
    sp.set_defaults(fn=cmd_wifi)

    sp = sub.add_parser("speed", help="Wi-Fi alone: the module sends a pattern, timed here (no USB, no card)")
    sp.add_argument("--mb", type=float, default=10, help="how much (default 10 MB)")
    sp.add_argument("--psram", action="store_true", help="send from the download buffer in PSRAM, as a download does")
    sp.set_defaults(fn=cmd_speed)

    sub.add_parser("reboot-link", help="restart the module").set_defaults(fn=cmd_restart_esp)

    sub.add_parser("term", help="the Teensy's USB serial as a terminal").set_defaults(fn=cmd_term)

    sp = sub.add_parser("com", help="the Teensy's USB serial as a serial port on this computer, for other programs")
    sp.add_argument("port", nargs="?",
                    help="Windows: one port of a virtual COM pair, e.g. COM21. Linux, macOS: a name for "
                         "the new port, e.g. /tmp/teensy (default: the system's)")
    sp.set_defaults(fn=cmd_com)

    sp = sub.add_parser("rate", help="measure Teensy -> PC bytes per second over the bridge")
    sp.add_argument("--seconds", type=float, default=10)
    sp.add_argument("--send", help="sent first, such as a command that starts a stream")
    sp.add_argument("--stop", help="sent at the end, such as the command that stops it")
    sp.set_defaults(fn=cmd_rate)

    def card_args(sp, keep_open=True):
        if keep_open:
            sp.add_argument("--keep-open", action="store_true", help="leave the card open (MTP file mode)")
        sp.add_argument("--no-reboot", action="store_true",
                        help="do not send teensylink.ini's reboot command after closing the card")

    sp = sub.add_parser("ls", aliases=["logs"], help="list the SD card (MTP file mode while it runs)")
    sp.add_argument("pattern", nargs="*", help="only names that match, e.g. \"*.csv\"")
    sp.add_argument("--dir", help="a folder, e.g. /data (default: the top)")
    card_args(sp)
    sp.set_defaults(fn=cmd_ls)

    fetch = PROJECT.get("fetch", "*")
    dest = project_dest()
    sp = sub.add_parser("fetch", help="download files from the top of the SD card")
    sp.add_argument("names", nargs="*", help=f"names or patterns (default: {fetch})")
    sp.add_argument("--new", action="store_true", help="only files missing from --dest")
    sp.add_argument("--replace", action="store_true", help="with --new: also files of another size here")
    sp.add_argument("--dest", default=dest, help=f"where to (default: {dest})")
    sp.add_argument("--no-verify", action="store_true",
                    help="skip the check against the module's own SHA-256 of the card file (a second USB read)")
    card_args(sp)
    sp.set_defaults(fn=cmd_fetch)

    sp = sub.add_parser("put", help="copy files onto the SD card (replaces same-named ones)")
    sp.add_argument("files", nargs="+")
    sp.add_argument("--dir", default="/", help="the folder on the card, made if missing (default: /)")
    sp.add_argument("--name", help="the name on the card (one file)")
    card_args(sp)
    sp.set_defaults(fn=cmd_put)

    sp = sub.add_parser("rm", help="delete files from the SD card (asks first)")
    sp.add_argument("names", nargs="+", help="names or patterns, e.g. \"old_*\"")
    sp.add_argument("--dir", help="the folder (default: the top)")
    sp.add_argument("--yes", action="store_true", help="do not ask")
    card_args(sp)
    sp.set_defaults(fn=cmd_rm)

    sp = sub.add_parser("sdtest", help="USB read speed: the module reads files off the card and drops them")
    sp.add_argument("names", nargs="+", help="names or patterns")
    card_args(sp, keep_open=False)
    sp.set_defaults(fn=cmd_sdtest)

    sub.add_parser("sd-open", help="put the Teensy in MTP file mode (the card stays open)").set_defaults(
        fn=lambda link, args: sd_open(link) or print("SD card open") or 0)
    sp = sub.add_parser("sd-close", help="leave MTP file mode, then send teensylink.ini's reboot command")
    sp.add_argument("--no-reboot", action="store_true", help="do not send the reboot command")
    sp.set_defaults(fn=lambda link, args: 0 if sd_close(link, reboot=not args.no_reboot) else 1)

    sp = sub.add_parser("ask", help="one <K...> question to the firmware, e.g. ask \"<KP>\" \"<KP,\"")
    sp.add_argument("cmd")
    sp.add_argument("reply", help="the start of the answer")
    sp.add_argument("--timeout", type=int, default=3000, help="ms")
    sp.set_defaults(fn=lambda link, args: print(ask(link, args.cmd, args.reply, args.timeout) or "no reply") or 0)

    return p, sub


def run(args):
    host = args.host or os.environ.get("TEENSYLINK_HOST") or PROJECT.get("host") or "teensylink.local"
    try:
        sys.exit(args.fn(Link(host), args))
    except ValueError as e:
        sys.exit(str(e))


def main():
    use_project(load_project())
    p, _ = build_parser()
    run(p.parse_args())


if __name__ == "__main__":
    main()
