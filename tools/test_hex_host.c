// Host test of src/HexImage.c: the parser's rules, chunked input, the CRC, and (given a path) a
// real firmware.hex: its image size, CRC-32 and the blocks the flash writes, which
// `py tools/link.py info <hex>` must report the same.
//
//   gcc -std=c11 -O2 -Wall -Wextra -I../src test_hex_host.c ../src/HexImage.c -o build/test_hex
//   build/test_hex [path/to/firmware.hex]
//
// Each check prints PASS / FAIL; the exit code is the number of failures.

#include "HexImage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { kFlashBase = 0x60000000u, kCodeSize = 8126464u, kBlock = 1024u };

static int sFails;

static void Check(int ok, const char* what)
{
    printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) sFails++;
}

typedef struct {
    uint8_t* image;  // kCodeSize bytes, 0xFF where no data
    uint8_t* mask;   // 1 where a record wrote
} RamImage;

static bool RamWrite(void* ctx, uint32_t offset, const uint8_t* data, uint32_t len)
{
    RamImage* r = (RamImage*)ctx;
    memcpy(r->image + offset, data, len);
    memset(r->mask + offset, 1, len);
    return true;
}

static void RamReset(RamImage* r)
{
    memset(r->image, 0xFF, kCodeSize);
    memset(r->mask, 0, kCodeSize);
}

// Blocks teensy_loader_cli writes: the first always, then any with a non-0xFF byte.
static uint32_t CountBlocks(const RamImage* r, uint32_t end)
{
    uint32_t n = 0;
    for (uint32_t a = 0; a < end; a += kBlock) {
        int used = (a == 0);
        for (uint32_t i = 0; i < kBlock && !used && a + i < kCodeSize; i++)
            used = r->mask[a + i] && r->image[a + i] != 0xFF;
        n += used;
    }
    return n;
}

static int ParseString(RamImage* r, HexParser* p, const char* text, size_t chunk)
{
    RamReset(r);
    Hex_Init(p, kFlashBase, kCodeSize, RamWrite, r);
    const size_t n = strlen(text);
    for (size_t i = 0; i < n; i += chunk) {
        const size_t len = (n - i < chunk) ? n - i : chunk;
        if (Hex_Feed(p, text + i, len) != HEX_OK) break;
    }
    return Hex_Finish(p);
}

int main(int argc, char** argv)
{
    RamImage r = {malloc(kCodeSize), malloc(kCodeSize)};
    HexParser p;

    // Two data records at 0x60000000 and 0x60000400, behind an extended linear address record
    const char* good =
        ":0200000460009A\r\n"
        ":04000000DEADBEEFC4\r\n"
        ":0404000001020304EE\r\n"
        ":040000056000100087\r\n"
        ":00000001FF\r\n";

    Check(ParseString(&r, &p, good, 1 << 20) == HEX_OK, "valid file parses");
    Check(p.imageEnd == 0x404, "image end = last data offset + length (flash base removed)");
    Check(r.image[0] == 0xDE && r.image[3] == 0xEF && r.image[0x400] == 0x01,
          "data lands at the offsets less 0x60000000");
    Check(CountBlocks(&r, p.imageEnd) == 2, "two blocks to write");

    Check(ParseString(&r, &p, good, 1) == HEX_OK && p.imageEnd == 0x404,
          "the same file fed one byte at a time");
    Check(ParseString(&r, &p, good, 7) == HEX_OK && p.imageEnd == 0x404,
          "the same file fed in 7-byte chunks");

    const char* lfOnly = ":0200000460009A\n:04000000DEADBEEFC4\n:00000001FF";
    Check(ParseString(&r, &p, lfOnly, 64) == HEX_OK, "LF line ends and no newline after EOF");

    const char* badSum = ":0200000460009A\n:04000000DEADBEEFC5\n:00000001FF\n";
    Check(ParseString(&r, &p, badSum, 64) == HEX_ERR_CHECKSUM && p.lineNo == 2,
          "a wrong checksum is rejected at its line");

    const char* noEof = ":0200000460009A\n:04000000DEADBEEFC4\n";
    Check(ParseString(&r, &p, noEof, 64) == HEX_ERR_NO_EOF, "a file cut short is rejected");

    const char* ram = ":020000042000DA\n:04000000DEADBEEFC4\n:00000001FF\n";
    Check(ParseString(&r, &p, ram, 64) == HEX_ERR_RANGE, "data outside the flash window is rejected");

    const char* junk = ":0400000Z0102030400\n:00000001FF\n";
    Check(ParseString(&r, &p, junk, 64) == HEX_ERR_SYNTAX, "a non-hex digit is rejected");

    const char* shortLine = ":04000000DEADBE\n:00000001FF\n";
    Check(ParseString(&r, &p, shortLine, 64) == HEX_ERR_SYNTAX, "a line shorter than its length byte");

    const char* afterEof = ":0200000460009A\n:04000000DEADBEEFC4\n:00000001FF\ngarbage\n";
    Check(ParseString(&r, &p, afterEof, 64) == HEX_OK, "text after the EOF record is ignored");

    Check(ParseString(&r, &p, ":00000001FF\n", 64) == HEX_ERR_EMPTY, "a file with no data");

    const uint8_t check[] = "123456789";
    Check(Crc32_Update(0, check, 9) == 0xCBF43926u, "CRC-32 check value");
    Check(Crc32_Update(Crc32_Update(0, check, 4), check + 4, 5) == 0xCBF43926u, "CRC-32 in two parts");

    if (argc > 1) {
        FILE* f = fopen(argv[1], "rb");
        Check(f != NULL, "open the hex file");
        if (f) {
            RamReset(&r);
            Hex_Init(&p, kFlashBase, kCodeSize, RamWrite, &r);
            char buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), f)) > 0) Hex_Feed(&p, buf, n);
            fclose(f);
            const int st = Hex_Finish(&p);
            printf("      %s: %s, line %u\n", argv[1], Hex_StatusText(st), (unsigned)p.lineNo);
            Check(st == HEX_OK, "the firmware hex parses");
            const uint32_t crc = Crc32_Update(0, r.image, p.imageEnd);
            printf("      size %u, crc32 %08x, blocks %u\n", (unsigned)p.imageEnd, (unsigned)crc,
                   (unsigned)CountBlocks(&r, p.imageEnd));
        }
    }

    printf("%d failure(s)\n", sFails);
    free(r.image);
    free(r.mask);
    return sFails;
}
