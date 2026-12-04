#!/usr/bin/env python3
"""microcam_vdisp.ko and microcam_shadow.ko against the stock mi_vdisp.ko and mi_shadow.ko: vdispcalls.c makes the
/dev/mi_vdisp calls over their checks and error codes, the procfs view and commands, and composes four output frames
from two normal channels and an overlay (NV12, then YUYV), each frame's regions summed; shadowcalls.c registers shadow
devices, switches channels and ports, sees the events of a bind, the procfs view, help and commands through the
callbacks, and moves a RAW buffer from one shadow device's output to another's input — the same calls on each module
pair, the lines compared. A difference decided with the user is named in DECIDED, a check of the two lines; the cases
run on ours alone are in OURS_ALONE.

Nothing holds either module, so each pair is swapped live with rmmod/insmod; the camera is rebooted after the run,
back onto the modules it had (the USB stream freed and given back through the stream hooks).

usage: vdispcompare.py [--json]     details: $MICROCAM_LOGS/vdispcompare-<date>.log
"""
import argparse, http.server, os, re, shutil, subprocess, sys, tempfile, threading, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
KMODS = os.path.join(REPO, 'kmods')
STAGE = os.environ.get('MICROCAM_STAGE', os.path.join(REPO, 'stage'))
STOCK_MODS = '/config/modules/4.9.227'
CAM = os.path.join(HERE, '..', 'cam')
MODS = ('vdisp', 'shadow')
STOCK_ARGS = {'vdisp': 'vdisp_bufq_depth=4', 'shadow': ''}

# Calls not made on the stock modules because they crash them; ours must answer as named.
UNSAFE = {
    'enable chn 5 beyond the device': ('rc=a014201f', 'stock mi_shadow hands mi_sys the channel unchecked: BUG, caller stuck'),
    'get input chn 1 off': ('rc=a014201f fill=f1', 'stock mi_shadow unlocks a mutex it never took on that path'),
    'unregister again': ('rc=a014201f', 'stock mi_shadow hands mi_sys the handle already gone: oops'),
}



def rate_kept(s, o):
    """GetOutputPortAttr gives the rate set (30); the stock module answers 0"""
    return 'rate=0 ' in s and o == s.replace('rate=0 ', 'rate=30 ')


def rate_row(s, o):
    """the proc view's output-port row: FrmRate (its fifth number) 30 on ours, 0 on the stock module; SendOk (its
    last) not below the stock module's: ours also finishes at its deadline a frame nothing was allocated into"""
    a, b = s.split(), o.split()
    return (len(a) == len(b) == 9 and a[5] == '0' and b[5] == '30'
            and a[:5] + a[6:8] == b[:5] + b[6:8] and int(b[8]) >= int(a[8]))


def no_frame_then_frame(s, o):
    """the stock module gives no frame in its second of tries; ours a frame"""
    return not s.startswith('rc=00000000') and o.startswith('rc=00000000 ')


DECIDED = {
    'get out': ('the output attribute keeps its frame rate', rate_kept),
    'get out after the close': ('the output attribute keeps its frame rate', rate_kept),
    'get out port 1': ('refused, the attribute from the call before kept its frame rate', rate_kept),
    'dumps': ('the input dump holds the channel\'s pictures; the output dump acts on the device it names (1, never '
              'opened: no file)', lambda s, o: s != o and '/picture ' in o and o.endswith('out=-')),
    'wait input 20 ms': ('a wait that times out answers 0xA014201C', lambda s, o: s == 'rc=00000000' and o == 'rc=a014201c'),
    'get output frame conf, 20 tries': ('a FRAME request takes a frame of its size',
                                        lambda s, o: s != o and o.startswith('rc=00000000')),
    # a frame nothing was allocated into is finished at its deadline
    'overlay only frame': ('a device with only an overlay channel gives frames', no_frame_then_frame),
    'stopped next frame': ('after the producer stopped, the frame is finished at its deadline', no_frame_then_frame),
    'stopped next frame repeats the last': ('the frame finished without the producer repeats its last picture',
                                            lambda s, o: s == 'rc=00000000 0' and o == 'rc=00000000 1'),
}
PROC_OUT_ROW = re.compile(r'(controls|frames|paused) proc line \d+$')
# Made on ours only: the stock module's tick does not come back after StopDev / StartDev, its output would wait.
OURS_ALONE = {'proc cmd «setchnstatus 1 1»': 'rc=00000000', 'restart get chn 0': 'rc=00000000', 'restart put chn 0': 'rc=00000000', 'restart frame': 'rc=00000000 '}

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('vdispcompare', a.json)


def sh(cmd, t=30):
    rc, out = camlib.sh(cmd, t)
    rep.detail(f'$ {cmd}\n{out}')
    return rc, out


def reboot():
    sh('sync; (sleep 1; reboot) >/dev/null 2>&1 & true')
    time.sleep(8)
    for what, secs in (('up', 150), ('microcamd', 90)):
        if subprocess.run([CAM, 'wait', what, str(secs)], capture_output=True).returncode:
            sys.exit(f'vdispcompare: the camera did not come back ({what})')


def loaded():
    _, out = sh('lsmod')
    return {l.split()[0] for l in out.splitlines() if l.strip()}


def swap_to(which):
    if which == 'stock':
        cmd = '; '.join(f'rmmod microcam_{m} 2>/dev/null; lsmod | grep -q "^mi_{m} " || '
                        f'insmod {STOCK_MODS}/mi_{m}.ko {STOCK_ARGS[m]}' for m in MODS)
        want = {f'mi_{m}' for m in MODS}
    else:
        cmd = '; '.join(f'rmmod mi_{m} 2>/dev/null; lsmod | grep -q "^microcam_{m} " || '
                        f'insmod /tmp/vdispcmp/microcam_{m}.ko {STOCK_ARGS[m]}' for m in MODS)
        want = {f'microcam_{m}' for m in MODS}
    rc, out = sh(cmd, 30)
    if rc != 0 or not want <= loaded():
        sys.exit(f'vdispcompare: the {which} modules did not load ({rc}): {out}')


def run(which, tester, args='', ldlibs=''):
    env = dict(os.environ, TMO='120', LDLIBS=ldlibs, RENV='' if which == 'stock' else 'OURS=1')
    out = subprocess.run([os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, tester)] + args.split(),
                         capture_output=True, text=True, env=env).stdout
    rep.detail(f'=== {which} {tester} {args} ===\n{out}')
    return out


def collect(which):
    seen, rows = {}, []
    for pre, tester, args, ldlibs in (('nv12 ', 'vdispcalls.c', '11', ''), ('yuyv ', 'vdispcalls.c', '0', ''),
                                      ('shadow ', 'shadowcalls.c', '', '-lmi_shadow')):
        lines = [l for l in run(which, tester, args, ldlibs).splitlines() if ': rc=' in l]
        if not lines:
            sys.exit(f'vdispcompare: {tester} printed nothing on {which} (details {rep.path})')
        for l in lines:
            k, v = l.split(': ', 1)
            k = pre + k
            seen[k] = seen.get(k, 0) + 1
            rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
    return rows


for m in MODS:
    r = subprocess.run(['sh', os.path.join(KMODS, 'build-ko.sh'), os.path.join(KMODS, f'microcam-{m}')],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'vdispcompare: microcam-{m} did not build:\n{r.stdout}\n{r.stderr}')

work = tempfile.mkdtemp(prefix='vdispcompare.', dir=os.environ.get('TMPDIR'))
released = camlib.stream_release()
try:
    for m in MODS:
        shutil.copy2(os.path.join(STAGE, f'microcam_{m}.ko'), os.path.join(work, f'microcam_{m}.ko'))

    class QuietHandler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, directory=work, **kwargs)

        def log_message(self, *args):
            pass

    host = camlib.HOST
    srv = http.server.ThreadingHTTPServer((host, 0), QuietHandler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    try:
        rc, out = sh(f'mkdir -p /tmp/vdispcmp && cd /tmp/vdispcmp && for f in microcam_vdisp.ko microcam_shadow.ko; do '
                     f'rm -f "$f" && wget -q http://{host}:{srv.server_address[1]}/"$f"; done', 30)
        if rc != 0:
            sys.exit(f'vdispcompare: upload failed ({rc}): {out}')
        got = {}
        try:
            swap_to('stock')
            got['stock'] = collect('stock')
            swap_to('ours')
            got['ours'] = collect('ours')
        finally:
            reboot()
    finally:
        srv.shutdown()
finally:
    shutil.rmtree(work, ignore_errors=True)
    camlib.stream_restore(released)

# what differs by nature between two runs: addresses the kernel hands out
VARIES = re.compile(r'0x[0-9a-f]{6,}')

stock, ours = dict(got['stock']), dict(got['ours'])
for k, _ in got['stock'] + [r for r in got['ours'] if r[0] not in stock]:
    s, o = stock.get(k, '(none)'), ours.get(k, '(none)')
    if ' proc ' in k:
        s, o = VARIES.sub('#', s), VARIES.sub('#', o)
    name = k.split(' ', 1)[1].split(' #')[0]
    if name in UNSAFE:
        want, why = UNSAFE[name]
        rep.case(k, o == want, f'not made on stock: {why}' + ('' if o == want else f'; ours «{o}»'))
        continue
    if name in OURS_ALONE:
        ok = s == '(none)' and o.startswith(OURS_ALONE[name])
        rep.case(k, ok, 'ours alone' + ('' if ok else f': ours «{o}»'))
        continue
    if name in DECIDED or (PROC_OUT_ROW.match(name) and s != o):
        why, check = DECIDED.get(name, ('the proc view shows the frame rate set and the frames finished at their deadlines', rate_row))
        ok = check(s, o)
        rep.case(k, ok, why if ok else f'decided «{why}»: stock «{s}», ours «{o}»')
    else:
        rep.case(k, s == o, '' if s == o else f'stock «{s}», ours «{o}»')
    if s != o:
        rep.detail(f'{k}\n  stock: {s}\n  ours:  {o}')

print(f'{rep.fails} failed · {len(stock)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
