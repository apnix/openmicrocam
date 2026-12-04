#!/usr/bin/env python3
"""microcam_venc.ko against the stock mi_venc.ko: venccalls.c's calls — every /dev/mi_venc ioctl with good and wrong
arguments on a JPEG, an H.264 and an H.265 channel, and the frames they encode from pictures handed in (sizes, flags,
reference types, a CRC of the bytes), and the start of a channel bound from SCL in a ring that does not fit — run on
each module, one case a call: the same answer on both, or a difference listed below as decided, or FAIL; a call that
breaks the stock module is made on ours alone.

usage: venccompare.py [--json]     details: $MICROCAM_LOGS/venccompare-<date>.log
Ours is the camera's /customer/microcam/microcam_venc.ko, which the boot hook loads in place of the stock one. Each
module runs on a fresh boot (venc.stock for the stock one): venccalls' exit takes every encoder
channel down, microcamd's too, which builds its own again. The camera is rebooted at the end onto the module it started
with.
"""
import argparse, os, subprocess, sys, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
CAM = os.path.join(HERE, '..', 'cam')
OURS = '/customer/microcam/microcam_venc.ko'

# The answers of ours that differ from the stock module's on purpose (the user's decisions); a case named here passes
# when the two differ, and fails when they do not.
DECIDED = {
    'H264 SetRoiCfg one aligned': 'an enabled region with a misaligned member is refused',
    'H265 SetRoiCfg one aligned': 'an enabled region with a misaligned member is refused',
    'H265 enc SetRoiCfg one aligned started': 'refused before mhal, which the stock module sends it to',
    'H265 enc StartRecvPic after the refused region': 'no refused region sent again at the start',
    'H264 enc GetPollData again': 'the poll id on every call',
    'H264 enc GetChnAttr other channel during it': 'a GetHeadRecord\'s wait holds up only its channel',
    'H264 ring StartRecvPic ring not fitting': 'ILLEGAL_PARAM, not 0 with the channel unstarted',
    'H264 ring StartRecvPic no input mode': 'NOT_CONFIG, not 0 with the channel unstarted',
}

# Calls not made on the stock module because they break it (venccalls.c UNSAFE): ours must answer as named.
UNSAFE = {
    'InitDev dev 10': ('rc=a0022001', 'the stock mi_venc takes a device id past 9 and writes past its device records'),
    'CreateChn no payload': ('rc=a0022006', 'the stock handler reads address 0'),
    'H264 enc poll fd after another\'s release': ('rc=00000000 readable', 'the stock object goes with the first fd\'s release'),
    'H264 enc RingPool_GetRingPoolInfo freed ring': ('rc=a0022003', 'mi_sys stops the kernel on a freed ring'),
    'H264 enc RingPool_GetHeadRecord freed ring': ('rc=a0022003', 'mi_sys stops the kernel on a freed ring'),
    'H264 enc RingPool_ReleaseHeadRecord freed ring': ('rc=a0022003', 'mi_sys stops the kernel on a freed ring'),
    'H264 ring StartRecvPic mode 3': ('rc=a0022003', 'the stock module\'s refused first start freed the channel\'s memory'),
    'H264 ring StartRecvPic mode right': ('rc=00000000', 'the stock module\'s refused first start freed the channel\'s memory'),
    'H264 ring StopRecvPic': ('rc=00000000', 'after the start above'),
}

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('venccompare', a.json)


def sh(cmd, t=30):
    rc, out = camlib.sh(cmd, t)
    rep.detail(f'$ {cmd}\n{out}')
    return rc, out


def loaded():
    """'ours', 'stock' or None."""
    _, out = sh('lsmod')
    names = [l.split()[0] for l in out.splitlines() if l.strip()]
    return 'ours' if 'microcam_venc' in names else 'stock' if 'mi_venc' in names else None


def reboot():
    sh('sync; (sleep 1; reboot) >/dev/null 2>&1 & true')
    time.sleep(8)
    for what, secs in (('up', 150), ('microcamd', 90)):
        if subprocess.run([CAM, 'wait', what, str(secs)], capture_output=True).returncode:
            sys.exit(f'venccompare: the camera did not come back ({what})')


def reboot_onto(which):
    sh('rm -f /customer/fast/venc.stock' if which == 'ours' else 'touch /customer/fast/venc.stock')
    reboot()


def calls(which):
    """venccalls' lines as (call, answer), numbered where a call repeats."""
    env = dict(os.environ, TMO='120', RENV='STOCK=1' if which == 'stock' else 'STOCK=0')
    out = subprocess.run([os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, 'venccalls.c')],
                         capture_output=True, text=True, env=env).stdout
    rep.detail(out)
    seen, rows = {}, []
    for l in out.splitlines():
        if ': rc=' not in l:
            continue
        k, v = l.split(': ', 1)
        seen[k] = seen.get(k, 0) + 1
        rows.append((k if seen[k] == 1 else f'{k} #{seen[k]}', v))
    return rows


if sh(f'[ -f {OURS} ] && grep -q microcam_mi /customer/microcam/boot-hook.sh')[0]:
    sys.exit(f'venccompare: {OURS} or a boot hook that loads it is not on the camera')
start = loaded()
order = ['stock', 'ours'] if start != 'ours' else ['ours', 'stock']
got = {}
for which in order:
    reboot_onto(which)
    if loaded() != which:
        sys.exit(f'venccompare: the {which} module did not load')
    got[which] = calls(which)
reboot_onto(start or 'ours')

stock, ours = dict(got['stock']), dict(got['ours'])
for k, _ in got['stock'] + [r for r in got['ours'] if r[0] not in stock]:
    s, o = stock.get(k, '(none)'), ours.get(k, '(none)')
    if k.split(' #')[0] in UNSAFE:
        want, why = UNSAFE[k.split(' #')[0]]
        rep.case(k, o == want, f'not made on the stock module: {why}' + ('' if o == want else f'; ours «{o}»'))
    elif k in DECIDED:
        rep.case(k, s != o, DECIDED[k] if s != o else 'the decided difference is not there')
    else:
        rep.case(k, s == o, '' if s == o else f'stock «{s}», ours «{o}»')
    if s != o or k in DECIDED:
        rep.detail(f'{k}\n  stock: {s}\n  ours:  {o}')
print(f'{rep.fails} failed · {len(stock)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
