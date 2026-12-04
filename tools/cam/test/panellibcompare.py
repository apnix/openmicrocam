#!/usr/bin/env python3
"""Our libmi_panel.so and libmi_mipitx.so against the vendor's /config/lib/libmi_{panel,mipitx}.so:
panellibcalls.c exercises every exported function of both libraries (all 18 in libmi_panel,
all 9 in libmi_mipitx — success, MI error, syscall -1, open/close failures, SetBackLight,
DeInit/DeInitDev bare ioctl, the copy-back in mipitx, and fd table ordering) with
in-process device interposition, comparing return codes, ioctl commands, wrapper lengths,
input payload bytes, output bytes, and fd lifecycle call by call. A case whose answer ours changed
on purpose is named in DECIDED: it passes when the two differ and ours' line holds what is named.

Runs on the camera from /tmp without opening /dev/mi_panel or /dev/mi_mipitx, without touching
flash or microcamd, and requires no reboot.

usage: panellibcompare.py [--json]     details: $MICROCAM_LOGS/panellibcompare-<date>.log
"""
import argparse, http.server, os, shutil, subprocess, sys, tempfile, threading

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
LIBS = os.path.join(REPO, 'libs')
CC = os.environ.get('CC', 'zig cc -target arm-linux-gnueabihf.2.30 -mcpu=cortex_a7')

# case -> (why ours differs, the texts ours' line holds).
KEPT = 'the caller\'s struct is left as it was on a failure (the vendor\'s copies zeros)'
DECIDED = {
    'pnl SetBackLight': ('sends the kernel\'s SetBackLight (5) with its payload (the vendor\'s sends DeInit\'s number, '
                         'which mi_common refuses)',
                         ('cmd=400c6905', 'wlen=12', 'in=0b000000111213141516')),
}
# for every library of ours (mi_dev.h): a slot closed out of order leaves the table
DECIDED['mtx fd_order close_pnl'] = ('the table\'s top follows the last slot in use', ('close=1', 'top=-1'))
for _call, _n in (('GetChannelAttr', 0x1c), ('GetTimingConfig', 9)):
    for _how in ('err', '-1'):
        DECIDED[f'mtx {_call} {_how}'] = (KEPT, ('out=' + 'aa' * _n + ' ',))

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('panellibcompare', a.json)

for lib in ('mi_panel', 'mi_mipitx'):
    r = subprocess.run(['make', '-s', '-C', os.path.join(LIBS, lib)], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'panellibcompare: libs/{lib} did not build:\n{r.stderr}')

work = tempfile.mkdtemp(prefix='panellibcompare.', dir=os.environ.get('TMPDIR'))
try:
    bin_path = os.path.join(work, 'panellibcalls')
    cmd = CC.split() + [
        '-O2', '-Wall', '-Wextra', '-rdynamic', '-s',
        '-o', bin_path, os.path.join(HERE, 'panellibcalls.c'), '-ldl',
    ]
    subprocess.run(cmd, check=True)
    shutil.copy2(os.path.join(LIBS, 'mi_panel', 'libmi_panel.so'), os.path.join(work, 'libmi_panel.so'))
    shutil.copy2(os.path.join(LIBS, 'mi_mipitx', 'libmi_mipitx.so'), os.path.join(work, 'libmi_mipitx.so'))

    class QuietHandler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, directory=work, **kwargs)
        def log_message(self, *args):
            pass

    host = camlib.HOST
    srv = http.server.ThreadingHTTPServer((host, 0), QuietHandler)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()

    try:
        dl_cmd = (
            f'mkdir -p /tmp/panellib && cd /tmp/panellib && '
            f'for f in panellibcalls libmi_panel.so libmi_mipitx.so; do '
            f'rm -f "$f" && wget -q http://{host}:{port}/"$f"; done && '
            f'chmod +x panellibcalls'
        )
        rc, out = camlib.sh(dl_cmd, 30)
        rep.detail(f'$ {dl_cmd}\n{out}')
        if rc != 0:
            sys.exit(f'panellibcompare: upload failed ({rc}): {out}')

        def run_pair(which, pnl_so, mtx_so):
            rc, out = camlib.sh(f'/tmp/panellib/panellibcalls {pnl_so} {mtx_so}', 30)
            rep.detail(f'=== {which} (rc={rc}) ===\n{out}')
            if rc != 0:
                sys.exit(f'panellibcompare: {which} run failed (rc={rc}); details {rep.path}')
            rows, seen = [], {}
            for line in out.splitlines():
                if ': rc=' not in line:
                    continue
                k, v = line.split(': ', 1)
                if not (k.startswith('pnl ') or k.startswith('mtx ')):
                    continue
                seen[k] = seen.get(k, 0) + 1
                rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
            if not rows:
                sys.exit(f'panellibcompare: {which} produced no test lines; details {rep.path}')
            return rows

        vendor_rows = run_pair('vendor', '/config/lib/libmi_panel.so', '/config/lib/libmi_mipitx.so')
        ours_rows = run_pair('ours', '/tmp/panellib/libmi_panel.so', '/tmp/panellib/libmi_mipitx.so')
    finally:
        srv.shutdown()
        camlib.sh('rm -rf /tmp/panellib', 15)
finally:
    shutil.rmtree(work, ignore_errors=True)

vendor, ours = dict(vendor_rows), dict(ours_rows)
for k, _ in vendor_rows + [r for r in ours_rows if r[0] not in vendor]:
    v, o = vendor.get(k, '(none)'), ours.get(k, '(none)')
    if k in DECIDED:
        why, holds = DECIDED[k]
        ok = v != o and all(h in o for h in holds)
        rep.case(k, ok, why if ok else f'decided to differ as «{why}»; vendor «{v}», ours «{o}»')
    else:
        rep.case(k, v == o, '' if v == o else f'vendor «{v}», ours «{o}»')
    if v != o:
        rep.detail(f'{k}\n  vendor: {v}\n  ours:   {o}')

print(f'{rep.fails} failed · {len(vendor)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
