// Console - a setup console on the ESP32's own UART. See Console.h.
//
// The UART driver takes over the console's UART and stdout goes through it, so the log and the
// console share it. A log line can land in the middle of a line being typed; the typed line is
// unaffected.

#include "Console.h"

#include <stdio.h>
#include <string.h>

#include "LinkConfig.h"
#include "UsbLink.h"
#include "WifiLink.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

enum { kUart = CONFIG_ESP_CONSOLE_UART_NUM, kLineMax = 72 };

static bool sLastCr;

static void Put(const char* s)
{
    fputs(s, stdout);
    fflush(stdout);
}

// Reads one line with echo ('*' when secret) and backspace. Returns its length, or -1 on Ctrl-C.
static int ReadLine(char* buf, size_t size, bool secret)
{
    size_t n = 0;
    for (;;) {
        uint8_t c;
        if (uart_read_bytes(kUart, &c, 1, portMAX_DELAY) != 1) continue;
        if (c == '\n' && sLastCr) {  // the LF of a CR LF
            sLastCr = false;
            continue;
        }
        sLastCr = (c == '\r');
        if (c == '\r' || c == '\n') {
            Put("\r\n");
            buf[n] = '\0';
            return (int)n;
        }
        if (c == 0x03) {
            Put("^C\r\n");
            buf[0] = '\0';
            return -1;
        }
        if (c == 0x08 || c == 0x7F) {
            if (n > 0) {
                n--;
                Put("\b \b");
            }
            continue;
        }
        if (c < 0x20 || c > 0x7E || n + 1 >= size) continue;
        buf[n++] = (char)c;
        const char echo[2] = {secret ? '*' : (char)c, '\0'};
        Put(echo);
    }
}

static void PrintStatus(void)
{
    const WifiStatus w = Wifi_Status();
    printf("TeensyLink %s\r\n", LINK_VERSION);
    if (w.staConnected) {
        printf("Wi-Fi: joined %s as %s (%s.local), %d dBm\r\n", w.ssid, w.staIp, w.hostname, w.rssi);
    } else if (w.ssid[0]) {
        printf("Wi-Fi: %s saved, not joined\r\n", w.ssid);
    } else {
        printf("Wi-Fi: no network saved\r\n");
    }
    if (w.apOn) printf("Access point: %s, http://192.168.4.1/\r\n", LINK_AP_SSID);
    printf("Teensy: %s\r\n", Usb_StateText(Usb_State()));
    fflush(stdout);
}

static void SetupWifi(const char* ssidArg)
{
    char ssid[kLineMax], pass[kLineMax], host[kLineMax];
    if (ssidArg && ssidArg[0]) {
        strlcpy(ssid, ssidArg, sizeof(ssid));
    } else {
        Put("Network (SSID): ");
        if (ReadLine(ssid, sizeof(ssid), false) <= 0) {
            Put("Cancelled.\r\n");
            return;
        }
    }
    printf("Password for %s (empty for an open network): ", ssid);
    fflush(stdout);
    if (ReadLine(pass, sizeof(pass), true) < 0) {
        Put("Cancelled.\r\n");
        return;
    }
    printf("Hostname [%s]: ", Wifi_Status().hostname);
    fflush(stdout);
    if (ReadLine(host, sizeof(host), false) < 0) {
        Put("Cancelled.\r\n");
        return;
    }

    const esp_err_t err = Wifi_Save(ssid, pass, host);
    memset(pass, 0, sizeof(pass));
    if (err != ESP_OK) {
        Put("Not saved: the SSID is at most 32 characters, the password 8-64 (or empty), the hostname "
            "letters, digits and '-'.\r\n");
        return;
    }
    Put("Saved. Restarting to join it...\r\n");
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
}

static void Scan(void)
{
    static WifiNetwork nets[24];
    Put("Scanning 2.4 GHz...\r\n");
    int n = Wifi_Scan(nets, 24);
    if (n < 0) {  // a join attempt had the radio: once more
        vTaskDelay(pdMS_TO_TICKS(3000));
        n = Wifi_Scan(nets, 24);
    }
    if (n < 0) {
        Put("The radio is busy; try again.\r\n");
        return;
    }
    printf("%d networks (hidden ones show as \"\"):\r\n", n);
    for (int i = 0; i < n; i++) {
        printf("  %4d dBm  ch %2d  %-15s  \"%s\"\r\n", nets[i].rssi, nets[i].channel, nets[i].auth,
               nets[i].ssid);
    }
    fflush(stdout);
}

static void Help(void)
{
    Put("Commands:\r\n"
        "  scan          the 2.4 GHz networks the module can see\r\n"
        "  wifi [ssid]   save a network to join (asks for the password), then restart\r\n"
        "  status        Wi-Fi and the Teensy\r\n"
        "  restart       restart the module\r\n");
}

static void ConsoleTask(void* arg)
{
    (void)arg;
    char line[kLineMax];
    vTaskDelay(pdMS_TO_TICKS(1500));  // after the start-up log
    Put("\r\nTeensyLink console: type help\r\n");
    for (;;) {
        Put("> ");
        if (ReadLine(line, sizeof(line), false) <= 0) continue;
        char* arg = strchr(line, ' ');
        if (arg) {
            *arg++ = '\0';
            while (*arg == ' ') arg++;
        }
        if (strcmp(line, "wifi") == 0) {
            SetupWifi(arg);
        } else if (strcmp(line, "status") == 0) {
            PrintStatus();
        } else if (strcmp(line, "scan") == 0) {
            Scan();
        } else if (strcmp(line, "restart") == 0) {
            Put("Restarting...\r\n");
            vTaskDelay(pdMS_TO_TICKS(100));
            esp_restart();
        } else if (strcmp(line, "help") == 0 || strcmp(line, "?") == 0) {
            Help();
        } else {
            printf("Unknown command: %s (type help)\r\n", line);
            fflush(stdout);
        }
    }
}

void Console_Start(void)
{
    if (uart_driver_install(kUart, 256, 0, 0, NULL, 0) != ESP_OK) return;
    uart_vfs_dev_use_driver(kUart);
    xTaskCreate(ConsoleTask, "console", 4096, NULL, 3, NULL);
}
