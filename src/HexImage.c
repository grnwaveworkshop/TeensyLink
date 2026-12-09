// HexImage - streaming Intel HEX parser and CRC-32. See HexImage.h.

#include "HexImage.h"

#include <string.h>

static int HexDigit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

// Two hex digits at s into a byte; -1 if either is not a hex digit.
static int HexByte(const char* s)
{
    const int hi = HexDigit(s[0]);
    const int lo = HexDigit(s[1]);
    if (hi < 0 || lo < 0) return -1;
    return (hi << 4) | lo;
}

static int ParseLine(HexParser* p, const char* line, uint32_t n)
{
    if (n == 0) return HEX_OK;  // blank line
    if (line[0] != ':' || n < 11) return HEX_ERR_SYNTAX;

    // ':' then bytes as pairs of hex digits: length, address (2), type, data, checksum
    uint8_t rec[4 + 255 + 1];
    const uint32_t pairs = (n - 1) / 2;
    if ((n - 1) % 2 != 0 || pairs > sizeof(rec)) return HEX_ERR_SYNTAX;
    uint8_t sum = 0;
    for (uint32_t i = 0; i < pairs; i++) {
        const int b = HexByte(&line[1 + 2 * i]);
        if (b < 0) return HEX_ERR_SYNTAX;
        rec[i] = (uint8_t)b;
        sum = (uint8_t)(sum + b);
    }
    const uint32_t len = rec[0];
    if (pairs != len + 5) return HEX_ERR_SYNTAX;
    if (sum != 0) return HEX_ERR_CHECKSUM;

    const uint32_t addr = ((uint32_t)rec[1] << 8) | rec[2];
    const uint8_t type = rec[3];
    const uint8_t* data = &rec[4];

    switch (type) {
    case 0x00: {  // data
        if (len == 0) return HEX_OK;
        const uint32_t offset = p->extAddr + addr;
        if (offset >= p->maxSize || len > p->maxSize - offset) return HEX_ERR_RANGE;
        if (!p->write(p->ctx, offset, data, len)) return HEX_ERR_WRITE;
        if (offset + len > p->imageEnd) p->imageEnd = offset + len;
        p->dataBytes += len;
        return HEX_OK;
    }
    case 0x01:  // end of file
        p->eofSeen = true;
        return HEX_OK;
    case 0x02:  // extended segment address
        if (len != 2) return HEX_ERR_RECORD;
        p->extAddr = (((uint32_t)data[0] << 8) | data[1]) << 4;
        return HEX_OK;
    case 0x04: {  // extended linear address
        if (len != 2) return HEX_ERR_RECORD;
        uint32_t ext = (((uint32_t)data[0] << 8) | data[1]) << 16;
        if (ext >= p->flashBase && ext - p->flashBase < p->maxSize) ext -= p->flashBase;
        p->extAddr = ext;
        return HEX_OK;
    }
    case 0x03:  // start segment address
    case 0x05:  // start linear address
        return HEX_OK;
    default:
        return HEX_ERR_RECORD;
    }
}

void Hex_Init(HexParser* p, uint32_t flashBase, uint32_t maxSize, HexWriteFn write, void* ctx)
{
    memset(p, 0, sizeof(*p));
    p->flashBase = flashBase;
    p->maxSize = maxSize;
    p->write = write;
    p->ctx = ctx;
}

int Hex_Feed(HexParser* p, const char* buf, size_t len)
{
    for (size_t i = 0; i < len && p->status == HEX_OK && !p->eofSeen; i++) {
        const char c = buf[i];
        if (c == '\n' || c == '\r') {
            if (p->lineLen > 0) {
                p->lineNo++;
                p->status = ParseLine(p, p->line, p->lineLen);
                p->lineLen = 0;
            }
        } else if (p->lineLen < kHexLineMax) {
            p->line[p->lineLen++] = c;
        } else {
            p->status = HEX_ERR_LINE;
        }
    }
    return p->status;
}

int Hex_Finish(HexParser* p)
{
    if (p->status == HEX_OK && !p->eofSeen && p->lineLen > 0) {
        p->lineNo++;
        p->status = ParseLine(p, p->line, p->lineLen);
        p->lineLen = 0;
    }
    if (p->status == HEX_OK && !p->eofSeen) p->status = HEX_ERR_NO_EOF;
    if (p->status == HEX_OK && p->dataBytes == 0) p->status = HEX_ERR_EMPTY;
    return p->status;
}

const char* Hex_StatusText(int status)
{
    switch (status) {
    case HEX_OK: return "ok";
    case HEX_ERR_SYNTAX: return "not an Intel HEX line";
    case HEX_ERR_CHECKSUM: return "line checksum wrong";
    case HEX_ERR_RANGE: return "data outside the Teensy's flash";
    case HEX_ERR_RECORD: return "unknown or malformed record";
    case HEX_ERR_LINE: return "line too long";
    case HEX_ERR_WRITE: return "could not store the image";
    case HEX_ERR_NO_EOF: return "no end-of-file record (file cut short?)";
    case HEX_ERR_EMPTY: return "no data in the file";
    default: return "unknown error";
    }
}

uint32_t Crc32_Update(uint32_t crc, const uint8_t* data, size_t len)
{
    static uint32_t sTable[256];
    static bool sTableReady = false;
    if (!sTableReady) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            sTable[i] = c;
        }
        sTableReady = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < len; i++) crc = sTable[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
