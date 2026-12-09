// TeensyProbe - <K...> questions over the USB serial. See TeensyProbe.h.

#include "TeensyProbe.h"

#include <stdlib.h>
#include <string.h>

#include "UsbLink.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

enum { kFrameMax = 256, kPrefixMax = 12 };  // <KX##,...> frames carry a description

static SemaphoreHandle_t sGot;
static portMUX_TYPE sLock = portMUX_INITIALIZER_UNLOCKED;
static volatile bool sWaiting;
static char sPrefix[kPrefixMax];
static char sReply[kFrameMax];

// Frame catcher state, used only on the CDC driver's task
static char sFrame[kFrameMax];
static size_t sFrameLen;
static bool sInFrame;

static void OnTeensyData(const uint8_t* data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        const char c = (char)data[i];
        if (c == '<') {
            sInFrame = true;
            sFrameLen = 0;
        }
        if (!sInFrame) continue;
        if (sFrameLen < kFrameMax - 1) sFrame[sFrameLen++] = c;
        if (c != '>') continue;
        sInFrame = false;
        sFrame[sFrameLen] = '\0';
        if (!sWaiting) continue;
        bool match = false;
        portENTER_CRITICAL(&sLock);
        if (sWaiting && strncmp(sFrame, sPrefix, strlen(sPrefix)) == 0) {
            memcpy(sReply, sFrame, sFrameLen + 1);
            sWaiting = false;
            match = true;
        }
        portEXIT_CRITICAL(&sLock);
        if (match) xSemaphoreGive(sGot);
    }
}

void Probe_Init(void)
{
    sGot = xSemaphoreCreateBinary();
    Usb_AddRxSink(OnTeensyData);
}

bool Probe_Query(const char* cmd, const char* prefix, char* out, size_t outSize, uint32_t timeoutMs,
                 uint32_t resendMs)
{
    xSemaphoreTake(sGot, 0);
    portENTER_CRITICAL(&sLock);
    strlcpy(sPrefix, prefix, sizeof(sPrefix));
    sWaiting = true;
    portEXIT_CRITICAL(&sLock);

    bool got = false;
    const TickType_t start = xTaskGetTickCount();
    while (!got && (xTaskGetTickCount() - start) < pdMS_TO_TICKS(timeoutMs)) {
        if (Usb_State() == TEENSY_SERIAL) Usb_Write((const uint8_t*)cmd, strlen(cmd), 200);
        got = xSemaphoreTake(sGot, pdMS_TO_TICKS(resendMs)) == pdTRUE;
    }

    portENTER_CRITICAL(&sLock);
    sWaiting = false;
    if (got && out && outSize) strlcpy(out, sReply, outSize);
    portEXIT_CRITICAL(&sLock);
    return got;
}

int32_t Probe_Field(const char* frame, int n, int32_t def)
{
    const char* p = strchr(frame, ',');
    for (int i = 0; p && i < n; i++) p = strchr(p + 1, ',');
    if (!p) return def;
    char* end;
    const long v = strtol(p + 1, &end, 10);
    return (end == p + 1) ? def : (int32_t)v;
}
