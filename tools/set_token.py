"""Set the Muse Gadgets SDK token on the S3 over its USB console.

    py -3.13 set_token.py

Asks for the token without echoing it, sends ">sdk_token=..." to the
firmware's console, and prints only the firmware's "@sdk_token ..." reply.
The token is not printed or stored anywhere by this script.
"""
import getpass
import sys
import time

import serial
import serial.tools.list_ports as L


def find_port() -> str:
    for p in L.comports():
        # the S3's own USB-Serial-JTAG (the Muse firmware's console)
        if p.vid == 0x303A and p.pid == 0x1001:
            return p.device
    raise SystemExit("S3 console (303A:1001) not found")


def main() -> int:
    port = find_port()
    token = getpass.getpass("SDK token (mgst_..., not shown): ").strip()
    if not token.startswith("mgst_"):
        print("that does not look like an mgst_ token; nothing sent")
        return 1
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = port, 115200, 0.2
    s.dtr = s.rts = False          # opening must not reset the board
    s.open()
    s.write((">sdk_token=" + token + "\n").encode())
    token = None
    deadline = time.time() + 5
    buf = b""
    while time.time() < deadline:
        buf += s.read(512)
        for line in buf.split(b"\n"):
            if b"@sdk_token" in line:
                print(line.decode(errors="replace").strip())
                s.close()
                return 0 if b"ok" in line else 1
    s.close()
    print("no @sdk_token reply within 5 s")
    return 1


if __name__ == "__main__":
    sys.exit(main())
