// LinkLog - keeps the last few KB of the ESP32's log in RAM for the web page (/api/log), so the
// log can be read over Wi-Fi when the module has no serial port (the XIAO) or is built in. The
// RAM is not cleared by a restart, so after a crash, a watchdog or a brownout the page still shows
// the lines that led up to it; a power-on starts it empty.

#ifndef LINK_LOG_H
#define LINK_LOG_H

#include <stddef.h>

// Hooks esp_log: every line still goes to the UART console and is also kept. Keeps the previous
// run's lines after a restart, with a line saying what restarted the module.
void Log_Init(void);

// Copies the kept log, oldest first, into out (NUL-terminated). Returns the length.
size_t Log_Read(char* out, size_t outSize);

// Why the module last started: "power-on", "restart", "crash", "task watchdog", "brownout", ...
const char* Log_ResetText(void);

#endif // LINK_LOG_H
