// LinkLog - the log ring for /api/log. See LinkLog.h.

#include "LinkLog.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"

enum { kRingSize = 8192, kLineMax = 256 };

static char sRing[kRingSize];
static size_t sHead;  // next write position
static bool sWrapped;
static portMUX_TYPE sLock = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t sUartVprintf;

static int LogVprintf(const char* fmt, va_list args)
{
    char line[kLineMax];
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);
    if (n > (int)sizeof(line) - 1) n = sizeof(line) - 1;

    if (n > 0) {
        portENTER_CRITICAL(&sLock);
        for (int i = 0; i < n; i++) {
            const char c = line[i];
            if (c == '\033') continue;  // colour codes: a terminal's, not the web page's
            sRing[sHead] = c;
            sHead = (sHead + 1) % kRingSize;
            if (sHead == 0) sWrapped = true;
        }
        portEXIT_CRITICAL(&sLock);
    }
    return sUartVprintf(fmt, args);
}

void Log_Init(void)
{
    sUartVprintf = esp_log_set_vprintf(LogVprintf);
}

size_t Log_Read(char* out, size_t outSize)
{
    if (outSize == 0) return 0;
    size_t n = 0;
    portENTER_CRITICAL(&sLock);
    const size_t start = sWrapped ? sHead : 0;
    const size_t avail = sWrapped ? kRingSize : sHead;
    const size_t skip = (avail > outSize - 1) ? avail - (outSize - 1) : 0;  // keep the newest
    for (size_t i = skip; i < avail; i++) out[n++] = sRing[(start + i) % kRingSize];
    portEXIT_CRITICAL(&sLock);
    out[n] = '\0';
    return n;
}
