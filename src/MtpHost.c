// MtpHost - the Teensy's SD card over its MTP interface. See MtpHost.h.
//
// MTP rides on PTP containers over the bulk pair: a command (12-byte header + parameters) goes
// out; a data phase may follow in either direction (header + payload, in 64-byte packets at full
// speed); a response container ends the transaction.
// - From the Teensy: a data phase that ends on a packet boundary is followed by a zero-length
//   packet (MTP_Teensy's write_finish), which may end the IN transfer that carried the data or
//   arrive on its own.
// - To the Teensy: the packets must keep coming. MTP_Teensy waits at most 100 ms for each one
//   (receive_bulk(100) in read() and SendObject) and gives up on the file after that, so a file is
//   in memory before it starts, and goes out in transfers that follow each other at once.
// - MTP_Teensy builds its object index on a session's first GetObjectHandles; its SendObjectInfo
//   assumes the index is there. A write before any listing put a file at the top of the card
//   instead of its folder, so Open lists the top once.
// - The firmware adds the card to MTP each time it enters file mode, and leaving does not
//   undo it cleanly: the second time without a reboot the card comes back as store 1 (storage
//   00020001), where a delete worked and the write after it failed. Writes need store 0.

#include "MtpHost.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "HexImage.h"
#include "TeensyProbe.h"
#include "UsbLink.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"

static const char* kTag = "mtp";
const char* const kMtpNotFresh =
    "the Teensy's MTP has the card registered twice (file mode again without a reboot): reboot it first";
#define kNotFresh kMtpNotFresh

enum {
    kTypeCommand = 1,
    kTypeData = 2,
    kTypeResponse = 3,

    kOpOpenSession = 0x1002,
    kOpCloseSession = 0x1003,
    kOpGetStorageIds = 0x1004,
    kOpGetObjectHandles = 0x1007,
    kOpGetObjectInfo = 0x1008,
    kOpGetObject = 0x1009,
    kOpDeleteObject = 0x100B,
    kOpSendObjectInfo = 0x100C,
    kOpSendObject = 0x100D,

    kRespOk = 0x2001,
    kRespSessionOpen = 0x201E,

    kFormatUndefined = 0x3000,
    kFormatFolder = 0x3001,
    kAssocGenericFolder = 0x0001,
    kHandlesMax = 2048,
    kSmallMax = 1024,

    kOutTimeoutMs = 2000,
    kDataTimeoutMs = 5000,    // one transfer of a file: the Teensy writes the card as it reads
    kInTimeoutMs = 5000,      // a GetObjectHandles indexes the card first
    kModeTimeoutMs = 10000,   // <KM1> / <KM0>: the firmware's own delays are ~1-2 s
    kStorageWaitMs = 5000,
};

static const uint32_t kStorageFirst = 0x00010001;  // MTP_Teensy's store 0


static SemaphoreHandle_t sLock;
static uint32_t sTid;
static uint32_t sStorage;
static bool sOpen;
static uint32_t sGeneration;  // the USB enumeration the card was opened on
static bool sFresh;           // the card is MTP store 0: writes are safe (see the top)
static volatile size_t sReadPiece = kUsbMtpInMax;  // a data phase's USB transfers (MtpHost_SetReadPiece)

static void Put16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void Put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint16_t Get16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t Get32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

static esp_err_t SendCommand(uint16_t op, const uint32_t* params, int nParams)
{
    uint8_t cmd[32];
    const uint32_t len = 12 + 4 * (uint32_t)nParams;
    Put32(cmd, len);
    Put16(cmd + 4, kTypeCommand);
    Put16(cmd + 6, op);
    Put32(cmd + 8, ++sTid);
    for (int i = 0; i < nParams; i++) Put32(cmd + 12 + 4 * i, params[i]);
    return Usb_MtpOut(cmd, len, NULL, 0, kOutTimeoutMs);
}

// The response container in buf: its code into *resp, and up to max parameters into params.
static esp_err_t ParseResponse(uint16_t op, const uint8_t* buf, size_t got, uint16_t* resp, uint32_t* params,
                               int max)
{
    if (got < 12 || Get16(buf + 4) != kTypeResponse) {
        ESP_LOGW(kTag, "op %04x: no response container (%u bytes)", op, (unsigned)got);
        return ESP_ERR_INVALID_RESPONSE;
    }
    *resp = Get16(buf + 6);
    for (int i = 0; i < max; i++) params[i] = (got >= 16 + 4 * (size_t)i) ? Get32(buf + 12 + 4 * i) : 0;
    return ESP_OK;
}

// One transaction. sink (may be NULL) gets the data phase's payload in pieces. *resp gets the
// response code.
static esp_err_t Transact(uint16_t op, const uint32_t* params, int nParams, MtpDataFn sink, void* ctx,
                          uint16_t* resp)
{
    esp_err_t err = SendCommand(op, params, nParams);
    if (err != ESP_OK) return err;

    const uint8_t* buf;
    size_t got;
    err = Usb_MtpIn(&buf, &got, kInTimeoutMs);
    if (err == ESP_OK && got == 0) err = Usb_MtpIn(&buf, &got, kInTimeoutMs);  // a ZLP left over
    if (err != ESP_OK) return err;
    if (got >= 12 && Get16(buf + 4) == kTypeData) {
        const uint32_t total = Get32(buf);
        uint32_t received = (uint32_t)got;
        bool passing = (sink != NULL);
        if (passing && got > 12) passing = sink(ctx, buf + 12, got - 12);
        while (received < total) {
            err = Usb_MtpInUpTo(&buf, &got, sReadPiece, kInTimeoutMs);
            if (err != ESP_OK) return err;
            if (got == 0) return ESP_ERR_INVALID_SIZE;  // ended short of its header's length
            if (passing) passing = sink(ctx, buf, got);
            received += (uint32_t)got;
        }
        err = Usb_MtpIn(&buf, &got, kInTimeoutMs);
        if (err == ESP_OK && got == 0) err = Usb_MtpIn(&buf, &got, kInTimeoutMs);  // the ZLP
        if (err != ESP_OK) return err;
    }
    return ParseResponse(op, buf, got, resp, NULL, 0);
}

// One transaction with a data phase to the Teensy (SendObjectInfo, SendObject): the command, then
// the header and data in transfers of kUsbMtpOutMax back to back, then the response with up to
// maxParams parameters.
static esp_err_t TransactOut(uint16_t op, const uint32_t* params, int nParams, const uint8_t* data, uint32_t len,
                             uint16_t* resp, uint32_t* respParams, int maxParams)
{
    esp_err_t err = SendCommand(op, params, nParams);
    if (err != ESP_OK) return err;

    uint8_t head[12];
    Put32(head, 12 + len);
    Put16(head + 4, kTypeData);
    Put16(head + 6, op);
    Put32(head + 8, sTid);
    uint32_t sent = (len < kUsbMtpOutMax - sizeof(head)) ? len : kUsbMtpOutMax - sizeof(head);
    err = Usb_MtpOut(head, sizeof(head), data, sent, kDataTimeoutMs);
    while (err == ESP_OK && sent < len) {
        const uint32_t n = (len - sent < kUsbMtpOutMax) ? len - sent : kUsbMtpOutMax;
        err = Usb_MtpOut(NULL, 0, data + sent, n, kDataTimeoutMs);
        sent += n;
    }
    if (err != ESP_OK) return err;

    const uint8_t* buf;
    size_t got;
    err = Usb_MtpIn(&buf, &got, kInTimeoutMs);
    if (err == ESP_OK && got == 0) err = Usb_MtpIn(&buf, &got, kInTimeoutMs);
    if (err != ESP_OK) return err;
    return ParseResponse(op, buf, got, resp, respParams, maxParams);
}

// Collects a small data phase (up to its size) into a buffer.
typedef struct {
    uint8_t* data;
    size_t size;
    size_t len;
} Collect;

static bool CollectFn(void* ctx, const uint8_t* data, size_t len)
{
    Collect* c = (Collect*)ctx;
    const size_t n = (c->len + len <= c->size) ? len : c->size - c->len;
    memcpy(c->data + c->len, data, n);
    c->len += n;
    return true;
}

// A PTP string at p (count of UTF-16 units including the terminator, then the units) into out as
// ASCII. Returns the bytes it occupies, or 0 past end.
static size_t ReadString(const uint8_t* p, const uint8_t* end, char* out, size_t outSize)
{
    if (outSize) out[0] = '\0';
    if (p >= end) return 0;
    const unsigned n = p[0];
    if (p + 1 + 2 * n > end) return 0;
    size_t k = 0;
    for (unsigned i = 0; i < n; i++) {
        const uint16_t c = Get16(p + 1 + 2 * i);
        if (c == 0) break;
        if (k + 1 < outSize) out[k++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
    }
    if (outSize) out[k] = '\0';
    return 1 + 2 * n;
}

// s (ASCII, at most 254 characters) as a PTP string at p; the empty string is the single byte 0.
// Returns the bytes written.
static size_t PutString(uint8_t* p, const char* s)
{
    const size_t n = strlen(s);
    if (n == 0) {
        p[0] = 0;
        return 1;
    }
    p[0] = (uint8_t)(n + 1);
    for (size_t i = 0; i < n; i++) Put16(p + 1 + 2 * i, (uint8_t)s[i]);
    Put16(p + 1 + 2 * n, 0);
    return 1 + 2 * (n + 1);
}

static esp_err_t ObjectInfo(uint32_t handle, MtpEntry* e)
{
    uint8_t data[kSmallMax];
    Collect c = {.data = data, .size = sizeof(data)};
    uint16_t resp = 0;
    const esp_err_t err = Transact(kOpGetObjectInfo, &handle, 1, CollectFn, &c, &resp);
    if (err != ESP_OK) return err;
    if (resp != kRespOk || c.len < 52) return ESP_ERR_INVALID_RESPONSE;

    memset(e, 0, sizeof(*e));
    e->handle = handle;
    const uint16_t format = Get16(data + 4);
    const uint32_t size = Get32(data + 8);
    e->isDir = (format == kFormatFolder);
    e->size = e->isDir ? 0 : size;
    const uint8_t* p = data + 52;
    const uint8_t* end = data + c.len;
    size_t n = ReadString(p, end, e->name, sizeof(e->name));  // filename
    if (n == 0) return ESP_OK;
    p += n;
    char created[16];
    n = ReadString(p, end, created, sizeof(created));
    if (n == 0) return ESP_OK;
    p += n;
    ReadString(p, end, e->modified, sizeof(e->modified));
    return ESP_OK;
}

// SendObjectInfo: a new folder, or a new file of size bytes, in parent. MTP_Teensy's Create hands
// back a folder that already has that name instead of making a second one. *handle gets it.
static esp_err_t SendInfo(uint32_t parent, const char* name, bool folder, uint32_t size, const char* modified,
                          uint32_t* handle)
{
    uint8_t ds[256];  // the ObjectInfo dataset, MTP 1.1 §5.3.1
    memset(ds, 0, 52);
    Put32(ds, sStorage);
    Put16(ds + 4, folder ? kFormatFolder : kFormatUndefined);
    Put32(ds + 8, size);
    Put32(ds + 38, parent);
    Put16(ds + 42, folder ? kAssocGenericFolder : 0);
    size_t n = 52;
    n += PutString(ds + n, name);
    n += PutString(ds + n, modified);  // created
    n += PutString(ds + n, modified);  // modified
    n += PutString(ds + n, "");        // keywords: MTP_Teensy wants nothing after them
    const uint32_t params[2] = {sStorage, parent};
    uint16_t resp = 0;
    uint32_t rp[3] = {0};
    const esp_err_t err = TransactOut(kOpSendObjectInfo, params, 2, ds, (uint32_t)n, &resp, rp, 3);
    if (err != ESP_OK) return err;
    if (resp != kRespOk) {
        ESP_LOGW(kTag, "SendObjectInfo %s: response %04x", name, resp);
        return ESP_ERR_INVALID_RESPONSE;
    }
    *handle = rp[2];
    return ESP_OK;
}

static int ListLocked(uint32_t parent, MtpEntryFn fn, void* ctx)
{
    int count = -1;
    uint8_t* data = malloc(4 + 4 * kHandlesMax);
    if (data == NULL) return -1;
    Collect c = {.data = data, .size = 4 + 4 * kHandlesMax};
    const uint32_t params[3] = {sStorage, 0, parent};
    uint16_t resp = 0;
    if (Transact(kOpGetObjectHandles, params, 3, CollectFn, &c, &resp) == ESP_OK && resp == kRespOk && c.len >= 4) {
        uint32_t n = Get32(data);
        if (n > (c.len - 4) / 4) n = (uint32_t)(c.len - 4) / 4;
        count = 0;
        for (uint32_t i = 0; i < n; i++) {
            MtpEntry e;
            if (ObjectInfo(Get32(data + 4 + 4 * i), &e) != ESP_OK) continue;
            count++;
            if (!fn(ctx, &e)) break;
        }
    }
    free(data);
    return count;
}

typedef struct {
    const char* name;
    MtpEntry* out;
    bool found;
    int seen;
} FindCtx;

// Names compare ignoring case, as FAT does
static bool FindFn(void* ctx, const MtpEntry* e)
{
    FindCtx* f = (FindCtx*)ctx;
    f->seen++;
    if (strcasecmp(e->name, f->name) != 0) return true;
    *f->out = *e;
    f->found = true;
    return false;
}

static bool FindLocked(uint32_t parent, const char* name, MtpEntry* out)
{
    FindCtx f = {.name = name, .out = out};
    const int n = ListLocked(parent, FindFn, &f);
    if (!f.found) ESP_LOGI(kTag, "%s: not among the %d entries of folder %08lx (%d read)", name, n,
                           (unsigned long)parent, f.seen);
    return f.found;
}

// The next part of a path ("/a/b" gives "a", then "b") into part; false at the end.
static bool NextPart(const char** p, char* part, size_t partSize, bool* tooLong)
{
    while (**p == '/') (*p)++;
    if (**p == '\0') return false;
    const size_t n = strcspn(*p, "/");
    *tooLong = (n >= partSize);
    const size_t k = *tooLong ? partSize - 1 : n;
    memcpy(part, *p, k);
    part[k] = '\0';
    *p += n;
    return true;
}

static esp_err_t DeleteLocked(uint32_t handle)
{
    uint16_t resp = 0;
    const esp_err_t err = Transact(kOpDeleteObject, &handle, 1, NULL, NULL, &resp);
    return (err == ESP_OK && resp != kRespOk) ? ESP_ERR_INVALID_RESPONSE : err;
}

typedef struct {
    MtpDigest d;
    mbedtls_sha256_context sha;
} DigestCtx;

static void DigestBegin(DigestCtx* c)
{
    memset(&c->d, 0, sizeof(c->d));
    mbedtls_sha256_init(&c->sha);
    mbedtls_sha256_starts(&c->sha, 0);
}

static bool DigestFn(void* ctx, const uint8_t* data, size_t len)
{
    DigestCtx* c = (DigestCtx*)ctx;
    c->d.crc = Crc32_Update(c->d.crc, data, len);
    mbedtls_sha256_update(&c->sha, data, len);
    c->d.bytes += (uint32_t)len;
    return true;
}

static void DigestEnd(DigestCtx* c, MtpDigest* out)
{
    mbedtls_sha256_finish(&c->sha, c->d.sha256);
    mbedtls_sha256_free(&c->sha);
    if (out) *out = c->d;
}

// ---- API ----

void MtpHost_Init(void)
{
    sLock = xSemaphoreCreateMutex();
}

bool MtpHost_Fresh(void)
{
    return MtpHost_IsOpen() && sFresh;
}

bool MtpHost_IsOpen(void)
{
    // A Teensy that rebooted or was re-plugged has left MTP file mode
    return sOpen && Usb_MtpPresent() && Usb_MtpGeneration() == sGeneration;
}

esp_err_t MtpHost_Open(const char** why)
{
    static const char* dummy;
    if (why == NULL) why = &dummy;
    *why = "";
    if (Usb_State() != TEENSY_SERIAL) {
        *why = "the Teensy's serial is not open";
        return ESP_ERR_INVALID_STATE;
    }
    if (!Usb_MtpPresent()) {
        *why = "the Teensy's firmware has no MTP interface (USB type MTP Disk + Serial)";
        return ESP_ERR_NOT_SUPPORTED;
    }
    xSemaphoreTake(sLock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    char frame[32];
    if (!Probe_Query("<KM1>", "<KM,", frame, sizeof(frame), kModeTimeoutMs, 4000)) {
        *why = "no <KM> reply: the firmware has no MTP file mode";
        err = ESP_ERR_TIMEOUT;
    } else if (Probe_Field(frame, 0, 0) != 1) {
        *why = "the firmware refused MTP file mode (busy, such as armed)";
        err = ESP_ERR_INVALID_STATE;
    }

    uint16_t resp = 0;
    if (err == ESP_OK) {
        const uint32_t session = 1;
        err = Transact(kOpOpenSession, &session, 1, NULL, NULL, &resp);
        if (err == ESP_OK && resp != kRespOk && resp != kRespSessionOpen) err = ESP_ERR_INVALID_RESPONSE;
        if (err != ESP_OK) *why = "MTP OpenSession failed";
    }

    // The card is added to the responder at the end of MTP file mode's start
    if (err == ESP_OK) {
        err = ESP_ERR_NOT_FOUND;
        *why = "the card did not appear on MTP";
        const TickType_t start = xTaskGetTickCount();
        while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(kStorageWaitMs)) {
            uint8_t data[64];
            Collect c = {.data = data, .size = sizeof(data)};
            if (Transact(kOpGetStorageIds, NULL, 0, CollectFn, &c, &resp) == ESP_OK && resp == kRespOk &&
                c.len >= 8 && Get32(data) > 0) {
                sStorage = Get32(data + 4);
                err = ESP_OK;
                *why = "";
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(250));
        }
    }
    // MTP_Teensy's index: built now, by listing the top (handles only)
    if (err == ESP_OK) {
        uint8_t* data = malloc(4 + 4 * kHandlesMax);
        Collect c = {.data = data, .size = data ? 4 + 4 * kHandlesMax : 0};
        const uint32_t params[3] = {sStorage, 0, kMtpRoot};
        if (data == NULL || Transact(kOpGetObjectHandles, params, 3, CollectFn, &c, &resp) != ESP_OK ||
            resp != kRespOk) {
            *why = "listing the card failed";
            err = ESP_FAIL;
        }
        free(data);
    }
    sOpen = (err == ESP_OK);
    sFresh = (sStorage == kStorageFirst);
    sGeneration = Usb_MtpGeneration();
    xSemaphoreGive(sLock);
    if (sOpen) {
        ESP_LOGI(kTag, "SD card open (storage %08lx%s)", (unsigned long)sStorage,
                 sFresh ? "" : ": registered again, writes refused until the Teensy reboots");
    } else {
        ESP_LOGW(kTag, "open failed: %s", *why);
    }
    return err;
}

esp_err_t MtpHost_Close(const char** why)
{
    static const char* dummy;
    if (why == NULL) why = &dummy;
    *why = "";
    xSemaphoreTake(sLock, portMAX_DELAY);
    uint16_t resp;
    if (Usb_MtpPresent()) Transact(kOpCloseSession, NULL, 0, NULL, NULL, &resp);
    sOpen = false;
    esp_err_t err = ESP_OK;
    char frame[32];
    if (Usb_State() != TEENSY_SERIAL) {
        *why = "the Teensy's serial is not open";
        err = ESP_ERR_INVALID_STATE;
    } else if (!Probe_Query("<KM0>", "<KM,", frame, sizeof(frame), kModeTimeoutMs, 4000) ||
               Probe_Field(frame, 0, 1) != 0) {
        *why = "the firmware did not leave MTP file mode";
        err = ESP_ERR_TIMEOUT;
    }
    xSemaphoreGive(sLock);
    ESP_LOGI(kTag, "SD card closed%s%s", err ? ": " : "", *why);
    return err;
}

int MtpHost_List(uint32_t parent, MtpEntryFn fn, void* ctx)
{
    if (!MtpHost_IsOpen()) return -1;
    xSemaphoreTake(sLock, portMAX_DELAY);
    const int count = ListLocked(parent, fn, ctx);
    xSemaphoreGive(sLock);
    return count;
}

esp_err_t MtpHost_Info(uint32_t handle, MtpEntry* entry)
{
    if (!MtpHost_IsOpen()) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(sLock, portMAX_DELAY);
    const esp_err_t err = ObjectInfo(handle, entry);
    xSemaphoreGive(sLock);
    return err;
}

esp_err_t MtpHost_Lookup(const char* path, MtpEntry* entry)
{
    if (!MtpHost_IsOpen()) return ESP_ERR_INVALID_STATE;
    MtpEntry e = {.handle = kMtpRoot, .isDir = true};
    xSemaphoreTake(sLock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    char part[sizeof(e.name)];
    bool tooLong = false;
    while (err == ESP_OK && NextPart(&path, part, sizeof(part), &tooLong)) {
        if (tooLong || !e.isDir) {
            err = ESP_ERR_NOT_FOUND;
        } else if (!FindLocked(e.handle, part, &e)) {
            err = ESP_ERR_NOT_FOUND;
        }
    }
    xSemaphoreGive(sLock);
    if (err == ESP_OK) *entry = e;
    return err;
}

typedef struct {
    MtpDataFn fn;
    void* ctx;
    uint32_t bytes;
    bool stopped;
} ReadCtx;

static bool ReadFn(void* ctx, const uint8_t* data, size_t len)
{
    ReadCtx* r = (ReadCtx*)ctx;
    if (!r->fn(r->ctx, data, len)) {
        r->stopped = true;
        return false;
    }
    r->bytes += (uint32_t)len;
    return true;
}

void MtpHost_SetReadPiece(size_t bytes)
{
    sReadPiece = (bytes == 0 || bytes > kUsbMtpInMax) ? kUsbMtpInMax : bytes;
}

esp_err_t MtpHost_Read(uint32_t handle, MtpDataFn fn, void* ctx, uint32_t* bytes)
{
    if (!MtpHost_IsOpen()) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(sLock, portMAX_DELAY);
    ReadCtx r = {.fn = fn, .ctx = ctx};
    uint16_t resp = 0;
    sReadPiece = kUsbMtpInMax;
    esp_err_t err = Transact(kOpGetObject, &handle, 1, ReadFn, &r, &resp);
    sReadPiece = kUsbMtpInMax;
    if (err == ESP_OK && resp != kRespOk) err = ESP_ERR_INVALID_RESPONSE;
    if (err == ESP_OK && r.stopped) err = ESP_ERR_INVALID_STATE;
    xSemaphoreGive(sLock);
    if (bytes) *bytes = r.bytes;
    return err;
}

esp_err_t MtpHost_Put(const char* dir, const char* name, const uint8_t* data, uint32_t len, const char* modified,
                      MtpEntry* entry, MtpDigest* digest, const char** why)
{
    static const char* dummy;
    if (why == NULL) why = &dummy;
    *why = "";
    if (!MtpHost_IsOpen()) {
        *why = "the SD card is not open";
        return ESP_ERR_INVALID_STATE;
    }
    if (!sFresh) {
        *why = kNotFresh;
        return ESP_ERR_INVALID_STATE;
    }
    if (modified == NULL) modified = "";
    const int64_t t0 = esp_timer_get_time();
    xSemaphoreTake(sLock, portMAX_DELAY);

    // The folders, each found or made (SendObjectInfo hands back one that exists)
    esp_err_t err = ESP_OK;
    uint32_t folder = kMtpRoot;
    char part[sizeof(entry->name)];
    bool tooLong = false;
    const char* p = dir ? dir : "";
    while (err == ESP_OK && NextPart(&p, part, sizeof(part), &tooLong)) {
        if (tooLong) {
            *why = "a folder name is too long";
            err = ESP_ERR_INVALID_ARG;
        } else if (SendInfo(folder, part, true, 0, modified, &folder) != ESP_OK) {
            *why = "could not open or make the folder (a file of that name?)";
            err = ESP_FAIL;
        }
    }

    // A file of that name goes first: MTP_Teensy reuses an existing name's entry without opening
    // the file for writing, and FAT ignores case, so "A.txt" would land in the old "a.txt"
    MtpEntry old;
    if (err == ESP_OK && FindLocked(folder, name, &old)) {
        if (old.isDir) {
            *why = "a folder has that name";
            err = ESP_ERR_INVALID_STATE;
        } else if (DeleteLocked(old.handle) != ESP_OK) {
            *why = "could not delete the old file";
            err = ESP_FAIL;
        }
    }

    uint32_t handle = 0;
    if (err == ESP_OK && SendInfo(folder, name, false, len, modified, &handle) != ESP_OK) {
        *why = "the card refused the new file (full?)";
        err = ESP_FAIL;
    }
    if (err == ESP_OK) {
        uint16_t resp = 0;
        err = TransactOut(kOpSendObject, NULL, 0, data, len, &resp, NULL, 0);
        if (err == ESP_OK && resp != kRespOk) err = ESP_ERR_INVALID_RESPONSE;
        if (err != ESP_OK) {
            *why = "writing the file failed";
            DeleteLocked(handle);  // no half file left behind
        }
    }

    // Read back and compare
    static DigestCtx sent, back;  // under sLock; large for the stack
    MtpDigest want, got;
    DigestBegin(&sent);
    DigestFn(&sent, data, len);
    DigestEnd(&sent, &want);
    if (digest) *digest = want;
    if (err == ESP_OK) {
        DigestBegin(&back);
        uint16_t resp = 0;
        err = Transact(kOpGetObject, &handle, 1, DigestFn, &back, &resp);
        DigestEnd(&back, &got);
        if (err == ESP_OK && resp != kRespOk) err = ESP_ERR_INVALID_RESPONSE;
        if (err != ESP_OK) {
            *why = "reading the file back failed";
        } else if (got.bytes != len || memcmp(got.sha256, want.sha256, sizeof(want.sha256)) != 0) {
            *why = "the file read back differs from what was sent";
            err = ESP_ERR_INVALID_CRC;
        }
    }
    if (err == ESP_OK && entry && ObjectInfo(handle, entry) != ESP_OK) {
        memset(entry, 0, sizeof(*entry));
        entry->handle = handle;
        entry->size = len;
        strlcpy(entry->name, name, sizeof(entry->name));
    }
    xSemaphoreGive(sLock);
    const unsigned long ms = (unsigned long)((esp_timer_get_time() - t0) / 1000);
    const char* d = dir ? dir : "";
    const char* sep = (d[0] && d[strlen(d) - 1] == '/') ? "" : "/";
    if (err == ESP_OK) {
        ESP_LOGI(kTag, "wrote %s%s%s: %lu bytes, crc %08lx, in %lu ms (written, read back, compared)", d, sep, name,
                 (unsigned long)len, (unsigned long)want.crc, ms);
    } else {
        ESP_LOGW(kTag, "write %s%s%s failed: %s", d, sep, name, *why);
    }
    return err;
}

esp_err_t MtpHost_Delete(uint32_t handle)
{
    if (!MtpHost_IsOpen() || !sFresh) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(sLock, portMAX_DELAY);
    MtpEntry e;
    esp_err_t err = ObjectInfo(handle, &e);
    if (err == ESP_OK && e.isDir) err = ESP_ERR_NOT_SUPPORTED;
    if (err == ESP_OK) err = DeleteLocked(handle);
    xSemaphoreGive(sLock);
    if (err == ESP_OK) ESP_LOGI(kTag, "deleted %s", e.name);
    return err;
}

esp_err_t MtpHost_Digest(uint32_t handle, MtpDigest* digest)
{
    if (!MtpHost_IsOpen()) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(sLock, portMAX_DELAY);
    static DigestCtx c;  // under sLock
    DigestBegin(&c);
    uint16_t resp = 0;
    esp_err_t err = Transact(kOpGetObject, &handle, 1, DigestFn, &c, &resp);
    if (err == ESP_OK && resp != kRespOk) err = ESP_ERR_INVALID_RESPONSE;
    DigestEnd(&c, digest);
    xSemaphoreGive(sLock);
    return err;
}
