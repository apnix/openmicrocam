#!/usr/bin/env python3
"""Compare the decoder command window with the stock Wave5 host library.

usage: mhal_codec_w5dec_compare.py [--ours KO]   (--ours: our full mhal.ko)"""
import argparse
import struct
from pathlib import Path

from unicorn import UC_HOOK_CODE
from unicorn.arm_const import UC_ARM_REG_R1

import codec_layout as layout
import codec_world as cw
from mhal_codec_w5enc_compare import CODEC_STD, OURS, Trace, allocate, paired, reset_mark
from mhal_codec_w5enc_compare import compare as compare_commands
from mhal_codec_w5_compare import Checks

QUERY = 0x4000


def firmware_view(commands):
    """The commands as the firmware takes them: the report query (option 2) reads none of 0x114, 0x118, 0x11c, and a
    read-pointer query (option 5) right after one of the same instance answers the same and changes nothing."""
    out = []
    for cmd, idx, writes, memory in commands:
        option = writes.get(0x104)
        if cmd == QUERY and option == 2:
            writes = {reg: val for reg, val in writes.items() if reg not in (0x114, 0x118, 0x11c)}
        elif cmd == QUERY and option == 5 and out and out[-1][:2] == (QUERY, idx) and out[-1][2].get(0x104) == 5:
            continue
        out.append((cmd, idx, writes, memory))
    return out


def compare(checks, ours, name, commands, fn, args, expected=0):
    return compare_commands(checks, ours, name, firmware_view(commands), fn, args, expected)


def open_stock(stock, codec, mode, endian=0x10, reason=0):
    cw.probe(stock)
    step = cw.Step(stock)
    dev = cw.dec_dev(stock, step)
    out = stock.ko.alloc(bytes(4))
    step('MHAL_VDEC_CreateInstance', dev, codec, out)
    instance = stock.ko.u32(out)
    es_size = 0x200000
    es = stock.mma_alloc('vdec_es', es_size)
    calls = stock.watch('Wave5VpuBuildUpDecParam')
    entry = stock.ko.syms['Wave5VpuBuildUpDecParam'] & ~1

    def set_endian(cpu, _address, _size, _data):
        ptr = cpu.reg_read(UC_ARM_REG_R1)
        stock.ko.write(ptr + 0x3c, struct.pack('<I', endian))

    stock.u.hook_add(UC_HOOK_CODE, set_endian, begin=entry, end=entry)
    if reason:
        stock.fail[8] = [reason]
    stock.commands.clear()
    stock.pending_writes.clear()
    desc = cw.vstruct(0x40, 2, 0, 0, es, 0, es_size, 0, 0, 0, 0, 0, mode, 4, 3, 0)
    stock.call('MHAL_VDEC_StreamOn', (instance, stock.ko.alloc(desc)))
    handle, open_param, _, _ = calls['Wave5VpuBuildUpDecParam'][0]
    return instance, handle, open_param


def open_values(stock, ptr):
    raw = stock.ko.read(ptr, 0x6c)

    def word(offset):
        return struct.unpack_from('<I', raw, offset)[0]

    # The command work buffer comes from the stock allocator, outside DecOpenParam.
    work, = (addr for addr, entry in stock.mma.items() if entry[0] == f'vde_work_{stock.inst_index()}')
    # the stock numbers H.265 12, ours 1 (enum codec_std)
    return dict(codec=CODEC_STD[word(0)], es_vpu=word(4), es_size=word(8),
                input_mode=word(0x40), out_mode=word(0x68),
                work_vpu=work, work_size=stock.mma[work][2], stream_endian=word(0x3c), queue_depth=1,
                cbcr_interleave=word(0x24), temp_vpu=stock.mma_addr('vde_tmp_0'), temp_size=0x1000)


def configure_target(stock, path):
    target = paired(path)
    return target


def state_buffer(target, layouts, stock, open_param):
    params = allocate(target, layouts, 'dec_open', open_values(stock, open_param))
    state = allocate(target, layouts, 'w5dec_state', {'idx': stock.inst_index()})
    target.ko.write(state + layouts['w5dec_state']['open'], target.ko.read(params, max(layouts['dec_open'].values()) + 4))
    return state


def record(stock, fn, args):
    stock.commands.clear()
    stock.pending_writes.clear()
    ret = stock.call(fn, args)
    return list(stock.commands), ret


def compare_fields(checks, layouts, stock, target, name, expected, actual, fields):
    for field, off in fields.items():
        dst = layout.field_off(layouts[name], field)
        checks.eq(f'{name}.{field}', stock.ko.u32(expected + off), target.ko.u32(actual + dst))


def framebuffer_input(w, layouts, stock, instance, count, display, stride, height):
    fbs = allocate(w, layouts, 'dec_fbs',
                   dict(count=count, disp_count=display, stride=stride, disp_stride=stride, height=height,
                        fb_kind=1))
    names = ('luma', 'chroma', 'fbc_y', 'fbc_c', 'mv', 'disp_luma', 'disp_chroma')
    arrays = {name: [] for name in names}
    for idx in range(count):
        y = stock.mma_addr(f'vde_rec_{idx}_{instance}')
        arrays['luma'].append(y)
        arrays['chroma'].append(y + stride * height)
        for field, pool in (('fbc_y', 'fcty'), ('fbc_c', 'fctc'), ('mv', 'mv')):
            arrays[field].append(stock.mma_addr(f'vde_{pool}_{idx}_{instance}'))
    for idx in range(count, count + display):
        y = stock.mma_addr(f'vde_disp_{idx}_{instance}')
        arrays['disp_luma'].append(y)
        arrays['disp_chroma'].append(y + stride * height)
    for field, values in arrays.items():
        w.ko.write(fbs + layouts['dec_fbs'][field], struct.pack(f'<{len(values)}Q', *values))
    return fbs


def decode_flow(checks, layouts, stock, target, state, instance, handle, mode):
    def both(label, stock_fn, stock_args, ours_fn, ours_args=()):
        commands, ret = record(stock, stock_fn, (handle, *stock_args))
        compare(checks, target, label, commands, ours_fn, (state, *ours_args), ret)

    es = stock.mma_addr('vdec_es')
    both('ES RD', 'VPU_DecSetRdPtr', (es, 1), 'w5dec_rd_set', (0, es, 0, 1))
    both('ES WR', 'VPU_DecUpdateBitstreamBuffer', (0x1000,), 'w5dec_bs_set',
         (0, es + 0x1000, 0, 0x1000, 0))
    both('ES end', 'VPU_DecUpdateBitstreamBuffer', (0,), 'w5dec_bs_set', (0, es + 0x1000, 0, 0, 1))
    for w in (stock, target):
        w.script[0x4000, 5] = [{0x11c: es}]
    args = stock.ko.alloc(bytes(12))
    out = target.ko.alloc(bytes(4))
    if 'w5_op_begin' in target.ko.syms:
        target.call('w5_op_begin', (0xffffffff,))
    else:
        target.lock()
    stock.in_irq = target.in_irq = True
    try:
        # ours returns the room and gives the read pointer; the write pointer is the state's
        commands, _ = record(stock, 'VPU_DecGetBitstreamBuffer', (handle, args, args + 4, args + 8))
        compare(checks, target, 'ES room', commands, 'w5dec_bs_room', (state, out), stock.ko.u32(args + 8))
        checks.eq('ES room: read pointer', stock.ko.u32(args), target.ko.u32(out))
        checks.eq('ES room: write pointer', stock.ko.u32(args + 4),
                  target.ko.u32(state + layouts['w5dec_state']['wr']))
    finally:
        stock.in_irq = target.in_irq = False
    checks.eq('ES IRQ sleeping calls', stock.env.irq_sleeps, target.env.irq_sleeps)
    if 'w5_op_end' in target.ko.syms:
        target.call('w5_op_end')
    else:
        target.unlock()

    step = cw.Step(stock)
    step('MHAL_VDEC_SetParam', instance, 0x80020001, cw.vstruct(0x10, 1, 0, 0))
    step('MHAL_VDEC_SetParam', instance, 0x80020004, cw.vstruct(0xc, 1, 1))
    stock.commands.clear()
    stock.pending_writes.clear()
    step('MHAL_VDEC_SeqInit', instance, cw.vstruct(0x68, 2))
    ret, = (entry[3] for entry in stock.log if entry[:3] == ('ret', 'task', 'VPU_DecIssueSeqInit'))
    compare(checks, target, 'INIT_SEQ', stock.commands, 'w5dec_init_seq', (state,), ret)
    stock.raise_irq(0x40, (stock.inst_index(),))
    sequence = stock.watch('VPU_DecCompleteSeqInit')
    stock.commands.clear()
    stock.pending_writes.clear()
    step('MHAL_VDEC_CompletSeqInit', instance, cw.vstruct(0x68, 2))
    _, stock_seq, _, _ = sequence['VPU_DecCompleteSeqInit'][0]
    our_seq = target.ko.alloc(bytes(0x134))
    seq_commands = [cmd for cmd in stock.commands if cmd[0] != 0x80]
    ret, = (entry[3] for entry in stock.log if entry[:3] == ('ret', 'task', 'VPU_DecCompleteSeqInit'))
    compare(checks, target, 'INIT_SEQ report', seq_commands, 'w5dec_seq_info', (state, our_seq), ret)
    fields = dict(width=0, height=4, fps_num=8, fps_den=12, crop_l=0x10, crop_t=0x14,
                  crop_r=0x18, crop_b=0x1c, min_fb=0x30, fb_delay=0x34,
                  max_sub_layers=0x40, profile=0x44, level=0x48, tier=0x4c, interlace=0x50,
                  aspect=0x78, bitrate=0x7c, chroma_idc=0xb8, luma_depth=0xbc,
                  chroma_depth=0xc0, err=0xc4, warn=0xc8, rd=0xcc, wr=0xd0, seq_no=0x11c)
    compare_fields(checks, layouts, stock, target, 'dec_seq', stock_seq, our_seq, fields)

    fb_commands = [cmd for cmd in stock.commands if cmd[0] == 0x80]
    if not fb_commands:
        raise RuntimeError('stock CompleteSeqInit did not register frame buffers')
    count = stock.ko.u32(stock_seq + 0x30)
    display = 4 + stock.ko.u32(stock_seq + 0x34) if mode else 0
    width, height = (stock.ko.u32(stock_seq + off) for off in (0, 4))
    fbs = framebuffer_input(target, layouts, stock, stock.inst_index(), count, display, width, height)
    compare(checks, target, 'SET_FB', fb_commands, 'w5dec_set_fb', (state, fbs))

    picture = stock.watch('VPU_DecStartOneFrame')
    yuv = stock.mma_alloc('vdec_out', width * height * 3 // 2)
    sram = stock.mma_alloc('imi_sram', cw.SRAM_SIZE)
    stock.commands.clear()
    stock.pending_writes.clear()
    step('MHAL_VDEC_DecodeOneFrame', instance, cw.dec_input(yuv, width, height, sram))
    _, pic, _, _ = picture['VPU_DecStartOneFrame'][0]
    pics = dict(out_y=0x14, out_c=0x18, out_cr=0x1c, out_stride=0x20,
                out_w=0x30, out_h=0x34, vlc_vpu=0x38, vlc_size=0x3c)
    values = {name: stock.ko.u32(pic + off) for name, off in pics.items()}
    values.update(sram_base=sram, sram_size=cw.SRAM_SIZE)
    params = allocate(target, layouts, 'dec_pic', values)
    compare(checks, target, 'DEC_PIC', stock.commands, 'w5dec_decode', (state, params))

    stock.raise_irq(0x100, (stock.inst_index(),), fire=False)
    stock_pic = stock.ko.alloc(bytes(0x2e4))
    our_pic = target.ko.alloc(bytes(0x2e4))
    result_fields = dict(idx_display=0, idx_decoded=8, idx_inter=12, nal_type=0x14, pic_type=0x18,
                         err_mbs=0x20, total_mbs=0x24, err_mbs_disp=0x28, total_mbs_disp=0x2c,
                         success=0x3c, disp_w=0x58, disp_h=0x5c, dec_w=0x70, dec_h=0x74,
                         rd=0x208, wr=0x20c, byte_start=0x210, byte_end=0x214, disp_flags=0x26c,
                         seq_changed=0x270, err=0x27c, warn=0x284, ctu_size=0x2cc, vlc_used=0x2d4,
                         **{f'tick[{i}]': 0x298 + i * 4 for i in range(7)},
                         **{f'disp_rect[{i}]': 0x48 + i * 4 for i in range(4)},
                         **{f'dec_rect[{i}]': 0x60 + i * 4 for i in range(4)})
    both('DEC_PIC report', 'VPU_DecGetOutputInfo', (stock_pic,), 'w5dec_result', (our_pic,))
    compare_fields(checks, layouts, stock, target, 'dec_result', stock_pic, our_pic, result_fields)

    # A second picture whose report announces a new sequence; GiveCmdDec 8 then reads the saved one.
    both('DEC_PIC again', 'VPU_DecStartOneFrame', (pic,), 'w5dec_decode', (params,))
    stock.raise_irq(0x100, (stock.inst_index(),), fire=False)
    for w in (stock, target):
        w.script[0x4000, 2] = [dict(SEQ_CHANGE)]
    both('DEC_PIC report, sequence change', 'VPU_DecGetOutputInfo', (stock_pic,), 'w5dec_result', (our_pic,))
    compare_fields(checks, layouts, stock, target, 'dec_result', stock_pic, our_pic, result_fields)
    stock_seq = stock.ko.alloc(bytes(0x134))
    both('saved sequence', 'VPU_GiveCmdDec', (8, stock_seq), 'w5dec_seq_info', (our_seq,))
    compare_fields(checks, layouts, stock, target, 'dec_seq', stock_seq, our_seq, fields)

    linear_values = dict(out_y=yuv, out_c=yuv + width * height, out_cr=yuv + width * height + 0x400,
                         out_stride=1024, out_w=1024, out_h=576, sram_base=sram, sram_size=cw.SRAM_SIZE)
    linear = allocate(target, layouts, 'dec_pic', linear_values)
    raw = bytearray(0x60)
    for off, key in ((0x14, 'out_y'), (0x18, 'out_c'), (0x1c, 'out_cr'), (0x20, 'out_stride'),
                     (0x30, 'out_w'), (0x34, 'out_h')):
        struct.pack_into('<I', raw, off, linear_values[key])
    both('QUERY linear', 'VPU_GiveCmdDec', (0x4c, stock.ko.alloc(raw)), 'w5dec_linear', (linear,))
    both('display set', 'Wave5DecSetDispFlag', (5,), 'w5dec_disp_flag', (1 << 5, 0))
    both('display clear', 'Wave5DecClrDispFlag', (3,), 'w5dec_disp_flag', (0, 1 << 3))
    old = stock.ko.alloc(bytes(8))
    new = target.ko.alloc(bytes(16))
    for w in (stock, target):
        w.script[0x4000, 9] = [{0x11c: stock.mma_addr('vde_tmp_0'), 0x120: 0x100801}]	# rounded up to 4 KiB
    both('VLC info', 'VPU_GiveCmdDec', (0x33, old), 'w5dec_vlc_info', (new, new + 8))
    for a, b in ((0, 0), (4, 8)):
        checks.eq('VLC report', stock.ko.u32(old + a), target.ko.u32(new + b))
    stock.ko.write(old, struct.pack('<II', stock.mma_addr('vde_tmp_1'), 0x1000))
    both('VLC hand-over', 'VPU_GiveCmdDec', (0x34, old), 'w5dec_vlc',
         (0, stock.ko.u32(old), 0, stock.ko.u32(old + 4)))
    for w in (stock, target):
        w.raise_irq(0x100, (w.inst_index(),) if w is stock else (0,), fire=False)
    _, reason = record(stock, 'VPU_WaitInterruptEx', (handle, 1))
    irq_out = target.ko.alloc(bytes(4))
    result = target.call('w5dec_wait_irq', (1, irq_out))
    checks.eq('wait IRQ reason', reason, target.ko.u32(irq_out) if not result else 0xffffffff)
    for w in (stock, target):	# other reasons pending stay
        w.vpu_set(0x30, w.vpu(0x30) | 0x8000)
    record(stock, 'VPU_ClearInterruptEx', (handle, reason))
    target.call('w5dec_clear_irq', (reason,))
    for off in (0x30, 0x34, 0x3c, 0x44, 0x4c):
        checks.eq(f'IRQ register {off:#x}', stock.vpu(off), target.vpu(off))
    _, reason = record(stock, 'VPU_WaitInterruptEx', (handle, 1))
    result = target.call('w5dec_wait_irq', (1, irq_out))
    checks.eq('wait IRQ timeout', reason, target.ko.u32(irq_out) if not result else 0xffffffff)
    for w in (stock, target):	# an interrupt raised with no reason yet: waited on, not acknowledged
        w.vpu_set(0x44, 1)
        w.vpu_set(0x4c, 0)
    _, reason = record(stock, 'VPU_WaitInterruptEx', (handle, 1))
    result = target.call('w5dec_wait_irq', (1, irq_out))
    checks.eq('wait IRQ with no reason', reason, target.ko.u32(irq_out) if not result else 0xffffffff)
    for off in (0x34, 0x3c, 0x44):
        checks.eq(f'IRQ with no reason, register {off:#x}', stock.vpu(off), target.vpu(off))
    for w in (stock, target):
        w.vpu_set(0x44, 0)
    both('flush', 'VPU_DecFrameBufferFlush', (stock_pic, 0), 'w5dec_flush')
    both('destroy', 'Wave5VpuDecFiniSeq', (), 'w5dec_destroy')
    # a close while the codec is reset leaves the firmware alone: the VPU's clocks are off (VPU_DecClose, §9)
    reset_mark(stock, target, 1)
    commands, ret = record(stock, 'VPU_DecClose', (handle, handle))
    compare(checks, target, 'destroy during a reset', commands, 'w5dec_destroy', (state,), ret)
    reset_mark(stock, target, 0)


# The report registers of a picture that starts a new sequence: success, the change, its size and crop, buffers, header.
SEQ_CHANGE = {0x1dc: 1, 0x144: 1, 0x14c: 1920 << 16 | 1080, 0x170: 1, 0x174: 0,
              0x154: 1920, 0x150: 1080, 0x138: 5, 0x120: 0x0420001f}

REFUSED = (  # firmware key, stock function and its extra arguments, ours and its extra arguments
    ((0x4000, 5), 'VPU_DecGetBitstreamBuffer', 'out3', 'w5dec_bs_room', 'out1'),
    (0x40, 'VPU_DecIssueSeqInit', (), 'w5dec_init_seq', ()),
    (0x20, 'Wave5VpuDecFiniSeq', (), 'w5dec_destroy', ()),
    (0x800, 'Wave5VpuDecUpdateVlcInfo', 'out1', 'w5dec_vlc', (0, 0, 0, 0)),
    ((0x4000, 9), 'Wave5VpuDecGetVlcInfo', 'out1', 'w5dec_vlc_info', 'out2'),
    (0x10, 'VPU_DecFrameBufferFlush', 'flush', 'w5dec_flush', ()),
    ((0x4000, 3), 'Wave5DecClrDispFlag', (1,), 'w5dec_disp_flag', (0, 2)),
)


def refusals(checks, layouts, binary):
    for key, stock_fn, stock_extra, our_fn, our_extra in REFUSED:
        for reason in (1, 0x40, 0x800, 0x1000, 0x2000, 0x20000):
            stock = Trace()
            _, handle, open_param = open_stock(stock, 0, 0)
            target = configure_target(stock, binary)
            state = state_buffer(target, layouts, stock, open_param)
            target.call('w5dec_create', (state,))
            slots = stock.ko.alloc(bytes(24))
            out = target.ko.alloc(bytes(24))
            stock_args = dict(out3=(slots, slots + 4, slots + 8), out1=(slots,),
                              flush=(slots, 0)).get(stock_extra, stock_extra)
            our_args = dict(out1=(out,), out2=(out, out + 8)).get(our_extra, our_extra)
            for w in (stock, target):
                w.fail[key] = [reason]
            locked = our_fn == 'w5dec_bs_room'
            commands, ret = record(stock, stock_fn, (handle, *stock_args))
            if locked:          # ours returns the room the stock writes to its third output
                ret = stock.ko.u32(slots + 8)
            if locked:
                target.call('w5_op_begin', (0xffffffff,)) if 'w5_op_begin' in target.ko.syms else target.lock()
            compare(checks, target, f'{binary.stem} {stock_fn} refused {reason:#x}', commands,
                    our_fn, (state, *our_args), ret)
            if locked:
                target.call('w5_op_end') if 'w5_op_end' in target.ko.syms else target.unlock()


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--ours', default=str(OURS), help='our full mhal.ko')
    args = ap.parse_args()
    for name in ('dec_open', 'w5dec_state', 'dec_pic', 'dec_fbs', 'dec_result'):
        layout.MAP[name] = ''
    layouts = layout.ours()
    checks = Checks(False)
    binary = Path(args.ours)
    for codec in (0, 12):
        for mode, endian, reason in ((0, 0x10, 0), (1, 0x10, 0), (2, 0x13, 0),
                                     (1, 0x10, 1), (1, 0x10, 0x800)):
            stock = Trace()
            instance, handle, open_param = open_stock(stock, codec, mode, endian, reason)
            target = configure_target(stock, binary)
            state = state_buffer(target, layouts, stock, open_param)
            if reason:
                target.fail[8] = [reason]
            expected, = (entry[3] for entry in stock.log if entry[:3] == ('ret', 'task', 'VPU_DecOpen'))
            compare(checks, target, f'{binary.stem} create {codec}/{mode}/{reason:#x}', stock.commands,
                    'w5dec_create', (state,), expected)
            if not reason and mode < 2:
                decode_flow(checks, layouts, stock, target, state, instance, handle, mode)
    refusals(checks, layouts, binary)
    print(f'w5dec compare: {checks.ok} passed, {checks.bad} failed')
    return bool(checks.bad)


if __name__ == '__main__':
    raise SystemExit(main())
