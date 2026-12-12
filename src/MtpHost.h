// MtpHost - reads and writes the Teensy's SD card through its MTP responder (MTP_Teensy on
// interface 2 of USB_MTPDISK_SERIAL).
//
// MtpHost_Open asks the firmware for its MTP file mode (<KM1>): it closes its own files and
// exposes the card, or refuses when busy. MtpHost_Close leaves it (<KM0>).
// In between, the card's files are listed, read, written and deleted (MTP 1.1 GetObjectHandles,
// GetObjectInfo, GetObject, SendObjectInfo, SendObject, DeleteObject). One caller at a time; the
// calls block.

#ifndef MTP_HOST_H
#define MTP_HOST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

enum { kMtpRoot = 0xFFFFFFFFu };

typedef struct {
    uint32_t handle;
    uint32_t size;      // bytes; 0 for a folder
    bool isDir;
    char name[64];      // ASCII; other characters as '?'
    char modified[16];  // "YYYYMMDDThhmmss", or "" when the card has none
} MtpEntry;

// What a file's bytes come to: its size, CRC-32 (zlib's) and SHA-256. A file that ends with its
// own CRC-32 always has the CRC 2144df1c (the CRC residue): compare SHA-256s.
typedef struct {
    uint32_t bytes;
    uint32_t crc;
    uint8_t sha256[32];
} MtpDigest;

// Called once per entry; false stops the listing.
typedef bool (*MtpEntryFn)(void* ctx, const MtpEntry* entry);

// Called with each piece of a file, in order; false stops passing data (the rest is drained).
typedef bool (*MtpDataFn)(void* ctx, const uint8_t* data, size_t len);

void MtpHost_Init(void);

// <KM1>, an MTP session and the card's storage. *why gets a reason on failure.
esp_err_t MtpHost_Open(const char** why);

// The session closed and <KM0>; the firmware has its card back.
esp_err_t MtpHost_Close(const char** why);

bool MtpHost_IsOpen(void);

// Open, and the card is MTP store 0: the first file mode since the Teensy booted. Writes and
// deletes are refused otherwise (MtpHost.c says why); a reboot of the Teensy clears it.
bool MtpHost_Fresh(void);
extern const char* const kMtpNotFresh;  // the reason given

// Lists a folder (kMtpRoot for the card's top level). Returns the count, or -1.
int MtpHost_List(uint32_t parent, MtpEntryFn fn, void* ctx);

// Reads a file, passing it to fn in pieces. *bytes gets the count passed.
esp_err_t MtpHost_Read(uint32_t handle, MtpDataFn fn, void* ctx, uint32_t* bytes);

// For MtpHost_Read's fn, to slow USB down: the size of the USB transfers asked for next (0: the
// full kUsbMtpInMax). A small piece plus fn's own pause, kept under the Teensy's 50 ms, is a low
// rate. Each MtpHost_Read starts at the full size.
void MtpHost_SetReadPiece(size_t bytes);

// Looks up one entry by handle.
esp_err_t MtpHost_Info(uint32_t handle, MtpEntry* entry);

// Looks up an entry by path ("/data", "/data/run1.csv"; "" or "/" is the top, a
// folder with handle kMtpRoot). Names compare ignoring case, as FAT does. Lists each folder on the
// way: about 13 ms per entry in it.
esp_err_t MtpHost_Lookup(const char* path, MtpEntry* entry);

// Writes len bytes as dir/name: the folders in dir are found or made, a file of that name (in any
// case) is replaced, then the file is read back and compared. modified is "YYYYMMDDThhmmss", or ""
// for the Teensy's clock. data stays in memory throughout: MTP_Teensy gives up on a file when a
// packet is over 100 ms late. *entry and *digest (either may be NULL) get the new file and what
// was written.
esp_err_t MtpHost_Put(const char* dir, const char* name, const uint8_t* data, uint32_t len, const char* modified,
                      MtpEntry* entry, MtpDigest* digest, const char** why);

// Deletes a file (not a folder).
esp_err_t MtpHost_Delete(uint32_t handle);

// Reads a file over USB and works out its digest, without sending it anywhere.
esp_err_t MtpHost_Digest(uint32_t handle, MtpDigest* digest);

#endif // MTP_HOST_H
