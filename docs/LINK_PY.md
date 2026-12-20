# link.py: the PC tool

`link.py` is the program you run **on your computer** to use a TeensyLink module. It talks to the
module over Wi-Fi. With it you can flash the Teensy, open its serial port, copy files to and from its SD
card, and set up the module.

It is one file, [`tools/link.py`](../tools/link.py). It needs Python 3.8 or later and nothing else; only
[`com`](#com-a-serial-port-for-other-programs) on Windows needs one more package.

## How to run it

From this repository's folder:

```
py tools/link.py <command> [options]
```

On Linux and macOS, write `python3` instead of `py`. `py tools/link.py --help` lists the commands, and
`py tools/link.py flash --help` explains one.

**Which module?** It uses the first of these that is set:

1. `--host` on the command line, **before** the command: `link.py --host mybot.local status`;
2. the environment variable `TEENSYLINK_HOST`;
3. `host` in a [`teensylink.ini`](#project-settings-teensylinkini);
4. `teensylink.local`.

A name or an IP address will do.

## The commands at a glance

| To do this | Command |
|---|---|
| See the module, the Teensy and Wi-Fi | [`status`](#status) |
| Flash a sketch | [`flash firmware.hex`](#flash) |
| Go back to the previous sketch | [`rollback`](#rollback-restart-bootloader) |
| Restart the Teensy | [`restart`](#rollback-restart-bootloader) |
| See what the Teensy prints, and type to it | [`term`](#term) |
| Give another program a serial port | [`com`](#com-a-serial-port-for-other-programs) |
| Send one command and read the answer | [`ask "<KP>" "<KP,"`](#ask) |
| List, download, upload, delete files on the SD card | [`ls`, `fetch`, `put`, `rm`](#the-sd-card) |
| Change Wi-Fi settings | [`wifi`](#wifi) |
| Update or restart the module, read its log | [`ota`, `reboot-link`, `log`](#the-module-itself) |
| Measure speeds | [`speed`, `rate`, `sdtest`](#measuring) |

A command ends with exit code 0 when it worked, so scripts can check it. The exception is `ask`, which
prints `no reply` and still ends with 0.

## The Teensy

### status

```
py tools/link.py status
```

```
TeensyLink 0.6.3, up 1255 s, started by power-on, teensylink.local
Wi-Fi:   on MyNetwork as 192.168.1.24 (-51 dBm, access point 02:00:5e:10:20:30 on channel 11)
         transmit at most 20 dBm (the default); 0 drops since start-up
Saved:   MyNetwork
Teensy:  serial (PID 04d5)
SD card: closed
Bridge:  port 2323, no client; in 0 B, out 0 B, dropped 1462 B
Slot 0:  firmware.hex: good, 349184 bytes, 338 blocks, crc b16ef27f, <KP> 738  <- running
Slot 1:  empty
Updater: idle; last none
```

- **Teensy** is `serial` (the sketch runs), `bootloader`, or `none` (no power, no cable, or USB dead).
- **Bridge** is the serial port over Wi-Fi: who is connected, and how much went through. *Dropped* is
  what the Teensy printed while nobody listened.
- **Slots** are the two stored sketches. The other one is what a rollback writes.

### flash

```
py tools/link.py flash firmware.hex                          a sketch that answers <KT> and <KP>
py tools/link.py flash firmware.hex --force --check serial   any sketch
py tools/link.py flash                                       the last upload again
```

It uploads the hex, checks that the module stored the same image, writes it to the Teensy, and waits for
the Teensy to come back. If it doesn't, the module writes the previous sketch back. The
[user manual](USER_MANUAL.md#flashing-the-teensy) describes the steps.

| Option | Meaning |
|---|---|
| `--force` | Go ahead although the sketch doesn't answer `<KT>`, or says it is busy |
| `--check auto` | The default: like `kp` if the sketch answered `<KT>`, otherwise like `serial` |
| `--check serial` | Enough that the Teensy's USB serial comes back |
| `--check kp` | The sketch must also answer `<KP>` |

`upload firmware.hex` only stores the hex, and a later `flash` writes it. `info firmware.hex` prints its
size, checksum and block count without a module.

### rollback, restart, bootloader

- `rollback` writes the previous good sketch. It takes the same options as `flash`.
- `restart` restarts the Teensy through its bootloader. Nothing is erased.
- `bootloader` puts the Teensy in its bootloader and leaves it there. `restart --force` gets it out.

All three ask the sketch first, as `flash` does, and take `--force`.

### term

```
py tools/link.py term
```

The Teensy's serial port as a terminal, like the Arduino IDE's Serial Monitor: you see everything the
sketch prints, and what you type goes to the sketch. If your sketch has a text menu, it works here. If it
answers commands such as `<KP>`, type them and the reply appears:

```
connected to teensylink.local:2323; Ctrl-] quits
<KP,738>
```

- **What you type is not shown**, unless your sketch sends it back. Above, `<KP>` was typed and only the
  reply is seen.
- **Windows:** each key is sent as you press it. Arrow and function keys are not sent. **Ctrl-]** quits.
- **Linux and macOS:** a whole line is sent when you press Enter. Ctrl-C quits.

To send one command from a script, use [`ask`](#ask) instead.

The module serves one program at a time, so `term` takes the serial port from whatever was connected, and
closes when another program connects.

### com: a serial port for other programs

Some programs can only open a serial port. `com` gives them one that leads to the Teensy over Wi-Fi. It
runs until you press Ctrl-C.

**If your program can make a network connection, you don't need this.** Connect it to port 2323 of the
module directly: fewer parts, nothing to install.

**Linux and macOS.** Nothing to install:

```
python3 tools/link.py com /tmp/teensy
```

Then open `/tmp/teensy` in your program. Leave the name out and `com` prints the one the system chose.
Some programs only list real hardware ports; type the name in there.

**Windows.** A COM port needs a driver, which a Python program cannot be. There are two ways:

| | A port driver that connects by itself | A pair of virtual ports, and `link.py com` |
|---|---|---|
| Example | [HW VSP3 Single](https://www.hw-group.com/software/hw-vsp3-virtual-serial-port) [1] | [com0com](https://com0com.sourceforge.net/) [2] |
| How | Create a port in it with the module's address, port 2323, as TCP client, with **NVT / RFC 2217 off** | It makes two joined ports, say COM20 and COM21. Run `py tools/link.py com COM21` and open COM20 in your program |
| Running beside your program | the driver's own program | `link.py com` |
| Needs | - | pyserial: `py -m pip install pyserial` |
| Watch out | free for private use; its page names Windows 10 as the newest; an old product | open source; on PCs with Secure Boot, Windows may refuse its driver (Code 52) [3] |

Neither driver has been tested with TeensyLink, and neither is part of it. `link.py com` itself is tested
with a real pseudo-terminal on Linux, and on Windows only with a stand-in port.

`com` connects again by itself when Wi-Fi drops or the module restarts. If another program has taken the
serial port meanwhile, it waits until that one leaves instead of taking it back.

What doesn't work through such a port:

- **Uploading a sketch** from the Arduino IDE or PlatformIO, or with Teensy Loader. Use
  [`flash`](#flash).
- **The baud rate and the DTR/RTS lines**: they are not passed on. The Teensy's USB serial ignores the
  baud rate anyway.

References: [1] HW group, HW VSP3: https://www.hw-group.com/software/hw-vsp3-virtual-serial-port ·
[2] com0com: https://com0com.sourceforge.net/ , files at
https://sourceforge.net/projects/com0com/files/com0com/3.0.0.0/ · [3] com0com bug 32 and support request
28, unsigned-driver errors: https://sourceforge.net/p/com0com/bugs/32 ,
https://sourceforge.net/p/com0com/support-requests/28

### ask

```
py tools/link.py ask "<KP>" "<KP,"
```

Sends the first text to the sketch and prints the reply that starts with the second, for example
`<KP,738>`. It waits 3 s; `--timeout 10000` waits 10 s. It works while another program is connected to the
serial port.

## The SD card

Your sketch has to support this: see the
[user manual](USER_MANUAL.md#the-sd-card-in-your-sketch). Each command opens the card, does its work,
and gives the card back to the sketch.

```
py tools/link.py ls                         list the top of the card
py tools/link.py ls --dir /data "*.csv"     a folder, only some names
py tools/link.py fetch "*.csv"              download by name or pattern
py tools/link.py fetch --new --dest logs    only what is missing in the folder logs
py tools/link.py put settings.ini           copy onto the card, at the top
py tools/link.py put a.csv b.csv --dir /in  into a folder, made if it is missing
py tools/link.py rm "old_*"                 list the matches, ask, delete
```

**`fetch`** takes files from the top of the card, not from folders, into the current folder.

| Option | Meaning |
|---|---|
| `--new` | Skip the files you already have. A file with the same name but another size is kept and listed |
| `--replace` | With `--new`: download those as well |
| `--dest FOLDER` | Where the files go |
| `--no-verify` | Skip the check at the end. That check reads the file again and compares SHA-256, about as long as the download |

A download arrives as `<name>.part` and gets its real name only when it is complete and correct. If Wi-Fi
breaks, `link.py` waits up to 3 minutes for the module and goes on from where it stopped.

**`put`** replaces a file of the same name, then reads it back and compares it. `--name` gives one file
another name on the card. The file must fit in the module's memory: about 3.5 MB on a board with 8 MB of
PSRAM.

**`rm`** asks before deleting; `--yes` doesn't.

All of them take `--keep-open`, which leaves the card open, and `--no-reboot`, which skips the restart
that a [`teensylink.ini`](#project-settings-teensylinkini) asks for. `sd-open` and `sd-close` open and
close the card by hand. Run `sd-close` if a command was interrupted and the sketch can't use its card.

**Git Bash** turns `/data` into `C:/Program Files/Git/data`. Write `//data` there, or use PowerShell.

## wifi

```
py tools/link.py wifi --scan                            the networks the module hears
py tools/link.py wifi --ssid Name --password Secret     add a network, or change its password
py tools/link.py wifi --list                            the saved networks (up to 5)
py tools/link.py wifi --forget Name
py tools/link.py wifi --hostname mybot                  rename it: mybot.local
py tools/link.py wifi --ap                              open its access point, for a phone
py tools/link.py wifi --txpower 13                      limit the transmit power, 2-20 dBm (0: default)
```

Adding a network keeps the others. If the module is on a network already, it stays there. A password on
the command line can end up in your shell's history; the web page and the module's console avoid that.

On the module's own access point, the address is 192.168.4.1:
`link.py --host 192.168.4.1 wifi --scan`.

## The module itself

```
py tools/link.py log                                       its recent log, kept across restarts
py tools/link.py ota .pio/build/devkitc/firmware.bin       update its firmware over Wi-Fi
py tools/link.py reboot-link                               restart the module, not the Teensy
```

## Measuring

```
py tools/link.py speed --mb 30         Wi-Fi alone: no Teensy, no card
py tools/link.py sdtest "*.csv"        USB and the card alone: no Wi-Fi
py tools/link.py rate --seconds 10     what the Teensy prints, per second, over the serial port
```

Compare `speed` with `sdtest` to see which side slows a download. USB gives about 1,060 KB/s. `speed
--psram` sends from the same memory a download uses. `rate` takes the serial port from another program;
its `--send` and `--stop` give it commands that start and stop a stream.

## Project settings: teensylink.ini

Put a file named **`teensylink.ini`** in your project's folder, and you can leave out most options.
`link.py` uses the nearest one: in the current folder, or else in a folder above it.

```ini
[teensylink]
host = mybot.local          ; the module
dest = logs                 ; where fetch puts files, counted from this file's folder
fetch = LOG_*.csv *.txt     ; what fetch takes when you name nothing (default: everything)
reboot = <KA,reboot>        ; sent to the sketch after each use of the SD card
```

`reboot` is a command that makes **your sketch** restart. After closing the card, `link.py` sends it and
waits until the sketch answers `<KP>` again. Use it when the sketch must start fresh after its card was
used, or when it adds the card to MTP each time
([why](USER_MANUAL.md#the-sd-card-in-your-sketch)). A reply whose first field is 0, such as
`<KA,0,busy>`, counts as a refusal.

## Adding your own commands

`link.py` can be imported, so a script in your project can add commands that only make sense there and
reuse the rest:

```python
import sys
sys.path.insert(0, r"path\to\TeensyLink\tools")
import link as tl

def cmd_version(link, args):
    print(tl.ask(link, "<KP>", "<KP,"))
    return 0

tl.use_project(tl.load_project())
parser, commands = tl.build_parser()
commands.add_parser("version", help="the sketch's version").set_defaults(fn=cmd_version)
tl.run(parser.parse_args())
```

Useful parts: `ask()` sends one command; `with CardSession(link, args):` opens and closes the card;
`sd_list()`, `download()` and `put_file()` work inside it; `link.status()` returns everything `status`
prints, as a dictionary.
