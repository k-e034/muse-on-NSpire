/*
 * USB <-> UART bridge for the TI-Nspire CX dock connector.
 *
 * First use: read the calculator's boot log on a PC, which confirms the dock
 * pins, the voltage and the speed before any Ndless code is written
 * (hackspire: the calculator logs to this UART while starting up, 115200 8N1).
 *
 *   XIAO D5 (GPIO6) = S3 RX  <- calculator TX (dock pin 23, per the CX II table)
 *   XIAO D4 (GPIO5) = S3 TX  -> calculator RX (dock pin 24)
 *   GND             = calculator GND (dock pin 5, 8 or 22)
 *
 * The USB side is a plain CDC device (as in cdc-probe). The baud rate follows
 * what the PC terminal sets (line coding); it starts at 115200.
 * The user LED (GPIO21, on when low) stays on while enumerated and blinks off
 * when bytes pass in either direction.
 *
 * Only 3.3 V levels: measure the calculator's TX before wiring it.
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_cdc_acm.h"
#include "tusb.h"

static const char *TAG = "bridge";

#define LED_GPIO 21
#define LED_ON 0
#define LED_OFF 1
#define CALC_UART UART_NUM_1
#define CALC_TX_GPIO 5
#define CALC_RX_GPIO 6
#define CALC_BAUD 115200

static volatile bool s_activity;

static const tusb_desc_device_t s_device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_CDC,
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
    9, TUSB_DESC_CONFIGURATION, CONFIG_TOTAL_LEN & 0xFF, CONFIG_TOTAL_LEN >> 8,
    2, 1, 0, 0x80, 50,
    9, TUSB_DESC_INTERFACE, 0, 0, 1, TUSB_CLASS_CDC, 0x02, 0x00, 4,
    5, 0x24, 0x00, 0x20, 0x01,
    5, 0x24, 0x01, 0x00, 1,
    4, 0x24, 0x02, 0x02,
    5, 0x24, 0x06, 0, 1,
    7, TUSB_DESC_ENDPOINT, 0x81, TUSB_XFER_INTERRUPT, 8, 0, 16,
    9, TUSB_DESC_INTERFACE, 1, 0, 2, TUSB_CLASS_CDC_DATA, 0, 0, 0,
    7, TUSB_DESC_ENDPOINT, 0x02, TUSB_XFER_BULK, 64, 0, 0,
    7, TUSB_DESC_ENDPOINT, 0x82, TUSB_XFER_BULK, 64, 0, 0,
};

static const char *s_strings[] = {
    (const char[]){0x09, 0x04},
    CONFIG_PROBE_MANUFACTURER,
    "Nspire UART bridge",
    "000002",
    "CDC",
};

/* PC -> calculator */
static void on_rx(int itf, cdcacm_event_t *event)
{
    uint8_t buf[CONFIG_TINYUSB_CDC_RX_BUFSIZE];
    size_t n = 0;
    if (tinyusb_cdcacm_read(itf, buf, sizeof(buf), &n) == ESP_OK && n) {
        uart_write_bytes(CALC_UART, buf, n);
        s_activity = true;
    }
}

static void on_line_coding(int itf, cdcacm_event_t *event)
{
    uint32_t baud = event->line_coding_changed_data.p_line_coding->bit_rate;
    if (baud >= 1200 && baud <= 921600) {
        uart_set_baudrate(CALC_UART, baud);
        ESP_LOGI(TAG, "baud %lu", (unsigned long)baud);
    }
}

/* calculator -> PC */
static void uart_task(void *arg)
{
    uint8_t buf[256];
    for (;;) {
        int n = uart_read_bytes(CALC_UART, buf, sizeof(buf), pdMS_TO_TICKS(20));
        if (n > 0) {
            s_activity = true;
            if (tud_mounted()) {
                tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0, buf, n);
                tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, pdMS_TO_TICKS(20));
            }
        }
    }
}

void app_main(void)
{
    gpio_reset_pin(LED_GPIO);
    gpio_set_direction(LED_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(LED_GPIO, LED_ON);

    uart_config_t uc = {
        .baud_rate = CALC_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(CALC_UART, 4096, 1024, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(CALC_UART, &uc));
    ESP_ERROR_CHECK(uart_set_pin(CALC_UART, CALC_TX_GPIO, CALC_RX_GPIO,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    /* keep RX idle-high if nothing is wired yet */
    gpio_set_pull_mode(CALC_RX_GPIO, GPIO_PULLUP_ONLY);

    tinyusb_config_t cfg = TINYUSB_DEFAULT_CONFIG();
    cfg.descriptor.device = &s_device;
    cfg.descriptor.string = s_strings;
    cfg.descriptor.string_count = sizeof(s_strings) / sizeof(s_strings[0]);
    cfg.descriptor.full_speed_config = s_config;
    ESP_ERROR_CHECK(tinyusb_driver_install(&cfg));

    tinyusb_config_cdcacm_t acm = {
        .cdc_port = TINYUSB_CDC_ACM_0,
        .callback_rx = on_rx,
        .callback_line_coding_changed = on_line_coding,
    };
    ESP_ERROR_CHECK(tinyusb_cdcacm_init(&acm));
    xTaskCreate(uart_task, "uart", 4096, NULL, 5, NULL);
    ESP_LOGI(TAG, "bridge up: UART1 tx=%d rx=%d %d baud", CALC_TX_GPIO, CALC_RX_GPIO, CALC_BAUD);

    for (int ms = 0;; ms += 50) {
        bool mounted = tud_mounted();
        if (s_activity) {
            s_activity = false;
            gpio_set_level(LED_GPIO, LED_OFF);
            vTaskDelay(pdMS_TO_TICKS(30));
        }
        gpio_set_level(LED_GPIO, mounted ? LED_ON : ((ms / 500) % 2 ? LED_ON : LED_OFF));
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
