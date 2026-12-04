#!/usr/bin/env python3
"""microcam_ai.ko and microcam_ao.ko against the stock mi_ai.ko and mi_ao.ko: audiocalls.c makes every /dev/mi_ai and
/dev/mi_ao ioctl over its checks, the attribute rules of every device, each channel's data and reference split, the
procfs views and commands, then captures through the vendor's libmi_ai (ADC mono and stereo, four ADCs with an external
echo reference, DMIC queue: lengths, reference, sequence, frame time, mute) and plays silence on the line out through
the vendor's libmi_ao — the same calls on each module pair, the lines compared.

Nothing holds either module, so each pair is swapped live with rmmod/insmod; mhal's audio block is set up by the first
user and its amplifier pads driven by the mute calls, so the camera is rebooted after the run, back onto the modules
it had (the USB stream freed and given back through the stream hooks).

usage: audiocompare.py [--json]     details: $MICROCAM_LOGS/audiocompare-<date>.log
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
MODS = ('ai', 'ao')

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('audiocompare', a.json)


def sh(cmd, t=30):
    rc, out = camlib.sh(cmd, t)
    rep.detail(f'$ {cmd}\n{out}')
    return rc, out


def reboot():
    sh('sync; (sleep 1; reboot) >/dev/null 2>&1 & true')
    time.sleep(8)
    for what, secs in (('up', 150), ('microcamd', 90)):
        if subprocess.run([CAM, 'wait', what, str(secs)], capture_output=True).returncode:
            sys.exit(f'audiocompare: the camera did not come back ({what})')


def loaded():
    _, out = sh('lsmod')
    return {l.split()[0] for l in out.splitlines() if l.strip()}


def swap_to(which):
    if which == 'stock':
        cmd = '; '.join(f'rmmod microcam_{m} 2>/dev/null; lsmod | grep -q "^mi_{m} " || insmod {STOCK_MODS}/mi_{m}.ko'
                        for m in MODS)
        want = {f'mi_{m}' for m in MODS}
    else:
        cmd = '; '.join(f'rmmod mi_{m} 2>/dev/null; lsmod | grep -q "^microcam_{m} " || '
                        f'insmod /tmp/audiocmp/microcam_{m}.ko' for m in MODS)
        want = {f'microcam_{m}' for m in MODS}
    rc, out = sh(cmd, 30)
    if rc != 0 or not want <= loaded():
        sys.exit(f'audiocompare: the {which} modules did not load ({rc}): {out}')


def collect(which):
    env = dict(os.environ, TMO='180', LDLIBS='-lmi_ai -lmi_ao')
    out = subprocess.run([os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, 'audiocalls.c')],
                         capture_output=True, text=True, env=env).stdout
    rep.detail(f'=== {which} ===\n{out}')
    seen, rows = {}, []
    for l in out.splitlines():
        if ': rc=' not in l:
            continue
        k, v = l.split(': ', 1)
        seen[k] = seen.get(k, 0) + 1
        rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
    if not rows:
        sys.exit(f'audiocompare: audiocalls printed nothing on {which} (details {rep.path})')
    return rows


# what differs by nature between two runs: the procfs's device handles and addresses
VARIES = re.compile(r'0x[0-9a-f]{6,}|\b[0-9a-f]{8}\b(?=\s|$)')
DECIDED = {
    **{f'{part} {call}': ('rc=ffffffea', 'rc=00000000')
       for part in MODS for call in ('Init', 'DeInit', 'DeInit again')},
    'ai stereo gains GetVqeVolume': ('rc=00000000 v=0', 'rc=00000000 v=3'),
    'ai stereo gains GetChnParam': ('rc=00000000 01000300f6ff000000000000',
                                    'rc=00000000 01000600f6ff000000000000'),
    # the next capture on device 5 shows those gains: stock's on channel 2, ours on channel 1
    'ai adc4 mono ext ref proc line 53': ('rc=00000000 [ADC0/1/2/3  1      0           (6   ,0   )  0               0]',
                                          'rc=00000000 [ADC0/1/2/3  1      0           (6   ,-10 )  0               0]'),
    'ai adc4 mono ext ref proc line 60': ('rc=00000000 [ADC0/1/2/3  2      0           (3   ,-10 )  0               0]',
                                          'rc=00000000 [ADC0/1/2/3  2      0           (0   ,0   )  0               0]'),
}

for m in MODS:
    r = subprocess.run(['sh', os.path.join(KMODS, 'build-ko.sh'), os.path.join(KMODS, f'microcam-{m}')],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'audiocompare: microcam-{m} did not build:\n{r.stdout}\n{r.stderr}')

work = tempfile.mkdtemp(prefix='audiocompare.', dir=os.environ.get('TMPDIR'))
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
        rc, out = sh(f'mkdir -p /tmp/audiocmp && cd /tmp/audiocmp && for f in microcam_ai.ko microcam_ao.ko; do '
                     f'rm -f "$f" && wget -q http://{host}:{srv.server_address[1]}/"$f"; done', 30)
        if rc != 0:
            sys.exit(f'audiocompare: upload failed ({rc}): {out}')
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

stock, ours = dict(got['stock']), dict(got['ours'])
queue_row = re.compile(r'rc=00000000 \[DAC0/1\s+0\s+(\d+)\s+(\d+)\s+(\S+)\s+(\S+)\s*\]')
seen_queue = False
for k, _ in got['stock'] + [r for r in got['ours'] if r[0] not in stock]:
    s, o = stock.get(k, '(none)'), ours.get(k, '(none)')
    if k.startswith('ao proc line ') and (match := queue_row.fullmatch(o)):
        # Stock prints unrelated values in the two final columns.
        ok = match.groups() == ('51200', '128', '8589934594', '4294967297') and s != '(none)'
        seen_queue = True
    elif k in DECIDED:
        ok = (s, o) == DECIDED[k]
    elif ' proc line ' in k:
        s, o = VARIES.sub('#', s), VARIES.sub('#', o)
        ok = s == o
    else:
        ok = s == o
    rep.case(k, ok, '' if ok else f'stock «{s}», ours «{o}»')
    if s != o:
        rep.detail(f'{k}\n  stock: {s}\n  ours:  {o}')
for k in (*DECIDED, 'ao queue status for proc'):
    if k not in stock or k not in ours:
        rep.case(k, False, 'missing call')
if not seen_queue:
    rep.case('ao proc queue counters', False, 'missing queue row')

print(f'{rep.fails} failed · {len(stock)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
