// WifiLink - network client, access-point fallback, mDNS. See WifiLink.h.
//
// Up to kWifiMaxNetworks networks are saved. To join one, the module scans and tries the saved
// networks it hears, strongest first, or every saved one in turn when it hears none (a hidden
// network, or a scan that missed it). With no address within kStaConnectTimeoutMs of start-up, or
// kStaConnectTimeoutMs after losing a network, the access point comes up beside the client
// (AP+STA) and the client tries again every 30 s, each round starting with a new scan, which
// briefly disturbs the access point's own clients. Scans, joins and the access point all run in
// one task (Worker), so they never overlap; the console's scan waits for them.

#include "WifiLink.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "LinkConfig.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "mdns.h"
#include "nvs.h"

static const char* kTag = "wifi";
static const char* kNvsSpace = "wifi";

// kAssoc: a network accepted the module (a DHCP server can take another 10 s to give an address)
enum { kGotIp = BIT0, kAssoc = BIT1, kFallbackRetryMs = 30000, kScanMax = 24, kScanWaitMs = 6000 };
enum { kScanFreshMs = 20000 };  // a join attempt reuses a scan this recent
enum { kNtfTry = 1u << 0, kNtfLost = 1u << 1, kNtfFallback = 1u << 2 };

typedef struct {
    char ssid[33];
    char pass[65];
} SavedNet;

static EventGroupHandle_t sEvents;
static TimerHandle_t sRetryTimer;  // the next try, while the access point is up
static TimerHandle_t sLostTimer;   // a joined network gone this long: look for the others
static TaskHandle_t sWorker;
static SemaphoreHandle_t sRadio;   // scans and mode changes (sRecs)
static SemaphoreHandle_t sList;    // sNets, sNetCount
static WifiStatus sStatus;
static SavedNet sNets[kWifiMaxNetworks];
static int sNetCount;
static SavedNet sCand[kWifiMaxNetworks];  // this round's networks to try, in order (Worker)
static int sCandCount;
static volatile int sCandPos;
static wifi_ap_record_t sRecs[kScanMax];
static int sRecCount = -1;   // sRecs' count, -1 before the first scan or after a failed one
static TickType_t sScanAt;   // when sRecs was filled
static esp_netif_t* spSta;
static volatile bool sFallback;

static int FindNet(const char* ssid)
{
    for (int i = 0; i < sNetCount; i++) {
        if (strcmp(sNets[i].ssid, ssid) == 0) return i;
    }
    return -1;
}

// The networks are "ssid0".."ssid4" / "pass0".."pass4". v0.4.0 and earlier kept one network under
// "ssid" / "pass": it is read too (added if it is not in the list), and SaveList writes the first
// network there as well, so a rollback to an older firmware still joins it.
static void LoadSettings(void)
{
    strlcpy(sStatus.hostname, LINK_HOSTNAME_DEFAULT, sizeof(sStatus.hostname));
    sNetCount = 0;
    nvs_handle_t h;
    if (nvs_open(kNvsSpace, NVS_READONLY, &h) != ESP_OK) return;
    for (int i = 0; i < kWifiMaxNetworks; i++) {
        char key[8];
        SavedNet* n = &sNets[sNetCount];
        snprintf(key, sizeof(key), "ssid%d", i);
        size_t len = sizeof(n->ssid);
        if (nvs_get_str(h, key, n->ssid, &len) != ESP_OK || !n->ssid[0]) continue;
        snprintf(key, sizeof(key), "pass%d", i);
        len = sizeof(n->pass);
        if (nvs_get_str(h, key, n->pass, &len) != ESP_OK) n->pass[0] = '\0';
        sNetCount++;
    }
    SavedNet old = {0};
    size_t len = sizeof(old.ssid);
    if (sNetCount < kWifiMaxNetworks && nvs_get_str(h, "ssid", old.ssid, &len) == ESP_OK && old.ssid[0] &&
        FindNet(old.ssid) < 0) {
        len = sizeof(old.pass);
        if (nvs_get_str(h, "pass", old.pass, &len) != ESP_OK) old.pass[0] = '\0';
        sNets[sNetCount++] = old;
        memset(&old, 0, sizeof(old));
    }
    char host[sizeof(sStatus.hostname)];
    len = sizeof(host);
    if (nvs_get_str(h, "host", host, &len) == ESP_OK && host[0]) strlcpy(sStatus.hostname, host, sizeof(host));
    nvs_close(h);
}

// Writes sNets (the caller holds sList); the caller commits.
static esp_err_t SaveList(nvs_handle_t h)
{
    for (int i = 0; i < kWifiMaxNetworks; i++) {
        char sk[8], pk[8];
        snprintf(sk, sizeof(sk), "ssid%d", i);
        snprintf(pk, sizeof(pk), "pass%d", i);
        if (i < sNetCount) {
            esp_err_t err = nvs_set_str(h, sk, sNets[i].ssid);
            if (err == ESP_OK) err = nvs_set_str(h, pk, sNets[i].pass);
            if (err != ESP_OK) return err;
        } else {
            nvs_erase_key(h, sk);  // ESP_ERR_NVS_NOT_FOUND when it was never written: fine
            nvs_erase_key(h, pk);
        }
    }
    if (sNetCount > 0) {  // for a rollback to v0.4.0 or earlier
        esp_err_t err = nvs_set_str(h, "ssid", sNets[0].ssid);
        if (err == ESP_OK) err = nvs_set_str(h, "pass", sNets[0].pass);
        return err;
    }
    nvs_erase_key(h, "ssid");
    nvs_erase_key(h, "pass");
    return ESP_OK;
}

// Scans into sRecs (blocks ~2-3 s); the count, or -1 if the radio is busy. The caller holds sRadio.
static int ScanLocked(void)
{
    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) != ESP_OK) return -1;
    if (mode == WIFI_MODE_AP) esp_wifi_set_mode(WIFI_MODE_APSTA);  // a scan needs the client side

    sRecCount = -1;
    wifi_scan_config_t cfg = {.show_hidden = true};
    if (esp_wifi_scan_start(&cfg, true) != ESP_OK) return -1;
    uint16_t n = kScanMax;
    if (esp_wifi_scan_get_ap_records(&n, sRecs) != ESP_OK) return -1;
    sRecCount = n;
    sScanAt = xTaskGetTickCount();
    return n;
}

// This round's networks to try: the saved ones the scan heard (sRecs, `heard` of them), strongest
// first, or every saved one in turn when it heard none. Worker, holding sRadio.
static void BuildCandidates(int heard)
{
    int best[kWifiMaxNetworks];
    xSemaphoreTake(sList, portMAX_DELAY);
    const int count = sNetCount;
    for (int i = 0; i < count; i++) {
        best[i] = INT_MIN;
        for (int r = 0; r < heard; r++) {
            if (strcmp((const char*)sRecs[r].ssid, sNets[i].ssid) == 0 && sRecs[r].rssi > best[i]) {
                best[i] = sRecs[r].rssi;
            }
        }
    }
    sCandCount = 0;
    for (;;) {
        int pick = -1;
        for (int i = 0; i < count; i++) {
            if (best[i] != INT_MIN && (pick < 0 || best[i] > best[pick])) pick = i;
        }
        if (pick < 0) break;
        sCand[sCandCount++] = sNets[pick];
        best[pick] = INT_MIN;
    }
    const int nHeard = sCandCount;
    if (nHeard == 0) {
        for (int i = 0; i < count; i++) sCand[sCandCount++] = sNets[i];
    }
    xSemaphoreGive(sList);
    sCandPos = 0;
    ESP_LOGI(kTag, "heard %d of the %d saved network%s", nHeard, count, count == 1 ? "" : "s");
}

static void TryNext(void)
{
    xSemaphoreTake(sRadio, portMAX_DELAY);
    if (sCandPos >= sCandCount) {
        const bool fresh = sRecCount >= 0 && xTaskGetTickCount() - sScanAt < pdMS_TO_TICKS(kScanFreshMs);
        const int heard = fresh ? sRecCount : ScanLocked();
        BuildCandidates(heard > 0 ? heard : 0);
    }
    if (sCandPos >= sCandCount) {  // none saved any more
        xSemaphoreGive(sRadio);
        return;
    }
    const SavedNet* n = &sCand[sCandPos++];
    wifi_config_t sta = {0};
    strlcpy((char*)sta.sta.ssid, n->ssid, sizeof(sta.sta.ssid));
    strlcpy((char*)sta.sta.password, n->pass, sizeof(sta.sta.password));
    sta.sta.threshold.authmode = n->pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    sta.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    // Of a network's access points, the strongest (the default joins the first found from channel 1)
    sta.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    sta.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    strlcpy(sStatus.ssid, n->ssid, sizeof(sStatus.ssid));
    esp_wifi_set_config(WIFI_IF_STA, &sta);
    memset(&sta, 0, sizeof(sta));
    const esp_err_t err = esp_wifi_connect();
    xSemaphoreGive(sRadio);
    ESP_LOGI(kTag, "joining %s", sStatus.ssid);
    if (err != ESP_OK) {  // no event follows a refused try: the next one later
        ESP_LOGW(kTag, "%s: %s", sStatus.ssid, esp_err_to_name(err));
        xTimerStart(sRetryTimer, 0);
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

    xSemaphoreTake(sRadio, portMAX_DELAY);
    if (besideClient) {
        sFallback = true;
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
        ESP_LOGW(kTag, "no saved network joined: access point up too, trying again every %d s",
                 kFallbackRetryMs / 1000);
    } else {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
        ESP_ERROR_CHECK(esp_wifi_start());
        ESP_LOGW(kTag, "no network saved");
    }
    xSemaphoreGive(sRadio);
    sStatus.apOn = true;
    ESP_LOGI(kTag, "access point \"%s\" (password \"%s\"): http://192.168.4.1/", LINK_AP_SSID, LINK_AP_PASS);
}

static void Worker(void* arg)
{
    (void)arg;
    for (;;) {
        uint32_t bits = 0;
        xTaskNotifyWait(0, UINT32_MAX, &bits, portMAX_DELAY);
        if ((bits & (kNtfLost | kNtfFallback)) && !sStatus.staConnected) {
            if (bits & kNtfLost) {
                ESP_LOGW(kTag, "%s gone for %d s: looking for the saved networks", sStatus.ssid,
                         kStaConnectTimeoutMs / 1000);
            }
            sCandPos = sCandCount;  // the next try builds a new list (a new scan unless one is fresh)
            if (!sFallback) StartAccessPoint(true);
            xTimerStart(sRetryTimer, 0);  // (a try still under way restarts it when it fails)
        }
        if ((bits & kNtfTry) && !sStatus.staConnected) TryNext();
    }
}

static void RetryTimerCb(TimerHandle_t timer)
{
    (void)timer;
    xTaskNotify(sWorker, kNtfTry, eSetBits);
}

static void LostTimerCb(TimerHandle_t timer)
{
    (void)timer;
    xTaskNotify(sWorker, kNtfLost, eSetBits);
}

static void OnEvent(void* arg, esp_event_base_t base, int32_t id, void* data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        // The reason once per change (201 not found, 15 / 202 / 204 the password, 210+ no
        // SAE/PSK match): a failed try is repeated and would log it each time
        static uint8_t lastReason;
        const uint8_t reason = ((const wifi_event_sta_disconnected_t*)data)->reason;
        const bool wasJoined = sStatus.staConnected;
        if (wasJoined) {
            ESP_LOGW(kTag, "lost %s (reason %u)", sStatus.ssid, reason);
        } else if (reason != lastReason) {
            ESP_LOGW(kTag, "%s: not joined (reason %u)", sStatus.ssid, reason);
        }
        lastReason = reason;
        sStatus.staConnected = false;
        sStatus.staIp[0] = '\0';
        xEventGroupClearBits(sEvents, kGotIp | kAssoc);
        if (wasJoined) {
            xTimerStart(sLostTimer, 0);
            esp_wifi_connect();  // the same network again at once...
        } else if (xTimerIsTimerActive(sLostTimer)) {
            esp_wifi_connect();  // ...until sLostTimer runs out
        } else if (sFallback) {
            xTimerStart(sRetryTimer, 0);  // the next try in 30 s
        } else {
            xTaskNotify(sWorker, kNtfTry, eSetBits);  // starting up: the next saved network now
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t* e = (const ip_event_got_ip_t*)data;
        snprintf(sStatus.staIp, sizeof(sStatus.staIp), IPSTR, IP2STR(&e->ip_info.ip));
        sStatus.staConnected = true;
        xTimerStop(sLostTimer, 0);
        xTimerStop(sRetryTimer, 0);
        sCandPos = sCandCount;  // the next search builds a new list
        xEventGroupSetBits(sEvents, kGotIp);
        ESP_LOGI(kTag, "joined %s as %s (%s.local)", sStatus.ssid, sStatus.staIp, sStatus.hostname);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        xEventGroupSetBits(sEvents, kAssoc);
        if (xTimerIsTimerActive(sLostTimer)) xTimerReset(sLostTimer, 0);  // the address: 15 s more
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(kTag, "a client joined the access point");
    }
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
    sList = xSemaphoreCreateMutex();
    sRadio = xSemaphoreCreateMutex();
    xSemaphoreTake(sList, portMAX_DELAY);
    LoadSettings();
    const int count = sNetCount;
    xSemaphoreGive(sList);
    sEvents = xEventGroupCreate();
    sRetryTimer = xTimerCreate("wifi_retry", pdMS_TO_TICKS(kFallbackRetryMs), pdFALSE, NULL, RetryTimerCb);
    sLostTimer = xTimerCreate("wifi_lost", pdMS_TO_TICKS(kStaConnectTimeoutMs), pdFALSE, NULL, LostTimerCb);
    xTaskCreate(Worker, "wifi", 4096, NULL, 4, &sWorker);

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

    if (count > 0) {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_start());
        ESP_LOGI(kTag, "%d network%s saved", count, count == 1 ? "" : "s");
        xTaskNotify(sWorker, kNtfTry, eSetBits);
        EventBits_t bits =
            xEventGroupWaitBits(sEvents, kGotIp, pdFALSE, pdTRUE, pdMS_TO_TICKS(kStaConnectTimeoutMs));
        if (!(bits & kGotIp) && (xEventGroupGetBits(sEvents) & kAssoc)) {
            ESP_LOGI(kTag, "on %s, waiting for an address", sStatus.ssid);
            bits = xEventGroupWaitBits(sEvents, kGotIp, pdFALSE, pdTRUE, pdMS_TO_TICKS(kStaConnectTimeoutMs));
        }
        if (!(bits & kGotIp)) {
            xTaskNotify(sWorker, kNtfFallback, eSetBits);
            for (int i = 0; i < 100 && !sStatus.apOn && !sStatus.staConnected; i++) vTaskDelay(pdMS_TO_TICKS(20));
        }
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
    s.savedCount = 0;
    if (sList && xSemaphoreTake(sList, pdMS_TO_TICKS(500)) == pdTRUE) {
        s.savedCount = sNetCount;
        for (int i = 0; i < sNetCount; i++) strlcpy(s.saved[i], sNets[i].ssid, sizeof(s.saved[i]));
        xSemaphoreGive(sList);
    }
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
    if (ssid && !ssid[0]) ssid = NULL;
    if (hostname && !hostname[0]) hostname = NULL;
    if (!ssid && !hostname) return ESP_ERR_INVALID_ARG;
    if (ssid && strlen(ssid) > 32) return ESP_ERR_INVALID_ARG;
    if (pass && strlen(pass) > 64) return ESP_ERR_INVALID_ARG;
    if (pass && pass[0] && strlen(pass) < 8) return ESP_ERR_INVALID_ARG;  // WPA2's minimum
    if (hostname && !HostnameValid(hostname)) return ESP_ERR_INVALID_ARG;
    if (!sList) return ESP_ERR_INVALID_STATE;  // Wi-Fi not started yet

    xSemaphoreTake(sList, portMAX_DELAY);
    if (ssid) {
        int i = FindNet(ssid);
        if (i < 0) {
            if (sNetCount >= kWifiMaxNetworks) {
                xSemaphoreGive(sList);
                return ESP_ERR_NO_MEM;
            }
            i = sNetCount++;
            strlcpy(sNets[i].ssid, ssid, sizeof(sNets[i].ssid));
        }
        strlcpy(sNets[i].pass, pass ? pass : "", sizeof(sNets[i].pass));
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(kNvsSpace, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        if (ssid) err = SaveList(h);
        if (err == ESP_OK && hostname) err = nvs_set_str(h, "host", hostname);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    const int count = sNetCount;
    xSemaphoreGive(sList);
    if (ssid) ESP_LOGI(kTag, "saved network \"%s\" (%d saved)", ssid, count);
    if (hostname) ESP_LOGI(kTag, "saved hostname \"%s\" (used after a restart)", hostname);
    return err;
}

esp_err_t Wifi_Forget(const char* ssid)
{
    if (!ssid || !ssid[0]) return ESP_ERR_INVALID_ARG;
    if (!sList) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(sList, portMAX_DELAY);
    const int i = FindNet(ssid);
    if (i < 0) {
        xSemaphoreGive(sList);
        return ESP_ERR_NOT_FOUND;
    }
    memmove(&sNets[i], &sNets[i + 1], (size_t)(sNetCount - i - 1) * sizeof(sNets[0]));
    sNetCount--;
    memset(&sNets[sNetCount], 0, sizeof(sNets[0]));
    nvs_handle_t h;
    esp_err_t err = nvs_open(kNvsSpace, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = SaveList(h);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    const int count = sNetCount;
    xSemaphoreGive(sList);
    ESP_LOGI(kTag, "forgot network \"%s\" (%d saved)", ssid, count);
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
    if (!sRadio || xSemaphoreTake(sRadio, pdMS_TO_TICKS(kScanWaitMs)) != pdTRUE) return -1;
    const int n = ScanLocked();
    const int count = n < max ? n : max;
    for (int i = 0; i < count; i++) {
        strlcpy(out[i].ssid, (const char*)sRecs[i].ssid, sizeof(out[i].ssid));
        out[i].channel = sRecs[i].primary;
        out[i].rssi = sRecs[i].rssi;
        out[i].auth = AuthText(sRecs[i].authmode);
    }
    xSemaphoreGive(sRadio);
    return count;
}
