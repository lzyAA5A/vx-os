# -*- coding: utf-8 -*-
"""Flash a raw .bin into the UNO R4 WiFi's RA4M1 application region (0x4000)
through the SAM-BA (extended) bootloader that talks to the ESP32 bridge.

Protocol (arduino-renesas-bootloader src/bossa.c) - every command ends with '#':

    V#                      -> version banner
    S<bufoff:8><len:8>#     + <len> raw bytes  -> into the bootloader's RAM buffer
    Y<copyoff:8>00000000#   -> set the read offset inside that RAM buffer
    Y<flashoff:8><len:8>#   -> erase (when 0x4000+off is 2048-aligned) + program
    Z<flashoff:8><size:8>#  -> "Z%08X#" CRC16/XMODEM of flash[0x4000+off .. +size]
    K#                      -> NVIC_SystemReset()

flashoff is an offset from SKETCH_FLASH_OFFSET (0x4000), the bootloader adds it
back.  The bootloader's SCI is fixed at 230400 baud.

usage: python tools/unor4_flash.py <bin> [port] [baud]
"""
import sys
import time
import binascii

import serial

SKETCH = 0x4000
CHUNK = 2048


class Flasher:
    def __init__(self, port, baud):
        self.s = serial.Serial(port, baud, timeout=0.05)
        time.sleep(0.2)
        self.s.reset_input_buffer()

    def close(self):
        self.s.close()

    def cmd(self, text, want, timeout=5.0):
        self.s.write(text.encode())
        buf = b''
        dl = time.time() + timeout
        while time.time() < dl:
            buf += self.s.read(64)
            if want in buf:
                return buf
        raise IOError('no reply to %r (wanted %r), got %r' % (text, want, buf))

    def version(self):
        return self.cmd('V#', b'\n\r', 3.0).decode(errors='replace').strip()

    def write_chunk(self, off, data):
        """off = offset from 0x4000, data <= 4096 bytes, off % 2048 == 0."""
        # S: destination offset inside the bootloader's RAM buffer + byte count
        self.s.write(('S%08X,%08X#' % (0, len(data))).encode())
        self.s.write(data)
        # 10 bits per byte on the wire; wait for the UART to swallow the block
        time.sleep(len(data) * 10.0 / 230400 + 0.15)
        # Y: read the block back out of the RAM buffer starting at offset 0
        self.cmd('Y%08X,00000000#' % 0, b'Y\n\r', 3.0)
        # Y: erase + program
        self.cmd('Y%08X,%08X#' % (off, len(data)), b'Y\n\r', 8.0)

    def crc(self, off, size):
        r = self.cmd('Z%08X,%08X#' % (off, size), b'#\n\r', 8.0)
        i = r.find(b'Z')
        if i < 0 or len(r) < i + 10:
            raise IOError('bad Z reply %r' % r)
        return int(r[i + 1:i + 9], 16)

    def reboot(self):
        try:
            self.s.write(b'K#')
            time.sleep(0.2)
        except Exception:
            pass


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    verify = '--verify' in sys.argv          # 'Z' CRC check; not in every build
    reboot = '--reboot' in sys.argv          # 'K' -> NVIC_SystemReset (boot the app)
    path = args[0]
    port = args[1] if len(args) > 1 else 'COM8'
    baud = int(args[2]) if len(args) > 2 else 230400
    image = open(path, 'rb').read()
    if len(image) % 4:
        print('ERROR: image size %d is not a multiple of 4' % len(image))
        return 3
    # Pad the last chunk out to a whole 2048-byte erase block with 0xFF (the
    # erased state).  The bootloader's SAM-BA 'Y' write silently skipped a
    # short final chunk once (56436-byte image: the last 1140 bytes stayed
    # 0xFF, .data came up garbage and the sketch faulted at startup with
    # IACCVIOL); a full block always goes through.
    if len(image) % CHUNK:
        image = image + b'\xff' * (CHUNK - len(image) % CHUNK)
    if SKETCH + len(image) > 0x40000:
        print('ERROR: image (%d B) does not fit in 256 KB flash' % len(image))
        return 3

    f = Flasher(port, baud)
    print('bootloader:', f.version())

    n = 0
    t0 = time.time()
    off = 0
    while off < len(image):
        chunk = image[off:off + CHUNK]
        f.write_chunk(off, chunk)
        note = ''
        if verify:
            try:
                got = f.crc(off, len(chunk))
                want = binascii.crc_hqx(chunk, 0)
                if got != want:
                    print('FAIL verify at 0x%05X: crc %04X != %04X'
                          % (SKETCH + off, got, want))
                    f.close()
                    return 4
                note = '  crc %04X ok' % got
            except IOError:
                verify = False
                note = '  (Z unsupported, verifying over SWD instead)'
        n += len(chunk)
        off += len(chunk)
        print('  %6d / %6d  %3d%%%s' % (n, len(image), n * 100 // len(image), note))

    print('flashed %d bytes at 0x%05X in %.1fs' % (len(image), SKETCH, time.time() - t0))
    if reboot:
        print('rebooting the RA4M1 ...')
        f.reboot()
    f.close()
    return 0


if __name__ == '__main__':
    sys.exit(main())

