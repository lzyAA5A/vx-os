# -*- coding: utf-8 -*-
"""Dump the RA4M1 fault state over SWD (no serial needed).

Reads the SCB fault registers and the interesting core registers, then looks
for an 8-word exception frame on the current stack and resolves PC/LR through
the sketch ELF with arm-none-eabi-addr2line.

    python unor4_fault_dump.py [elf]
"""
import os
import struct
import subprocess
import sys

from pyocd.core.helpers import ConnectHelper

_REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ELF = sys.argv[1] if len(sys.argv) > 1 else os.path.join(_REPO, "_tmp", "vxos_r4.ino.elf")


def _find_addr2line():
    """arm-none-eabi-addr2line: $ADDR2LINE, then the arduino-cli tool packages."""
    import glob
    cand = os.environ.get("ADDR2LINE")
    if cand and os.path.exists(cand):
        return cand
    for pat in (os.path.join(_REPO, "_tmp", "arduino15", "packages", "arduino", "tools",
                             "arm-none-eabi-gcc", "*", "bin", "arm-none-eabi-addr2line.exe"),
                os.path.join(os.environ.get("LOCALAPPDATA", ""), "Arduino15", "packages",
                             "arduino", "tools", "arm-none-eabi-gcc", "*", "bin",
                             "arm-none-eabi-addr2line.exe")):
        hits = sorted(glob.glob(pat))
        if hits:
            return hits[-1]
    return "arm-none-eabi-addr2line"        # let PATH decide


ADDR2LINE = _find_addr2line()

SCB = {"cfsr": 0xE000ED28, "hfsr": 0xE000ED2C, "dfsr": 0xE000ED30,
       "mmfar": 0xE000ED34, "bfar": 0xE000ED38}

CFSR_BITS = [(0, "IACCVIOL"), (1, "DACCVIOL"), (3, "MUNSTKERR"), (4, "MSTKERR"),
             (5, "MLSPERR"), (7, "MMARVALID"), (8, "IBUSERR"), (9, "PRECISERR"),
             (10, "IMPRECISERR"), (11, "UNSTKERR"), (12, "STKERR"), (13, "LSPERR"),
             (15, "BFARVALID"), (16, "UNDEFINSTR"), (17, "INVSTATE"),
             (18, "INVPC"), (19, "NOCP"), (24, "UNALIGNED"), (25, "DIVBYZERO")]


def resolve(addrs):
    args = [ADDR2LINE, "-f", "-C", "-e", ELF] + ["0x%08X" % a for a in addrs]
    try:
        out = subprocess.check_output(args, stderr=subprocess.DEVNULL)
        lines = out.decode("utf-8", "replace").splitlines()
        return [(lines[i], lines[i + 1]) for i in range(0, len(lines) - 1, 2)]
    except Exception as e:                                     # noqa: BLE001
        return [("<addr2line failed>", str(e))] * len(addrs)


def main():
    session = ConnectHelper.session_with_chosen_probe(
        target_override="cortex_m",
        options={"connect_mode": "halt", "resume_on_disconnect": True,
                 "frequency": 2000000})
    with session:
        t = session.target
        t.halt()
        regs = {}
        for r in ("r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9",
                  "r10", "r11", "r12", "sp", "lr", "pc", "xpsr"):
            try:
                regs[r] = int(t.read_core_register(r))
            except Exception:                                  # noqa: BLE001
                regs[r] = 0
        print("--- core ---")
        for k in ("pc", "lr", "sp", "xpsr", "r0", "r1", "r2", "r3", "r12"):
            print("  %-4s = 0x%08X" % (k, regs[k]))
        names = resolve([regs["pc"], regs["lr"] & ~1])
        print("  pc -> %s  %s" % names[0])
        print("  lr -> %s  %s" % names[1])

        print("--- fault status ---")
        scb = {}
        for k, a in SCB.items():
            scb[k] = t.read32(a)
            print("  %-6s = 0x%08X" % (k, scb[k]))
        cfsr = scb["cfsr"]
        flags = [n for bit, n in CFSR_BITS if cfsr & (1 << bit)]
        print("  cfsr flags: %s" % (", ".join(flags) if flags else "(none)"))
        if cfsr & (1 << 15):
            print("  faulting address (BFAR) = 0x%08X" % scb["bfar"])
        if cfsr & (1 << 7):
            print("  faulting address (MMFAR) = 0x%08X" % scb["mmfar"])

        # find an exception stack frame near the current SP
        print("--- stack scan ---")
        sp = regs["sp"]
        base = sp & ~3
        try:
            blob = bytes(t.read_memory_block8(base, 512))
        except Exception as e:                                 # noqa: BLE001
            print("  read failed: %s" % e)
            blob = b""
        cands = []
        for off in range(0, max(0, len(blob) - 32), 4):
            w = struct.unpack_from("<8I", blob, off)
            xpsr = w[7]
            if (xpsr & 0xFF000000) == 0 or not (xpsr & 0x01000000):
                continue
            pc = w[6] & ~1
            if 0x00004000 <= pc < 0x00020000 or 0x20000000 <= pc:
                cands.append((base + off, w))
        if not cands:
            print("  no plausible exception frame in the first 512 bytes")
        for addr, w in cands[:3]:
            print("  frame @0x%08X: r0=%08X r1=%08X r2=%08X r3=%08X r12=%08X "
                  "lr=%08X pc=%08X xpsr=%08X"
                  % ((addr,) + tuple(w)))
            for name, pc in resolve([w[5] & ~1, w[6] & ~1]):
                print("      -> %s  %s" % (name, pc))
        t.resume()
    return 0


if __name__ == "__main__":
    sys.exit(main())
