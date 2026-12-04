#!/usr/bin/env python3
"""microcam_panel.ko and microcam_mipitx.ko against the stock mi_panel.ko and mi_mipitx.ko:
panelcalls.c exercises every /dev/mi_panel ioctl and procfs command across TTL, MIPI_DSI, MCU,
BT656, BT1120, missing-record and unknown interface types; mipitxcalls.c exercises every
/dev/mi_mipitx ioctl, refcounted open/close, default and custom lane-swap maps, timing config,
procfs view/command, and one frame sent (on ours). A difference decided with the user is named in
DECIDED: its case passes when ours gives the answer named there and the stock module another.

Neither module is held by microcamd or any other module, so each pair is swapped live with
rmmod/insmod beside the running microcamd. A panel Init programs the display's timing generator,
the one HDMI runs on, and leaves the picture noisier until a reboot: the camera is rebooted after the
run, back onto the modules it had (the USB stream freed and given back through the stream hooks).

usage: panelcompare.py [--json]     details: $MICROCAM_LOGS/panelcompare-<date>.log
"""
import argparse, http.server, os, shutil, subprocess, sys, tempfile, threading, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
KMODS = os.path.join(REPO, 'kmods')
STAGE = os.environ.get('MICROCAM_STAGE', os.path.join(REPO, 'stage'))
STOCK_MODS = '/config/modules/4.9.227'
CAM = os.path.join(HERE, '..', 'cam')

# Calls not made on the stock modules because they crash or leak on them; ours must answer as named.
UNSAFE = {
    'ioctl nr 0x0f': ('rc=fffffffb', 'stock mi_panel calls a NULL handler slot'),
    'Init without payload': ('rc=0000001f', 'stock mi_panel dereferences a NULL payload'),
    'Create without payload': ('rc=a01e2006', 'stock mi_mipitx dereferences a NULL payload'),
    'close unstarted then recreate': ('rc=00000000', 'stock mi_mipitx leaks mhal instance on unstarted close'),
    'frame out': ('rc=00000000 isr=1', 'stock mi_mipitx hands mhal the MI pixel format: mhal divides by zero'),
    'Init DSI, its clock off': ('rc=0000001f', 'stock mi_panel writes the DSI controller with its clock gated: the '
                                'camera resets'),
}

# The decided differences : ours' answer.
DECIDED = {
    'GetTiming': ('rc=00000000 1,2,3,4,5,6,7,8,9', 'reads the timing set back (the stock module programs zeros)'),
    'Destroy unstarted': ('rc=00000000', 'a channel never started can be destroyed'),
    'GetAttr YUYV swap': ('rc=00000000 w=1920 h=1080 fmt=0 lanes=4 dl=2 dclk=400000000 swap=0,1,3,4,2',
                          'the lane map in the order CreateChannel took it'),
    'GetAttr RAW8 swap': ('rc=00000000 w=640 h=480 fmt=20 lanes=2 dl=0 dclk=200000000 swap=1,2,3,4,0',
                          'the lane map in the order CreateChannel took it'),
}

# mi_panel's decided differences: (the stock answer, ours, why);
# a GetPanelParam's stock line with dclk=0 is ours with the record's clock in MHz (51 MHz TTL, 54 MHz MCU)
WHY_PARAM = 'GetPanelParam answers the panel clock in MHz, GetTotalNum the panels made'
PNL_DECIDED = {
    'GetTotalNum': ('rc=0000001f', 'rc=00000000 n=0'),
    'GetTotalNum TTL': ('rc=0000001f', 'rc=00000000 n=1'),
    'GetPanelParam TTL': 51, 'GetPanelParam TTL after': 51, 'GetPanelParam MCU': 54, 'GetPanelParam intf99': 51,
}


def pnl_decided(name, s):
    want = PNL_DECIDED[name]
    if isinstance(want, int):
        return (s, s.replace(' dclk=0', f' dclk={want}')) if s.endswith(' dclk=0') else (None, None)
    return want


ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('panelcompare', a.json)


def sh(cmd, t=30):
    rc, out = camlib.sh(cmd, t)
    rep.detail(f'$ {cmd}\n{out}')
    return rc, out


def reboot():
    sh('sync; (sleep 1; reboot) >/dev/null 2>&1 & true')
    time.sleep(8)
    for what, secs in (('up', 150), ('microcamd', 90)):
        if subprocess.run([CAM, 'wait', what, str(secs)], capture_output=True).returncode:
            sys.exit(f'panelcompare: the camera did not come back ({what})')


def loaded_mods():
    _, out = sh('lsmod')
    return {l.split()[0] for l in out.splitlines() if l.strip()}


def swap_to(which):
    if which == 'stock':
        cmd = (
            f'rmmod microcam_panel 2>/dev/null; rmmod microcam_mipitx 2>/dev/null; '
            f'lsmod | grep -q "^mi_panel " || insmod {STOCK_MODS}/mi_panel.ko; '
            f'lsmod | grep -q "^mi_mipitx " || insmod {STOCK_MODS}/mi_mipitx.ko'
        )
        want = {'mi_panel', 'mi_mipitx'}
    else:
        cmd = (
            'rmmod mi_panel 2>/dev/null; rmmod mi_mipitx 2>/dev/null; '
            'lsmod | grep -q "^microcam_panel " || insmod /tmp/panelcmp/microcam_panel.ko; '
            'lsmod | grep -q "^microcam_mipitx " || insmod /tmp/panelcmp/microcam_mipitx.ko'
        )
        want = {'microcam_panel', 'microcam_mipitx'}
    rc, out = sh(cmd, 30)
    if rc != 0 or not (want <= loaded_mods()):
        sys.exit(f'panelcompare: failed to load {which} modules ({rc}): {out}')


def run_tester(tester, which):
    env = dict(os.environ, TMO='60', RENV='STOCK=1' if which == 'stock' else 'STOCK=0')
    out = subprocess.run(
        [os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, tester)],
        capture_output=True, text=True, env=env,
    ).stdout
    rep.detail(f'=== {which} {tester} ===\n{out}')
    return out


def collect(which):
    seen, rows = {}, []
    for pre, tester in (('pnl ', 'panelcalls.c'), ('mtx ', 'mipitxcalls.c')):
        lines = [l for l in run_tester(tester, which).splitlines() if ': rc=' in l]
        if not lines:
            sys.exit(f'panelcompare: {tester} produced no lines on {which} (details {rep.path})')
        for l in lines:
            k, v = l.split(': ', 1)
            k = pre + k
            seen[k] = seen.get(k, 0) + 1
            rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
    return rows


for d in ('microcam-panel', 'microcam-mipitx'):
    r = subprocess.run(['sh', os.path.join(KMODS, 'build-ko.sh'), os.path.join(KMODS, d)],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'panelcompare: {d} did not build:\n{r.stdout}\n{r.stderr}')

work = tempfile.mkdtemp(prefix='panelcompare.', dir=os.environ.get('TMPDIR'))
released = camlib.stream_release()
try:
    shutil.copy2(os.path.join(STAGE, 'microcam_panel.ko'), os.path.join(work, 'microcam_panel.ko'))
    shutil.copy2(os.path.join(STAGE, 'microcam_mipitx.ko'), os.path.join(work, 'microcam_mipitx.ko'))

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
        rc, out = sh(
            f'mkdir -p /tmp/panelcmp && cd /tmp/panelcmp && '
            f'for f in microcam_panel.ko microcam_mipitx.ko; do '
            f'rm -f "$f" && wget -q http://{host}:{port}/"$f"; done', 30)
        if rc != 0:
            sys.exit(f'panelcompare: upload failed ({rc}): {out}')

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

stock_map, ours_map = dict(got['stock']), dict(got['ours'])
for k, _ in got['stock'] + [r for r in got['ours'] if r[0] not in stock_map]:
    s, o = stock_map.get(k, '(none)'), ours_map.get(k, '(none)')
    name = k.split(' ', 1)[1].split(' #')[0]
    if name in UNSAFE:
        want, why = UNSAFE[name]
        rep.case(k, o == want, f'not made on stock: {why}' + ('' if o == want else f'; ours «{o}»'))
    elif k.startswith('pnl ') and name in PNL_DECIDED:
        want_s, want_o = pnl_decided(name, s)
        ok = (s, o) == (want_s, want_o)
        rep.case(k, ok, WHY_PARAM if ok else f'decided «{WHY_PARAM}»: stock «{s}», ours «{o}»')
    elif k.startswith('mtx ') and name in DECIDED:
        want, why = DECIDED[name]
        ok = o == want and s != o
        rep.case(k, ok, why if ok else f'decided «{why}»: stock «{s}», ours «{o}»')
    else:
        rep.case(k, s == o, '' if s == o else f'stock «{s}», ours «{o}»')
    if s != o:
        rep.detail(f'{k}\n  stock: {s}\n  ours:  {o}')

print(f'{rep.fails} failed · {len(stock_map)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
