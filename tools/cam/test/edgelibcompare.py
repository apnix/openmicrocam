#!/usr/bin/env python3
"""Our libmi_jpd, libmi_gfx and libmi_vdec against the vendor's in /config/lib: jpdlib.c, gfxlib.c and vdeclib.c run
the same calls on both builds in one process on the camera (libpair.h) and compare, call by call, the answer, what came
back to the caller and every ioctl sent. Ours are built here and run from /tmp; nothing on the flash changes.
The testers' channels sit beside microcamd's. The JPD tester's exit takes the decoder from microcamd (any close of
/dev/mi_jpd does), and when no other process has /dev/mi_vdec open, the VDEC tester's exit takes that device down and
the Wave5 core under the encoder with it: the camera is rebooted after those runs.

A difference the user decided is listed in DECIDED: its case passes when the two differ and fails when they do not.
The decided answers the vendor's library cannot give (a NULL pointer it ends the process on, a full staging buffer it
stops the caller for) are lines of ours alone, «decided <call>: ok», each judged on that.

usage: edgelibcompare.py [--json] [jpd|gfx|vdec …]     details: $MICROCAM_LOGS/edgelibcompare-<date>.log
"""
import argparse, os, subprocess, sys, tempfile, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
CTESTER = os.path.join(HERE, '..', 'ctester.sh')

# The decided differences (the user, 2026-11-22), by case «<lib> <call>»: what ours does that the vendor's does not.
DECIDED = {
    'jpd GetStreamBuf BUF_FULL with no wait is held back 30 ms (1) or not (0)':
        'the answer BUF_FULL is not held back by 30 ms (libmi_jpd 3)',
    'jpd DestroyChn again': 'the ring\'s mapping is forgotten at the first DestroyChn, not unmapped again (libmi_jpd 2)',
    'gfx BitBlit opt NULL': 'a blit with no options clips to its destination rectangle: the kernel takes it (libmi_gfx 1)',
    'vdec find h264 idr': 'a slice that is not the first of its picture starts no frame (libmi_vdec 4)',
    'vdec find h264 sei skipped': 'a slice that is not the first of its picture starts no frame (libmi_vdec 4)',
    'vdec find h264 not on start': 'a slice that is not the first of its picture starts no frame (libmi_vdec 4)',
    'vdec find h264 code at len-6': 'the first-slice mark is read, so the start code needs six bytes after it (libmi_vdec 4)',
    'vdec find h264 len 0': 'only the given bytes are read (libmi_vdec 3)',
    'vdec find h264 second slice': 'a slice that is not the first of its picture starts no frame (libmi_vdec 4)',
    'vdec find h264 second slice then sps': 'a slice that is not the first of its picture starts no frame (libmi_vdec 4)',
    'vdec find h265 trail_r': 'a slice that is not the first of its picture starts no frame (libmi_vdec 4)',
    'vdec find h265 idr_w_radl': 'a slice that is not the first of its picture starts no frame (libmi_vdec 4)',
    'vdec find h265 cra first slice': 'the first slice of any picture starts a frame (libmi_vdec 4)',
    'vdec find h265 trail_n second slice': 'a slice that is not the first of its picture starts no frame (libmi_vdec 4)',
    'vdec find h265 trail_r second slice': 'a slice that is not the first of its picture starts no frame (libmi_vdec 4)',
    'vdec SendStream h264 pictures of two slices': 'a picture of two slices is one frame (libmi_vdec 4)',
    'vdec SendStream h265 pictures of several kinds': 'the first slice of each picture starts a frame, of any slice type (libmi_vdec 4)',
    'vdec SendStream without end of stream': 'no frame carries the end of stream the piece does not have (libmi_vdec 5)',
    'vdec SendStream with end of stream': 'the end of stream goes on the last frame only, the tail sent (libmi_vdec 5)',
    'vdec SendStream kernel refuses': 'the kernel\'s refusal of a frame is answered (libmi_vdec 2)',
    'vdec SendStream the same piece again': 'the same piece sent again goes on after what the call took (libmi_vdec 2)',
    'vdec SendStream h265 on the channel made again': 'a channel made again takes the codec it is made with (libmi_vdec 6)',
    'vdec DestroyDev not inited': 'the kernel\'s answer is the answer (libmi_vdec 7)',
}

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
ap.add_argument('libs', nargs='*', default=['jpd', 'gfx', 'vdec'], choices=['jpd', 'gfx', 'vdec'])
a = ap.parse_args()
rep = camlib.Report('edgelibcompare', a.json)
work = tempfile.mkdtemp(prefix='edgelib.', dir=os.environ.get('TMPDIR'))


def media(lib):
    """The picture or stream the tester decodes, made here: (path, the tester's argument)."""
    if lib == 'jpd':
        path, args = os.path.join(work, 'pic.jpg'), ['-frames:v', '1', '-pix_fmt', 'yuvj420p', '-q:v', '3']
    elif lib == 'vdec':
        path, args = os.path.join(work, 'clip.h264'), ['-frames:v', '30', '-pix_fmt', 'yuv420p', '-c:v', 'libx264',
                                                       '-profile:v', 'baseline', '-g', '10', '-f', 'h264']
    else:
        return None
    subprocess.run(['ffmpeg', '-loglevel', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc=size=320x240:rate=30', *args,
                    path], check=True)
    return path


def holders(lib):
    _, out = camlib.sh(f'for p in /proc/[0-9]*; do ls -l $p/fd 2>/dev/null | grep -q /dev/mi_{lib} && echo ${{p#/proc/}}; '
                       'done; true', 20)
    return out.split()


for lib in a.libs:
    if subprocess.run(['make', '-s', '-C', os.path.join(REPO, 'libs', f'mi_{lib}')], capture_output=True).returncode:
        sys.exit(f'edgelibcompare: libs/mi_{lib} did not build')
    reboot = lib == 'jpd' or (lib == 'vdec' and not holders(lib))
    ours = os.path.join(REPO, 'libs', f'mi_{lib}', f'libmi_{lib}.so')
    m = media(lib)
    env = dict(os.environ, TMO='120', PUT=' '.join(p for p in (ours, m) if p),
               LDLIBS=os.path.join(camlib.hostconf.get('MICROCAM_SYSROOT'), 'rootfs', 'lib', 'libdl.so.2'))
    args = [f'/config/lib/libmi_{lib}.so', f'/tmp/libmi_{lib}.so'] + ([f'/tmp/{os.path.basename(m)}'] if m else [])
    out = subprocess.run([CTESTER, os.path.join(HERE, f'{lib}lib.c'), *args], capture_output=True, text=True,
                         env=env).stdout
    rep.detail(f'=== {lib}\n{out}')
    if reboot:
        camlib.sh('sync; (sleep 1; reboot) >/dev/null 2>&1 & true', 10)
        time.sleep(8)
        for what, secs in (('up', 150), ('microcamd', 90)):
            if subprocess.run([os.path.join(HERE, '..', 'cam'), 'wait', what, str(secs)], capture_output=True).returncode:
                sys.exit(f'edgelibcompare: the camera did not come back ({what})')
    rows = [l.split(': ', 1) for l in out.splitlines() if ': same' in l or ': DIFF' in l or ': ok' in l or ': WRONG' in l]
    if not rows:
        rep.case(lib, False, f'the tester gave no calls: {out.strip()[-300:]}')
    for name, res in rows:
        case = f'{lib} {name}'
        if case in DECIDED:
            rep.case(case, res.startswith('DIFF'), DECIDED[case] if res.startswith('DIFF') else 'the decided difference is not there')
        elif res in ('ok', 'WRONG'):
            rep.case(case, res == 'ok', 'decided answer of ours' if res == 'ok' else 'not the decided answer')
        else:
            rep.case(case, res.startswith('same'), '' if res.startswith('same') else res)
print(f'{rep.fails} failed · details {rep.path}')
sys.exit(1 if rep.fails else 0)
