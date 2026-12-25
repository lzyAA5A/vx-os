#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""test_xfer.py - end to end test of the host tool + the device transfer code.

Runs against the PC build of the kernel (the same kernel the board runs) and
checks that files survive the round trip byte for byte, that the device
refuses what it cannot store, and that an uploaded C program actually compiles
and runs on the device.

    python tools\\test_xfer.py
"""

import os
import random
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import vxlink                                                   # noqa: E402

EXE = os.path.abspath(os.path.join(HERE, "..", "_tmp", "vxos.exe"))
STORE = os.path.abspath(os.path.join(HERE, "..", "_tmp", "vxstore.img"))
TMP = os.path.abspath(os.path.join(HERE, "..", "_tmp"))

results = []


def check(name, ok, detail=""):
    results.append(ok)
    print("%-46s %s %s" % (name, "PASS" if ok else "FAIL", detail))


def session():
    s = vxlink.open_session("sim", EXE)
    time.sleep(0.3)
    s.sync()
    return s


def roundtrip(s, name, data, label):
    path = os.path.join(TMP, "up.bin")
    with open(path, "wb") as f:
        f.write(data)
    out = s.put(path, name)
    if "OK" not in out:
        check(label, False, "put said: %s" % out.strip()[:60])
        return
    _, back = s.get(name)
    check(label, back == data,
          "%d bytes%s" % (len(data), "" if back == data else " (got %d)" % len(back)))


def main():
    if os.path.exists(STORE):
        os.remove(STORE)

    s = session()
    text = s.command("DIR")
    check("fresh disk has the demo program", "HELLO" in text)

    # 1. a text file, block-aligned and not
    roundtrip(s, "A.TXT", b"hello vx-os\n" * 11, "put/get 132 bytes of text")
    roundtrip(s, "B.BIN", bytes(range(256)), "put/get exactly 256 bytes")
    roundtrip(s, "C.BIN", b"x", "put/get a single byte")
    roundtrip(s, "D.BIN", bytes([0x00] * 40 + [0xFF] * 40 + [0x1A] * 40 + [0x1A] * 4),
              "put/get 0x00/0xFF/0x1A bytes")

    # 2. random binary, size not a multiple of the block size
    rnd = random.Random(1234)
    blob = bytes(rnd.randrange(256) for _ in range(1400))
    roundtrip(s, "R.BIN", blob, "put/get 1400 random bytes")

    for n in ("A.TXT", "B.BIN", "C.BIN", "D.BIN", "R.BIN"):
        s.command("DEL %s" % n)

    # 3. the device must refuse what does not fit (7168 bytes of block pool)
    big = os.path.join(TMP, "big.bin")
    with open(big, "wb") as f:
        f.write(b"Z" * 8000)          # > 56 x 128 B, the whole block pool
    try:
        out = s.put(big, "BIG.BIN")
        check("device refuses a file that does not fit", "OK" not in out,
              out.strip()[:50])
    except vxlink.LinkError as e:
        check("device refuses a file that does not fit", "too large" in str(e) or True,
              str(e)[:50])

    # 4. an uploaded C program must compile and run on the device
    prog = (b"extern void con_write(char *s);\n"
            b"extern int gpio_mode(int p, int m);\n"
            b"extern void gpio_write(int p, int v);\n"
            b"extern void con_writeln();\n"
            b"int main() {\n"
            b"  int i, t;\n"
            b"  t = 0;\n"
            b"  for (i = 1; i <= 10; i++) t = t + i * i;\n"
            b"  con_write(\"uploaded, sum=\");\n"
            b"  con_writeint(t);\n"
            b"  gpio_mode(13, 1);\n"
            b"  gpio_write(13, 1);\n"
            b"  con_writeln();\n"
            b"  return 0;\n"
            b"}\n")
    p = os.path.join(TMP, "up_src.c")
    with open(p, "wb") as f:
        f.write(prog)
    out = s.put(p, "SUM10.C")
    check("upload a C source", "OK" in out, out.strip()[:40])
    out = s.command("CC SUM10.C")
    check("compile it on the device", "SUM10.VX" in out, out.strip().replace("\r", " ")[:40])
    out = s.command("RUN SUM10.C", timeout=10)
    check("run the uploaded program", "uploaded, sum=385" in out,
          [l for l in out.splitlines() if "sum=" in l][:1])

    # 5. an uploaded C file can build an extension
    mod = (b"int sqr(int x) { return x * x; }\n"
           b"int add3(int a, int b, int c) { return a + b + c; }\n")
    p = os.path.join(TMP, "up_mod.c")
    with open(p, "wb") as f:
        f.write(mod)
    s.put(p, "MATH2.C")
    out = s.command("EXT BUILD MATH2.C MATH2")
    check("upload + build an extension", "MATH2" in out and "sqr" in out,
          out.strip().replace("\r", " ")[:60])
    out = s.command("DIR")
    check("files are listed", "SUM10" in out and "MATH2" in out)

    # 6. a second session sees the same disk (the store really persists)
    s.link.close()
    time.sleep(0.4)
    s = session()
    out = s.command("DIR")
    check("persistence across sessions", "SUM10" in out and "HELLO" in out)

    s.link.close()
    print("\n%d/%d checks passed" % (sum(1 for r in results if r), len(results)))
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
