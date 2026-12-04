#!/usr/bin/env python3
"""Our libmi_ipu.so against the vendor's /config/lib/libmi_ipu.so: ipulibcalls.c calls the 11 MI_IPU_* functions of
both over a kernel, an mi_sys and a CamFs it plays itself — the firmware's start with every check and failure on the
way (attributes, image size, heap name, allocations, maps, the version and its major), the attach of a second process,
the device counts; channels from a played model file with every failure; the tensor description, the buffers per
depth, invoke with FP32 inputs and outputs converted and its errors — and compares the two runs line by line: the
answer, each ioctl's command and what the kernel reads of its payload, the mi_sys calls and what came back to the
caller.

Runs on the camera from /tmp without opening /dev/mi_ipu; touches no device, flash or microcamd.

usage: ipulibcompare.py [--json]     details: $MICROCAM_LOGS/ipulibcompare-<date>.log
"""
import argparse, http.server, os, shutil, subprocess, sys, tempfile, threading

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
LIBS = os.path.join(REPO, 'libs')
CC = os.environ.get('CC', 'zig cc -target arm-linux-gnueabihf.2.30 -mcpu=cortex_a7')
CAMDIR = '/tmp/ipulib'


DECIDED = {'boot, short firmware file', 'short model body',
           'init firmware 0xe', 'init firmware 0xe, stop fails', 'init firmware -1'}


def decided(k, v, o):
    init = ' io=c0186902/18'
    stop = ' io=00006903/ffffffff'
    alive = ' io=0000690f/ffffffff'
    if k == 'boot, short firmware file':
        return (v.startswith('rc=0000000e ') and init in v and o.startswith('rc=00000008 ')
                and init not in o and stop not in o and o.count(' free(') == 1)
    if k == 'short model body':
        create = ' io=c0246909/24'
        return (v.startswith('rc=0000000f ') and create in v and o.startswith('rc=00000008 ')
                and create not in o and o.count(' free(') == 1 and ' io=c0046908/4' in o)
    if k == 'init firmware -1':
        before, sent, after = o.partition(init)
        return bool(sent) and alive + ' free(' in after and v == before + sent + after.replace(alive, '', 1)
    if not (v.startswith('rc=0000000e ') and ' npu-running' in v and o.startswith('rc=0000000e ')
            and init in o and stop in o and o.index(init) < o.index(stop) and ' npu-running' not in o):
        return False
    if k == 'init firmware 0xe, stop fails':
        return ' free(' not in o
    return o.count(' free(') == 3 and o.index(stop) < o.index(' free(')


ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('ipulibcompare', a.json)

r = subprocess.run(['make', '-s', '-C', os.path.join(LIBS, 'mi_ipu')], capture_output=True, text=True)
if r.returncode:
    sys.exit(f'ipulibcompare: libs/mi_ipu did not build:\n{r.stderr}')


work = tempfile.mkdtemp(prefix='ipulibcompare.', dir=os.environ.get('TMPDIR'))
try:
    subprocess.run(CC.split() + ['-O2', '-Wall', '-rdynamic', '-s', '-o', os.path.join(work, 'ipulibcalls'),
                                 os.path.join(HERE, 'ipulibcalls.c'), '-ldl', '-lm'], check=True)
    shutil.copy2(os.path.join(LIBS, 'mi_ipu', 'libmi_ipu.so'), os.path.join(work, 'libmi_ipu.so'))

    class QuietHandler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, directory=work, **kwargs)

        def log_message(self, *args):
            pass

    host = camlib.HOST
    srv = http.server.ThreadingHTTPServer((host, 0), QuietHandler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    try:
        cmd = (f'rm -rf {CAMDIR} && mkdir -p {CAMDIR}/files && cd {CAMDIR} && '
               f'for f in ipulibcalls libmi_ipu.so; do wget -q http://{host}:{srv.server_address[1]}/$f; '
               f'done && chmod +x ipulibcalls')
        rc, out = camlib.sh(cmd, 30)
        rep.detail(f'$ {cmd}\n{out}')
        if rc != 0:
            sys.exit(f'ipulibcompare: upload failed ({rc}): {out}')

        def run(which, lib):
            rc, out = camlib.sh(f'rm -f {CAMDIR}/files/* && {CAMDIR}/ipulibcalls {lib} {CAMDIR}/files', 60)
            rep.detail(f'=== {which} (rc={rc}) ===\n{out}')
            if rc != 0:
                sys.exit(f'ipulibcompare: the {which} run failed (rc={rc}); details {rep.path}')
            rows, seen = [], {}
            for line in out.splitlines():
                if ': rc=' not in line:
                    continue
                k, v = line.split(': ', 1)
                seen[k] = seen.get(k, 0) + 1
                rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
            if not rows:
                sys.exit(f'ipulibcompare: the {which} run printed no calls; details {rep.path}')
            return rows

        vendor_rows = run('vendor', '/config/lib/libmi_ipu.so')
        ours_rows = run('ours', f'{CAMDIR}/libmi_ipu.so')
    finally:
        srv.shutdown()
        camlib.sh(f'rm -rf {CAMDIR}', 15)
finally:
    shutil.rmtree(work, ignore_errors=True)

vendor, ours = dict(vendor_rows), dict(ours_rows)
for k, _ in vendor_rows + [r for r in ours_rows if r[0] not in vendor]:
    v, o = vendor.get(k, '(none)'), ours.get(k, '(none)')
    ok = decided(k, v, o) if k in DECIDED else v == o
    rep.case(k, ok, '' if ok else 'differs (details)')
    if not ok:
        rep.detail(f'{k}\n  vendor: {v}\n  ours:   {o}')
for k in sorted(DECIDED - (vendor.keys() | ours.keys())):
    rep.case(k, False, 'missing call')

print(f'{rep.fails} failed · {len(vendor)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
