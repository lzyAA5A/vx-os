# -*- coding: utf-8 -*-
"""Reboot the RA4M1 out of SAM-BA into the flashed application and read the
console banner.

Order matters: K# (NVIC_SystemReset) is sent at 230400, the bootloader's rate,
then the SAME open port is switched to the sketch's console rate at once - the
ESP32 bridge re-rates its UART on the CDC line-coding change, and the app
starts printing ~0.6 s later (the bootloader waits 500 ms before jumping).

Two details that cost real debugging time (see vxlink.wake_device()):
  * the port is opened at a neutral rate and only then set to 230400, because
    Windows caches the last baud per port: opening directly at the rate the
    port already has sends no SET_LINE_CODING, the bridge keeps its old UART
    rate and the bootloader never hears K#;
  * K# is retried, because a first packet can land while the bridge switches.
"""
import sys
import time

import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else 'COM8'
BAUD = int(sys.argv[2]) if len(sys.argv) > 2 else 115200

s = serial.Serial(PORT, 38400, timeout=0.2)     # never the bootloader's rate
buf = b''
try:
    time.sleep(0.2)
    for _ in range(3):
        s.baudrate = 230400
        time.sleep(0.25)
        s.reset_input_buffer()
        s.write(b'K#')
        time.sleep(0.05)
        s.baudrate = BAUD                       # bridge follows the line coding
        time.sleep(0.2)
        s.reset_input_buffer()
        deadline = time.time() + 3.0
        while time.time() < deadline:
            buf += s.read(256)
            if b'VX:' in buf or b'CFTEST' in buf:
                time.sleep(0.3)
                buf += s.read(512)
                break
        s.write(b'\r')
        time.sleep(0.35)
        buf += s.read(512)
        if buf:
            break
finally:
    s.close()

print('--- console (%d bytes) ---' % len(buf))
sys.stdout.write(buf.decode('utf-8', 'replace'))
print('\n--- end ---')
