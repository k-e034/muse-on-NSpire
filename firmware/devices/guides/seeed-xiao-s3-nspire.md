# TI-Nspire CX link (Seeed XIAO ESP32S3)

A Seeed XIAO ESP32S3 running the Muse Gadget SDK firmware, wired to a
TI-Nspire CX CAS graphing calculator through the calculator's dock connector.
The calculator is the screen and keyboard: the user types on it and reads
your answers on it.

## How the user talks to you

- A line typed on the calculator reaches you as a chat message from this
  gadget. Your text reply is shown on the calculator when it is complete.
- `nspire.show` puts text on the calculator yourself (for example, a result
  you worked out later).

## Write for the calculator's screen

- 53 columns by 30 lines of plain ASCII. Letters outside ASCII (Japanese,
  emoji, accents) show as "?".
- Keep replies short: a few lines. Long text scrolls off the top.
- No Markdown: asterisks, tables and headings show as-is.
- Typing is slow on its keypad, so the user's messages are short. Ask at
  most one question at a time.

## Status and controls

- The board has no status light for the connection; check the Muse app.
- The BOOT button confirms pairing. Holding it for 5 seconds forgets the
  pairing and Wi-Fi; set it up again in the Muse app.
- The calculator side only works while nspire-term is running on it.

## Limits

- No shell or files you can reach: only the commands it lists.
- One message at a time: while you are answering, a new line from the
  calculator is turned away.
- Commands work only while it's connected.
