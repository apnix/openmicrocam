#!/usr/bin/env python3
"""Our libmi_venc.so against the vendor's: venclibcalls.c's calls — every export with a wrong device, channel and
pointer, every parameter call set and read back on a JPEG, an H.264 and an H.265 channel, the NAL scan on bytes of its
own, frames encoded and read with GetStream (packs, NAL units, QP, reference types, a CRC of the bytes), the stream,
poll, custom-map and histogram calls' own logic, a device made and destroyed — run on each library over the same kernel
module, one case a call: the same answer on both, or a difference listed below as decided, or FAIL.

usage: venclibcompare.py [--json] [--lib FILE]     details: $MICROCAM_LOGS/venclibcompare-<date>.log
  --lib  our library, built here (default: libs/mi_venc/libmi_venc.so); it runs from the camera's /tmp
The vendor's is the camera's /config/lib/libmi_venc.so. Each run's exit closes /dev/mi_venc, which takes every encoder
channel down, microcamd's too; microcamd builds its own again.
"""
import argparse, os, subprocess, sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..', '..', '..')
VENDOR = '/config/lib/libmi_venc.so'

# The answers of ours that differ from the vendor's on purpose (the user's decisions); a case named here passes when
# the two differ, and fails when they do not.
DECIDED = {
    'JPEG SetH264Trans': 'the call reaches the device named, not device 0 (libmi_venc 3)',
    'JPEG SetH265Trans #2': 'the call reaches the device named, not device 0 (libmi_venc 3)',
    'JPEG enc ApplyCustomMap': 'the call reaches the device named, not device 0 (libmi_venc 3)',
    'H264 GetH265InterPred': 'the kernel\'s answer is copied to the caller (libmi_venc 2)',
    'H265 GetH265InterPred': 'the kernel\'s answer is copied to the caller (libmi_venc 2)',
    'H264 enc GetStream second record refused': 'the records the call took go back, and the stream is not held (libmi_venc 5)',
    'H264 enc ReleaseStream after the refusal': 'nothing is held after the refusal (libmi_venc 5)',
    'H265 enc GetStream second record refused': 'the records the call took go back, and the stream is not held (libmi_venc 5)',
    'H265 enc ReleaseStream after the refusal': 'nothing is held after the refusal (libmi_venc 5)',
    'DestroyDev 1 again': 'the kernel\'s answer, not the descriptor\'s close (libmi_venc 4)',
    'DestroyDev 1 third': 'the kernel\'s answer, not the descriptor\'s close (libmi_venc 4)',
    'DestroyDev 9 never made': 'the kernel\'s answer, not the descriptor\'s close (libmi_venc 4)',
}

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
ap.add_argument('--lib', default=os.path.join(ROOT, 'libs', 'mi_venc', 'libmi_venc.so'))
a = ap.parse_args()
rep = camlib.Report('venclibcompare', a.json)


def calls(lib, put=None):
    """venclibcalls' lines on `lib` as (call, answer), numbered where a call repeats."""
    env = dict(os.environ, TMO='180', LDLIBS=os.path.join(os.environ['MICROCAM_SYSROOT'], 'rootfs/lib/libdl.so.2'))
    if put:
        env['PUT'] = put
    out = subprocess.run([os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, 'venclibcalls.c'), lib],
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


got = {'vendor': calls(VENDOR), 'ours': calls('/tmp/' + os.path.basename(a.lib), a.lib)}
vendor, ours = dict(got['vendor']), dict(got['ours'])
if not vendor or not ours:
    sys.exit(f'venclibcompare: a run gave no lines (vendor {len(vendor)}, ours {len(ours)}); details {rep.path}')
for k, _ in got['vendor'] + [r for r in got['ours'] if r[0] not in vendor]:
    v, o = vendor.get(k, '(none)'), ours.get(k, '(none)')
    if k in DECIDED:
        rep.case(k, v != o, DECIDED[k] if v != o else 'the decided difference is not there')
    else:
        rep.case(k, v == o, '' if v == o else f'vendor «{v}», ours «{o}»')
    if v != o:
        rep.detail(f'{k}\n  vendor: {v}\n  ours:   {o}')
print(f'{rep.fails} failed · {len(vendor)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
