/*
 * A TI-Nspire CX as this gadget's screen and keyboard (nspire_link.h).
 *
 * Tasks:
 *   nspire_rx    reads the calculator's UART, picks out its '@' lines
 *   nspire_tx    writes queued "@M" lines, holding them while the user types
 *   nspire_chat  one Muse chat turn at a time: POST /chat/subscribe (NDJSON
 *                replies), then POST /chat/stream (the user's line), then waits
 *                for the assistant message that answers it
 * Request callbacks run on the session task, so they only copy what arrives
 * onto a queue; the chat task does the parsing.
 */
#include "nspire_link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "identity.h"
#include "noise_control.h"

static const char *TAG = "nspire";

#define NS_UART UART_NUM_1
#define CALC_LINE_MAX 512                    /* a calculator line */
#define ROW_MAX (16 * 1024)             /* an NDJSON reply line; longer ones (approvals.snapshot) are cut and skipped */
#define REPLY_MAX 4096                  /* reply text kept */
#define TURN_TIMEOUT_US (60 * 1000000LL)

enum { SLOT_POST, SLOT_SUB };

typedef struct {
    uint32_t gen;
    uint8_t slot;
    int status;
    bool end;
    size_t len;
    char *data;     /* malloc'd, may be NULL */
} req_ev_t;

static QueueHandle_t s_out;         /* char *: lines for the calculator, without "@M " */
static QueueHandle_t s_turns;       /* char *: the user's lines, for Muse */
static QueueHandle_t s_req_ev;      /* req_ev_t: what the session task received */
static volatile bool s_hold;        /* the user is typing */
static volatile uint32_t s_gen;     /* current turn; events of older ones are dropped */
static SemaphoreHandle_t s_ack;     /* given on "@A": the calculator drew the last line */

/* An older nspire-term never acknowledges: don't stall on it. */
#define ACK_TIMEOUT_MS 500

/* ---- text for a 53-column, ASCII-only screen ------------------------------- */

/* UTF-8 -> ASCII: a few typographic marks map over, anything else becomes '?'. */
static void to_ascii(const char *in, char *out, size_t cap)
{
    size_t k = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p && k + 4 < cap) {
        if (*p < 0x80) {
            out[k++] = (char)*p++;
            continue;
        }
        unsigned cp = 0;
        int extra = (*p >= 0xF0) ? 3 : (*p >= 0xE0) ? 2 : (*p >= 0xC0) ? 1 : 0;
        cp = *p++ & (0x3F >> extra);
        for (int i = 0; i < extra && (*p & 0xC0) == 0x80; i++) cp = (cp << 6) | (*p++ & 0x3F);
        const char *rep = "?";
        switch (cp) {
        case 0x2018: case 0x2019: rep = "'"; break;
        case 0x201C: case 0x201D: rep = "\""; break;
        case 0x2013: case 0x2014: rep = "-"; break;
        case 0x2026: rep = "..."; break;
        case 0x00A0: rep = " "; break;
        case 0x2022: rep = "*"; break;
        }
        for (const char *r = rep; *r && k + 1 < cap; r++) out[k++] = *r;
    }
    out[k] = 0;
}

static void queue_line(const char *line)
{
    char *copy = strdup(line);
    if (copy && xQueueSend(s_out, &copy, 0) != pdTRUE) free(copy);
}

/* Wraps text at word boundaries and queues it. Returns the number of lines. */
static int show_text(const char *prefix, const char *text)
{
    size_t cap = strlen(text) * 3 + strlen(prefix) + 8;
    char *ascii = malloc(cap);
    if (!ascii) return 0;
    size_t plen = strlen(prefix);
    memcpy(ascii, prefix, plen);
    to_ascii(text, ascii + plen, cap - plen);

    const int width = CONFIG_NSPIRE_LINK_WRAP;
    int lines = 0;
    char line[CONFIG_NSPIRE_LINK_WRAP + 1];
    const char *p = ascii;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t para = nl ? (size_t)(nl - p) : strlen(p);
        if (para == 0) {
            queue_line("");
            lines++;
        }
        while (para > 0) {
            size_t take = para <= (size_t)width ? para : (size_t)width;
            if (take < para) {
                size_t sp = take;
                while (sp > 0 && p[sp] != ' ') sp--;
                if (sp > 0) take = sp;
            }
            memcpy(line, p, take);
            line[take] = 0;
            queue_line(line);
            lines++;
            p += take;
            para -= take;
            while (para > 0 && *p == ' ') { p++; para--; }
        }
        if (nl) p = (*p == '\n') ? p + 1 : p;
        else break;
    }
    free(ascii);
    return lines;
}

/* ---- UART ------------------------------------------------------------------ */

static void tx_task(void *arg)
{
    for (;;) {
        char *line;
        if (xQueuePeek(s_out, &line, pdMS_TO_TICKS(100)) != pdTRUE) continue;
        if (s_hold) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        xQueueReceive(s_out, &line, 0);
        /*
         * Paced: the calculator reads its UART by polling and its receive
         * FIFO is small. Sent whole, replies longer than a few words were
         * lost (2026-11-30). A slice of 12 bytes every 10 ms stays under
         * the FIFO even if nspire-term misses a poll.
         */
        size_t len = strlen(line);
        char *msg = malloc(len + 5);
        if (msg) {
            int n = snprintf(msg, len + 5, "@M %s\n", line);
            xSemaphoreTake(s_ack, 0);   /* drop a stale ack */
            for (int i = 0; i < n; i += 12) {
                uart_write_bytes(NS_UART, msg + i, n - i < 12 ? n - i : 12);
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            free(msg);
            /*
             * Wait until it's drawn. Pacing alone still lost bursts in
             * long replies: while nspire-term draws and scrolls, it doesn't
             * read the UART, and the next line overran its FIFO
             * (2026-12-01).
             */
            xSemaphoreTake(s_ack, pdMS_TO_TICKS(ACK_TIMEOUT_MS));
        }
        free(line);
    }
}

static void handle_calc_line(char *line)
{
    if (line[0] != '@') return;     /* the OS's own log lines */
    if (strcmp(line, "@A") == 0) {
        xSemaphoreGive(s_ack);
    } else if (strcmp(line, "@I") == 0) {
        s_hold = true;
    } else if (strncmp(line, "@U", 2) == 0) {
        s_hold = false;
        const char *text = line[2] == ' ' ? line + 3 : line + 2;
        if (!*text) return;
        ESP_LOGI(TAG, "user: %s", text);
        /* nspire-term announces itself on start; that's not for Muse */
        if (!strcmp(text, "(nspire-term started)")) {
            show_text("", "(linked to the Muse gadget. Type to talk to Muse.)");
            return;
        }
        char *copy = strdup(text);
        if (!copy) return;
        /* the newest line wins: it replaces one still waiting */
        char *old;
        if (xQueueReceive(s_turns, &old, 0) == pdTRUE) free(old);
        if (xQueueSend(s_turns, &copy, 0) != pdTRUE) free(copy);
    } else if (strcmp(line, "@Q") == 0) {
        s_hold = false;
        ESP_LOGI(TAG, "nspire-term quit");
    }
}

static void rx_task(void *arg)
{
    char line[CALC_LINE_MAX];
    size_t len = 0;
    uint8_t buf[128];
    for (;;) {
        int n = uart_read_bytes(NS_UART, buf, sizeof(buf), pdMS_TO_TICKS(50));
        for (int i = 0; i < n; i++) {
            char c = (char)buf[i];
            if (c == '\r') continue;
            if (c == '\n') {
                line[len] = 0;
                handle_calc_line(line);
                len = 0;
            } else if (len + 1 < sizeof(line)) {
                line[len++] = c;
            }
        }
    }
}

/* ---- Muse chat turn -------------------------------------------------------- */

static void on_req(void *ctx, int status, const uint8_t *data, size_t len, bool end)
{
    req_ev_t ev = {
        .gen = (uint32_t)((uintptr_t)ctx >> 1),
        .slot = (uint8_t)((uintptr_t)ctx & 1),
        .status = status,
        .end = end || status < 0,
        .len = len,
        .data = NULL,
    };
    if (ev.gen != s_gen) return;
    if (len) {
        ev.data = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
        if (!ev.data) return;
        memcpy(ev.data, data, len);
    }
    if (xQueueSend(s_req_ev, &ev, 0) != pdTRUE) free(ev.data);
}

typedef struct {
    char id[96];            /* our user message's id, from /chat/stream's ack */
    char delta_msg[96];     /* the assistant message being streamed */
    char delta_reply_to[96];
    char *delta_text;       /* REPLY_MAX */
    char pend_reply_to[96]; /* a final reply seen before the ack */
    char *pend_text;
    bool user_seen;         /* our message showed up on the stream (message.user) */
    char reply_msg[96];     /* the assistant message that started after it */
    bool done;
} turn_t;

static const char *str_of(cJSON *o, const char *key)
{
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(o, key));
    return s ? s : "";
}

static void finish_with(turn_t *t, const char *text)
{
    show_text("Muse: ", text && *text ? text : "(empty reply)");
    t->done = true;
}

static void handle_row(turn_t *t, const char *row, size_t len)
{
    /* Rows over ROW_MAX (approvals.snapshot) arrive cut and fail to parse:
     * none of them is a reply. */
    cJSON *root = cJSON_ParseWithLength(row, len);
    if (!root) return;
    if (strcmp(str_of(root, "type"), "event") != 0) goto out;
    const char *event = str_of(root, "event_name");
    if (!*event) event = str_of(root, "event");
    cJSON *payload = cJSON_GetObjectItem(root, "payload");
    if (!cJSON_IsObject(payload)) payload = root;
    const char *msg = str_of(payload, "message_id");
    if (!*msg) msg = str_of(payload, "id");
    const char *reply_to = str_of(payload, "reply_to_message_id");
    if (!*reply_to) reply_to = str_of(payload, "parent_message_id");
    const char *text = str_of(payload, "display_text");
    if (!*text) text = str_of(payload, "content");
    if (!*text) text = str_of(payload, "text");
    cJSON *ready_item = cJSON_GetObjectItem(payload, "display_text_ready");
    bool ready = !ready_item || cJSON_IsTrue(ready_item);

    bool start = !strcmp(event, "delta.message_start");
    bool append = !strcmp(event, "delta.text_append");
    bool done = !strcmp(event, "delta.message_done");
    bool full = !strcmp(event, "message.assistant");

    /*
     * Which reply is ours. Measured (2026-11-30): the assistant's rows never
     * name our message. reply_to_message_id carries the assistant message's
     * own id ("assistant-msg-..."). What ties them is order: message.user
     * with our id, then delta.message_start of the answer, its
     * delta.text_append rows, and delta.message_done.
     */
    if (!strcmp(event, "message.user") && (!t->id[0] || !strcmp(msg, t->id))) {
        t->user_seen = true;
        goto out;
    }
    if (start && t->user_seen && !t->reply_msg[0]) {
        strlcpy(t->reply_msg, msg, sizeof(t->reply_msg));
        t->delta_text[0] = 0;
        goto out;
    }
    if (t->reply_msg[0] && !strcmp(msg, t->reply_msg)) {
        if (append) {
            strlcat(t->delta_text, text, REPLY_MAX);
        } else if (done) {
            finish_with(t, *text ? text : t->delta_text);
        } else if (full && ready) {
            finish_with(t, *text ? text : t->delta_text);
        }
        goto out;
    }
    if (start || append) {
        if (strcmp(t->delta_msg, msg) != 0) {
            strlcpy(t->delta_msg, msg, sizeof(t->delta_msg));
            t->delta_reply_to[0] = 0;
            t->delta_text[0] = 0;
        }
        if (*reply_to) strlcpy(t->delta_reply_to, reply_to, sizeof(t->delta_reply_to));
        if (append) strlcat(t->delta_text, text, REPLY_MAX);
        goto out;
    }
    if (!(done || (full && ready))) goto out;
    const char *final_text = text;
    const char *final_reply_to = reply_to;
    if (!strcmp(msg, t->delta_msg)) {
        if (!*final_text) final_text = t->delta_text;
        if (!*final_reply_to) final_reply_to = t->delta_reply_to;
    }
    if (!*final_text) goto out;
    if (t->id[0]) {
        if (!strcmp(final_reply_to, t->id)) finish_with(t, final_text);
    } else {
        /* the reply raced ahead of the ack: keep it until we know our id */
        strlcpy(t->pend_reply_to, final_reply_to, sizeof(t->pend_reply_to));
        strlcpy(t->pend_text, final_text, REPLY_MAX);
    }
out:
    cJSON_Delete(root);
}

static void parse_ack(turn_t *t, const char *body, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(body, len);
    if (!root) return;
    cJSON *result = cJSON_GetObjectItem(root, "result");
    const char *id = str_of(cJSON_IsObject(result) ? result : root, "message_id");
    strlcpy(t->id, id, sizeof(t->id));
    if (!t->id[0]) ESP_LOGW(TAG, "ack without message_id: %.160s", body);
    cJSON_Delete(root);
    if (t->id[0] && t->pend_text[0] && !strcmp(t->pend_reply_to, t->id)) {
        finish_with(t, t->pend_text);
    }
}

static void run_turn(const char *text)
{
    static const char *const sub_hdrs[] = { "x-app-id", "hatch-web", "Content-Type", "application/json",
                                            "Accept", "application/x-ndjson", NULL };
    static const char *const post_hdrs[] = { "Content-Type", "application/json",
                                             "Accept", "application/json", NULL };
    uint32_t gen = ++s_gen;
    turn_t t = {0};
    t.delta_text = heap_caps_calloc(1, REPLY_MAX, MALLOC_CAP_SPIRAM);
    t.pend_text = heap_caps_calloc(1, REPLY_MAX, MALLOC_CAP_SPIRAM);
    char *row = heap_caps_malloc(ROW_MAX, MALLOC_CAP_SPIRAM);
    char *ack = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM);
    size_t row_len = 0, ack_len = 0;
    int64_t sub = 0, post = 0;
    if (!t.delta_text || !t.pend_text || !row || !ack) {
        show_text("", "(out of memory)");
        goto out;
    }

    sub = noise_ctrl_req_open("POST", "/chat/subscribe", sub_hdrs, false, on_req,
                              (void *)(uintptr_t)(gen << 1 | SLOT_SUB));
    if (!sub || !noise_ctrl_req_send(sub, "{}", 2, true, 500)) {
        show_text("", "(Muse isn't connected)");
        goto out;
    }
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "node_id", identity_node_id());
    cJSON_AddStringToObject(body, "message", text);
    cJSON_AddStringToObject(body, "output_modality", "text");
    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    post = json ? noise_ctrl_req_open("POST", "/chat/stream", post_hdrs, false, on_req,
                                      (void *)(uintptr_t)(gen << 1 | SLOT_POST)) : 0;
    bool sent = post && noise_ctrl_req_send(post, json, strlen(json), true, 500);
    free(json);
    if (!sent) {
        show_text("", "(couldn't send to Muse)");
        goto out;
    }
    show_text("", "(sent; waiting for Muse...)");

    int64_t deadline = esp_timer_get_time() + TURN_TIMEOUT_US;
    while (!t.done && esp_timer_get_time() < deadline) {
        if (uxQueueMessagesWaiting(s_turns)) {
            ESP_LOGI(TAG, "a new line arrived: dropping this turn");
            goto out;
        }
        req_ev_t ev;
        if (xQueueReceive(s_req_ev, &ev, pdMS_TO_TICKS(500)) != pdTRUE) continue;
        if (ev.gen != gen) {
            free(ev.data);
            continue;
        }
        if (ev.slot == SLOT_POST) {
            if (ev.status >= 300 || ev.status < 0) {
                char why[48];
                snprintf(why, sizeof(why), "(Muse refused the message: %d)", ev.status);
                show_text("", why);
                free(ev.data);
                goto out;
            }
            if (ev.len && ack_len + ev.len < 2048) {
                memcpy(ack + ack_len, ev.data, ev.len);
                ack_len += ev.len;
            }
            if (ev.end) {
                post = 0;
                parse_ack(&t, ack, ack_len);
            }
        } else {
            for (size_t i = 0; i < ev.len && !t.done; i++) {
                char c = ev.data[i];
                if (c == '\n') {
                    handle_row(&t, row, row_len);
                    row_len = 0;
                } else if (row_len < ROW_MAX) {
                    row[row_len++] = c;
                }
            }
            if (ev.end && !t.done) {
                ESP_LOGW(TAG, "subscribe ended (status %d)", ev.status);
                sub = 0;
                if (row_len) handle_row(&t, row, row_len);
                if (!t.done) show_text("", "(Muse's reply stream closed)");
                free(ev.data);
                goto out;
            }
        }
        free(ev.data);
    }
    if (!t.done) show_text("", "(no answer from Muse in 60 s; see the Muse app)");
out:
    s_gen++;                    /* drop whatever of this turn is still coming */
    if (sub) noise_ctrl_req_cancel(sub);
    if (post) noise_ctrl_req_cancel(post);
    free(t.delta_text);
    free(t.pend_text);
    free(row);
    free(ack);
}

static void chat_task(void *arg)
{
    for (;;) {
        char *text;
        if (xQueueReceive(s_turns, &text, portMAX_DELAY) == pdTRUE) {
            run_turn(text);
            free(text);
        }
    }
}

/* ---- public ------------------------------------------------------------- */

void nspire_link_start(void)
{
    uart_config_t uc = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    if (uart_driver_install(NS_UART, 4096, 2048, 0, NULL, 0) != ESP_OK
        || uart_param_config(NS_UART, &uc) != ESP_OK
        || uart_set_pin(NS_UART, CONFIG_NSPIRE_LINK_TX_GPIO, CONFIG_NSPIRE_LINK_RX_GPIO,
                        UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) {
        ESP_LOGE(TAG, "UART setup failed; no calculator link");
        return;
    }
    /* idle-high if no calculator is wired */
    gpio_set_pull_mode(CONFIG_NSPIRE_LINK_RX_GPIO, GPIO_PULLUP_ONLY);
    s_ack = xSemaphoreCreateBinary();
    s_out = xQueueCreate(64, sizeof(char *));
    s_turns = xQueueCreate(1, sizeof(char *));
    s_req_ev = xQueueCreate(32, sizeof(req_ev_t));
    xTaskCreate(rx_task, "nspire_rx", 4096, NULL, 4, NULL);
    xTaskCreate(tx_task, "nspire_tx", 3072, NULL, 4, NULL);
    xTaskCreateWithCaps(chat_task, "nspire_chat", 8192, NULL, 4, NULL, MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "calculator link on UART1 tx=%d rx=%d", CONFIG_NSPIRE_LINK_TX_GPIO,
             CONFIG_NSPIRE_LINK_RX_GPIO);
}

bool nspire_link_handles(const char *command)
{
    return !strcmp(command, "nspire.show");
}

cJSON *nspire_link_command(const char *command, cJSON *params)
{
    cJSON *result = cJSON_CreateObject();
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(params, "text"));
    if (!text || !*text) {
        cJSON_AddBoolToObject(result, "ok", false);
        cJSON *error = cJSON_AddObjectToObject(result, "error");
        cJSON_AddStringToObject(error, "code", "missing_param");
        cJSON_AddStringToObject(error, "message", "text is required");
        return result;
    }
    int lines = show_text("", text);
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON *payload = cJSON_AddObjectToObject(result, "payload");
    cJSON_AddNumberToObject(payload, "lines", lines);
    cJSON_AddBoolToObject(payload, "held_while_typing", s_hold);
    return result;
}
