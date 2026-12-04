#!/usr/bin/env python3
"""Compare Wave5 encoder commands with the stock host library in codec_world.

usage: mhal_codec_w5enc_compare.py [--ours KO] [--verbose]   (--ours: our full mhal.ko)
"""
import argparse
from pathlib import Path
import struct
import sys

from unicorn import UC_HOOK_CODE
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3

import codec_layout as layout
import codec_world as cw
from mhal_codec_w5_compare import Checks


HERE = Path(__file__).resolve().parent
OURS = HERE.parents[2] / 'kmods/microcam-mhal/mhal.ko'
ARG_REGS = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)
NON_ARGS = {cw.R_CMD, cw.R_BUSY, cw.R_SUCCESS, 0x110, *cw.INST_REGS.values()}

# Offsets in the stock EncParam, read at VPU_EncStartOneFrame. The first
# word points to a FrameBuffer. The force controls and source index are inline.
PIC_INPUT = {
    'bs_vpu': 0x14, 'bs_size': 0x18, 'force_skip': 0x08, 'force_idr': 0x0c,
    'force_qp_on': 0x20, 'force_qp_i': 0x24, 'force_qp_p': 0x28,
    'force_qp_b': 0x2c, 'force_type_on': 0x30, 'force_type': 0x34,
    'src_idx': 0x38, 'src_end': 0x3c, 'longterm_ref': 0x68, 'longterm_use': 0x6c,
    'user_vpu': 0xf0, 'sei_vpu': 0xf8, 'map_vpu': 0x104, 'map_kinds': 0x94, 'bs_flags': 0xe8,
}


class Trace(cw.World):
    def __init__(self, path=cw.STOCK_KO, **options):
        self.pending_writes = {}
        self.commands = []
        self.locked = False
        self.require_lock = False
        super().__init__(path, **options)

    def _vpu_write(self, env, addr, size, val):
        off = addr - cw.VPU_VA
        if 0x100 <= off < 0x200 and off not in NON_ARGS:
            self.pending_writes[off] = val
        super()._vpu_write(env, addr, size, val)

    def _issue(self, port):
        if self.require_lock and not self.locked:
            raise RuntimeError('command submitted without the window lock')
        cmd, writes = self.vpu(cw.R_CMD), self.pending_writes
        payloads = []
        if cmd == 0x200 and writes.get(0x104) == 0x10:
            payloads.append((writes.get(0x188, 0), writes.get(0x18c, 0)))
        elif cmd == 0x100:
            for addr_reg, control_reg in ((0x180, 0x184), (0x190, 0x194)):
                ctrl = writes.get(control_reg, 0)
                if ctrl & 1:
                    payloads.append((writes.get(addr_reg, 0), ctrl >> 16))
        memory = [(addr, self.ko.read(addr, length)) for addr, length in payloads if addr and length]
        self.commands.append((cmd, self.vpu(0x110), writes, memory))
        self.pending_writes = {}
        super()._issue(port)

    def watch(self, *names):
        result = {}

        def entry(u, _addr, _size, fn):
            args = tuple(u.reg_read(r) for r in ARG_REGS)
            result.setdefault(fn, []).append(args)

        for fn in names:
            addr = self.ko.syms[fn] & ~1
            self.u.hook_add(UC_HOOK_CODE, entry, fn, begin=addr, end=addr)
        return result


    def call(self, fn, args=(), limit=40_000_000):
        if self.in_irq:
            return self.env.call_in_irq(fn, args, limit=limit)
        return super().call(fn, args, limit)

    def lock(self):
        if self.locked:
            raise RuntimeError('recursive command window lock')
        self.locked = True
        return 0

    def unlock(self):
        if not self.locked:
            raise RuntimeError('command window unlocked twice')
        self.locked = False
        return 0


def paired(ko):
    w = Trace(ko, extra_handlers={
        'codec_log_on': lambda m, a: 0, '_raw_spin_lock_irqsave': lambda m, a: w.lock(),
        '_raw_spin_unlock_irqrestore': lambda m, a: w.unlock(),
    })
    cw.stand_in(w.env, {'codec_log_on': w.ko.h['codec_log_on']})	# core's, in the full module
    w.require_lock = True
    return w


def reset_mark(stock, ours, on):
    """The device in a codec reset or not: the vendor's device-info byte +0x11c, ours w5's own variable."""
    stock.ko.write(stock.call('codec3_get_device_info', (0,)) + 0x11c, bytes([on]))
    ours.ko.write(ours.ko.syms['in_reset'], bytes([on]))


def allocate(w, layouts, name, values):
    """The struct past its last field's offset in the built layout (room for that field), the given fields set."""
    data = bytearray((max(layouts[name].values()) + 0x100) & ~3)
    for field, value in values.items():
        offset = layout.field_off(layouts[name], field)
        struct.pack_into('<I', data, offset, value & 0xffffffff)
    return w.ko.alloc(data)


CODEC_STD = {0: 0, 12: 1}     # the stock's coding-standard number → ours (enum codec_std)


def stock_cfg(raw):
    def word(offset):
        return struct.unpack_from('<I', raw, offset)[0]

    output = {
        f: word(off)
        for f, _, group, _, off in layout.pairs('enc_cfg')
        if group and off is not None and f not in ('gop', 'fixed_ratio', 'pu_delta', 'pu_intra_delta', 'cu_delta')
    }
    for i in range(8):
        output[f'fixed_ratio[{i}]'] = word(0x130 + 4 * i)
    for i in range(12):
        output[f'pu_intra_delta[{i}]'] = word(0x2d0 + 4 * i)
    for i in range(9):
        output[f'cu_delta[{i}]'] = word(0x300 + 4 * i)
    for i in range(4):
        output[f'pu_delta[{i}]'] = word(0x2c0 + 4 * i)
    output['gop_pics'] = word(0x160)
    output['codec'] = CODEC_STD[output['codec']]
    return output


def picture_args(stock, arg):
    values = {f: stock.ko.u32(arg + off) for f, off in PIC_INPUT.items()}
    src = stock.ko.u32(arg)
    values.update(src_y=stock.ko.u32(src), src_cb=stock.ko.u32(src + 4), src_cr=stock.ko.u32(src + 8),
                  src_stride=stock.ko.u32(src + 0x2c), user_len=stock.ko.u32(arg + 0xec) >> 16,
                  sei_len=stock.ko.u32(arg + 0xf4) >> 16)
    return values


def setup(w, codec, ring_ref, ring_in=0):
    cw.probe(w)
    step = cw.Step(w)
    prefix = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
    width, height = (1920, 1080) if ring_ref else (1920, 1088)
    fb_count = 2
    if codec and ring_ref:
        width, height, fb_count = 1024, 576, 4
    w.seq_answer = {0x1dc: 1, 0x11c: fb_count, 0x120: 1}
    w.script[(0x4000, 0x40)] = [w.seq_answer.copy()]
    _, inst = cw.enc_open(w, step, prefix, codec, width, height)
    if ring_ref:
        step(prefix + 'SetParam', inst, 0x8003000f, cw.vstruct(0xc, 1, 1))
    if ring_in:		# ring input, its sub-mode: CREATE_INSTANCE carries both
        step(prefix + 'SetParam', inst, 0x80030015, cw.vstruct(0x10, 1, 2, ring_in))
    calls = w.watch('VPU_EncIssueSeqInit', 'VPU_EncStartOneFrame', 'VPU_EncGiveCommand', 'Wave5VpuEncRegisterFramebuffer')
    cfg_raw = []

    def before_seq(u, _addr, _size, _data):
        handle = u.reg_read(UC_ARM_REG_R0)
        op = w.ko.u32(w.ko.u32(handle + 0x20))
        cfg_raw.append(w.ko.read(op, 0x498))

    entry = w.ko.syms['VPU_EncIssueSeqInit'] & ~1
    w.u.hook_add(UC_HOOK_CODE, before_seq, begin=entry, end=entry)
    seq_result = layout.at_return(w, 'VPU_EncCompleteSeqInit', lambda u, a: w.ko.read(a[1], 0x1c))
    w.commands.clear()
    w.pending_writes.clear()
    step(prefix + 'SetParam', inst, 0x80030004, cw.vstruct(0x100, 1))
    start = list(w.commands)
    handle = calls['VPU_EncIssueSeqInit'][0][0]
    bufs = (w.mma_alloc('mi_in', width * ((height + 15) & ~15) * 3 // 2), w.mma_alloc('mi_bs', 0x100000),
            w.mma_alloc('imi_sram', cw.SRAM_SIZE))
    w.commands.clear()
    w.script[0x100] = [{0x1e0: 0x20003}]
    frame = bytearray(cw.enc_input(bufs, 0, width, (height + 15) & ~15))
    if ring_in:
        struct.pack_into('<H', frame, 0x1c, (height + 15) & ~15)	# the ring window: the whole picture
    step(prefix + 'EncodeOneFrame', inst, bytes(frame))
    return prefix, inst, handle, cfg_raw[0], start, calls, seq_result[1]


def compare(checks, ours, name, commands, fn, args, expected=0):
    ours.commands.clear()
    ours.pending_writes.clear()
    for _, _, _, memory in commands:
        for addr, data in memory:
            ours.ko.write(addr, data)
    ret = ours.call(fn, args)
    checks.eq(f'{name} return', expected, ret)
    checks.eq(f'{name} command count', len(commands), len(ours.commands))
    for n, ((cmd, idx, writes, memory), (actual, actual_idx, actual_writes, actual_memory)) in enumerate(
            zip(commands, ours.commands)):
        label = f'{name} command {n} ({cmd:#x})'
        checks.eq(f'{label} code and instance', (cmd, idx), (actual, actual_idx))
        if memory or actual_memory:
            checks.eq(f'{label} firmware payloads', memory, actual_memory)
        for reg in sorted(writes.keys() | actual_writes.keys()):
            checks.eq(f'{label} arg {reg:#x}', writes.get(reg), actual_writes.get(reg))
    return ret


def fb_input(fb):
    """w5enc_fbs from the stock's SET_FB commands, one per group of frames."""
    f = fb[0][2]
    args = {'count': (fb[-1][2][0x120] & 0xff) + 1, 'stride': f[0x118] & 0xffff, 'height': f[0x11c] & 0xffff,
            'fb_kind': 1, 'ring_ref': f[0x1dc] & 1, 'sub_sampled': f[0x12c], 'sub_sampled_size': f[0x130],
            'ring_luma': f[0x1a4] + 1 - f[0x134] if f[0x1dc] & 1 else 0}
    for _, _, g, _ in fb:
        first = g[0x120] >> 8
        for i in range(first, (g[0x120] & 0xff) + 1):
            for name, reg in (('luma', 0x134), ('chroma', 0x138), ('fbc_y', 0x13c), ('fbc_c', 0x140), ('mv', 0x1b4)):
                args[f'{name}[{2 * i}]'] = g[reg + (i - first) * (4 if name == 'mv' else 0x10)]
    return args


def case(checks, ko, layouts, codec, ring_ref, ring_in=0, frames=None):
    stock = Trace()
    prefix, inst, handle, cfg_raw, start, calls, seq_raw = setup(stock, codec, ring_ref, ring_in)
    ours = paired(ko)
    state = allocate(ours, layouts, 'w5enc_state', {'idx': stock.inst_index()})
    settings = stock_cfg(cfg_raw)
    cfg = allocate(ours, layouts, 'enc_cfg', settings)
    # The vendor GOP record starts with its size, followed by the first picture.
    for i in range(settings['gop_pics']):
        pic = struct.unpack_from('<7I', cfg_raw, 0x164 + 28 * i)
        t, poc, qp, refs, l0, l1, tid = pic
        ours.ko.write(cfg + layouts['enc_cfg']['gop'] + 28 * i, struct.pack('<7I', t, poc, qp, l0, l1, tid, refs))

    create = next(x for x in start if x[0] == 8)
    fb = [x for x in start if x[0] == 0x80]	# one SET_FB per group of frames
    c = create[2]
    f = fb[0][2]
    bufs = allocate(ours, layouts, 'w5enc_bufs', {
        'work_vpu': c[0x114], 'work_size': c[0x118], 'task_vpu': f[0x1d4],
        'task_size': f[0x1d8], 'sram_base': c[0x140], 'sram_size': c[0x144],
        'queue_depth': c[0x13c] + 1,
    })
    compare(checks, ours, 'create', [create], 'w5enc_create', (state, cfg, bufs))
    compare(checks, ours, 'stream on', [], 'w5enc_stream_on', (state,))
    compare(checks, ours, 'init seq', [x for x in start if x[0] == 0x200],
            'w5enc_init_seq', (state, cfg))
    ours.script[(0x4000, 0x40)] = [stock.seq_answer.copy()]
    seq = allocate(ours, layouts, 'w5enc_seq', {})
    compare(checks, ours, 'seq info', [x for x in start if x[0] == 0x4000], 'w5enc_seq_info', (state, seq))
    for i, name in enumerate(('min_fb', 'min_src', 'max_latency', 'err', 'warn')):
        checks.eq(f'seq info {name}', struct.unpack_from('<I', seq_raw, i * 4)[0],
                  ours.ko.u32(seq + layouts['w5enc_seq'][name]))
    compare(checks, ours, 'set fb', fb, 'w5enc_set_fb', (state, allocate(ours, layouts, 'w5enc_fbs', fb_input(fb))))

    change, pic = stock.commands
    v = change[2]
    for name, value in (('change', v[0x118]), ('vui_len', v[0x18c])):
        ours.ko.write(cfg + layouts['enc_cfg'][name], struct.pack('<I', value))
    compare(checks, ours, 'param change', [change], 'w5enc_change', (state, cfg, v[0x188], 0))

    arg = calls['VPU_EncStartOneFrame'][0][1]
    pic_args = picture_args(stock, arg)
    v = pic[2]
    pic_args.update(ring_on=v[0x1a4] >> 28, ring_lines=v[0x198] & 0xffff, ring_start=v[0x198] >> 16)
    compare(checks, ours, 'sram', [], 'w5enc_sram', (state, v[0x1a0], v[0x1a4] & 0x0fffffff))
    pic_param = allocate(ours, layouts, 'enc_pic', pic_args)
    ours.script[0x100] = [{0x1e0: stock.vpu(0x1e0)}]
    compare(checks, ours, 'picture', [pic], 'w5enc_encode', (state, pic_param))
    if not pic_args['ring_on']:
        # without the input ring the SRAM words stay zero, whatever SRAM the instance has (Wave5VpuEncode)
        compare(checks, ours, 'sram of the instance', [], 'w5enc_sram', (state, c[0x140], c[0x144]))
        ours.script[0x100] = [{0x1e0: stock.vpu(0x1e0)}]
        compare(checks, ours, 'picture without the ring, the instance with SRAM', [pic], 'w5enc_encode',
                (state, pic_param))
        compare(checks, ours, 'sram', [], 'w5enc_sram', (state, v[0x1a0], v[0x1a4] & 0x0fffffff))
    pending, reports = (ours.ko.alloc(bytes(4)) for _ in range(2))
    stock_queue = stock.ko.alloc(bytes(8))
    stock_ret = stock.call('VPU_EncGiveCommand', (handle, 0x46, stock_queue))
    compare(checks, ours, 'queue', [], 'w5enc_queue', (state, pending, reports), stock_ret)
    checks.eq('queue count', stock.ko.u32(stock_queue), ours.ko.u32(pending))
    checks.eq('report count', stock.ko.u32(stock_queue + 4), ours.ko.u32(reports))

    stock.commands.clear()
    stock.pending_writes.clear()
    bs_answer = {0x114: 0x65001234, 0x118: 0x65043210}
    stock.script[(0x4000, 6)] = [bs_answer.copy()]
    ours.script[(0x4000, 6)] = [bs_answer.copy()]
    bs_calls = stock.watch('VPU_BitstreamBufGet')
    bs_outputs = layout.at_return(stock, 'VPU_BitstreamBufGet',
                                  lambda u, a: tuple(stock.ko.u32(p) for p in bs_calls['VPU_BitstreamBufGet'][-1][1:3]))
    stock.raise_irq(0x8000, (stock.inst_index(),))
    rd, wr = (ours.ko.alloc(bytes(8)) for _ in range(2))
    ours.in_irq = True
    ours.call('w5_op_begin', (0xffffffff,))
    compare(checks, ours, 'bitstream IRQ query', stock.commands, 'w5enc_bs', (state, 1, rd, wr))
    ours.call('w5_op_end')
    ours.in_irq = False
    checks.eq('sleeps during bitstream IRQ', stock.env.irq_sleeps, ours.env.irq_sleeps)
    checks.eq('bitstream IRQ pointers', bs_outputs[1], (ours.ko.u32(rd), ours.ko.u32(wr)))

    report = layout.planted('enc_out', 0)
    report[0x12c] = 0
    stock.script[(0x4000, 2)] = [report.copy()]
    ours.script[(0x4000, 2)] = [report.copy()]
    stock_result = stock.ko.alloc(bytes(0x140))
    stock.commands.clear()
    stock.pending_writes.clear()
    stock_ret = stock.call('VPU_EncGetOutputInfo', (handle, stock_result))
    result = allocate(ours, layouts, 'enc_result', {})
    compare(checks, ours, 'picture result', stock.commands, 'w5enc_result', (state, result), stock_ret)
    for field, oo, group, _, off in layout.pairs('enc_result'):
        if not group or off is None:
            continue
        for n in range(7 if field == 'tick' else 1):
            checks.eq(f'picture result {field}[{n}]', stock.ko.u32(stock_result + off + n * 4),
                      ours.ko.u32(result + oo + n * 4))

    # Compare a picture whose QPs and user data differ from the wrapper defaults.
    raw = stock.ko.read(arg, 0x110)
    varied = bytearray(raw)
    for offset, value in ((0x20, 1), (0x24, 23), (0x28, 31), (0x2c, 39),
                          (0x30, 1), (0x34, 2), (0x94, 0x93), (0xec, 0x90001),
                          (0xe8, 0x10100), (0xf0, 0x64000a00), (0x104, 0x75123450)):
        struct.pack_into('<I', varied, offset, value)
    stock.ko.write(0x64000a00, b'W5 ENCODE')
    variation = stock.ko.alloc(varied)
    alt_args = pic_args | picture_args(stock, variation)
    alternate = allocate(ours, layouts, 'enc_pic', alt_args)
    stock.commands.clear()
    stock.pending_writes.clear()
    # The previous write to 0x120 must survive when the picture contributes no
    # bit 7 of its own. Start from a distinct word with both stream bits clear.
    for world in (stock, ours):
        world.vpu_set(0x120, 0x2021)
    stock_ret = stock.call('VPU_EncStartOneFrame', (handle, variation))
    compare(checks, ours, 'picture with forced QPs, custom map and user data', stock.commands,
            'w5enc_encode', (state, alternate), stock_ret)

    # A legacy byte order and packed source format use different register codes.
    open_param = next(a[2] for a in calls['VPU_EncGiveCommand'] if a[1] == 0x42)
    fmt_fields = {'source_endian': 2, 'packed_fmt': 2}
    fmt_saved = []
    for name, oo, _, _, off in layout.pairs('enc_cfg'):
        if name in fmt_fields:
            fmt_saved.append((oo, off, stock.ko.read(open_param + off, 4)))
            raw = struct.pack('<I', fmt_fields[name])
            stock.ko.write(open_param + off, raw)
            ours.ko.write(cfg + oo, raw)
    stock.commands.clear()
    stock.pending_writes.clear()
    ret = stock.call('VPU_EncStartOneFrame', (handle, arg))
    compare(checks, ours, 'packed source format', stock.commands, 'w5enc_encode', (state, pic_param), ret)
    for oo, off, raw in fmt_saved:
        stock.ko.write(open_param + off, raw)
        ours.ko.write(cfg + oo, raw)

    for reason in (1, 0x800, 0x1000, 0x40):
        stock.commands.clear()
        stock.pending_writes.clear()
        stock.fail[0x100] = [reason]
        ours.fail[0x100] = [reason]
        stock_ret = stock.call('VPU_EncStartOneFrame', (handle, arg))
        compare(checks, ours, f'picture fail {reason:#x}', stock.commands,
                'w5enc_encode', (state, pic_param), stock_ret)

        stock.commands.clear()
        stock.pending_writes.clear()
        stock.fail[(0x4000, 2)] = [reason]
        ours.fail[(0x4000, 2)] = [reason]
        stock_ret = stock.call('VPU_EncGetOutputInfo', (handle, stock_result))
        compare(checks, ours, f'result fail {reason:#x}', stock.commands,
                'w5enc_result', (state, result), stock_ret)

    # a report with error 0x100 answers W5_VLC_FULL, another error W5_FAIL (Wave5VpuEncGetResult)
    for err in (0x100, 0x456):
        stock.commands.clear()
        stock.pending_writes.clear()
        failed = dict(report)
        failed.update({0x1dc: 0, 0x1d8: err})
        stock.script[(0x4000, 2)] = [failed.copy()]
        ours.script[(0x4000, 2)] = [failed.copy()]
        stock_ret = stock.call('Wave5VpuEncGetResult', (handle, stock_result))
        compare(checks, ours, f'result error {err:#x}', stock.commands, 'w5enc_result', (state, result), stock_ret)

    # VUI's address and the advanced RC settings have different storage.
    changes = {'change': 0x716, 'intra_period': 47, 'fps_info': 25, 'bitrate': 2750000,
               'vbv_size': 840, 'rc_submode': 2, 'qp_min_i': 17, 'qp_max_i': 41,
               'qp_min_p': 19, 'qp_max_p': 43, 'qp_min_b': 21, 'qp_max_b': 45,
               'ip_qp_delta': -3, 'max_ip_prop': 11, 'max_i_size': 0x12000,
               'max_p_size': 0x8000, 'gradient_level': 2, 'change_pos': 67,
               'min_still_percent': 31, 'motion_sensitivity': 79, 'avbr_motion_resp': 6,
               'avbr_md_down_ratio': 3, 'avbr_still_comp': 2}
    byte_fields = {'avbr_motion_resp', 'avbr_md_down_ratio', 'avbr_still_comp'}
    for name, oo, _, _, off in layout.pairs('enc_cfg'):
        if name in changes:
            val = changes[name] & 0xffffffff
            data = bytes((val,)) if name in byte_fields else struct.pack('<I', val)
            stock.ko.write(open_param + off, data)
            ours.ko.write(cfg + oo, struct.pack('<I', val))
    stock.commands.clear()
    stock.pending_writes.clear()
    ret = stock.call('VPU_EncGiveCommand', (handle, 0x42, open_param))
    compare(checks, ours, 'streaming RC change', stock.commands, 'w5enc_change', (state, cfg, 0, 0), ret)

    stock.commands.clear()
    stock.pending_writes.clear()
    addr, room = 0x65020000, 0x4000
    # The vendor wrapper passes the room word before the address.
    ret = stock.call('VPU_EncUpdateNewBitstreamBuffer', (handle, room, addr))
    compare(checks, ours, 'update bitstream', stock.commands, 'w5enc_bs_update', (state, 0, addr, 0, room), ret)

    stock.commands.clear()
    stock.pending_writes.clear()
    header = stock.ko.alloc(struct.pack('<6I', addr, room, 3, 0, 0, 0))
    ret = stock.call('Wave5VpuEncGetHeader', (handle, header))
    compare(checks, ours, 'header', stock.commands, 'w5enc_header', (state, 3, addr, 0, room), ret)

    stock.commands.clear()
    stock.pending_writes.clear()
    stock.script[(0x4000, 0x61)] = [{0x114: 0x7201a9}]
    ours.script[(0x4000, 0x61)] = [{0x114: 0x7201a9}]
    debug = stock.ko.alloc(bytes(4))
    ours_debug = ours.ko.alloc(bytes(4))
    ret = stock.call('VPU_EncGiveCommand', (handle, 0x4b, debug))
    compare(checks, ours, 'debug query', stock.commands, 'w5enc_debug', (state, ours_debug), ret)
    checks.eq('debug result', stock.ko.u32(debug), ours.ko.u32(ours_debug))

    stock.commands.clear()
    stock.pending_writes.clear()
    stock.fail[(0x4000, 0x61)] = [0x1000]
    ours.fail[(0x4000, 0x61)] = [0x1000]
    ret = stock.call('VPU_EncGiveCommand', (handle, 0x4b, debug))
    compare(checks, ours, 'debug refusal', stock.commands, 'w5enc_debug', (state, ours_debug), ret)
    checks.eq('debug result after refusal', stock.ko.u32(debug), ours.ko.u32(ours_debug))

    stock.commands.clear()
    stock.pending_writes.clear()
    seq_error = {0x1dc: 0, 0x1d8: 0x456, 0x11c: 5, 0x120: 3, 0x16c: 2}
    stock.script[(0x4000, 0x40)] = [seq_error.copy()]
    ours.script[(0x4000, 0x40)] = [seq_error.copy()]
    stock_seq = stock.ko.alloc(bytes(0x34))
    ret = stock.call('VPU_EncCompleteSeqInit', (handle, stock_seq))
    compare(checks, ours, 'seq result failure', stock.commands, 'w5enc_seq_info', (state, seq), ret)
    for i, name in enumerate(('min_fb', 'min_src', 'max_latency', 'err', 'warn')):
        checks.eq(f'seq failure {name}', stock.ko.u32(stock_seq + i * 4),
                  ours.ko.u32(seq + layouts['w5enc_seq'][name]))

    # a refused custom GOP does not stop the sequence: its SET_PARAM follows (Wave5VpuEncInitSeq)
    op = stock.ko.u32(stock.ko.u32(handle + 0x20))
    saved = stock.ko.read(op + 0xbc, 4), stock.ko.read(op + 0x160, 4)
    ours_saved = [ours.ko.read(cfg + layouts['enc_cfg'][n], 4) for n in ('gop_preset', 'gop_pics')]
    for world, preset, pics in ((stock, op + 0xbc, op + 0x160),
                                (ours, cfg + layouts['enc_cfg']['gop_preset'], cfg + layouts['enc_cfg']['gop_pics'])):
        world.ko.write(preset, bytes(4))
        world.ko.write(pics, struct.pack('<I', 1))
        world.fail[0x200] = [2]
    stock.commands.clear()
    stock.pending_writes.clear()
    ret = stock.call('Wave5VpuEncInitSeq', (handle,))
    compare(checks, ours, 'init seq after a refused custom GOP', stock.commands, 'w5enc_init_seq', (state, cfg), ret)
    stock.ko.write(op + 0xbc, saved[0])
    stock.ko.write(op + 0x160, saved[1])
    for n, raw in zip(('gop_preset', 'gop_pics'), ours_saved):
        ours.ko.write(cfg + layouts['enc_cfg'][n], raw)

    # a close while the codec is reset leaves the firmware alone: the VPU's clocks are off (VPU_EncClose, §9)
    stock.commands.clear()
    stock.pending_writes.clear()
    reset_mark(stock, ours, 1)
    ret = stock.call('VPU_EncClose', (handle, handle))
    compare(checks, ours, 'destroy during a reset', stock.commands, 'w5enc_destroy', (state,), ret)
    reset_mark(stock, ours, 0)

    stock.commands.clear()
    stock.pending_writes.clear()
    cw.Step(stock)(prefix + 'SetParam', inst, 0x80030005, cw.vstruct(0x100, 1))
    compare(checks, ours, 'destroy', stock.commands, 'w5enc_destroy', (state,))
    if frames:
        # last, as it changes the stock instance: the MHAL wrapper takes at most five frames, more go to the stock's
        # SET_FB function directly, its own arguments with the count raised (the tables past the fifth frame hold what
        # they hold; ours gets the same)
        stock.commands.clear()
        stock.pending_writes.clear()
        stock.call('Wave5VpuEncRegisterFramebuffer', (*calls['Wave5VpuEncRegisterFramebuffer'][0], frames))
        many = list(stock.commands)
        compare(checks, ours, f'set fb, {frames} frames', many, 'w5enc_set_fb',
                (state, allocate(ours, layouts, 'w5enc_fbs', fb_input(many))))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ours', default=str(OURS), help='our full mhal.ko')
    parser.add_argument('--verbose', action='store_true')
    options = parser.parse_args()
    for name in ('w5enc_state', 'w5enc_bufs', 'w5enc_seq', 'w5enc_fbs', 'enc_pic'):
        layout.MAP[name] = ''
    layouts = layout.ours()
    checks = Checks(options.verbose)
    for codec in (0, 1):
        # eight frames: two SET_FB groups (seven and one)
        for ring_ref, ring_in, frames in ((0, 0, None), (1, 0, None), (0, 2, None), (1, 0, 8)):
            print(('H.264', 'H.265')[codec], f'ring references {ring_ref}', f'ring input {ring_in}',
                  f'frames {frames}' if frames else '')
            case(checks, options.ours, layouts, codec, ring_ref, ring_in, frames)
    print(f'w5enc compare: {checks.ok} passed, {checks.bad} failed')
    return bool(checks.bad)


if __name__ == '__main__':
    sys.exit(main())
