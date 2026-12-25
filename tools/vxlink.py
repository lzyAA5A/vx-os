#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""vxlink - link layer for talking to a VX-OS device (real board or simulator).

Two transports, one protocol:

    SerialTransport('COM8', 115200)   a real UNO R4 WiFi (USB CDC console)
    SimTransport(r'...\\_tmp\\vxos.exe')  the PC build of the same kernel

On top of the byte stream sit the two things a user wants:

    VxSession.command('DIR')             send a shell command, get its text back
    VxSession.put(local, remote)         host -> device  (the device's PUT cmd)
    VxSession.get(remote, local)         device -> host  (the device's GET cmd)

The transfer is XMODEM-CRC with 128-byte blocks, block 0 carrying the file
name and size.  See include/vx_xfer.h for the on-device side of the same
protocol; tools/vxcli.py and tools/vxterm.py are the CLI and the GUI on top of
this module.
"""

import os
import queue
import re
import subprocess
import sys
import threading
import time

SOH = 0x01
EOT = 0x04
ACK = 0x06
NAK = 0x15
CAN = 0x18
SUB = 0x1A
BLK = 128
DEV_BLOCKS = 56          # VX_NBLOCK: 56 x 128 B = 7168 B of file data

PROMPT_RE = re.compile(rb"VX:\\[^\r\n]{0,40}>[ \t]*$")
ANSI_RE = re.compile(rb"\x1b\[[0-9;?]*[A-Za-z]")


class LinkError(Exception):
    pass


# ------------------------------------------------------- pyserial plumbing --
# Only the serial transport needs pyserial; the simulator (--sim) does not.
# On a machine with several Python versions it is common that only one of them
# has it installed, so instead of dying with "No module named 'serial'" the
# tools look for an interpreter that does have it and offer to restart there.

_PYSERIAL_CACHE = {}


def have_pyserial():
    """True when `import serial` works in this interpreter."""
    if "self" not in _PYSERIAL_CACHE:
        try:
            import serial                                    # noqa: F401
            _PYSERIAL_CACHE["self"] = True
        except ImportError:
            _PYSERIAL_CACHE["self"] = False
    return _PYSERIAL_CACHE["self"]


def _python_candidates():
    """Interpreters worth asking, best first: same install, siblings, PATH."""
    out = []
    if os.name == "nt":
        base = os.path.dirname(os.path.dirname(os.path.abspath(sys.executable)))
        try:
            for name in sorted(os.listdir(base), reverse=True):
                exe = os.path.join(base, name, "python.exe")
                if name.lower().startswith("python") and os.path.isfile(exe):
                    out.append(exe)
        except OSError:
            pass
    out.append(sys.executable)
    seen, uniq = set(), []
    for exe in out:
        key = os.path.normcase(os.path.abspath(exe))
        if key not in seen and os.path.isfile(exe):
            seen.add(key)
            uniq.append(exe)
    return uniq


def python_with_pyserial():
    """Path of an interpreter that can `import serial`, or None."""
    if have_pyserial():
        return sys.executable
    if "found" in _PYSERIAL_CACHE:
        return _PYSERIAL_CACHE["found"]
    cur = os.path.normcase(os.path.abspath(sys.executable))
    found = None
    for exe in _python_candidates():
        if os.path.normcase(os.path.abspath(exe)) == cur:
            continue
        try:
            r = subprocess.call([exe, "-c", "import serial"],
                                stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)
        except OSError:
            continue
        if r == 0:
            found = exe
            break
    _PYSERIAL_CACHE["found"] = found
    return found


def pyserial_help():
    """The message shown when serial mode is used without pyserial."""
    other = python_with_pyserial()
    lines = [
        "缺少串口库 pyserial (只有串口模式需要, 仿真器模式 --sim 不需要).",
        "",
        "装一下就行 (任选一条):",
        "  \"%s\" -m pip install pyserial" % sys.executable,
    ]
    if other:
        lines += [
            "",
            "这台机器上这个解释器已经装好了:",
            "  \"%s\"" % other,
        ]
    lines += [
        "",
        "临时用法: 用有 pyserial 的 python 启动本程序;",
        "或者先连仿真器 (--sim) 试功能.",
    ]
    return "\n".join(lines)


def crc16(data: bytes) -> int:
    """XMODEM CRC16: poly 0x1021, init 0, over the payload only."""
    crc = 0
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def strip_ansi(data: bytes) -> bytes:
    return ANSI_RE.sub(b"", data)


def vx_name(name: str) -> str:
    """Make a local file name legal on the device: 8.3-ish, <=12 chars, no
    spaces (a space would split the PUT/GET command line)."""
    base = os.path.basename(name).upper()
    out = "".join(c if (c.isalnum() or c in "._-$~") else "_" for c in base)
    if not out:
        out = "FILE.BIN"
    if len(out) > 12:
        stem, dot, ext = out.rpartition(".")
        if dot and 0 < len(ext) <= 3:
            out = stem[:12 - len(ext) - 1] + "." + ext
        else:
            out = out[:12]
    return out


# --------------------------------------------------------------------- link --
class Link(object):
    """A byte pipe with a reader thread, so reads can time out."""

    def __init__(self):
        self._q = queue.Queue()
        self._stop = threading.Event()
        self._buf = bytearray()
        self._alive = True

    # -- subclass hooks ------------------------------------------------------
    def _pump(self, timeout):        # -> bytes (b'' on timeout), raise on EOF
        raise NotImplementedError

    def _write(self, data):
        raise NotImplementedError

    def _shutdown(self):
        pass

    # -- plumbing -----------------------------------------------------------
    def start(self):
        self._t = threading.Thread(target=self._reader, daemon=True)
        self._t.start()
        return self

    def _reader(self):
        while not self._stop.is_set():
            try:
                chunk = self._pump(0.05)
            except Exception:
                self._alive = False
                self._q.put(b"")
                return
            if chunk:
                self._q.put(chunk)

    def write(self, data):
        if isinstance(data, str):
            data = data.encode("utf-8", "replace")
        return self._write(data)

    def close(self):
        self._stop.set()
        self._alive = False
        try:
            self._shutdown()
        except Exception:
            pass

    @property
    def alive(self):
        return self._alive

    # -- reading ------------------------------------------------------------
    def _fill(self, timeout):
        """Pull whatever is queued into self._buf.  True if bytes arrived."""
        got = False
        deadline = time.time() + timeout
        while True:
            left = deadline - time.time()
            try:
                chunk = self._q.get(timeout=max(0.0, left) if left > 0 else 0.001)
            except queue.Empty:
                break
            if not chunk:
                if not self._alive:
                    raise LinkError("device disconnected")
                break
            self._buf += chunk
            got = True
            if time.time() >= deadline:
                break
        return got

    def read(self, n=None, timeout=0.5):
        """Read exactly n bytes (waiting up to timeout), or everything if n is 0/None."""
        if n is None or n <= 0:
            self._fill(timeout)
            out = bytes(self._buf)
            self._buf.clear()
            return out
        deadline = time.time() + timeout
        while len(self._buf) < n and time.time() < deadline:
            self._fill(0.05)
        out = bytes(self._buf[:n])
        del self._buf[:n]
        return out

    def read_until(self, deadline, pattern=PROMPT_RE):
        """Accumulate until the shell prompt shows up (or the deadline passes)."""
        while True:
            if pattern.search(self._buf):
                break
            if time.time() >= deadline:
                break
            self._fill(0.03)
        out = strip_ansi(bytes(self._buf))
        self._buf.clear()
        return out

    def drain(self):
        out = bytes(self._buf)
        self._buf.clear()
        return out

    def expect_byte(self, timeout, want=None):
        """Wait for one interesting byte; text/noise in between is dropped."""
        deadline = time.time() + timeout
        while time.time() < deadline:
            if not self._buf:
                self._fill(0.05)
                continue
            b = self._buf[0]
            if want is None or b in want:
                del self._buf[:1]
                return b
            del self._buf[:1]
        return None


class SerialTransport(Link):
    def __init__(self, port, baud=115200):
        Link.__init__(self)
        # 1200/2400 bps are not speeds on this board: the ESP32 USB bridge reads
        # the CDC line coding and, at exactly those two rates, pulses the RA4M1
        # reset line (UNOR4USBBridge.ino: baud==1200 -> double reset with
        # GPIO_BOOT high, baud==2400 -> ROM DFU).  The double reset leaves the
        # on-chip bootloader in SAM-BA, which is mute on the console - the
        # "GUI says connected but nothing arrives" failure.  Never open them.
        if int(baud) in (1200, 2400):
            raise LinkError(
                "%d bps is the UNO R4 WiFi bootloader touch, not a data rate: "
                "opening %s at %d puts the RA4M1 into SAM-BA (silent). Use 115200."
                % (int(baud), port, int(baud)))
        try:
            import serial                                    # pyserial
        except ImportError:
            raise LinkError(pyserial_help())
        self.ser = serial.Serial(port, baud, timeout=0.02, write_timeout=5)

    def _pump(self, timeout):
        n = self.ser.in_waiting
        return self.ser.read(n if n else 1)

    def _write(self, data):
        self.ser.write(data)
        self.ser.flush()

    def _shutdown(self):
        self.ser.close()


class SimTransport(Link):
    """Runs the PC build of the kernel and talks to it over its stdio pipes."""

    def __init__(self, exe, cwd=None):
        Link.__init__(self)
        if not os.path.exists(exe):
            raise LinkError("simulator not found: %s" % exe)
        env = dict(os.environ)
        env["VX_PIPE"] = "1"            # live pipe mode instead of slurping stdin
        self.proc = subprocess.Popen(
            [exe], cwd=cwd or os.path.dirname(os.path.abspath(exe)), env=env,
            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, bufsize=0)

    def _pump(self, timeout):
        # blocking read - the base class calls this from a daemon thread
        buf = os.read(self.proc.stdout.fileno(), 4096)
        if not buf:
            raise LinkError("simulator exited")
        return buf

    def _write(self, data):
        self.proc.stdin.write(data)
        self.proc.stdin.flush()

    def _shutdown(self):
        try:
            self.proc.stdin.close()
        except Exception:
            pass
        try:
            self.proc.terminate()
        except Exception:
            pass


# ------------------------------------------------------------------ session --
class VxSession(object):
    """High level: shell commands plus file transfer with a VX-OS device."""

    def __init__(self, link, log=None):
        self.link = link
        self.log = log or (lambda s: None)

    # -- helpers ------------------------------------------------------------
    def _note(self, msg):
        self.log(msg)

    def sync(self, timeout=3.0):
        """Get to a known state: bare prompt."""
        self.link.write(b"\r")
        self.link.read(timeout=0.15)
        self.link.drain()
        self.link.write(b"\r")
        return self.link.read_until(time.time() + timeout)

    def command(self, line, timeout=6.0):
        """Run one shell command, return everything it printed."""
        self.link.drain()
        self.link.write(line.encode("ascii", "replace") + b"\r")
        text = self.link.read_until(time.time() + timeout)
        return text.decode("utf-8", "replace")

    # -- transfer -----------------------------------------------------------
    def put(self, local, remote=None, progress=None, timeout=30.0):
        """host -> device.  `local` is a path; `remote` defaults to its name."""
        name = vx_name(remote or local)
        with open(local, "rb") as f:
            data = f.read()
        # 56 x 128 B blocks = the whole RA4M1 data flash block pool.  The device
        # refuses anyway ("not enough room: N bytes needed, M free"); this is
        # just an early, clearer error for a file that cannot ever fit.
        if len(data) > DEV_BLOCKS * BLK:
            raise LinkError("file too large for the device filesystem "
                            "(%d > %d bytes)" % (len(data), DEV_BLOCKS * BLK))

        self.link.drain()
        self.link.write(("PUT %s\r" % name).encode("ascii"))
        self._note("PUT %s (%d bytes)" % (name, len(data)))

        # the device announces READY then polls with 'C' until we start
        deadline = time.time() + 15.0
        started = False
        while time.time() < deadline and not started:
            self.link._fill(0.05)
            i = self.link._buf.find(b"C")
            if i >= 0:
                del self.link._buf[:i + 1]
                started = True
        if not started:
            raise LinkError("device never asked for data (no 'C' handshake)")
        self._note("handshake ok")

        # packet 0: header  "NAME\0" + decimal size
        hdr = name.encode("ascii")[:19] + b"\x00" + str(len(data)).encode("ascii")
        hdr = hdr + bytes(BLK - len(hdr))
        self._send_packet(0, hdr)

        blk = 1
        off = 0
        while off < len(data):
            chunk = data[off:off + BLK]
            payload = chunk + bytes([SUB]) * (BLK - len(chunk))
            self._send_packet(blk & 0xFF, payload)
            off += len(chunk)
            blk += 1
            if progress:
                progress(100.0 * off / max(1, len(data)))

        # EOT
        for _ in range(10):
            self.link.write(bytes([EOT]))
            if self.link.expect_byte(6.0, (ACK,)) is not None:
                break
        else:
            raise LinkError("device did not acknowledge EOT")

        text = self.link.read_until(time.time() + timeout)
        return strip_ansi(text).decode("utf-8", "replace")

    def _send_packet(self, blk, payload):
        assert len(payload) == BLK
        crc = crc16(payload)
        frame = bytes([SOH, blk & 0xFF, (0xFF - blk) & 0xFF]) + payload + \
            bytes([crc >> 8, crc & 0xFF])
        for attempt in range(12):
            self.link.write(frame)
            # the device answers only after it has committed the block to its
            # flash store; a slow board can take seconds, so be patient
            r = self.link.expect_byte(10.0, (ACK, NAK, CAN))
            if r == ACK:
                return
            if r == CAN:
                tail = self.link.read(0, timeout=0.6)
                raise LinkError("device cancelled the transfer: %s"
                                % strip_ansi(tail).decode("utf-8", "replace").strip())
        raise LinkError("device rejected block %d 12 times" % blk)

    def get(self, remote, local=None, progress=None, timeout=30.0):
        """device -> host.  Returns (name, bytes)."""
        name = vx_name(remote)
        self.link.drain()
        self.link.write(("GET %s\r" % name).encode("ascii"))
        self._note("GET %s" % name)

        # wait for the device's "SENDING <n> bytes" banner, then start it
        deadline = time.time() + 15.0
        banner = b""
        while time.time() < deadline and b"SENDING" not in banner:
            self.link._fill(0.05)
            banner += bytes(self.link._buf)
            self.link._buf.clear()
        if b"SENDING" not in banner:
            raise LinkError("device did not offer the file: %s"
                            % banner.decode("utf-8", "replace").strip())
        self._note(banner.decode("utf-8", "replace").strip())

        self.link.write(b"C")

        expect = 0
        size = 0
        out = bytearray()
        while True:
            hdr = self.link.expect_byte(20.0, (SOH, EOT, CAN))
            if hdr is None:
                raise LinkError("no data from the device")
            if hdr == CAN:
                raise LinkError("device cancelled the transfer")
            if hdr == EOT:
                self.link.write(bytes([ACK]))
                break

            blk = self.link.read(1, timeout=5.0)
            nblk = self.link.read(1, timeout=5.0)
            payload = self.link.read(BLK, timeout=5.0)
            crc_hi = self.link.read(1, timeout=5.0)
            crc_lo = self.link.read(1, timeout=5.0)
            if len(payload) < BLK or not blk or not nblk or not crc_hi or not crc_lo:
                self.link.write(bytes([NAK]))
                continue
            crc = (crc_hi[0] << 8) | crc_lo[0]
            if (blk[0] + nblk[0]) & 0xFF != 0xFF or crc != crc16(payload):
                self.link.write(bytes([NAK]))
                continue
            if blk[0] == (expect - 1) & 0xFF:          # duplicate
                self.link.write(bytes([ACK]))
                continue
            if blk[0] != expect & 0xFF:
                self.link.write(bytes([CAN]))
                raise LinkError("out of order block %d" % blk[0])

            if expect == 0:
                z = payload.find(b"\x00")
                if z < 0:
                    z = len(payload)
                nm = payload[:z].decode("ascii", "replace")
                sz = payload[z + 1:].split(b"\x00")[0]
                try:
                    size = int(sz.decode("ascii"))
                except ValueError:
                    size = 0
                if nm:
                    name = nm.upper()
            else:
                out += payload
                if progress:
                    progress(100.0 * min(len(out), size or len(out)) / max(1, size or len(out)))
            expect += 1
            self.link.write(bytes([ACK]))

        if size:
            del out[size:]
        text = self.link.read_until(time.time() + timeout)
        if local:
            with open(local, "wb") as f:
                f.write(out)
            self._note("saved %s (%d bytes)" % (local, len(out)))
        return name, bytes(out)


# ------------------------------------------------------------------ factory --
BOOTLOADER_BAUD = 230400


def wake_device(port, baud=115200, timeout=8.0):
    """Boot the RA4M1 out of the SAM-BA bootloader back into VX-OS.

    Why this is needed: the board's console is silent whenever the on-chip
    bootloader is waiting for bossac - e.g. after a 1200 bps line coding, or
    after two resets in quick succession (the bootloader keeps a double-tap
    magic in VBTBKR[0]).  The app is still in flash; it just never ran.

    How: the bootloader listens at 230400 bps and `K#` is its
    NVIC_SystemReset command.  The reset makes it re-check the magic, clear it
    and jump to the sketch 0.5 s later.  The bridge forwards the CDC line
    coding to the RA4M1 UART, so this one open handle must be re-rated to
    `baud` immediately - opening a second handle loses the banner.

    Two details that cost real debugging time:
      * the port is opened at a *neutral* rate and only then set to 230400,
        because Windows caches the last baud per port: opening directly at the
        rate the port already has sends no SET_LINE_CODING, so the ESP32
        bridge keeps its old UART rate and the bootloader hears nothing.
      * `K#` is retried: a first packet can land while the bridge is still
        switching rates.

    Returns the console text (b"" means the device still says nothing).
    """
    try:
        import serial                                    # pyserial
    except ImportError:
        raise LinkError(pyserial_help())
    s = serial.Serial(port, 38400, timeout=0.2)          # never the bootloader's rate
    buf = b""
    try:
        time.sleep(0.2)
        for _ in range(3):                               # a couple of tries
            s.baudrate = BOOTLOADER_BAUD                 # forces SET_LINE_CODING
            time.sleep(0.25)
            s.reset_input_buffer()
            s.write(b"K#")
            time.sleep(0.05)
            s.baudrate = int(baud)                       # the app's console rate
            time.sleep(0.2)
            s.reset_input_buffer()
            deadline = time.time() + timeout / 3.0
            while time.time() < deadline:
                buf += s.read(256)
                if b"VX:" in buf:
                    time.sleep(0.25)
                    buf += s.read(512)
                    s.write(b"\r")                       # clear the leftover line
                    time.sleep(0.35)
                    buf += s.read(512)
                    return strip_ansi(buf)
        return strip_ansi(buf)
    finally:
        try:
            s.close()
        except Exception:
            pass


def open_session(kind="sim", target=None, baud=115200, log=None):
    """kind: 'sim' -> SimTransport(target or the default build in _tmp)."""
    if kind == "sim":
        exe = target or os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                     "..", "_tmp", "vxos.exe")
        link = SimTransport(os.path.abspath(exe), cwd=os.path.dirname(os.path.abspath(exe)))
    else:
        link = SerialTransport(target, baud)
    link.start()
    return VxSession(link, log=log)
