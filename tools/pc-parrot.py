"""Stand-in for the Muse side while testing nspire-term through the S3 bridge.

    py -3.13 pc-parrot.py [COMx]

The S3 (uart-bridge firmware) passes the calculator's UART straight through
to this PC. This script plays the S3's future role: it picks the "@" lines
out of the calculator's traffic (the OS logs on the same wire), answers each
"@U" line with "@M" lines, and holds its output between "@I" and "@U".
"""
import sys
import time

import serial
import serial.tools.list_ports as L


def find_port() -> str:
    for p in L.comports():
        if p.vid == 0x303A and p.pid == 0x4001:
            return p.device
    raise SystemExit("S3 bridge not found")


def main() -> int:
    port = sys.argv[1] if len(sys.argv) > 1 else find_port()
    s = serial.Serial(port, 115200, timeout=0.1)
    print("listening on", port, flush=True)
    held, queue, buf = False, [], b""
    while True:
        buf += s.read(512)
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            text = line.decode("utf-8", "replace").rstrip("\r")
            if not text.startswith("@"):
                if text.strip():
                    print("  (os) " + text, flush=True)
                continue
            print("calc: " + text, flush=True)
            if text == "@I":
                held = True
            elif text.startswith("@U"):
                held = False
                said = text[3:]
                queue.append("@M you said: " + said)
                queue.append("@M (" + time.strftime("%H:%M:%S") + ")")
            elif text == "@Q":
                print("calculator quit", flush=True)
        if not held and queue:
            for q in queue:
                s.write((q + "\n").encode())
                print("  -> " + q, flush=True)
            queue.clear()


if __name__ == "__main__":
    raise SystemExit(main())
