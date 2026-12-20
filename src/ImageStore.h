// ImageStore - two slots in the ESP32's flash for Teensy images (partitions teensy0 and
// teensy1), each with its metadata in NVS. An upload goes to the slot the Teensy is not running,
// so the slot it runs stays for the rollback (docs/ARCHITECTURE.md, "How a flash works").

#ifndef IMAGE_STORE_H
#define IMAGE_STORE_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

enum { kImgSlots = 2, kImgNameMax = 48 };

typedef enum {
    IMG_EMPTY = 0,
    IMG_STAGED,  // uploaded, not yet run
    IMG_GOOD,    // came back after it was flashed
    IMG_FAILED,  // did not come back after it was flashed
} ImgState;

typedef struct {
    uint32_t size;      // image bytes from offset 0 (the highest data offset + 1)
    uint32_t crc;       // CRC-32 of [0, size), as tools/link.py computes it
    uint32_t blocks;    // 1024-byte blocks the flash writes (the first, then non-blank ones)
    uint32_t seq;       // upload number, to tell the newer slot
    int32_t fwVersion;  // the <KP> reply after it ran; 0 when not known
    uint8_t state;      // ImgState
    char name[kImgNameMax];
} ImgMeta;

esp_err_t Img_Init(void);

// A copy of slot's metadata.
ImgMeta Img_Meta(int slot);

// The slot the Teensy runs, or -1 when not known (nothing flashed from here yet).
int Img_Current(void);

// A GOOD slot other than the current one, or -1.
int Img_RollbackSlot(void);

// The slot the last upload went to, or -1.
int Img_LastUploaded(void);

// An upload: Begin, then Write for each data record (in any order), then End or Abort.
esp_err_t Img_BeginUpload(const char* name);
bool Img_Write(void* ctx, uint32_t offset, const uint8_t* data, uint32_t len);  // a HexWriteFn
esp_err_t Img_EndUpload(uint32_t imageEnd, int* slotOut);
void Img_AbortUpload(void);

// One block at addr (a multiple of 1024) of slot; 0xFF past the image's size.
esp_err_t Img_ReadBlock(int slot, uint32_t addr, uint8_t* block);

// True if a block (all 0xFF) can be skipped: the flash's first write erases the chip.
bool Img_BlockIsBlank(const uint8_t* block);

// Recomputes the slot's CRC and compares it with its metadata.
esp_err_t Img_Verify(int slot);

void Img_SetState(int slot, ImgState state, int32_t fwVersion);
void Img_SetCurrent(int slot);

const char* Img_StateText(uint8_t state);

#endif // IMAGE_STORE_H
