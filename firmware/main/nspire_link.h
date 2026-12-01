/*
 * A TI-Nspire CX as this gadget's screen and keyboard.
 *
 * The calculator runs nspire-term (Ndless) and talks over its dock connector
 * UART (pins 23 TX / 24 RX / 5 GND, 115200 8N1, 3.3 V) to UART1 here. Lines:
 *   calculator -> gadget   "@U <text>"  the user's line: sent to Muse as a chat turn
 *                          "@I"         the user is typing: hold output
 *                          "@Q"         nspire-term quit
 *                          "@A"         the last "@M" line is drawn: send the next
 *   gadget -> calculator   "@M <text>"  a line to show (ASCII, wrapped to the screen)
 * The calculator's TX also carries the OS's own log lines; only '@' lines count.
 *
 * Muse's reply to a turn comes back over POST /chat/subscribe (NDJSON) and is
 * shown when complete. Muse can also show text itself with nspire.show.
 */
#pragma once

#include <stdbool.h>
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

void nspire_link_start(void);
bool nspire_link_handles(const char *command);
cJSON *nspire_link_command(const char *command, cJSON *params);

#ifdef __cplusplus
}
#endif
