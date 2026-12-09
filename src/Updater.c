// Updater - the flash sequence and the rollback. See Updater.h.

#include "Updater.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "ImageStore.h"
#include "LinkConfig.h"
#include "TeensyProbe.h"
#include "UsbLink.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

static const char* kTag = "upd";

enum {
    kKtTimeoutMs = 1500,           // <KT> before a flash: the loop answers within a pass
    kBootloaderWaitMs = 3000,      // HalfKay appears ~0.5-1 s after the request or the pulse
    kButtonWaitMs = 30000,         // last resort: a hand on the button
    kSlowBlocks = 5,               // teensy_loader_cli: the first 5 writes may take the erase
    kFirstBlocksTimeoutMs = 45000,
    kBlockTimeoutMs = 2000,        // teensy_loader_cli allows 0.5 s; the margin costs nothing
    kSerialBackMs = 15000,         // boot to the USB serial enumerating
    kKpTimeoutMs = 20000,          // a sketch's setup() (sensors, SD, config) before loop() answers
    kBootAttempts = 3,             // boot commands while the bootloader stays on the bus
    kBootWriteMs = 500,            // teensy_loader_cli retries the boot command for 0.5 s
    kBootLeaveMs = 1500,           // the bootloader drops off the bus ~0.1 s after it takes it
    kReportSize = 64 + TEENSY_BLOCK_SIZE,
};

static QueueHandle_t sJobs;
static SemaphoreHandle_t sStatusLock;
static UpdStatus sStatus;
static int64_t sStartUs;
static char sReason[96];
static uint8_t sReport[kReportSize];

// The bootloader erases the flash once per session, at its first write. A second image written into
// the same session lands on the first one's bits and is corrupt: on 2026-12-08 the rollback wrote
// v0.7.33 over v0.7.36 that way after a boot command was not taken (v0.3.1). sUsedSession is the
// number (Usb_HalfKaySession) of a session that may have taken an image, 0 for none. It starts at 1:
// a bootloader found when the module starts (after an OTA or reboot-link) may be one the last run
// wrote into, so it counts as used until the firmware is seen running.
static uint32_t sUsedSession = 1;

static void SetPhase(const char* phase, const char* fmt, ...)
{
    xSemaphoreTake(sStatusLock, portMAX_DELAY);
    strlcpy(sStatus.phase, phase, sizeof(sStatus.phase));
    va_list args;
    va_start(args, fmt);
    vsnprintf(sStatus.message, sizeof(sStatus.message), fmt, args);
    va_end(args);
    ESP_LOGI(kTag, "%s: %s", sStatus.phase, sStatus.message);
    xSemaphoreGive(sStatusLock);
}

// Records why the job failed; the rollback keeps it for the final message.
static bool Fail(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vsnprintf(sReason, sizeof(sReason), fmt, args);
    va_end(args);
    ESP_LOGW(kTag, "%s", sReason);
    return false;
}

static void Finish(bool ok, const char* fmt, ...)
{
    xSemaphoreTake(sStatusLock, portMAX_DELAY);
    sStatus.busy = false;
    sStatus.lastOk = ok;
    sStatus.elapsedMs = (uint32_t)((esp_timer_get_time() - sStartUs) / 1000);
    strlcpy(sStatus.phase, "idle", sizeof(sStatus.phase));
    va_list args;
    va_start(args, fmt);
    vsnprintf(sStatus.message, sizeof(sStatus.message), fmt, args);
    va_end(args);
    if (ok) {
        ESP_LOGI(kTag, "done: %s", sStatus.message);
    } else {
        ESP_LOGE(kTag, "failed: %s", sStatus.message);
    }
    xSemaphoreGive(sStatusLock);
}

esp_err_t Updater_ProgramPulse(void)
{
#if PIN_TEENSY_PROGRAM >= 0
    gpio_set_level(PIN_TEENSY_PROGRAM, 0);
    vTaskDelay(pdMS_TO_TICKS(kProgramPulseMs));
    gpio_set_level(PIN_TEENSY_PROGRAM, 1);
    return ESP_OK;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

// Asks the running firmware for its state. False refuses the job. *answered: it replied.
static bool CheckFirmware(bool force, bool* answered)
{
    *answered = false;
    const TeensyState st = Usb_State();
    if (st == TEENSY_HALFKAY) return true;  // already in the bootloader: nothing runs
    if (st == TEENSY_NONE) {
        if (force) return true;
        return Fail("refused: no Teensy on the USB port (force to try the PROGRAM pulse)");
    }
    SetPhase("checking", "asking <KT>");
    char frame[64];
    if (!Probe_Query("<KT>", "<KT,", frame, sizeof(frame), kKtTimeoutMs, 500)) {
        if (force) return true;
        return Fail("refused: no <KT> reply (a sketch without <K...>, or a console view open); force to flash anyway");
    }
    *answered = true;
    const int32_t state = Probe_Field(frame, 1, -1);  // <KT,ms,state,mask,...>: 1 LOOP-ON, 2 ARMED
    if ((state == 1 || state == 2) && !force) {
        return Fail("refused: the firmware says it is %s (<KT>); stop it first, or force",
                    state == 2 ? "ARMED" : "LOOP-ON");
    }
    return true;
}

static void MarkSessionUsed(void)
{
    sUsedSession = Usb_HalfKaySession();
}

// The bootloader left the bus, or the firmware runs: the session is over.
static void NoteSessionOver(void)
{
    sUsedSession = 0;
}

static bool InFreshHalfKay(void)
{
    return Usb_State() == TEENSY_HALFKAY && Usb_HalfKaySession() != sUsedSession;
}

static bool WaitFreshHalfKay(uint32_t timeoutMs)
{
    const int64_t endUs = esp_timer_get_time() + (int64_t)timeoutMs * 1000;
    while (!InFreshHalfKay()) {
        if (esp_timer_get_time() >= endUs) return false;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return true;
}

// Ends in a bootloader session that has not taken an image yet. One that has (a boot command not
// taken) needs a PROGRAM pulse or the button: the bootloader restarts and erases again.
static bool EnterBootloader(void)
{
    if (Usb_State() == TEENSY_SERIAL) NoteSessionOver();
    if (InFreshHalfKay()) return true;
    if (Usb_State() == TEENSY_HALFKAY) {
        ESP_LOGW(kTag, "this bootloader session has taken an image already; it needs a fresh one");
    }
    if (Usb_State() == TEENSY_SERIAL) {
        SetPhase("bootloader", "134-baud reboot request");
        if (Usb_RequestBootloader() == ESP_OK && WaitFreshHalfKay(kBootloaderWaitMs)) return true;
        ESP_LOGW(kTag, "no bootloader after the 134-baud request");
    }
#if PIN_TEENSY_PROGRAM >= 0
    for (int i = 1; i <= 2; i++) {
        SetPhase("bootloader", "PROGRAM pulse %d", i);
        Updater_ProgramPulse();
        if (WaitFreshHalfKay(kBootloaderWaitMs)) return true;
    }
#endif
    SetPhase("bootloader", "press the Teensy's button (waiting %d s)", kButtonWaitMs / 1000);
    if (WaitFreshHalfKay(kButtonWaitMs)) return true;
    if (Usb_State() == TEENSY_HALFKAY) {
        return Fail("the bootloader took an image this session already: press the Teensy's button for a fresh one");
    }
    return Fail("the bootloader did not appear");
}

// teensy_loader_cli's teensy_write: retry every 10 ms until the time is up.
static bool WriteReport(uint32_t timeoutMs)
{
    const int64_t endUs = esp_timer_get_time() + (int64_t)timeoutMs * 1000;
    for (;;) {
        const int64_t leftUs = endUs - esp_timer_get_time();
        if (leftUs <= 0) return false;
        if (Usb_State() == TEENSY_HALFKAY &&
            Usb_HalfKayWrite(sReport, kReportSize, (uint32_t)(leftUs / 1000) + 1) == ESP_OK) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static bool WriteImage(int slot)
{
    const ImgMeta m = Img_Meta(slot);
    sStatus.slot = slot;
    sStatus.blocksTotal = m.blocks;
    sStatus.blocksDone = 0;
    SetPhase("writing", "%s: %u blocks", m.name, (unsigned)m.blocks);
    MarkSessionUsed();  // before the first block: the erase starts there
    uint32_t written = 0;
    for (uint32_t addr = 0; addr < m.size; addr += TEENSY_BLOCK_SIZE) {
        uint8_t* block = sReport + 64;
        if (Img_ReadBlock(slot, addr, block) != ESP_OK) return Fail("slot %d could not be read", slot);
        if (addr > 0 && Img_BlockIsBlank(block)) continue;
        memset(sReport, 0, 64);
        sReport[0] = addr & 0xFF;
        sReport[1] = (addr >> 8) & 0xFF;
        sReport[2] = (addr >> 16) & 0xFF;
        if (!WriteReport(written < kSlowBlocks ? kFirstBlocksTimeoutMs : kBlockTimeoutMs)) {
            return Fail("the bootloader did not take the block at 0x%06x", (unsigned)addr);
        }
        sStatus.blocksDone = ++written;
    }
    return true;
}

// Address 0xFFFFFF: the bootloader runs the new image and drops off the bus. Retried for 0.5 s as
// teensy_loader_cli does, then sent again while the bootloader stays: an unchecked boot command
// was once not taken, twice, and the Teensy stayed in its bootloader (v0.3.1).
static bool BootTeensy(void)
{
    for (int attempt = 1; attempt <= kBootAttempts; attempt++) {
        memset(sReport, 0, sizeof(sReport));
        sReport[0] = sReport[1] = sReport[2] = 0xFF;
        (void)WriteReport(kBootWriteMs);  // the board resets, so a failed transfer is normal
        const int64_t endUs = esp_timer_get_time() + (int64_t)kBootLeaveMs * 1000;
        while (Usb_State() == TEENSY_HALFKAY && esp_timer_get_time() < endUs) vTaskDelay(pdMS_TO_TICKS(20));
        if (Usb_State() != TEENSY_HALFKAY) {
            NoteSessionOver();
            return true;
        }
        ESP_LOGW(kTag, "boot command %d: the bootloader is still on the bus", attempt);
    }
    return Fail("the Teensy stayed in its bootloader after %d boot commands", kBootAttempts);
}

static bool WaitForFirmware(UpdCheck check, int32_t* fwVersion)
{
    *fwVersion = 0;
    SetPhase("booting", "waiting for the USB serial");
    if (!Usb_WaitState(TEENSY_SERIAL, kSerialBackMs)) {
        return Fail("the USB serial did not come back within %d s", kSerialBackMs / 1000);
    }
    if (check != UPD_CHECK_KP) return true;
    SetPhase("verifying", "asking <KP>");
    char frame[32];
    if (!Probe_Query("<KP>", "<KP,", frame, sizeof(frame), kKpTimeoutMs, 1000)) {
        return Fail("no <KP> reply within %d s", kKpTimeoutMs / 1000);
    }
    *fwVersion = Probe_Field(frame, 0, 0);
    return true;
}

static int GoodSlotOtherThan(int slot)
{
    for (int s = 0; s < kImgSlots; s++) {
        if (s != slot && Img_Meta(s).state == IMG_GOOD) return s;
    }
    return -1;
}

static UpdCheck CheckFor(int slot)
{
    return Img_Meta(slot).fwVersion != 0 ? UPD_CHECK_KP : UPD_CHECK_SERIAL;
}

// Writes slot and boots it. On success marks it GOOD and current.
static bool FlashSlot(int slot, UpdCheck check, int32_t* fwVersion)
{
    if (!EnterBootloader() || !WriteImage(slot) || !BootTeensy()) return false;
    if (!WaitForFirmware(check, fwVersion)) return false;
    Img_SetState(slot, IMG_GOOD, *fwVersion);
    Img_SetCurrent(slot);
    return true;
}

static void RunFlash(int slot, bool force, UpdCheck check)
{
    const ImgMeta m = Img_Meta(slot);
    if (m.state == IMG_EMPTY) {
        Finish(false, "slot %d is empty: upload an image first", slot);
        return;
    }
    SetPhase("checking", "slot %d (%s): CRC", slot, m.name);
    if (Img_Verify(slot) != ESP_OK) {
        Finish(false, "slot %d's CRC does not match its upload: upload again", slot);
        return;
    }
    bool answered;
    if (!CheckFirmware(force, &answered)) {
        Finish(false, "%s", sReason);
        return;
    }
    if (check == UPD_CHECK_AUTO) check = answered ? UPD_CHECK_KP : UPD_CHECK_SERIAL;

    int32_t ver = 0;
    if (FlashSlot(slot, check, &ver)) {
        const float s = (float)(esp_timer_get_time() - sStartUs) / 1e6f;
        if (ver) {
            Finish(true, "%s runs, <KP> %ld (%.1f s)", m.name, (long)ver, s);
        } else {
            Finish(true, "%s runs (%.1f s)", m.name, s);
        }
        return;
    }

    char reason[sizeof(sReason)];
    strlcpy(reason, sReason, sizeof(reason));
    Img_SetState(slot, IMG_FAILED, 0);
    Img_SetCurrent(-1);
    const int back = GoodSlotOtherThan(slot);
    if (back < 0) {
        Finish(false, "%s: %s; no previous image to roll back to", m.name, reason);
        return;
    }
    const ImgMeta b = Img_Meta(back);
    SetPhase("rollback", "%s failed (%s); writing %s", m.name, reason, b.name);
    if (FlashSlot(back, CheckFor(back), &ver)) {
        Finish(false, "%s failed (%s); rolled back to %s", m.name, reason, b.name);
    } else {
        Finish(false, "%s failed (%s); the rollback to %s failed too (%s)", m.name, reason, b.name, sReason);
    }
}

static void RunJob(const UpdJob* job)
{
    sReason[0] = '\0';
    switch (job->type) {
    case UPD_JOB_FLASH:
        RunFlash(job->slot, job->force, job->check);
        break;
    case UPD_JOB_ROLLBACK: {
        const int back = GoodSlotOtherThan(Img_Current());
        if (back < 0) {
            Finish(false, "no previous good image");
        } else {
            sStatus.slot = back;
            RunFlash(back, job->force, job->check == UPD_CHECK_AUTO ? CheckFor(back) : job->check);
        }
        break;
    }
    case UPD_JOB_BOOTLOADER: {
        bool answered;
        if (CheckFirmware(job->force, &answered) && EnterBootloader()) {
            Finish(true, "the Teensy is in its bootloader");
        } else {
            Finish(false, "%s", sReason);
        }
        break;
    }
    case UPD_JOB_RESTART: {
        bool answered;
        int32_t ver = 0;
        // Already in the bootloader: boot what is there, used session or not
        const bool inBootloader = Usb_State() == TEENSY_HALFKAY;
        if (CheckFirmware(job->force, &answered) && (inBootloader || EnterBootloader()) && BootTeensy()) {
            if (WaitForFirmware(UPD_CHECK_SERIAL, &ver)) {
                Finish(true, "the Teensy restarted");
                break;
            }
        }
        Finish(false, "%s", sReason);
        break;
    }
    }
}

static void UpdaterTask(void* arg)
{
    (void)arg;
    UpdJob job;
    for (;;) {
        if (xQueueReceive(sJobs, &job, portMAX_DELAY) == pdTRUE) RunJob(&job);
    }
}

esp_err_t Updater_Start(void)
{
#if PIN_TEENSY_PROGRAM >= 0
    // Released (high-impedance) before the pin becomes an output, so it never pulls low here
    gpio_set_level(PIN_TEENSY_PROGRAM, 1);
    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_TEENSY_PROGRAM,
        .mode = GPIO_MODE_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
    gpio_set_level(PIN_TEENSY_PROGRAM, 1);
#endif
    sStatusLock = xSemaphoreCreateMutex();
    sJobs = xQueueCreate(1, sizeof(UpdJob));
    strlcpy(sStatus.phase, "idle", sizeof(sStatus.phase));
    sStatus.slot = -1;
    if (xTaskCreate(UpdaterTask, "updater", 4096, NULL, 4, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    return ESP_OK;
}

esp_err_t Updater_Submit(const UpdJob* job)
{
    xSemaphoreTake(sStatusLock, portMAX_DELAY);
    if (sStatus.busy) {
        xSemaphoreGive(sStatusLock);
        return ESP_ERR_INVALID_STATE;
    }
    sStatus.busy = true;
    sStatus.job = job->type;
    sStatus.slot = job->slot;
    sStatus.blocksDone = 0;
    sStatus.blocksTotal = 0;
    sStatus.elapsedMs = 0;
    strlcpy(sStatus.phase, "queued", sizeof(sStatus.phase));
    sStatus.message[0] = '\0';
    sStartUs = esp_timer_get_time();
    xSemaphoreGive(sStatusLock);
    xQueueSend(sJobs, job, portMAX_DELAY);
    return ESP_OK;
}

bool Updater_Busy(void)
{
    return sStatus.busy;
}

UpdStatus Updater_Status(void)
{
    xSemaphoreTake(sStatusLock, portMAX_DELAY);
    UpdStatus s = sStatus;
    if (s.busy) s.elapsedMs = (uint32_t)((esp_timer_get_time() - sStartUs) / 1000);
    xSemaphoreGive(sStatusLock);
    return s;
}
