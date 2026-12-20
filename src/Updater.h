// Updater - flashes a stored image into the Teensy through its bootloader, with the checks and
// the rollback of docs/ARCHITECTURE.md, "How a flash works": refuse while the firmware says it is busy, enter the
// bootloader (134 baud, then a PROGRAM pulse, then a wait for a hand on the button), write the
// blocks, boot, wait for the USB serial (and the <KP> reply), and on failure write the previous
// good image the same way. One job at a time, on its own task.

#ifndef UPDATER_H
#define UPDATER_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    UPD_CHECK_AUTO = 0,  // <KP> if the Teensy answered <KT> before the flash, else the serial
    UPD_CHECK_SERIAL,    // the USB serial comes back (any sketch)
    UPD_CHECK_KP,        // the firmware answers <KP> (a sketch that implements the <K...> commands)
} UpdCheck;

typedef enum {
    UPD_JOB_FLASH = 0,   // write a slot
    UPD_JOB_ROLLBACK,    // write the previous good slot
    UPD_JOB_BOOTLOADER,  // enter the bootloader and stay there
    UPD_JOB_RESTART,     // enter the bootloader and boot the image already in the Teensy
} UpdJobType;

typedef struct {
    UpdJobType type;
    int slot;       // UPD_JOB_FLASH: -1 = the last upload
    bool force;     // flash although the Teensy does not answer <KT>, or its loop runs
    UpdCheck check;
} UpdJob;

typedef struct {
    bool busy;
    UpdJobType job;
    int slot;
    uint32_t blocksDone;
    uint32_t blocksTotal;
    uint32_t elapsedMs;
    bool lastOk;            // the last finished job's result
    int32_t lastFwVersion;  // the <KP> reply after the last flash, 0 if none
    char phase[24];         // "idle", "checking", "bootloader", "writing", "booting", "verifying"
    char message[128];      // the last step or the result
} UpdStatus;

esp_err_t Updater_Start(void);

// Queues a job; ESP_ERR_INVALID_STATE while one runs.
esp_err_t Updater_Submit(const UpdJob* job);

bool Updater_Busy(void);
UpdStatus Updater_Status(void);

// Pulses the PROGRAM line once (kProgramPulseMs); ESP_ERR_NOT_SUPPORTED when not wired.
esp_err_t Updater_ProgramPulse(void);

#endif // UPDATER_H
