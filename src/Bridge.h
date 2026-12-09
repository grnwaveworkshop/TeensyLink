// Bridge - the Teensy's USB serial on a TCP port (kBridgePort): raw bytes both ways, one client
// at a time (a new one replaces the old). Without a client the Teensy's output is read and
// dropped, so its prints never wait.

#ifndef BRIDGE_H
#define BRIDGE_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    bool clientConnected;
    char clientAddr[24];
    uint32_t toTeensy;    // bytes from the client to the Teensy
    uint32_t fromTeensy;  // bytes from the Teensy sent to a client
    uint32_t dropped;     // Teensy bytes dropped: no client, or the client fell behind
    uint32_t clients;     // connections accepted since boot
} BridgeStats;

// Registers its receiver with UsbLink; before Usb_Start.
void Bridge_Init(void);

// Starts the TCP server; after the network is up.
esp_err_t Bridge_Start(void);

BridgeStats Bridge_Stats(void);

#endif // BRIDGE_H
