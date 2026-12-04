#!/usr/bin/env python3
"""microcam_gfx.ko against the stock mi_gfx.ko: gfxcalls.c's calls — every /dev/mi_gfx ioctl with good and wrong
arguments, what the engine drew, the device file's view — and gfxexports' calls of the 14 kernel functions, run on each
module, one case a call: the same answer on both, or a difference listed below as decided, or FAIL.

usage: gfxcompare.py [--json]     details: $MICROCAM_LOGS/gfxcompare-<date>.log
Ours is the camera's /customer/microcam/microcam_gfx.ko (`cam deploy --ko stage/microcam_gfx.ko`), which the boot hook
loads in place of the stock one. The modules are never swapped live — mi_disp stands on the one loaded and microcamd
holds it open — so the camera is rebooted onto the other one (gfx.stock for the stock one), and onto the one it started
with at the end.
"""
import argparse, os, subprocess, sys, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.join(HERE, '..', '..', '..')
CAM = os.path.join(HERE, '..', 'cam')
OURS = '/customer/microcam/microcam_gfx.ko'

# The answers of ours that differ from the stock module's on purpose (the user's decisions); a case named here passes
# when the two differ, and fails when they do not.
DECIDED = {
    'DrawLine': 'ours draws nothing past the surface, the stock module a row and a column',
    'DrawLine wide, gradient': 'ours draws nothing past the surface, the stock module a row and a column',
    'DrawLine to one past the edge': 'ours draws nothing past the surface, the stock module a row and a column',
    'kernel DrawLine': 'ours draws nothing past the surface, the stock module a row and a column',
    'WaitAllDone on 0.4 s of work': 'ours answers TIMEOUT to a job not done in its 200 ms, the stock module 0',
    'Get threshold beside a WaitAllDone': 'ours lets its lock go while a WaitAllDone sleeps, the stock module holds it',
}

# Calls not made on the stock module because they read memory that is not there or give the engine wrapped rectangles
# (gfxcalls.c UNSAFE): ours must answer as named, and not break.
UNSAFE = {
    'QuickFill without payload': ('rc=a00d2003', 'the stock module reads a payload it was not given'),
    'Get threshold without payload': ('rc=a00d2003', 'the stock module writes to a payload it was not given'),
    'SetPalette first 300': ('rc=a00d2003', 'the stock module reads entries past its 256'),
    'SetPalette last 256': ('rc=a00d2003', 'the stock module reads entries past its 256'),
    'SetPalette first past last': ('rc=a00d2003', 'the stock module gives the engine a range backwards'),
    'BitBlit destination rect x -8, clipped inside': ('rc=a00d2003', 'the stock module gives the engine a start below 0'),
    'BitBlit destination rect past 0xffff': ('rc=a00d2003', 'the stock module gives the engine a width cut to 16 bits'),
    'BitBlit clip x -4': ('rc=a00d2003', 'the stock module gives the engine a clip start below 0'),
    'BitBlit source rect past 2^32': ('rc=a00d2003', 'the stock module sums its end in 32 bits and takes it'),
    'QuickFill rect past 2^32': ('rc=a00d2003', 'the stock module sums its end in 32 bits and takes it'),
}

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('gfxcompare', a.json)


def sh(cmd, t=30):
    rc, out = camlib.sh(cmd, t)
    rep.detail(f'$ {cmd}\n{out}')
    return rc, out


def loaded():
    """'ours', 'stock' or None."""
    _, out = sh('lsmod')
    names = [l.split()[0] for l in out.splitlines() if l.strip()]
    return 'ours' if 'microcam_gfx' in names else 'stock' if 'mi_gfx' in names else None


def reboot_onto(which):
    flag = 'rm -f /customer/fast/gfx.stock' if which == 'ours' else 'touch /customer/fast/gfx.stock'
    sh(f'{flag}; sync; (sleep 1; reboot) >/dev/null 2>&1 & true')
    time.sleep(8)
    for what, secs in (('up', 150), ('microcamd', 90)):
        if subprocess.run([CAM, 'wait', what, str(secs)], capture_output=True).returncode:
            sys.exit(f'gfxcompare: the camera did not come back ({what})')
    if loaded() != which:
        sys.exit(f'gfxcompare: the {which} module did not load')


def exports(which):
    """gfxexports' lines, its run named after the module and the time."""
    run = f'{which}{int(time.time())}'
    ko = os.path.join(os.environ.get('MICROCAM_STAGE', os.path.join(REPO, 'stage')), 'gfxexports.ko')
    srv = subprocess.Popen([sys.executable, '-m', 'http.server', '8014', '--bind', camlib.HOST, '-d', os.path.dirname(ko)],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(0.5)
        rc, out = sh(f'wget -q -O /tmp/gfxexports.ko http://{camlib.HOST}:8014/gfxexports.ko && '
                     f'insmod /tmp/gfxexports.ko run={run} && rmmod gfxexports; dmesg | grep "gfxk {run}: "', 60)
    finally:
        srv.terminate()
    return [('kernel ' + l.split(f'gfxk {run}: ', 1)[1]) for l in out.splitlines() if f'gfxk {run}: ' in l]


def calls(which):
    """gfxcalls' and gfxexports' lines as (call, answer), numbered where a call repeats."""
    env = dict(os.environ, TMO='120', RENV='STOCK=1' if which == 'stock' else 'STOCK=0')
    out = subprocess.run([os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, 'gfxcalls.c')],
                         capture_output=True, text=True, env=env).stdout
    rep.detail(out)
    seen, rows = {}, []
    for l in out.splitlines() + exports(which):
        if ': rc=' not in l:
            continue
        k, v = l.split(': ', 1)
        seen[k] = seen.get(k, 0) + 1
        rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
    return rows


if subprocess.run(['sh', os.path.join(REPO, 'kmods', 'build-ko.sh'), os.path.join(HERE, 'gfxexports')],
                  capture_output=True).returncode:
    sys.exit('gfxcompare: gfxexports did not build')
if sh(f'[ -f {OURS} ] && grep -q microcam_mi /customer/microcam/boot-hook.sh')[0]:
    sys.exit(f'gfxcompare: {OURS} or a boot hook that loads it is not on the camera')
start = loaded()
order = ['stock', 'ours'] if start != 'ours' else ['ours', 'stock']
got = {}
for which in order:
    if loaded() != which:
        reboot_onto(which)
    got[which] = calls(which)
if start and loaded() != start:
    reboot_onto(start)

stock, ours = dict(got['stock']), dict(got['ours'])
for k, _ in got['stock'] + [r for r in got['ours'] if r[0] not in stock]:
    s, o = stock.get(k, '(none)'), ours.get(k, '(none)')
    if k in UNSAFE:
        want, why = UNSAFE[k]
        rep.case(k, o == want, f'not made on the stock module: {why}' + ('' if o == want else f'; ours «{o}»'))
    elif k in DECIDED:
        # a line of ours leaves the page past its surface as it was
        ok = s != o and (not k.startswith('DrawLine') or 'past=0' in o)
        rep.case(k, ok, DECIDED[k] if ok else f'the decided difference is not there: stock «{s}», ours «{o}»')
    else:
        rep.case(k, s == o, '' if s == o else f'stock «{s}», ours «{o}»')
    if s != o or k in DECIDED:
        rep.detail(f'{k}\n  stock: {s}\n  ours:  {o}')
print(f'{rep.fails} failed · {len(stock)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
