#!/usr/bin/env python3
"""Our libmi_disp.so and libmi_hdmi.so against the vendor's /config/lib/libmi_{disp,hdmi}.so:
libdispcalls.c exercises every exported function of both libraries (all 58 in libmi_disp,
all 16 in libmi_hdmi, plus 15 EDID/GetSinkInfo vectors and the hot-plug poll thread) with
in-process device interposition, comparing the ioctls sent, return codes, and output bytes.

Runs on the camera from /tmp without touching /dev/mi_disp, /dev/mi_hdmi, flash, or
microcamd, and requires no reboot.

A difference the user decided is listed in DECIDED: its case passes when the two differ and fails when they do not.
The decided answers the vendor's library cannot give (a NULL pointer it ends the process on, the values that follow
from the decisions) are lines of ours alone, «<call>: ok», each judged on that.

usage: libdispcompare.py [--json]     details: $MICROCAM_LOGS/libdispcompare-<date>.log
"""
import argparse, http.server, os, shutil, subprocess, sys, tempfile, threading

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
LIBS = os.path.join(REPO, 'libs')
CC = os.environ.get('CC', 'zig cc -target arm-linux-gnueabihf.2.30 -mcpu=cortex_a7')

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('libdispcompare', a.json)

# The decided differences (the user, 2026-11-22), by case: what ours does that the vendor's does not.
SINK = 'hdmi GetSinkInfo '
DECIDED = {
    'disp mi_disp_GetOutputResolution 0..41':
        'timings 29, 30 and 32 give their size, USER the active size (libmi_disp 1, 2)',
    'disp mi_disp_GetScreenFrameSize t=40': 'USER reads the active size (libmi_disp 2)',
    'disp table after the lower close': 'the slot of a descriptor closed out of order is taken off (libmi_disp 5)',
    'disp table after both closes': 'the table is empty after both closes (libmi_disp 5)',
    SINK + 'full_cea': 'the audio rates and channels, the latency bytes, the driver asked about the set timings only '
                       '(libmi_hdmi 4, 5, 7)',
    SINK + 'block2_dtd_quirk': 'block 2 is no longer read for block 1\'s descriptors (libmi_hdmi 2)',
    SINK + 'single_block_dvi': 'an EDID without extension is accepted (libmi_hdmi 3)',
    SINK + 'cea_rev2': 'a CEA revision 2 block is accepted (libmi_hdmi 3)',
    SINK + 'cea_d0': 'a CEA block with no data blocks is accepted (libmi_hdmi 3)',
    SINK + 'cea_d4': 'a CEA block with no data blocks is accepted (libmi_hdmi 3)',
    SINK + 'dvi_vsdb_unmatched_dtd': 'the driver asked about the set timings only (libmi_hdmi 7)',
    SINK + 'short_vsdb_vic1_alias': 'a timing the driver cannot output sets no flag (libmi_hdmi 1)',
    SINK + 'vsdb7_all_audio': 'the most PCM channels (libmi_hdmi 4)',
    SINK + 'support_fail_last': 'the first failed driver query is the answer (libmi_hdmi 7)',
}

# 1. Build our two libraries and the compare harness binary.
for lib in ('mi_disp', 'mi_hdmi'):
    subprocess.run(['make', '-C', os.path.join(LIBS, lib)], check=True)

work = tempfile.mkdtemp(prefix='libdispcompare.', dir=os.environ.get('TMPDIR'))
try:
    bin_path = os.path.join(work, 'libdispcalls')
    cmd = CC.split() + [
        '-O2', '-Wall', '-Wextra', '-rdynamic', '-s',
        '-o', bin_path, os.path.join(HERE, 'libdispcalls.c'), '-ldl', '-lpthread',
    ]
    subprocess.run(cmd, check=True)
    shutil.copy2(os.path.join(LIBS, 'mi_disp', 'libmi_disp.so'), os.path.join(work, 'libmi_disp.so'))
    shutil.copy2(os.path.join(LIBS, 'mi_hdmi', 'libmi_hdmi.so'), os.path.join(work, 'libmi_hdmi.so'))

    # 2. Serve the artifacts to the camera over a short-lived local HTTP server.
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
            f'mkdir -p /tmp/libdisp && cd /tmp/libdisp && '
            f'for f in libdispcalls libmi_disp.so libmi_hdmi.so; do '
            f'rm -f "$f" && wget -q http://{host}:{port}/"$f"; done && '
            f'chmod +x libdispcalls'
        )
        rc, out = camlib.sh(dl_cmd, 30)
        rep.detail(f'$ {dl_cmd}\n{out}')
        if rc != 0:
            sys.exit(f'libdispcompare: upload failed ({rc}): {out}')

        def run_pair(which, disp_so, hdmi_so, extra=''):
            rc, out = camlib.sh(f'/tmp/libdisp/libdispcalls {disp_so} {hdmi_so} {extra}', 30)
            rep.detail(f'=== {which} (rc={rc}) ===\n{out}')
            if rc != 0:
                sys.exit(f'libdispcompare: {which} run failed (rc={rc}); details {rep.path}')
            rows = []
            seen = {}
            for line in out.splitlines():
                if ': ' not in line:
                    continue
                k, v = line.split(': ', 1)
                if not (k.startswith('disp ') or k.startswith('hdmi ')):
                    continue
                seen[k] = seen.get(k, 0) + 1
                rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
            if not rows:
                sys.exit(f'libdispcompare: {which} produced no test lines; details {rep.path}')
            return rows

        vendor_rows = run_pair('vendor', '/config/lib/libmi_disp.so', '/config/lib/libmi_hdmi.so')
        ours_rows = run_pair('ours', '/tmp/libdisp/libmi_disp.so', '/tmp/libdisp/libmi_hdmi.so', 'ours')
    finally:
        srv.shutdown()
        camlib.sh('rm -rf /tmp/libdisp', 15)
finally:
    shutil.rmtree(work, ignore_errors=True)

vendor, ours = dict(vendor_rows), dict(ours_rows)
for k, _ in vendor_rows + [r for r in ours_rows if r[0] not in vendor]:
    v, o = vendor.get(k, '(none)'), ours.get(k, '(none)')
    if k in DECIDED:
        rep.case(k, v != o, DECIDED[k] if v != o else 'the decided difference is not there')
    elif k not in vendor:
        rep.case(k, o == 'ok', 'decided answer of ours' if o == 'ok' else f'ours «{o}»')
    else:
        rep.case(k, v == o, '' if v == o else f'vendor «{v}», ours «{o}»')
    if v != o:
        rep.detail(f'{k}\n  vendor: {v}\n  ours:   {o}')

print(f'{rep.fails} failed · {len(vendor)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
