#!/usr/bin/env python3
"""microcam_fbdev.ko against the stock fbdev.ko on the camera:
fbdevcalls.c exercises /dev/fb0 standard ioctls, mmap, all custom 'F' ioctls (layer + hardware
cursor with non-zero framebuffer memory), and this script also checks procfs dump and debug
commands on both modules.

microcamd unloads fbdev at boot, so each module is loaded and unloaded live with insmod/rmmod
beside microcamd (no reboot). At the end fb0 is left hidden and unloaded, restoring the camera's
initial state. Never calls the hardware-cursor ioctl with physical address 0 on the stock module.

usage: fbdevcompare.py [--json]     details: $MICROCAM_LOGS/fbdevcompare-<date>.log
"""
import argparse, http.server, os, shutil, subprocess, sys, tempfile, threading

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fbdump import dump_facts  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
KMODS = os.path.join(REPO, 'kmods')
STAGE = os.environ.get('MICROCAM_STAGE', os.path.join(REPO, 'stage'))
STOCK_KO = '/config/modules/4.9.227/fbdev.ko'
FBDEV_INI = '/config/fbdev.ini'

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('fbdevcompare', a.json)


def sh(cmd, t=30):
    rc, out = camlib.sh(cmd, t)
    rep.detail(f'$ {cmd}\n{out}')
    return rc, out


def loaded_fbdev():
    _, out = sh('lsmod')
    names = {l.split()[0] for l in out.splitlines() if l.strip()}
    if 'microcam_fbdev' in names:
        return 'ours'
    if 'fbdev' in names:
        return 'stock'
    return None


def unload_all():
    sh('rmmod microcam_fbdev 2>/dev/null; rmmod fbdev 2>/dev/null; true')


def load_mod(which):
    unload_all()
    ko = STOCK_KO if which == 'stock' else '/tmp/fbdevcmp/microcam_fbdev.ko'
    rc, out = sh(f'insmod {ko} default_config_path_file="{FBDEV_INI}"')
    if rc != 0 or loaded_fbdev() != which:
        sys.exit(f'fbdevcompare: failed to load {which} module ({rc}): {out}')


def norm_proc(text):
    """The dump's facts (fbdump.py), the media-heap addresses, which differ from load to load, as their place in the
    framebuffer memory."""
    planes, cursor = dump_facts(text)
    base = dict(planes[0]).get('memory', (0,))[0] if planes else 0

    def rel(facts):
        out = []
        for name, v in facts or []:
            if v and name in ('memory', 'gwin', 'buffer'):
                v = tuple(x - base if isinstance(x, int) and x >= base > 0 else x for x in v)
            out.append((name, v))
        return out
    return repr(([rel(f) for f in planes], rel(cursor)))


def run_one(which):
    load_mod(which)
    env = dict(os.environ, TMO='60', RENV='STOCK=1' if which == 'stock' else 'STOCK=0')
    out = subprocess.run(
        [os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, 'fbdevcalls.c')],
        capture_output=True, text=True, env=env,
    ).stdout
    rep.detail(f'=== {which} fbdevcalls ===\n{out}')

    seen, rows = {}, []
    for l in out.splitlines():
        if ': rc=' not in l:
            continue
        k, v = l.split(': ', 1)
        seen[k] = seen.get(k, 0) + 1
        rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))

    # Check procfs dump & debug commands (the MI device file fbdev registers at its first open, where mi_sys puts it)
    rc_p, proc_path = sh('ls -d /proc/mi_modules/mi_fb0 /proc/mi_modules/*/mi_fb0 2>/dev/null | head -n 1')
    proc_path = proc_path.strip()
    if not proc_path:
        sys.exit(f'fbdevcompare: {which} registered no mi_fb0 under /proc/mi_modules')
    rc_d, dump = sh(f'cat {proc_path}')
    rows.append(('proc dump', f'rc={rc_d}'))
    rows.append(('proc dump facts', norm_proc(dump)))
    for label, cmd in [
        ('proc GUI_SHOW off', f'echo GUI_SHOW 0 off > {proc_path}'),
        ('proc GUI_SET_CLRKEY', f'echo GUI_SET_CLRKEY 0 12 34 56 > {proc_path}'),
        ('proc GUI_DISABLE_CLRKEY', f'echo GUI_DISABLE_CLRKEY 0 > {proc_path}'),
        ('proc CURSOR_SHOW off', f'echo CURSOR_SHOW off > {proc_path}'),
        ('proc CURSOR_DUMP', f'rm -f /tmp/CursorData.raw && echo CURSOR_DUMP /tmp > {proc_path} && stat -c %s /tmp/CursorData.raw 2>/dev/null; rm -f /tmp/CursorData.raw'),
    ]:
        rc_c, out_c = sh(cmd)
        rows.append((label, f'rc={rc_c} {out_c.strip()}'))

    return rows


# Build and upload microcam_fbdev.ko to /tmp/fbdevcmp on the camera
if subprocess.run(['sh', os.path.join(KMODS, 'build-ko.sh'), os.path.join(KMODS, 'microcam-fbdev')],
                  capture_output=True).returncode:
    sys.exit('fbdevcompare: microcam-fbdev did not build')

ko_path = os.path.join(STAGE, 'microcam_fbdev.ko')
if not os.path.isfile(ko_path):
    sys.exit(f'fbdevcompare: missing {ko_path}')

start = loaded_fbdev()
tmp = tempfile.mkdtemp(prefix='fbdevcmp.')
try:
    shutil.copy(ko_path, os.path.join(tmp, 'microcam_fbdev.ko'))
    os.chdir(tmp)
    srv = http.server.ThreadingHTTPServer((camlib.HOST, 0), http.server.SimpleHTTPRequestHandler)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    try:
        rc, out = sh(f'mkdir -p /tmp/fbdevcmp && wget -q -O /tmp/fbdevcmp/microcam_fbdev.ko http://{camlib.HOST}:{port}/microcam_fbdev.ko')
        if rc != 0:
            sys.exit(f'fbdevcompare: upload failed ({rc}): {out}')
    finally:
        srv.shutdown()

    got = {}
    for which in ('stock', 'ours'):
        got[which] = run_one(which)
finally:
    unload_all()
    if start:
        load_mod(start)
    sh('rm -rf /tmp/fbdevcmp')
    shutil.rmtree(tmp, ignore_errors=True)

stock, ours = dict(got['stock']), dict(got['ours'])
for k, _ in got['stock'] + [r for r in got['ours'] if r[0] not in stock]:
    s, o = stock.get(k, '(none)'), ours.get(k, '(none)')
    rep.case(k, s == o, '' if s == o else f'stock «{s}», ours «{o}»')
    if s != o:
        rep.detail(f'{k}\n  stock: {s}\n  ours:  {o}')

print(f'{rep.fails} failed · {len(stock)} cases · details {rep.path}')
sys.exit(1 if rep.fails else 0)
