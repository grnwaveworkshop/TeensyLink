// TeensyProbe - asks the Teensy's firmware a <K...> question over the USB serial and waits for
// the reply frame: <KT> for its state before a flash, <KP> for its version after one, <KM> for
// its MTP file mode (README.md, "What the Teensy's firmware can answer").

#ifndef TEENSY_PROBE_H
#define TEENSY_PROBE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Registers its receiver with UsbLink; before Usb_Start.
void Probe_Init(void);

// Sends cmd (e.g. "<KT>") every resendMs and waits up to timeoutMs for a frame that starts with
// prefix (e.g. "<KT,"). On success copies the frame (cut to outSize) into out.
bool Probe_Query(const char* cmd, const char* prefix, char* out, size_t outSize, uint32_t timeoutMs,
                 uint32_t resendMs);

// The n-th comma-separated field after the command (n = 0 for the first), as an integer;
// def when missing. "<KT,1234,2,255,...>" field 1 = 2.
int32_t Probe_Field(const char* frame, int n, int32_t def);

#endif // TEENSY_PROBE_H
