// Bridge - the USB serial on TCP. See Bridge.h.
//
// The Teensy's output goes from the CDC driver's task into a stream buffer, and a sender task
// writes it to the client; the server task accepts clients and writes what they send to the
// Teensy. A client that falls behind loses Teensy output (counted in `dropped`); the Teensy never
// waits for Wi-Fi.

#include "Bridge.h"

#include <string.h>

#include "LinkConfig.h"
#include "UsbLink.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "lwip/sockets.h"

static const char* kTag = "bridge";

enum { kStreamSize = 16384, kChunk = 512, kSendTimeoutS = 2 };

static StreamBufferHandle_t sToClient;
static SemaphoreHandle_t sSendLock;  // held while sending, so a close never races a send
static volatile int sClientFd = -1;
static BridgeStats sStats;

static void OnTeensyData(const uint8_t* data, size_t len)
{
    if (sClientFd < 0) {
        sStats.dropped += len;
        return;
    }
    const size_t sent = xStreamBufferSend(sToClient, data, len, 0);
    if (sent < len) sStats.dropped += len - sent;
}

static void SenderTask(void* arg)
{
    (void)arg;
    static uint8_t buf[kChunk];
    for (;;) {
        const size_t n = xStreamBufferReceive(sToClient, buf, sizeof(buf), portMAX_DELAY);
        if (n == 0) continue;
        xSemaphoreTake(sSendLock, portMAX_DELAY);
        const int fd = sClientFd;
        size_t off = 0;
        while (fd >= 0 && off < n) {
            const int r = send(fd, buf + off, n - off, 0);
            if (r <= 0) {
                shutdown(fd, SHUT_RDWR);  // the server task sees it and closes
                break;
            }
            off += (size_t)r;
        }
        if (fd >= 0) sStats.fromTeensy += off;
        if (off < n) sStats.dropped += n - off;
        xSemaphoreGive(sSendLock);
    }
}

static void CloseClient(void)
{
    xSemaphoreTake(sSendLock, portMAX_DELAY);
    const int fd = sClientFd;
    sClientFd = -1;
    sStats.clientConnected = false;
    xSemaphoreGive(sSendLock);
    if (fd >= 0) {
        close(fd);
        ESP_LOGI(kTag, "client %s left", sStats.clientAddr);
    }
}

static void AcceptClient(int listenFd)
{
    struct sockaddr_in addr;
    socklen_t addrLen = sizeof(addr);
    const int fd = accept(listenFd, (struct sockaddr*)&addr, &addrLen);
    if (fd < 0) return;
    if (sClientFd >= 0) {
        ESP_LOGI(kTag, "a new client replaces %s", sStats.clientAddr);
        CloseClient();
    }

    const int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    const int idle = 5, interval = 2, count = 3;  // a vanished client is noticed in ~11 s
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
    const struct timeval sendTimeout = {.tv_sec = kSendTimeoutS};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout));

    xSemaphoreTake(sSendLock, portMAX_DELAY);
    inet_ntoa_r(addr.sin_addr, sStats.clientAddr, sizeof(sStats.clientAddr));
    sStats.clientConnected = true;
    sStats.clients++;
    sClientFd = fd;
    xSemaphoreGive(sSendLock);
    ESP_LOGI(kTag, "client %s connected", sStats.clientAddr);
}

static void ServerTask(void* arg)
{
    (void)arg;
    const int listenFd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    const int one = 1;
    setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(kBridgePort),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(listenFd, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(listenFd, 2) != 0) {
        ESP_LOGE(kTag, "cannot listen on port %d", kBridgePort);
        vTaskDelete(NULL);
    }
    ESP_LOGI(kTag, "the Teensy's USB serial is on TCP port %d", kBridgePort);

    static uint8_t buf[kChunk];
    for (;;) {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(listenFd, &readable);
        const int client = sClientFd;
        if (client >= 0) FD_SET(client, &readable);
        struct timeval tv = {.tv_sec = 1};
        if (select(((client > listenFd) ? client : listenFd) + 1, &readable, NULL, NULL, &tv) <= 0) continue;

        if (FD_ISSET(listenFd, &readable)) AcceptClient(listenFd);
        if (client >= 0 && client == sClientFd && FD_ISSET(client, &readable)) {
            const int n = recv(client, buf, sizeof(buf), 0);
            if (n <= 0) {
                CloseClient();
            } else if (Usb_State() == TEENSY_SERIAL && Usb_Write(buf, (size_t)n, 1000) == ESP_OK) {
                sStats.toTeensy += (uint32_t)n;
            }
        }
    }
}

void Bridge_Init(void)
{
    sToClient = xStreamBufferCreate(kStreamSize, 1);
    sSendLock = xSemaphoreCreateMutex();
    Usb_AddRxSink(OnTeensyData);
}

esp_err_t Bridge_Start(void)
{
    if (xTaskCreate(SenderTask, "bridge_tx", 3072, NULL, 6, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    if (xTaskCreate(ServerTask, "bridge", 4096, NULL, 5, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    return ESP_OK;
}

BridgeStats Bridge_Stats(void)
{
    return sStats;
}
