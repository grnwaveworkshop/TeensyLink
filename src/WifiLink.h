// WifiLink - Wi-Fi: a client of the networks saved in NVS (up to kWifiMaxNetworks; it joins the
// strongest one it hears), and the module's own access point, named after its hostname, when none
// is saved, none is joined within kStaConnectTimeoutMs, or the page or console opens it; mDNS
// (<hostname>.local, default LINK_HOSTNAME_DEFAULT). Once the module is on a network, the access
// point closes when no client has been on it for kApIdleCloseMs.

#ifndef WIFI_LINK_H
#define WIFI_LINK_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

enum { kWifiMaxNetworks = 5 };

typedef struct {
    bool staConnected;
    bool apOn;
    char ssid[33];      // the network joined, or the one being tried; "" if none is saved
    char staIp[16];     // "" until connected
    char hostname[32];
    char apSsid[33];    // the access point's name while it is up (the hostname when it opened)
    char lastFail[128]; // why the last try failed ("<ssid>: not found ..."), "" once joined
    int rssi;           // dBm while connected
    int txDbm;          // the radio's transmit power limit now, whole dBm
    int txSaved;        // the limit saved with Wifi_SetTxPower, 0: the radio's default
    char bssid[18];     // the access point joined ("" if none)
    int channel;        // its channel, 0 if none
    uint32_t drops;     // networks lost while joined, since start-up
    uint32_t rejoins;   // of them, left because the gateway went silent (see WifiLink.c)
    int savedCount;
    char saved[kWifiMaxNetworks][33];  // the saved networks' names (never their passwords)
} WifiStatus;

// Starts Wi-Fi and mDNS; returns once connected or with the access point up.
esp_err_t Wifi_Start(void);

WifiStatus Wifi_Status(void);

// True while the access point is up (cheap: for every DNS query).
bool Wifi_ApOn(void);

// The access point's address (192.168.4.1), in network byte order.
uint32_t Wifi_ApIp(void);

// Adds a network to the saved ones, or changes the password of one already saved, and/or saves a
// hostname (NULL or "" keeps the current one). The others stay saved. A new hostname applies at
// once to <hostname>.local, and to the access point the next time it opens. A new network is
// tried when the module next looks for one (start-up, a lost network, or Wifi_JoinNow).
// ESP_ERR_NO_MEM: kWifiMaxNetworks are saved already.
esp_err_t Wifi_Save(const char* ssid, const char* pass, const char* hostname);

// Not on a network: looks for the saved ones now (a new scan unless one is fresh), with the
// access point kept up so a phone on it sees the result. Returns at once; on a network, nothing.
void Wifi_JoinNow(void);

// Opens the access point beside the network (no-op if it is up). Returns at once.
void Wifi_OpenAp(void);

// Limits the radio's transmit power to dbm (2-20), saved: it applies at once and after a restart.
// 0: back to the radio's default (20 dBm). A lower limit can steady a board whose supply sags
// when it transmits; a strong signal (-60 dBm or better) loses little range by it.
esp_err_t Wifi_SetTxPower(int dbm);

// Forgets a saved network. The module stays on it if it is joined to it now.
// ESP_ERR_NOT_FOUND: no network of that name is saved.
esp_err_t Wifi_Forget(const char* ssid);

typedef struct {
    char ssid[33];
    char bssid[18];    // the access point's address, "aa:bb:cc:dd:ee:ff": a network with repeaters has several
    int channel;
    int rssi;
    const char* auth;  // "WPA2", "WPA2/WPA3", ...
} WifiNetwork;


// Scans the 2.4 GHz channels (blocks ~3 s); fills out[] strongest first and returns the count,
// or -1 if the radio is busy (a join attempt: try again).
int Wifi_Scan(WifiNetwork* out, int max);

#endif // WIFI_LINK_H
