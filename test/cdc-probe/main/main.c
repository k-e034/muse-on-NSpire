/*
 * CDC probe: does a TI-Nspire CX (OS 4.5.5) accept a plain USB CDC device
 * as a Lua asi port?
 *
 * The device is as simple as CDC gets: no IAD, device class 0x02, one
 * communication and one data interface. VID/PID/product come from menuconfig
 * (Probe settings), so one build per identity.
 *
 * The XIAO's user LED (GPIO21, on when low) shows what the host did:
 *   slow blink  - not configured by a host (no enumeration)
 *   steady on   - configured (the host enumerated us)
 *   short off   - data arrived
 * It also echoes what it receives and sends "tick N" every 2 s.
 *
 * Boot log (v2): on the Nspire the LED stayed dark, with no way to see why.
 * The LED now comes on the moment app_main starts, and every boot records
 * its reset reason and how far it got (started / USB up / enumerated) in NVS,
 * last 16 boots. Plug it into a PC afterwards and send "log" to read them.
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_cdc_acm.h"
#include "tusb.h"

static const char *TAG = "probe";

#define LED_GPIO 21
#define LED_ON 0
#define LED_OFF 1

static volatile bool s_got_data;

static const tusb_desc_device_t s_device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_CDC,
    .bDeviceSubClass = 0,
    .bDeviceProtocol = 0,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = CONFIG_PROBE_VID,
    .idProduct = CONFIG_PROBE_PID,
    .bcdDevice = 0x0100,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};

#define CONFIG_TOTAL_LEN (9 + 35 + 23)

static const uint8_t s_config[CONFIG_TOTAL_LEN] = {
    /* Configuration: 2 interfaces, bus powered, 100 mA */
    9, TUSB_DESC_CONFIGURATION, CONFIG_TOTAL_LEN & 0xFF, CONFIG_TOTAL_LEN >> 8,
    2, 1, 0, 0x80, 50,
    /* Interface 0: CDC communication, ACM */
    9, TUSB_DESC_INTERFACE, 0, 0, 1, TUSB_CLASS_CDC, 0x02, 0x00, 4,
    5, 0x24, 0x00, 0x20, 0x01,          /* header, CDC 1.20 */
    5, 0x24, 0x01, 0x00, 1,             /* call management */
    4, 0x24, 0x02, 0x02,                /* ACM: line coding, serial state */
    5, 0x24, 0x06, 0, 1,                /* union: 0 controls 1 */
    7, TUSB_DESC_ENDPOINT, 0x81, TUSB_XFER_INTERRUPT, 8, 0, 16,
    /* Interface 1: CDC data */
    9, TUSB_DESC_INTERFACE, 1, 0, 2, TUSB_CLASS_CDC_DATA, 0, 0, 0,
    7, TUSB_DESC_ENDPOINT, 0x02, TUSB_XFER_BULK, 64, 0, 0,
    7, TUSB_DESC_ENDPOINT, 0x82, TUSB_XFER_BULK, 64, 0, 0,
};

static const char *s_strings[] = {
    (const char[]){0x09, 0x04},     /* English */
    CONFIG_PROBE_MANUFACTURER,
    CONFIG_PROBE_PRODUCT,
    "000001",
    "CDC",
};

/* ---- boot log --------------------------------------------------------- */

#define LOG_N 16
enum { STAGE_STARTED = 1, STAGE_USB_UP = 2, STAGE_MOUNTED = 3 };

typedef struct {
    uint32_t boot;      /* boot counter */
    uint8_t reason;     /* esp_reset_reason_t */
    uint8_t stage;      /* furthest stage reached */
} boot_rec_t;

static boot_rec_t s_log[LOG_N];
static uint32_t s_boots;
static nvs_handle_t s_nvs;

static void log_save(void)
{
    nvs_set_blob(s_nvs, "log", s_log, sizeof(s_log));
    nvs_set_u32(s_nvs, "boots", s_boots);
    nvs_commit(s_nvs);
}

static void log_boot(void)
{
    if (nvs_flash_init() != ESP_OK) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    nvs_open("probe", NVS_READWRITE, &s_nvs);
    size_t len = sizeof(s_log);
    if (nvs_get_blob(s_nvs, "log", s_log, &len) != ESP_OK) memset(s_log, 0, sizeof(s_log));
    nvs_get_u32(s_nvs, "boots", &s_boots);
    s_boots++;
    s_log[s_boots % LOG_N] = (boot_rec_t){ s_boots, (uint8_t)esp_reset_reason(), STAGE_STARTED };
    log_save();
}

static void log_stage(uint8_t stage)
{
    boot_rec_t *r = &s_log[s_boots % LOG_N];
    if (r->stage < stage) {
        r->stage = stage;
        log_save();
    }
}

static const char *reason_name(int r)
{
    switch (r) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "int-wdt";
    case ESP_RST_TASK_WDT: return "task-wdt";
    case ESP_RST_WDT: return "wdt";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_USB: return "usb";
    case ESP_RST_EXT: return "ext";
    default: return "other";
    }
}

static void send_log(int itf)
{
    static const char *const stages[] = { "-", "started", "usb-up", "ENUMERATED" };
    char line[64];
    int len = snprintf(line, sizeof(line), "boots so far: %lu (this one included)\r\n",
                       (unsigned long)s_boots);
    tinyusb_cdcacm_write_queue(itf, (const uint8_t *)line, len);
    for (uint32_t b = s_boots > LOG_N ? s_boots - LOG_N + 1 : 1; b <= s_boots; b++) {
        boot_rec_t *r = &s_log[b % LOG_N];
        if (r->boot != b) continue;
        len = snprintf(line, sizeof(line), "#%lu %s, reached %s\r\n", (unsigned long)r->boot,
                       reason_name(r->reason), r->stage < 4 ? stages[r->stage] : "?");
        tinyusb_cdcacm_write_queue(itf, (const uint8_t *)line, len);
        tinyusb_cdcacm_write_flush(itf, pdMS_TO_TICKS(50));
    }
    tinyusb_cdcacm_write_flush(itf, pdMS_TO_TICKS(50));
}

/* ---- CDC ---------------------------------------------------------------- */

static void on_rx(int itf, cdcacm_event_t *event)
{
    uint8_t buf[CONFIG_TINYUSB_CDC_RX_BUFSIZE + 1];
    size_t n = 0;
    if (tinyusb_cdcacm_read(itf, buf, CONFIG_TINYUSB_CDC_RX_BUFSIZE, &n) != ESP_OK || !n) {
        return;
    }
    s_got_data = true;
    buf[n] = 0;
    ESP_LOGI(TAG, "rx %u bytes: %s", (unsigned)n, (char *)buf);
    if (strncmp((char *)buf, "log", 3) == 0) {
        send_log(itf);
        return;
    }
    tinyusb_cdcacm_write_queue(itf, (const uint8_t *)"echo: ", 6);
    tinyusb_cdcacm_write_queue(itf, buf, n);
    tinyusb_cdcacm_write_flush(itf, 0);
}

void app_main(void)
{
    /* LED on at once: "it has power and the app is running" */
    gpio_reset_pin(LED_GPIO);
    gpio_set_direction(LED_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(LED_GPIO, LED_ON);
    log_boot();

    tinyusb_config_t cfg = TINYUSB_DEFAULT_CONFIG();
    cfg.descriptor.device = &s_device;
    cfg.descriptor.string = s_strings;
    cfg.descriptor.string_count = sizeof(s_strings) / sizeof(s_strings[0]);
    cfg.descriptor.full_speed_config = s_config;
    ESP_ERROR_CHECK(tinyusb_driver_install(&cfg));

    tinyusb_config_cdcacm_t acm = {
        .cdc_port = TINYUSB_CDC_ACM_0,
        .callback_rx = on_rx,
    };
    ESP_ERROR_CHECK(tinyusb_cdcacm_init(&acm));
    log_stage(STAGE_USB_UP);
    ESP_LOGI(TAG, "plain CDC as %04x:%04x \"%s\"", CONFIG_PROBE_VID, CONFIG_PROBE_PID,
             CONFIG_PROBE_PRODUCT);

    unsigned tick = 0;
    for (int ms = 0;; ms += 100) {
        bool mounted = tud_mounted();
        if (mounted) log_stage(STAGE_MOUNTED);
        if (s_got_data) {
            s_got_data = false;
            gpio_set_level(LED_GPIO, LED_OFF);
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        gpio_set_level(LED_GPIO, mounted ? LED_ON : ((ms / 500) % 2 ? LED_ON : LED_OFF));
        if (mounted && ms % 2000 == 0) {
            char line[32];
            int len = snprintf(line, sizeof(line), "tick %u\r\n", tick++);
            tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0, (const uint8_t *)line, len);
            tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, 0);
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
