// WifiLink - network client, access-point fallback, mDNS. See WifiLink.h.
//
// Up to kWifiMaxNetworks networks are saved. To join one, the module scans and tries the saved
// networks it hears, strongest first, or every saved one in turn when it hears none (a hidden
// network, or a scan that missed it). With no address within kStaConnectTimeoutMs of start-up, or
// kStaConnectTimeoutMs after losing a network, the access point comes up beside the client
// (AP+STA) and the client tries again every 30 s, each round starting with a new scan, which
// briefly disturbs the access point's own clients. Scans, joins and the access point all run in
// one task (Worker), so they never overlap; the console's scan waits for them.
//
// The access point is named after the hostname when it opens. A network saved from its page is
// tried at once (Wifi_JoinNow) with the access point kept up, so the phone that sent it sees the
// result; it may drop off for a moment when the radio moves to that network's channel. Once the
// module is on a network, the access point closes after kApIdleCloseMs with no client on it.

#include "WifiLink.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "LinkConfig.h"
#include "Updater.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "mdns.h"
#include "nvs.h"
#include "ping/ping_sock.h"

static const char* kTag = "wifi";
static const char* kNvsSpace = "wifi";

// kAssoc: a network accepted the module (a DHCP server can take another 10 s to give an address)
enum { kGotIp = BIT0, kAssoc = BIT1, kFallbackRetryMs = 30000, kScanMax = 24, kScanWaitMs = 6000 };
enum { kScanFreshMs = 20000 };  // a join attempt reuses a scan this recent
enum { kNtfTry = 1u << 0, kNtfLost = 1u << 1, kNtfFallback = 1u << 2, kNtfJoin = 1u << 3,
       kNtfOpenAp = 1u << 4, kNtfApCheck = 1u << 5, kNtfHealth = 1u << 6, kNtfGotIp = 1u << 7 };
enum { kApCheckMs = 10000 };  // how often an open access point counts its clients
// The link's health, every kHealthMs. Joined: the gateway is pinged every kPingMs, and once it has
// answered, kGwSilentMs without an answer means the network dropped the module without telling it
// (the radio still hears the beacons): leave and join again. Off every network for kOffRestartMs
// with no client on the access point and no flash running: restart (a radio that no longer joins;
// the log is kept across it).
enum { kHealthMs = 5000, kPingMs = 5000, kGwSilentMs = 30000, kOffRestartMs = 5 * 60 * 1000 };
enum { kTxDbmMin = 2, kTxDbmMax = 20 };  // the radio's range (0.25 dBm steps, whole dBm here)

typedef struct {
    char ssid[33];
    char pass[65];
} SavedNet;

static EventGroupHandle_t sEvents;
static TimerHandle_t sRetryTimer;  // the next try, while the access point is up
static TimerHandle_t sLostTimer;   // a joined network gone this long: look for the others
static TimerHandle_t sApTimer;     // kApCheckMs while the access point is up
static int sApIdleMs;              // on a network with no client on the access point (Worker)
static uint32_t sApIp;             // the access point's address, network byte order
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
static TimerHandle_t sHealthTimer;        // kHealthMs, always running
static esp_ping_handle_t sPing;           // the gateway, while joined (Worker)
static volatile uint32_t sGateway;        // its address from the last join, network byte order
static volatile TickType_t sGwAnswerAt;   // its last answer
static volatile bool sGwAnswered;         // it answered since the join: some never answer pings
static TickType_t sOffSince;              // off every network since (Worker); 0 while joined
static int sTxDbm;                        // the saved transmit power limit, 0: the radio's default
static volatile int sLastRssi;            // the signal at the last health check while joined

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
    uint8_t tx = 0;
    if (nvs_get_u8(h, "txdbm", &tx) == ESP_OK && tx >= kTxDbmMin && tx <= kTxDbmMax) sTxDbm = tx;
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
// "aa:bb:cc:dd:ee:ff": an access point's address. A network with repeaters has one per access point.
static void FormatBssid(char out[18], const uint8_t b[6])
{
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", b[0], b[1], b[2], b[3], b[4], b[5]);
}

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

// Opens the access point, named after the hostname: alone (no network saved) or beside the
// client (AP+STA). Worker, or Wifi_Start before the Worker has work.
static void StartAccessPoint(bool besideClient, const char* why)
{
    char name[sizeof(sStatus.hostname)];
    xSemaphoreTake(sList, portMAX_DELAY);
    strlcpy(name, sStatus.hostname, sizeof(name));
    xSemaphoreGive(sList);

    wifi_config_t ap = {0};
    strlcpy((char*)ap.ap.ssid, name, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = (uint8_t)strlen(name);
    strlcpy((char*)ap.ap.password, LINK_AP_PASS, sizeof(ap.ap.password));
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap.ap.max_connection = 4;
    // One radio: on a network, the access point shares its channel
    wifi_ap_record_t joined;
    ap.ap.channel = (sStatus.staConnected && esp_wifi_sta_get_ap_info(&joined) == ESP_OK) ? joined.primary : 6;

    xSemaphoreTake(sRadio, portMAX_DELAY);
    if (besideClient) {
        sFallback = true;
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_mode(WIFI_MODE_APSTA));
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_config(WIFI_IF_AP, &ap));
    } else {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
        ESP_ERROR_CHECK(esp_wifi_start());
    }
    strlcpy(sStatus.apSsid, name, sizeof(sStatus.apSsid));
    sStatus.apOn = true;
    xSemaphoreGive(sRadio);
    sApIdleMs = 0;
    xTimerStart(sApTimer, 0);
    // Not the password: the log is on the page, for anyone on the network
    ESP_LOGW(kTag, "%s: access point \"%s\" up, http://192.168.4.1/", why, name);
}

// On a network, closes the access point once no client has been on it for kApIdleCloseMs. Worker.
static void CheckAccessPoint(void)
{
    if (!sStatus.apOn) {
        xTimerStop(sApTimer, 0);
        return;
    }
    wifi_sta_list_t clients;
    const int n = esp_wifi_ap_get_sta_list(&clients) == ESP_OK ? clients.num : 0;
    if (!sStatus.staConnected || n > 0) {
        sApIdleMs = 0;
        return;
    }
    sApIdleMs += kApCheckMs;
    if (sApIdleMs < kApIdleCloseMs) return;
    xSemaphoreTake(sRadio, portMAX_DELAY);
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_mode(WIFI_MODE_STA));
    sFallback = false;
    sStatus.apOn = false;
    sStatus.apSsid[0] = '\0';
    xSemaphoreGive(sRadio);
    xTimerStop(sApTimer, 0);
    ESP_LOGI(kTag, "access point closed: on %s, no client on it for %d s", sStatus.ssid, kApIdleCloseMs / 1000);
}

// Wifi_JoinNow, in the Worker: the saved networks now, the access point kept up.
static void JoinNow(void)
{
    if (sStatus.staConnected) return;
    if (!sStatus.apOn && !sFallback) return;  // starting up: this round or the next includes it
    if (!sFallback) {  // the access point alone (no network was saved): the client beside it
        xSemaphoreTake(sRadio, portMAX_DELAY);
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_mode(WIFI_MODE_APSTA));
        sFallback = true;
        xSemaphoreGive(sRadio);
    }
    xTimerStop(sRetryTimer, 0);
    sStatus.lastFail[0] = '\0';
    sCandPos = sCandCount;  // a new list, with the new network (from the last scan if it is fresh)
    TryNext();
}

static void OnPingAnswer(esp_ping_handle_t h, void* arg)
{
    (void)h;
    (void)arg;
    sGwAnswerAt = xTaskGetTickCount();
    sGwAnswered = true;
}

// A join: ping its gateway (a new session: the network may be another one). Worker.
static void WatchGateway(void)
{
    if (sPing) {  // the old session's task ends by itself within its interval
        esp_ping_stop(sPing);
        esp_ping_delete_session(sPing);
        sPing = NULL;
    }
    sGwAnswered = false;
    if (sGateway == 0) return;
    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.target_addr.type = IPADDR_TYPE_V4;
    cfg.target_addr.u_addr.ip4.addr = sGateway;
    cfg.count = ESP_PING_COUNT_INFINITE;
    cfg.interval_ms = kPingMs;
    cfg.timeout_ms = 3000;
    cfg.data_size = 8;
    const esp_ping_callbacks_t cbs = {.on_ping_success = OnPingAnswer};
    if (esp_ping_new_session(&cfg, &cbs, &sPing) != ESP_OK) {
        sPing = NULL;
        ESP_LOGW(kTag, "could not start pinging the gateway: no check for a silent network");
        return;
    }
    esp_ping_start(sPing);
}

// Every kHealthMs (see kGwSilentMs, kOffRestartMs). Worker.
static void CheckHealth(void)
{
    const TickType_t now = xTaskGetTickCount();
    if (sStatus.staConnected) {
        sOffSince = 0;
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) sLastRssi = ap.rssi;
        if (sGwAnswered && now - sGwAnswerAt > pdMS_TO_TICKS(kGwSilentMs)) {
            sGwAnswered = false;  // armed again by the gateway's first answer after the join
            sStatus.rejoins++;
            ESP_LOGW(kTag, "%s: the gateway has not answered for %d s: leaving and joining again", sStatus.ssid,
                     kGwSilentMs / 1000);
            esp_wifi_disconnect();  // STA_DISCONNECTED follows: the same network again at once
        }
        return;
    }
    if (sNetCount == 0) return;  // the access point alone, waiting to be set up
    if (sOffSince == 0) {
        sOffSince = now ? now : 1;
        return;
    }
    if (now - sOffSince < pdMS_TO_TICKS(kOffRestartMs)) return;
    wifi_sta_list_t clients;
    if (sStatus.apOn && esp_wifi_ap_get_sta_list(&clients) == ESP_OK && clients.num > 0) return;  // set-up
    if (Updater_Busy()) return;
    ESP_LOGW(kTag, "on no network for %d min: restarting (this log is kept)", kOffRestartMs / 60000);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

static void HealthTimerCb(TimerHandle_t timer)
{
    (void)timer;
    xTaskNotify(sWorker, kNtfHealth, eSetBits);
}

static void Worker(void* arg)
{
    (void)arg;
    for (;;) {
        uint32_t bits = 0;
        xTaskNotifyWait(0, UINT32_MAX, &bits, portMAX_DELAY);
        if (bits & kNtfGotIp) WatchGateway();
        if (bits & kNtfHealth) CheckHealth();
        if ((bits & (kNtfLost | kNtfFallback)) && !sStatus.staConnected) {
            if (bits & kNtfLost) {
                ESP_LOGW(kTag, "%s gone for %d s: looking for the saved networks", sStatus.ssid,
                         kStaConnectTimeoutMs / 1000);
            }
            sCandPos = sCandCount;  // the next try builds a new list (a new scan unless one is fresh)
            if (!sFallback) StartAccessPoint(true, "no saved network joined (trying again every 30 s)");
            xTimerStart(sRetryTimer, 0);  // (a try still under way restarts it when it fails)
        }
        if (bits & kNtfJoin) {
            JoinNow();
        } else if ((bits & kNtfTry) && !sStatus.staConnected) {
            TryNext();
        }
        if ((bits & kNtfOpenAp) && !sStatus.apOn) StartAccessPoint(true, "opened on request");
        if (bits & kNtfApCheck) CheckAccessPoint();
    }
}

static void ApTimerCb(TimerHandle_t timer)
{
    (void)timer;
    xTaskNotify(sWorker, kNtfApCheck, eSetBits);
}

// Why a try failed, for the page: the reason codes the log gives.
static void NoteFailure(uint8_t reason)
{
    const char* why;
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND: why = "not found (out of range, 5 GHz only, or another name)"; break;
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_HANDSHAKE_TIMEOUT: why = "refused: check the password"; break;
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD: why = "its security does not match the password given"; break;
    default: why = "not joined"; break;
    }
    snprintf(sStatus.lastFail, sizeof(sStatus.lastFail), "%s: %s (reason %u)", sStatus.ssid, why, reason);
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
            sStatus.drops++;
            ESP_LOGW(kTag, "lost %s (reason %u; %d dBm %d s before; up %lld s)", sStatus.ssid, reason, sLastRssi,
                     kHealthMs / 1000, esp_timer_get_time() / 1000000);
        } else {
            if (reason != lastReason) ESP_LOGW(kTag, "%s: not joined (reason %u)", sStatus.ssid, reason);
            NoteFailure(reason);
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
        sGateway = e->ip_info.gw.addr;
        xTaskNotify(sWorker, kNtfGotIp, eSetBits);
        sStatus.staConnected = true;
        sStatus.lastFail[0] = '\0';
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
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        ESP_LOGI(kTag, "a client left the access point");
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
    sApTimer = xTimerCreate("wifi_ap", pdMS_TO_TICKS(kApCheckMs), pdTRUE, NULL, ApTimerCb);
    xTaskCreate(Worker, "wifi", 4096, NULL, 4, &sWorker);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    spSta = esp_netif_create_default_wifi_sta();
    esp_netif_t* ap = esp_netif_create_default_wifi_ap();
    esp_netif_ip_info_t apIp = {0};
    esp_netif_get_ip_info(ap, &apIp);
    sApIp = apIp.ip.addr;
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
        StartAccessPoint(false, "no network saved");
    }
    esp_wifi_set_ps(WIFI_PS_NONE);  // the bridge's latency over the radio's power
    if (sTxDbm) {
        esp_wifi_set_max_tx_power((int8_t)(sTxDbm * 4));
        ESP_LOGI(kTag, "transmit power: at most %d dBm (saved)", sTxDbm);
    }
    StartMdns();
    sHealthTimer = xTimerCreate("wifi_health", pdMS_TO_TICKS(kHealthMs), pdTRUE, NULL, HealthTimerCb);
    xTimerStart(sHealthTimer, 0);
    return ESP_OK;
}

esp_err_t Wifi_SetTxPower(int dbm)
{
    if (dbm != 0 && (dbm < kTxDbmMin || dbm > kTxDbmMax)) return ESP_ERR_INVALID_ARG;
    if (!sList) return ESP_ERR_INVALID_STATE;
    esp_err_t err = esp_wifi_set_max_tx_power((int8_t)((dbm ? dbm : CONFIG_ESP_PHY_MAX_WIFI_TX_POWER) * 4));
    if (err != ESP_OK) return err;
    xSemaphoreTake(sList, portMAX_DELAY);
    sTxDbm = dbm;
    nvs_handle_t h;
    err = nvs_open(kNvsSpace, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = dbm ? nvs_set_u8(h, "txdbm", (uint8_t)dbm) : nvs_erase_key(h, "txdbm");
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;  // erasing a limit that was never saved
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    xSemaphoreGive(sList);
    if (dbm) {
        ESP_LOGI(kTag, "transmit power: at most %d dBm (saved)", dbm);
    } else {
        ESP_LOGI(kTag, "transmit power: the radio's default (%d dBm)", CONFIG_ESP_PHY_MAX_WIFI_TX_POWER);
    }
    return err;
}

bool Wifi_ApOn(void)
{
    return sStatus.apOn;
}

uint32_t Wifi_ApIp(void)
{
    return sApIp;
}

void Wifi_JoinNow(void)
{
    if (sWorker) xTaskNotify(sWorker, kNtfJoin, eSetBits);
}

void Wifi_OpenAp(void)
{
    if (sWorker) xTaskNotify(sWorker, kNtfOpenAp, eSetBits);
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
    const bool on = s.staConnected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    s.rssi = on ? ap.rssi : 0;
    s.channel = on ? ap.primary : 0;
    if (on) FormatBssid(s.bssid, ap.bssid); else s.bssid[0] = 0;
    int8_t q = 0;
    s.txDbm = esp_wifi_get_max_tx_power(&q) == ESP_OK ? q / 4 : 0;
    s.txSaved = sTxDbm;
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
    const bool newHost = err == ESP_OK && hostname && strcmp(hostname, sStatus.hostname) != 0;
    if (newHost) strlcpy(sStatus.hostname, hostname, sizeof(sStatus.hostname));
    const int count = sNetCount;
    xSemaphoreGive(sList);
    if (ssid) ESP_LOGI(kTag, "saved network \"%s\" (%d saved)", ssid, count);
    if (newHost) {
        mdns_hostname_set(hostname);
        if (spSta) esp_netif_set_hostname(spSta, hostname);  // the router learns it at the next lease
        ESP_LOGI(kTag, "hostname \"%s\": %s.local now, the access point's name when it next opens", hostname,
                 hostname);
    }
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
        FormatBssid(out[i].bssid, sRecs[i].bssid);
        out[i].channel = sRecs[i].primary;
        out[i].rssi = sRecs[i].rssi;
        out[i].auth = AuthText(sRecs[i].authmode);
    }
    xSemaphoreGive(sRadio);
    return count;
}
