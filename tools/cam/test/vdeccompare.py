#!/usr/bin/env python3
"""microcam_vdec.ko against the stock mi_vdec.ko: vdeccalls.c's calls — every /dev/mi_vdec ioctl with good and wrong
arguments, the pictures three streams decode into (full, scaled, cropped, tiled, port 1, mhal-buffer mode, a sequence
change, a broken stream, pause / refresh / step / flush / reset), the device file's commands and read view — run on each
module, one case a call: the same answer on both, or a difference listed below as decided, or FAIL; a call that breaks
the stock module is made on ours alone.

usage: vdeccompare.py [--json]     details: $MICROCAM_LOGS/vdeccompare-<date>.log
Ours is the camera's /customer/microcam/microcam_vdec.ko, which the boot hook loads in place of the stock one. The
streams are made here with ffmpeg (libx264, libx265) and served to the camera. Each module
runs on a fresh boot (vdec.stock for the stock one): vdeccalls' exit takes the decoder device down, and with it the Wave5 core
microcamd's H.26x encoder shares, and on the stock module a second device in the same boot hung the camera (2026-11-21).
The camera is rebooted at the end onto the module it started with.
"""
import argparse, os, subprocess, sys, tempfile, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
CAM = os.path.join(HERE, '..', 'cam')
STOCK = '/config/modules/4.9.227/mi_vdec.ko'
OURS = '/customer/microcam/microcam_vdec.ko'
STREAMS = (  # name, encoder, size, pictures, its options
    ('a.h264', 'libx264', '320x240', 12, ['-profile:v', 'baseline', '-x264-params', 'keyint=6:min-keyint=6:scenecut=0:aud=1:ref=1',
                                          '-bsf:v', 'h264_mp4toannexb', '-f', 'h264']),
    ('b.h264', 'libx264', '640x360', 6, ['-profile:v', 'baseline', '-x264-params', 'keyint=6:min-keyint=6:scenecut=0:aud=1:ref=1',
                                         '-bsf:v', 'h264_mp4toannexb', '-f', 'h264']),
    ('c.h265', 'libx265', '320x240', 8, ['-x265-params', 'keyint=4:min-keyint=4:scenecut=0:aud=1:bframes=0:ref=1:log-level=error',
                                         '-f', 'hevc']),
)

# The answers of ours that differ from the stock module's on purpose (the user's decisions); a case named here passes
# when the two differ, and fails when they do not.
DECIDED = {
    'GetChnAttr other channel during it': 'microcam_vdec 1: another channel\'s call goes on while a SendStream waits',
    'view tiled 12': 'microcam_vdec 5: the row\'s own channel\'s tile columns',
}

# Calls not made on the stock module because they break it (vdeccalls.c UNSAFE): ours must answer as named.
UNSAFE = {
    'FlushChn picture left': ('rc=a0082012 after its 20 s', 'the stock mi_vdec waits for the picture for good'),
    'FlushChn picture taken': ('rc=00000000', 'made after the one above'),
}

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('vdeccompare', a.json)


def sh(cmd, t=30):
    rc, out = camlib.sh(cmd, t)
    rep.detail(f'$ {cmd}\n{out}')
    return rc, out


def loaded():
    """'ours', 'stock' or None."""
    _, out = sh('lsmod')
    names = [l.split()[0] for l in out.splitlines() if l.strip()]
    return 'ours' if 'microcam_vdec' in names else 'stock' if 'mi_vdec' in names else None


def reboot():
    sh('sync; (sleep 1; reboot) >/dev/null 2>&1 & true')
    time.sleep(8)
    for what, secs in (('up', 150), ('microcamd', 90)):
        if subprocess.run([CAM, 'wait', what, str(secs)], capture_output=True).returncode:
            sys.exit(f'vdeccompare: the camera did not come back ({what})')


def reboot_onto(which):
    sh('rm -f /customer/fast/vdec.stock' if which == 'ours' else 'touch /customer/fast/vdec.stock')
    reboot()


def serve(files, port):
    """`files` (paths on this computer) put into the camera's /tmp/vdec."""
    d = os.path.dirname(files[0])
    srv = subprocess.Popen([sys.executable, '-m', 'http.server', str(port), '--bind', camlib.HOST, '-d', d],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(0.5)
        if srv.poll() is not None:
            sys.exit(f'vdeccompare: no file server on port {port} (taken?)')
        gets = ' && '.join(f'wget -q -O /tmp/vdec/{os.path.basename(f)} http://{camlib.HOST}:{port}/{os.path.basename(f)}'
                           for f in files)
        if sh(f'mkdir -p /tmp/vdec && {gets}', 60)[0]:
            sys.exit('vdeccompare: the streams did not reach the camera')
    finally:
        srv.terminate()


def calls(which):
    """vdeccalls' lines as (call, answer), numbered where a call repeats."""
    env = dict(os.environ, TMO='240', RENV='STOCK=1' if which == 'stock' else 'STOCK=0')
    out = subprocess.run([os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, 'vdeccalls.c'),
                          '/tmp/vdec/a.h264', '/tmp/vdec/b.h264', '/tmp/vdec/c.h265'],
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


work = tempfile.mkdtemp(prefix='vdeccompare.', dir=os.environ.get('TMPDIR'))
paths = []
for name, enc, size, n, opts in STREAMS:
    p = os.path.join(work, name)
    subprocess.run(['ffmpeg', '-hide_banner', '-loglevel', 'error', '-y', '-f', 'lavfi', '-i',
                    f'testsrc2=size={size}:rate=30', '-frames:v', str(n), '-pix_fmt', 'yuv420p', '-c:v', enc, *opts, p],
                   check=True)
    paths.append(p)
if sh(f'[ -f {OURS} ] && grep -q microcam_mi /customer/microcam/boot-hook.sh')[0]:
    sys.exit(f'vdeccompare: {OURS} or a boot hook that loads it is not on the camera')
start = loaded()
order = ['stock', 'ours'] if start != 'ours' else ['ours', 'stock']
got = {}
for which in order:
    reboot_onto(which)
    if loaded() != which:
        sys.exit(f'vdeccompare: the {which} module did not load')
    serve(paths, 8015)
    got[which] = calls(which)
reboot_onto(start or 'ours')

stock, ours = dict(got['stock']), dict(got['ours'])
for k, _ in got['stock'] + [r for r in got['ours'] if r[0] not in stock]:
    s, o = stock.get(k, '(none)'), ours.get(k, '(none)')
    name = k.split(' #')[0]
    if name in UNSAFE:
        want, why = UNSAFE[name]
        rep.case(k, o == want, f'not made on the stock module: {why}' + ('' if o == want else f'; ours «{o}»'))
    elif k in DECIDED:
        rep.case(k, s != o, DECIDED[k] if s != o else 'the decided difference is not there')
    else:
        rep.case(k, s == o, '' if s == o else f'stock «{s}», ours «{o}»')
    if s != o or k in DECIDED:
        rep.detail(f'{k}\n  stock: {s}\n  ours:  {o}')
print(f'{rep.fails} failed · {len(stock)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
