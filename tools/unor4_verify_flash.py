# -*- coding: utf-8 -*-
"""Verify the flashed VX-OS image over SWD (independent of the bootloader).

Reads RA4M1 code flash [0x4000, 0x4000+len) through the onboard CMSIS-DAP
probe and compares it byte for byte with the .bin that was uploaded.

It also checks that the on-chip bootloader region (0x0000..0x3C28) still holds
the stock dfu_wifi bootloader.  The reference comes from the Arduino core
package - pass --boot-ref <dfu_wifi.hex>, or let the script find it under
_tmp/arduino15 (or %LOCALAPPDATA%/Arduino15); without it that one check is
simply skipped and reported as such.

usage: python unor4_verify_flash.py [image.bin] [--boot-ref dfu_wifi.hex]
"""
import glob
import os
import sys

from pyocd.core.helpers import ConnectHelper

SKETCH = 0x4000
BOOT_LEN = 0x3C28
REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def read_ihex(path):
    """Intel HEX -> flat bytes starting at address 0 (all we need here)."""
    mem = {}
    base = 0
    with open(path, "r", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line.startswith(":"):
                continue
            raw = bytes.fromhex(line[1:])
            n = raw[0]
            off = (raw[1] << 8) | raw[2]
            kind = raw[3]
            data = raw[4:4 + n]
            if kind == 0:
                for i, b in enumerate(data):
                    mem[base + off + i] = b
            elif kind == 4:
                base = ((data[0] << 8) | data[1]) << 16
            elif kind == 1:
                break
    if not mem:
        return b""
    top = max(mem)
    out = bytearray(top + 1)
    for a, b in mem.items():
        out[a] = b
    return bytes(out)


def find_boot_ref(explicit):
    if explicit:
        return explicit if os.path.exists(explicit) else ""
    pats = [
        os.path.join(REPO, "_tmp", "arduino15", "packages", "arduino", "hardware",
                     "renesas_uno", "*", "bootloaders", "UNO_R4", "dfu_wifi.hex"),
        os.path.join(os.environ.get("ARDUINO_DIRECTORIES_DATA", ""), "packages", "arduino",
                     "hardware", "renesas_uno", "*", "bootloaders", "UNO_R4", "dfu_wifi.hex"),
        os.path.join(os.environ.get("LOCALAPPDATA", ""), "Arduino15", "packages", "arduino",
                     "hardware", "renesas_uno", "*", "bootloaders", "UNO_R4", "dfu_wifi.hex"),
    ]
    for pat in pats:
        hits = sorted(glob.glob(pat))
        if hits:
            return hits[-1]
    return ""


def main():
    args = [a for a in sys.argv[1:]]
    boot_ref = ""
    if "--boot-ref" in args:
        i = args.index("--boot-ref")
        boot_ref = args[i + 1] if len(args) > i + 1 else ""
        del args[i:i + 2]
    path = args[0] if args else os.path.join(REPO, "_tmp", "vxos_r4.ino.bin")
    image = open(path, "rb").read()

    session = ConnectHelper.session_with_chosen_probe(
        target_override='cortex_m',
        options={'connect_mode': 'halt', 'resume_on_disconnect': True,
                 'frequency': 2000000})
    if session is None:
        print('ERROR: no probe')
        return 2
    with session:
        t = session.target
        pc = t.read_core_register('pc')
        print('core pc        : 0x%08X' % pc)
        boot = bytes(t.read_memory_block8(0x0000, BOOT_LEN))

        ref_path = find_boot_ref(boot_ref)
        ref = b""
        if ref_path:
            try:
                ref = read_ihex(ref_path)[:BOOT_LEN]
            except OSError:
                ref = b""
        if ref:
            same_boot = sum(1 for a, b in zip(boot, ref) if a == b)
            print('bootloader     : %d / %d bytes intact' % (same_boot, len(ref)))
            if same_boot != len(ref):
                print('   WARNING: bootloader region differs from %s!'
                      % os.path.basename(ref_path))
        else:
            print('bootloader     : (no dfu_wifi.hex reference - check skipped)')

        data = bytes(t.read_memory_block8(SKETCH, len(image)))
    same = sum(1 for a, b in zip(data, image) if a == b)
    bad = [(SKETCH + i, data[i], image[i]) for i in range(len(image)) if data[i] != image[i]]
    print('compared       : %d bytes at 0x%05X' % (len(image), SKETCH))
    print('identical      : %d / %d' % (same, len(image)))
    if bad:
        print('mismatches     : %d' % len(bad))
        for a, g, w in bad[:12]:
            print('  0x%05X flash=0x%02X bin=0x%02X' % (a, g, w))
    sp = int.from_bytes(data[0:4], 'little')
    rv = int.from_bytes(data[4:8], 'little')
    print('app vector SP  : 0x%08X' % sp)
    print('app reset      : 0x%08X' % rv)
    ok = not bad and 0x20000000 <= (sp & 0xFFF00000) < 0x20010000
    print('RESULT         : %s' % ('OK - image is in flash' if ok else 'MISMATCH'))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
