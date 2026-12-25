# -*- coding: utf-8 -*-
"""Scan the RA4M1 RAM for the stack paint pattern over SWD.

Shows, without any firmware change, where the 0xA5 paint starts and how far the
stack has eaten into it - i.e. the truth behind the shell's MEM line.
"""
import sys

from pyocd.core.helpers import ConnectHelper

LO = int(sys.argv[1], 0) if len(sys.argv) > 1 else 0x20006000
HI = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0x20008000

session = ConnectHelper.session_with_chosen_probe(
    target_override="cortex_m",
    options={"connect_mode": "halt", "resume_on_disconnect": True,
             "frequency": 2000000})
with session:
    t = session.target
    t.halt()
    try:
        sp = int(t.read_core_register("sp"))
        pc = int(t.read_core_register("pc"))
    except Exception as e:                                     # noqa: BLE001
        sp = pc = 0
        print("register read failed: %s" % e)
    blob = bytes(t.read_memory_block8(LO, HI - LO))
    print("sp=0x%08X pc=0x%08X" % (sp, pc))
    # find runs of 0xA5
    runs = []
    i = 0
    while i < len(blob):
        if blob[i] == 0xA5:
            j = i
            while j < len(blob) and blob[j] == 0xA5:
                j += 1
            if j - i >= 16:
                runs.append((LO + i, j - i))
            i = j
        else:
            i += 1
    if not runs:
        print("no 0xA5 runs found in 0x%08X..0x%08X" % (LO, HI))
    for addr, n in runs:
        print("  paint 0x%08X .. 0x%08X  (%d bytes)" % (addr, addr + n, n))
    t.resume()
