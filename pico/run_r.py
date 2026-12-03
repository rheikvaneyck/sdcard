#!/usr/bin/env python3
"""Lesson 19: start the Pico's 'R' logger, let it run N seconds, stop it with a key."""
import os, sys, termios, time, select
secs = float(sys.argv[1]) if len(sys.argv) > 1 else 60
fd = os.open("/dev/ttyACM0", os.O_RDWR | os.O_NOCTTY)
a = termios.tcgetattr(fd); a[0] = a[1] = a[3] = 0; a[2] |= termios.CLOCAL | termios.CREAD
termios.tcsetattr(fd, termios.TCSANOW, a)

def pump(until, stop_marker=None):
    buf = b""
    while time.time() < until:
        r, _, _ = select.select([fd], [], [], 0.2)
        if r:
            chunk = os.read(fd, 4096)
            buf += chunk
            sys.stdout.write(chunk.decode("utf-8", "replace")); sys.stdout.flush()
            if stop_marker and stop_marker in buf:
                time.sleep(0.3)
                return
pump(time.time() + 1)                       # drain anything pending
t0 = time.time()
os.write(fd, b"R")
pump(t0 + secs)
print(f"\n--- {time.time() - t0:.1f} s, sending a key to stop")
os.write(fd, b"x")
pump(time.time() + 30, b"[R: ")
os.close(fd)
