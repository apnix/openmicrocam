#!/usr/bin/env python3
"""Our libmi_scl.so against the vendor's in /config/lib: scllib.c runs all 15 exports with valid
and invalid arguments, unconditional Get* copy-back on error and on syscall -1, device refcount
and fd close behaviour (including g_last_fd_index), live frame scaling through dev 1 channel 9,
and MI_SCL_StretchBuf on dev 3 — on both libraries in one process on the camera (libpair.h) and
compares the return code, output bytes, and every ioctl sent call by call.

Safe beside microcamd: /dev/mi_scl refcounts its openers, so no reboot is needed and nothing on
flash changes.

A difference the user decided is listed in DECIDED: its case passes when the two differ and fails when they do not.
The decided answers the vendor's library cannot give (a NULL pointer it ends the process on) are lines of ours alone,
«<call>: ok», each judged on that.

usage: scllibcompare.py [--json] [--lib FILE]     details: $MICROCAM_LOGS/scllibcompare-<date>.log
"""
import argparse, os, subprocess, sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
CTESTER = os.path.join(HERE, '..', 'ctester.sh')
VENDOR = '/config/lib/libmi_scl.so'

# The decided differences (the user, 2026-11-22), by case: what ours does that the vendor's does not.
DECIDED = {
    'DestroyDevice absent at count 0': 'the kernel\'s refusal is the answer, no close at count 0 (libmi_scl 1)',
    'fd_index after DestroyDevice at count 0': 'the descriptor stays open: no close at count 0 (libmi_scl 1)',
    'DestroyDevice ioctl -1 at count 0': 'the kernel\'s answer, no close at count 0 (libmi_scl 1)',
    'fd_index after DestroyDevice -1 at count 0': 'the descriptor stays open: no close at count 0 (libmi_scl 1)',
    'DestroyDevice cleanup close at 0': 'the count did not go below 0 at the destroy before: the kernel\'s answer, no close (libmi_scl 1)',
    'fd_index after cleanup close': 'the descriptor stays open (libmi_scl 1)',
    'GetChnParam absent chn30': 'the caller\'s struct stays as it was when the kernel refused (libmi_scl 2)',
    'GetInputPortCrop absent chn30': 'the caller\'s struct stays as it was when the kernel refused (libmi_scl 2)',
    'GetOutputPortParam absent chn30': 'the caller\'s struct stays as it was when the kernel refused (libmi_scl 2)',
    'GetChnParam ioctl -1': 'the caller\'s struct stays as it was when ioctl fails (libmi_scl 2)',
    'GetInputPortCrop ioctl -1': 'the caller\'s struct stays as it was when ioctl fails (libmi_scl 2)',
    'GetOutputPortParam ioctl -1': 'the caller\'s struct stays as it was when ioctl fails (libmi_scl 2)',
    'GetInputPortCrop dev1 chn9': 'the caller\'s struct stays as it was when the kernel refused (libmi_scl 2)',
    "forked child table top after create and destroy from the parent's":
        'a forked child counts its own devices from 0, and closes its descriptor at its last destroy (libmi_scl 4)',
    'forked child scl slot taken off (-1) or left (1) and the top above it after a close out of order':
        'the slot of a descriptor closed out of order is taken off (libmi_scl 5)',
}

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
ap.add_argument('--lib', default=os.path.join(REPO, 'libs', 'mi_scl', 'libmi_scl.so'))
a = ap.parse_args()
rep = camlib.Report('scllibcompare', a.json)

if a.lib == os.path.join(REPO, 'libs', 'mi_scl', 'libmi_scl.so'):
    r = subprocess.run(['make', '-s', '-C', os.path.join(REPO, 'libs', 'mi_scl')],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'scllibcompare: libs/mi_scl did not build:\n{r.stderr}')

ours_remote = '/tmp/' + os.path.basename(a.lib)
env = dict(
    os.environ,
    TMO='120',
    PUT=a.lib,
    LDLIBS='-lispalgo ' + os.path.join(camlib.hostconf.get('MICROCAM_SYSROOT'), 'rootfs', 'lib', 'libdl.so.2'),
)
res = subprocess.run([CTESTER, os.path.join(HERE, 'scllib.c'), VENDOR, ours_remote],
                     capture_output=True, text=True, env=env)
rep.detail(res.stdout)
if res.stderr:
    rep.detail('=== stderr ===\n' + res.stderr)

rows = [l.split(': ', 1) for l in res.stdout.splitlines() if ': same' in l or ': DIFF' in l or ': ok' in l or ': WRONG' in l]
if not rows:
    sys.exit(f'scllibcompare: tester gave no calls (rc={res.returncode}); details {rep.path}')
for name, ans in rows:
    if name in DECIDED:
        rep.case(name, ans.startswith('DIFF'), DECIDED[name] if ans.startswith('DIFF') else 'the decided difference is not there')
    elif ans in ('ok', 'WRONG'):
        rep.case(name, ans == 'ok', 'decided answer of ours' if ans == 'ok' else 'not the decided answer')
    else:
        rep.case(name, ans.startswith('same'), '' if ans.startswith('same') else ans)
print(f'{rep.fails} failed · {len(rows)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
