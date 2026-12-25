# -*- coding: utf-8 -*-
"""Force the UNO R4 WiFi's RA4M1 into its SAM-BA bootloader over SWD.

Why this works (from arduino-renesas-bootloader src/main.c):
    #define BOOT_DOUBLE_TAP_DATA (*((volatile uint32_t *) &R_SYSTEM->VBTBKR[0]))
    #define DOUBLE_TAP_MAGIC     0x07738135
    if (BOOT_DOUBLE_TAP_DATA == DOUBLE_TAP_MAGIC) { set_double_tap_data(0); goto bootloader; }

R_SYSTEM = 0x4001E000, PRCR = +0x3FE (0xA502 unlock PRC1 / 0xA500 lock),
VBTBKR[0] = +0x500.  The usual trigger is the ESP32 bridge pulsing the RA4M1
reset twice on a 1200-bps line coding change; we just pre-load the magic and
issue SYSRESETREQ ourselves, which needs no cooperation from the bridge.

usage:  python tools/unor4_dfu.py            # enter bootloader, verify
        python tools/unor4_dfu.py --status   # only report
"""
import struct
import sys
import time

from pyocd.core.helpers import ConnectHelper

SYSTEM = 0x4001E000
PRCR = SYSTEM + 0x3FE
VBTBKR0 = SYSTEM + 0x500
MAGIC = 0x07738135
PRC1_UNLOCK = 0xA502
PRC_LOCK = 0xA500
AIRCR = 0xE000ED0C
BOOT_LO, BOOT_HI = 0x00000000, 0x00003C28     # RA4M1 bootloader lives here
APP_LO = 0x00004000                            # sketch starts here


def connect():
    return ConnectHelper.session_with_chosen_probe(
        target_override='cortex_m',
        options={'connect_mode': 'halt', 'resume_on_disconnect': True,
                 'frequency': 2000000})


def read32(t, a):
    return t.read32(a)


def where(pc):
    if BOOT_LO <= pc < BOOT_HI:
        return 'BOOTLOADER'
    if pc >= APP_LO:
        return 'app'
    return '?'


def main():
    status_only = '--status' in sys.argv
    s = connect()
    if s is None:
        print('ERROR: no CMSIS-DAP probe found')
        return 2
    with s:
        t = s.target
        pc = t.read_core_register('pc')
        print('before : pc=0x%08X (%s)  VBTBKR0=0x%08X'
              % (pc, where(pc), read32(t, VBTBKR0)))
        if status_only:
            return 0

        # 1. pre-load the double-tap magic so the bootloader takes the
        #    "stay in bootloader" path on the next start
        t.write16(PRCR, PRC1_UNLOCK)
        t.write32(VBTBKR0, MAGIC)
        t.write16(PRCR, PRC_LOCK)
        got = read32(t, VBTBKR0)
        print('magic  : VBTBKR0=0x%08X %s' % (got, 'OK' if got == MAGIC else 'FAILED'))

        # 2. system reset, then let it run
        try:
            t.write32(AIRCR, 0x05FA0004)   # SYSRESETREQ
        except Exception as e:
            print('aircr  : %s (expected if the reset drops the link)' % e)
        try:
            t.resume()
        except Exception:
            pass
    print('reset issued, waiting 1.5 s ...')
    time.sleep(1.5)

    # 3. re-attach and look at where the core is now
    s2 = connect()
    if s2 is None:
        print('ERROR: probe lost after reset')
        return 3
    with s2:
        t = s2.target
        pc = t.read_core_register('pc')
        v = read32(t, VBTBKR0)
        print('after  : pc=0x%08X (%s)  VBTBKR0=0x%08X' % (pc, where(pc), v))
        ok = where(pc) == 'BOOTLOADER'
        print('RESULT : %s' % ('IN BOOTLOADER - ready for bossac'
                               if ok else 'still running the app'))
        return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())

