// UsbLink - the USB host side. See UsbLink.h.
//
// Three tasks: the USB Host Library's own events; this module's client (device arrivals and
// departures, the bootloader's control transfers); and a manager that opens what arrives. A
// PJRC device other than the bootloader is handed to the CDC-ACM driver (Espressif's
// usb_host_cdc_acm component), which keeps a read pending on the serial at all times.
// A client's control transfer carries its own buffer, so the 1088-byte reports need no change
// to CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE (it sizes the library's own enumeration buffer).

#include "UsbLink.h"

#include <string.h>

#include "LinkConfig.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "usb/cdc_acm_host.h"
#include "usb/usb_host.h"

static const char* kTag = "usb";

enum {
    kRxSinksMax = 2,
    kCdcBufSize = 512,
    kReportMax = 64 + TEENSY_BLOCK_SIZE,
};

typedef enum { EV_NEW_DEV, EV_DEV_GONE, EV_CDC_GONE } UsbEventType;

typedef struct {
    UsbEventType type;
    uint8_t address;
    usb_device_handle_t dev;
} UsbEvent;

static UsbRxFn sRxSinks[kRxSinksMax];
static int sRxSinkCount;
static volatile TeensyState sState;
static volatile uint16_t sSerialPid;

static QueueHandle_t sEvents;
static usb_host_client_handle_t sClient;
static usb_device_handle_t sHkDev;  // the bootloader, held by this module's client
static volatile uint32_t sHalfKaySession;  // +1 at each bootloader attach: one erase per session
static cdc_acm_dev_hdl_t sCdc;      // the serial, held by the CDC driver
static SemaphoreHandle_t sCdcLock;  // a close never runs during a write

static usb_transfer_t* spCtrl;  // the bootloader's report, one at a time
static SemaphoreHandle_t sCtrlDone;
static volatile bool sCtrlInFlight;

// The MTP interface, held by this module's client beside the CDC driver's serial
typedef struct {
    usb_transfer_t* xfer;
    SemaphoreHandle_t done;
    volatile bool inFlight;
} BulkPipe;

static usb_device_handle_t sMtpDev;
static uint8_t sMtpIntf;
static uint8_t sMtpEpIn, sMtpEpOut;
static uint16_t sMtpMps;
static BulkPipe sMtpInPipe, sMtpOutPipe;
static SemaphoreHandle_t sMtpLock;  // a transfer and the device's departure never overlap
static volatile uint32_t sMtpGeneration;

static void SetState(TeensyState state)
{
    if (sState != state) ESP_LOGI(kTag, "Teensy: %s", Usb_StateText(state));
    sState = state;
}

// ---- the CDC driver's callbacks (its task) ----

static bool OnCdcData(const uint8_t* data, size_t len, void* arg)
{
    (void)arg;
    for (int i = 0; i < sRxSinkCount; i++) sRxSinks[i](data, len);
    return true;
}

static void OnCdcEvent(const cdc_acm_host_dev_event_data_t* event, void* arg)
{
    (void)arg;
    if (event->type == CDC_ACM_HOST_DEVICE_DISCONNECTED) {
        const UsbEvent ev = {.type = EV_CDC_GONE};
        xQueueSend(sEvents, &ev, 0);
    } else if (event->type == CDC_ACM_HOST_ERROR) {
        ESP_LOGW(kTag, "CDC error %d", event->data.error);
    }
}

// ---- this module's client (the client task) ----

static void OnClientEvent(const usb_host_client_event_msg_t* msg, void* arg)
{
    (void)arg;
    UsbEvent ev = {0};
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        ev.type = EV_NEW_DEV;
        ev.address = msg->new_dev.address;
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        ev.type = EV_DEV_GONE;
        ev.dev = msg->dev_gone.dev_hdl;
    } else {
        return;
    }
    xQueueSend(sEvents, &ev, 0);
}

static void OnCtrlDone(usb_transfer_t* transfer)
{
    (void)transfer;
    sCtrlInFlight = false;
    xSemaphoreGive(sCtrlDone);
}

static void OnBulkDone(usb_transfer_t* transfer)
{
    BulkPipe* pipe = (BulkPipe*)transfer->context;
    pipe->inFlight = false;
    xSemaphoreGive(pipe->done);
}

static void LibTask(void* arg)
{
    (void)arg;
    for (;;) {
        uint32_t flags;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
    }
}

static void ClientTask(void* arg)
{
    (void)arg;
    for (;;) usb_host_client_handle_events(sClient, portMAX_DELAY);
}

// ---- the manager task ----

static void OpenSerial(uint16_t pid, uint8_t address)
{
    const cdc_acm_host_open_config_t cfg = {
        .vid = kTeensyVid,
        .pid = pid,
        .interface_idx = 0,  // CDC_STATUS_INTERFACE in the core's usb_desc.h, serial and MTP + serial alike
        .dev_addr = address,
        .connection_timeout_ms = 1000,
        .out_buffer_size = kCdcBufSize,
        .in_buffer_size = kCdcBufSize,
        .event_cb = OnCdcEvent,
        .data_cb = OnCdcData,
        .user_arg = NULL,
    };
    cdc_acm_dev_hdl_t hdl = NULL;
    const esp_err_t err = cdc_acm_host_open(&cfg, &hdl);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Teensy PID %04x has no USB serial on interface 0 (%s)", pid, esp_err_to_name(err));
        return;
    }
    cdc_acm_host_set_control_line_state(hdl, true, false);  // DTR, as a terminal sets it
    xSemaphoreTake(sCdcLock, portMAX_DELAY);
    sCdc = hdl;
    sSerialPid = pid;
    xSemaphoreGive(sCdcLock);
    SetState(TEENSY_SERIAL);
}

// Claims the device's MTP interface (class 0x06 with a bulk pair); false if it has none.
static bool ClaimMtp(usb_device_handle_t dev)
{
    const usb_config_desc_t* cfg;
    if (usb_host_get_active_config_descriptor(dev, &cfg) != ESP_OK) return false;
    for (uint8_t n = 0; n < cfg->bNumInterfaces; n++) {
        int off = 0;
        const usb_intf_desc_t* intf = usb_parse_interface_descriptor(cfg, n, 0, &off);
        if (intf == NULL || intf->bInterfaceClass != 0x06) continue;
        uint8_t epIn = 0, epOut = 0;
        uint16_t mps = 0;
        for (int i = 0; i < intf->bNumEndpoints; i++) {
            int epOff = off;
            const usb_ep_desc_t* ep = usb_parse_endpoint_descriptor_by_index(intf, i, cfg->wTotalLength, &epOff);
            if (ep == NULL || (ep->bmAttributes & 0x03) != USB_BM_ATTRIBUTES_XFER_BULK) continue;
            if (ep->bEndpointAddress & 0x80) {
                epIn = ep->bEndpointAddress;
                mps = USB_EP_DESC_GET_MPS(ep);
            } else {
                epOut = ep->bEndpointAddress;
            }
        }
        if (epIn == 0 || epOut == 0 || mps == 0) continue;
        if (usb_host_interface_claim(sClient, dev, n, 0) != ESP_OK) {
            ESP_LOGW(kTag, "MTP interface %u: claim failed", n);
            return false;
        }
        xSemaphoreTake(sMtpLock, portMAX_DELAY);
        sMtpDev = dev;
        sMtpIntf = n;
        sMtpEpIn = epIn;
        sMtpEpOut = epOut;
        sMtpMps = mps;
        sMtpGeneration++;
        xSemaphoreGive(sMtpLock);
        ESP_LOGI(kTag, "MTP on interface %u (in %02x, out %02x, %u-byte packets)", n, epIn, epOut, mps);
        return true;
    }
    return false;
}

static void OnNewDevice(uint8_t address)
{
    usb_device_handle_t dev;
    if (usb_host_device_open(sClient, address, &dev) != ESP_OK) return;
    const usb_device_desc_t* desc;
    if (usb_host_get_device_descriptor(dev, &desc) != ESP_OK) {
        usb_host_device_close(sClient, dev);
        return;
    }
    const uint16_t vid = desc->idVendor;
    const uint16_t pid = desc->idProduct;
    ESP_LOGI(kTag, "device %04x:%04x at address %u", vid, pid, address);

    if (vid == kTeensyVid && pid == kHalfKayPid) {
        sHkDev = dev;  // kept open for the block writes
        sHalfKaySession++;
        SetState(TEENSY_HALFKAY);
        return;
    }
    if (vid != kTeensyVid) {
        usb_host_device_close(sClient, dev);
        ESP_LOGW(kTag, "not a Teensy: ignored");
        return;
    }
    if (!ClaimMtp(dev)) usb_host_device_close(sClient, dev);  // kept open while MTP is claimed
    OpenSerial(pid, address);
}

static void ReleaseMtp(void)
{
    xSemaphoreTake(sMtpLock, portMAX_DELAY);  // a running transfer retires first (NO_DEVICE)
    if (sMtpDev) {
        usb_host_interface_release(sClient, sMtpDev, sMtpIntf);
        usb_host_device_close(sClient, sMtpDev);
        sMtpDev = NULL;
    }
    xSemaphoreGive(sMtpLock);
}

static void OnDeviceGone(usb_device_handle_t dev)
{
    if (dev == sMtpDev) {
        ReleaseMtp();
        return;
    }
    if (dev != sHkDev) return;
    for (int i = 0; i < 100 && sCtrlInFlight; i++) vTaskDelay(pdMS_TO_TICKS(10));  // retires as NO_DEVICE
    usb_host_device_close(sClient, dev);
    sHkDev = NULL;
    if (sState == TEENSY_HALFKAY) SetState(TEENSY_NONE);
}

static void OnSerialGone(void)
{
    xSemaphoreTake(sCdcLock, portMAX_DELAY);
    if (sCdc) cdc_acm_host_close(sCdc);
    sCdc = NULL;
    sSerialPid = 0;
    xSemaphoreGive(sCdcLock);
    if (sState == TEENSY_SERIAL) SetState(TEENSY_NONE);
}

static void ManagerTask(void* arg)
{
    (void)arg;
    UsbEvent ev;
    for (;;) {
        if (xQueueReceive(sEvents, &ev, portMAX_DELAY) != pdTRUE) continue;
        switch (ev.type) {
        case EV_NEW_DEV: OnNewDevice(ev.address); break;
        case EV_DEV_GONE: OnDeviceGone(ev.dev); break;
        case EV_CDC_GONE: OnSerialGone(); break;
        }
    }
}

// ---- API ----

void Usb_AddRxSink(UsbRxFn fn)
{
    if (sRxSinkCount < kRxSinksMax) sRxSinks[sRxSinkCount++] = fn;
}

esp_err_t Usb_Start(void)
{
    sEvents = xQueueCreate(8, sizeof(UsbEvent));
    sCdcLock = xSemaphoreCreateMutex();
    sCtrlDone = xSemaphoreCreateBinary();
    sMtpLock = xSemaphoreCreateMutex();
    sMtpInPipe.done = xSemaphoreCreateBinary();
    sMtpOutPipe.done = xSemaphoreCreateBinary();

    const usb_host_config_t hostCfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    ESP_ERROR_CHECK(usb_host_install(&hostCfg));
    xTaskCreate(LibTask, "usb_lib", 4096, NULL, 10, NULL);

    const usb_host_client_config_t clientCfg = {
        .is_synchronous = false,
        .max_num_event_msg = 5,
        .async = {.client_event_callback = OnClientEvent, .callback_arg = NULL},
    };
    ESP_ERROR_CHECK(usb_host_client_register(&clientCfg, &sClient));
    ESP_ERROR_CHECK(usb_host_transfer_alloc(sizeof(usb_setup_packet_t) + kReportMax, 0, &spCtrl));
    ESP_ERROR_CHECK(usb_host_transfer_alloc(kUsbMtpInMax, 0, &sMtpInPipe.xfer));
    ESP_ERROR_CHECK(usb_host_transfer_alloc(kUsbMtpOutMax, 0, &sMtpOutPipe.xfer));
    xTaskCreate(ClientTask, "usb_client", 3072, NULL, 9, NULL);

    const cdc_acm_host_driver_config_t cdcCfg = {
        .driver_task_stack_size = 4096,
        .driver_task_priority = 9,
        .xCoreID = 0,
        .new_dev_cb = NULL,
    };
    ESP_ERROR_CHECK(cdc_acm_host_install(&cdcCfg));
    xTaskCreate(ManagerTask, "usb_mgr", 4096, NULL, 8, NULL);
    ESP_LOGI(kTag, "USB host up: waiting for the Teensy");
    return ESP_OK;
}

TeensyState Usb_State(void)
{
    return sState;
}

const char* Usb_StateText(TeensyState state)
{
    switch (state) {
    case TEENSY_SERIAL: return "serial";
    case TEENSY_HALFKAY: return "bootloader";
    default: return "none";
    }
}

uint16_t Usb_SerialPid(void)
{
    return sSerialPid;
}

uint32_t Usb_HalfKaySession(void)
{
    return sHalfKaySession;
}

bool Usb_WaitState(TeensyState state, uint32_t timeoutMs)
{
    const TickType_t start = xTaskGetTickCount();
    while (sState != state) {
        if ((xTaskGetTickCount() - start) >= pdMS_TO_TICKS(timeoutMs)) return false;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return true;
}

esp_err_t Usb_Write(const uint8_t* data, size_t len, uint32_t timeoutMs)
{
    xSemaphoreTake(sCdcLock, portMAX_DELAY);
    esp_err_t err = (sCdc != NULL) ? ESP_OK : ESP_ERR_INVALID_STATE;
    while (err == ESP_OK && len > 0) {
        const size_t n = (len < kCdcBufSize) ? len : kCdcBufSize;
        err = cdc_acm_host_data_tx_blocking(sCdc, data, n, timeoutMs);
        data += n;
        len -= n;
    }
    xSemaphoreGive(sCdcLock);
    return err;
}

esp_err_t Usb_RequestBootloader(void)
{
    // teensy_loader_cli's soft_reboot: 134 baud, 1 stop bit, no parity, 8 bits
    const cdc_acm_line_coding_t coding = {.dwDTERate = 134, .bCharFormat = 0, .bParityType = 0, .bDataBits = 8};
    xSemaphoreTake(sCdcLock, portMAX_DELAY);
    const esp_err_t err = (sCdc != NULL) ? cdc_acm_host_line_coding_set(sCdc, &coding) : ESP_ERR_INVALID_STATE;
    xSemaphoreGive(sCdcLock);
    return err;
}

esp_err_t Usb_HalfKayWrite(const uint8_t* report, uint16_t len, uint32_t timeoutMs)
{
    if (sHkDev == NULL || len > kReportMax) return ESP_ERR_INVALID_STATE;
    if (sCtrlInFlight && xSemaphoreTake(sCtrlDone, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;  // the last one has not come back yet
    }
    xSemaphoreTake(sCtrlDone, 0);

    usb_setup_packet_t* setup = (usb_setup_packet_t*)spCtrl->data_buffer;
    setup->bmRequestType = 0x21;  // class request to an interface, host to device
    setup->bRequest = 0x09;       // HID SET_REPORT
    setup->wValue = 0x0200;       // output report 0
    setup->wIndex = 0;
    setup->wLength = len;
    memcpy(spCtrl->data_buffer + sizeof(usb_setup_packet_t), report, len);
    spCtrl->num_bytes = (int)(sizeof(usb_setup_packet_t) + len);
    spCtrl->device_handle = sHkDev;
    spCtrl->bEndpointAddress = 0;
    spCtrl->callback = OnCtrlDone;
    spCtrl->context = NULL;

    sCtrlInFlight = true;
    const esp_err_t err = usb_host_transfer_submit_control(sClient, spCtrl);
    if (err != ESP_OK) {
        sCtrlInFlight = false;
        return err;
    }
    if (xSemaphoreTake(sCtrlDone, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) return ESP_ERR_TIMEOUT;
    return (spCtrl->status == USB_TRANSFER_STATUS_COMPLETED) ? ESP_OK : ESP_FAIL;
}

// ---- the MTP interface ----

bool Usb_MtpPresent(void)
{
    return sMtpDev != NULL;
}

uint32_t Usb_MtpGeneration(void)
{
    return sMtpGeneration;
}

// Runs one bulk transfer on pipe, under sMtpLock. A timeout halts and flushes the endpoint, which
// retires the transfer as cancelled, then clears the halt.
static esp_err_t RunBulk(BulkPipe* pipe, uint8_t ep, int numBytes, uint32_t timeoutMs)
{
    usb_transfer_t* t = pipe->xfer;
    t->device_handle = sMtpDev;
    t->bEndpointAddress = ep;
    t->num_bytes = numBytes;
    t->callback = OnBulkDone;
    t->context = pipe;
    t->timeout_ms = 0;
    xSemaphoreTake(pipe->done, 0);
    pipe->inFlight = true;
    esp_err_t err = usb_host_transfer_submit(t);
    if (err != ESP_OK) {
        pipe->inFlight = false;
        return err;
    }
    if (xSemaphoreTake(pipe->done, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) {
        usb_host_endpoint_halt(sMtpDev, ep);
        usb_host_endpoint_flush(sMtpDev, ep);
        xSemaphoreTake(pipe->done, pdMS_TO_TICKS(500));
        usb_host_endpoint_clear(sMtpDev, ep);
        return ESP_ERR_TIMEOUT;
    }
    return (t->status == USB_TRANSFER_STATUS_COMPLETED) ? ESP_OK : ESP_FAIL;
}

esp_err_t Usb_MtpOut(const void* head, size_t headLen, const void* data, size_t len, uint32_t timeoutMs)
{
    if (head == NULL) headLen = 0;
    if (headLen + len > sMtpOutPipe.xfer->data_buffer_size) return ESP_ERR_INVALID_SIZE;
    xSemaphoreTake(sMtpLock, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (sMtpDev) {
        if (headLen) memcpy(sMtpOutPipe.xfer->data_buffer, head, headLen);
        if (len) memcpy(sMtpOutPipe.xfer->data_buffer + headLen, data, len);
        err = RunBulk(&sMtpOutPipe, sMtpEpOut, (int)(headLen + len), timeoutMs);
    }
    xSemaphoreGive(sMtpLock);
    return err;
}

esp_err_t Usb_MtpIn(const uint8_t** data, size_t* got, uint32_t timeoutMs)
{
    return Usb_MtpInUpTo(data, got, kUsbMtpInMax, timeoutMs);
}

esp_err_t Usb_MtpInUpTo(const uint8_t** data, size_t* got, size_t maxBytes, uint32_t timeoutMs)
{
    *got = 0;
    xSemaphoreTake(sMtpLock, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (sMtpDev) {
        if (maxBytes > kUsbMtpInMax) maxBytes = kUsbMtpInMax;
        int n = ((int)maxBytes / sMtpMps) * sMtpMps;  // whole packets, at least one
        if (n < sMtpMps) n = sMtpMps;
        err = RunBulk(&sMtpInPipe, sMtpEpIn, n, timeoutMs);
        if (err == ESP_OK) {
            *data = sMtpInPipe.xfer->data_buffer;
            *got = (size_t)sMtpInPipe.xfer->actual_num_bytes;
        }
    }
    xSemaphoreGive(sMtpLock);
    return err;
}
