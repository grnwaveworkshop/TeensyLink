// WebApi - HTTP page and API. See WebApi.h.
//
// esp_http_server runs one handler at a time on its own task, so the handlers share static
// buffers. An upload holds the server for its few seconds; a flash does not (Updater's task).

#include "WebApi.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Bridge.h"
#include "HexImage.h"
#include "ImageStore.h"
#include "LinkConfig.h"
#include "LinkLog.h"
#include "MtpHost.h"
#include "TeensyProbe.h"
#include "Updater.h"
#include "UsbLink.h"
#include "WifiLink.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char* kTag = "web";

extern const char kIndexHtmlStart[] asm("_binary_index_html_start");
extern const char kIndexHtmlEnd[] asm("_binary_index_html_end");

enum { kRecvChunk = 2048, kJsonMax = 3072, kFormMax = 512, kPathMax = 128, kNameMax = 63, kQueryCmdMax = 96 };

static char sBuf[kRecvChunk];
static char sJson[kJsonMax];
static HexParser sParser;
static esp_timer_handle_t sRestartTimer;

// ---- helpers ----

static void UrlDecode(char* s)
{
    char* out = s;
    for (const char* in = s; *in; in++) {
        if (*in == '+') {
            *out++ = ' ';
        } else if (*in == '%' && isxdigit((unsigned char)in[1]) && isxdigit((unsigned char)in[2])) {
            const char hex[3] = {in[1], in[2], '\0'};
            *out++ = (char)strtol(hex, NULL, 16);
            in += 2;
        } else {
            *out++ = *in;
        }
    }
    *out = '\0';
}

static bool QueryStr(httpd_req_t* req, const char* key, char* out, size_t outSize)
{
    char query[256];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) return false;
    if (httpd_query_key_value(query, key, out, outSize) != ESP_OK) return false;
    UrlDecode(out);
    return true;
}

static int QueryInt(httpd_req_t* req, const char* key, int def)
{
    char v[16];
    return QueryStr(req, key, v, sizeof(v)) ? atoi(v) : def;
}

static bool FormField(const char* form, const char* key, char* out, size_t outSize)
{
    if (httpd_query_key_value(form, key, out, outSize) != ESP_OK) return false;
    UrlDecode(out);
    return true;
}

// Appends text to dst as a JSON string body (quotes, backslashes, control characters escaped).
static void JsonEscape(char* dst, size_t dstSize, const char* text)
{
    size_t n = strlen(dst);
    for (const char* p = text; *p && n + 7 < dstSize; p++) {
        const unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            dst[n++] = '\\';
            dst[n++] = (char)c;
        } else if (c < 0x20) {
            n += (size_t)snprintf(dst + n, dstSize - n, "\\u%04x", c);
        } else {
            dst[n++] = (char)c;
        }
    }
    dst[n] = '\0';
}

// printf onto the end of sJson
static void Add(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void Add(const char* fmt, ...)
{
    const size_t n = strlen(sJson);
    if (n >= sizeof(sJson) - 1) return;
    va_list args;
    va_start(args, fmt);
    vsnprintf(sJson + n, sizeof(sJson) - n, fmt, args);
    va_end(args);
}

static void AddStr(const char* key, const char* value)
{
    Add("\"%s\":\"", key);
    JsonEscape(sJson, sizeof(sJson), value);
    Add("\"");
}

static esp_err_t SendJson(httpd_req_t* req, const char* status)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, sJson);
}

static esp_err_t SendResult(httpd_req_t* req, bool ok, const char* message)
{
    sJson[0] = '\0';
    Add("{\"ok\":%s,", ok ? "true" : "false");
    AddStr("message", message);
    Add("}");
    return SendJson(req, ok ? "200 OK" : "400 Bad Request");
}

static void RestartSoon(void)
{
    esp_timer_start_once(sRestartTimer, 800 * 1000);
}

static void RestartCb(void* arg)
{
    (void)arg;
    esp_restart();
}

// ---- handlers ----

static esp_err_t IndexHandler(httpd_req_t* req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, kIndexHtmlStart, kIndexHtmlEnd - kIndexHtmlStart - 1);
}

static const char* JobText(UpdJobType job)
{
    switch (job) {
    case UPD_JOB_FLASH: return "flash";
    case UPD_JOB_ROLLBACK: return "rollback";
    case UPD_JOB_BOOTLOADER: return "bootloader";
    case UPD_JOB_RESTART: return "restart";
    default: return "?";
    }
}

static esp_err_t StatusHandler(httpd_req_t* req)
{
    const WifiStatus w = Wifi_Status();
    const BridgeStats b = Bridge_Stats();
    const UpdStatus u = Updater_Status();
    const TeensyState t = Usb_State();

    sJson[0] = '\0';
    Add("{\"link\":{\"version\":\"%s\",\"uptimeS\":%lu,\"freeHeap\":%lu,\"reset\":\"%s\"},", LINK_VERSION,
        (unsigned long)(esp_timer_get_time() / 1000000), (unsigned long)esp_get_free_heap_size(), Log_ResetText());

    Add("\"wifi\":{");
    AddStr("ssid", w.ssid);
    Add(",\"connected\":%s,\"ip\":\"%s\",\"rssi\":%d,\"bssid\":\"%s\",\"ch\":%d,\"ap\":%s,",
        w.staConnected ? "true" : "false", w.staIp, w.rssi, w.bssid, w.channel, w.apOn ? "true" : "false");
    Add("\"txDbm\":%d,\"txSaved\":%d,\"drops\":%lu,\"rejoins\":%lu,", w.txDbm, w.txSaved, (unsigned long)w.drops,
        (unsigned long)w.rejoins);
    AddStr("hostname", w.hostname);
    Add(",");
    AddStr("apSsid", w.apSsid);
    Add(",");
    AddStr("lastFail", w.lastFail);
    Add(",\"saved\":[");
    for (int i = 0; i < w.savedCount; i++) {
        Add("%s\"", i ? "," : "");
        JsonEscape(sJson, sizeof(sJson), w.saved[i]);
        Add("\"");
    }
    Add("],\"maxSaved\":%d", kWifiMaxNetworks);
    Add("},");

    Add("\"teensy\":{\"state\":\"%s\",\"pid\":\"%04x\"},", Usb_StateText(t),
        t == TEENSY_SERIAL ? Usb_SerialPid() : (t == TEENSY_HALFKAY ? kHalfKayPid : 0));
    Add("\"sd\":{\"mtp\":%s,\"open\":%s,\"fresh\":%s},", Usb_MtpPresent() ? "true" : "false",
        MtpHost_IsOpen() ? "true" : "false", MtpHost_Fresh() ? "true" : "false");

    Add("\"bridge\":{\"port\":%d,\"client\":\"%s\",\"toTeensy\":%lu,\"fromTeensy\":%lu,\"dropped\":%lu,"
        "\"clients\":%lu},",
        kBridgePort, b.clientConnected ? b.clientAddr : "", (unsigned long)b.toTeensy,
        (unsigned long)b.fromTeensy, (unsigned long)b.dropped, (unsigned long)b.clients);

    Add("\"slots\":[");
    for (int s = 0; s < kImgSlots; s++) {
        const ImgMeta m = Img_Meta(s);
        Add("%s{\"slot\":%d,", s ? "," : "", s);
        AddStr("name", m.name);
        Add(",\"state\":\"%s\",\"size\":%lu,\"crc\":\"%08lx\",\"blocks\":%lu,\"fwVersion\":%ld,\"current\":%s}",
            Img_StateText(m.state), (unsigned long)m.size, (unsigned long)m.crc, (unsigned long)m.blocks,
            (long)m.fwVersion, s == Img_Current() ? "true" : "false");
    }
    Add("],\"lastUpload\":%d,", Img_LastUploaded());

    Add("\"updater\":{\"busy\":%s,\"job\":\"%s\",\"phase\":\"%s\",\"slot\":%d,\"blocksDone\":%lu,"
        "\"blocksTotal\":%lu,\"elapsedMs\":%lu,\"ok\":%s,",
        u.busy ? "true" : "false", JobText(u.job), u.phase, u.slot, (unsigned long)u.blocksDone,
        (unsigned long)u.blocksTotal, (unsigned long)u.elapsedMs, u.lastOk ? "true" : "false");
    AddStr("message", u.message);
    Add("}}");
    return SendJson(req, "200 OK");
}

static esp_err_t LogHandler(httpd_req_t* req)
{
    static char text[8193];
    const size_t n = Log_Read(text, sizeof(text));
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, text, (ssize_t)n);
}

static esp_err_t UploadHandler(httpd_req_t* req)
{
    if (Updater_Busy()) return SendResult(req, false, "a flash is running");
    if (req->content_len == 0) return SendResult(req, false, "empty body: send firmware.hex");

    char name[kImgNameMax];
    if (!QueryStr(req, "name", name, sizeof(name))) strlcpy(name, "firmware.hex", sizeof(name));
    Img_BeginUpload(name);
    Hex_Init(&sParser, TEENSY_FLASH_BASE, TEENSY_CODE_SIZE, Img_Write, NULL);

    // After a parse error the rest is read and dropped, so the client gets the answer rather
    // than a connection reset in the middle of its send
    size_t remaining = req->content_len;
    int timeouts = 0;
    while (remaining > 0) {
        const int r = httpd_req_recv(req, sBuf, remaining < sizeof(sBuf) ? remaining : sizeof(sBuf));
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) continue;
        if (r <= 0) {
            Img_AbortUpload();
            ESP_LOGW(kTag, "upload cut off with %u bytes to go", (unsigned)remaining);
            return ESP_FAIL;
        }
        remaining -= (size_t)r;
        if (sParser.status == HEX_OK) Hex_Feed(&sParser, sBuf, (size_t)r);
    }
    const int st = (sParser.status == HEX_OK) ? Hex_Finish(&sParser) : sParser.status;
    if (st != HEX_OK) {
        Img_AbortUpload();
        char msg[96];
        snprintf(msg, sizeof(msg), "line %lu: %s", (unsigned long)sParser.lineNo, Hex_StatusText(st));
        return SendResult(req, false, msg);
    }

    int slot = -1;
    if (Img_EndUpload(sParser.imageEnd, &slot) != ESP_OK) return SendResult(req, false, "storing the image failed");
    const ImgMeta m = Img_Meta(slot);
    sJson[0] = '\0';
    Add("{\"ok\":true,\"slot\":%d,", slot);
    AddStr("name", m.name);
    Add(",\"size\":%lu,\"crc\":\"%08lx\",\"blocks\":%lu}", (unsigned long)m.size, (unsigned long)m.crc,
        (unsigned long)m.blocks);
    return SendJson(req, "200 OK");
}

static UpdCheck CheckParam(httpd_req_t* req)
{
    char v[8];
    if (!QueryStr(req, "check", v, sizeof(v))) return UPD_CHECK_AUTO;
    if (strcmp(v, "serial") == 0) return UPD_CHECK_SERIAL;
    if (strcmp(v, "kp") == 0) return UPD_CHECK_KP;
    return UPD_CHECK_AUTO;
}

static esp_err_t SubmitJob(httpd_req_t* req, UpdJobType type)
{
    UpdJob job = {
        .type = type,
        .slot = QueryInt(req, "slot", -1),
        .force = QueryInt(req, "force", 0) != 0,
        .check = CheckParam(req),
    };
    if (MtpHost_IsOpen()) return SendResult(req, false, "the SD card is open: close it first");
    if (type == UPD_JOB_FLASH) {
        if (job.slot < 0) job.slot = Img_LastUploaded();
        if (job.slot < 0 || job.slot >= kImgSlots) return SendResult(req, false, "no image: upload one first");
    }
    if (Updater_Submit(&job) != ESP_OK) return SendResult(req, false, "a job is already running");
    return SendResult(req, true, "started: poll /api/status");
}

static esp_err_t FlashHandler(httpd_req_t* req) { return SubmitJob(req, UPD_JOB_FLASH); }
static esp_err_t RollbackHandler(httpd_req_t* req) { return SubmitJob(req, UPD_JOB_ROLLBACK); }
static esp_err_t BootloaderHandler(httpd_req_t* req) { return SubmitJob(req, UPD_JOB_BOOTLOADER); }
static esp_err_t TeensyRestartHandler(httpd_req_t* req) { return SubmitJob(req, UPD_JOB_RESTART); }

// ---- the Teensy's SD card (MtpHost) ----

static esp_err_t SdOpenHandler(httpd_req_t* req)
{
    if (Updater_Busy()) return SendResult(req, false, "a flash is running");
    if (MtpHost_IsOpen()) return SendResult(req, true, "already open");
    const char* why = "";
    const esp_err_t err = MtpHost_Open(&why);
    return SendResult(req, err == ESP_OK, err == ESP_OK ? "open: the Teensy is in MTP file mode" : why);
}

static esp_err_t SdCloseHandler(httpd_req_t* req)
{
    const char* why = "";
    const esp_err_t err = MtpHost_Close(&why);
    return SendResult(req, err == ESP_OK, err == ESP_OK ? "closed: the firmware has its card back" : why);
}

typedef struct {
    httpd_req_t* req;
    bool first;
    bool failed;
} ListCtx;

static bool ListEntryFn(void* ctx, const MtpEntry* e)
{
    ListCtx* c = (ListCtx*)ctx;
    sJson[0] = '\0';
    Add("%s{\"h\":%lu,", c->first ? "" : ",", (unsigned long)e->handle);
    AddStr("name", e->name);
    Add(",\"size\":%lu,\"dir\":%s,", (unsigned long)e->size, e->isDir ? "true" : "false");
    AddStr("modified", e->modified);
    Add("}");
    c->first = false;
    if (httpd_resp_send_chunk(c->req, sJson, HTTPD_RESP_USE_STRLEN) != ESP_OK) {
        c->failed = true;
        return false;
    }
    return true;
}

static esp_err_t SdListHandler(httpd_req_t* req)
{
    if (!MtpHost_IsOpen()) return SendResult(req, false, "the SD card is not open: open it first");
    char v[kPathMax];
    uint32_t parent = kMtpRoot;
    if (QueryStr(req, "parent", v, sizeof(v))) {
        parent = strtoul(v, NULL, 10);
    } else if (QueryStr(req, "path", v, sizeof(v))) {
        static MtpEntry e;
        if (MtpHost_Lookup(v, &e) != ESP_OK || !e.isDir) return SendResult(req, false, "no such folder");
        parent = e.handle;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send_chunk(req, "{\"entries\":[", HTTPD_RESP_USE_STRLEN);
    ListCtx c = {.req = req, .first = true};
    const int n = MtpHost_List(parent, ListEntryFn, &c);
    if (c.failed) return ESP_FAIL;
    sJson[0] = '\0';
    Add("],\"ok\":%s,\"count\":%d}", n >= 0 ? "true" : "false", n);
    httpd_resp_send_chunk(req, sJson, HTTPD_RESP_USE_STRLEN);
    return httpd_resp_send_chunk(req, NULL, 0);
}

// A file or folder name the card takes as it is: letters, digits, '.', '-', '_'; not "." or "..".
static bool ValidName(const char* s)
{
    const size_t n = strlen(s);
    if (n == 0 || n > kNameMax || strcmp(s, ".") == 0 || strcmp(s, "..") == 0) return false;
    for (const char* p = s; *p; p++) {
        if (!isalnum((unsigned char)*p) && *p != '.' && *p != '-' && *p != '_') return false;
    }
    return true;
}

// A folder path: ValidName parts between '/'s ("", "/", "/data", "a/b").
static bool ValidDir(const char* s)
{
    char part[kNameMax + 2];
    while (*s) {
        while (*s == '/') s++;
        if (!*s) break;
        const size_t n = strcspn(s, "/");
        if (n > kNameMax) return false;
        memcpy(part, s, n);
        part[n] = '\0';
        if (!ValidName(part)) return false;
        s += n;
    }
    return true;
}

// Reads the rest of a request's body and drops it, so a refusal reaches a client still sending.
static void DrainBody(httpd_req_t* req, size_t remaining)
{
    int timeouts = 0;
    while (remaining > 0) {
        const int r = httpd_req_recv(req, sBuf, remaining < sizeof(sBuf) ? remaining : sizeof(sBuf));
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) continue;
        if (r <= 0) return;
        remaining -= (size_t)r;
    }
}

// The entry a request names: h=<handle from a list> or path=/folder/name.
static bool RequestEntry(httpd_req_t* req, MtpEntry* e)
{
    char v[kPathMax];
    if (QueryStr(req, "h", v, sizeof(v))) return MtpHost_Info(strtoul(v, NULL, 10), e) == ESP_OK;
    if (QueryStr(req, "path", v, sizeof(v))) return MtpHost_Lookup(v, e) == ESP_OK;
    return false;
}

// A digest as JSON fields: "size":..,"crc":"..","sha256":".."
static void AddDigest(const MtpDigest* d)
{
    Add("\"size\":%lu,\"crc\":\"%08lx\",\"sha256\":\"", (unsigned long)d->bytes, (unsigned long)d->crc);
    for (int i = 0; i < 32; i++) Add("%02x", d->sha256[i]);
    Add("\"");
}

// An upload to the card: dir=/data&name=settings.ini[&modified=YYYYMMDDThhmmss], the file as
// the body. The whole body is held in memory (PSRAM) before USB starts: MTP_Teensy gives up on a
// file when a packet is over 100 ms late, and Wi-Fi pauses for longer.
static esp_err_t SdPutHandler(httpd_req_t* req)
{
    const size_t len = req->content_len;
    char dir[kPathMax], name[kNameMax + 1], modified[20];
    const char* refuse = NULL;
    if (Updater_Busy()) {
        refuse = "a flash is running";
    } else if (!MtpHost_IsOpen()) {
        refuse = "the SD card is not open: open it first";
    } else if (!QueryStr(req, "name", name, sizeof(name)) || !ValidName(name)) {
        refuse = "name= missing, or not a plain file name (letters, digits, '.', '-', '_'; at most 63)";
    } else if (len == 0) {
        refuse = "empty body: send the file";
    }
    if (!QueryStr(req, "dir", dir, sizeof(dir))) strlcpy(dir, "/", sizeof(dir));
    if (refuse == NULL && !ValidDir(dir)) refuse = "dir= is not a folder path (/data, say)";
    if (!QueryStr(req, "modified", modified, sizeof(modified)) || strlen(modified) != 15 || modified[8] != 'T') {
        modified[0] = '\0';  // the Teensy's clock
    }

    uint8_t* data = NULL;
    if (refuse == NULL) {
        data = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (data == NULL) data = malloc(len);
        if (data == NULL) {
            static char msg[96];
            snprintf(msg, sizeof(msg), "too big for the module's memory: the largest free block is %u KB",
                     (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024));
            refuse = msg;
        }
    }
    if (refuse != NULL) {
        DrainBody(req, len);
        return SendResult(req, false, refuse);
    }

    size_t got = 0;
    int timeouts = 0;
    while (got < len) {
        const int r = httpd_req_recv(req, (char*)data + got, len - got < kRecvChunk * 8 ? len - got : kRecvChunk * 8);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) continue;
        if (r <= 0) {
            free(data);
            ESP_LOGW(kTag, "upload of %s cut off with %u bytes to go", name, (unsigned)(len - got));
            return ESP_FAIL;
        }
        got += (size_t)r;
    }

    const int64_t t0 = esp_timer_get_time();
    static MtpEntry e;
    MtpDigest d;
    const char* why = "";
    const esp_err_t err = MtpHost_Put(dir, name, data, (uint32_t)len, modified, &e, &d, &why);
    free(data);
    if (err != ESP_OK) return SendResult(req, false, why);
    sJson[0] = '\0';
    Add("{\"ok\":true,\"h\":%lu,", (unsigned long)e.handle);
    AddStr("dir", dir);
    Add(",");
    AddStr("name", e.name);
    Add(",");
    AddDigest(&d);
    Add(",\"ms\":%lu}", (unsigned long)((esp_timer_get_time() - t0) / 1000));
    return SendJson(req, "200 OK");
}

// Deletes a file: h= or path=.
static esp_err_t SdDeleteHandler(httpd_req_t* req)
{
    if (!MtpHost_IsOpen()) return SendResult(req, false, "the SD card is not open: open it first");
    static MtpEntry e;
    if (!RequestEntry(req, &e)) return SendResult(req, false, "no such file");
    if (e.isDir) return SendResult(req, false, "that is a folder: only files are deleted");
    if (!MtpHost_Fresh()) return SendResult(req, false, kMtpNotFresh);
    if (MtpHost_Delete(e.handle) != ESP_OK) return SendResult(req, false, "the card did not delete it");
    static char msg[96];
    snprintf(msg, sizeof(msg), "deleted %s", e.name);
    return SendResult(req, true, msg);
}

// A file's size, CRC-32 (zlib's) and SHA-256, read over USB here: h= or path=. To compare a card
// with a folder on the PC without downloading it.
static esp_err_t SdHashHandler(httpd_req_t* req)
{
    if (!MtpHost_IsOpen()) return SendResult(req, false, "the SD card is not open: open it first");
    static MtpEntry e;
    if (!RequestEntry(req, &e) || e.isDir) return SendResult(req, false, "no such file");
    MtpDigest d;
    if (MtpHost_Digest(e.handle, &d) != ESP_OK) return SendResult(req, false, "reading it failed");
    sJson[0] = '\0';
    Add("{\"ok\":true,\"h\":%lu,", (unsigned long)e.handle);
    AddStr("name", e.name);
    Add(",");
    AddDigest(&d);
    Add("}");
    return SendJson(req, "200 OK");
}

// ---- one <K...> question to the Teensy's firmware ----

// cmd=<KX>&reply=<KX,[&timeout=ms][&resend=ms]: sends cmd and returns the first frame that starts
// with reply. It takes the frame off the serial as it passes, so a client on the bridge (a terminal)
// stays connected. cmd goes once unless resend is shorter than timeout.
static esp_err_t QueryHandler(httpd_req_t* req)
{
    char cmd[kQueryCmdMax], reply[12];
    if (Updater_Busy()) return SendResult(req, false, "a flash is running");
    if (!QueryStr(req, "cmd", cmd, sizeof(cmd)) || cmd[0] != '<' || cmd[strlen(cmd) - 1] != '>') {
        return SendResult(req, false, "cmd= missing, or not one <...> frame");
    }
    if (!QueryStr(req, "reply", reply, sizeof(reply)) || reply[0] != '<') {
        return SendResult(req, false, "reply= missing: the start of the answer, e.g. <KP,");
    }
    int timeout = QueryInt(req, "timeout", 3000);
    if (timeout < 100) timeout = 100;
    if (timeout > 30000) timeout = 30000;
    int resend = QueryInt(req, "resend", timeout);
    if (resend < 100) resend = 100;
    static char frame[256];
    if (!Probe_Query(cmd, reply, frame, sizeof(frame), (uint32_t)timeout, (uint32_t)resend)) {
        return SendResult(req, false, Usb_State() == TEENSY_SERIAL ? "no reply" : "the Teensy's serial is not open");
    }
    sJson[0] = '\0';
    Add("{\"ok\":true,");
    AddStr("frame", frame);
    Add("}");
    return SendJson(req, "200 OK");
}

// A download: a reader task takes the file off USB without pause into sStream; this handler sends
// from sStream. The Teensy queues only four 64-byte packets and drops the next one when the host
// stops reading for 50 ms (usb_mtp_send's timeout in the Teensy core), so USB must never wait on
// Wi-Fi for longer. USB reads at ~1.06 MB/s and Wi-Fi sends a little slower, so sStream holds the
// difference: 4 MB in PSRAM, or the largest internal block on a board without PSRAM. If sStream
// stays full for kStreamWaitMs, data is lost: the download ends short and says so.
//
// USB is paced to Wi-Fi: past half full the reader pauses before its next USB read (kPauseMs),
// which brings USB down to Wi-Fi's speed while the buffer keeps room for a Wi-Fi stall. A pause
// plus a wait for room stays under the Teensy's 50 ms, so a pause alone cannot take a 16 KB read
// below ~300 KB/s, and Wi-Fi has run at 50-200 KB/s for minutes. Past three quarters the reads
// shrink too (kSlowPiece, past seven eighths kSlowestPiece, with kPauseMaxMs): ~100 and ~13 KB/s.
// On a loss the reader stops passing data, so what was sent is the file's start, unbroken.
//
// A download can go on from where one broke off (from=B, or "Range: bytes=B-"): the reader takes
// the file off USB from the start at full speed and drops the first B bytes (~1 s per MB), since
// MTP_Teensy's GetPartialObject sends the wrong bytes for an offset above 0 (as of 2024-09).
enum {
    kStreamPsram = 4 * 1024 * 1024,
    kStreamInternal = 56 * 1024,
    kSendPiece = 16 * 1024,
    kStreamWaitMs = 40,
    kPauseMs = 20,
    kPauseMaxMs = 38,
    kSlowPiece = 4096,
    kSlowestPiece = 512,
};

static StreamBufferHandle_t sStream;
static StaticStreamBuffer_t sStreamStruct;
static uint8_t* sStreamMem;  // its storage in PSRAM (NULL on a board without): the speed test's source
static size_t sStreamCap;
static size_t sStreamPeak;  // the fullest the buffer got in a download

static StreamBufferHandle_t CreateStream(void)
{
    uint8_t* mem = heap_caps_malloc(kStreamPsram + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mem) {
        ESP_LOGI(kTag, "download buffer: %u KB in PSRAM", (unsigned)(kStreamPsram / 1024));
        sStreamCap = kStreamPsram;
        sStreamMem = mem;
        return xStreamBufferCreateStatic(kStreamPsram, 1, mem, &sStreamStruct);
    }
    for (size_t sz = kStreamInternal; sz >= 16 * 1024; sz -= 8 * 1024) {
        StreamBufferHandle_t s = xStreamBufferCreate(sz, 1);
        if (s) {
            ESP_LOGI(kTag, "download buffer: %u KB internal (no PSRAM)", (unsigned)(sz / 1024));
            sStreamCap = sz;
            return s;
        }
    }
    return NULL;
}
static uint32_t sReadHandle;
static volatile bool sReadDone, sReadLost, sReadDiscard;
static volatile esp_err_t sReadErr;
static volatile uint32_t sReadBytes;
static uint32_t sSkipLeft;  // bytes still to drop before the part asked for (from=)

static bool StreamSinkFn(void* ctx, const uint8_t* data, size_t len)
{
    (void)ctx;
    if (sReadDiscard) return true;  // a speed test, or the client left: read on to the end
    if (sSkipLeft > 0) {           // before the part asked for: USB at full speed, nothing sent
        if (len <= sSkipLeft) {
            sSkipLeft -= (uint32_t)len;
            return true;
        }
        data += sSkipLeft;
        len -= sSkipLeft;
        sSkipLeft = 0;
    }
    const int64_t t0 = esp_timer_get_time();
    if (xStreamBufferSend(sStream, data, len, pdMS_TO_TICKS(kStreamWaitMs)) < len) {
        sReadLost = true;
        sReadDiscard = true;  // the part that went in continues the file; nothing after it may
        MtpHost_SetReadPiece(0);
        return true;
    }
    const size_t used = xStreamBufferBytesAvailable(sStream);
    if (used > sStreamPeak) sStreamPeak = used;
    if (used > sStreamCap / 2) {
        size_t piece = 0;
        int pause = kPauseMs;
        if (used > sStreamCap / 8 * 7) {
            piece = kSlowestPiece;
            pause = kPauseMaxMs;
        } else if (used > sStreamCap / 4 * 3) {
            piece = kSlowPiece;
            pause = kPauseMaxMs;
        }
        MtpHost_SetReadPiece(piece);
        pause -= (int)((esp_timer_get_time() - t0) / 1000);
        if (pause > 0) vTaskDelay(pdMS_TO_TICKS(pause));
    } else {
        MtpHost_SetReadPiece(0);
    }
    return true;
}

static void ReaderTask(void* arg)
{
    (void)arg;
    uint32_t bytes = 0;
    sReadErr = MtpHost_Read(sReadHandle, StreamSinkFn, NULL, &bytes);
    sReadBytes = bytes;
    sReadDone = true;
    vTaskDelete(NULL);
}

static esp_err_t SdFileHandler(httpd_req_t* req)
{
    if (!MtpHost_IsOpen()) return SendResult(req, false, "the SD card is not open: open it first");
    char v[16];
    if (!QueryStr(req, "h", v, sizeof(v))) return SendResult(req, false, "h= missing: a handle from the list");
    const uint32_t h = strtoul(v, NULL, 10);
    const bool speedTest = QueryInt(req, "discard", 0) != 0;  // read over USB only, send nothing
    static MtpEntry e;
    if (MtpHost_Info(h, &e) != ESP_OK || e.isDir) return SendResult(req, false, "no such file");
    uint32_t from = speedTest ? 0 : (uint32_t)QueryInt(req, "from", 0);
    bool ranged = false;
    char range[40];
    if (!speedTest && httpd_req_get_hdr_value_str(req, "Range", range, sizeof(range)) == ESP_OK &&
        strncmp(range, "bytes=", 6) == 0 && strchr(range, ',') == NULL) {
        char* end = NULL;
        const unsigned long b = strtoul(range + 6, &end, 10);
        if (end != range + 6 && *end == '-' && end[1] == '\0') {  // "bytes=B-" only: the rest of the file
            from = (uint32_t)b;
            ranged = true;
        }
    }
    if (from > 0 && from >= e.size) {
        sJson[0] = '\0';
        Add("{\"ok\":false,");
        AddStr("message", "from= is at or past the end of the file");
        Add("}");
        return SendJson(req, ranged ? "416 Range Not Satisfiable" : "400 Bad Request");
    }
    if (sStream == NULL && !speedTest) sStream = CreateStream();
    if (sStream == NULL && !speedTest) return SendResult(req, false, "no memory for the download buffer");

    // The server keeps these pointers until it sends the headers
    static char disposition[96], size[16], fromText[16], contentRange[48];
    if (!speedTest) {
        snprintf(disposition, sizeof(disposition), "attachment; filename=\"%s\"", e.name);
        snprintf(size, sizeof(size), "%lu", (unsigned long)e.size);
        snprintf(fromText, sizeof(fromText), "%lu", (unsigned long)from);
        httpd_resp_set_type(req, "application/octet-stream");
        httpd_resp_set_hdr(req, "Content-Disposition", disposition);
        httpd_resp_set_hdr(req, "X-File-Size", size);
        httpd_resp_set_hdr(req, "X-From", fromText);  // where this part starts: 0, or from= / Range
        httpd_resp_set_hdr(req, "Accept-Ranges", "bytes");
        if (ranged) {
            snprintf(contentRange, sizeof(contentRange), "bytes %lu-%lu/%lu", (unsigned long)from,
                     (unsigned long)e.size - 1, (unsigned long)e.size);
            httpd_resp_set_status(req, "206 Partial Content");
            httpd_resp_set_hdr(req, "Content-Range", contentRange);
        }
    }

    if (sStream) xStreamBufferReset(sStream);
    sReadHandle = h;
    sReadDone = false;
    sReadLost = false;
    sStreamPeak = 0;
    sReadDiscard = speedTest;
    sSkipLeft = from;
    const int64_t t0 = esp_timer_get_time();
    if (xTaskCreate(ReaderTask, "mtp_read", 4096, NULL, 7, NULL) != pdPASS) {
        return SendResult(req, false, "could not start the reader");
    }
    static uint8_t piece[kSendPiece];
    unsigned long sent = 0;
    bool clientOk = !speedTest;
    while (speedTest && !sReadDone) vTaskDelay(pdMS_TO_TICKS(20));
    while (!speedTest) {
        const size_t n = xStreamBufferReceive(sStream, piece, sizeof(piece), pdMS_TO_TICKS(50));
        if (n > 0 && clientOk) {
            if (httpd_resp_send_chunk(req, (const char*)piece, (ssize_t)n) == ESP_OK) {
                sent += n;
            } else {
                clientOk = false;
                sReadDiscard = true;
            }
        }
        if (n == 0 && sReadDone && xStreamBufferIsEmpty(sStream)) break;
    }
    const unsigned long ms = (unsigned long)((esp_timer_get_time() - t0) / 1000);
    const unsigned long bytes = speedTest ? (unsigned long)e.size : sent;  // sent to the client
    const bool ok = (sReadErr == ESP_OK) && !sReadLost && (speedTest || clientOk);
    static char fromNote[32];
    fromNote[0] = '\0';
    if (from > 0) snprintf(fromNote, sizeof(fromNote), " from byte %lu", (unsigned long)from);
    ESP_LOGI(kTag, "%s%s%s: %lu bytes in %lu ms (%lu KB/s), buffer peak %lu KB%s", speedTest ? "USB read test, " : "",
             e.name, fromNote, bytes, ms, ms ? bytes / ms : 0UL, (unsigned long)(sStreamPeak / 1024),
             ok ? "" : (sReadLost ? ", data lost: Wi-Fi fell behind" : (clientOk ? ", USB read failed" : ", client left")));
    if (speedTest) {
        sJson[0] = '\0';
        Add("{\"ok\":%s,", ok ? "true" : "false");
        AddStr("name", e.name);
        Add(",\"bytes\":%lu,\"ms\":%lu}", bytes, ms);
        return SendJson(req, "200 OK");
    }
    if (!ok) return ESP_FAIL;  // no final chunk: the client sees the download end short
    return httpd_resp_send_chunk(req, NULL, 0);
}

// Reads a small url-encoded POST body into form (kFormMax). False: too big, empty or cut short.
static bool ReadForm(httpd_req_t* req, char* form)
{
    if (req->content_len == 0 || req->content_len >= kFormMax) return false;
    size_t got = 0;
    while (got < req->content_len) {
        const int r = httpd_req_recv(req, form + got, req->content_len - got);
        if (r <= 0) return false;
        got += (size_t)r;
    }
    form[got] = '\0';
    return true;
}

// Adds a network (or a new password for a saved one) and/or a hostname; the others stay saved.
// Not on a network, the module tries it at once with the access point kept up, so the page that
// sent it shows the result. A new hostname applies at once; the access point takes it when it
// next opens. Nothing restarts.
static esp_err_t WifiHandler(httpd_req_t* req)
{
    char form[kFormMax];
    if (!ReadForm(req, form)) return SendResult(req, false, "bad form");

    char ssid[40] = "", pass[72] = "", host[40] = "";
    FormField(form, "ssid", ssid, sizeof(ssid));
    FormField(form, "pass", pass, sizeof(pass));
    FormField(form, "host", host, sizeof(host));
    const WifiStatus before = Wifi_Status();
    const esp_err_t err = Wifi_Save(ssid, pass, host);
    memset(pass, 0, sizeof(pass));
    memset(form, 0, sizeof(form));
    if (err == ESP_ERR_NO_MEM) {
        return SendResult(req, false, "not saved: 5 networks are saved already; forget one first");
    }
    if (err != ESP_OK) {
        return SendResult(req, false, "not saved: SSID up to 32 characters, password 8-64 (or none), "
                                      "hostname letters, digits and '-'");
    }
    char msg[160];
    if (ssid[0] && !before.staConnected) {
        Wifi_JoinNow();
        snprintf(msg, sizeof(msg), "saved; joining %s", ssid);
    } else if (ssid[0]) {
        snprintf(msg, sizeof(msg), "saved; staying on %s (it joins the strongest saved network when it next looks)",
                 before.ssid);
    } else {
        strlcpy(msg, "saved", sizeof(msg));
    }
    if (host[0] && strcmp(host, before.hostname) != 0) {
        const size_t n = strlen(msg);
        snprintf(msg + n, sizeof(msg) - n, "; now %s.local", host);
    }
    return SendResult(req, true, msg);
}

// The networks the module hears, strongest first (a scan: ~3 s, and the access point's clients
// may notice it).
static esp_err_t WifiScanHandler(httpd_req_t* req)
{
    static WifiNetwork nets[24];
    const int n = Wifi_Scan(nets, 24);
    if (n < 0) return SendResult(req, false, "the radio is busy joining a network: try again in a few seconds");
    sJson[0] = '\0';
    Add("{\"ok\":true,\"networks\":[");
    for (int i = 0; i < n; i++) {
        Add("%s{", i ? "," : "");
        AddStr("ssid", nets[i].ssid);
        Add(",\"bssid\":\"%s\",\"rssi\":%d,\"ch\":%d,\"auth\":\"%s\"}", nets[i].bssid, nets[i].rssi,
            nets[i].channel, nets[i].auth);
    }
    Add("]}");
    return SendJson(req, "200 OK");
}

static esp_err_t WifiApHandler(httpd_req_t* req)
{
    const WifiStatus w = Wifi_Status();
    if (w.apOn) return SendResult(req, true, "the access point is up already");
    Wifi_OpenAp();
    char msg[160];
    snprintf(msg, sizeof(msg), "access point %s opening (http://192.168.4.1/); on a network it closes %d min after "
             "its last client leaves", w.hostname, kApIdleCloseMs / 60000);
    return SendResult(req, true, msg);
}

// The transmit power limit: dbm=2..20, or 0 for the radio's default; saved.
static esp_err_t WifiTxPowerHandler(httpd_req_t* req)
{
    char form[kFormMax];
    char v[8] = "";
    if (!ReadForm(req, form) || !FormField(form, "dbm", v, sizeof(v)) || !v[0]) {
        return SendResult(req, false, "dbm= missing: 2 to 20, or 0 for the default");
    }
    const int dbm = atoi(v);
    const esp_err_t err = Wifi_SetTxPower(dbm);
    if (err == ESP_ERR_INVALID_ARG) return SendResult(req, false, "dbm: 2 to 20, or 0 for the default");
    if (err != ESP_OK) return SendResult(req, false, esp_err_to_name(err));
    char msg[96];
    if (dbm) {
        snprintf(msg, sizeof(msg), "transmit power: at most %d dBm, saved", dbm);
    } else {
        snprintf(msg, sizeof(msg), "transmit power: the default (%d dBm)", CONFIG_ESP_PHY_MAX_WIFI_TX_POWER);
    }
    return SendResult(req, true, msg);
}

// Wi-Fi alone, without USB: sends kb KB of a pattern (default 10 MB) from internal RAM, or with
// psram=1 from the download buffer in PSRAM, as a download does. The client times it; the log
// gets the module's view.
static esp_err_t WifiSpeedHandler(httpd_req_t* req)
{
    const long kb = QueryInt(req, "kb", 10240);
    if (kb < 1 || kb > 1024 * 1024) return SendResult(req, false, "kb: 1 to 1048576");
    const bool psram = QueryInt(req, "psram", 0) != 0;
    if (psram && sStream == NULL) sStream = CreateStream();
    if (psram && (sStream == NULL || sStreamMem == NULL)) return SendResult(req, false, "no PSRAM buffer on this board");

    static uint8_t piece[kSendPiece];
    for (size_t i = 0; i < sizeof(piece); i++) piece[i] = (uint8_t)(i * 7 + 3);
    if (psram) memset(sStreamMem, 0x5a, sStreamCap);
    static char size[16];
    snprintf(size, sizeof(size), "%lu", (unsigned long)kb * 1024UL);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "X-File-Size", size);

    const uint64_t total = (uint64_t)kb * 1024;
    uint64_t sent = 0;
    size_t at = 0;  // in the PSRAM buffer
    bool ok = true;
    const int64_t t0 = esp_timer_get_time();
    while (sent < total) {
        const size_t n = (total - sent < kSendPiece) ? (size_t)(total - sent) : kSendPiece;
        const uint8_t* src = piece;
        if (psram) {
            if (at + n > sStreamCap) at = 0;
            src = sStreamMem + at;
            at += n;
        }
        if (httpd_resp_send_chunk(req, (const char*)src, (ssize_t)n) != ESP_OK) {
            ok = false;
            break;
        }
        sent += n;
    }
    const unsigned long ms = (unsigned long)((esp_timer_get_time() - t0) / 1000);
    const WifiStatus w = Wifi_Status();
    ESP_LOGI(kTag, "Wi-Fi speed test from %s: %lu of %lu KB in %lu ms (%lu KB/s), %d dBm, at most %d dBm out%s",
             psram ? "PSRAM" : "RAM", (unsigned long)(sent / 1024), (unsigned long)kb, ms,
             ms ? (unsigned long)(sent / ms) : 0UL, w.rssi, w.txDbm, ok ? "" : ", the client left");
    if (!ok) return ESP_FAIL;
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t WifiForgetHandler(httpd_req_t* req)
{
    char form[kFormMax];
    if (!ReadForm(req, form)) return SendResult(req, false, "bad form");
    char ssid[40] = "";
    if (!FormField(form, "ssid", ssid, sizeof(ssid)) || !ssid[0]) return SendResult(req, false, "no ssid");
    const esp_err_t err = Wifi_Forget(ssid);
    if (err == ESP_ERR_NOT_FOUND) return SendResult(req, false, "no saved network of that name");
    if (err != ESP_OK) return SendResult(req, false, esp_err_to_name(err));
    return SendResult(req, true, "forgotten");
}

static esp_err_t OtaHandler(httpd_req_t* req)
{
    if (Updater_Busy()) return SendResult(req, false, "a flash is running");
    const esp_partition_t* next = esp_ota_get_next_update_partition(NULL);
    if (next == NULL || req->content_len == 0 || req->content_len > next->size) {
        return SendResult(req, false, "send the ESP32's firmware.bin");
    }
    esp_ota_handle_t ota;
    if (esp_ota_begin(next, OTA_WITH_SEQUENTIAL_WRITES, &ota) != ESP_OK) return SendResult(req, false, "OTA begin failed");

    size_t remaining = req->content_len;
    int timeouts = 0;
    while (remaining > 0) {
        const int r = httpd_req_recv(req, sBuf, remaining < sizeof(sBuf) ? remaining : sizeof(sBuf));
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) continue;
        if (r <= 0 || esp_ota_write(ota, sBuf, (size_t)r) != ESP_OK) {
            esp_ota_abort(ota);
            return ESP_FAIL;
        }
        remaining -= (size_t)r;
    }
    if (esp_ota_end(ota) != ESP_OK) return SendResult(req, false, "not a valid ESP32 image");
    if (esp_ota_set_boot_partition(next) != ESP_OK) return SendResult(req, false, "could not select the new image");
    ESP_LOGI(kTag, "new ESP32 firmware in %s; restarting", next->label);
    SendResult(req, true, "installed; restarting");
    RestartSoon();
    return ESP_OK;
}

// True when the request came in on the access point's address (192.168.4.1), not the network's.
static bool ArrivedOnAp(httpd_req_t* req)
{
    struct sockaddr_storage local;
    socklen_t len = sizeof(local);
    if (getsockname(httpd_req_to_sockfd(req), (struct sockaddr*)&local, &len) != 0) return false;
    uint32_t addr;
    if (local.ss_family == AF_INET) {
        addr = ((const struct sockaddr_in*)&local)->sin_addr.s_addr;
    } else if (local.ss_family == AF_INET6) {  // a dual-stack socket: IPv4 as ::ffff:a.b.c.d
        memcpy(&addr, &((const struct sockaddr_in6*)&local)->sin6_addr.s6_addr[12], 4);
    } else {
        return false;
    }
    return addr == Wifi_ApIp();
}

// A page the module doesn't have. Asked on the access point, it is a phone checking for a captive
// portal (/generate_204, /hotspot-detect.html, /connecttest.txt, sent here by CaptiveDns) or any
// site: redirected to the module's page, which the phone then opens by itself. Elsewhere a 404.
static esp_err_t NotFoundHandler(httpd_req_t* req, httpd_err_code_t err)
{
    (void)err;
    if (!ArrivedOnAp(req)) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such page");
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "the module's page: http://192.168.4.1/");  // iOS wants a body
}

static esp_err_t RestartHandler(httpd_req_t* req)
{
    if (Updater_Busy()) return SendResult(req, false, "a flash is running");
    if (QueryInt(req, "crash", 0) == 1) {  // tests the crash report: the next start logs this
        SendResult(req, true, "crashing on purpose: the log after the restart shows the report");
        vTaskDelay(pdMS_TO_TICKS(200));
        abort();
    }
    SendResult(req, true, "restarting");
    RestartSoon();
    return ESP_OK;
}

esp_err_t Web_Start(void)
{
    const esp_timer_create_args_t timerArgs = {.callback = RestartCb, .name = "restart"};
    ESP_ERROR_CHECK(esp_timer_create(&timerArgs, &sRestartTimer));

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.max_uri_handlers = 28;
    cfg.max_open_sockets = 4;  // + its 3 internal + the bridge's 2 + DNS, under CONFIG_LWIP_MAX_SOCKETS (12)
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;
    cfg.lru_purge_enable = true;
    httpd_handle_t server;
    const esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) return err;

    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = IndexHandler},
        {.uri = "/api/status", .method = HTTP_GET, .handler = StatusHandler},
        {.uri = "/api/log", .method = HTTP_GET, .handler = LogHandler},
        {.uri = "/api/teensy/upload", .method = HTTP_POST, .handler = UploadHandler},
        {.uri = "/api/teensy/flash", .method = HTTP_POST, .handler = FlashHandler},
        {.uri = "/api/teensy/rollback", .method = HTTP_POST, .handler = RollbackHandler},
        {.uri = "/api/teensy/bootloader", .method = HTTP_POST, .handler = BootloaderHandler},
        {.uri = "/api/teensy/restart", .method = HTTP_POST, .handler = TeensyRestartHandler},
        {.uri = "/api/teensy/sd/open", .method = HTTP_POST, .handler = SdOpenHandler},
        {.uri = "/api/teensy/sd/close", .method = HTTP_POST, .handler = SdCloseHandler},
        {.uri = "/api/teensy/sd/list", .method = HTTP_GET, .handler = SdListHandler},
        {.uri = "/api/teensy/sd/file", .method = HTTP_GET, .handler = SdFileHandler},
        {.uri = "/api/teensy/sd/put", .method = HTTP_POST, .handler = SdPutHandler},
        {.uri = "/api/teensy/sd/delete", .method = HTTP_POST, .handler = SdDeleteHandler},
        {.uri = "/api/teensy/sd/hash", .method = HTTP_GET, .handler = SdHashHandler},
        {.uri = "/api/teensy/query", .method = HTTP_GET, .handler = QueryHandler},
        {.uri = "/api/wifi", .method = HTTP_POST, .handler = WifiHandler},
        {.uri = "/api/wifi/forget", .method = HTTP_POST, .handler = WifiForgetHandler},
        {.uri = "/api/wifi/scan", .method = HTTP_GET, .handler = WifiScanHandler},
        {.uri = "/api/wifi/ap", .method = HTTP_POST, .handler = WifiApHandler},
        {.uri = "/api/wifi/txpower", .method = HTTP_POST, .handler = WifiTxPowerHandler},
        {.uri = "/api/wifi/speed", .method = HTTP_GET, .handler = WifiSpeedHandler},
        {.uri = "/api/ota", .method = HTTP_POST, .handler = OtaHandler},
        {.uri = "/api/restart", .method = HTTP_POST, .handler = RestartHandler},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) httpd_register_uri_handler(server, &uris[i]);
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, NotFoundHandler);
    ESP_LOGI(kTag, "HTTP on port 80");
    return ESP_OK;
}
