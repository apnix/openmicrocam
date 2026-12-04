#!/usr/bin/env python3
"""microcam_jpd.ko against the stock mi_jpd.ko: jpdcalls.c's calls — every /dev/mi_jpd ioctl with good and wrong
arguments, the ring path through mi_sys's output port, the device file's commands and read view — run on each module,
one case a call: the same answer on both, or a difference listed below as decided, or FAIL.

usage: jpdcompare.py [--json] [--ko FILE] [--good JPEG] [--hang JPEG]     details: $MICROCAM_LOGS/jpdcompare-<date>.log
  --ko    our module to load (default: the camera's /customer/microcam/microcam_jpd.ko)
  --good  a JPEG the engine finishes with its input unpadded; --hang one it does not (both on the camera)
Each module runs on a device no other process has open: swapped live while none has /dev/mi_jpd open; when one has (microcamd, once it showed a
picture) the camera is rebooted onto the other one instead — the stock module unloads even then, and the holder's next
call would run into its unloaded code (jpd.stock for the stock one). The module loaded at the start is
loaded again at the end.
"""
import argparse, os, subprocess, sys, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
CAM = os.path.join(HERE, '..', 'cam')
STOCK = '/config/modules/4.9.227/mi_jpd.ko'
OURS = '/customer/microcam/microcam_jpd.ko'

# The answers of ours that differ from the stock module's on purpose (the user's decisions); a case named here passes
# when the two differ, and fails when they do not.
DECIDED = {
    'DirectBufDecode other unpadded': 'read window to 16 bytes: ours finishes the picture the stock one never does',
    'ring decode other unpadded': 'read window to 16 bytes, on the ring',
    # what follows from it: that picture counted as decoded on ours
    'GetChnStatus after decode': 'one picture more decoded (read window)',
    'GetChnStatus ring': 'one picture more decoded (read window)',
    'view #2': 'one picture more decoded: IsrDoneCnt (read window)',
    'view #3': 'one picture more decoded: IsrDoneCnt (read window)',
    'view #6': 'one picture more decoded (read window)',
    'view #7': 'one picture more decoded (read window)',
    'DirectBufDecode out too small': 'an output smaller than the picture: ILLEGAL_PARAM, the stock one answers 0',
    'QueryStreamInfo header cut': 'a header given up late in the parse: NOT_SUPPORT, the stock one answers 0 with 0 x 0',
    'GetChnAttr other channel during it': "GetStreamBuf's wait holds up its own channel's calls only",
    'PutStreamBuf beyond the reservation': 'a commit longer than the reservation: ILLEGAL_PARAM',
    'PutStreamBuf again': 'a reservation committed twice: ILLEGAL_PARAM',
    'GetChnStatus chn 2': 'the two refused commits not counted: fewer sent, fewer bytes left',
    'DirectBufDecode realtime-bound': "after a REALTIME ring decode: ours the caller's frame, the stock one times out",
    'DirectBufDecode realtime-bound frame': "after a REALTIME ring decode: ours the caller's frame, the stock one times out",
    'GetChnStatus realtime': 'one picture more decoded (the direct decode after the REALTIME one)',
}

# Calls not made on the stock module because they break it (jpdcalls.c UNSAFE): ours must answer as the stock
# module's specification says it checks, and does not break.
UNSAFE = {
    'InitDev dev 1': ('rc=a0202001', 'the stock module runs on memory past its one device (it answered 0x07)'),
    'QueryStreamInfo va 0': ('rc=a0202003 pic=0x0 fmt=dead buf=0x0', 'the stock module lowers its task count below 0'),
    'QueryStreamInfo len 0': ('rc=a0202003 pic=0x0 fmt=dead buf=0x0', 'the stock module lowers its task count below 0'),
    'DirectBufDecode header cut': ('rc=a0202008', 'the stock module starts the engine on the parser state it freed [I]'),
    'RingPool_GetRingPoolInfo wrong handle': ('rc=a0202003 size=0', "mi_sys's check of the pool stops the kernel"),
}

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
ap.add_argument('--ko')
ap.add_argument('--good', default='/mnt/PHOTO/P00001.jpg')
ap.add_argument('--hang', default='/mnt/PHOTO/P00003.jpg')
a = ap.parse_args()
rep = camlib.Report('jpdcompare', a.json)


def sh(cmd, t=30):
    rc, out = camlib.sh(cmd, t)
    rep.detail(f'$ {cmd}\n{out}')
    return rc, out


def loaded():
    """'ours', 'stock' or None."""
    _, out = sh('lsmod')
    names = [l.split()[0] for l in out.splitlines() if l.strip()]
    return 'ours' if 'microcam_jpd' in names else 'stock' if 'mi_jpd' in names else None


def reboot_onto(which):
    flag = 'rm -f /customer/fast/jpd.stock' if which == 'ours' else 'touch /customer/fast/jpd.stock'
    sh(f'{flag}; sync; (sleep 1; reboot) >/dev/null 2>&1 & true')
    time.sleep(8)
    for what, secs in (('up', 150), ('microcamd', 90)):
        if subprocess.run([CAM, 'wait', what, str(secs)], capture_output=True).returncode:
            sys.exit(f'jpdcompare: the camera did not come back ({what})')


def held():
    """A process has /dev/mi_jpd open."""
    _, out = sh('ls -l /proc/[0-9]*/fd 2>/dev/null | grep -c mi_jpd')
    return out.strip() != '0'


def load(which, ko):
    """`which` loaded on a device nobody else has open: swapped live, or by a reboot when a process holds it."""
    if loaded() == which and not held():
        return
    now = 'microcam_jpd' if which == 'stock' else 'mi_jpd'
    new = STOCK if which == 'stock' else ko
    if loaded() != which and not held():
        rc, _ = sh(f'rmmod {now} && insmod {new}')
        if rc == 0 and loaded() == which:
            return
    reboot_onto(which)
    if loaded() != which:
        sys.exit(f'jpdcompare: the {which} module did not load')


def calls(which):
    """jpdcalls' lines as (call, answer), numbered where a call repeats."""
    env = dict(os.environ, TMO='120', RENV='STOCK=1' if which == 'stock' else 'STOCK=0')
    out = subprocess.run([os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, 'jpdcalls.c'), a.good, a.hang],
                         capture_output=True, text=True, env=env).stdout
    rep.detail(out)
    seen, rows = {}, []
    for l in out.splitlines():
        if ': ' not in l or l.startswith('CamOs'):
            continue
        k, v = l.split(': ', 1)
        seen[k] = seen.get(k, 0) + 1
        rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
    return rows


start = loaded()
ko = OURS
if a.ko:
    srv = subprocess.Popen([sys.executable, '-m', 'http.server', '8013', '--bind', camlib.HOST, '-d',
                            os.path.dirname(os.path.abspath(a.ko))], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(0.5)
    sh(f'wget -q -O /tmp/microcam_jpd.ko http://{camlib.HOST}:8013/{os.path.basename(a.ko)}')
    srv.terminate()
    ko = '/tmp/microcam_jpd.ko'
order = ['stock', 'ours'] if start != 'ours' else ['ours', 'stock']
got = {}
for which in order:
    load(which, ko)
    got[which] = calls(which)
if start and loaded() != start:
    load(start, ko)

stock, ours = dict(got['stock']), dict(got['ours'])
for k, _ in got['stock'] + [r for r in got['ours'] if r[0] not in stock]:
    s, o = stock.get(k, '(none)'), ours.get(k, '(none)')
    if k in UNSAFE:
        want, why = UNSAFE[k]
        rep.case(k, o == want, f'not made on the stock module: {why}' + ('' if o == want else f'; ours «{o}»'))
    elif k in DECIDED:
        rep.case(k, s != o, DECIDED[k] if s != o else 'the decided difference is not there')
    else:
        rep.case(k, s == o, '' if s == o else f'stock «{s}», ours «{o}»')
    if s != o or k in DECIDED:
        rep.detail(f'{k}\n  stock: {s}\n  ours:  {o}')
print(f'{rep.fails} failed · {len(stock)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
