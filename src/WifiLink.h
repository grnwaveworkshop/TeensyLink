// WifiLink - Wi-Fi: a client of the networks saved in NVS (up to kWifiMaxNetworks; it joins the
// strongest one it hears), and the module's own access point (LINK_AP_SSID) when none is saved
// or none is joined within kStaConnectTimeoutMs; mDNS (<hostname>.local, default
// LINK_HOSTNAME_DEFAULT).

#ifndef WIFI_LINK_H
#define WIFI_LINK_H

#include <stdbool.h>

#include "esp_err.h"

enum { kWifiMaxNetworks = 5 };

typedef struct {
    bool staConnected;
    bool apOn;
    char ssid[33];      // the network joined, or the one being tried; "" if none is saved
    char staIp[16];     // "" until connected
    char hostname[32];
    int rssi;           // dBm while connected
    int savedCount;
    char saved[kWifiMaxNetworks][33];  // the saved networks' names (never their passwords)
} WifiStatus;

// Starts Wi-Fi and mDNS; returns once connected or with the access point up.
esp_err_t Wifi_Start(void);

WifiStatus Wifi_Status(void);

// Adds a network to the saved ones, or changes the password of one already saved, and/or saves a
// hostname (NULL or "" keeps the current one). The others stay saved. A new hostname takes effect
// on restart; a new network the next time the module looks for one (start-up, or a lost network).
// ESP_ERR_NO_MEM: kWifiMaxNetworks are saved already.
esp_err_t Wifi_Save(const char* ssid, const char* pass, const char* hostname);

// Forgets a saved network. The module stays on it if it is joined to it now.
// ESP_ERR_NOT_FOUND: no network of that name is saved.
esp_err_t Wifi_Forget(const char* ssid);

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
