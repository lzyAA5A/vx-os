# -*- coding: utf-8 -*-
"""Run a list of shell commands against VX-OS on the real UNO R4 WiFi.

    python tools/unor4_shell_test.py <port> <cmdfile>

The file holds one command per line ('#' comments and blank lines ignored).
Everything the board prints is echoed with a transcript marker so a failure is
easy to see.
"""
import re
import sys
import time

import serial

PROMPT = re.compile(rb'VX:\\[^\r\n]{0,48}>[ \t]*$')


def run(port, baud, cmds, per_cmd=6.0):
    s = serial.Serial(port, baud, timeout=0.1)
    time.sleep(0.2)
    s.reset_input_buffer()
    ok = 0
    for cmd in cmds:
        s.write(cmd.encode() + b'\r')
        buf = b''
        dl = time.time() + per_cmd
        while time.time() < dl:
            buf += s.read(512)
            if PROMPT.search(buf):
                break
        got = PROMPT.search(buf) is not None
        ok += 1 if got else 0
        print('$ %s' % cmd)
        text = buf.decode('utf-8', 'replace').replace('\r\n', '\n')
        for line in text.split('\n'):
            if line.strip():
                print('   | ' + line)
        if not got:
            print('   |> NO PROMPT within %.0fs' % per_cmd)
        print()
    s.close()
    print('%d/%d commands answered' % (ok, len(cmds)))
    return 0 if ok == len(cmds) else 1


if __name__ == '__main__':
    port = sys.argv[1] if len(sys.argv) > 1 else 'COM8'
    baud = 115200
    path = sys.argv[2] if len(sys.argv) > 2 else None
    if path:
        cmds = [l.strip() for l in open(path, 'r', encoding='utf-8')
                if l.strip() and not l.startswith('#')]
    else:
        cmds = [l.strip() for l in sys.stdin if l.strip()]
    sys.exit(run(port, baud, cmds))
