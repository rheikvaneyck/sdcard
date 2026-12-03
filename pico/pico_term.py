#!/usr/bin/env python3
"""Talk to sdpico over USB serial (lesson 17): pico_term.py <cmds> [startup_wait_s]
   Sends each character of <cmds> and prints output until the "[x: ...]" line."""
import os, sys, termios, time, select

def read_until(fd, marker=None, timeout=10.0):
    out, end = b"", time.time() + timeout
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.2)
        if r:
            chunk = os.read(fd, 4096)
            out += chunk
            if marker and marker in out:
                end = min(end, time.time() + 0.3)   # collect the rest of the line
    return out.decode("utf-8", "replace")

if len(sys.argv) > 1 and sys.argv[1] == "--bootsel":
    # Lesson 18: opening the port at 1200 baud makes the Pico SDK's USB code
    # reboot into the BOOTSEL bootloader (PICO_ENABLE_USB_RESET_VIA_BAUD_RATE).
    fd = os.open("/dev/ttyACM0", os.O_RDWR | os.O_NOCTTY)
    attr = termios.tcgetattr(fd)
    attr[4] = attr[5] = termios.B1200
    termios.tcsetattr(fd, termios.TCSANOW, attr)
    os.close(fd)
    sys.exit(0)

fd = os.open("/dev/ttyACM0", os.O_RDWR | os.O_NOCTTY)
attr = termios.tcgetattr(fd)
attr[0] = attr[1] = attr[3] = 0                     # raw: no echo, no line editing
attr[2] |= termios.CLOCAL | termios.CREAD
termios.tcsetattr(fd, termios.TCSANOW, attr)

cmds = sys.argv[1] if len(sys.argv) > 1 else ""
print(read_until(fd, b"help\n", float(sys.argv[2]) if len(sys.argv) > 2 else 6), end="")
for c in cmds:
    print(f"\n>>> {c}")
    os.write(fd, c.encode())
    print(read_until(fd, f"[{c}: ".encode(), 60), end="")
os.close(fd)
