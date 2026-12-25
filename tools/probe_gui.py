#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""probe_gui.py - 无人工干预地跑一遍图形界面 (窗口会短暂出现).

检查: 连接仿真器 -> 终端有输出 -> 文件列表有内容 -> 上传 -> 下载 -> 字节一致.
"""

import argparse
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import tkinter as tk                                             # noqa: E402
import vxterm                                                    # noqa: E402

TMP = os.path.abspath(os.path.join(HERE, "..", "_tmp"))
SRC = os.path.abspath(os.path.join(HERE, "..", "tests", "t_ctrl.c"))
ok = []


def check(name, cond, detail=""):
    ok.append(bool(cond))
    print("%-40s %s %s" % (name, "PASS" if cond else "FAIL", detail))


def pump(root, seconds):
    end = time.time() + seconds
    while time.time() < end:
        root.update()
        time.sleep(0.02)


def main():
    # probe_gui.py            -> drive the PC simulator (fresh store each run)
    # probe_gui.py COM8       -> drive a real board over USB serial
    port = sys.argv[1] if len(sys.argv) > 1 else None
    if not port:
        store = os.path.join(TMP, "vxstore.img")
        if os.path.exists(store):
            os.remove(store)
    root = tk.Tk()
    root.geometry("900x560+40+40")
    args = argparse.Namespace(port=port, sim=(port is None), baud=115200, sim_exe=None)
    app = vxterm.App(root, args)
    pump(root, 1.5)

    text = app.txt.get("1.0", "end")
    # a freshly booted simulator prints its banner; a board that has been
    # running for a while only answers with its prompt
    check("connect: terminal shows the device", ("VX-OS" in text) or ("VX:" in text),
          repr(text[:40]))
    files = app.lst.get(0, "end")
    check("connect: DIR fills the file list", any("HELLO" in f for f in files), str(files))

    # upload through the GUI action queue
    app.actions.put(("put", SRC, "T_CTRL.C"))
    pump(root, 6.0)
    files = app.lst.get(0, "end")
    check("upload: file shows up in the list", any("T_CTRL" in f for f in files), str(files))
    check("upload: progress label reported", "上传完成" in app.var_prog.get(), app.var_prog.get())

    # shell command through the entry box
    app.ent.insert(0, "VER")
    app.send_line()
    pump(root, 2.0)
    text = app.txt.get("1.0", "end")
    want = "0.9"
    try:
        for line in open(os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "include", "vx.h"), "r", errors="replace"):
            if line.startswith("#define VX_VERSION"):
                want = line.split('"')[1]
                break
    except OSError:
        pass
    check("shell: VER answered in the terminal (v%s)" % want, want in text)

    # download and compare
    local = os.path.join(TMP, "gui_dl.c")
    if os.path.exists(local):
        os.remove(local)
    app.actions.put(("get", "T_CTRL.C", local))
    pump(root, 6.0)
    same = os.path.exists(local) and open(local, "rb").read() == open(SRC, "rb").read()
    check("download: byte identical", same,
          "%d bytes" % (os.path.getsize(local) if os.path.exists(local) else -1))

    if port:
        # leave the board's tiny filesystem as we found it
        app.ent.insert(0, "DEL T_CTRL.C")
        app.send_line()
        pump(root, 1.5)

    app.disconnect()
    pump(root, 0.3)
    root.destroy()
    print("\n%d/%d gui checks passed" % (sum(ok), len(ok)))
    return 0 if all(ok) else 1


if __name__ == "__main__":
    sys.exit(main())
