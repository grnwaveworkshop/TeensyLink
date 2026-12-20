// TeensyLink - an ESP32-S3 on a Teensy 4.x's USB port: the Teensy's USB serial over Wi-Fi (TCP
// port 2323), its firmware updates through PJRC's bootloader with a rollback to the previous
// image, and its SD card over MTP. Use: docs/USER_MANUAL.md; design: docs/ARCHITECTURE.md.

#include "Bridge.h"
#include "CaptiveDns.h"
#include "Console.h"
#include "ImageStore.h"
#include "LinkConfig.h"
#include "LinkLog.h"
#include "MtpHost.h"
#include "TeensyProbe.h"
#include "Updater.h"
#include "UsbLink.h"
#include "WebApi.h"
#include "WifiLink.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "nvs_flash.h"

static const char* kTag = "link";

void app_main(void)
{
    // First: the PROGRAM line released, whatever else fails
    ESP_ERROR_CHECK(Updater_Start());

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    Log_Init();
    ESP_LOGI(kTag, "TeensyLink %s (started by: %s)", LINK_VERSION, Log_ResetText());
    Console_Start();  // before Wi-Fi, which can wait 15 s for a saved network

    ESP_ERROR_CHECK(Img_Init());
    Probe_Init();
    MtpHost_Init();
    Bridge_Init();
    ESP_ERROR_CHECK(Usb_Start());
    ESP_ERROR_CHECK(Wifi_Start());
    ESP_ERROR_CHECK(Bridge_Start());
    ESP_ERROR_CHECK(Web_Start());
    if (Dns_Start() != ESP_OK) ESP_LOGW(kTag, "no DNS: a phone on the access point must open http://192.168.4.1/ itself");

    // This build reached the network: keep it (an OTA build that never gets here reverts)
    esp_ota_mark_app_valid_cancel_rollback();
}
