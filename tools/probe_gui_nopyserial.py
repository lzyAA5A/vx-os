# -*- coding: utf-8 -*-
"""What does the GUI do when the running Python has no pyserial?

Run it with such an interpreter, e.g.

    py -3.13 tools\\probe_gui_nopyserial.py

It drives the real App (messagebox calls are recorded, subprocess.Popen is
stubbed so no second window is actually opened) and prints what the user would
have seen: a dialog that names the problem, or a restart under an interpreter
that can open the port.
"""
import argparse
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tkinter as tk
from tkinter import messagebox
import vxlink  # noqa: E402
import vxterm  # noqa: E402

PORT = sys.argv[1] if len(sys.argv) > 1 else 'COM8'
dialogs = []
launched = []
messagebox.showerror = lambda t, m: dialogs.append(('ERROR', t, m))
messagebox.showinfo = lambda t, m: dialogs.append(('INFO', t, m))
messagebox.showwarning = lambda t, m: dialogs.append(('WARN', t, m))

# probe the environment BEFORE stubbing subprocess (vxlink uses it to find an
# interpreter that has pyserial, and the stub below replaces the same module)
have = vxlink.have_pyserial()
other = vxlink.python_with_pyserial()
_vxterm = vxterm
_vxterm.subprocess.Popen = lambda argv, **kw: launched.append(list(argv))

print('this python  : %s' % sys.executable)
print('have pyserial: %s' % have)
print('other python : %s' % other)

root = tk.Tk()
os.environ.pop('VX_NO_REEXEC', None)
args = argparse.Namespace(port=PORT, baud=115200, sim=False, sim_exe=None)
app = vxterm.App(root, args)
end = time.time() + 5.0
while time.time() < end:
    root.update()
    time.sleep(0.02)

print('connected    :', app.connected)
print('status       :', app.var_status.get())
for kind, title, msg in dialogs:
    print('dialog %-5s: %s | %s' % (kind, title, msg.replace('\n', ' / ')[:160]))
print('relaunch cmd :', ' '.join(launched[0]) if launched else None)
try:
    root.destroy()
except Exception:
    pass
