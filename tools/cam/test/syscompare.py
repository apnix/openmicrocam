#!/usr/bin/env python3
"""microcam_sys.ko (with microcam_common.ko) against the stock mi_sys.ko and mi_common.ko: syscalls.c's libmi_sys calls on
/dev/mi_sys — memory (MMA alloc / free, mmap, Va2Pa, the BDMA fills and copies with the bytes they leave), registers,
channel heaps, output depths, microcamd's binds read back, buffer handles and poll fds, private heaps, the eFuse id —
run beside microcamd on each module, one case a call: the same answer on both, or a difference listed as decided, or FAIL;
the calls that kill their caller in the stock mi_sys are made on ours only and checked against the decided answer.
The MI modules and microcamd running on ours at all is the engine's own test; this one is the user interface's.

usage: syscompare.py [--json]     details: $MICROCAM_LOGS/syscompare-<date>.log
Ours is /customer/microcam/microcam_{sys,common}.ko, which the boot hook loads in place of the stock ones. The core is never
swapped live — every MI module stands on it — so the camera is rebooted onto each (sys.stock and common.stock for the
stock pair), and at the end onto ours.
"""
import argparse, os, subprocess, sys, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
CAM = os.path.join(HERE, '..', 'cam')

# answers that differ on purpose: (the stock answers, ours, why), both held
MMACONF = ('FAILED, no such device; the stock one answers NOT_SUPPORT instead while a device that takes no channel '
           'heap (microcam_venc) is registered: it tests that flag on every device before the match')
DECIDED = {
    'GetVersion': (('rc=00000000 Sigmastar Module mi_sys version: project_commit.7251436 sdk_commit.80327e1 '
                    'build_time.20220721223317',), 'rc=00000000 OpenMicroCam microcam_sys',
                   'ours answers its own name'),
    'SetChnMMAConf no device': (('rc=a0092008', 'rc=a009201f'), 'rc=a009201f', MMACONF),
    'SetChnMMAConf venc': (('rc=a0092008', 'rc=a009201f'), 'rc=a009201f', MMACONF),
}
# calls made on ours only, as they kill the caller in the stock mi_sys: the answer ours gives in their place
OURS_ONLY = {
    'ours MMA_Alloc size 0': ('rc=a009200c', 'NOMEM, the stock one dies'),
    'ours PrivateDevChnHeapAlloc no device': ('rc=a009201f', 'FAILED, the stock one dies'),
    'ours bind from a module without capabilities': ('rc=a0092008',
                                                     'NOT_SUPPORT, the stock one calls 0'),
}

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('syscompare', a.json)


def sh(cmd, t=30):
    rc, out = camlib.sh(cmd, t)
    rep.detail(f'$ {cmd}\n{out}')
    return rc, out


def loaded():
    _, out = sh('lsmod')
    names = [l.split()[0] for l in out.splitlines() if l.strip()]
    return 'ours' if 'microcam_sys' in names else 'stock' if 'mi_sys' in names else None


def reboot_onto(which):
    sh('rm -f /customer/fast/sys.stock /customer/fast/common.stock' if which == 'ours'
       else 'touch /customer/fast/sys.stock /customer/fast/common.stock')
    sh('sync; (sleep 1; reboot) >/dev/null 2>&1 & true')
    time.sleep(8)
    for what, secs in (('up', 150), ('microcamd', 90)):
        if subprocess.run([CAM, 'wait', what, str(secs)], capture_output=True).returncode:
            sys.exit(f'syscompare: the camera did not come back ({what})')
    if loaded() != which:
        sys.exit(f'syscompare: the camera came up on {loaded()}, not {which}')


def calls():
    out = subprocess.run([os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, 'syscalls.c')],
                         capture_output=True, text=True, env=dict(os.environ, TMO='60')).stdout
    rep.detail(out)
    return [tuple(l.split(': ', 1)) for l in out.splitlines() if ': rc=' in l]


runs = {}
for which in ('stock', 'ours'):
    if loaded() != which:
        reboot_onto(which)
    runs[which] = dict(calls())
if loaded() != 'ours':
    reboot_onto('ours')

s, o = runs['stock'], runs['ours']
if not s or not o:
    sys.exit(f'syscompare: a run gave no calls; details {rep.path}')
for name in s:
    ans_s, ans_o = s[name], o.get(name)
    if name in DECIDED:
        want_s, want_o, why = DECIDED[name]
        rep.case(name, ans_s in want_s and ans_o == want_o, f'{why}: stock {ans_s}, ours {ans_o}')
    else:
        rep.case(name, ans_s == ans_o, '' if ans_s == ans_o else f'stock {ans_s} · ours {ans_o}')
for name in o:
    if name in OURS_ONLY:
        want, why = OURS_ONLY[name]
        rep.case(name, o[name] == want, f'{why}: ours {o[name]}')
    elif name not in s:
        rep.case(name, False, f'only ours: {o[name]}')
for name in OURS_ONLY:
    if name not in o:
        rep.case(name, False, 'not made on ours')
print(f'{rep.fails} failed · {len(s)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
