// LinkConfig - TeensyLink's pins, ports, names and the Teensy's bootloader constants. Use:
// docs/USER_MANUAL.md.
//
// Your own settings go in src/LinkLocal.h, which git ignores and which is read first when it
// exists. Any of these three, for example:
//     #define LINK_HOSTNAME_DEFAULT "mybot"     // mybot.local and the access point's name, until
//                                               // the page or console sets another
//     #define LINK_AP_PASS "a-long-passphrase"  // WPA2: 8 to 63 characters
//     #define PIN_TEENSY_PROGRAM 5
// Build clean after adding it (pio run -t clean): the build does not know the new file yet.

#ifndef LINK_CONFIG_H
#define LINK_CONFIG_H

#if defined(__has_include)
#if __has_include("LinkLocal.h")
#include "LinkLocal.h"
#endif
#endif

#define LINK_VERSION "0.6.3"

// GPIO wired to the Teensy's PROGRAM pad, driven open-drain: released (high-impedance) except
// for a short pulse. GPIO4 has no pull at reset on the S3 and is D3 on the XIAO. -1 = not wired.
#ifndef PIN_TEENSY_PROGRAM
#define PIN_TEENSY_PROGRAM 4
#endif

#ifndef LINK_HOSTNAME_DEFAULT
#define LINK_HOSTNAME_DEFAULT "teensylink"  // mDNS teensylink.local, and the access point's name
#endif
#ifndef LINK_AP_PASS
#define LINK_AP_PASS "teensylink"  // everyone can read this default: set your own in LinkLocal.h
#endif

enum {
    kBridgePort = 2323,            // TCP: the Teensy's USB serial, raw bytes both ways
    kTeensyVid = 0x16C0,           // PJRC
    kHalfKayPid = 0x0478,          // the bootloader, a HID device
    kProgramPulseMs = 100,         // a press; 13-17 s held would start the Teensy's restore
    kStaConnectTimeoutMs = 15000,  // then the access point comes up as well
    kApIdleCloseMs = 120000,       // on a network, the access point closes after this long unused
};

// Teensy 4.1 (teensy_loader_cli's table): the image is addressed from the FlexSPI base
#define TEENSY_FLASH_BASE 0x60000000u
#define TEENSY_CODE_SIZE 8126464u
#define TEENSY_BLOCK_SIZE 1024u

#endif // LINK_CONFIG_H
