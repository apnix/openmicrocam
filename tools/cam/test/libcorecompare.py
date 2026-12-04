#!/usr/bin/env python3
"""Our libmi_sys, libmi_rgn, libmi_common and libcam_os_wrapper against the vendor's: libcorecalls.c's calls — every
export with good and wrong arguments, the MI calls against a kernel the tester plays itself (each ioctl's command and
payload logged, its answer scripted: 0, an MI code, −1), the OS calls for real (threads, locks, time, /proc, /sys) —
run once on the vendor's four libraries and once on ours, one case a call: the same answer on both, or a difference
listed below as decided, or FAIL. No device is opened, so microcamd and the camera's state are not touched.

usage: libcorecompare.py [--json]     details: $MICROCAM_LOGS/libcorecompare-<date>.log
Ours are built here (libs/{mi_sys,mi_rgn,mi_common,cam_os_wrapper}) and run from the camera's /tmp/omc-libcore; the
vendor's are the camera's /config/lib.
"""
import argparse, os, subprocess, sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import camlib  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..', '..', '..')
LIBS = ('mi_sys', 'mi_rgn', 'mi_common', 'cam_os_wrapper')

def has(*texts):
    return lambda line: all(t in line for t in texts)


def lacks(text):
    return lambda line: text not in line


# The answers of ours that differ from the vendor's on purpose; a case named here passes when the two differ, and
# fails when they do not. A value (why, check) also holds ours' line to a check: a text it contains, or a function of it.
UNSET = 'the output is left as it was after a failed ioctl (the vendor\'s gives back what its stack held)'
DECIDED = {
    'CAM version string': 'the library names itself, the interface version kept (open: the user may want the vendor\'s text)',
    'SYS Mmap fail': (UNSET, has('va 0x12345678')),
    'SYS GetReg fail': (UNSET, has('value 1111')),
    'SYS GetChnMMAConf fail': (UNSET, has('out 5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a')),
    'SYS ChnOutputPortGetBuf fail': (UNSET, has('handle 11111111')),
    'SYS ChnOutputPortGetBufPa fail': (UNSET, has('handle 11111111')),
    'SYS ChnInputPortGetBuf fail': (UNSET, has('handle 11111111')),
    'SYS ChnInputPortGetBufPa fail': (UNSET, has('handle 11111111')),
    'SYS DupBuf fail': (UNSET, has('dup 11111111')),
    'SYS GetChnOutputPortDepth fail': (UNSET, has('user 11111111 queue 11111111')),
    'SYS fd table full': ('a full table fails the call that needed the descriptor (the vendor\'s ends the process)',
                          has('returned')),
    'SYS Exit then a library opens again': ('the table\'s lock stays while another library holds a descriptor',
                                            lacks('not inited')),
    'RGN Destroy a mapped canvas': ('the canvas is unmapped with its region', has('0x4008690b')),
    'RGN GetCanvasInfo after Destroy': ('a region made again maps its own canvas', has('0xc018690a')),
    'COMMON ThreadCreate prio 50 stack 0': ('a priority applies: round-robin real time (the vendor\'s was refused and '
                                            'printed)', has('said=0')),
    'COMMON ThreadShouldStop outside': ('answers «do not stop» outside a thread MI_OS_ThreadCreate made',
                                        has('returned')),
    'COMMON SemaphoreTimedDown at one second': ('a deadline at exactly one second of nanoseconds carries',
                                                has('rc=00000000')),
    'COMMON SemaphoreGetValue': ('follows from the wait above: ours took the semaphore', has('value 2')),
    'COMMON MathDivU64 1': ('divides unsigned', has('q 2aaaaaaaaaaaaaac r 0000000000000001')),
    'COMMON MathDivU64 2': ('divides unsigned', has('q 0000000000000000 r 0000000000000007')),
    'CAM PrintString': ('the string is printed as it is, not as a format', has('text 50% done|')),
    'CAM ThreadCreate pthread_create fails': ('answers the failure and gives no handle', has('rc=ffffffffffffffff', 'handle 0')),
    'CAM ThreadJoin of a handle without a thread': ('there is no handle to join', has('(none)')),
    'CAM MutexTryLock held by self': ('a held mutex answers RESOURCE_BUSY, with no print', has('rc=fffffffffffffffb', 'said=0')),
    'CAM MutexTryLock held by another': ('a held mutex answers RESOURCE_BUSY, with no print',
                                         has('rc=fffffffffffffffb', 'said=0')),
    'CAM RwsemTryDownRead unmade': ('a lock not made answers FAIL', has('rc=ffffffffffffffff')),
    'CAM RwsemTryDownWrite unmade': ('a lock not made answers FAIL', has('rc=ffffffffffffffff')),
    'CAM WorkQueueCreate': ('the worker starts on its stack at once (the vendor\'s never starts and Create waits 1 s)',
                            has('took <5ms')),
    'CAM WorkQueueAdd': ('the work runs', has('ran 1')),
    'CAM WorkQueueAdd full': ('the first work has run and left its slot', has('rc=00000000')),
    'CAM WorkQueueCancel': ('the queue lock is the user-space spin lock: nothing is printed', has('said=0')),
    'CAM WorkQueueAdd after cancel': ('the queue lock is the user-space spin lock: nothing is printed', has('said=0')),
    'CAM WorkQueueDestroy': ('the works added ran', has('ran 3')),
}

ap = argparse.ArgumentParser()
ap.add_argument('--json', action='store_true')
a = ap.parse_args()
rep = camlib.Report('libcorecompare', a.json)

built = []
for l in LIBS:
    d = os.path.join(ROOT, 'libs', l)
    if subprocess.run(['make', '-s', '-C', d], capture_output=True).returncode:
        sys.exit(f'libcorecompare: lib{l}.so did not build')
    built.append(os.path.join(d, f'lib{l}.so'))


def calls(which):
    """libcorecalls' lines as (case, answer), numbered where a case repeats."""
    env = dict(os.environ, TMO='120')
    if which == 'ours':
        env['PUT'] = ' '.join(built)
    out = subprocess.run([os.path.join(HERE, '..', 'ctester.sh'), os.path.join(HERE, 'libcorecalls.c'), which],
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


got = {'vendor': calls('vendor'), 'ours': calls('ours')}
camlib.sh('rm -rf /tmp/omc-libcore')
vendor, ours = dict(got['vendor']), dict(got['ours'])
if not vendor or not ours:
    sys.exit(f'libcorecompare: a run gave no lines (vendor {len(vendor)}, ours {len(ours)}); details {rep.path}')
for k, _ in got['vendor'] + [r for r in got['ours'] if r[0] not in vendor]:
    v, o = vendor.get(k, '(none)'), ours.get(k, '(none)')
    if k in DECIDED:
        why, holds = DECIDED[k] if isinstance(DECIDED[k], tuple) else (DECIDED[k], None)
        ok = v != o and (holds is None or holds(o))
        rep.case(k, ok, why if ok else ('the decided difference is not there' if v == o else
                                         f'differs, but not as decided («{why}»): ours «{o}»'))
    else:
        rep.case(k, v == o, '' if v == o else f'vendor «{v}», ours «{o}»')
    if v != o:
        rep.detail(f'{k}\n  vendor: {v}\n  ours:   {o}')
print(f'{rep.fails} failed · {len(vendor)} calls · details {rep.path}')
sys.exit(1 if rep.fails else 0)
