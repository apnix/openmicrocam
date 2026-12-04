#!/usr/bin/env python3
"""The codec group (VCODEC, VENC, VDEC) against the vendor's, through the exports, in our full mhal.ko.

The module runs every scenario in its own world beside the vendor's mhal.ko, and what crosses the outer border
is compared: every export's return and the out structures it filled, the firmware commands with their window
snapshots, the MMA calls with their owners, names and sizes, the event and reset records. The scenarios: the parts'
encoder runs (mhal_codec_venc_compare's: H.264 and H.265, LTR, no protect heap) and decoder runs
(mhal_codec_vdec_compare's FLOWS: both output modes, the ES ring, a sequence change, refusals); codec_world's flows
(every interrupt reason, the polling form, the reset handshake from either side, answered and not, the decoder's
0x1000); prog_uvc's channel (Main profile, CBR, GOP 30, slice split, ring input, use_ring_ref, 1080p and 4K, H.265,
the rate changed while streaming, a queue that refuses one picture), the same with the OTP cap on; the sysfs and
/proc files through the tables the module registered; remove and exit.

usage: mhal_codec_compare.py [--ours KO] [-v] [scenario ...]
"""
import argparse
import re
import struct
import sys

import codec_world as cw
import mhal_codec_core_compare as core
import mhal_codec_vdec_compare as vdec
import mhal_codec_venc_compare as venc
from mhal_codec_w5_compare import Checks

OURS_KO = str(venc.OURS)
ENC_PIC, QUEUEING_FAIL = 0x100, 1


def world(ko):
    return venc.EncoderTrace(ko) if ko == cw.STOCK_KO else venc.Ours(ko)


def run(ko, flow, otp=False):
    """drv_venc_init and the probe of the platform driver it registered, then the flow; the border."""
    w = world(ko)
    if otp:
        w._otp(venc.OTP_CAP)
    w.call('drv_venc_init')
    pdev = w.env.make_dt_pdev('sstar,venc')
    w.ko.write(pdev, struct.pack('<I', w.ko.alloc(b'1f345200.venc\0')))
    w.pdev, w.inst = pdev, None
    w.call(w.ko.u32(w.env.platform_drivers[-1]), [pdev])
    w.log.clear()
    results = []

    class S(vdec.Flow):			# every Step a flow makes adds to one list, in call order
        def __init__(self, w):
            super().__init__(w)
            self.results = results
    real, cw.Step = cw.Step, S
    err = None
    try:
        flow(w, S(w))
    except RuntimeError as e:
        err = str(e)[:300]
    finally:
        cw.Step = real
    return w, vdec.border(w, results, w.inst), err


def note(w, s, label, r, text=None):
    """A call the kernel makes (a table entry, not an export), on the border list like an export's return; its text
    beside the return, compared as it is (an out structure's words would be read for addresses)."""
    s.results.append((label, r if text is None else (r, text), {}, {}))
    w.rec('export_ret', label, r)


def uvc(codec, width, height, split=True, ring=True, ring_ref=1, streaming=None):
    """prog_uvc's channel: CBR GOP 30 (Main profile for H.264), slices of a quarter of the rows, ring input of half a
    picture, use_ring_ref; frames, the bitrate changed after two, the firmware's queue full on one picture;
    streaming(w, s) after the frames, before the stop."""
    def flow(w, s):
        pre = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
        base = (0x80000000, 0x80010000)[codec]
        rc = base + (0xc, 0xa)[codec]
        dev = cw.enc_dev(w, s, pre)
        instp = w.ko.alloc(bytes(4))
        s(pre + 'CreateInstance', dev, instp, cw.CALLER_R2)
        w.inst = inst = w.ko.u32(instp)
        s(pre + 'SetParam', inst, base, cw.vstruct(0x14, 1, width, height, 0))
        if codec == 0:
            s(pre + 'SetParam', inst, 0x8000000a, cw.vstruct(0xc, 1, 77))
        s(pre + 'SetParam', inst, rc, cw.vstruct(0xb0, 2, (1, 6)[codec], 30, 0, 30, 1, 8000000))
        if split:
            s(pre + 'SetParam', inst, base + (9, 8)[codec], cw.vstruct(0x14, 2, 1, height // 64, 0))
        if ring:
            s(pre + 'SetParam', inst, 0x80030015, cw.vstruct(0x10, 1, 2, 1))
        s(pre + 'SetParam', inst, 0x8003000f, cw.vstruct(0xc, 1, ring_ref))
        s(pre + 'QueryBufSize', inst, cw.vstruct(0xd0, 1))
        s(pre + 'SetParam', inst, 0x80030004, cw.vstruct(0x100, 1))
        idx = w.inst_index()
        bufs = (w.mma_alloc('mi_in', width * height * 3 // 2), w.mma_alloc('mi_bs', 0x100000),
                w.mma_alloc('imi_sram', cw.SRAM_SIZE))
        window = (height // 2 + 1) & ~1

        def picture(n):
            d = bytearray(cw.enc_input(bufs, n, width, height))
            struct.pack_into('<H', d, 0x1c, window)
            struct.pack_into('<H', d, 0x24, n % 2 * window)
            return bytes(d)
        for n in range(5):
            if n == 2:
                s(pre + 'SetParam', inst, rc, cw.vstruct(0xb0, 2, (1, 6)[codec], 30, 0, 30, 1, 4000000))
                s(pre + 'GetParam', inst, rc, cw.vstruct(0xb0, 2))
            if n == 3:
                w.fail[ENC_PIC] = [QUEUEING_FAIL]
                s(pre + 'EncodeOneFrame', inst, picture(n))
                s(pre + 'CheckInstanceStatus', inst, bytes(4))
            cw.enc_frame(w, s, pre, inst, idx, picture(n))
        if streaming:
            streaming(w, s)
        s(pre + 'SetParam', inst, 0x80030005, cw.vstruct(0x100, 1))
        s(pre + 'DestroyInstance', inst)
        s(pre + 'DestroyDevice', dev)
    return flow


def taken_kinds_only(w, text):
    """The stock dump_dbg usage without the lines of the kinds its write refuses («Wrong tag»; device 0, a channel it
    has not, so nothing is set). Decided: ours lists only the kinds it takes; the difference
    itself is checked in mhal_codec_core_compare.py."""
    out = []
    for line in text.splitlines(True):
        m = re.match(r'echo (\w+) ', line)
        if m:
            n0 = len(w.env.logs)
            core.proc_write(w, 'dump_dbg', f'{m.group(1)} 0 7 0 /x')
            if any('Wrong tag' in ln for ln in w.env.logs[n0:]):
                continue
        out.append(line)
    return ''.join(out)


class AnyFile(dict):
    """The firmware files and, opened for a dump, any other path: empty."""
    def __contains__(self, path):
        return True

    def __missing__(self, path):
        return b''


def fw_dump(w, s, line):
    """fw_dbg's buffer dump: the files, in the order opened, with the bytes written to each."""
    n0, real = len(w.log), w.fw
    w.fw = AnyFile(real)
    core.proc_write(w, 'fw_dbg', line)
    w.fw = real
    files = {}		# each file with the bytes written to it: what the user finds
    for e in w.log[n0:]:
        if e[0] == 'fs_open':
            path = e[2]		# e[1]: the context the call came from
            files.setdefault(path, 0)
        elif e[0] == 'fs_write':
            files[path] += e[2]
    note(w, s, f'fw_dbg {line}', 0, repr(files))


def files(w, s):
    """Every /proc file shown while a channel streams; after it, the /proc files left (none: they go with the last
    device), every attribute of the class device shown, core's stores, ramlog's and venc_param_ctrl's, each followed by its show."""
    def proc(w, s):
        for name in sorted(core.proc_entries(w)):
            r, text = core.proc_show(w, name)
            if name == 'dump_dbg' and w.ko_path == cw.STOCK_KO:
                text = taken_kinds_only(w, text)
            note(w, s, f'/proc {name}', r, text)
        fw_dump(w, s, '3 /mnt')
    uvc(0, 1920, 1088, streaming=proc)(w, s)
    note(w, s, '/proc files left', len(core.proc_entries(w)))
    for name in sorted(core.attrs(w)):
        note(w, s, f'show {name}', *core.sys_show(w, name))
    for name, text in core.STORES + [('ramlog', '0'), ('venc_param_ctrl', 'minqpscaling_5_6')]:
        note(w, s, f'store {name} {text}', core.sys_store(w, name, text))
        note(w, s, f'show {name}', *core.sys_show(w, name))


def dec_files(w, s):
    """A decoder channel's /proc views before its frames and after them, a ctx_info choice of it, of an instance it
    has not and of every instance; fw_dbg's buffer dump."""
    stock = w.ko_path == cw.STOCK_KO

    def ctx_info(w):
        r, text = core.proc_show(w, 'ctx_info')
        return r, text

    def look(w, s, n):
        note(w, s, f'/proc dev_info {n}', *core.proc_show(w, 'dev_info'))
        note(w, s, f'/proc ctx_info {n}', *ctx_info(w))
        if n < 0:
            return
        for choice in ('0 0', '0 5', '1 0', '2 0', '-1 0'):
            core.proc_write(w, 'ctx_info', choice)
            r, text = ctx_info(w)
            if stock and choice == '1 0' and not text:
                # stock's walk ends with its counters at (devices, 0): one past the last device, CtxId 0, looks
                # found and nothing is printed; decided: ours says the instance is invalid
                text = 'Dev1-Ctx0 is Invalid Instance\n'
            note(w, s, f'/proc ctx_info, {choice} chosen', r, text)
        fw_dump(w, s, '3 /mnt')
    vdec.dec_play(w, s, 0, 1, look=look)


def dec_dump(w, s):
    """dump_dbg vdecin and vdecout on a decoder channel (as stock): each request goes into its instance; the
    next two stream updates go to <path>/es_dev00_chn00.es, the third to none; each of the three reports read goes to
    <path>/yuv_<W>x<H>_dev00_chn00_Cnt<left>.yuv. The files and their lengths are compared, not
    the bytes: stock hands VcodecDumpBuffer the ring's VA, 0 from mi_vdec, plus the write offset."""
    state = {}

    def look(w, s, n):
        if n < 0:
            note(w, s, '/proc dump_dbg vdecin', core.proc_write(w, 'dump_dbg', 'vdecin 0 0 2 /mnt'))
            note(w, s, '/proc dump_dbg vdecout', core.proc_write(w, 'dump_dbg', 'vdecout 0 0 3 /mnt'))
            state['n0'], state['fw'], w.fw = len(w.log), w.fw, AnyFile(w.fw)
            return
        w.fw = state['fw']
        files = {}
        for e in w.log[state['n0']:]:
            if e[0] == 'fs_open':
                path = e[2]
                files.setdefault(path, [])
            elif e[0] == 'fs_write':
                files[path].append(e[2])
        for path, lens in files.items():
            m = re.search(r'yuv_(\d+)x(\d+)_', path)
            if m and w.ko_path == cw.STOCK_KO and lens == []:
                # decided: stock writes nothing, its length the sum of two instance words it never sets, so
                # its map of 0 bytes fails; ours writes the picture, Y and C of the display buffer
                files[path] = [int(m[1]) * int(m[2]) * 3 // 2]
        note(w, s, 'dump_dbg files after the frames', 0, repr(files))
    vdec.dec_play(w, s, 0, 1, look=look)


def dec_stats(w, s):
    """The decoder's statistics in ctx_info as stock, with time going on: 600 ms from a report to
    the next fire, 4 ms from the fire to its interrupt, 2 ms to the report; twenty pictures, so every window of the
    rates (1, 3, 5, 10 s) and of the times (1, 3 s) closes at least once; ctx_info after the fifth and the last."""
    gaps = {'MHAL_VDEC_DecodeOneFrame': 600000, 'MHAL_VDEC_DecodeFrameDone': 2000}

    class Timed:
        results = s.results

        def __call__(self, name, *a, **k):
            w.env.now_us += gaps.get(name, 0)
            r = s(name, *a, **k)
            if name == 'MHAL_VDEC_DecodeFrameDone' and len(seen) == 4:
                note(w, s, '/proc ctx_info after five pictures', *core.proc_show(w, 'ctx_info'))
            seen.append(name) if name == 'MHAL_VDEC_DecodeFrameDone' else None
            return r
    seen = []
    w.read_us = 0		# the times are the scenario's steps, not the count of register reads between them
    irq = w.raise_irq

    def timed_irq(*a, **k):
        w.env.now_us += 4000
        return irq(*a, **k)
    w.raise_irq = timed_irq

    def look(w, s, n):
        if n >= 0:
            note(w, s, '/proc ctx_info after the pictures', *core.proc_show(w, 'ctx_info'))
    vdec.dec_play(w, Timed(), 0, 1, frames=20, look=look)


def drop_dump_query(b):
    """Decided: before each update it dumps, stock asks the firmware for the ring's pointers (QUERY 0x4000,
    option 5) and uses only the write pointer, which the host holds; ours asks nothing."""
    return [e for i, e in enumerate(b) if not (e[0] == 'cmd' and e[2:4] == [0x4000, 5] and i + 1 < len(b) and
                                               b[i + 1][:2] == ['export', 'MHAL_VDEC_UpdateBSBuffer'])]


def remove(w, s):
    """A channel run, then the platform driver's remove and drv_venc_exit, as the module's unload makes them."""
    uvc(1, 3840, 2160)(w, s)
    note(w, s, 'remove', w.call(w.ko.u32(w.env.platform_drivers[-1] + 4), [w.pdev]))
    note(w, s, 'drv_venc_exit', w.call('drv_venc_exit'))
    note(w, s, 'platform drivers left', len(w.env.platform_drivers))


def world_flow(f):
    return lambda w, s: f(w)


SCENARIOS = {
    **{f'vdec {n}': (f, False) for n, f in vdec.FLOWS.items()},
    'encoder H.264, every reason': (world_flow(lambda w: cw.enc_flow(w, codec=0)), False),
    'encoder H.265, every reason': (world_flow(lambda w: cw.enc_flow(w, codec=1)), False),
    'decoder H.264, mhal buffers': (world_flow(lambda w: cw.dec_flow(w, codec=0, out_mode=1)), False),
    **{f'reset from the {side} side{", no answer" if a is None else ""}':
       (world_flow(lambda w, side=side, a=a: cw.reset_flow(w, side, a)), False)
       for side in ('dec', 'enc') for a in (4, None)},
    'prog_uvc H.264 1080p': (uvc(0, 1920, 1088), False),
    'prog_uvc H.264 4K': (uvc(0, 3840, 2160), False),
    'prog_uvc H.265 4K': (uvc(1, 3840, 2160), False),
    'prog_uvc H.265 4K, OTP cap': (uvc(1, 3840, 2160), True),
    'prog_uvc H.264 4K, OTP cap': (uvc(0, 3840, 2160), True),
    'sysfs and /proc': (files, False),
    'decoder /proc': (dec_files, False),
    'decoder stream dump': (dec_dump, False),
    'decoder statistics': (dec_stats, False),
    'remove and exit': (remove, False),
}


def part_runs(checks, ko, label):
    """mhal_codec_venc_compare's runs on this module."""
    for codec, name in enumerate(('H.264', 'H.265')):
        stock, ours = venc.EncoderTrace(cw.STOCK_KO), venc.Ours(ko)
        venc.compare(checks, f'{label} venc {name}', stock, ours, venc.flow(stock, codec, False),
                     venc.flow(ours, codec, True))
        stock, ours = venc.EncoderTrace(cw.STOCK_KO), venc.Ours(ko)
        venc.compare(checks, f'{label} venc {name} LTR', stock, ours, venc.ltr_flow(stock, codec),
                     venc.ltr_flow(ours, codec))
    stock, ours = venc.EncoderTrace(cw.STOCK_KO), venc.Ours(ko)
    venc.compare(checks, f'{label} venc H.264 (no protect heap)', stock, ours,
                 venc.flow(stock, 0, False, protect=False), venc.flow(ours, 0, True, protect=False))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--ours', default=OURS_KO, help='our full mhal.ko')
    ap.add_argument('-v', action='store_true')
    ap.add_argument('only', nargs='*', help='names of SCENARIOS (default all)')
    a = ap.parse_args()
    vdec.null_crashes()
    stock = {}
    checks = Checks(a.v)
    ko, label = a.ours, 'full'
    if not a.only:
        part_runs(checks, ko, label)
    for name, (flow, otp) in SCENARIOS.items():
        if a.only and name not in a.only:
            continue
        if name not in stock:
            stock[name] = run(cw.STOCK_KO, flow, otp)
        _, vb, verr = stock[name]
        if name == 'decoder stream dump':
            vb = drop_dump_query(vb)
        _, ob, oerr = run(ko, flow, otp)
        checks.eq(f'{label} {name}: error', verr, oerr)
        # one check per border entry, up to the first difference; the rest of a run that parted counts as failed
        n = next((i for i, (x, y) in enumerate(zip(vb, ob)) if x != y), min(len(vb), len(ob)))
        checks.ok += n
        if n < max(len(vb), len(ob)):
            checks.bad += max(len(vb), len(ob)) - n
            print(f'FAIL {label} {name}: border entry {n} of {len(vb)} / {len(ob)}\n'
                  f'       vendor {str(vb[n:n + 1])[:500]}\n       ours   {str(ob[n:n + 1])[:500]}')
    print(f'codec group compare: {checks.ok} passed, {checks.bad} failed')
    return bool(checks.bad)


if __name__ == '__main__':
    sys.exit(main())
