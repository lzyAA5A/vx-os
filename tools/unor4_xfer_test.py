# -*- coding: utf-8 -*-
"""End-to-end test of the VX-OS host tools against the REAL board over USB
serial: list, upload a C program, compile it on the MCU, run it, download a
file back and compare byte for byte."""
import os
import sys
import time

TOOLS = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, TOOLS)
import vxlink  # noqa: E402

PORT = sys.argv[1] if len(sys.argv) > 1 else 'COM8'
BAUD = 115200
TMP = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), '_tmp')

PROG = '''/* uploaded over USB serial, compiled + run on the RA4M1 */
int main()
{
    int i;
    int s;
    s = 0;
    for (i = 1; i <= 20; i = i + 1) s = s + i;
    con_write("sum 1..20 = ");
    con_writeint(s);
    con_writeln();
    return 0;
}
'''

checks = []


def check(name, cond, detail=''):
    checks.append((name, cond, detail))
    print('%-38s %s  %s' % (name, 'PASS' if cond else 'FAIL', detail))


def kernel_version():
    """Read VX_VERSION out of include/vx.h so this test follows the source."""
    try:
        for line in open(os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'include', 'vx.h'), 'r', errors='replace'):
            if line.startswith('#define VX_VERSION'):
                return line.split('"')[1]
    except OSError:
        pass
    return '0.9'


def main():
    want = kernel_version()
    s = vxlink.open_session('port', PORT, BAUD, log=None)
    time.sleep(0.4)
    s.sync()
    out = s.command('VER')
    check('board answers VER %s' % want, ('VX-OS ' + want) in out, '')
    check('target is unor4wifi', 'unor4wifi' in out, '')

    out = s.command('DIR')
    check('DIR lists HELLO.C', 'HELLO' in out, '')

    src = os.path.join(TMP, 'SUM20.C')
    open(src, 'wb').write(PROG.encode())
    s.put(src, 'SUM20.C')

    out = s.command('DIR')
    check('uploaded file listed', 'SUM20' in out, '')

    out = s.command('CC SUM20.C', timeout=30)
    check('compiled on the MCU', 'SUM20.VX' in out, out.strip().splitlines()[-1] if out.strip() else '')

    out = s.command('RUN SUM20.C', timeout=30)
    check('runs and prints sum=210', '210' in out, '')

    got, blob = (None, b'')
    r = s.get('SUM20.C')
    if isinstance(r, tuple) and len(r) == 2:
        got, blob = r
    check('downloaded bytes identical', blob == PROG.encode(),
          '%d vs %d bytes' % (len(blob), len(PROG)))

    # a binary payload too (the FS has ~2.4 KB free, stay under it)
    blob_in = bytes((i * 7 + 3) & 0xFF for i in range(900))
    bpath = os.path.join(TMP, 'BIN900.BIN')
    open(bpath, 'wb').write(blob_in)
    try:
        s.put(bpath, 'BIN900.BIN')
        r = s.get('BIN900.BIN')
        got2 = r[1] if isinstance(r, tuple) else b''
        check('binary 900B round trip', got2 == blob_in, '%d bytes' % len(got2))
    except Exception as e:
        check('binary 900B round trip', False, str(e))
    s.command('DEL BIN900.BIN')
    s.command('DEL SUM20.VX')
    s.command('DEL SUM20.C')
    s.link.close()

    bad = [c for c in checks if not c[1]]
    print('\n%d/%d checks passed' % (len(checks) - len(bad), len(checks)))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
