// WifiLink - Wi-Fi: a client of the network saved in NVS, and the module's own access point
// (LINK_AP_SSID) when none is saved or it is not found within kStaConnectTimeoutMs; mDNS
// (<hostname>.local, default LINK_HOSTNAME_DEFAULT).

#ifndef WIFI_LINK_H
#define WIFI_LINK_H

#include <stdbool.h>

#include "esp_err.h"

typedef struct {
    bool staConnected;
    bool apOn;
    char ssid[33];      // the saved network, "" if none
    char staIp[16];     // "" until connected
    char hostname[32];
    int rssi;           // dBm while connected
} WifiStatus;

// Starts Wi-Fi and mDNS; returns once connected or with the access point up.
esp_err_t Wifi_Start(void);

WifiStatus Wifi_Status(void);

// Saves a network and a hostname (NULL or "" keeps the current one); takes effect on restart.
esp_err_t Wifi_Save(const char* ssid, const char* pass, const char* hostname);

typedef struct {
    char ssid[33];
    int channel;
    int rssi;
    const char* auth;  // "WPA2", "WPA2/WPA3", ...
} WifiNetwork;

// Scans the 2.4 GHz channels (blocks ~3 s); fills out[] strongest first and returns the count,
// or -1 if the radio is busy (a join attempt: try again).
int Wifi_Scan(WifiNetwork* out, int max);

#endif // WIFI_LINK_H
