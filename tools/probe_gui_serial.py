# -*- coding: utf-8 -*-
"""Reproduce `python vxterm.py --port COM8` headlessly and report what the GUI
does: any error dialog text, the status line, the terminal content and the file
list."""
import argparse
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tkinter as tk
from tkinter import messagebox
import vxterm  # noqa: E402

PORT = sys.argv[1] if len(sys.argv) > 1 else 'COM8'
dialogs = []
messagebox.showerror = lambda t, m: dialogs.append(('ERROR', t, m))
messagebox.showinfo = lambda t, m: dialogs.append(('INFO', t, m))
messagebox.showwarning = lambda t, m: dialogs.append(('WARN', t, m))

root = tk.Tk()
args = argparse.Namespace(port=PORT, baud=115200, sim=False, sim_exe=None)
app = vxterm.App(root, args)
end = time.time() + 6.0
while time.time() < end:
    root.update()
    time.sleep(0.02)

print('dialogs     :', dialogs)
print('connected   :', app.connected)
print('status      :', app.var_status.get())
print('mode/port   :', app.var_mode.get(), app.var_port.get(), app.var_baud.get())
print('terminal    : %r' % app.txt.get('1.0', 'end')[:300])
print('files       :', app.lst.get(0, 'end'))
try:
    app.disconnect()
except Exception as e:
    print('disconnect  : %r' % (e,))
root.destroy()
