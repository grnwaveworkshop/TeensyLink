// LinkLog - keeps the last few KB of the ESP32's log in RAM for the web page (/api/log), so the
// log can be read over Wi-Fi when the module has no serial port (the XIAO) or is built in.

#ifndef LINK_LOG_H
#define LINK_LOG_H

#include <stddef.h>

// Hooks esp_log: every line still goes to the UART console and is also kept.
void Log_Init(void);

// Copies the kept log, oldest first, into out (NUL-terminated). Returns the length.
size_t Log_Read(char* out, size_t outSize);

#endif // LINK_LOG_H
