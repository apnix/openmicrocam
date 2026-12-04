#!/usr/bin/env python3
"""microcam_isp.ko against the stock mi_isp.ko: ispcalls.c's calls — every /dev/mi_isp ioctl with good and wrong
arguments: the reads and refusals on microcamd's own channel, channels of its own set up and taken down beside it,
the zoom table on one of them, and the IQ API data on microcamd's channel (every Get id the kernel takes, a few Sets of
what was read, the IQ data buffer) — run on each module, one case a call: the same answer on both, or a difference
listed below as decided, or FAIL. An IQ answer that changes between two reads on a module («live»: statistics, the
exposure of the moment) passes when it is live or has an answer on the other module too; so do the exposure and the
white-balance gains the 3A runs (0x2E05, 0x2E09), which follow the scene and the boot, not the module.
The decided differences of ours are checked against the answer they ask for; a frame-end callback registered from the
kernel (ispfaults.ko) must run on both modules; the cases the stock module would leak a channel or overrun a buffer in
run on ours alone (ispcalls OURS=1), each checked against what the decision asks.

usage: ispcompare.py [--json]     details: $MICROCAM_LOGS/ispcompare-<date>.log
Ours is the camera's /customer/microcam/microcam_isp.ko, which the boot hook loads in place of the stock one. The module
is never swapped live — VIF and SCL are bound to it realtime under microcamd — so the camera is rebooted onto each
(isp.stock for the stock one), and at the end onto the one it started with.
"""
import argparse, os, subprocess, sys, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
CAM = os.path.join(HERE, '..', 'cam')
OURS = '/customer/microcam/microcam_isp.ko'

# The answers of ours that differ from the stock module's on purpose (the user's decisions, 2026-11-22): a case named here
# passes when ours gives the answer named, and the stock module another.
KERNEL_MODE = (lambda o: o == 'rc=a0078012', 'the callback ioctls refused: kernel code only')
DECIDED = {
    'GetChnParam absent': (lambda o: o == 'rc=a0078008 11 22 33 44',
                           'a channel not there refused, the data left'),
    'GetInputPortCrop absent': (lambda o: o == 'rc=a0078008 10001 20002',
                                'a channel not there refused, the data left'),
    'SkipFrame absent': (lambda o: o == 'rc=a0078008', 'a channel not there refused'),
    'GetChnParam two over second': (lambda o: o == 'rc=a0078008',
                                    'the channel its create refused is not there'),
    'protect on': (lambda o: o.startswith('rc=00000000 windows asked, all at port 1\'s buffers;'),
                   'each frame of port 1 asks for a write window over its buffer while protectport is on'),
    'drop parameter after': (lambda o: o == 'rc=00000000 7',
                             'IQ version data leaves the parameter as set'),
}
for n in ('Register mode 1', 'Register irq 2', 'Register dev 1', 'Unregister none', 'Unregister irq 2'):
    DECIDED['CallBackTask_' + n] = KERNEL_MODE
# The same answer on both, and this one.
BOTH = {
    'kernel callback': 'rc=00000000 register 00000000 unregister 00000000 frame ends counted, after none',
    'protect off': 'rc=00000000 windows 0',
}
# The cases made on ours alone: the answer ours must give.
OK = 'rc=00000000'
OURS_ONLY = {
    'ours drop frames before the first output': 'rc=00000000 chn 5 drops 0, chn 6 drops 7',
    'ours busy channels before': 'rc=00000000 1',
    'ours busy DestroyChannel started': 'rc=a0078003',
    'ours busy GetChnParam started': 'rc=00000000 0 0 1 0',
    'ours busy DestroyChannel bound': 'rc=a0078003',
    'ours busy GetChnParam bound': 'rc=00000000 0 0 1 0',
    'ours busy channels after': 'rc=00000000 1',
    'ours IQ get longer than the bounce buffer': 'rc=a0078003',
    'ours IQ set longer than the bounce buffer': 'rc=a0078003',
    'ours IQ get longer than the data buffer': 'rc=a0078003',
    'ours IQ set longer than the data buffer': 'rc=a0078003',
}
for n in ('CreateChannel', "consumer's CreateDevice", 'CreateChannel consumer', 'SetChnParam mirror', 'StartChannel', 'StopChannel', 'bind port 1',
          'unbind port 1', 'DestroyChannel', 'DestroyChannel consumer'):
    OURS_ONLY['ours busy ' + n] = OK
for n in ('Alloc_IQDataBuf', 'Free_IQDataBuf', 'IQ get after'):
    OURS_ONLY['ours ' + n] = OK

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('ispcompare', a.json)


def sh(cmd, t=30):
    rc, out = camlib.sh(cmd, t)
    rep.detail(f'$ {cmd}\n{out}')
    return rc, out


def loaded():
    """'ours', 'stock' or None."""
    _, out = sh('lsmod')
    names = [l.split()[0] for l in out.splitlines() if l.strip()]
    return 'ours' if 'microcam_isp' in names else 'stock' if 'mi_isp' in names else None


def reboot():
    sh('sync; (sleep 1; reboot) >/dev/null 2>&1 & true')
    time.sleep(8)
    for what, secs in (('up', 150), ('microcamd', 90)):
        if subprocess.run([CAM, 'wait', what, str(secs)], capture_output=True).returncode:
            sys.exit(f'ispcompare: the camera did not come back ({what})')


def reboot_onto(which):
    sh('rm -f /customer/fast/isp.stock' if which == 'ours' else 'touch /customer/fast/isp.stock')
    reboot()


FAULTS = os.path.join(camlib.hostconf.get('MICROCAM_STAGE'), 'ispfaults.ko')


def calls(which):
    """ispcalls' lines as (call, answer), numbered where a call repeats."""
    env = dict(os.environ, TMO='120', RENV=f'OURS={int(which == "ours")}', PUT=FAULTS)
    out = subprocess.run([os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, 'ispcalls.c')],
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


def alike(s, o):
    """the same answer; a live IQ answer, or the exposure and gains the 3A runs on this boot's scene, taken as alike when
    the other module answered the call the same way"""
    if s == o:
        return True
    if s.endswith(' live') or o.endswith(' live') or ' scene ' in s or ' scene ' in o:
        return s.split(' ', 1)[0] == o.split(' ', 1)[0]
    return False


if subprocess.run(['sh', os.path.join(HERE, '..', '..', '..', 'kmods', 'build-ko.sh'), os.path.join(HERE, 'ispfaults')],
                  capture_output=True).returncode:
    sys.exit('ispcompare: ispfaults did not build')
if sh(f'[ -f {OURS} ] && grep -q microcam_mi /customer/microcam/boot-hook.sh')[0]:
    sys.exit(f'ispcompare: {OURS} or a boot hook that loads it is not on the camera')
start = loaded()
order = ['stock', 'ours'] if start != 'ours' else ['ours', 'stock']
got = {}
for which in order:
    reboot_onto(which)
    if loaded() != which:
        sys.exit(f'ispcompare: the {which} module did not load')
    got[which] = calls(which)
    if not got[which]:
        sys.exit(f'ispcompare: ispcalls gave no calls on the {which} module (details {rep.path})')
reboot_onto(start or 'ours')

stock, ours = dict(got['stock']), dict(got['ours'])
for k, _ in got['stock'] + [r for r in got['ours'] if r[0] not in stock and r[0] not in OURS_ONLY]:
    s, o = stock.get(k, '(none)'), ours.get(k, '(none)')
    if k in DECIDED:
        ok, why = DECIDED[k]
        good = s != o and ok(o)
        rep.case(k, good, why if good else f'stock «{s}», ours «{o}»: {why}')
    elif k in BOTH:
        rep.case(k, s == o == BOTH[k], '' if s == o == BOTH[k] else f'stock «{s}», ours «{o}»')
    else:
        rep.case(k, alike(s, o), '' if alike(s, o) else f'stock «{s}», ours «{o}»')
    if s != o or k in DECIDED:
        rep.detail(f'{k}\n  stock: {s}\n  ours:  {o}')
for k, want in OURS_ONLY.items():
    o = ours.get(k, '(none)')
    rep.case(k, o == want, '' if o == want else f'ours «{o}», wanted «{want}»')
    rep.detail(f'{k}\n  ours:  {o}')
print(f'{rep.fails} failed · {len(stock)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
