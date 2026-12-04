#!/usr/bin/env python3
"""Our libmi_sensor.so and libmi_vif.so against the vendor's /config/lib/libmi_{sensor,vif}.so:
caplibcalls.c exercises every exported function of both libraries (all 19 in libmi_sensor,
all 16 in libmi_vif — success, MI error, syscall -1, open/close failures, fd table ordering,
VIF 16-bit group refcount and underflow, and callback stubs) with in-process device
interposition, comparing return codes, ioctl commands, wrapper lengths, input payload bytes,
output bytes, and fd lifecycle call by call.

Ours also runs the cases the vendor's cannot take (a NULL pointer, a full descriptor table: each ends the
process there). A case whose answer ours changed on purpose, or that only ours can take, is named in DECIDED
with the text its line must hold: it passes when the two differ and ours holds that text.

Runs on the camera from /tmp without opening /dev/mi_sensor or /dev/mi_vif, without touching
flash or microcamd, and requires no reboot.

usage: caplibcompare.py [--json]     details: $MICROCAM_LOGS/caplibcompare-<date>.log
"""
import argparse, http.server, os, re, shutil, subprocess, sys, tempfile, threading

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
LIBS = os.path.join(REPO, 'libs')
CC = os.environ.get('CC', 'zig cc -target arm-linux-gnueabihf.2.30 -mcpu=cortex_a7')

def zeroed(ids):
    """A check for a getter's line: the payload sent holds zeros past its first `ids` bytes."""
    def check(line):
        m = re.search(r' in=([0-9a-f]*) out=', line)
        return bool(m) and set(m.group(1)[2 * ids:]) <= {'0'}
    return check


def has(*texts):
    return lambda line: all(t in line for t in texts)


ZERO = 'the output sent to the kernel is zeroed (the vendor\'s sends the caller\'s bytes)'
NULL = 'a NULL pointer is answered before anything is sent (the vendor\'s ends the process)'
CASCADE = 'follows from the destroy above: ours did not close the descriptor there, the vendor\'s did'

# case -> (why ours differs, a text ours' line holds or a check of it).
DECIDED = {}
for _call, _ids in (('GetPadInfo', 4), ('GetPlaneInfo', 8), ('GetFps', 4), ('GetAnadecSrcAttr', 8),
                    ('QueryResCount', 4), ('GetRes', 8), ('GetOrien', 4), ('GetPlaneMode', 4)):
    for _how in ('ok', 'err', 'ioctl_-1'):
        DECIDED[f'snr {_call} {_how}'] = (ZERO, zeroed(_ids))
    DECIDED[f'snr {_call} null'] = (NULL, has('a01b2006', 'io=0'))
for _call in ('SetAnadecSrcAttr null', 'GetCurRes null idx', 'GetCurRes null res', 'GetOrien null flip'):
    DECIDED[f'snr {_call}'] = (NULL, has('a01b2006', 'io=0'))
DECIDED['snr GetOrien null mirror'] = (NULL, has('a01b2006', 'io=0'))
for _call in ('CreateDevGroup null', 'CreateDevGroupExt null attr', 'CreateDevGroupExt null ext',
              'GetDevGroupAttr null', 'SetDevAttr null', 'GetDevAttr null', 'GetDevStatus null',
              'SetOutputPortAttr null', 'GetOutputPortAttr null', 'Query null'):
    DECIDED[f'vif {_call}'] = (NULL, has('a0062006', 'io=0'))
for _how in ('ok', 'err', 'ioctl_-1'):
    DECIDED[f'vif GetDevStatus {_how}'] = (ZERO, zeroed(4))
for _call in ('Register', 'Register null', 'UnRegister', 'UnRegister null'):
    DECIDED[f'vif CallBackTask_{_call}'] = ('answers NOT_SUPPORT: no event will come', has('rc=a0062008'))
DECIDED.update({
    'snr InitDev table_full': ('a full descriptor table fails the open, the descriptor closed (the vendor\'s ends the '
                               'process)', has('rc=0000001f', 'open=1', 'close=1')),
    'snr DeInitDev table_full': ('the library is not open after that', has('rc=ffffffff')),
    'snr InitDev above 5': ('a descriptor is recorded above the table\'s top', has('rc=00000000', 'idx=1')),
    'vif EnableDev above the sensor': ('recorded above the sensor\'s', has('rc=00000000', 'idx=2')),
    'snr table, two open': ('the table holds the three descriptors', has('last=2', 'slots=5,101,102')),
    'snr DeInitDev below top': ('a descriptor closed below the top leaves the table', has('rc=00000000', 'close=1')),
    'snr table, the sensor closed': ('its slot is empty, the top stays', has('last=2', 'slots=5,-1,102')),
    'vif DestroyDevGroup closes last': ('the last group closes the descriptor', has('rc=00000000', 'close=1')),
    'snr table, the vif closed': ('the top follows the last slot in use', has('last=0', 'slots=5')),
    'vif DestroyDevGroup err_at_0': ('answers the kernel\'s answer and closes nothing', has('rc=a0062003', 'close=0')),
    'vif DestroyDevGroup ioctl_-1_at_0': ('answers the kernel\'s answer and closes nothing',
                                          has('rc=ffffffff', 'close=0')),
    'vif DestroyDevGroup open_fail': (CASCADE, has('rc=ffffffff')),
    'vif CreateDevGroup ok': (CASCADE, has('rc=00000000', 'open=0')),
    'vif DestroyDevGroup close_fail': ('answers the kernel\'s answer, not close()\'s', has('rc=a0062003', 'close=0')),
    'vif DestroyDevGroup cleanup_close': ('answers the kernel\'s answer and closes nothing',
                                          has('rc=a0062003', 'close=0')),
    'vif DestroyDevGroup in child': ('a child counts from 0: a destroy of the parent\'s group closes nothing',
                                     has('rc=00000000', 'open=1', 'close=0')),
})

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('caplibcompare', a.json)

for lib in ('mi_sensor', 'mi_vif'):
    r = subprocess.run(['make', '-s', '-C', os.path.join(LIBS, lib)], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'caplibcompare: libs/{lib} did not build:\n{r.stderr}')

work = tempfile.mkdtemp(prefix='caplibcompare.', dir=os.environ.get('TMPDIR'))
try:
    bin_path = os.path.join(work, 'caplibcalls')
    cmd = CC.split() + [
        '-O2', '-Wall', '-Wextra', '-rdynamic', '-s',
        '-o', bin_path, os.path.join(HERE, 'caplibcalls.c'), '-ldl',
    ]
    subprocess.run(cmd, check=True)
    shutil.copy2(os.path.join(LIBS, 'mi_sensor', 'libmi_sensor.so'), os.path.join(work, 'libmi_sensor.so'))
    shutil.copy2(os.path.join(LIBS, 'mi_vif', 'libmi_vif.so'), os.path.join(work, 'libmi_vif.so'))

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
            f'mkdir -p /tmp/caplib && cd /tmp/caplib && '
            f'for f in caplibcalls libmi_sensor.so libmi_vif.so; do '
            f'rm -f "$f" && wget -q http://{host}:{port}/"$f"; done && '
            f'chmod +x caplibcalls'
        )
        rc, out = camlib.sh(dl_cmd, 30)
        rep.detail(f'$ {dl_cmd}\n{out}')
        if rc != 0:
            sys.exit(f'caplibcompare: upload failed ({rc}): {out}')

        def run_pair(which, snr_so, vif_so, extra=''):
            rc, out = camlib.sh(f'/tmp/caplib/caplibcalls {snr_so} {vif_so} {extra}', 30)
            rep.detail(f'=== {which} (rc={rc}) ===\n{out}')
            if rc != 0:
                sys.exit(f'caplibcompare: {which} run failed (rc={rc}); details {rep.path}')
            rows, seen = [], {}
            for line in out.splitlines():
                if ': rc=' not in line:
                    continue
                k, v = line.split(': ', 1)
                if not (k.startswith('snr ') or k.startswith('vif ')):
                    continue
                seen[k] = seen.get(k, 0) + 1
                rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
            if not rows:
                sys.exit(f'caplibcompare: {which} produced no test lines; details {rep.path}')
            return rows

        vendor_rows = run_pair('vendor', '/config/lib/libmi_sensor.so', '/config/lib/libmi_vif.so')
        ours_rows = run_pair('ours', '/tmp/caplib/libmi_sensor.so', '/tmp/caplib/libmi_vif.so', 'ours')
    finally:
        srv.shutdown()
        camlib.sh('rm -rf /tmp/caplib', 15)
finally:
    shutil.rmtree(work, ignore_errors=True)

vendor, ours = dict(vendor_rows), dict(ours_rows)
for k, _ in vendor_rows + [r for r in ours_rows if r[0] not in vendor]:
    v, o = vendor.get(k, '(none)'), ours.get(k, '(none)')
    if k in DECIDED:
        why, holds = DECIDED[k]
        ok = v != o and (holds(o) if callable(holds) else holds in o)
        rep.case(k, ok, why if ok else f'decided to differ as «{why}»; vendor «{v}», ours «{o}»')
    else:
        rep.case(k, v == o, '' if v == o else f'vendor «{v}», ours «{o}»')
    if v != o:
        rep.detail(f'{k}\n  vendor: {v}\n  ours:   {o}')

print(f'{rep.fails} failed · {len(vendor)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
