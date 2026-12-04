#!/usr/bin/env python3
"""microcam_sensor.ko and microcam_vif.ko against the stock mi_sensor.ko and mi_vif.ko: vifcalls.c's calls — every
/dev/mi_sensor and /dev/mi_vif ioctl with good and wrong arguments and a few device-file commands, first beside microcamd
on its pad and VIF device, then with microcamd stopped: the pad brought up, a VIF group and device set up around it and
its frames taken from DRAM — and both device files' views after each, run on each pair of modules, one case a call:
the same answer on both, or a difference listed below as decided, or FAIL. The views are compared without the counters
that run on (mi_sys's tables in the VIF view only by their words). The cases the stock modules would hang or stop the
kernel in run on ours alone (vifcalls OURS=1, viffaults.ko), each checked against what the decision asks.

usage: vifcompare.py [--json]     details: $MICROCAM_LOGS/vifcompare-<date>.log
Ours are the camera's /customer/microcam/microcam_sensor.ko and microcam_vif.ko, which the boot hook loads in place of the
stock ones. Nothing stands on them that could be unloaded live — microcamd's whole capture does — so the camera is
rebooted onto each pair (sensor.stock and vif.stock for the stock pair), and once more at the end. The phase without microcamd runs on the camera by itself (no USB network
without microcamd) and ends in a forced reboot: its DRAM frames are never taken down (vifcalls.c).
"""
import argparse, os, re, subprocess, sys, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
CAM = os.path.join(HERE, '..', 'cam')
OURS = ('/customer/microcam/microcam_sensor.ko', '/customer/microcam/microcam_vif.ko')
FAST = '/customer/fast'
SWITCHES = ('sensor', 'vif')
VIEWS = ('/proc/mi_modules/mi_sensor/mi_sensor0', '/proc/mi_modules/mi_vif/mi_vif0')

# The answers of ours that differ from the stock modules' on purpose (the user's decisions, 2026-11-22): a case named here
# passes when ours gives the answer named, and the stock module another.
NOT_SUPPORT = (lambda o, ours: o == 'rc=a0062008', 'the callback ioctls refused: kernel code only')
DECIDED = {
    'live CustFunction pad 4': (lambda o, ours: o == 'rc=a01b201f',
                                'a call the driver refuses answered FAILED'),
    'live GetOutputPortAttr 0 0 after': (lambda o, ours: o == ours.get('live GetOutputPortAttr 0 0'),
                                         'the format set, not the refused 0x99'),
}
for n in ('Register mode 1', 'Register irq 5', 'UnRegister absent', 'UnRegister mode 1', 'UnRegister irq 3'):
    DECIDED['live CallBackTask_' + n] = NOT_SUPPORT
# The same answer on both, and this one.
BOTH = {'live kernel callback dev 0': 'rc=00000000 register 00000000 unregister 00000000 frame starts counted'}
# The cases made on ours alone: the answer ours must give.
OK = 'rc=00000000'
OURS_ONLY = {
    'ours ptsth inside log': 'rc=00000000 silent',
    'ours ptsth below log': 'rc=00000000 warned',
    'ours ptsth above log': 'rc=00000000 warned',
    'ours ptsth off log': 'rc=00000000 silent',
    'ours stitched device 12': "rc=00000000 start on_start fifo on_fifo_full, its device's frame starts +1",
    'ours hang port DisableOutputPort 0 0': 'rc=00000000 ended in time',
    'ours hang dev DisableDev 0': 'rc=00000000 ended in time',
    'ours hang close': 'rc=00000000 ended in time',
    'ours EnableDev 0 no group': 'rc=a0062081',
    'ours DisableDev 0 no group': 'rc=a0062081',
}
for n in ('inside', 'below', 'above', 'off'):
    OURS_ONLY[f'ours ptsth {n}'] = 'rc=00000000 write 0'
for n in ('CreateDevGroup 2 stitched 2 3', 'SetDevAttr 8', 'EnableDev 8', 'DisableDev 8', 'DestroyDevGroup 2',
          'hang port sensor off', 'hang dev sensor off', 'hang dev EnableDev 0', 'hang close sensor off', 'reopen',
          'CreateDevGroup 0', 'SetDevAttr 0', 'EnableDev 0'):
    OURS_ONLY['ours ' + n] = OK
for t in ('port', 'dev', 'close'):
    for n in ('SetOutputPortAttr 0 0', 'SetChnOutputPortDepth', 'EnableOutputPort 0 0', 'sensor on'):
        OURS_ONLY[f'ours hang {t} {n}'] = OK
    OURS_ONLY[f'ours hang {t} frames'] = None  # as the own phase's first frames

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('vifcompare', a.json)


def sh(cmd, t=30):
    rc, out = camlib.sh(cmd, t)
    rep.detail(f'$ {cmd}\n{out}')
    return rc, out


def loaded():
    """'ours', 'stock', or None for a mix or neither."""
    _, out = sh('lsmod')
    names = {l.split()[0] for l in out.splitlines() if l.strip()}
    if {'microcam_sensor', 'microcam_vif'} <= names:
        return 'ours'
    if {'mi_sensor', 'mi_vif'} <= names:
        return 'stock'
    return None


def reboot():
    sh('sync; (sleep 1; reboot) >/dev/null 2>&1 & true')
    back()


def back():
    time.sleep(8)
    for what, secs in (('up', 150), ('microcamd', 90)):
        if subprocess.run([CAM, 'wait', what, str(secs)], capture_output=True).returncode:
            sys.exit(f'vifcompare: the camera did not come back ({what})')


def reboot_onto(which):
    sh(' '.join(['rm -f' if which == 'ours' else 'touch'] + [f'{FAST}/{s}.stock' for s in SWITCHES]))
    reboot()
    if loaded() != which:
        sys.exit(f'vifcompare: the {which} modules did not load')


# the VIF view's rows of counters that run on, kept to what stays: device rows to their device, input window, format and
# field; output-port rows to their device, port, windows, format and rate; ring rows to their device, port and sizes
DEV_ROW = re.compile(r'^\s*(\d+)\s+\d+\((.*?)\)\s*(\S+)\s+(\d+)\s')
PORT_ROW = re.compile(r'^\s*(\d+)\s+(\d+)\((.*?)\)\((.*?)\)\s*(\S+)\s+(\d+)\s')
RING_ROW = re.compile(r'^\s*(\d+)\s+(\d+) (\(.*?\)) (\(.*?\)) (\(.*?\))')


def steady(line):
    for rx in (RING_ROW, PORT_ROW, DEV_ROW):
        m = rx.match(line)
        if m:
            return ' '.join(m.groups())
    return line.strip()


def view_rows(phase, text):
    """both views as (name, line) rows, the VIF's counters taken out; `text` holds each after a line «VIEW <file>»"""
    rows, name, i, vif, sys_part = [], None, 0, False, False
    for l in text.splitlines():
        if l.startswith('VIEW '):
            name, i, vif = f'{phase} view {os.path.basename(l[5:])}', 0, l.endswith('mi_vif0')
            sys_part = vif
        elif name and l.strip():
            sys_part = sys_part and 'dump Group Attr' not in l
            # mi_sys's own tables, ahead of the module's, count and time since the boot: their numbers masked
            rows.append((f'{name} {i:02d}', ' '.join(re.sub(r'/ +', '/', re.sub(r'\d+', '#', l)).split()) if sys_part
                         else steady(l) if vif else l.rstrip()))
            i += 1
    return rows


def views_now():
    return '\n'.join(f'VIEW {v}\n' + sh(f'timeout -t 8 cat {v}', 15)[1] for v in VIEWS)


FAULTS = os.path.join(camlib.hostconf.get('MICROCAM_STAGE'), 'viffaults.ko')


def run_live():
    env = dict(os.environ, TMO='120', RENV='PHASE=live', PUT=FAULTS)
    out = subprocess.run([os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, 'vifcalls.c')],
                         capture_output=True, text=True, env=env).stdout
    rep.detail(out)
    return out


# Stopping microcamd closes /dev/video0, and the UVC gadget then takes the whole USB device off the host, the network too;
# its watchdog disarm does not stop the timer either (the driver is nowayout). So the own phase runs on the camera by
# itself, the watchdog fed meanwhile: its lines and the views into a small file on flash, then a forced reboot (the DRAM
# frames are never taken down); the file is read and removed once the camera is back.
OWN = '/customer/vifcalls-own.txt'
# the watchdog is fed for two minutes at most: a phase stuck in the kernel still ends in a reset
OWN_SCRIPT = lambda ours: ('(trap "" HUP; kill $(pidof microcamd); i=0; while pidof microcamd >/dev/null && [ $i -lt 40 ]; do '
              'usleep 500000; i=$((i+1)); done; '
              '(exec 3>/dev/watchdog0; i=0; while [ $i -lt 120 ]; do echo x >&3; sleep 1; i=$((i+1)); done) & '
              'cd /tmp && PHASE=own OURS=' + str(int(ours)) + ' ./vifcalls > ' + OWN + ' 2>&1; ' +
              '; '.join(f'echo VIEW {v} >> {OWN}; timeout -t 8 cat {v} >> {OWN}' for v in VIEWS) +
              '; sync; reboot -f) </dev/null >/dev/null 2>&1 & true')


def run_own(ours):
    if sh(f'rm -f {OWN}; [ -x /tmp/vifcalls ]')[0]:
        sys.exit('vifcompare: vifcalls is not in the camera\'s /tmp')
    sh(OWN_SCRIPT(ours), 10)
    back()
    out = sh(f'cat {OWN}; rm -f {OWN}', 30)[1]
    rep.detail(out)
    return out


def calls(which):
    """vifcalls' lines beside microcamd, then with it stopped, each phase followed by the views"""
    seen, rows = {}, []

    def add(k, v):
        seen[k] = seen.get(k, 0) + 1
        rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))

    for phase in ('live', 'own'):
        out = run_live() + '\n' + views_now() if phase == 'live' else run_own(which == 'ours')
        lines = [l for l in out.splitlines() if ': rc=' in l]
        if not lines:
            sys.exit(f'vifcompare: vifcalls {phase} gave no calls on the {which} modules (details {rep.path})')
        if phase == 'own' and 'END' not in out.splitlines():
            sys.exit(f'vifcompare: vifcalls own did not end on the {which} modules (details {rep.path})')
        for l in lines:
            add(*l.split(': ', 1))
        for k, v in view_rows(phase, out):
            add(k, v)
    return rows


if subprocess.run(['sh', os.path.join(HERE, '..', '..', '..', 'kmods', 'build-ko.sh'), os.path.join(HERE, 'viffaults')],
                  capture_output=True).returncode:
    sys.exit('vifcompare: viffaults did not build')
if sh(f'[ -f {OURS[0]} ] && [ -f {OURS[1]} ] && grep -q microcam_mi /customer/microcam/boot-hook.sh')[0]:
    sys.exit(f'vifcompare: {" or ".join(OURS)} or a boot hook that loads it is not on the camera')
start = loaded()
order = ['stock', 'ours'] if start != 'ours' else ['ours', 'stock']
got = {}
try:
    for which in order:
        if loaded() != which:
            reboot_onto(which)
        got[which] = calls(which)
finally:  # a run that stopped before its reboot leaves no stock boot behind
    sh(' '.join(['rm -f'] + [f'{FAST}/{s}.stock' for s in SWITCHES]) + '; sync')
reboot()

stock, ours = dict(got['stock']), dict(got['ours'])
for k, _ in got['stock'] + [r for r in got['ours'] if r[0] not in stock and r[0] not in OURS_ONLY]:
    s, o = stock.get(k, '(none)'), ours.get(k, '(none)')
    if k in DECIDED:
        ok, why = DECIDED[k]
        good = s != o and ok(o, ours)
        rep.case(k, good, why if good else f'stock «{s}», ours «{o}»: {why}')
    elif k in BOTH:
        rep.case(k, s == o == BOTH[k], '' if s == o == BOTH[k] else f'stock «{s}», ours «{o}»')
    else:
        rep.case(k, s == o, '' if s == o else f'stock «{s}», ours «{o}»')
    if s != o or k in DECIDED:
        rep.detail(f'{k}\n  stock: {s}\n  ours:  {o}')
for k, want in OURS_ONLY.items():
    o = ours.get(k, '(none)')
    want = ours.get('own frames') if want is None else want
    rep.case(k, o == want, '' if o == want else f'ours «{o}», wanted «{want}»')
    rep.detail(f'{k}\n  ours:  {o}')
print(f'{rep.fails} failed · {len(stock)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
