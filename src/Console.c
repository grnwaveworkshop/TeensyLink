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
#include "esp_err.h"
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
    } else if (w.savedCount > 0) {
        printf("Wi-Fi: not joined (last tried %s)\r\n", w.ssid);
        if (w.lastFail[0]) printf("  %s\r\n", w.lastFail);
    } else {
        printf("Wi-Fi: no network saved\r\n");
    }
    printf("Saved networks (%d of %d):", w.savedCount, kWifiMaxNetworks);
    for (int i = 0; i < w.savedCount; i++) printf("%s \"%s\"", i ? "," : "", w.saved[i]);
    Put("\r\n");
    if (w.apOn) printf("Access point: %s, http://192.168.4.1/\r\n", w.apSsid);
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
    const WifiStatus before = Wifi_Status();
    printf("Hostname [%s] (Enter keeps it): ", before.hostname);
    fflush(stdout);
    if (ReadLine(host, sizeof(host), false) < 0) {
        Put("Cancelled.\r\n");
        return;
    }

    const esp_err_t err = Wifi_Save(ssid, pass, host);
    memset(pass, 0, sizeof(pass));
    if (err == ESP_ERR_NO_MEM) {
        printf("Not saved: %d networks are saved already. Forget one first (networks, forget <name>).\r\n",
               kWifiMaxNetworks);
        fflush(stdout);
        return;
    }
    if (err != ESP_OK) {
        Put("Not saved: the SSID is at most 32 characters, the password 8-64 (or empty), the hostname "
            "letters, digits and '-'.\r\n");
        return;
    }
    if (host[0] && strcmp(host, before.hostname) != 0) {
        printf("Hostname %s: %s.local now; the access point takes the name when it next opens.\r\n", host, host);
    }
    if (before.staConnected) {
        printf("Saved (%d networks). Staying on %s; the module joins the strongest saved network it hears "
               "when it starts or loses this one.\r\n", Wifi_Status().savedCount, before.ssid);
    } else {
        printf("Saved. Joining %s (the log shows the result; status too).\r\n", ssid);
        Wifi_JoinNow();
    }
    fflush(stdout);
}

static void OpenAp(void)
{
    const WifiStatus w = Wifi_Status();
    if (w.apOn) {
        printf("The access point %s is up: http://192.168.4.1/\r\n", w.apSsid);
    } else {
        printf("Opening the access point %s (http://192.168.4.1/). On a network it closes %d min after its "
               "last client leaves.\r\n", w.hostname, kApIdleCloseMs / 60000);
        Wifi_OpenAp();
    }
    fflush(stdout);
}

static void Networks(void)
{
    const WifiStatus w = Wifi_Status();
    if (w.savedCount == 0) {
        Put("No network saved (wifi <name> adds one).\r\n");
        return;
    }
    printf("Saved networks (%d of %d), joined strongest first:\r\n", w.savedCount, kWifiMaxNetworks);
    for (int i = 0; i < w.savedCount; i++) {
        const bool on = w.staConnected && strcmp(w.saved[i], w.ssid) == 0;
        printf("  \"%s\"%s\r\n", w.saved[i], on ? "  <- joined" : "");
    }
    fflush(stdout);
}

static void Forget(const char* ssidArg)
{
    char ssid[kLineMax];
    if (ssidArg && ssidArg[0]) {
        strlcpy(ssid, ssidArg, sizeof(ssid));
    } else {
        Put("Network to forget: ");
        if (ReadLine(ssid, sizeof(ssid), false) <= 0) {
            Put("Cancelled.\r\n");
            return;
        }
    }
    const esp_err_t err = Wifi_Forget(ssid);
    if (err == ESP_ERR_NOT_FOUND) {
        printf("No saved network is called \"%s\" (networks lists them).\r\n", ssid);
    } else if (err != ESP_OK) {
        printf("Not forgotten: %s\r\n", esp_err_to_name(err));
    } else {
        const WifiStatus w = Wifi_Status();
        printf("Forgot \"%s\" (%d saved).%s\r\n", ssid, w.savedCount,
               (w.staConnected && strcmp(w.ssid, ssid) == 0) ? " Still joined to it until it restarts." : "");
    }
    fflush(stdout);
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
        printf("  %4d dBm  ch %2d  %s  %-15s  \"%s\"\r\n", nets[i].rssi, nets[i].channel, nets[i].bssid,
               nets[i].auth, nets[i].ssid);
    }
    fflush(stdout);
}

static void Help(void)
{
    Put("Commands:\r\n"
        "  scan          the 2.4 GHz networks the module can see\r\n"
        "  wifi [ssid]   save a network (asks for the password); the others stay saved\r\n"
        "  networks      the saved networks (up to 5; it joins the strongest it hears)\r\n"
        "  forget [ssid] forget a saved network\r\n"
        "  ap            open the access point (named after the hostname) beside the network\r\n"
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
        } else if (strcmp(line, "networks") == 0) {
            Networks();
        } else if (strcmp(line, "forget") == 0) {
            Forget(arg);
        } else if (strcmp(line, "status") == 0) {
            PrintStatus();
        } else if (strcmp(line, "scan") == 0) {
            Scan();
        } else if (strcmp(line, "ap") == 0) {
            OpenAp();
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
    xTaskCreate(ConsoleTask, "console", 6144, NULL, 3, NULL);
}
