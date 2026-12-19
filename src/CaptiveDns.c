// CaptiveDns - every name is the access point, while it is up. See CaptiveDns.h.
//
// A query of type A (or ANY) gets one answer, the access point's address; any other type (AAAA,
// HTTPS) gets none, so the phone falls back to the A record. Additional records the query carries
// (EDNS) are dropped from the reply.

#include "CaptiveDns.h"

#include <string.h>

#include "WifiLink.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char* kTag = "dns";

enum { kDnsPort = 53, kPacketMax = 512, kHeaderLen = 12, kAnswerLen = 16, kTtlS = 30 };

static uint16_t Get16(const uint8_t* p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static void Put16(uint8_t* p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

// Turns the query in buf (len bytes) into its reply in place; the reply's length, or 0 to ignore it.
static int Answer(uint8_t* buf, int len, uint32_t ip)
{
    if (len < kHeaderLen) return 0;
    const uint16_t flags = Get16(buf + 2);
    if ((flags & 0x8000) || (flags & 0x7800) || Get16(buf + 4) != 1) return 0;  // a reply, not QUERY, or not one question

    int p = kHeaderLen;  // the question's name: labels up to a zero, or a pointer
    while (p < len && buf[p] != 0) {
        if ((buf[p] & 0xC0) == 0xC0) {
            p++;
            break;
        }
        p += buf[p] + 1;
    }
    p++;  // the zero (or the pointer's second byte)
    if (p + 4 > len) return 0;
    const uint16_t type = Get16(buf + p);
    const uint16_t qclass = Get16(buf + p + 2);
    p += 4;

    const bool answer = (type == 1 || type == 255) && qclass == 1;  // A or ANY, class IN
    if (answer && p + kAnswerLen > kPacketMax) return 0;
    Put16(buf + 2, (uint16_t)(0x8400 | (flags & 0x0100)));  // a reply, authoritative, RD copied, no error
    Put16(buf + 6, answer ? 1 : 0);
    Put16(buf + 8, 0);
    Put16(buf + 10, 0);
    if (!answer) return p;

    uint8_t* a = buf + p;
    Put16(a, 0xC000 | kHeaderLen);  // the name: a pointer to the question's
    Put16(a + 2, 1);                // A
    Put16(a + 4, 1);                // IN
    Put16(a + 6, 0);                // TTL, high half
    Put16(a + 8, kTtlS);
    Put16(a + 10, 4);
    memcpy(a + 12, &ip, 4);         // network byte order already
    return p + kAnswerLen;
}

static void DnsTask(void* arg)
{
    const int sock = (int)(intptr_t)arg;
    static uint8_t buf[kPacketMax];
    for (;;) {
        struct sockaddr_in from;
        socklen_t fromLen = sizeof(from);
        const int len = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr*)&from, &fromLen);
        if (len <= 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (!Wifi_ApOn()) continue;
        const int out = Answer(buf, len, Wifi_ApIp());
        if (out > 0) sendto(sock, buf, (size_t)out, 0, (struct sockaddr*)&from, fromLen);
    }
}

esp_err_t Dns_Start(void)
{
    const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) return ESP_FAIL;
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(kDnsPort), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(sock, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        close(sock);
        return ESP_FAIL;
    }
    if (xTaskCreate(DnsTask, "dns", 3072, (void*)(intptr_t)sock, 3, NULL) != pdPASS) {
        close(sock);
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(kTag, "DNS on port %d: every name is the access point while it is up", kDnsPort);
    return ESP_OK;
}
