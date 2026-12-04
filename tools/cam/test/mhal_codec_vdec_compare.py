#!/usr/bin/env python3
"""The codec part "vdec" against the vendor's MHAL_VDEC_* in codec_world.

The vendor's mhal.ko and our full mhal.ko run the same decoder flows in one world each; what crosses the outer border is compared: every export's return
and the out structures it filled, the firmware commands with their window snapshots, the MMA calls with their owners,
names and sizes, the event and reset records. The instance handle is written as 'inst' on both sides.

usage: mhal_codec_vdec_compare.py [--ours KO] [-v]   (--ours: our full mhal.ko; run with the emulator requirements)
"""
import argparse
import itertools
import re
import struct
import sys
from pathlib import Path

import codec_world as cw
from mhal_codec_core_compare import Checks

HERE = Path(__file__).resolve().parent
OURS = HERE.parents[2] / 'kmods/microcam-mhal/mhal.ko'
QUERY = 0x4000
BORDER = ('export_ret', 'cmd', 'mma_alloc', 'mma_free', 'event', 'reset_cb')


class Ours(cw.World):
    """Our group: the module parameters core reads at their defaults, the clock calls core makes."""

    def __init__(self, ko):
        h = {'sysfs_remove_link': lambda m, a: 0,
             # an instance larger than the kmalloc caches: the page allocator path, which the emulator lacks
             'kmalloc_order': lambda m, a: self.env._kmalloc(m, a[:2]),
             '__clk_get_hw': lambda m, a: self.ko.h['__CamClkGetHw'](m, a),
             'clk_hw_get_parent_by_index': lambda m, a: self.ko.h['CamClkGetParentByIndex'](m, a),
             'clk_hw_get_rate': lambda m, a: self.ko.h['CamClkGetRate'](m, [m.u32(a[0] + 4)])}
        params = {'mhal_param_codec_fw_path': bytes(128), 'mhal_param_ven_miu_pchn': struct.pack('<H', 8),
                  'mhal_param_vde_miu_pchn': struct.pack('<H', 8)}
        real = cw.MhalEmu
        cw.MhalEmu = lambda path, **kw: real(path, extra_data=params, **kw)
        try:
            super().__init__(ko, extra_handlers=h)
        finally:
            cw.MhalEmu = real


def norm(x, inst):
    if isinstance(x, (list, tuple)):
        return [norm(y, inst) for y in x]
    return 'inst' if inst and x == inst else x


def norm_hex(b, inst, w):
    """An out structure as hex, an aligned word holding the instance handle written as 'inst', one pointing into an MMA
    buffer as that buffer and offset: the world places a buffer name's region by the order the names first come."""
    def word(x):
        v = struct.unpack('<I', x)[0]
        if inst and v == inst:
            return '<inst>'
        at = w.norm(v) if v else v
        return f'<{at}>' if isinstance(at, str) else x.hex()
    return ''.join(word(b[i:i + 4]) if len(b[i:i + 4]) == 4 else b[i:i + 4].hex() for i in range(0, len(b), 4))


def runs_as_sets(entries):
    """Each run of buffer allocations, and each of frees, in a row as a set (sorted): their order reaches no device —
    each name has its own region in the world, so the addresses do not depend on it."""
    out, run = [], []
    for e in entries:
        if run and e[0] != run[0][0]:
            out += sorted(run, key=repr)
            run = []
        if e[0] in ('mma_alloc', 'mma_free'):
            run.append(e)
        else:
            out.append(e)
    return out + sorted(run, key=repr)


def border(w, results, inst):
    """The log entries at the outer border, with each export's out structures."""
    out = []
    last_query = None
    res = iter(results)
    for e in w.log:
        if e[0] not in BORDER:
            continue
        if e[0] == 'export_ret':
            fn, r, outs, ins = next(res)
            out.append(['export', fn, r, {i: norm_hex(b, inst, w) for i, b in outs.items() if b != ins[i]}])
        elif e[0] == 'cmd':
            # the success and fail words are the firmware's answer to the command before, not this one's arguments
            snap = list(e[6])
            snap[2:4] = ['-', '-']
            if e[2] == QUERY and e[3] == 2:		# the report query reads none of 0x114, 0x118, 0x11c
                snap[5:8] = ['-', '-', '-']
            elif e[2] == QUERY and e[3] == 5 and last_query == (5, e[5]):
                continue	# a read-pointer query right after one of the same instance answers the same
            last_query = (e[3], e[5]) if e[2] == QUERY else None
            out.append(norm(list(e[:6]) + [snap] + list(e[7:]), inst))
        elif e[0] == 'mma_free':
            out.append(norm(list(e[:4]) + ['-'] + list(e[5:]), inst))	# r1 carries nothing (codec.h)
        elif e[0] == 'reset_cb':	# words 0 and 1 are not written on any path [R run]: the stack's
            out.append(norm(list(e[:4]) + [['-', '-'] + list(e[4][2:])], inst))
        else:
            out.append(norm(e, inst))
    return runs_as_sets(out)


class Flow(cw.Step):
    """A flow's export calls: every return recorded, none fatal, so both modules run to the end. The first instance
    a flow creates is the one the border writes as 'inst'."""
    def __call__(self, fn, *args, out=None, expect=None):
        r = super().__call__(fn, *args, expect=None)
        self.results[-1] += ({i: a for i, a in enumerate(args) if isinstance(a, (bytes, bytearray))},)
        if fn.endswith('CreateInstance') and r[0] == 0 and getattr(self.w, 'inst', None) is None:
            self.w.inst = self.w.ko.u32(args[2 if fn.startswith('MHAL_VDEC_') else 1])	# the out pointer
        return r


def dec_stream(w, s, codec=0, out_mode=0, max_ref=4):
    """mi_vdec's order up to StreamOn (mi_jpd-mi_vdec.md §2.5–§2.6)."""
    dev = cw.dec_dev(w, s)
    instp = w.ko.alloc(bytes(4))
    s('MHAL_VDEC_CreateInstance', dev, codec, instp)
    w.inst = inst = w.ko.u32(instp)
    w.es = es = w.mma_alloc('vdec_es', 0x200000)
    s('MHAL_VDEC_StreamOn', inst, cw.vstruct(0x40, 2, 0, 0, es, 0, 0x200000, 0, 0, 0, 0, 0, out_mode, max_ref, 3, 0))
    return dev, inst


def dec_play(w, s, codec=0, out_mode=0, frames=3, width=1920, height=1088, dpb=(0, 0), min_fb=None, max_ref=4,
             out=None, look=None):
    """codec_world.dec_flow's order: the header, frames with their interrupts, stream off, destroy; min_fb: the
    stream's frame-buffer need in place of the world's 5; out: the output configuration's words (mhal buffers);
    look(w, s, n): called before the frames (n -1) and after them (n frames), the instance streaming."""
    dev, inst = dec_stream(w, s, codec, out_mode, max_ref)
    es = w.es
    s('MHAL_VDEC_SetParam', inst, 0x80020001, cw.vstruct(0x10, 1, *dpb))
    if out:
        s('MHAL_VDEC_SetParam', inst, 0x8002000a, cw.vstruct(0x2c, 1, *out))
    s('MHAL_VDEC_SetParam', inst, 0x80020004, cw.vstruct(0xc, 1, 1))
    idx = w.inst_index()
    s('MHAL_VDEC_SetBSRdPtr', inst, es, 1)
    s('MHAL_VDEC_UpdateBSBuffer', inst, 0x1000)
    s('MHAL_VDEC_SeqInit', inst, cw.vstruct(0x68, 2))
    w.raise_irq(0x40, (idx,))
    if min_fb:
        w.script[0x4000, 2] = [{**cw.FW_ANSWERS['dec', 0x4000, 2, 0x40], 0x138: min_fb}]
    s('MHAL_VDEC_CompletSeqInit', inst, cw.vstruct(0x68, 2))
    sram = w.mma_alloc('imi_sram', cw.SRAM_SIZE)
    yuv = w.mma_alloc('vdec_out', width * height * 3 // 2 * 2)
    if look:
        look(w, s, -1)
    for n in range(frames):
        s('MHAL_VDEC_SetBSRdPtr', inst, es + 0x1000 * (n + 1), 1)
        s('MHAL_VDEC_UpdateBSBuffer', inst, 0x1000)
        s('MHAL_VDEC_DecodeOneFrame', inst, cw.dec_input(yuv + n % 2 * width * height * 3 // 2, width, height, sram))
        if n == 0:
            w.raise_irq(0x800, (idx,))
            s('MHAL_VDEC_AddVlcBuffer', inst)
        w.raise_irq(0x100, (idx,))
        s('MHAL_VDEC_DecodeFrameDone', inst, cw.vstruct(0xb0, 1))
    if look:
        look(w, s, frames)
    s('MHAL_VDEC_StreamOff', inst)
    s('MHAL_VDEC_SeqDeinit', inst)
    s('MHAL_VDEC_DestroyInstance', inst)
    s('MHAL_VDEC_DestroyDevice', dev)


def run(ko, flow):
    w = (cw.World if ko == cw.STOCK_KO else Ours)(ko)
    w.call('drv_venc_init')
    pdev = w.env.make_dt_pdev('sstar,venc')
    w.ko.write(pdev, struct.pack('<I', w.ko.alloc(b'1f345200.venc\0')))
    w.pdev = pdev
    w.call(w.ko.u32(w.env.platform_drivers[-1]), [pdev])
    w.log.clear()
    w.inst = None
    s = Flow(w)
    err = None
    try:
        flow(w, s)
    except RuntimeError as e:
        err = str(e)[:400]
    return w, border(w, s.results, w.inst), err


CRASH = set()		# the exports the vendor's module dereferences a NULL instance in: not compared


def null_crashes():
    """The vendor's run of each export on a NULL instance, each in a fresh world."""
    for n in NAMES:
        w = cw.World()
        try:
            w.call('MHAL_VDEC_' + n, [0, 0, 0])
        except RuntimeError:
            CRASH.add(n)


NAMES = ('CreateInstance', 'DestroyInstance', 'StreamOn', 'StreamOff', 'SeqInit', 'CompletSeqInit', 'SeqDeinit',
         'SeqChange', 'UpdateSeqChange', 'SetBSRdPtr', 'GetBSBuffer', 'UpdateBSBuffer', 'FlushBSBuffer',
         'ClearDispFlag', 'SetParam', 'GetParam', 'DecodeOneFrame', 'DecodeFrameDone', 'AddVlcBuffer',
         'QueryBufSize', 'GetEngStatus', 'DecodeAddInBuff', 'DecodeCancel', 'CheckInstanceStatus')


def refusals(w, s):
    """Every export on a NULL instance, then out of order on a live one; the five that return 8; the parameter ids."""
    names = NAMES
    for n in names:
        if n not in CRASH:
            s('MHAL_VDEC_' + n, 0, 0, 0)
    dev = cw.dec_dev(w, s)
    instp = w.ko.alloc(bytes(4))
    s('MHAL_VDEC_CreateInstance', dev, 1, instp)
    w.inst = inst = w.ko.u32(instp)
    sram = w.mma_alloc('imi_sram', cw.SRAM_SIZE)
    yuv = w.mma_alloc('vdec_out', 1920 * 1088 * 3)
    before = (('StreamOff',), ('SeqInit', cw.vstruct(0x68, 2)), ('CompletSeqInit', cw.vstruct(0x68, 2)),
              ('SeqChange', cw.vstruct(0x68, 2)), ('DecodeOneFrame', cw.dec_input(yuv, 1920, 1088, sram)),
              ('DecodeFrameDone', cw.vstruct(0xb0, 1)), ('GetBSBuffer', cw.vstruct(0x28, 1)),
              ('ClearDispFlag', 1), ('SeqDeinit',))
    for fn, *a in before:
        s('MHAL_VDEC_' + fn, inst, *a)
    # a parameter struct of another size or version (a whole word: its high half counts) is refused before the state
    wrong = (('DecodeOneFrame', 0xd0, 2), ('DecodeFrameDone', 0xb0, 1), ('GetBSBuffer', 0x28, 1),
             ('FlushBSBuffer', 0x28, 1), ('SeqInit', 0x68, 2), ('CompletSeqInit', 0x68, 2),
             ('UpdateSeqChange', 0xd0, 2))
    for fn, size, version in wrong:
        for bad in ((size - 4, version), (size, version + 1), (size, version | 0x10000)):
            s('MHAL_VDEC_' + fn, inst, struct.pack('<II', *bad) + bytes(size - 8))
    s('MHAL_VDEC_SetParam', inst, 0x80020004, struct.pack('<III', 0xc, 0x10001, 1))
    for n in names[19:]:
        s('MHAL_VDEC_' + n, inst, cw.vstruct(0x40, 1))
    for pid in (0x80020000, 0x80020001, 0x80020002, 0x80020004, 0x8002000a, 0x8002000f, 0x80020010, 0x80030001):
        s('MHAL_VDEC_GetParam', inst, pid, cw.vstruct(0x40, 1))
        s('MHAL_VDEC_SetParam', inst, pid, cw.vstruct(0x40, 1, 1, 2, 1920, 1080, 1, 16, 2, 1600, 900))
        s('MHAL_VDEC_GetParam', inst, pid, cw.vstruct(0x40, 1))
    s('MHAL_VDEC_SetParam', inst, 0x80020001, cw.vstruct(0x10, 1, 3, 0))
    s('MHAL_VDEC_SetParam', inst, 0x80020004, cw.vstruct(0xc, 1, 0))
    s('MHAL_VDEC_GetParam', inst, 0x80020004, cw.vstruct(0xc, 1))
    s('MHAL_VDEC_DestroyInstance', inst)
    s('MHAL_VDEC_DestroyDevice', dev)


def bitstream(w, s):
    """The ES ring around one sequence: room, a wrap, flushes (busy once, with an interrupt), the display flag, a
    refused header (+0x5c)."""
    dev, inst = dec_stream(w, s, 0, 1)
    es, idx = w.es, w.inst_index()
    s('MHAL_VDEC_GetBSBuffer', inst, cw.vstruct(0x28, 1))
    s('MHAL_VDEC_UpdateBSBuffer', inst, 0x1000)
    s('MHAL_VDEC_GetBSBuffer', inst, cw.vstruct(0x28, 1))
    s('MHAL_VDEC_SetBSRdPtr', inst, es + 0x1ff000, 0)
    s('MHAL_VDEC_UpdateBSBuffer', inst, 0x1fff000)
    s('MHAL_VDEC_GetBSBuffer', inst, cw.vstruct(0x28, 1))
    s('MHAL_VDEC_SetParam', inst, 0x80020004, cw.vstruct(0xc, 1, 1))
    s('MHAL_VDEC_SetParam', inst, 0x8002000a, cw.vstruct(0x2c, 1, 1, 1, 1280, 720, 1, 16, 2, 1248, 700))
    s('MHAL_VDEC_GetParam', inst, 0x8002000a, cw.vstruct(0x2c, 1))
    w.fail[0x40] = [0x40]
    s('MHAL_VDEC_SeqInit', inst, cw.vstruct(0x68, 2))
    s('MHAL_VDEC_SeqInit', inst, cw.vstruct(0x68, 2))
    w.raise_irq(0x40, (idx,))
    s('MHAL_VDEC_CompletSeqInit', inst, cw.vstruct(0x68, 2))
    s('MHAL_VDEC_ClearDispFlag', inst, 2)
    s('MHAL_VDEC_FlushBSBuffer', inst, cw.vstruct(0x28, 1, es, 0))
    # the flush answered busy once: the wait for an interrupt, the read pointer set again, the flush again; then busy
    # with an interrupt pending, whose report is read
    w.fail[0x10] = [0x1000]
    s('MHAL_VDEC_FlushBSBuffer', inst, cw.vstruct(0x28, 1, es, 0))
    w.fail[0x10] = [0x1000]
    w.raise_irq(0x100, (idx,), fire=False)
    s('MHAL_VDEC_FlushBSBuffer', inst, cw.vstruct(0x28, 1, es, 0))
    s('MHAL_VDEC_GetBSBuffer', inst, cw.vstruct(0x28, 1))
    s('MHAL_VDEC_StreamOff', inst)
    s('MHAL_VDEC_SeqDeinit', inst)
    s('MHAL_VDEC_DestroyInstance', inst)
    s('MHAL_VDEC_DestroyDevice', dev)


def life(w, s):
    """The instance's states: StreamOn refused (descriptor, five extra display pictures, twice), headers the device
    cannot take, SeqInit after the header, StreamOff and SeqDeinit from each state, a second StreamOn; a second instance destroyed while the first lives keeps the VLC
    buffers, the first destroyed with its sequence takes them back to their first size."""
    dev = cw.dec_dev(w, s)
    es = w.mma_alloc('vdec_es', 0x200000)
    on = lambda extra=3, size=0x40: cw.vstruct(size, 2, 0, 0, es, 0, 0x200000, 0, 0, 0, 0, 0, 0, 4, extra, 0)
    instp = w.ko.alloc(bytes(4))
    s('MHAL_VDEC_CreateInstance', dev, 0, instp)
    w.inst = a = w.ko.u32(instp)
    s('MHAL_VDEC_CreateInstance', dev, 0, instp)
    b = w.ko.u32(instp)
    s('MHAL_VDEC_StreamOn', a, on(size=0x3c))
    s('MHAL_VDEC_StreamOn', a, on(extra=5))
    s('MHAL_VDEC_StreamOff', a)
    s('MHAL_VDEC_StreamOn', a, on(extra=4))
    s('MHAL_VDEC_StreamOn', a, on())
    s('MHAL_VDEC_SeqDeinit', a)
    s('MHAL_VDEC_StreamOff', a)
    s('MHAL_VDEC_StreamOn', a, on())
    idx = w.inst_index()
    s('MHAL_VDEC_SetBSRdPtr', a, es, 1)
    s('MHAL_VDEC_UpdateBSBuffer', a, 0x1000)
    # a 10-bit header, then one wider than the device: refused (8), the stream back before its header; then a 4K one
    # (its compression tables' sizes)
    for regs in ({0x124: 0xaa}, {0x14c: 4224 << 16 | 1088}, {0x14c: 3840 << 16 | 2160}):
        s('MHAL_VDEC_SeqInit', a, cw.vstruct(0x68, 2))
        w.raise_irq(0x40, (idx,))
        w.script[0x4000, 2] = [{**cw.FW_ANSWERS['dec', 0x4000, 2, 0x40], **regs}]
        s('MHAL_VDEC_CompletSeqInit', a, cw.vstruct(0x68, 2))
    s('MHAL_VDEC_SeqInit', a, cw.vstruct(0x68, 2))
    s('MHAL_VDEC_DestroyInstance', b)
    s('MHAL_VDEC_StreamOff', a)
    s('MHAL_VDEC_StreamOff', a)
    s('MHAL_VDEC_StreamOn', a, on())
    s('MHAL_VDEC_SeqDeinit', a)
    s('MHAL_VDEC_StreamOn', a, on())
    s('MHAL_VDEC_DestroyInstance', a)
    s('MHAL_VDEC_DestroyDevice', dev)


# a picture report that starts a new sequence of 1280x720 (as mhal_codec_w5dec_compare's SEQ_CHANGE, smaller)
SEQ_CHANGE = {0x1dc: 1, 0x144: 1, 0x14c: 1280 << 16 | 720, 0x170: 1, 0x174: 0,
              0x154: 1280, 0x150: 720, 0x138: 4, 0x13c: 1, 0x120: 0x0420001f}


def seq_change(w, s, out_mode):
    """An MP4-like run: two frames, a new sequence in the second one's report, SeqChange, UpdateSeqChange refused
    while pictures are held (mhal buffers), then after they are given back; a bad output size; the next frame refused
    busy, its done; a flush of the ring, the end."""
    dev, inst = dec_stream(w, s, 0, out_mode)
    es, idx = w.es, w.inst_index()
    s('MHAL_VDEC_SetParam', inst, 0x80020004, cw.vstruct(0xc, 1, 1))
    s('MHAL_VDEC_SetBSRdPtr', inst, es, 1)
    s('MHAL_VDEC_UpdateBSBuffer', inst, 0x1000)
    s('MHAL_VDEC_SeqInit', inst, cw.vstruct(0x68, 2))
    w.raise_irq(0x40, (idx,))
    s('MHAL_VDEC_CompletSeqInit', inst, cw.vstruct(0x68, 2))
    s('MHAL_VDEC_SeqChange', inst, cw.vstruct(0x68, 2))
    sram = w.mma_alloc('imi_sram', cw.SRAM_SIZE)
    yuv = w.mma_alloc('vdec_out', 1920 * 1088 * 3)
    for n, (wd, ht) in enumerate(((1920, 1088), (1920, 1088), (1280, 720))):
        s('MHAL_VDEC_UpdateBSBuffer', inst, 0x1000)
        s('MHAL_VDEC_DecodeOneFrame', inst, cw.dec_input(yuv, wd, ht, sram))
        if n == 1:
            w.script[0x4000, 2] = [dict(SEQ_CHANGE)]
        w.raise_irq(0x100, (idx,))
        s('MHAL_VDEC_DecodeFrameDone', inst, cw.vstruct(0xb0, 1))
        if n == 1:	# refused while pictures are held; then a bad output size frees the buffers, a good one registers
            s('MHAL_VDEC_SeqChange', inst, cw.vstruct(0x68, 2))
            s('MHAL_VDEC_UpdateSeqChange', inst, cw.dec_input(yuv, 1280, 720, sram))
            for i in range(3):
                s('MHAL_VDEC_ClearDispFlag', inst, i)
            s('MHAL_VDEC_UpdateSeqChange', inst, cw.dec_input(yuv, 1281, 720, sram))
            s('MHAL_VDEC_UpdateSeqChange', inst, cw.dec_input(yuv, 1280, 720, sram))
            s('MHAL_VDEC_SeqChange', inst, cw.vstruct(0x68, 2))
    s('MHAL_VDEC_ClearDispFlag', inst, 0)
    s('MHAL_VDEC_FlushBSBuffer', inst, cw.vstruct(0x28, 1, es, 0))
    s('MHAL_VDEC_GetBSBuffer', inst, cw.vstruct(0x28, 1, es, 0))
    s('MHAL_VDEC_StreamOff', inst)
    s('MHAL_VDEC_SeqDeinit', inst)
    s('MHAL_VDEC_DestroyInstance', inst)
    s('MHAL_VDEC_DestroyDevice', dev)


def report(dec, disp, w=1920, h=1088, regs=None):
    """A picture report: decoded and displayed frame index, decoded size, the VLC buffer of the last DEC_PIC (0x168)."""
    return {0x1dc: 1, 0x144: 0, 0x170: dec & 0xffffffff, 0x174: disp & 0xffffffff, 0x14c: w << 16 | h,
            0x1ac: lambda w: w.vpu(0x168), **(regs or {})}


# a new sequence of 1280x720 cropped by 16 columns and 8 lines on each side
SEQ_CROP = {0x144: 1, 0x154: 16 << 16 | 16, 0x150: 8 << 16 | 8, 0x138: 4, 0x120: 0x0420001f}


def shown(w, s, out_mode, pictures, dpb=(0, 0)):
    """Pictures whose reports show frames decoded earlier, never, or now, at the output size each one asks for; a
    report opening a new sequence is followed by SeqChange; then ClearDispFlag over the indexes."""
    dev, inst = dec_stream(w, s, 0, out_mode)
    es, idx = w.es, w.inst_index()
    s('MHAL_VDEC_SetParam', inst, 0x80020001, cw.vstruct(0x10, 1, *dpb))
    s('MHAL_VDEC_SetParam', inst, 0x80020004, cw.vstruct(0xc, 1, 1))
    s('MHAL_VDEC_SetBSRdPtr', inst, es, 1)
    s('MHAL_VDEC_UpdateBSBuffer', inst, 0x1000)
    s('MHAL_VDEC_SeqInit', inst, cw.vstruct(0x68, 2))
    w.raise_irq(0x40, (idx,))
    s('MHAL_VDEC_CompletSeqInit', inst, cw.vstruct(0x68, 2))
    sram = w.mma_alloc('imi_sram', cw.SRAM_SIZE)
    yuv = w.mma_alloc('vdec_out', 1920 * 1088 * 3)
    for size, regs in pictures:
        s('MHAL_VDEC_UpdateBSBuffer', inst, 0x1000)
        s('MHAL_VDEC_DecodeOneFrame', inst, cw.dec_input(yuv, *size, sram))
        if regs is pictures[0][1]:	# a picture in flight: the next is refused busy before its geometry is read
            s('MHAL_VDEC_DecodeOneFrame', inst, cw.dec_input(yuv, 8, 8, sram))
        w.script[0x4000, 2] = [regs]
        w.raise_irq(0x100, (idx,))
        s('MHAL_VDEC_DecodeFrameDone', inst, cw.vstruct(0xb0, 1))
        if regs.get(0x144):
            s('MHAL_VDEC_SeqChange', inst, cw.vstruct(0x68, 2))
    for i in (0, 1, 5, 6, 31, 32):
        s('MHAL_VDEC_ClearDispFlag', inst, i)
    s('MHAL_VDEC_StreamOff', inst)
    s('MHAL_VDEC_SeqDeinit', inst)
    s('MHAL_VDEC_DestroyInstance', inst)
    s('MHAL_VDEC_DestroyDevice', dev)


FULL, SMALL, NEW = (1920, 1088), (960, 544), (1280, 720)
SHOWN = [(FULL, report(0, -3, 1904, 1080)), (NEW, report(1, 0)), (FULL, report(2, 5, regs={0x19c: 1})), (SMALL, report(-2, 1, 1280, 720)),
         (FULL, report(3, 2)), (FULL, report(1, 0, 1280, 720, SEQ_CROP)), (NEW, report(2, 1, 1200, 700)),
         (SMALL, report(0, 2, 1280, 720)), (NEW, report(3, 0, 1100, 600)), (NEW, report(-2, 3, 1280, 720)),
         (NEW, report(-2, 7, 1280, 720))]


FLOWS = {
    'refusals': refusals,
    'bitstream': bitstream,
    'states': life,
    'H.264 caller buffers': lambda w, s: dec_play(w, s, 0, 0),
    'H.264 mhal buffers': lambda w, s: dec_play(w, s, 0, 1),
    'H.265 caller buffers': lambda w, s: dec_play(w, s, 12, 0),
    'H.264 DPB mode': lambda w, s: dec_play(w, s, 0, 0, dpb=(1, 6)),
    'H.264 DPB mode, few': lambda w, s: dec_play(w, s, 0, 0, dpb=(2, 2)),
    'H.264 DPB count only': lambda w, s: dec_play(w, s, 0, 0, dpb=(0, 5)),
    'H.264 in place, 1 of 2': lambda w, s: dec_play(w, s, 0, 0, dpb=(1, 6), min_fb=2),
    'H.264 in place, 2 of 3': lambda w, s: dec_play(w, s, 0, 0, dpb=(2, 2), min_fb=3),
    'H.264 in place, 30 rows': lambda w, s: dec_play(w, s, 0, 0, dpb=(1, 30), min_fb=2),
    'H.264 in place, rows above the height': lambda w, s: dec_play(w, s, 0, 0, dpb=(1, 1200), min_fb=2),
    'H.264 mhal buffers, 128 aligned': lambda w, s: dec_play(w, s, 0, 1, out=(1, 0, 0, 0, 0, 0, 0, 0, 0)),
    'H.264 mhal buffers, cropped': lambda w, s: dec_play(w, s, 0, 1, out=(0, 0, 0, 0, 1, 16, 2, 1264, 702)),
    'H.264 mhal buffers, scaled': lambda w, s: dec_play(w, s, 0, 1, out=(0, 1, 1264, 702, 0, 0, 0, 0, 0)),
    'H.264 mhal buffers, scaled and cropped, 128 aligned':
        lambda w, s: dec_play(w, s, 0, 1, out=(1, 1, 1264, 702, 1, 16, 2, 1200, 650)),
    'H.264 reference limit': lambda w, s: dec_play(w, s, 0, 0, max_ref=1),
    'sequence change, caller buffers': lambda w, s: seq_change(w, s, 0),
    'sequence change, mhal buffers': lambda w, s: seq_change(w, s, 1),
    'shown by index, caller buffers': lambda w, s: shown(w, s, 0, SHOWN),
    'shown by index, mhal buffers': lambda w, s: shown(w, s, 1, SHOWN[:5]),
    'shown by index, header refused': lambda w, s: shown(w, s, 0, SHOWN[:7], dpb=(1, 6)),
    'reason 0x1000 on a streaming instance': lambda w, s: cw.dec_reset_reason(w, s),
}


def words(vb, ob):
    """For the first export whose out structure differs: the words that differ, offset: vendor / ours."""
    for a, b in zip(vb, ob):
        if a != b and a[0] == b[0] == 'cmd':
            print('     window:', [f'{0x100 + 4 * i:#x}: {x} / {y}' for i, (x, y) in enumerate(zip(a[6], b[6])) if x != y])
            return
        if a != b and a[0] == b[0] == 'export' and a[1] == b[1]:
            for i in set(a[3]) | set(b[3]):
                # norm_hex's words: eight hex digits, or a name in its place
                x, y = (re.findall(r'<[^>]*>|[0-9a-f]{1,8}', s[3].get(i, '')) for s in (a, b))
                diff = [f'{4 * o:#x}: {p} / {q}' for o, (p, q) in enumerate(itertools.zip_longest(x, y, fillvalue=''))
                        if p != q]
                print(f'     {a[1]} argument {i}: {diff}')
            return


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--ours', default=str(OURS), help='our full mhal.ko')
    ap.add_argument('-v', action='store_true')
    ap.add_argument('flows', nargs='*', help='names of FLOWS (default all)')
    args = ap.parse_args()
    checks = Checks(args.v)
    null_crashes()
    print(f'NULL instance, not compared (the vendor dereferences it): {sorted(CRASH)}')
    ours = args.ours
    for name, flow in FLOWS.items():
        if args.flows and name not in args.flows:
            continue
        vw, vb, verr = run(cw.STOCK_KO, flow)
        ow, ob, oerr = run(str(ours), flow)
        checks.eq(f'{name}: error', verr, oerr)
        # one check per border entry, up to the first difference; the rest of a run that parted counts as failed
        n = next((i for i, (a, b) in enumerate(zip(vb, ob)) if a != b), min(len(vb), len(ob)))
        checks.ok += n
        if n < max(len(vb), len(ob)):
            checks.bad += max(len(vb), len(ob)) - n
            print(f'FAIL {name}: border entry {n} of {len(vb)} / {len(ob)}\n       vendor {str(vb[n:n + 1])[:500]}'
                  f'\n       ours   {str(ob[n:n + 1])[:500]}')
            words(vb[n:], ob[n:])
    print(f'vdec compare: {checks.ok} passed, {checks.bad} failed')
    return bool(checks.bad)


if __name__ == '__main__':
    sys.exit(main())
