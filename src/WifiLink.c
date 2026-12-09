// WifiLink - network client, access-point fallback, mDNS. See WifiLink.h.
//
// With a saved network the module joins it; if no address comes within kStaConnectTimeoutMs the
// access point comes up beside the client (AP+STA) and the client retries every 30 s: each try
// scans the channels, which briefly disturbs the access point's own clients.

#include "WifiLink.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "LinkConfig.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/timers.h"
#include "mdns.h"
#include "nvs.h"

static const char* kTag = "wifi";
static const char* kNvsSpace = "wifi";

enum { kGotIp = BIT0, kFallbackRetryMs = 30000 };

static EventGroupHandle_t sEvents;
static TimerHandle_t sRetryTimer;
static WifiStatus sStatus;
static char sPass[65];
static esp_netif_t* spSta;
static bool sFallback;

static void LoadSettings(void)
{
    strlcpy(sStatus.hostname, LINK_HOSTNAME_DEFAULT, sizeof(sStatus.hostname));
    nvs_handle_t h;
    if (nvs_open(kNvsSpace, NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(sStatus.ssid);
    if (nvs_get_str(h, "ssid", sStatus.ssid, &len) != ESP_OK) sStatus.ssid[0] = '\0';
    len = sizeof(sPass);
    if (nvs_get_str(h, "pass", sPass, &len) != ESP_OK) sPass[0] = '\0';
    char host[sizeof(sStatus.hostname)];
    len = sizeof(host);
    if (nvs_get_str(h, "host", host, &len) == ESP_OK && host[0]) strlcpy(sStatus.hostname, host, sizeof(host));
    nvs_close(h);
}

static void RetryTimerCb(TimerHandle_t timer)
{
    (void)timer;
    esp_wifi_connect();
}

static void OnEvent(void* arg, esp_event_base_t base, int32_t id, void* data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (sStatus.ssid[0]) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        // The reason once per change (201 not found, 15 / 202 / 204 the password, 210+ no
        // SAE/PSK match): the client retries at once and would repeat it
        static uint8_t lastReason;
        const uint8_t reason = ((const wifi_event_sta_disconnected_t*)data)->reason;
        if (sStatus.staConnected) {
            ESP_LOGW(kTag, "lost %s (reason %u)", sStatus.ssid, reason);
        } else if (reason != lastReason) {
            ESP_LOGW(kTag, "%s: not joined (reason %u)", sStatus.ssid, reason);
        }
        lastReason = reason;
        sStatus.staConnected = false;
        sStatus.staIp[0] = '\0';
        xEventGroupClearBits(sEvents, kGotIp);
        if (!sStatus.ssid[0]) return;
        if (sFallback) {
            xTimerStart(sRetryTimer, 0);
        } else {
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t* e = (const ip_event_got_ip_t*)data;
        snprintf(sStatus.staIp, sizeof(sStatus.staIp), IPSTR, IP2STR(&e->ip_info.ip));
        sStatus.staConnected = true;
        xEventGroupSetBits(sEvents, kGotIp);
        ESP_LOGI(kTag, "joined %s as %s (%s.local)", sStatus.ssid, sStatus.staIp, sStatus.hostname);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(kTag, "a client joined the access point");
    }
}

static void StartAccessPoint(bool besideClient)
{
    wifi_config_t ap = {0};
    strlcpy((char*)ap.ap.ssid, LINK_AP_SSID, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = (uint8_t)strlen(LINK_AP_SSID);
    strlcpy((char*)ap.ap.password, LINK_AP_PASS, sizeof(ap.ap.password));
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap.ap.max_connection = 4;
    ap.ap.channel = 6;

    if (besideClient) {
        sFallback = true;
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
        ESP_LOGW(kTag, "%s not found: access point up too, retrying every %d s", sStatus.ssid,
                 kFallbackRetryMs / 1000);
    } else {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
        ESP_ERROR_CHECK(esp_wifi_start());
        ESP_LOGW(kTag, "no network saved");
    }
    sStatus.apOn = true;
    ESP_LOGI(kTag, "access point \"%s\" (password \"%s\"): http://192.168.4.1/", LINK_AP_SSID, LINK_AP_PASS);
}

static void StartMdns(void)
{
    if (mdns_init() != ESP_OK) {
        ESP_LOGE(kTag, "mDNS failed to start");
        return;
    }
    mdns_hostname_set(sStatus.hostname);
    mdns_instance_name_set("TeensyLink");
    mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    mdns_service_add(NULL, "_teensylink", "_tcp", kBridgePort, NULL, 0);
}

esp_err_t Wifi_Start(void)
{
    LoadSettings();
    sEvents = xEventGroupCreate();
    sRetryTimer = xTimerCreate("wifi_retry", pdMS_TO_TICKS(kFallbackRetryMs), pdFALSE, NULL, RetryTimerCb);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    spSta = esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();
    esp_netif_set_hostname(spSta, sStatus.hostname);

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, OnEvent, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, OnEvent, NULL));

    if (sStatus.ssid[0]) {
        wifi_config_t sta = {0};
        strlcpy((char*)sta.sta.ssid, sStatus.ssid, sizeof(sta.sta.ssid));
        strlcpy((char*)sta.sta.password, sPass, sizeof(sta.sta.password));
        sta.sta.threshold.authmode = sPass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        sta.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
        ESP_ERROR_CHECK(esp_wifi_start());
        ESP_LOGI(kTag, "joining %s", sStatus.ssid);
        const EventBits_t bits =
            xEventGroupWaitBits(sEvents, kGotIp, pdFALSE, pdTRUE, pdMS_TO_TICKS(kStaConnectTimeoutMs));
        if (!(bits & kGotIp)) StartAccessPoint(true);
    } else {
        StartAccessPoint(false);
    }
    esp_wifi_set_ps(WIFI_PS_NONE);  // the bridge's latency over the radio's power
    StartMdns();
    return ESP_OK;
}

WifiStatus Wifi_Status(void)
{
    WifiStatus s = sStatus;
    wifi_ap_record_t ap;
    s.rssi = (s.staConnected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? ap.rssi : 0;
    return s;
}

static bool HostnameValid(const char* h)
{
    const size_t n = strlen(h);
    if (n == 0 || n >= sizeof(sStatus.hostname)) return false;
    for (size_t i = 0; i < n; i++) {
        if (!isalnum((unsigned char)h[i]) && h[i] != '-') return false;
    }
    return true;
}

esp_err_t Wifi_Save(const char* ssid, const char* pass, const char* hostname)
{
    if (ssid && strlen(ssid) > 32) return ESP_ERR_INVALID_ARG;
    if (pass && strlen(pass) > 64) return ESP_ERR_INVALID_ARG;
    if (pass && pass[0] && strlen(pass) < 8) return ESP_ERR_INVALID_ARG;  // WPA2's minimum
    if (hostname && hostname[0] && !HostnameValid(hostname)) return ESP_ERR_INVALID_ARG;

    nvs_handle_t h;
    esp_err_t err = nvs_open(kNvsSpace, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    if (ssid) {
        nvs_set_str(h, "ssid", ssid);
        nvs_set_str(h, "pass", pass ? pass : "");
    }
    if (hostname && hostname[0]) nvs_set_str(h, "host", hostname);
    err = nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(kTag, "saved: network \"%s\", hostname \"%s\"", ssid ? ssid : sStatus.ssid,
             (hostname && hostname[0]) ? hostname : sStatus.hostname);
    return err;
}

static const char* AuthText(wifi_auth_mode_t a)
{
    switch (a) {
        case WIFI_AUTH_OPEN: return "open";
        case WIFI_AUTH_WEP: return "WEP";
        case WIFI_AUTH_WPA_PSK: return "WPA";
        case WIFI_AUTH_WPA2_PSK: return "WPA2";
        case WIFI_AUTH_WPA_WPA2_PSK: return "WPA/WPA2";
        case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2-Enterprise";
        case WIFI_AUTH_WPA3_PSK: return "WPA3";
        case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3";
        case WIFI_AUTH_OWE: return "OWE";
        default: return "other";
    }
}

int Wifi_Scan(WifiNetwork* out, int max)
{
    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) != ESP_OK) return -1;
    if (mode == WIFI_MODE_AP) esp_wifi_set_mode(WIFI_MODE_APSTA);  // a scan needs the client side

    wifi_scan_config_t cfg = {.show_hidden = true};
    if (esp_wifi_scan_start(&cfg, true) != ESP_OK) return -1;
    uint16_t n = (uint16_t)max;
    static wifi_ap_record_t recs[24];
    if (n > 24) n = 24;
    if (esp_wifi_scan_get_ap_records(&n, recs) != ESP_OK) return -1;
    for (int i = 0; i < n; i++) {
        strlcpy(out[i].ssid, (const char*)recs[i].ssid, sizeof(out[i].ssid));
        out[i].channel = recs[i].primary;
        out[i].rssi = recs[i].rssi;
        out[i].auth = AuthText(recs[i].authmode);
    }
    return n;
}
