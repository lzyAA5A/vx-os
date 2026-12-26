# -*- coding: utf-8 -*-
"""Capture N seconds of the board console and print it.

    python tools\\unor4_cap.py [COM8] [seconds] [baud]

Useful right after flash_arduino.ps1 when the sketch prints something a few
seconds after boot (sensor sweeps, register dumps, timed loops).  The port is
opened at a neutral rate first so the ESP32 bridge really sees a line-coding
change (see unor4_boot_app.py for why that matters).
"""
import sys
import time

import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else 'COM8'
SECS = float(sys.argv[2]) if len(sys.argv) > 2 else 8.0
BAUD = int(sys.argv[3]) if len(sys.argv) > 3 else 115200

s = serial.Serial(PORT, 38400, timeout=0.2)
buf = b''
try:
    time.sleep(0.2)
    s.baudrate = BAUD
    time.sleep(0.2)
    s.reset_input_buffer()
    deadline = time.time() + SECS
    while time.time() < deadline:
        buf += s.read(256)
finally:
    s.close()

print('--- %d bytes in %.1fs ---' % (len(buf), SECS))
sys.stdout.write(buf.decode('utf-8', 'replace'))
print('\n--- end ---')
