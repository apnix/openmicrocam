#!/usr/bin/env python3
"""Our libmi_vdisp.so and libmi_shadow.so against the vendor's /config/lib/libmi_{vdisp,shadow}.so: vdisplib.c runs
the same calls on both builds of each library in one process over the camera's mi_vdisp / mi_shadow module
(libpair.h) — all 14 vdisp exports and InitDev / DeInitDev with the descriptor table, all 18 shadow exports over
success, the module's refusals and the library's own checks, the event thread's start, its answer to an idle second
and its end — and compares each call's answer, what came back to the caller and every ioctl's command and payload.
A difference decided with the user is named in DECIDED: its case passes when the two differ.

Runs from /tmp on the camera; the modules it calls are used by nothing else, so it needs no reboot.

usage: vdisplibcompare.py [--json]     details: $MICROCAM_LOGS/vdisplibcompare-<date>.log
"""
import argparse, os, subprocess, sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
CTESTER = os.path.join(HERE, '..', 'ctester.sh')

# The line the run must give.
WHY_BUSY = 'DisableInputPort gives up after 101 busy answers; the vendor\'s asks until the device is not busy'
DECIDED = {
    'shadow idle events in 1.3 s': ('a wait without an event (0x14) does not reach the callback; the vendor\'s answers '
                                    'it as event 0', lambda ans: ans.startswith('DIFF') and "caller's bytes" in ans),
    'shadow DisableInputPort busy 150': (WHY_BUSY, lambda ans: ans == 'DIFF answer 00000000, ours a0142012;'),
    'shadow DisableInputPort busy 150 ioctls': (WHY_BUSY, lambda ans: ans.startswith('DIFF')
                                                and '97/65' in ans),
}

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('vdisplibcompare', a.json)

total = 0
for lib in ('vdisp', 'shadow'):
    r = subprocess.run(['make', '-s', '-C', os.path.join(REPO, 'libs', f'mi_{lib}')], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'vdisplibcompare: libs/mi_{lib} did not build:\n{r.stderr}')
    ours = os.path.join(REPO, 'libs', f'mi_{lib}', f'libmi_{lib}.so')
    env = dict(os.environ, TMO='120', PUT=ours,
               LDLIBS=os.path.join(camlib.hostconf.get('MICROCAM_SYSROOT'), 'rootfs', 'lib', 'libdl.so.2'))
    res = subprocess.run([CTESTER, os.path.join(HERE, 'vdisplib.c'), lib, f'/config/lib/libmi_{lib}.so',
                          f'/tmp/libmi_{lib}.so'], capture_output=True, text=True, env=env)
    rep.detail(f'=== {lib} ===\n{res.stdout}')
    if res.stderr:
        rep.detail('=== stderr ===\n' + res.stderr)
    rows = [l.split(': ', 1) for l in res.stdout.splitlines() if ': same' in l or ': DIFF' in l]
    if not rows:
        sys.exit(f'vdisplibcompare: the {lib} run gave no calls (rc={res.returncode}); details {rep.path}')
    for name, ans in rows:
        k = f'{lib} {name}'
        if k in DECIDED:
            why, check = DECIDED[k]
            ok = check(ans)
            rep.case(k, ok, why if ok else f'decided «{why}»: {ans}')
        else:
            rep.case(k, ans.startswith('same'), '' if ans.startswith('same') else ans)
    total += len(rows)

print(f'{rep.fails} failed · {total} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
