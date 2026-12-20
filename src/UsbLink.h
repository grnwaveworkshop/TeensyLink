// UsbLink - the ESP32-S3's USB host on the Teensy's USB port: finds the Teensy as its USB serial
// (CDC-ACM, any PJRC product id but the bootloader's) or as its bootloader (HalfKay, PID
// 0x0478), reads the serial all the time, writes to it, sends the 134-baud reboot request and
// the bootloader's block writes (docs/ARCHITECTURE.md, "How a flash works").

#ifndef USB_LINK_H
#define USB_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    TEENSY_NONE = 0,  // nothing on the port, or a device that is not a Teensy
    TEENSY_SERIAL,    // the running firmware's USB serial is open
    TEENSY_HALFKAY,   // the bootloader
} TeensyState;

// Receives everything the Teensy prints, from the CDC driver's task: keep it short.
typedef void (*UsbRxFn)(const uint8_t* data, size_t len);

// Registers a receiver (at most two), before Usb_Start.
void Usb_AddRxSink(UsbRxFn fn);

esp_err_t Usb_Start(void);

TeensyState Usb_State(void);
const char* Usb_StateText(TeensyState state);
uint16_t Usb_SerialPid(void);  // the running firmware's product id (0x04D5 = MTP disk + serial)

// Counts the bootloader's attaches since the module started (1 = the first). The bootloader erases
// the flash once per session, at the first write, so a second image written into the same session
// lands on the first one's bits and is corrupt: a new number means a fresh session.
uint32_t Usb_HalfKaySession(void);

// Waits until the Teensy is in state; true if it got there within timeoutMs.
bool Usb_WaitState(TeensyState state, uint32_t timeoutMs);

// Writes to the Teensy's USB serial; blocks while the Teensy is not reading (USB flow control).
esp_err_t Usb_Write(const uint8_t* data, size_t len, uint32_t timeoutMs);

// The 134-baud SET_LINE_CODING request: the running firmware reboots into the bootloader.
esp_err_t Usb_RequestBootloader(void);

// One HID SET_REPORT to the bootloader (a block write or the boot command), waited for up to
// timeoutMs. The caller retries, as teensy_loader_cli does.
esp_err_t Usb_HalfKayWrite(const uint8_t* report, uint16_t len, uint32_t timeoutMs);

// The MTP interface (USB_MTPDISK_SERIAL's interface 2, class 0x06), claimed beside the serial
// when the firmware has one. For MtpHost; one caller at a time.
bool Usb_MtpPresent(void);

// Counts MTP claims: a new value means the Teensy re-enumerated (rebooted, re-plugged).
uint32_t Usb_MtpGeneration(void);

// One bulk OUT transfer: head (headLen bytes, head may be NULL) then data, at most kUsbMtpOutMax
// in all. No zero-length packet follows one that ends on a packet boundary: MTP_Teensy counts a
// data phase by its header's length and does not wait for one.
enum { kUsbMtpOutMax = 8192 };
esp_err_t Usb_MtpOut(const void* head, size_t headLen, const void* data, size_t len, uint32_t timeoutMs);

// One bulk IN transfer of up to kUsbMtpInMax bytes; a short or zero-length packet ends it.
// *data points into this module's buffer, valid until the next call. A timeout cancels it.
enum { kUsbMtpInMax = 16384 };
esp_err_t Usb_MtpIn(const uint8_t** data, size_t* got, uint32_t timeoutMs);

// The same, at most maxBytes (rounded down to whole packets, at least one packet).
esp_err_t Usb_MtpInUpTo(const uint8_t** data, size_t* got, size_t maxBytes, uint32_t timeoutMs);

#endif // USB_LINK_H
