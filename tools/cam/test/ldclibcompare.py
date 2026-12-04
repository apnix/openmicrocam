#!/usr/bin/env python3
"""Our libmi_ldc.so against the vendor's /config/lib/libmi_ldc.so: ldclibcalls.c calls all 11 exports of each
over a stand-in for /dev/mi_ldc (success, an MI error, a failed ioctl; the device counter and the close
DestroyDevice ends in; DestroyChannel's prints at two debug levels; GetChnParam's conversion), and the answers,
ioctl commands, payloads, copied-back bytes and opens / closes are compared call by call.
Runs on the camera from /tmp; it opens no device and needs no reboot.
usage: ldclibcompare.py [--json]     details: $MICROCAM_LOGS/ldclibcompare-<date>.log
"""
import argparse, http.server, os, re, shutil, subprocess, sys, tempfile, threading

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
LIBS = os.path.join(REPO, 'libs')
CC = os.environ.get('CC', 'zig cc -target arm-linux-gnueabihf.2.30 -mcpu=cortex_a7')

# decided differences: the call's answer, vendor's and ours; the rest of the line equal
DECIDED = {
    'DestroyDevice none left rc1': ('rc=0', 'rc=-1609097213', 'ours answers the kernel\'s error'),
    'DestroyDevice none left rc2': ('rc=0', 'rc=-1', 'ours answers the failed ioctl'),
}

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('ldclibcompare', a.json)

for lib in ('mi_ldc',):
    r = subprocess.run(['make', '-s', '-C', os.path.join(LIBS, lib)], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'ldclibcompare: libs/{lib} did not build:\n{r.stderr}')

work = tempfile.mkdtemp(prefix='ldclibcompare.', dir=os.environ.get('TMPDIR'))
try:
    bin_path = os.path.join(work, 'ldclibcalls')
    cmd = CC.split() + [
        '-O2', '-Wall', '-Wextra', '-rdynamic', '-s',
        '-o', bin_path, os.path.join(HERE, 'ldclibcalls.c'), '-ldl',
    ]
    subprocess.run(cmd, check=True)
    shutil.copy2(os.path.join(LIBS, 'mi_ldc', 'libmi_ldc.so'), os.path.join(work, 'libmi_ldc.so'))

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
            f'mkdir -p /tmp/ldclib && cd /tmp/ldclib && '
            f'for f in ldclibcalls libmi_ldc.so; do '
            f'rm -f "$f" && wget -q http://{host}:{port}/"$f"; done && '
            f'chmod +x ldclibcalls'
        )
        rc, out = camlib.sh(dl_cmd, 30)
        rep.detail(f'$ {dl_cmd}\n{out}')
        if rc != 0:
            sys.exit(f'ldclibcompare: upload failed ({rc}): {out}')

        def run_pair(which, so):
            rc, out = camlib.sh(f'/tmp/ldclib/ldclibcalls {so}', 30)
            rep.detail(f'=== {which} (rc={rc}) ===\n{out}')
            if rc != 0:
                sys.exit(f'ldclibcompare: {which} run failed (rc={rc}); details {rep.path}')
            rows, seen = [], {}
            for line in out.splitlines():
                if ': rc=' not in line:
                    continue
                k, v = re.sub(r'\x1b?\[[0-9;]*m', '', line).split(': ', 1)
                seen[k] = seen.get(k, 0) + 1
                rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
            if not rows:
                sys.exit(f'ldclibcompare: {which} produced no test lines; details {rep.path}')
            return rows

        vendor_rows = run_pair('vendor', '/config/lib/libmi_ldc.so')
        ours_rows = run_pair('ours', '/tmp/ldclib/libmi_ldc.so')
    finally:
        srv.shutdown()
        camlib.sh('rm -rf /tmp/ldclib', 15)
finally:
    shutil.rmtree(work, ignore_errors=True)

vendor, ours = dict(vendor_rows), dict(ours_rows)
for k, _ in vendor_rows + [r for r in ours_rows if r[0] not in vendor]:
    v, o = vendor.get(k, '(none)'), ours.get(k, '(none)')
    if k in DECIDED:
        dv, do, why = DECIDED[k]
        vr, vt = (v.split(' ', 1) + [''])[:2]
        orc, ot = (o.split(' ', 1) + [''])[:2]
        ok = vr == dv and orc == do and vt == ot
        rep.case(k, ok, why + ('' if ok else f'; vendor «{v}», ours «{o}»'))
        continue
    rep.case(k, v == o, '' if v == o else f'vendor «{v}», ours «{o}»')
    if v != o:
        rep.detail(f'{k}\n  vendor: {v}\n  ours:   {o}')

print(f'{rep.fails} failed · {len(vendor)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
