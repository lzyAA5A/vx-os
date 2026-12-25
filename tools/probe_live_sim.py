"""probe_live_sim.py - run the LIVE.C thermo demo in the PC simulator and
check both the console log and the pixels the demo paints on the fake OLED.

The simulator keeps a shadow of the SSD1306 display RAM, so VX_OLEDDUMP gives
us the real 128x64 bitmap the program produced - the on-board run can only be
checked by eye, this one is machine-checkable.

    python tools/probe_live_sim.py
"""
import os
import sys
import time

TOOLS = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(TOOLS)
sys.path.insert(0, TOOLS)
import vxlink  # noqa: E402

DUMP = os.path.join(REPO, "_tmp", "oled_live.txt")
SRC = os.path.join(REPO, "tests", "demo_live.c")
EXE = os.path.join(REPO, "_tmp", "vxos.exe")

fails = []


def check(name, ok, detail=""):
    print("%-28s %s %s" % (name, "PASS" if ok else "FAIL", detail))
    if not ok:
        fails.append(name)


def main():
    if os.path.exists(DUMP):
        os.remove(DUMP)
    os.environ["VX_OLEDDUMP"] = DUMP

    sess = vxlink.open_session("sim", EXE)
    try:
        sess.sync()
        sess.command("DEL LIVE.VX")
        size = os.path.getsize(SRC)
        res = sess.put(SRC, "LIVE.C")
        check("upload LIVE.C", ("OK" in res) and size < 1024,
              "%d bytes (source limit is 1023)" % size)
        out = sess.command("CC LIVE.C", timeout=10)
        check("compile", "compiled:" in out)
        out = sess.command("START LIVE.C", timeout=10)
        check("start in background", "started in background" in out)

        # let it run a few samples (2.1 s apart)
        log = ""
        end = time.time() + 9.0
        while time.time() < end:
            log += sess.link.read(0, timeout=0.3).decode("utf-8", "replace")
        samples = [l for l in log.splitlines() if l.startswith("T=")]
        check("console log", len(samples) >= 3,
              "%d samples: %s" % (len(samples), " | ".join(samples[:3])))

        out = sess.command("PS", timeout=10)
        check("task is alive", "LIVE" in out.upper())

        check("oled dump exists", os.path.exists(DUMP))
        if os.path.exists(DUMP):
            lines = open(DUMP, "r", encoding="ascii", errors="replace").read().splitlines()
            rows = [lines[i * 8:(i + 1) * 8] for i in range(8)]
            ink = [sum(r.count("#") for r in rows[i]) for i in range(8)]
            print("  ink per text row:", ink)
            check("row 0 painted", ink[0] > 30)
            check("row 2 painted (temp)", ink[2] > 20)
            check("row 3 painted (hum)", ink[3] > 20)
            check("row 4 blank", ink[4] == 0)
            check("width is 128", all(len(l) == 128 for l in lines))
        sess.command("KILL 2", timeout=10)
        out = sess.command("PS", timeout=10)
        check("kill works", "LIVE" not in out.upper())
    finally:
        try:
            sess.close()
        except Exception:
            pass
    print("\n%s" % ("ALL PROBE CHECKS PASSED" if not fails
                    else "FAILED: %s" % ", ".join(fails)))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
