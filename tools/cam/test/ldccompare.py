#!/usr/bin/env python3
"""microcam_ldc.ko against the stock mi_ldc.ko: ldccalls.c makes the same LDC calls on each (devices, channels over
good and bad arguments, a JSON channel's table and corrected frames, a parameter change, the other models' tables, a
multi-view channel, a container of ready tables, the LUT task) and the answers, table hashes and frame hashes are
compared call by call. Nothing holds mi_ldc on the camera, so the modules are swapped live with rmmod / insmod beside
microcamd; the one the camera ran is loaded back at the end (ours from /customer/microcam, or the stock one).
usage: ldccompare.py [--json]     details: $MICROCAM_LOGS/ldccompare-<date>.log
"""
import argparse, os, re, subprocess, sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
KMODS = os.path.join(REPO, 'kmods')
STAGE = os.environ.get('MICROCAM_STAGE', os.path.join(REPO, 'stage'))
STOCK = '/config/modules/4.9.227/mi_ldc.ko'
# calls not made on the stock module, which oopses on them; ours must answer as named
UNSAFE = {
    'CreateChannel no config': ('rc=0xa017201f', 'its DBIN loader reads the missing configuration (NULL) and oopses'),
    'Refused text config': ('rc=0xa017201f', 'the stock text parser oopses; ours answers the '
                            'parse error (input width not a multiple of 32)'),
}
UNSAFE_PREFIX = {
    'frames DIS': 'the stock module reset the camera on the first DIS frame after a successful create and start',
    'DIS 7 strips': 'a DIS frame of strips not a whole number of the output (ours only, as every DIS frame)',
    'CreateChannel text': 'the stock text parser oopses (FP in the kernel); ours reads it',
    'table text': 'the table of the text configuration, ours only',
}
KNOWN = {
    'GetOutputPortAttr after setbin': ('rc=0 1920x1080 fmt 0', 'rc=0 1280x720 fmt 0',
                                       'ours installs the setbin table, the stock one refuses'),
    'CreateChannel chn 16': ('rc=0', 'rc=0xa0172003', 'ours rejects the channel outside mi_sys 0..15'),
    'DestroyChannel chn 16': ('rc=0', 'rc=0xa017201f', 'ours did not create the channel outside mi_sys 0..15'),
}
# the device's proc view after the frames, looped on ours only, so the counts may differ; the same
# columns, the same fixed values (DevID, IRQ_Enable, IsrNum, TotBlkNum, HalInFrmCnt) and the same relations
# (IsrCnt = FramDonCnt = HalIsrDoneCnt through a CMDQ; cmdqif a pointer after frames) are compared
def proc_dev_shape(v):
    t = v.replace('|', ' ').split()[1:]
    if len(t) != 12:
        return None
    return (t[0], t[1], t[3], t[4], t[7], t[2] == t[5] == t[10], t[6] != '(null)', len(t[6]))


SHAPED = {'proc dev after frames': proc_dev_shape}
LOOPED = {
    'frames 1R loopbuf frame 1': 'rc=0 1920x1080 stride 1920 pts 1 hash=653270ac',
    'frames 1R loopbuf frame 2': 'rc=0 1920x1080 stride 1920 pts 2 hash=653270ac',
    'frames 1R loopbuf frame 3': 'rc=0 1920x1080 stride 1920 pts 3 hash=a27a0554',
    'frames 1R loopbuf frame 4': 'rc=0 1920x1080 stride 1920 pts 4 hash=7bb2d184',
    'frames 1R loopbuf': 'rc=0 in 4 out 4',
}

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('ldccompare', a.json)


def sh(cmd, t=30):
    rc, out = camlib.sh(cmd, t)
    rep.detail(f'$ {cmd}\n{out}')
    return rc, out


def swap_to(which):
    if which == 'stock':
        cmd = f'rmmod microcam_ldc 2>/dev/null; lsmod | grep -q "^mi_ldc " || insmod {STOCK}'
        want = 'mi_ldc'
    else:
        cmd = 'rmmod mi_ldc 2>/dev/null; lsmod | grep -q "^microcam_ldc " || insmod /tmp/microcam_ldc.ko'
        want = 'microcam_ldc'
    rc, out = sh(cmd)
    _, mods = sh('lsmod')
    if want not in {l.split()[0] for l in mods.splitlines() if l.strip()}:
        sys.exit(f'ldccompare: {want} not loaded ({rc}): {out}')


def collect(which):
    env = dict(os.environ, TMO='120', PUT=os.path.join(STAGE, 'microcam_ldc.ko'),
               RENV='STOCK=1' if which == 'stock' else '')
    out = subprocess.run([os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, 'ldccalls.c')],
                         capture_output=True, text=True, env=env).stdout
    rep.detail(f'=== {which} ===\n{out}')
    rows, seen = [], {}
    for l in out.splitlines():
        if ': rc=' not in l:
            continue
        k, v = re.sub(r'\x1b?\[[0-9;]*m', '', l).split(': ', 1)
        seen[k] = seen.get(k, 0) + 1
        rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
    if not rows:
        sys.exit(f'ldccompare: ldccalls produced no lines on {which} (details {rep.path})')
    return rows


r = subprocess.run(['sh', os.path.join(KMODS, 'build-ko.sh'), os.path.join(KMODS, 'microcam-ldc')],
                   capture_output=True, text=True)
if r.returncode:
    sys.exit(f'ldccompare: microcam-ldc did not build:\n{r.stdout}\n{r.stderr}')

_, mods = sh('lsmod')
ran = 'ours' if 'microcam_ldc' in {l.split()[0] for l in mods.splitlines() if l.strip()} else 'stock'
got = {}
try:
    swap_to('stock')
    got['stock'] = collect('stock')	# its run also puts microcam_ldc.ko in /tmp
    swap_to('ours')
    got['ours'] = collect('ours')
finally:
    if ran == 'ours':
        sh('rmmod mi_ldc 2>/dev/null; rmmod microcam_ldc 2>/dev/null; insmod /customer/microcam/microcam_ldc.ko')
    else:
        swap_to('stock')
    sh('rm -rf /tmp/ldccalls /tmp/ldccalls.d /tmp/microcam_ldc.ko')

stock, ours = dict(got['stock']), dict(got['ours'])
for k, _ in got['stock'] + [x for x in got['ours'] if x[0] not in stock]:
    s, o = stock.get(k, '(none)'), ours.get(k, '(none)')
    unsafe = next((why for prefix, why in UNSAFE_PREFIX.items() if k.startswith(prefix)), None)
    if unsafe:
        rep.case(k, o.startswith('rc=0'), f'not made on stock: {unsafe}' +
                 ('' if o.startswith('rc=0') else f'; ours «{o}»'))
        continue
    if k in SHAPED:
        ss, so = SHAPED[k](s), SHAPED[k](o)
        rep.case(k, ss is not None and ss == so, 'compared by its shape (looped on ours only)' +
                 ('' if ss is not None and ss == so else f'; stock «{s}», ours «{o}»'))
        continue
    if k in LOOPED:
        rep.case(k, o == LOOPED[k], 'looped on ours only; ours replays the first frame' +
                 ('' if o == LOOPED[k] else f'; ours «{o}»'))
        continue
    if k in KNOWN:
        ks, ko, why = KNOWN[k]
        rep.case(k, s == ks and o == ko, why + ('' if s == ks and o == ko else f'; stock «{s}», ours «{o}»'))
        continue
    if k in UNSAFE:
        rep.case(k, o == UNSAFE[k][0], f'not made on stock: {UNSAFE[k][1]}' + ('' if o == UNSAFE[k][0] else f'; ours «{o}»'))
        continue
    rep.case(k, s == o, '' if s == o else f'stock «{s}», ours «{o}»')
    if s != o:
        rep.detail(f'{k}\n  stock: {s}\n  ours:  {o}')
print(f'{rep.fails} failed · {len(stock)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
