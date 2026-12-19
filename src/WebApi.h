// WebApi - the HTTP server on port 80: a page for people (/) and the API tools/link.py uses.
//
//   GET  /api/status                       everything as JSON
//   GET  /api/log                          the ESP32's recent log (text)
//   POST /api/teensy/upload?name=N         body: firmware.hex; parsed, checked, stored in a slot
//   POST /api/teensy/flash?slot=&force=&check=auto|serial|kp   flash a slot (default: the last upload)
//   POST /api/teensy/rollback?force=       flash the previous good image
//   POST /api/teensy/bootloader?force=     enter the bootloader and stay there
//   POST /api/teensy/restart?force=        restart the Teensy through its bootloader
//   POST /api/teensy/sd/open               the firmware's MTP file mode (<KM1>; it may refuse)
//   GET  /api/teensy/sd/list?parent=H|path=/D  a folder's entries (default the card's top level), JSON
//   GET  /api/teensy/sd/file?h=H[&from=B]  a file's bytes (from byte B on; or "Range: bytes=B-", 206);
//                                         headers X-File-Size, X-From
//   GET  /api/teensy/sd/file?h=H&discard=1 USB read test: the file read and dropped, JSON bytes/ms
//   POST /api/teensy/sd/put?dir=/D&name=N[&modified=YYYYMMDDThhmmss]   body: the file. Folders
//                                          made, a same-named file replaced, read back, compared
//   POST /api/teensy/sd/delete?h=H|path=/D/N   delete a file
//   GET  /api/teensy/sd/hash?h=H|path=/D/N a file's size, CRC-32 and SHA-256, read over USB here
//   POST /api/teensy/sd/close              leave MTP file mode (<KM0>): the firmware has its card back
//   GET  /api/teensy/query?cmd=<..>&reply=<..,[&timeout=ms][&resend=ms]   one <K...> question;
//                                          the reply frame, taken off the serial as it passes
//   POST /api/wifi                         form: ssid, pass, host; adds a network (up to 5) and/or a
//                                          hostname. On no network it joins at once (no restart): poll
//                                          /api/status for wifi.connected or wifi.lastFail
//   POST /api/wifi/forget                  form: ssid; forgets a saved network
//   GET  /api/wifi/scan                    the networks it hears, strongest first (~3 s)
//   POST /api/wifi/ap                      open the access point (named after the hostname)
//   POST /api/wifi/txpower                 form: dbm (2-20, 0 = the default 20); the transmit power
//                                          limit, saved
//   GET  /api/wifi/speed?kb=N[&psram=1]    N KB of a pattern (default 10 MB), from RAM or the PSRAM
//                                          download buffer: Wi-Fi alone, timed by the client
//   any other path, asked on 192.168.4.1   302 to http://192.168.4.1/ (a phone's captive-portal
//                                          check, so it opens the page by itself); elsewhere 404
//   POST /api/ota                          body: the ESP32's own firmware.bin; then it restarts
//   POST /api/restart[?crash=1]            restart the ESP32 (crash=1: through a crash, which tests
//                                          the crash report in the next start's log)
//
// A flash runs in the background: poll /api/status until updater.busy is false. While the SD card
// is open, flashing is refused. A download or an upload holds the server (one handler at a time)
// until it ends. An upload is held whole in memory (PSRAM) before it goes to the card.

#ifndef WEB_API_H
#define WEB_API_H

#include "esp_err.h"

esp_err_t Web_Start(void);

#endif // WEB_API_H
