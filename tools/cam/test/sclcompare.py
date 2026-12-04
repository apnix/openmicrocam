#!/usr/bin/env python3
"""microcam_scl.ko against the stock mi_scl.ko: sclcalls.c's calls — every /dev/mi_scl ioctl with good and wrong
arguments: the reads and refusals on microcamd's own channel, a device of its own on the free HW scaler set up and taken
down, frames handed into a channel of its own on the frame-mode device and read back (size, strides, a CRC of the
visible bytes), and StretchBuf — run on each module, one case a call: the same answer on both, or a difference listed
below as decided, or FAIL. Two cases no caller can bring about run on ours alone, through sclfaults.ko (a ResetDevPass,
a frame mhal refuses), each checked against what the decision asks.

usage: sclcompare.py [--json]     details: $MICROCAM_LOGS/sclcompare-<date>.log
Ours is the camera's /customer/microcam/microcam_scl.ko, which the boot hook loads in place of the stock one. The module
is never swapped live — mi_vdec and every bound module stand on it — so the camera is rebooted onto each (scl.stock for
the stock one), and at the end onto the one it started with.
"""
import argparse, os, subprocess, sys, time, zlib

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
CAM = os.path.join(HERE, '..', 'cam')
OURS = '/customer/microcam/microcam_scl.ko'

# The answers of ours that differ from the stock module's on purpose (the user's decisions); a case named here passes
# when the two differ, and fails when they do not.
DECIDED = {
    'GetInputPortCrop absent': 'answers 0xA0222007 as SetInputPortCrop does, the rect left',
    'free SetChnParam rot 7': 'ILLEGAL_PARAM, not 0 with nothing stored',
}

# The cases made on ours alone (sclcalls OURS=1; «skipped» on the stock module): the answer ours must give.
OURS_ONLY = {
    'ResetDevPass types 0 0 1': (lambda v, o: v == 'rc=00000000 type 0 x1 type 1 x1',
                                 'each type of the device reset once, type 0 too'),
    'Process refused': (lambda v, o: v == 'rc=00000000', 'sclfaults loaded'),
    'Process refused in': (lambda v, o: v == 'rc=00000000', 'the frame handed in'),
    'Process refused dropped': (lambda v, o: v == 'rc=00000000 dropped at enqueue x1',
                                'the task dropped (answer 3)'),
    'Process refused out': (lambda v, o: v.endswith('no frame'), 'no frame of the refused task'),
    'Process refused given back': (lambda v, o: v == 'rc=00000000', 'sclfaults unloaded'),
    'after the refused param': (lambda v, o: v == 'rc=00000000', ''),
    'after the refused in': (lambda v, o: v == 'rc=00000000', ''),
    'after the refused out': (lambda v, o: v == o.get('down 1280x720 to 640x360 out'),
                              'the next frame as the same picture before'),
}
DOWN = 'down 1280x720 to 640x360 out'
ZEROED = f'crc {zlib.crc32(bytes(640 * 360 * 3 // 2)):08x}'   # a 640x360 NV12 frame of an all-zero input
OK = (lambda v, o: v == 'rc=00000000', '')
OURS_ONLY.update({k: OK for k in ('up2 CreateChannel', 'up2 SetOutputPortParam', 'up2 EnableOutputPort',
                                  'up2 SetChnOutputPortDepth', 'up2 StartChannel', 'up2 StopChannel',
                                  'up2 DisableOutputPort', 'up2 DestroyChannel')})
for n in ('clearbuf named channel before', 'clearbuf named channel', 'clearbuf other channel',
          'clearbuf named channel after'):
    OURS_ONLY[n + ' param'] = OURS_ONLY[n + ' in'] = OK
for n in ('clearbuf named channel before out', 'clearbuf other channel out', 'clearbuf named channel after out'):
    OURS_ONLY[n] = (lambda v, o: v == o.get(DOWN), 'the picture as through channel 9')
OURS_ONLY['clearbuf named channel out'] = (lambda v, o: v.startswith('rc=00000000 640x360') and v.endswith(ZEROED),
                                           'the named channel\'s input zeroed')
OURS_ONLY['clearbuf on'] = OURS_ONLY['clearbuf off'] = (lambda v, o: v == 'rc=00000000 wrote 17', 'the command taken')
OURS_ONLY['clearbuf'] = (lambda v, o: v == '(none)', 'the clearbuf cases made on ours')


ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('sclcompare', a.json)


def sh(cmd, t=30):
    rc, out = camlib.sh(cmd, t)
    rep.detail(f'$ {cmd}\n{out}')
    return rc, out


def loaded():
    """'ours', 'stock' or None."""
    _, out = sh('lsmod')
    names = [l.split()[0] for l in out.splitlines() if l.strip()]
    return 'ours' if 'microcam_scl' in names else 'stock' if 'mi_scl' in names else None


def reboot():
    sh('sync; (sleep 1; reboot) >/dev/null 2>&1 & true')
    time.sleep(8)
    for what, secs in (('up', 150), ('microcamd', 90)):
        if subprocess.run([CAM, 'wait', what, str(secs)], capture_output=True).returncode:
            sys.exit(f'sclcompare: the camera did not come back ({what})')


def reboot_onto(which):
    sh('rm -f /customer/fast/scl.stock' if which == 'ours' else 'touch /customer/fast/scl.stock')
    reboot()


def calls(which):
    """sclcalls' lines as (call, answer), numbered where a call repeats."""
    env = dict(os.environ, TMO='120', RENV='OURS=1' if which == 'ours' else 'OURS=0', PUT=FAULTS)
    out = subprocess.run([os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, 'sclcalls.c')],
                         capture_output=True, text=True, env=env).stdout
    rep.detail(out)
    seen, rows = {}, []
    for l in out.splitlines():
        if ': rc=' not in l:
            continue
        k, v = l.split(': ', 1)
        seen[k] = seen.get(k, 0) + 1
        rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
    return rows


FAULTS = os.path.join(camlib.hostconf.get('MICROCAM_STAGE'), 'sclfaults.ko')
if subprocess.run(['sh', os.path.join(HERE, '..', '..', '..', 'kmods', 'build-ko.sh'), os.path.join(HERE, 'sclfaults')],
                  capture_output=True).returncode:
    sys.exit('sclcompare: sclfaults did not build')
if sh(f'[ -f {OURS} ] && grep -q microcam_mi /customer/microcam/boot-hook.sh')[0]:
    sys.exit(f'sclcompare: {OURS} or a boot hook that loads it is not on the camera')
start = loaded()
order = ['stock', 'ours'] if start != 'ours' else ['ours', 'stock']
got = {}
for which in order:
    reboot_onto(which)
    if loaded() != which:
        sys.exit(f'sclcompare: the {which} module did not load')
    got[which] = calls(which)
    if not got[which]:
        sys.exit(f'sclcompare: sclcalls gave no calls on the {which} module (details {rep.path})')
reboot_onto(start or 'ours')

stock, ours = dict(got['stock']), dict(got['ours'])
for k, _ in got['stock'] + [r for r in got['ours'] if r[0] not in stock]:
    s, o = stock.get(k, '(none)'), ours.get(k, '(none)')
    if k in OURS_ONLY:
        ok, why = OURS_ONLY[k]
        rep.case(k, ok(o, ours), why if ok(o, ours) else f'ours «{o}»: {why}')
        rep.detail(f'{k}\n  ours:  {o}')
        continue
    if k in DECIDED:
        rep.case(k, s != o, DECIDED[k] if s != o else 'the decided difference is not there')
    else:
        rep.case(k, s == o, '' if s == o else f'stock «{s}», ours «{o}»')
    if s != o or k in DECIDED:
        rep.detail(f'{k}\n  stock: {s}\n  ours:  {o}')
print(f'{rep.fails} failed · {len(stock)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
