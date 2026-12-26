#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""vxcli - command line client for a VX-OS device: terminal + file transfer.

    vxcli.py --sim dir                     list the device's files
    vxcli.py --sim put ..\\tests\\t_ctrl.c    upload a C program
    vxcli.py --sim get HELLO.C out.c       download a file
    vxcli.py --sim cmd "RUN T_CTRL.C"      run one command, print its output
    vxcli.py --port COM8 settime           copy the PC clock into the board's RTC
    vxcli.py --sim term                    interactive terminal (Ctrl-] quits)
    vxcli.py --port COM8 --baud 115200 ... the same on the real board

--sim talks to the PC build of the kernel (vxos.exe in _tmp), --port talks to
the board over its USB serial console.  Both use the same protocol.
"""

import argparse
import os
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vxlink                                                   # noqa: E402


def make_session(args):
    log = (lambda m: sys.stderr.write("[vx] %s\n" % m)) if args.verbose else None
    kind = "port" if args.port else "sim"
    target = args.port if args.port else args.sim_exe
    if args.wake and args.port:
        # board stuck in the SAM-BA bootloader: reboot it into VX-OS first
        text = vxlink.wake_device(args.port, args.baud)
        sys.stderr.write("[vx] wake: %d bytes\n" % len(text))
    s = vxlink.open_session(kind, target, getattr(args, "baud", 115200), log=log)
    time.sleep(0.35)                       # let the banner come out
    if not s.sync().strip() and args.port:
        s.link.close()
        raise vxlink.LinkError(
            "%s answers nothing - the board is probably in its SAM-BA bootloader "
            "(silent).  Re-run with --wake, or flash it again." % args.port)
    return s


def cmd_dir(args):
    s = make_session(args)
    print(s.command("DIR"))
    s.link.close()


def cmd_list(args):
    """Machine readable listing: one 'NAME size F|D' line per entry."""
    s = make_session(args)
    out = s.command("DIR /M")
    for line in out.replace("\r", "\n").split("\n"):
        parts = line.split()
        if len(parts) == 3 and parts[1].isdigit() and parts[2] in ("F", "D"):
            print(line.strip())
    s.link.close()


def cmd_cmd(args):
    s = make_session(args)
    out = s.command(args.words, timeout=args.timeout)
    sys.stdout.write(out)
    s.link.close()


def cmd_put(args):
    def prog(p):
        sys.stderr.write("\r  uploading %5.1f%%" % p)
        sys.stderr.flush()
    s = make_session(args)
    out = s.put(args.local, args.remote, progress=prog, timeout=args.timeout)
    sys.stderr.write("\r" + " " * 30 + "\r")
    sys.stdout.write(out)
    s.link.close()


def cmd_get(args):
    def prog(p):
        sys.stderr.write("\r  downloading %5.1f%%" % p)
        sys.stderr.flush()
    s = make_session(args)
    name, data = s.get(args.remote, args.local, progress=prog, timeout=args.timeout)
    sys.stderr.write("\r" + " " * 30 + "\r")
    print("%s: %d bytes" % (name, len(data)))
    s.link.close()


def cmd_settime(args):
    """Push the PC clock into the board's SD2405 RTC (RTC SET).

    The chip only stores whole seconds and restarts its sub-second counter when
    the write lands, so a plain "read the clock, send it" ends up a second
    behind (you can watch that on the OLED).  Here the command is aimed at the
    moment the PC clock rolls over: wait until (next whole second minus the
    measured one-way latency), then send exactly that second.
    """
    s = make_session(args)
    t0 = time.time()
    s.command("VER")                          # measure, do not guess
    oneway = (time.time() - t0) / 2.0
    oneway = max(0.02, min(oneway, 0.60))

    target = float(int(time.time()) + 1)      # the whole second we aim at
    wait = target - oneway - time.time()
    if wait > 0.0:
        time.sleep(wait)
    stamp = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(target))
    out = s.command("RTC SET " + stamp)
    sys.stdout.write("aimed at second %s (one-way latency %.0f ms)\n"
                     % (stamp, oneway * 1000.0))
    sys.stdout.write(out)

    rd = s.command("RTC")
    sys.stdout.write(rd)
    m = re.search(r"(\d{4})-(\d\d)-(\d\d) (\d\d):(\d\d):(\d\d)", rd)
    if m:
        got = int(time.mktime((int(m.group(1)), int(m.group(2)),
                               int(m.group(3)), int(m.group(4)),
                               int(m.group(5)), int(m.group(6)), 0, 0, -1)))
        delta = got - int(time.time())
        sys.stdout.write("check: rtc - pc = %+d s\n" % delta)
    s.link.close()


def cmd_term(args):
    s = make_session(args)
    import threading
    stop = threading.Event()

    def pump():
        while not stop.is_set():
            try:
                chunk = s.link.read(0, timeout=0.1)
            except Exception:
                break
            if chunk:
                sys.stdout.write(chunk.decode("utf-8", "replace"))
                sys.stdout.flush()
    t = threading.Thread(target=pump, daemon=True)
    t.start()
    sys.stdout.write("connected - type commands, Ctrl-] to quit\n")
    try:
        while True:
            ch = sys.stdin.read(1)
            if not ch:
                break
            if ch == "\x1d":
                break
            if ch in ("\r", "\n"):
                s.link.write(b"\r")
                if os.name == "nt":
                    sys.stdout.write("\n")
            else:
                s.link.write(ch.encode("utf-8", "replace"))
    except KeyboardInterrupt:
        pass
    stop.set()
    s.link.close()
    print("\n[disconnected]")


def main():
    ap = argparse.ArgumentParser(description="VX-OS terminal + file transfer")
    ap.add_argument("--port", help="serial port of the board (COM8)")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--sim", action="store_true", help="use the PC simulator (default)")
    ap.add_argument("--sim-exe", default=None, help="path to the simulator exe")
    ap.add_argument("--timeout", type=float, default=30.0)
    ap.add_argument("--wake", action="store_true",
                    help="reboot a board that is stuck in the SAM-BA bootloader (K#)")
    ap.add_argument("-v", "--verbose", action="store_true")
    sub = ap.add_subparsers(dest="verb")

    sub.add_parser("dir")
    sub.add_parser("list")
    p = sub.add_parser("cmd"); p.add_argument("words")
    p = sub.add_parser("put"); p.add_argument("local"); p.add_argument("remote", nargs="?")
    p = sub.add_parser("get"); p.add_argument("remote"); p.add_argument("local", nargs="?")
    sub.add_parser("settime", help="copy the PC clock into the board's RTC")
    sub.add_parser("term")

    args = ap.parse_args()
    if args.sim_exe is None and not args.port:
        here = os.path.dirname(os.path.abspath(__file__))
        args.sim_exe = os.path.join(here, "..", "_tmp", "vxos.exe")
    verb = args.verb or "term"
    fn = {"dir": cmd_dir, "list": cmd_list, "cmd": cmd_cmd, "put": cmd_put,
          "get": cmd_get, "settime": cmd_settime, "term": cmd_term}[verb]
    try:
        fn(args)
    except vxlink.LinkError as e:
        sys.stderr.write("error: %s\n" % e)
        return 2
    finally:
        # The serial reader thread must not keep the port open after we are
        # done: a lingering process makes the next run fail with
        # "could not open port 'COM8': PermissionError".  Flush, then leave.
        sys.stdout.flush()
        sys.stderr.flush()
    return 0


if __name__ == "__main__":
    sys.exit(main())
