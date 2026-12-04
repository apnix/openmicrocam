#!/usr/bin/env python3
"""microcam_ipu.ko against the stock mi_ipu.ko: ipucalls.c's calls — /dev/mi_ipu's ioctls raw (the device counts, the
lock, the firmware record, the channel ids, the refusals that need no firmware), /sys/dla/ read and written, then through
the vendor's libmi_ipu the NPU firmware's start, a channel on the Anjoy model (ipu-host.md §6.1), its tensor description
and buffers, invokes on two inputs (the outputs' sums), a second process attached and dying with a channel open, the
proc commands, the stop — run on each module, one case a call: the same answer on both, or FAIL. Process ids are not
compared.

usage: ipucompare.py [--json]     details: $MICROCAM_LOGS/ipucompare-<date>.log
Ours is the camera's /customer/microcam/microcam_ipu.ko, which the boot hook loads in place of the stock one. The module
is never swapped live: the stock one leaves its interrupt handler and /sys/dla behind when it is unloaded. So the camera
is rebooted onto each (ipu.stock for the stock one), and at the end onto ours. The model, a file of the Anjoy NPU firmware (/config/dla/model/…sgsimg.img, ipu-host.md §6.1), is $MICROCAM_IPU_MODEL.
"""
import argparse, os, re, subprocess, sys, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
CAM = os.path.join(HERE, '..', 'cam')
OURS = '/customer/microcam/microcam_ipu.ko'
MODEL = os.environ.get('MICROCAM_IPU_MODEL', '')

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('ipucompare', a.json)


def sh(cmd, t=30):
    rc, out = camlib.sh(cmd, t)
    rep.detail(f'$ {cmd}\n{out}')
    return rc, out


def loaded():
    """'ours', 'stock' or None."""
    _, out = sh('lsmod')
    names = [l.split()[0] for l in out.splitlines() if l.strip()]
    return 'ours' if 'microcam_ipu' in names else 'stock' if 'mi_ipu' in names else None


def reboot_onto(which):
    sh('rm -f /customer/fast/ipu.stock' if which == 'ours' else 'touch /customer/fast/ipu.stock')
    sh('sync; (sleep 1; reboot) >/dev/null 2>&1 & true')
    time.sleep(8)
    for what, secs in (('up', 150), ('microcamd', 90)):
        if subprocess.run([CAM, 'wait', what, str(secs)], capture_output=True).returncode:
            sys.exit(f'ipucompare: the camera did not come back ({what})')


def calls(which):
    """ipucalls' lines as (call, answer), numbered where a call repeats; process ids written as #"""
    env = dict(os.environ, TMO='180', PUT=MODEL, LDLIBS='-lmi_ipu -lcam_fs_wrapper')
    args = ['/tmp/' + os.path.basename(MODEL)]
    if which == 'ours':
        args.append('ours')
    out = subprocess.run([os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, 'ipucalls.c'),
                          *args], capture_output=True, text=True, env=env).stdout
    rep.detail(f'=== {which} ===\n{out}')
    seen, rows = {}, []
    for l in out.splitlines():
        if ': rc=' not in l:
            continue
        k, v = l.split(': ', 1)
        v = re.sub(r'process \d+', 'process #', v)
        seen[k] = seen.get(k, 0) + 1
        rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
    return rows


if not os.path.exists(MODEL):
    sys.exit('ipucompare: MICROCAM_IPU_MODEL names no model file')
if sh(f'[ -f {OURS} ] && grep -q microcam_mi /customer/microcam/boot-hook.sh')[0]:
    sys.exit(f'ipucompare: {OURS} or a boot hook that loads it is not on the camera')
start = loaded()
order = ['stock', 'ours'] if start != 'ours' else ['ours', 'stock']
got = {}
for which in order:
    reboot_onto(which)
    if loaded() != which:
        sys.exit(f'ipucompare: the {which} module did not load')
    got[which] = calls(which)
    if not got[which]:
        sys.exit(f'ipucompare: ipucalls gave no calls on the {which} module (details {rep.path})')
reboot_onto('ours')

stock, ours = dict(got['stock']), dict(got['ours'])
decided = 'destroy firmware before start'
for k, _ in got['stock'] + [r for r in got['ours'] if r[0] not in stock]:
    if k == decided:
        continue
    s, o = stock.get(k, '(none)'), ours.get(k, '(none)')
    rep.case(k, s == o, '' if s == o else f'stock «{s}», ours «{o}»')
    if s != o:
        rep.detail(f'{k}\n  stock: {s}\n  ours:  {o}')
rep.case(decided, decided not in stock and ours.get(decided) == 'rc=00000000',
         'ours returns success without talking to a stopped NPU')
print(f'{rep.fails} failed · {len(stock)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
