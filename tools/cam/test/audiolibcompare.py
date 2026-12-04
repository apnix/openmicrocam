#!/usr/bin/env python3
"""Our libmi_ai.so and libmi_ao.so against the vendor's /config/lib/libmi_{ai,ao}.so: audiolibcalls.c calls every
exported function of both (the 52 of libmi_ai, the 43 of libmi_ao) over a kernel and an mi_sys it plays itself —
answers, MI errors, failed syscalls, GetFrame over mono, stereo and queue buffers with and without the echo reference,
mute and the select() wait, SendFrame's queues, waits, chunks and the two-mono interleave, the dump files both write —
and compares the two runs line by line: the answer, each ioctl's command and payload, what came back to the caller,
the mi_sys calls and the waits. A payload byte the vendor's leaves unset (0xaa, the painted stack) where ours sends 0
is not a difference.

Runs on the camera from /tmp without opening /dev/mi_ai or /dev/mi_ao; touches no device, flash or microcamd.

usage: audiolibcompare.py [--json]     details: $MICROCAM_LOGS/audiolibcompare-<date>.log
"""
import argparse, http.server, os, shutil, subprocess, sys, tempfile, threading
import re

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
LIBS = os.path.join(REPO, 'libs')
CC = os.environ.get('CC', 'zig cc -target arm-linux-gnueabihf.2.30 -mcpu=cortex_a7')
CAMDIR = '/tmp/audiolib'

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('audiolibcompare', a.json)

for lib in ('mi_ai', 'mi_ao'):
    r = subprocess.run(['make', '-s', '-C', os.path.join(LIBS, lib)], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'audiolibcompare: libs/{lib} did not build:\n{r.stderr}')


# payload bytes the vendor's sends from a stack slot it never sets, which the painted stack does not reach: GetMute's
# and GetFrame's mute word (ioctl 0x10, read by the kernel only as output)
UNSET = {'c00c6910': range(8, 12)}


def same(v, o):
    """Two lines alike: every token equal, but payload bytes the vendor's left unset (aa, or named in UNSET) where ours
    has 00."""
    tv, to = v.split(' '), o.split(' ')
    if len(tv) != len(to):
        return False
    cmd = ''
    for x, y in zip(tv, to):
        if x.startswith('io') and '=' in x:
            cmd = x.split('=', 1)[1].split('/')[0]
        if x == y:
            continue
        if not (x.startswith('in=') and y.startswith('in=') and len(x) == len(y)):
            return False
        for i in range(3, len(x), 2):
            bx, by = x[i:i + 2], y[i:i + 2]
            if bx != by and not (bx == 'aa' and by == '00') and (i - 3) // 2 not in UNSET.get(cmd, ()):
                return False
    return True


NULL_CALLS = {
    'ai GetPubAttr NULL', 'ai GetMute NULL', 'ao GetVolume NULL',
    'ao GetLRVolume NULL left', 'ao GetLRVolume NULL right', 'ao GetMute NULL',
    'ao SetChnParam NULL', 'ao GetChnParam NULL',
}
LARGE_SENDS = {
    'ao SendFrame len 0xc800': ['6400/2c3b5dc5', '6400/2c3b5dc5'],
    'ao SendFrame mono 0x8001 (odd, two chunks)': ['6400/2c3b5dc5', '1c00/1f95ddc5'],
}


def decided(k, v, o):
    if k in NULL_CALLS:
        rc = 'a0042006' if k.startswith('ai') else 'a0052006'
        return v == '(none)' and re.fullmatch(rf'rc={rc} sleeps=0 opens=\d+ closes=\d+', o) is not None
    if k == 'ai GetFrame 1001 ms':
        return (v.startswith('rc=a004200d select(0,1001000) out=')
                and o.startswith('rc=a0092013 select(1,1000) GetBuf(4,0,0,0) out='))
    if k == 'ai Disable stereo, channel left on':
        return ' CloseFd(port)' not in v and o.count(' CloseFd(port)') == 1 and same(v, o.replace(' CloseFd(port)', ''))
    if k in LARGE_SENDS:
        return (v.startswith('rc=a005200d ') and ' data=' not in v
                and o.startswith('rc=00000000 ') and re.findall(r' data=([0-9a-f]+/[0-9a-f]+)', o) == LARGE_SENDS[k])
    if k == 'ao dump MI_AO_Dev0Chn0_48K_Mono.pcm':
        return v == 'rc=0 size=35328 sum=9d847dc5' and o == 'rc=0 size=119296 sum=7959fdc5'
    return None


work = tempfile.mkdtemp(prefix='audiolibcompare.', dir=os.environ.get('TMPDIR'))
try:
    subprocess.run(CC.split() + ['-O2', '-Wall', '-rdynamic', '-s', '-o', os.path.join(work, 'audiolibcalls'),
                                 os.path.join(HERE, 'audiolibcalls.c'), '-ldl'], check=True)
    for lib in ('mi_ai', 'mi_ao'):
        shutil.copy2(os.path.join(LIBS, lib, f'lib{lib}.so'), os.path.join(work, f'lib{lib}.so'))

    class QuietHandler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, directory=work, **kwargs)

        def log_message(self, *args):
            pass

    host = camlib.HOST
    srv = http.server.ThreadingHTTPServer((host, 0), QuietHandler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    try:
        cmd = (f'rm -rf {CAMDIR} && mkdir -p {CAMDIR}/dumps && cd {CAMDIR} && '
               f'for f in audiolibcalls libmi_ai.so libmi_ao.so; do wget -q http://{host}:{srv.server_address[1]}/$f; '
               f'done && chmod +x audiolibcalls')
        rc, out = camlib.sh(cmd, 30)
        rep.detail(f'$ {cmd}\n{out}')
        if rc != 0:
            sys.exit(f'audiolibcompare: upload failed ({rc}): {out}')

        def run(which, ai, ao):
            extra = ' ours' if which == 'ours' else ''
            rc, out = camlib.sh(f'{CAMDIR}/audiolibcalls {ai} {ao} {CAMDIR}/dumps{extra}', 60)
            rep.detail(f'=== {which} (rc={rc}) ===\n{out}')
            if rc != 0:
                sys.exit(f'audiolibcompare: the {which} run failed (rc={rc}); details {rep.path}')
            rows, seen = [], {}
            for line in out.splitlines():
                if ': rc=' not in line:
                    continue
                k, v = line.split(': ', 1)
                seen[k] = seen.get(k, 0) + 1
                rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
            if not rows:
                sys.exit(f'audiolibcompare: the {which} run printed no calls; details {rep.path}')
            return rows

        vendor_rows = run('vendor', '/config/lib/libmi_ai.so', '/config/lib/libmi_ao.so')
        ours_rows = run('ours', f'{CAMDIR}/libmi_ai.so', f'{CAMDIR}/libmi_ao.so')
    finally:
        srv.shutdown()
        camlib.sh(f'rm -rf {CAMDIR}', 15)
finally:
    shutil.rmtree(work, ignore_errors=True)

vendor, ours = dict(vendor_rows), dict(ours_rows)
for k, _ in vendor_rows + [r for r in ours_rows if r[0] not in vendor]:
    v, o = vendor.get(k, '(none)'), ours.get(k, '(none)')
    ok = decided(k, v, o)
    if ok is None:
        ok = same(v, o)
    rep.case(k, ok, '' if ok else 'differs (details)')
    if not ok:
        rep.detail(f'{k}\n  vendor: {v}\n  ours:   {o}')
for k in sorted(NULL_CALLS | LARGE_SENDS.keys() | {'ai GetFrame 1001 ms', 'ai Disable stereo, channel left on'}):
    if k not in ours and k not in vendor:
        rep.case(k, False, 'missing call')

print(f'{rep.fails} failed · {len(vendor)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
