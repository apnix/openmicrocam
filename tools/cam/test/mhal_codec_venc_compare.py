#!/usr/bin/env python3
"""Compare VENC with stock under codec_world.

usage: mhal_codec_venc_compare.py [--ours KO] [-v]   (--ours: our full mhal.ko)"""
import argparse
import struct
import sys
from pathlib import Path

import codec_world as cw
from mhal_codec_core_compare import probe
from mhal_codec_vdec_compare import BORDER, Flow, Ours as Group, runs_as_sets, norm
from mhal_codec_w5enc_compare import Trace
from mhal_codec_w5_compare import Checks

OURS = Path(__file__).resolve().parents[3] / 'kmods/microcam-mhal/mhal.ko'


class EncoderTrace(Trace):
    def _issue(self, port):
        super()._issue(port)
        if self.commands[-1][0] == 8:
            addr = self.vpu(0x114) + 0x20000
            self.rec('enc_options', self.norm(addr), self.ko.read(addr, 0x3c))


class Ours(EncoderTrace, Group):
    def __init__(self, module):
        real = cw.MhalEmu
        params = {f'mhal_param_venc_{name}': struct.pack('<I', value) for name, value in (
            ('change_rc_force_i', 1), ('rc_bitrate_tol', 6), ('rc_scene_recover', 0),
            ('gradient_model_lvl', 0), ('avbr_still_comp', 0), ('avbr_md_down_ratio', 0),
            ('avbr_motion_resp', 5),
        )}

        def emu(path, **kwargs):
            kwargs['extra_data'] = kwargs.get('extra_data', {}) | params
            kwargs['extra_handlers'].update({
                'seq_puts': lambda m, a: self.ko.h['seq_printf'](m, a),
            })
            return real(path, **kwargs)

        cw.MhalEmu = emu
        try:
            super().__init__(module)
        finally:
            cw.MhalEmu = real


OTP_CAP = {0x2e: 1, 0x26: 4}		# class 1 with the cap bit (core's otp_cap, mhal-vcodec.md §2.3)


def otp_flow(w, codec):
    """The OTP cap on: a rate over it refused by SetParam and by every EncodeOneFrame, then one under it encodes."""
    w._otp(OTP_CAP)
    w.call('drv_venc_init')
    probe(w)
    step = Flow(w)
    pre = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
    dev, inst = cw.enc_open(w, step, pre, codec, 1920, 1088)
    step(pre + 'SetParam', inst, 0x80030004, 0)
    idx = w.inst_index()
    b = (w.mma_alloc('input', 1920 * 1088 * 2), w.mma_alloc('output', 0x100000),
         w.mma_alloc('sram', cw.SRAM_SIZE))
    rc = (0x8000000c, 0x8001000a)[codec]
    reports(w, 1)
    # 1920 × 1088 × 120/1 and × 161/2 are over 0x9f60000 pixel/s (161/2 passes when the rate is divided first), × 30/1 under it
    for num, den in ((120, 1), (161, 2), (30, 1)):
        step(pre + 'SetParam', inst, rc, cw.vstruct(0xb0, 2, (1, 6)[codec], 30, 0, num, den, 4000000))
        step(pre + 'GetParam', inst, rc, cw.vstruct(0xb0, 2))
        step(pre + 'EncodeOneFrame', inst, cw.enc_input(b, 0, 1920, 1088))
    w.raise_irq(0x100, (idx,))
    step(pre + 'EncodeFrameDone', inst, bytes([0xa5]) * 0x58)
    step(pre + 'SetParam', inst, 0x80030005, 0)
    step(pre + 'DestroyInstance', inst)
    step(pre + 'DestroyDevice', dev)
    return inst, step.results, None


def otp_wrap(checks, codec, module):
    """The decided difference of the OTP rule : 3840 × 2160 × 259/1 wraps the vendor's signed 32-bit
    product, so it passes there; ours computes it in 64 bits and refuses."""
    rets = []
    for w in (EncoderTrace(cw.STOCK_KO), Ours(module)):
        w._otp(OTP_CAP)
        w.call('drv_venc_init')
        probe(w)
        step = Flow(w)
        pre = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
        dev, inst = cw.enc_open(w, step, pre, codec, 3840, 2160)
        rc = (0x8000000c, 0x8001000a)[codec]
        step(pre + 'SetParam', inst, rc, cw.vstruct(0xb0, 2, (1, 6)[codec], 30, 0, 259, 1, 4000000))
        rets.append(step.results[-1][1])
    checks.eq(f'{("H.264", "H.265")[codec]} OTP cap 4K 259/1 (decided: vendor 0, ours 8)', [0, 8], rets)


def init_seq_full(checks, codec, module):
    """The decided difference of INIT_SEQ's queue-full retries : the vendor issues it again without a
    sleep or a limit until the firmware takes it; ours 10 more times, 5 ms apart, then STREAM_ON fails. Each try is two
    SET_PARAMs, the custom GOP's and the sequence's, the first refused or not (Wave5VpuEncInitSeq); the firmware here
    refuses 24, the vendor's 13th try is taken."""
    got = []
    for w in (EncoderTrace(cw.STOCK_KO), Ours(module)):
        w.call('drv_venc_init')
        probe(w)
        step = Flow(w)
        pre = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
        dev, inst = cw.enc_open(w, step, pre, codec, 1920, 1088)
        w.fail[0x200] = [1] * 24		# SET_PARAM (INIT_SEQ) answered with the queueing failure
        step(pre + 'SetParam', inst, 0x80030004, cw.vstruct(0x100, 1))
        got.append((step.results[-1][1], sum(c[0] == 0x200 for c in w.commands)))
    checks.eq(f'{("H.264", "H.265")[codec]} INIT_SEQ queue full 24 times (decided: vendor STREAM_ON 0, its 13th try '
              'taken; ours refused after 11 tries)', [(0, 26), (3, 22)], got)


# (mem_cnt after EncodeOneFrame, after EncodeFrameDone, the file's writes) per frame, P P I P P: vendor, ours
DECIDED_ES = [[(8, 8, []), (9, 9, []), (10, 8, [32768]), (9, 7, [32768]), (7, 7, [])],
              [(8, 7, []), (8, 7, []), (8, 8, [32768]), (9, 7, [32768]), (7, 7, [])]]


def es_dump(checks, codec, module):
    """An ES dump of two frames asked for before a run of frames, and mem_cnt as the dump moves it, at each frame:
    after EncodeOneFrame, after EncodeFrameDone, the file writes. From an I frame both sides dump the same. The decided
    difference from mid-GOP : both start at the first I frame; the vendor keeps each earlier frame's
    piece counted and writes them first with the I frame's size, ours keeps none and writes the I frame."""
    for kinds, decided in (((0, 1, 1), False), ((1, 1, 0, 1, 1), True)):
        got = []
        for w in (EncoderTrace(cw.STOCK_KO), Ours(module)):
            w.call('drv_venc_init')
            probe(w)
            step = Flow(w)
            pre = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
            dev, inst = cw.enc_open(w, step, pre, codec, 1920, 1088)
            b = (w.mma_alloc('input', 1920 * 1088 * 2), w.mma_alloc('output', 0x100000),
                 w.mma_alloc('sram', cw.SRAM_SIZE))
            step(pre + 'EncodeOneFrame', inst, cw.enc_input(b, 0, 1920, 1088))
            step(pre + 'SetParam', inst, 0x80030004, cw.vstruct(0x100, 1))
            idx = w.inst_index()
            reports(w, len(kinds))
            for answer, kind in zip(w.script[(0x4000, 2)], kinds):
                answer[0x114], answer[0x124], answer[0x118] = b[1], kind, b[1] + 0x1000 * (kind + 1)
            w.fw[f'/emulator/es_dev00_chn{idx:02d}.es'] = b''
            text = f'vencout 0 {idx} 2 /emulator'.encode()
            step('dump_write' if isinstance(w, Ours) else 'VcodecProcWriteDumpDbg', 0, text + b'\0', len(text), 0)
            cnt = lambda: w.ko.u32(w.ko.syms['ven_mem_allc_release_cnt' if 'ven_mem_allc_release_cnt' in w.ko.syms else 'codec_mem_count'])
            frames = []
            for n in range(len(kinds)):
                step(pre + 'EncodeOneFrame', inst, cw.enc_input(b, n + 1, 1920, 1088))
                after_fire = cnt()
                w.raise_irq(0x100, (idx,))
                mark = len(w.log)
                step(pre + 'EncodeFrameDone', inst, bytes(0x58))
                frames.append((after_fire, cnt(), [e[2] for e in w.log[mark:] if e[0] == 'fs_write']))
            got.append(frames)
        label = f'{("H.264", "H.265")[codec]} ES dump, frame kinds {kinds}'
        if decided:
            checks.eq(f'{label} (decided: the vendor keeps and writes the earlier pieces)', DECIDED_ES, got)
        else:
            checks.eq(label, *got)


BUF_SIZES = ((720, 576, 1), (1000, 576, 0), (1280, 720, 0), (3840, 2160, 1))	# width, height, use_ring_ref


def sizes_flow(w, codec, width, height, ring_ref):
    """The reference, motion, compression-table and quarter-picture buffers STREAM_ON allocates at a size: a width
    16 past a multiple of 32 with the ring, a height not a multiple of 32, 4K."""
    w.call('drv_venc_init')
    probe(w)
    step = Flow(w)
    pre = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
    dev, inst = cw.enc_open(w, step, pre, codec, width, height)
    step(pre + 'SetParam', inst, 0x8003000f, cw.vstruct(0xc, 1, ring_ref))
    step(pre + 'SetParam', inst, 0x80030004, cw.vstruct(0x100, 1))
    step(pre + 'SetParam', inst, 0x80030005, 0)
    step(pre + 'DestroyInstance', inst)
    step(pre + 'DestroyDevice', dev)
    return inst, step.results, None


def queue_flow(w, codec):
    """The firmware refuses one picture command as queue full: EncodeOneFrame's return, no second command, then a
    picture that encodes."""
    w.call('drv_venc_init')
    probe(w)
    step = Flow(w)
    pre = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
    dev, inst = cw.enc_open(w, step, pre, codec, 1920, 1088)
    step(pre + 'SetParam', inst, 0x80030004, 0)
    idx = w.inst_index()
    b = (w.mma_alloc('input', 1920 * 1088 * 2), w.mma_alloc('output', 0x100000),
         w.mma_alloc('sram', cw.SRAM_SIZE))
    reports(w, 1)
    w.fail[0x100] = [1]				# ENC_PIC answered with the queueing failure
    step(pre + 'EncodeOneFrame', inst, cw.enc_input(b, 0, 1920, 1088))
    step(pre + 'CheckInstanceStatus', inst, bytes(4))
    step(pre + 'EncodeOneFrame', inst, cw.enc_input(b, 1, 1920, 1088))
    w.raise_irq(0x100, (idx,))
    step(pre + 'EncodeFrameDone', inst, bytes([0xa5]) * 0x58)
    step(pre + 'SetParam', inst, 0x80030005, 0)
    step(pre + 'DestroyInstance', inst)
    step(pre + 'DestroyDevice', dev)
    return inst, step.results, None


def sei_flow(w, codec):
    """SEI set before STREAM_ON: the header buffer taken at the first SetParam, one refused by its size too, and both
    payload types' parts written into it; then STREAM_ON and one picture."""
    w.call('drv_venc_init')
    probe(w)
    step = Flow(w)
    pre = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
    dev, inst = cw.enc_open(w, step, pre, codec, 1920, 1088)
    sei, size = ((0x8000000f, 0x2c), (0x8001000e, 0x60))[codec]
    step(pre + 'SetParam', inst, sei, cw.vstruct(size + 4, 1, 0))
    for kind in (0, 1):
        step(pre + 'SetParam', inst, sei, cw.vstruct(size, 1, kind, *range(0x11 + kind, 0x11 + kind + 9)))
    step(pre + 'SetParam', inst, 0x80030004, 0)
    idx = w.inst_index()
    b = (w.mma_alloc('input', 1920 * 1088 * 2), w.mma_alloc('output', 0x100000),
         w.mma_alloc('sram', cw.SRAM_SIZE))
    reports(w, 1)
    step(pre + 'EncodeOneFrame', inst, cw.enc_input(b, 0, 1920, 1088))
    w.raise_irq(0x100, (idx,))
    step(pre + 'EncodeFrameDone', inst, bytes([0xa5]) * 0x58)
    step(pre + 'SetParam', inst, 0x80030005, 0)
    step(pre + 'DestroyInstance', inst)
    step(pre + 'DestroyDevice', dev)
    return inst, step.results, None


def seq_flow(w, codec, not_ready, min_fb=None):
    """STREAM_ON with the sequence report not ready for the first queries: asked again after 3 ms, up to 30 times; or
    with a report asking for min_fb reference frames (more than five refused)."""
    w.call('drv_venc_init')
    probe(w)
    step = Flow(w)
    pre = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
    dev, inst = cw.enc_open(w, step, pre, codec, 1920, 1088)
    w.fail[(0x4000, 0x40)] = [0x800] * not_ready	# QUERY 0x40 refused: the report is not ready
    if min_fb:
        w.script[(0x4000, 0x40)] = [{0x1dc: 1, 0x11c: min_fb, 0x120: 1}]
    step(pre + 'SetParam', inst, 0x80030004, cw.vstruct(0x100, 1))
    step(pre + 'SetParam', inst, 0x80030005, 0)
    step(pre + 'DestroyInstance', inst)
    step(pre + 'DestroyDevice', dev)
    return inst, step.results, None


REASONS = ((0x8000, 0x2000, 0x800, 0x100), (0x8000, 0x800, 0x100, 0x2000, 0x8000))


def phase_flow(w, codec, reasons):
    """CheckInstanceStatus around each interrupt reason, as mi_venc polls it: the phase the firmware's event leaves;
    the bitstream query a partial piece makes after a low-latency one and after a full buffer."""
    w.call('drv_venc_init')
    probe(w)
    step = Flow(w)
    pre = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
    dev, inst = cw.enc_open(w, step, pre, codec, 1920, 1088)
    step(pre + 'SetParam', inst, 0x80030004, cw.vstruct(0x100, 1))
    idx = w.inst_index()
    b = (w.mma_alloc('input', 1920 * 1088 * 2), w.mma_alloc('output', 0x100000),
         w.mma_alloc('sram', cw.SRAM_SIZE))
    reports(w, 1)
    step(pre + 'EncodeOneFrame', inst, cw.enc_input(b, 0, 1920, 1088))
    step(pre + 'CheckInstanceStatus', inst, bytes(4))
    for reason in reasons:
        w.raise_irq(reason, (idx,))
        step(pre + 'CheckInstanceStatus', inst, bytes(4))
    step(pre + 'EncodeFrameDone', inst, bytes([0xa5]) * 0x58)
    step(pre + 'CheckInstanceStatus', inst, bytes(4))
    w.raise_irq(0x1000, (idx,))
    step(pre + 'CheckInstanceStatus', inst, bytes(4))
    step(pre + 'SetParam', inst, 0x80030005, 0)
    step(pre + 'DestroyInstance', inst)
    step(pre + 'DestroyDevice', dev)
    return inst, step.results, None


def stop_flow(w, codec, running):
    """STREAM_OFF while the firmware still runs a picture: DESTROY_INSTANCE refused (0x1000) `running` times."""
    w.call('drv_venc_init')
    probe(w)
    step = Flow(w)
    pre = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
    dev, inst = cw.enc_open(w, step, pre, codec, 1920, 1088)
    step(pre + 'SetParam', inst, 0x80030004, cw.vstruct(0x100, 1))
    w.fail[0x20] = [0x1000] * running
    step(pre + 'SetParam', inst, 0x80030005, 0)
    step(pre + 'DestroyInstance', inst)
    step(pre + 'DestroyDevice', dev)
    return inst, step.results, None


US_PER = {'CamOsUsSleep': 1, 'CamOsUsDelay': 1, 'CamOsMsSleep': 1000, 'CamOsMsDelay': 1000, 'msleep': 1000}


def sleeps(w):
    """Every sleep the flow made, in microseconds."""
    return [e[3] * US_PER[e[2]] for e in w.log if e[0] == 'sleep']


def reports(w, count):
    w.script[(0x4000, 2)] = [
        {**dict.fromkeys(range(0x114, 0x1e4, 4), 0),
         0x1dc: 1, 0x130: 1, 0x148: 22, 0x14c: 0x8000}
        for _ in range(count)
    ]


def flow(w, codec, real, *, protect=True):
    if not protect:
        w.ko.h['__enc_heap_name'] = lambda m, a: 1
    w.call('drv_venc_init')
    probe(w)
    step = Flow(w)
    pre = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
    dev, inst = cw.enc_open(w, step, pre, codec, 1920, 1088)
    run = lambda fn, *a: step(pre + fn, *a)
    b = (w.mma_alloc('input', 1920 * 1088 * 2), w.mma_alloc('output', 0x100000),
         w.mma_alloc('sram', cw.SRAM_SIZE))
    frame = cw.enc_input(b, 0, 1920, 1088)
    run('EncodeOneFrame', inst, frame)
    run('SetParam', inst, 0x80030004, cw.vstruct(0x100, 1))
    idx = w.inst_index()
    if not protect:
        run('SetParam', inst, 0x80030005, 0)
        run('DestroyInstance', inst)
        run('DestroyDevice', dev)
        return inst, step.results, None
    reports(w, 3)
    for answer in w.script[(0x4000, 2)]:
        answer[0x114] = b[1]
    for tag in ('vencin', 'vencout'):
        text = f'{tag} 0 {idx} 2 /emulator'.encode()
        step('dump_write' if real else 'VcodecProcWriteDumpDbg',
             0, text + b'\0', len(text), 0)
        step.results[-1] = ('dump setting', *step.results[-1][1:])

    bad = bytearray(frame)
    struct.pack_into('<I', bad, 0x3c, 1919)
    run('EncodeOneFrame', inst, bad)
    base = (0x80000000, 0x80010000)[codec]
    rc = base + (0xc, 0xa)[codec]
    run('SetParam', inst, rc, cw.vstruct(0xb0, 2, (1, 6)[codec], 30, 0, 30, 1, 5000000))
    run('GetParam', inst, rc, cw.vstruct(0xb0, 2))
    data = b'venc-compare metadata'
    run('SetParam', inst, base + (0xe, 0xc)[codec],
        cw.vstruct(0x10, 1, w.ko.alloc(data), len(data)))
    run('EncodeOneFrame', inst, frame)
    run('CheckInstanceStatus', inst, bytes(4))
    for reason in (0x8000, 0x800, 0x2000, 0x100):
        w.script[(0x4000, 6)] = [{0x114: b[1], 0x118: b[1] + 64}]
        w.raise_irq(reason, (idx,))
        if reason == 0x8000:
            run('EncodeAddOutBuff', dev, cw.vstruct(0x20, 1, b[1], 0, 0x10000))
    run('EncodeFrameDone', inst, bytes([0xa5]) * 0x58)
    run('EncodeOneFrame', inst, cw.enc_input(b, 1, 1920, 1088))
    w.raise_irq(0x100, (idx,), fire=False)
    result = run('GetEngStatus', dev, bytes([0xa5]) * 0x40)[1][1]
    # The address is the contract: it must be the handle returned by CreateInstance.
    step.results[-1][2][1] = result[:0x28] + struct.pack('<I', int(struct.unpack_from('<I', result, 0x28)[0] == inst)) + result[0x2c:]
    run('EncodeFrameDone', inst, bytes([0xa5]) * 0x58)
    w.raise_irq(0x1000, (idx,))
    run('EncodeFrameDone', inst, bytes([0xa5]) * 0x58)
    run('EncodeCancel', inst)
    run('IsrProc', dev)
    map_data = bytes(range(128))
    map_result = w.ko.alloc(bytes(4))
    run_map = w.call('MHAL_NEON_VENC_ACCMAP', [w.ko.alloc(map_data), len(map_data), map_result]), w.ko.u32(map_result)
    text_buf = w.ko.alloc(bytes(4096))
    command = b'minqpscaling_5_6\0'
    command_ptr = w.ko.alloc(command)
    seq = w.ko.alloc(bytes(64))
    fw_report = w.mma_addr(f'ven_work_ven_task_{idx}') + 0x20000
    w.ko.write(fw_report, struct.pack('<26H', *range(1, 27)))
    select = b'0 0\0'
    selection = w.ko.alloc(select)
    dev_seq = w.ko.alloc(bytes(64))
    if real:
        w.call('venc_proc_dev_show', [dev_seq, 0])
        store = w.call('venc_param_ctrl_store', [command_ptr, len(command) - 1])
        show = w.call('venc_param_ctrl_show', [text_buf])
        # the choice is core's (/proc/mhe/ctx_info, mhal_codec_core_compare); venc shows the chosen instance and
        # counts the blocks it showed, where stock's show returns 0
        ctx_write = len(select) - 1
        ctx_show = w.call('venc_proc_ctx_show', [seq, 0, 0]) - 1
    else:
        w.call('VencProcShowDevInfo', [dev_seq, 0])
        store = w.call('venc_param_set', [0, 0, command_ptr, len(command) - 1])
        show = w.call('venc_param_get', [0, 0, text_buf])
        ctx_write = w.call('VencProcWriteCtxInfo', [0, selection, len(select) - 1, 0])
        ctx_show = w.call('VencProcShowCtxInfo', [seq, 0])
    run('SetParam', inst, 0x80030005, 0)
    run('DestroyInstance', inst)
    run('DestroyDevice', dev)
    return inst, step.results, (run_map, store, show, w.ko.cstr(text_buf), ctx_write, ctx_show,
                                ''.join(w.seq_text.get(seq, ())),
                                [line for line in ''.join(w.seq_text.get(dev_seq, ())).splitlines(keepends=True) if line.startswith(('  H264 ', '  H265 '))])


def compare(checks, label, stock, ours, old, new):
    vi, results, misc = old
    oi, actual, ours_misc = new
    checks.eq(f'{label} export count', len(results), len(actual))
    for (name, ret, out, ins), (fn, rc, memory, input_new) in zip(results, actual):
        checks.eq(f'{label} {name} return', (name, ret), (fn, rc))
        for idx in out:
            if name.endswith('CreateInstance') or name.endswith('CreateDevice'):
                continue
            def changes(before, after):
                return [(i, b) for i, (a, b) in enumerate(zip(before, after)) if a != b]

            if ins[idx] == input_new[idx]:
                checks.eq(f'{label} {name} argument {idx}', out[idx].hex(), memory[idx].hex())
            else:
                checks.eq(f'{label} {name} argument {idx} writes',
                          changes(ins[idx], out[idx]), changes(input_new[idx], memory[idx]))
    labels = ('map sum', 'param store count', 'param show count', 'param show contents',
              'ctx write count', 'ctx show return', 'ctx show contents', 'dev info channel')
    if misc is not None:
        for key, expected, got in zip(labels, misc, ours_misc):
            checks.eq(f'{label} {key}', expected, got)
    for kind in ('event', 'reset_cb', 'mma_alloc', 'mma_free', 'enc_options', 'work flush', 'fs_open'):
        def log(w, inst):
            if kind == 'work flush':
                # the work buffer's cache flushes by either road (CamOsMemFlush, the consumer's flush): where, how much
                flushes = [(e[1], e[2], e[3]) if e[0] == 'memflush' else (e[1], e[3], e[4])
                           for e in w.log if e[0] in ('memflush', 'flush')]
                return [norm((kind,) + f, inst) for f in flushes if str(f[1]).startswith('ven_work')]
            log = w.log
            if kind == 'mma_free':	# grouped as the border sees them
                log = runs_as_sets([e[:4] + (0,) + e[5:] if e[0] == kind else e for e in log if e[0] in BORDER])
            return [norm(e, inst) for e in log if e[0] == kind]
        expected, got = log(stock, vi), log(ours, oi)
        checks.eq(f'{label} {kind} count', len(expected), len(got))
        for i, (a, b) in enumerate(zip(expected, got)):
            checks.eq(f'{label} {kind} {i}', a, b)

    checks.eq(f'{label} command count', len(stock.commands), len(ours.commands))
    for i, (a, b) in enumerate(zip(stock.commands, ours.commands)):
        cmd, inst, writes, payload = a
        cmd_new, inst_new, writes_new, payload_new = b
        prefix = f'{label} command {i} {cmd:#x}'
        checks.eq(prefix, (cmd, inst), (cmd_new, inst_new))
        for reg in sorted(writes.keys() | writes_new.keys()):
            checks.eq(f'{prefix} register {reg:#x}', stock.norm(writes.get(reg)) if reg in writes else None,
                      ours.norm(writes_new.get(reg)) if reg in writes_new else None)
        checks.eq(f'{prefix} buffer contents', [(stock.norm(p), data) for p, data in payload],
                  [(ours.norm(p), data) for p, data in payload_new])


def ltr_flow(w, codec):
    w.call('drv_venc_init')
    probe(w)
    step = Flow(w)
    pre = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
    dev, inst = cw.enc_open(w, step, pre, codec, 1920, 1088)
    step(pre + 'SetParam', inst, (0x80000002, 0x80010002)[codec], cw.vstruct(0x18, 1, 2, 5, 1, 0))
    step(pre + 'SetParam', inst, 0x80030004, 0)
    idx = w.inst_index()
    b = (w.mma_alloc('input', 1920 * 1088 * 2), w.mma_alloc('output', 0x100000),
         w.mma_alloc('sram', cw.SRAM_SIZE))
    reports(w, 8)
    for n in range(8):
        w.script[(0x4000, 2)][0][0x124] = int(n != 0)
        step(pre + 'EncodeOneFrame', inst, cw.enc_input(b, n, 1920, 1088))
        w.raise_irq(0x100, (idx,))
        step(pre + 'EncodeFrameDone', inst, bytes([0xa5]) * 0x58)
        step(pre + 'CheckInstanceStatus', inst, bytes(4))
    step(pre + 'SetParam', inst, 0x80030005, 0)
    step(pre + 'DestroyInstance', inst)
    step(pre + 'DestroyDevice', dev)
    return inst, step.results, None


def profile_flow(w, profiles):
    """H.264 at the first profile from STREAM_ON, then each next one set before a picture: the coding tools each
    brings (CABAC, the 8x8 transform) in the sequence and its changes."""
    w.call('drv_venc_init')
    probe(w)
    step = Flow(w)
    dev, inst = cw.enc_open(w, step, 'MHAL_MFE_', 0, 1920, 1088)
    step('MHAL_MFE_SetParam', inst, 0x8000000a, cw.vstruct(0xc, 1, profiles[0]))
    step('MHAL_MFE_SetParam', inst, 0x80030004, 0)
    idx = w.inst_index()
    b = (w.mma_alloc('input', 1920 * 1088 * 2), w.mma_alloc('output', 0x100000),
         w.mma_alloc('sram', cw.SRAM_SIZE))
    reports(w, len(profiles))
    for n, profile in enumerate(profiles[1:] + [None]):
        step('MHAL_MFE_EncodeOneFrame', inst, cw.enc_input(b, n, 1920, 1088))
        w.raise_irq(0x100, (idx,))
        step('MHAL_MFE_EncodeFrameDone', inst, bytes([0xa5]) * 0x58)
        if profile:
            step('MHAL_MFE_SetParam', inst, 0x8000000a, cw.vstruct(0xc, 1, profile))
    step('MHAL_MFE_SetParam', inst, 0x80030005, 0)
    step('MHAL_MFE_DestroyInstance', inst)
    step('MHAL_MFE_DestroyDevice', dev)
    return inst, step.results, None


def mblv_flow(w, codec, real):
    """The level rate control through venc_param_ctrl: off before STREAM_ON, then on and off again while streaming,
    a picture after each; the text read back after each (w.shown)."""
    w.call('drv_venc_init')
    probe(w)
    step = Flow(w)
    pre = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
    dev, inst = cw.enc_open(w, step, pre, codec, 1920, 1088)
    w.shown = []

    def ctrl(en):
        text = f'mblv_0_{en}'.encode()
        buf = w.ko.alloc(bytes(4096))
        if real:
            w.call('venc_param_ctrl_store', [w.ko.alloc(text + b'\0'), len(text)])
            w.call('venc_param_ctrl_show', [buf])
        else:
            w.call('venc_param_set', [0, 0, w.ko.alloc(text + b'\0'), len(text)])
            w.call('venc_param_get', [0, 0, buf])
        w.shown.append(w.ko.cstr(buf))

    ctrl(0)
    step(pre + 'SetParam', inst, 0x80030004, 0)
    idx = w.inst_index()
    b = (w.mma_alloc('input', 1920 * 1088 * 2), w.mma_alloc('output', 0x100000),
         w.mma_alloc('sram', cw.SRAM_SIZE))
    reports(w, 3)
    for n, en in enumerate((None, 1, 0)):
        if en is not None:
            ctrl(en)
        step(pre + 'EncodeOneFrame', inst, cw.enc_input(b, n, 1920, 1088))
        w.raise_irq(0x100, (idx,))
        step(pre + 'EncodeFrameDone', inst, bytes([0xa5]) * 0x58)
    step(pre + 'SetParam', inst, 0x80030005, 0)
    step(pre + 'DestroyInstance', inst)
    step(pre + 'DestroyDevice', dev)
    return inst, step.results, None


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--ours', default=str(OURS), help='our full mhal.ko')
    ap.add_argument('-v', action='store_true')
    args = ap.parse_args()
    checks = Checks(args.v)
    module = args.ours
    for codec, label in enumerate(('H.264', 'H.265')):
        stock, ours = EncoderTrace(cw.STOCK_KO), Ours(module)
        compare(checks, label, stock, ours, flow(stock, codec, False), flow(ours, codec, True))
        stock, ours = EncoderTrace(cw.STOCK_KO), Ours(module)
        compare(checks, f'{label} LTR', stock, ours, ltr_flow(stock, codec), ltr_flow(ours, codec))
        stock, ours = EncoderTrace(cw.STOCK_KO), Ours(module)
        compare(checks, f'{label} OTP cap', stock, ours, otp_flow(stock, codec), otp_flow(ours, codec))
        otp_wrap(checks, codec, module)
        init_seq_full(checks, codec, module)
        es_dump(checks, codec, module)
        for width, height, ring_ref in BUF_SIZES:
            stock, ours = EncoderTrace(cw.STOCK_KO), Ours(module)
            compare(checks, f'{label} buffers {width}x{height} ring {ring_ref}', stock, ours,
                    sizes_flow(stock, codec, width, height, ring_ref), sizes_flow(ours, codec, width, height, ring_ref))
        for not_ready in (2, 30):
            stock, ours = EncoderTrace(cw.STOCK_KO), Ours(module)
            case = f'{label} sequence report not ready {not_ready}x'
            compare(checks, case, stock, ours, seq_flow(stock, codec, not_ready), seq_flow(ours, codec, not_ready))
            checks.eq(f'{case} sleeps', sleeps(stock), sleeps(ours))
        for min_fb in (5, 6):
            stock, ours = EncoderTrace(cw.STOCK_KO), Ours(module)
            compare(checks, f'{label} sequence asks for {min_fb} reference frames', stock, ours,
                    seq_flow(stock, codec, 0, min_fb), seq_flow(ours, codec, 0, min_fb))
        for n, reasons in enumerate(REASONS):
            stock, ours = EncoderTrace(cw.STOCK_KO), Ours(module)
            compare(checks, f'{label} phase after each interrupt {n}', stock, ours, phase_flow(stock, codec, reasons),
                    phase_flow(ours, codec, reasons))
        for running in (1, 3):
            stock, ours = EncoderTrace(cw.STOCK_KO), Ours(module)
            case = f'{label} stop while a picture runs {running}x'
            compare(checks, case, stock, ours, stop_flow(stock, codec, running), stop_flow(ours, codec, running))
            checks.eq(f'{case} sleeps', sleeps(stock), sleeps(ours))
        stock, ours = EncoderTrace(cw.STOCK_KO), Ours(module)
        compare(checks, f'{label} SEI before STREAM_ON', stock, ours, sei_flow(stock, codec), sei_flow(ours, codec))
        stock, ours = EncoderTrace(cw.STOCK_KO), Ours(module)
        compare(checks, f'{label} level rate control', stock, ours, mblv_flow(stock, codec, False),
                mblv_flow(ours, codec, True))
        checks.eq(f'{label} level rate control shown', stock.shown, ours.shown)
        stock, ours = EncoderTrace(cw.STOCK_KO), Ours(module)
        compare(checks, f'{label} queue full', stock, ours, queue_flow(stock, codec), queue_flow(ours, codec))
    for profiles in ([100, 77, 100], [66, 100]):
        stock, ours = EncoderTrace(cw.STOCK_KO), Ours(module)
        compare(checks, f'H.264 profiles {profiles}', stock, ours, profile_flow(stock, profiles),
                profile_flow(ours, profiles))
    stock, ours = EncoderTrace(cw.STOCK_KO), Ours(module)
    compare(checks, 'H.264 (no protect heap)', stock, ours,
            flow(stock, 0, False, protect=False), flow(ours, 0, True, protect=False))
    print(f'venc compare: {checks.ok} passed, {checks.bad} failed')
    return bool(checks.bad)


if __name__ == '__main__':
    sys.exit(main())
