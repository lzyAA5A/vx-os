#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""vxterm - VX-OS 上位机: 串口终端 + 文件上传/下载 (tkinter, 无需额外依赖).

用法:
    python tools\\vxterm.py                 # 打开窗口, 在窗口里选择连接方式
    python tools\\vxterm.py --port COM8     # 直接连板子
    python tools\\vxterm.py --sim           # 直接连 PC 仿真器 (板子没刷也能用)

左边是终端 (和板子上看到的一样), 右边是设备文件列表, 底部是命令行输入.
「上传到设备」把本机文件写进设备的文件系统 (设备端执行 PUT),
「下载到本机」把设备文件取回 (设备端执行 GET).
传输用 XMODEM-CRC 128 字节块, 见 include/vx_xfer.h.
"""

import argparse
import os
import queue
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import vxlink                                                   # noqa: E402

try:
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk
except ImportError:                                             # pragma: no cover
    sys.stderr.write("需要 tkinter (Python 标准库自带)\n")
    raise

BAUDS = ["115200", "9600", "57600", "230400", "460800", "921600"]
MONO = ("Consolas", 11) if os.name == "nt" else ("Monospace", 11)


class App(object):
    def __init__(self, root, args):
        self.root = root
        self.args = args
        self.sess = None
        self.worker = None
        self.actions = queue.Queue()
        self.ui = queue.Queue()
        self.history = []
        self.hist_pos = 0
        self.connected = False

        root.title("VX-OS 终端 / 文件传输")
        # fit whatever desktop this is, leaving room for the task bar
        sw, sh = root.winfo_screenwidth(), root.winfo_screenheight()
        w = max(760, min(1040, sw - 80))
        h = max(440, min(660, sh - 140))
        root.geometry("%dx%d+%d+%d" % (w, h, max(0, (sw - w) // 2), max(0, (sh - h) // 3)))
        root.minsize(700, 400)
        self._build()
        self._after_id = root.after(50, self._drain_ui)
        root.protocol("WM_DELETE_WINDOW", self.on_close)

        if args.baud:
            self.var_baud.set(str(args.baud))
        if args.port:
            self.var_mode.set("serial")
            self.var_port.set(args.port)
            self.connect()
        elif args.sim:
            self.var_mode.set("sim")
            self.connect()

    # ------------------------------------------------------------ widgets --
    def _build(self):
        top = ttk.Frame(self.root, padding=(8, 6))
        top.pack(fill="x")

        ttk.Label(top, text="连接:").pack(side="left")
        self.var_mode = tk.StringVar(value="sim")
        self.var_port = tk.StringVar(value="COM8")
        self.var_baud = tk.StringVar(value="115200")
        self.cb_mode = ttk.Combobox(top, textvariable=self.var_mode, width=8,
                                    values=("sim", "serial"), state="readonly")
        self.cb_mode.pack(side="left", padx=4)
        self.cb_mode.bind("<<ComboboxSelected>>", lambda e: self._mode_changed())
        ttk.Label(top, text="端口").pack(side="left")
        self.cb_port = ttk.Combobox(top, textvariable=self.var_port, width=10,
                                    values=self._ports())
        self.cb_port.pack(side="left", padx=4)
        ttk.Label(top, text="波特率").pack(side="left")
        self.cb_baud = ttk.Combobox(top, textvariable=self.var_baud, width=8,
                                    values=BAUDS)
        self.cb_baud.pack(side="left", padx=4)
        self.btn_conn = ttk.Button(top, text="连接", command=self.toggle)
        self.btn_conn.pack(side="left", padx=6)
        # pulls the RA4M1 out of the SAM-BA bootloader (see vxlink.wake_device)
        self.btn_wake = ttk.Button(top, text="复位设备", command=self.wake)
        self.btn_wake.pack(side="left", padx=(0, 6))
        self.var_status = tk.StringVar(value="未连接")
        ttk.Label(top, textvariable=self.var_status, foreground="#555").pack(side="left", padx=6)

        # the fixed rows are packed before the expanding area, so the command
        # line can never be pushed off the bottom of the window
        self.var_prog = tk.StringVar(value="")
        ttk.Label(self.root, textvariable=self.var_prog, anchor="w").pack(
            side="bottom", fill="x", padx=8)
        self.pb = ttk.Progressbar(self.root, mode="determinate", maximum=100)
        self.pb.pack(side="bottom", fill="x", padx=8)

        bottom = ttk.Frame(self.root, padding=(8, 6))
        bottom.pack(side="bottom", fill="x")
        ttk.Label(bottom, text="VX>").pack(side="left")
        self.ent = ttk.Entry(bottom, font=MONO)
        self.ent.pack(side="left", fill="x", expand=True, padx=6)
        self.ent.bind("<Return>", lambda e: self.send_line())
        self.ent.bind("<Up>", self._hist_up)
        self.ent.bind("<Down>", self._hist_down)
        self.ent.bind("<Control-c>", lambda e: self.send_raw(b"\x03"))
        ttk.Button(bottom, text="发送", command=self.send_line).pack(side="left")
        ttk.Button(bottom, text="Ctrl-C", command=lambda: self.send_raw(b"\x03")).pack(side="left", padx=(6, 0))

        mid = ttk.Frame(self.root, padding=(8, 0))
        mid.pack(fill="both", expand=True)

        # terminal
        left = ttk.Frame(mid)
        left.pack(side="left", fill="both", expand=True)
        self.txt = tk.Text(left, wrap="char", font=MONO, bg="#0c0c0c", fg="#e6e6e6",
                           insertbackground="#e6e6e6", relief="flat", padx=8, pady=6)
        self.txt.pack(side="left", fill="both", expand=True)
        sb = ttk.Scrollbar(left, command=self.txt.yview)
        sb.pack(side="right", fill="y")
        self.txt.configure(yscrollcommand=sb.set, state="disabled")
        self.txt.tag_configure("err", foreground="#ff6b6b")
        self.txt.tag_configure("ok", foreground="#7ee787")

        # device files
        right = ttk.Frame(mid, padding=(8, 0))
        right.pack(side="right", fill="y")
        ttk.Label(right, text="设备文件 (双击下载)").pack(anchor="w")
        btns = ttk.Frame(right)
        btns.pack(side="bottom", fill="x", pady=6)
        ttk.Button(btns, text="刷新", command=self.refresh).pack(fill="x")
        ttk.Button(btns, text="上传到设备…", command=self.upload).pack(fill="x", pady=(6, 0))
        ttk.Button(btns, text="下载到本机…", command=self.download).pack(fill="x", pady=(6, 0))
        self.lst = tk.Listbox(right, width=26, height=10, font=MONO,
                              activestyle="none", exportselection=False)
        self.lst.pack(fill="both", expand=True)
        self.lst.bind("<Double-Button-1>", lambda e: self.download())
        self._mode_changed()

    def _ports(self):
        try:
            from serial.tools import list_ports
            return [p.device for p in list_ports.comports()] or ["COM8"]
        except Exception:
            return ["COM8", "COM3", "COM4", "COM5", "COM6", "COM7"]

    def _mode_changed(self):
        st = "readonly" if self.var_mode.get() == "sim" else "normal"
        self.cb_port.configure(state=st)
        self.cb_baud.configure(state=st)
        self.btn_wake.configure(state="disabled" if self.var_mode.get() == "sim" else "normal")

    # --------------------------------------------------------------- I/O ---
    def write_text(self, text, tag=None):
        self.txt.configure(state="normal")
        if tag:
            self.txt.insert("end", text, tag)
        else:
            self.txt.insert("end", text)
        self.txt.see("end")
        self.txt.configure(state="disabled")

    def _drain_ui(self):
        try:
            while True:
                kind, payload = self.ui.get_nowait()
                if kind == "text":
                    self.write_text(payload)
                elif kind == "progress":
                    self.pb["value"] = payload
                    self.var_prog.set("传输中 %.0f%%" % payload)
                elif kind == "status":
                    self.var_status.set(payload)
                elif kind == "files":
                    self.lst.delete(0, "end")
                    for f in payload:
                        self.lst.insert("end", f)
                elif kind == "done":
                    self.pb["value"] = 0
                    self.var_prog.set(payload)
                elif kind == "wake":
                    if payload:
                        self.var_status.set("设备已复位, 正在重新连接 ...")
                        self.connect()
                    else:
                        self.var_status.set("复位失败: 设备仍无应答")
                        messagebox.showerror(
                            "复位失败",
                            "K# 发出去之后仍然没有回应。\n"
                            "用 flash_arduino.ps1 重新烧写一次(会先用 SWD 把 RA4M1 停住, "
                            "再写 flash, 最后让它从应用启动)。")
        except queue.Empty:
            pass
        self._after_id = self.root.after(50, self._drain_ui)

    def _pump(self, text):
        self.ui.put(("text", text))

    def worker_loop(self):
        """Owns every read: idle text pump, shell commands and transfers."""
        while self.sess is not None:
            act = None
            try:
                act = self.actions.get(timeout=0.03)
            except queue.Empty:
                pass
            if self.sess is None:
                return
            try:
                if act is None:
                    chunk = self.sess.link.read(0, timeout=0.03)
                    if chunk:
                        self._pump(chunk.decode("utf-8", "replace"))
                    continue
                kind = act[0]
                if kind == "cmd":
                    out = self.sess.command(act[1], timeout=act[2] if len(act) > 2 else 8.0)
                    self.ui.put(("text", out))
                    if act[1].strip().upper().startswith("DIR"):
                        self.ui.put(("files", parse_dir(out)))
                elif kind == "raw":
                    self.sess.link.write(act[1])
                elif kind == "put":
                    out = self.sess.put(act[1], act[2],
                                        progress=lambda p: self.ui.put(("progress", p)))
                    self.ui.put(("text", out))
                    self.ui.put(("done", "上传完成: %s" % os.path.basename(act[1])))
                    self.actions.put(("cmd", "DIR /M"))
                elif kind == "get":
                    name, data = self.sess.get(act[1],
                                               progress=lambda p: self.ui.put(("progress", p)))
                    local = act[2]
                    with open(local, "wb") as f:
                        f.write(data)
                    self.ui.put(("text", "saved %s (%d bytes)\n" % (local, len(data))))
                    self.ui.put(("done", "下载完成: %s (%d 字节)" % (name, len(data))))
            except vxlink.LinkError as e:
                self.ui.put(("text", "\n[传输失败] %s\n" % e))
                self.ui.put(("done", "失败: %s" % e))
            except Exception as e:                        # noqa: BLE001
                self.ui.put(("text", "\n[错误] %r\n" % (e,)))
                self.ui.put(("done", "错误"))
                if not self.sess or not self.sess.link.alive:
                    self.disconnect()

    # ------------------------------------------------------------ connect --
    def toggle(self):
        if self.connected:
            self.disconnect()
        else:
            self.connect()

    def connect(self):
        mode = self.var_mode.get()
        port = self.var_port.get()
        try:
            if mode == "serial":
                link = vxlink.SerialTransport(port, int(self.var_baud.get()))
            else:
                exe = self.args.sim_exe or os.path.abspath(
                    os.path.join(HERE, "..", "_tmp", "vxos.exe"))
                link = vxlink.SimTransport(exe, cwd=os.path.dirname(exe))
            link.start()
        except Exception as e:                            # noqa: BLE001
            self.var_status.set("连接失败")
            if mode == "serial" and not vxlink.have_pyserial():
                self.reexec_for_pyserial(port, str(self.var_baud.get()), str(e))
            else:
                messagebox.showerror("连接失败", str(e))
            return

        sess = vxlink.VxSession(link)
        # Talk to it before claiming success: a serial port opens happily while
        # the board is mute (bootloader, wrong baud, bridge re-rated), and a GUI
        # that says "已连接" with an empty terminal is worse than an error.
        banner = b""
        try:
            banner = sess.sync(timeout=2.5 if mode == "serial" else 3.0)
        except Exception as e:                            # noqa: BLE001
            link.close()
            self.var_status.set("设备无应答")
            messagebox.showerror("连接失败", "%s\n%s" % (port, e))
            return
        if not banner.strip():
            link.close()
            self.var_status.set("设备无应答" if mode == "serial" else "仿真器无输出")
            if mode == "serial":
                messagebox.showerror(
                    "设备无应答",
                    "%s 打开了但没有回应。\n\n"
                    "板子多半停在 SAM-BA bootloader 里(串口被以 1200 bps 打开过, 或者"
                    "连续复位了两次), 此时它是完全静默的。\n\n"
                    "点「复位设备」即可把它唤回 VX-OS (命令 K# @230400);\n"
                    "如果还是不行, 用 flash_arduino.ps1 重新烧写一次。" % port)
            else:
                messagebox.showerror("仿真器无输出", "vxos.exe 没有启动: %s" % self.var_exe())
            return

        self.sess = sess
        self.connected = True
        self.btn_conn.configure(text="断开")
        self.var_status.set("已连接 (%s)" % ("仿真器" if mode == "sim" else port))
        self.write_text(banner.decode("utf-8", "replace"))
        self.worker = threading.Thread(target=self.worker_loop, daemon=True)
        self.worker.start()
        self.actions.put(("cmd", "DIR /M"))

    def reexec_for_pyserial(self, port, baud, why):
        """Relaunch this window under an interpreter that has pyserial.

        Machines here carry several Python versions and only one of them has the
        serial library; the one Windows picks for .py files is often not that
        one (here: 3.10 has pyserial, 3.12/3.13 do not).  Showing "No module
        named 'serial'" and stopping is useless, so the same window is started
        again with an interpreter that can do it - already connected to `port`.
        """
        other = vxlink.python_with_pyserial()
        if not other or os.environ.get("VX_NO_REEXEC"):
            messagebox.showerror("缺少 pyserial", why)
            return
        messagebox.showinfo(
            "换一个 Python 打开串口",
            "当前这个 Python 没装 pyserial，改用已经装好的：\n%s\n\n窗口会重新打开并连接 %s。"
            % (other, port))
        env = dict(os.environ)
        env["VX_NO_REEXEC"] = "1"
        argv = [other, os.path.abspath(__file__), "--port", str(port),
                "--baud", str(baud)]
        try:
            subprocess.Popen(argv, env=env)
        except Exception as e:                            # noqa: BLE001
            messagebox.showerror("重新启动失败", "%s\n%s" % (other, e))
            return
        self.on_close()

    def var_exe(self):
        return self.args.sim_exe or os.path.abspath(
            os.path.join(HERE, "..", "_tmp", "vxos.exe"))

    def wake(self):
        """Serial only: reset the RA4M1 out of the bootloader, then reconnect."""
        if self.var_mode.get() != "serial":
            return
        port = self.var_port.get()
        baud = int(self.var_baud.get())
        if self.connected:
            self.disconnect()
        self.var_status.set("正在复位 %s ..." % port)
        self.root.update_idletasks()

        def run():                                        # noqa: WPS430
            text = b""
            try:
                text = vxlink.wake_device(port, baud)
            except Exception as e:                        # noqa: BLE001
                self.ui.put(("text", "\n[复位失败] %s\n" % e))
            if text:
                self.ui.put(("text", "\n[设备已复位]\n" + text.decode("utf-8", "replace")))
            self.ui.put(("wake", bool(text)))

        threading.Thread(target=run, daemon=True).start()

    def disconnect(self):
        self.connected = False
        self.btn_conn.configure(text="连接")
        self.var_status.set("未连接")
        s, self.sess = self.sess, None
        if s:
            try:
                s.link.close()
            except Exception:
                pass

    def on_close(self):
        self.disconnect()
        try:                       # a pending _drain_ui would fire on a dead window
            self.root.after_cancel(self._after_id)
        except Exception:          # noqa: BLE001
            pass
        self.root.destroy()

    # ------------------------------------------------------------- actions --
    def send_line(self):
        line = self.ent.get()
        if not self.connected:
            messagebox.showinfo("未连接", "先连接设备或仿真器")
            return
        self.ent.delete(0, "end")
        if line.strip():
            self.history.append(line)
            self.hist_pos = len(self.history)
        self.actions.put(("cmd", line, 20.0 if line.strip().upper().startswith(
            ("RUN", "CC", "EXT", "FORMAT")) else 8.0))

    def send_raw(self, data):
        if self.connected:
            self.actions.put(("raw", data))

    def _hist_up(self, event=None):
        if self.history and self.hist_pos > 0:
            self.hist_pos -= 1
            self.ent.delete(0, "end")
            self.ent.insert(0, self.history[self.hist_pos])

    def _hist_down(self, event=None):
        if self.hist_pos < len(self.history) - 1:
            self.hist_pos += 1
            self.ent.delete(0, "end")
            self.ent.insert(0, self.history[self.hist_pos])
        else:
            self.hist_pos = len(self.history)
            self.ent.delete(0, "end")

    def refresh(self):
        if self.connected:
            self.actions.put(("cmd", "DIR /M"))

    def upload(self):
        if not self.connected:
            messagebox.showinfo("未连接", "先连接设备或仿真器")
            return
        path = filedialog.askopenfilename(title="选择要上传的文件")
        if not path:
            return
        name = vxlink.vx_name(path)
        if name != os.path.basename(path).upper():
            messagebox.showinfo("文件名", "设备用 8.3 文件名, 已改为 %s" % name)
        # 56 x 128 B blocks on the board (the whole RA4M1 data flash).  The device
        # still refuses anything that does not fit what is *free*, with
        # "not enough room: N bytes needed, M free" - this is just an early hint.
        if os.path.getsize(path) > 56 * 128:
            messagebox.showwarning("太大", "设备文件系统一共 7KB (56 x 128 字节), 这个文件放不下")
            return
        self.var_prog.set("正在上传 %s ..." % name)
        self.actions.put(("put", path, name))

    def download(self):
        if not self.connected:
            messagebox.showinfo("未连接", "先连接设备或仿真器")
            return
        sel = self.lst.curselection()
        remote = self.lst.get(sel[0]).split()[0] if sel else None
        if not remote:
            remote = SimpleAsk(self.root, "下载哪个文件?", default="HELLO.C").result
            if not remote:
                return
        local = filedialog.asksaveasfilename(title="保存到", initialfile=remote)
        if not local:
            return
        self.var_prog.set("正在下载 %s ..." % remote)
        self.actions.put(("get", remote, local))


class SimpleAsk(object):
    """One-field modal prompt (tkinter has no built-in askstring without simpledialog)."""

    def __init__(self, parent, prompt, default=""):
        from tkinter import simpledialog
        self.result = simpledialog.askstring("VX-OS", prompt, initialvalue=default,
                                             parent=parent)


def parse_dir(text):
    """DIR /M output -> 'NAME.EXT  size' lines for the listbox."""
    out = []
    for line in text.replace("\r", "\n").split("\n"):
        parts = line.split()
        if len(parts) == 3 and parts[1].isdigit() and parts[2] in ("F", "D"):
            if parts[2] == "D":
                out.append("%-12s   <DIR>" % parts[0])
            else:
                out.append("%-12s %6s" % (parts[0], parts[1]))
    return out


def main():
    ap = argparse.ArgumentParser(description="VX-OS 终端 + 文件传输 (图形界面)")
    ap.add_argument("--port", help="串口, 例如 COM8")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--sim", action="store_true", help="连接 PC 仿真器")
    ap.add_argument("--sim-exe", default=None)
    args = ap.parse_args()
    root = tk.Tk()
    App(root, args)
    root.mainloop()
    return 0


if __name__ == "__main__":
    sys.exit(main())

