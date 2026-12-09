// HexImage - a streaming Intel HEX parser for Teensy 4.x images, and the CRC-32 the image
// store and tools/link.py share. Pure C (no ESP-IDF), tested by tools/test_hex_host.c.
//
// The rules follow PJRC's teensy_loader_cli (its parse_hex_line), written anew here: an address
// inside [flashBase, flashBase + maxSize) loses the FlexSPI base (0x60000000), every line's
// checksum is checked, and parsing stops at the end-of-file record.

#ifndef HEX_IMAGE_H
#define HEX_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum HexStatus {
    HEX_OK = 0,
    HEX_ERR_SYNTAX,     // not ':' and hex digits, or shorter than its length byte says
    HEX_ERR_CHECKSUM,   // a line's checksum is wrong
    HEX_ERR_RANGE,      // data outside [0, maxSize) once the flash base is removed
    HEX_ERR_RECORD,     // an unknown record type, or an address record of the wrong length
    HEX_ERR_LINE,       // a line longer than any valid record
    HEX_ERR_WRITE,      // the write callback refused the data
    HEX_ERR_NO_EOF,     // the input ended without an end-of-file record
    HEX_ERR_EMPTY,      // no data records
};

// Receives each data record: its offset in the image and its bytes. Returns false to abort.
typedef bool (*HexWriteFn)(void* ctx, uint32_t offset, const uint8_t* data, uint32_t len);

enum { kHexLineMax = 530 };  // ':' + 2 * (4 header bytes + 255 data + checksum) + slack

typedef struct {
    uint32_t flashBase;  // subtracted from extended addresses inside the flash window
    uint32_t maxSize;    // the image may not reach past this offset
    uint32_t extAddr;    // from the last type 02 / 04 record, flash base removed
    uint32_t imageEnd;   // highest data offset + 1
    uint32_t dataBytes;  // bytes in data records
    uint32_t lineNo;     // lines read, for the error message
    bool eofSeen;
    int status;          // HEX_OK or the first error; sticky
    uint16_t lineLen;
    char line[kHexLineMax];
    HexWriteFn write;
    void* ctx;
} HexParser;

void Hex_Init(HexParser* p, uint32_t flashBase, uint32_t maxSize, HexWriteFn write, void* ctx);

// Feeds any chunk of the file. Returns HEX_OK or the first error.
int Hex_Feed(HexParser* p, const char* buf, size_t len);

// Ends the input: parses a last line without a newline, then checks for the end-of-file record
// and for data. Returns HEX_OK or the first error.
int Hex_Finish(HexParser* p);

const char* Hex_StatusText(int status);

// zlib's CRC-32 (Python's zlib.crc32): start with 0, feed the result back for the next chunk.
uint32_t Crc32_Update(uint32_t crc, const uint8_t* data, size_t len);

#endif // HEX_IMAGE_H
