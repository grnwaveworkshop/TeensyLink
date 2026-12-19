// LinkLog - the log ring for /api/log. See LinkLog.h.

#include "LinkLog.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_cpu_utils.h"
#include "esp_debug_helpers.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_private/panic_internal.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "xtensa_context.h"

enum { kRingSize = 8192, kLineMax = 256 };
static const uint32_t kKeptMagic = 0x4b4c4f47;  // the ring's fields hold a log, not power-on noise
static const uint32_t kCrashMagic = 0x43525348;

// A crash's details, written by the panic handler (the UART gets the full report, but the page is
// often the only view): read back and logged at the next start, then cleared.
enum { kCrashDepth = 12, kCrashText = 48, kTaskName = 16 };
typedef struct {
    uint32_t magic;  // kCrashMagic once the rest is written
    uint32_t core;
    uint32_t exccause;
    uint32_t excvaddr;
    uint32_t depth;
    uint32_t pc[kCrashDepth];      // the backtrace, the crashing instruction first
    char reason[kCrashText];       // the panic's reason ("LoadProhibited", "abort() was called", ...)
    char details[kCrashText];      // abort()'s details, such as "task_wdt"
    char task[2][kTaskName];       // the task running on each core
} CrashNote;
static __NOINIT_ATTR CrashNote sCrash;

static void IRAM_ATTR CopyText(char* out, const char* in, int size)
{
    int i = 0;
    for (; in && in[i] && i < size - 1; i++) out[i] = in[i];
    out[i] = '\0';
}

// The linker sends the panic handler's call here first (-Wl,--wrap=esp_panic_handler, CMakeLists).
void __real_esp_panic_handler(panic_info_t* info);
void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t* info)
{
    sCrash.magic = 0;
    sCrash.core = (uint32_t)info->core;
    sCrash.depth = 0;
    sCrash.exccause = 0;
    sCrash.excvaddr = 0;
    CopyText(sCrash.reason, info->reason, kCrashText);
    CopyText(sCrash.details, g_panic_abort ? g_panic_abort_details : NULL, kCrashText);
    for (int c = 0; c < 2 && c < portNUM_PROCESSORS; c++) {
        TaskHandle_t t = xTaskGetCurrentTaskHandleForCore(c);
        CopyText(sCrash.task[c], t ? pcTaskGetName(t) : "-", kTaskName);
    }
    const XtExcFrame* f = (const XtExcFrame*)info->frame;
    if (f) {
        sCrash.exccause = f->exccause;
        sCrash.excvaddr = f->excvaddr;
        esp_backtrace_frame_t fr = {.pc = f->pc, .sp = f->a1, .next_pc = f->a0, .exc_frame = f};
        sCrash.pc[sCrash.depth++] = esp_cpu_process_stack_pc(fr.pc);
        bool ok = esp_stack_ptr_is_sane(fr.sp);
        while (ok && sCrash.depth < kCrashDepth && fr.next_pc != 0) {
            ok = esp_backtrace_get_next_frame(&fr);
            sCrash.pc[sCrash.depth++] = esp_cpu_process_stack_pc(fr.pc);
        }
    }
    sCrash.magic = kCrashMagic;
    __real_esp_panic_handler(info);
}

// After a crash: one line with what the panic handler kept. addr2line on the build's firmware.elf
// turns the addresses into functions and lines.
static void LogCrash(void)
{
    if (sCrash.magic != kCrashMagic || sCrash.depth > kCrashDepth) return;
    sCrash.reason[kCrashText - 1] = sCrash.details[kCrashText - 1] = '\0';
    sCrash.task[0][kTaskName - 1] = sCrash.task[1][kTaskName - 1] = '\0';
    char bt[kCrashDepth * 11 + 1] = "";
    int n = 0;
    for (uint32_t i = 0; i < sCrash.depth && n < (int)sizeof(bt) - 11; i++) {
        n += snprintf(bt + n, sizeof(bt) - n, " 0x%08lx", (unsigned long)sCrash.pc[i]);
    }
    ESP_LOGE("crash", "on core %lu (core 0: %s, core 1: %s): %s%s%s; EXCCAUSE %lu, EXCVADDR 0x%08lx",
             (unsigned long)sCrash.core, sCrash.task[0], sCrash.task[1], sCrash.reason, sCrash.details[0] ? ": " : "",
             sCrash.details, (unsigned long)sCrash.exccause, (unsigned long)sCrash.excvaddr);
    ESP_LOGE("crash", "backtrace:%s", bt);
}

// Not cleared at start-up: a restart (software, panic, watchdog, brownout) keeps the log of the
// run before it. A power-on fills RAM with noise, so Log_Init checks before keeping anything.
static __NOINIT_ATTR char sRing[kRingSize];
static __NOINIT_ATTR uint32_t sHead;     // next write position
static __NOINIT_ATTR uint32_t sWrapped;  // 1 once the ring has gone round
static __NOINIT_ATTR uint32_t sMagic;    // kKeptMagic, or the ring is empty
static portMUX_TYPE sLock = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t sUartVprintf;

static void Append(const char* s, int n)
{
    portENTER_CRITICAL(&sLock);
    for (int i = 0; i < n; i++) {
        const char c = s[i];
        if (c == '\033') continue;  // colour codes: a terminal's, not the web page's
        sRing[sHead] = c;
        sHead = (sHead + 1) % kRingSize;
        if (sHead == 0) sWrapped = 1;
    }
    portEXIT_CRITICAL(&sLock);
}

static int LogVprintf(const char* fmt, va_list args)
{
    char line[kLineMax];
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);
    if (n > (int)sizeof(line) - 1) n = sizeof(line) - 1;
    if (n > 0) Append(line, n);
    return sUartVprintf(fmt, args);
}

const char* Log_ResetText(void)
{
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON: return "power-on";
        case ESP_RST_EXT: return "reset pin";
        case ESP_RST_SW: return "restart";
        case ESP_RST_PANIC: return "crash";
        case ESP_RST_INT_WDT: return "interrupt watchdog";
        case ESP_RST_TASK_WDT: return "task watchdog";
        case ESP_RST_WDT: return "watchdog";
        case ESP_RST_DEEPSLEEP: return "deep sleep";
        case ESP_RST_BROWNOUT: return "brownout";
        case ESP_RST_SDIO: return "SDIO";
        case ESP_RST_USB: return "USB";
        case ESP_RST_JTAG: return "JTAG";
        case ESP_RST_EFUSE: return "eFuse";
        case ESP_RST_PWR_GLITCH: return "power glitch";
        case ESP_RST_CPU_LOCKUP: return "CPU lockup";
        default: return "unknown";
    }
}

void Log_Init(void)
{
    const esp_reset_reason_t why = esp_reset_reason();
    const bool kept = sMagic == kKeptMagic && sHead < kRingSize && sWrapped <= 1 && why != ESP_RST_POWERON &&
                      why != ESP_RST_UNKNOWN;
    if (kept) {
        // A crash can leave a half-written byte or two: nothing but text goes on the page
        for (int i = 0; i < kRingSize; i++) {
            const unsigned char c = (unsigned char)sRing[i];
            if ((c < 0x20 && c != '\n' && c != '\t') || c == 0x7f) sRing[i] = '?';
        }
    } else {
        sHead = 0;
        sWrapped = 0;
    }
    sMagic = kKeptMagic;
    sUartVprintf = esp_log_set_vprintf(LogVprintf);
    if (kept) {
        char line[96];
        const int n = snprintf(line, sizeof(line), "\n--- %s: the lines above are from before it ---\n",
                               Log_ResetText());
        Append(line, n);
    }
    if (why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT || why == ESP_RST_WDT) LogCrash();
    sCrash.magic = 0;
}

size_t Log_Read(char* out, size_t outSize)
{
    if (outSize == 0) return 0;
    size_t n = 0;
    portENTER_CRITICAL(&sLock);
    const size_t start = sWrapped ? sHead : 0;
    const size_t avail = sWrapped ? kRingSize : sHead;
    const size_t skip = (avail > outSize - 1) ? avail - (outSize - 1) : 0;  // keep the newest
    for (size_t i = skip; i < avail; i++) out[n++] = sRing[(start + i) % kRingSize];
    portEXIT_CRITICAL(&sLock);
    out[n] = '\0';
    return n;
}
