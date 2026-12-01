/*
 * nspire-term: the calculator side of the Nspire <-> ESP32-S3 link.
 *
 * Runs under Ndless on a TI-Nspire CX (OS 4.5.5.79). Talks over the dock
 * connector UART (pins 23 TX / 24 RX / 5 GND, 115200 8N1, 3.3 V) - checked
 * on this calculator by reading its boot log through the S3 (2026-11-30).
 *
 * Line protocol (one line per message, '\n' terminated):
 *   S3 -> calculator   "@M <text>"   show a line
 *   calculator -> S3   "@I"          the user is typing: hold your output
 *                      "@U <text>"   the user's line; output may resume
 *                      "@Q"          the program is quitting
 *                      "@A"          the last "@M" line is drawn: send the next
 * The calculator's TX also carries the OS's own log lines, so the S3 must
 * act only on lines that start with '@'.
 *
 * Why "@I": while nio_fgets waits for the keyboard, nothing reads the UART,
 * and its small receive FIFO would overflow. The S3 queues instead.
 *
 * Keys: any key starts a line (Enter sends it), ESC quits.
 */
#include <os.h>
#include <nspireio/nspireio.h>
#include <string.h>

#define UART_DR ((volatile unsigned *)0x90020000)

static nio_console csl;

static void send_line(const char *prefix, const char *text)
{
    uart_puts(prefix);
    if (text) {
        uart_putchar(' ');
        uart_puts(text);
    }
    uart_putchar('\n');
}

/* uart_getchar() in nspire-io echoes what it reads; this does not. */
static int uart_read_byte(void)
{
    if (!uart_ready()) return -1;
    return (int)(*UART_DR & 0xFF);
}

static void handle_line(char *line)
{
    if (strncmp(line, "@M", 2) == 0) {
        const char *text = line[2] == ' ' ? line + 3 : line + 2;
        nio_fprintf(&csl, "%s\n", text);
        /*
         * Drawn: the S3 may send the next line. While a line is drawn (and
         * the screen scrolls) nothing reads the UART; lines sent meanwhile
         * overran the FIFO and long replies lost bursts ("againhat",
         * "jumpsr", 2026-12-01). Pacing alone didn't stop it.
         */
        send_line("@A", NULL);
    }
    /* anything else is ignored */
}

int main(void)
{
    char rx[512];
    int rx_len = 0;
    char input[200];

    nio_init(&csl, NIO_MAX_COLS, NIO_MAX_ROWS, 0, 0, NIO_COLOR_BLACK, NIO_COLOR_WHITE, true);
    nio_set_default(&csl);
    nio_fprintf(&csl, "nspire-term: any key to type, ESC to quit\n");
    wait_no_key_pressed();
    send_line("@U", "(nspire-term started)");

    for (;;) {
        int c;
        while ((c = uart_read_byte()) >= 0) {
            if (c == '\r') continue;
            if (c == '\n') {
                rx[rx_len] = 0;
                handle_line(rx);
                rx_len = 0;
            } else if (rx_len < (int)sizeof(rx) - 1) {
                rx[rx_len++] = (char)c;
            }
        }
        if (isKeyPressed(KEY_NSPIRE_ESC)) break;
        if (any_key_pressed()) {
            send_line("@I", NULL);
            nio_fprintf(&csl, "> ");
            /*
             * ESC while typing ends nio_fgets with NULL. Ignoring that sent
             * whatever was left in input and stayed in the program, so it
             * took a second ESC to quit. ESC quits from here too; "@Q"
             * also releases the S3's hold.
             */
            input[0] = 0;
            if (!nio_fgets(input, sizeof(input), &csl)) break;
            size_t n = strlen(input);
            while (n && (input[n - 1] == '\n' || input[n - 1] == '\r')) input[--n] = 0;
            send_line("@U", input);
            wait_no_key_pressed();
        }
        /* The UART's receive FIFO is small: a 50-character line at
         * 115200 baud arrives in about 5 ms. Polling every 10 ms dropped
         * replies (2026-11-30); poll every millisecond. */
        msleep(1);
    }

    send_line("@Q", NULL);
    nio_free(&csl);
    return 0;
}
