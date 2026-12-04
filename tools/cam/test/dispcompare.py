#!/usr/bin/env python3
"""microcam_disp.ko and microcam_hdmi.ko against the stock mi_disp.ko and mi_hdmi.ko: dispcalls.c's calls — every
/dev/mi_disp ioctl with good and wrong arguments, frames fed into a port and read back through the write-back DMA, the
device file's view and commands, the dump of a META frame the decoder gives in mhal-buffer mode — then hdmicalls.c's for /dev/mi_hdmi, run on each pair of modules, one case a call:
the same answer on both, or a difference listed below as decided, or FAIL.

usage: dispcompare.py [--json]     details: $MICROCAM_LOGS/dispcompare-<date>.log
Ours are the camera's /customer/microcam/microcam_disp.ko and microcam_hdmi.ko, which the boot hook loads in place of the stock
ones. The modules are never swapped live — microcamd holds /dev/mi_hdmi open, and closing it takes HDMI down — so the
camera is rebooted onto each pair (disp.stock and hdmi.stock for the stock pair), and once more at the end: hdmicalls'
last close leaves microcamd without HDMI.
The META frame's stream is made here with ffmpeg (libx264) from a picture of four known values; the decoder is whichever
the camera loads, the same for both runs.
"""
import argparse, os, subprocess, sys, tempfile, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
CAM = os.path.join(HERE, '..', 'cam')
OURS = ('/customer/microcam/microcam_disp.ko', '/customer/microcam/microcam_hdmi.ko')
FAST = '/customer/fast'
SWITCHES = ('disp', 'hdmi')

# The answers of ours that differ from the stock modules' on purpose (the user's decisions); a case named here passes
# when the two differ, and fails when they do not.
DECIDED = {
    'GetInfoFrame 1': 'microcam_hdmi 2: zeros where the stock module gives its stack bytes',
    'GetInfoFrame 2': 'microcam_hdmi 2',
    'GetInfoFrame 1 after': 'microcam_hdmi 2',
    'GetInfoFrame 2 after': 'microcam_hdmi 2',
}

# Calls not made on the stock modules because they break them (dispcalls.c / hdmicalls.c UNSAFE):
# ours must answer as named, and not break.
UNSAFE = {
    'call 0xc': ('rc=fffffffb', 'the stock mi_disp calls a handler it does not have'),
    'Enable without payload': ('rc=0000001f', 'the stock mi_disp reads a payload it was not given'),
    'GetAttr without payload': ('rc=a00b2003', 'the stock mi_hdmi reads a payload it was not given'),
    'SetVideoLayerAttr unbound': ('rc=0000001f', 'the stock mi_disp stops the kernel in mhal'),
    'dumpframe long directory': ('rc=00000000 wrote=73', 'the stock mi_disp copies the directory over the port\'s fields'),
    'dumped frame long directory': ('rc=00000000 size=3110400', 'the file where the long directory names it'),
    'dumpframe too long': ('rc=00000000 wrote=-11', 'a file name past 128 bytes: the stock mi_disp writes past its buffer'),
    'dumped frame too long': ('rc=00000000 size=-1', 'refused, no file'),
    'SetInfoFrame audio rate 9': ('rc=a00b2003', 'the stock mi_hdmi stops the kernel in mhal'),
}

# The dump of the META frame differs on purpose (microcam_disp 6): ours holds the picture's Y and UV planes, no byte of
# their visible part other than the picture's.
META = 'dumped META frame'


ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('dispcompare', a.json)


def sh(cmd, t=30):
    rc, out = camlib.sh(cmd, t)
    rep.detail(f'$ {cmd}\n{out}')
    return rc, out


def loaded():
    """'ours', 'stock', or None for a mix or neither."""
    _, out = sh('lsmod')
    names = {l.split()[0] for l in out.splitlines() if l.strip()}
    if {'microcam_disp', 'microcam_hdmi'} <= names:
        return 'ours'
    if {'mi_disp', 'mi_hdmi'} <= names:
        return 'stock'
    return None


def reboot():
    sh('sync; (sleep 1; reboot) >/dev/null 2>&1 & true')
    time.sleep(8)
    for what, secs in (('up', 150), ('microcamd', 90)):
        if subprocess.run([CAM, 'wait', what, str(secs)], capture_output=True).returncode:
            sys.exit(f'dispcompare: the camera did not come back ({what})')


def reboot_onto(which):
    sh(' '.join(['rm -f' if which == 'ours' else 'touch'] + [f'{FAST}/{s}.stock' for s in SWITCHES]))
    reboot()
    if loaded() != which:
        sys.exit(f'dispcompare: the {which} modules did not load')


def run(tester, which):
    env = dict(os.environ, TMO='120', RENV='STOCK=1' if which == 'stock' else 'STOCK=0')
    args = []
    if tester == 'dispcalls.c':
        env['PUT'], args = stream, ['/tmp/' + os.path.basename(stream)]
    out = subprocess.run([os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, tester), *args],
                         capture_output=True, text=True, env=env).stdout
    rep.detail(out)
    return out


def calls(which):
    """dispcalls' and then hdmicalls' lines as (call, answer), named after their tester, numbered where a call repeats"""
    seen, rows = {}, []
    for tester in ('dispcalls.c', 'hdmicalls.c'):
        pre = tester[:4] + ' '
        lines = [l for l in run(tester, which).splitlines() if ': rc=' in l]
        if not lines:
            sys.exit(f'dispcompare: {tester} gave no calls on the {which} modules (details {rep.path})')
        for l in lines:
            k, v = l.split(': ', 1)
            k = pre + k
            seen[k] = seen.get(k, 0) + 1
            rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
    return rows


# 1920x1080: Y 50 in rows 0-511 and 200 below, U 90, V 170; an AUD before each picture
stream = os.path.join(tempfile.mkdtemp(prefix='dispcompare.', dir=os.environ.get('TMPDIR')), 'meta.h264')
picture = bytes([50]) * 1920 * 512 + bytes([200]) * 1920 * 568 + bytes([90]) * 960 * 540 + bytes([170]) * 960 * 540
subprocess.run(['ffmpeg', '-hide_banner', '-loglevel', 'error', '-y', '-f', 'rawvideo', '-pix_fmt', 'yuv420p', '-s', '1920x1080',
                '-r', '30', '-i', '-', '-c:v', 'libx264', '-profile:v', 'baseline', '-qp', '10', '-x264-params',
                'keyint=6:min-keyint=6:scenecut=0:aud=1:ref=1', '-bsf:v', 'h264_mp4toannexb', '-f', 'h264', stream],
               input=picture * 6, check=True)
if sh(f'[ -f {OURS[0]} ] && [ -f {OURS[1]} ] && grep -q microcam_mi /customer/microcam/boot-hook.sh')[0]:
    sys.exit(f'dispcompare: {" or ".join(OURS)} or a boot hook that loads it is not on the camera')
start = loaded()
order = ['stock', 'ours'] if start != 'ours' else ['ours', 'stock']
got = {}
try:
    for which in order:
        if loaded() != which or got:
            reboot_onto(which)
        got[which] = calls(which)
finally:  # a run that stopped before its reboot leaves no stock boot behind
    sh(' '.join(['rm -f'] + [f'{FAST}/{s}.stock' for s in SWITCHES]) + '; sync')
reboot()

stock, ours = dict(got['stock']), dict(got['ours'])
for k, _ in got['stock'] + [r for r in got['ours'] if r[0] not in stock]:
    s, o = stock.get(k, '(none)'), ours.get(k, '(none)')
    name = k.split(' ', 1)[1].split(' #')[0]
    if name in UNSAFE:
        want, why = UNSAFE[name]
        rep.case(k, o == want, f'not made on the stock module: {why}' + ('' if o == want else f'; ours «{o}»'))
    elif name == META:
        ok = s != o and o.endswith('differing Y 0 UV 0')
        rep.case(k, ok, f'microcam_disp 6: ours holds the frame\'s planes; stock «{s}»' if ok else f'stock «{s}», ours «{o}»')
    elif name in DECIDED:
        ok = s != o
        rep.case(k, ok, DECIDED[name] if ok else f'the decided difference is not there: stock «{s}», ours «{o}»')
    else:
        rep.case(k, s == o, '' if s == o else f'stock «{s}», ours «{o}»')
    if s != o or name in DECIDED or name == META:
        rep.detail(f'{k}\n  stock: {s}\n  ours:  {o}')
print(f'{rep.fails} failed · {len(stock)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
