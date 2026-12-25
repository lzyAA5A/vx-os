"""unor4_live.py - upload the live thermo demo to the board, start it in the
background and watch the console for a while.  Leaves the task running so the
OLED keeps updating after the script exits.

usage: python unor4_live.py [port] [seconds]
"""
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vxlink

SRC = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tests", "demo_live.c")
PORT = sys.argv[1] if len(sys.argv) > 1 else "COM8"
SECS = float(sys.argv[2]) if len(sys.argv) > 2 else 20.0

fails = []


def check(name, ok, detail=""):
    print("%-24s %s %s" % (name, "PASS" if ok else "FAIL", detail))
    if not ok:
        fails.append(name)


def main():
    sess = vxlink.open_session("port", PORT, 115200)
    try:
        sess.sync()
        out = sess.command("DEL LIVE.VX", timeout=8)
        size = os.path.getsize(SRC)
        res = sess.put(SRC, "LIVE.C")
        check("upload LIVE.C", "OK" in res, "%d bytes" % size)
        out = sess.command("DIR /M", timeout=10)
        check("DIR shows LIVE.C", "LIVE.C" in out.upper().replace(" ", "."), "")

        out = sess.command("START LIVE.C", timeout=20)
        started = "started in background" in out
        check("start in background", started, out.strip().splitlines()[-2:])
        if not started:
            print(out)
            return 1

        log = ""
        end = time.time() + SECS
        while time.time() < end:
            log += sess.link.read(0, timeout=0.4).decode("utf-8", "replace")
        samples = [l for l in log.splitlines() if l.startswith("T=")]
        check("live samples", len(samples) >= 4,
              "%d in %.0fs: %s" % (len(samples), SECS, " | ".join(samples[:6])))

        out = sess.command("PS", timeout=10)
        check("task listed by PS", "LIVE" in out.upper())
        print(out.strip())
        out = sess.command("MEM", timeout=10)
        print(out.strip())
    finally:
        try:
            sess.close()
        except Exception:
            pass
    print("\n%s" % ("ALL PROBE CHECKS PASSED" if not fails else "FAILED: %s" % ", ".join(fails)))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
