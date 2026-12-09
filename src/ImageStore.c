// ImageStore - the Teensy image slots. See ImageStore.h.
//
// An upload writes through a one-sector (4 KB) cache: a sector is erased and written whole when
// the parser moves on, and read back if a later record returns to it, so records may come in
// any order. Sectors inside the image that no record touched are erased at the end, so a gap
// reads 0xFF and not an older image.

#include "ImageStore.h"

#include <string.h>

#include "HexImage.h"
#include "LinkConfig.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char* kTag = "img";
static const char* kNvsSpace = "img";

enum { kSector = 4096, kMaxSectors = 1024, kPartSubtype = 0x40 };

static const esp_partition_t* spPart[kImgSlots];
static ImgMeta sMeta[kImgSlots];
static int sCurrent = -1;
static int sLastUploaded = -1;
static SemaphoreHandle_t sLock;

static int sUpSlot = -1;
static bool sUpOk;
static int sSectorIdx = -1;
static uint8_t sSectorBuf[kSector];
static uint8_t sWritten[kMaxSectors / 8];

static bool SectorWritten(int s) { return (sWritten[s / 8] >> (s % 8)) & 1; }
static void MarkSector(int s) { sWritten[s / 8] |= (uint8_t)(1 << (s % 8)); }

static void SaveMetaLocked(int slot)
{
    nvs_handle_t h;
    if (nvs_open(kNvsSpace, NVS_READWRITE, &h) != ESP_OK) return;
    const char key[] = {'m', (char)('0' + slot), '\0'};
    nvs_set_blob(h, key, &sMeta[slot], sizeof(ImgMeta));
    nvs_set_i8(h, "cur", (int8_t)sCurrent);
    nvs_set_i8(h, "last", (int8_t)sLastUploaded);
    nvs_commit(h);
    nvs_close(h);
}

esp_err_t Img_Init(void)
{
    sLock = xSemaphoreCreateMutex();
    static const char* kNames[kImgSlots] = {"teensy0", "teensy1"};
    for (int s = 0; s < kImgSlots; s++) {
        spPart[s] = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, kPartSubtype, kNames[s]);
        if (spPart[s] == NULL || spPart[s]->size / kSector > kMaxSectors) {
            ESP_LOGE(kTag, "partition %s missing or too large (partitions.csv)", kNames[s]);
            return ESP_ERR_NOT_FOUND;
        }
    }

    nvs_handle_t h;
    if (nvs_open(kNvsSpace, NVS_READONLY, &h) == ESP_OK) {
        for (int s = 0; s < kImgSlots; s++) {
            const char key[] = {'m', (char)('0' + s), '\0'};
            size_t len = sizeof(ImgMeta);
            if (nvs_get_blob(h, key, &sMeta[s], &len) != ESP_OK || len != sizeof(ImgMeta) ||
                sMeta[s].size > spPart[s]->size) {
                memset(&sMeta[s], 0, sizeof(ImgMeta));
            }
            sMeta[s].name[kImgNameMax - 1] = '\0';
        }
        int8_t v;
        if (nvs_get_i8(h, "cur", &v) == ESP_OK && v >= -1 && v < kImgSlots) sCurrent = v;
        if (nvs_get_i8(h, "last", &v) == ESP_OK && v >= -1 && v < kImgSlots) sLastUploaded = v;
        nvs_close(h);
    }
    for (int s = 0; s < kImgSlots; s++) {
        if (sMeta[s].state != IMG_EMPTY) {
            ESP_LOGI(kTag, "slot %d: %s, %s, %u bytes, crc %08x%s", s, sMeta[s].name,
                     Img_StateText(sMeta[s].state), (unsigned)sMeta[s].size, (unsigned)sMeta[s].crc,
                     s == sCurrent ? ", running" : "");
        }
    }
    return ESP_OK;
}

ImgMeta Img_Meta(int slot)
{
    ImgMeta m = {0};
    if (slot < 0 || slot >= kImgSlots) return m;
    xSemaphoreTake(sLock, portMAX_DELAY);
    m = sMeta[slot];
    xSemaphoreGive(sLock);
    return m;
}

int Img_Current(void) { return sCurrent; }
int Img_LastUploaded(void) { return sLastUploaded; }

int Img_RollbackSlot(void)
{
    int slot = -1;
    xSemaphoreTake(sLock, portMAX_DELAY);
    for (int s = 0; s < kImgSlots; s++) {
        if (s != sCurrent && sMeta[s].state == IMG_GOOD) slot = s;
    }
    xSemaphoreGive(sLock);
    return slot;
}

static bool FlushSector(void)
{
    if (sSectorIdx < 0) return true;
    const esp_partition_t* part = spPart[sUpSlot];
    const uint32_t at = (uint32_t)sSectorIdx * kSector;
    if (esp_partition_erase_range(part, at, kSector) != ESP_OK ||
        esp_partition_write(part, at, sSectorBuf, kSector) != ESP_OK) {
        ESP_LOGE(kTag, "flash write at 0x%06x failed", (unsigned)at);
        return false;
    }
    MarkSector(sSectorIdx);
    sSectorIdx = -1;
    return true;
}

static bool SwitchSector(int sector)
{
    if (!FlushSector()) return false;
    if (SectorWritten(sector)) {
        if (esp_partition_read(spPart[sUpSlot], (uint32_t)sector * kSector, sSectorBuf, kSector) != ESP_OK)
            return false;
    } else {
        memset(sSectorBuf, 0xFF, kSector);
    }
    sSectorIdx = sector;
    return true;
}

esp_err_t Img_BeginUpload(const char* name)
{
    xSemaphoreTake(sLock, portMAX_DELAY);
    int slot;
    if (sCurrent >= 0) {
        slot = 1 - sCurrent;  // keep the running image for the rollback
    } else if (sMeta[0].state == IMG_GOOD || sMeta[1].state == IMG_GOOD) {
        slot = (sMeta[0].state == IMG_GOOD) ? 1 : 0;
    } else {
        slot = (sMeta[0].seq <= sMeta[1].seq) ? 0 : 1;  // the older one
    }
    // Invalid until the upload completes, so a power cut leaves no stale metadata
    memset(&sMeta[slot], 0, sizeof(ImgMeta));
    if (sLastUploaded == slot) sLastUploaded = -1;
    SaveMetaLocked(slot);
    xSemaphoreGive(sLock);

    sUpSlot = slot;
    sUpOk = true;
    sSectorIdx = -1;
    memset(sWritten, 0, sizeof(sWritten));
    strlcpy(sMeta[slot].name, name ? name : "", kImgNameMax);  // kept until End
    ESP_LOGI(kTag, "upload \"%s\" into slot %d", sMeta[slot].name, slot);
    return ESP_OK;
}

bool Img_Write(void* ctx, uint32_t offset, const uint8_t* data, uint32_t len)
{
    (void)ctx;
    if (!sUpOk || sUpSlot < 0) return false;
    if (offset + len > spPart[sUpSlot]->size) {
        ESP_LOGE(kTag, "the image passes the %u KB slot", (unsigned)(spPart[sUpSlot]->size / 1024));
        sUpOk = false;
        return false;
    }
    while (len > 0) {
        const int sector = (int)(offset / kSector);
        if (sector != sSectorIdx && !SwitchSector(sector)) {
            sUpOk = false;
            return false;
        }
        const uint32_t in = offset % kSector;
        const uint32_t n = (len < kSector - in) ? len : kSector - in;
        memcpy(sSectorBuf + in, data, n);
        offset += n;
        data += n;
        len -= n;
    }
    return true;
}

esp_err_t Img_EndUpload(uint32_t imageEnd, int* slotOut)
{
    const int slot = sUpSlot;
    const esp_partition_t* part = spPart[slot];
    if (!sUpOk || !FlushSector()) {
        Img_AbortUpload();
        return ESP_FAIL;
    }
    const int sectors = (int)((imageEnd + kSector - 1) / kSector);
    for (int s = 0; s < sectors; s++) {
        if (!SectorWritten(s) && esp_partition_erase_range(part, (uint32_t)s * kSector, kSector) != ESP_OK) {
            Img_AbortUpload();
            return ESP_FAIL;
        }
    }

    ImgMeta m = {0};
    m.size = imageEnd;
    m.state = IMG_STAGED;
    strlcpy(m.name, sMeta[slot].name, kImgNameMax);
    uint8_t block[TEENSY_BLOCK_SIZE];
    for (uint32_t addr = 0; addr < imageEnd; addr += TEENSY_BLOCK_SIZE) {
        const uint32_t n = (imageEnd - addr < TEENSY_BLOCK_SIZE) ? imageEnd - addr : TEENSY_BLOCK_SIZE;
        memset(block, 0xFF, sizeof(block));
        if (esp_partition_read(part, addr, block, n) != ESP_OK) {
            Img_AbortUpload();
            return ESP_FAIL;
        }
        m.crc = Crc32_Update(m.crc, block, n);
        if (addr == 0 || !Img_BlockIsBlank(block)) m.blocks++;
    }

    xSemaphoreTake(sLock, portMAX_DELAY);
    m.seq = ((sMeta[0].seq > sMeta[1].seq) ? sMeta[0].seq : sMeta[1].seq) + 1;
    sMeta[slot] = m;
    sLastUploaded = slot;
    SaveMetaLocked(slot);
    xSemaphoreGive(sLock);

    ESP_LOGI(kTag, "slot %d: %u bytes, %u blocks, crc %08x", slot, (unsigned)m.size, (unsigned)m.blocks,
             (unsigned)m.crc);
    sUpSlot = -1;
    if (slotOut) *slotOut = slot;
    return ESP_OK;
}

void Img_AbortUpload(void)
{
    if (sUpSlot >= 0) {
        xSemaphoreTake(sLock, portMAX_DELAY);
        memset(&sMeta[sUpSlot], 0, sizeof(ImgMeta));
        xSemaphoreGive(sLock);
        ESP_LOGW(kTag, "upload into slot %d abandoned", sUpSlot);
    }
    sUpSlot = -1;
    sUpOk = false;
    sSectorIdx = -1;
}

esp_err_t Img_ReadBlock(int slot, uint32_t addr, uint8_t* block)
{
    memset(block, 0xFF, TEENSY_BLOCK_SIZE);
    const uint32_t size = sMeta[slot].size;
    if (addr >= size) return ESP_OK;
    const uint32_t n = (size - addr < TEENSY_BLOCK_SIZE) ? size - addr : TEENSY_BLOCK_SIZE;
    return esp_partition_read(spPart[slot], addr, block, n);
}

bool Img_BlockIsBlank(const uint8_t* block)
{
    for (uint32_t i = 0; i < TEENSY_BLOCK_SIZE; i++) {
        if (block[i] != 0xFF) return false;
    }
    return true;
}

esp_err_t Img_Verify(int slot)
{
    const ImgMeta m = Img_Meta(slot);
    if (m.state == IMG_EMPTY || m.size == 0) return ESP_ERR_NOT_FOUND;
    uint8_t buf[TEENSY_BLOCK_SIZE];
    uint32_t crc = 0;
    for (uint32_t addr = 0; addr < m.size; addr += sizeof(buf)) {
        const uint32_t n = (m.size - addr < sizeof(buf)) ? m.size - addr : sizeof(buf);
        if (esp_partition_read(spPart[slot], addr, buf, n) != ESP_OK) return ESP_FAIL;
        crc = Crc32_Update(crc, buf, n);
    }
    return (crc == m.crc) ? ESP_OK : ESP_ERR_INVALID_CRC;
}

void Img_SetState(int slot, ImgState state, int32_t fwVersion)
{
    xSemaphoreTake(sLock, portMAX_DELAY);
    sMeta[slot].state = (uint8_t)state;
    if (fwVersion != 0) sMeta[slot].fwVersion = fwVersion;
    SaveMetaLocked(slot);
    xSemaphoreGive(sLock);
}

void Img_SetCurrent(int slot)
{
    xSemaphoreTake(sLock, portMAX_DELAY);
    sCurrent = slot;
    SaveMetaLocked(slot >= 0 ? slot : 0);
    xSemaphoreGive(sLock);
}

const char* Img_StateText(uint8_t state)
{
    switch (state) {
    case IMG_STAGED: return "staged";
    case IMG_GOOD: return "good";
    case IMG_FAILED: return "failed";
    default: return "empty";
    }
}
