"""Probe the sub-second alignment of the board RTC against the PC clock.

Polls `RTC` as fast as the console allows and prints, for each sample, the PC
clock (with milliseconds) next to the second the RTC reports.  The second
where the RTC rolls over tells us the real offset.
"""
import os
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vxlink

PROMPT = re.compile(r"(\d{4})-(\d\d)-(\d\d) (\d\d):(\d\d):(\d\d)")

port = sys.argv[1] if len(sys.argv) > 1 else "COM8"
navail = int(sys.argv[2]) if len(sys.argv) > 2 else 45
s = vxlink.open_session("port", port, 115200)
rows = []
for _ in range(navail):
    t = time.time()
    out = s.command("RTC", timeout=4.0)
    m = PROMPT.search(out)
    if not m:
        continue
    sec = int(m.group(5)) * 60 + int(m.group(6))
    rows.append((t, sec))
s.link.close()

if len(rows) < 2:
    print("not enough samples: %d" % len(rows))
    raise SystemExit(1)

for t, sec in rows:
    print("pc %s.%03d   rtc %02d:%02d"
          % (time.strftime("%H:%M:%S", time.localtime(t)), int(t * 1000) % 1000,
             sec // 60, sec % 60))

rolls = [(rows[i][0], rows[i][1]) for i in range(1, len(rows)) if rows[i][1] != rows[i - 1][1]]
for t, sec in rolls:
    pc_sec = time.localtime(t).tm_sec
    off = (t - int(t))                     # into the PC's current second
    print("rollover seen at pc %s.%03d -> rtc now on %d, pc second is %d, i.e. %s %.0f ms"
          % (time.strftime("%H:%M:%S", time.localtime(t)), int(t * 1000) % 1000,
             sec % 60, pc_sec, "ahead" if sec % 60 != pc_sec else "same second",
             off * 1000.0))
