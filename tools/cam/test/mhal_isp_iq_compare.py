#!/usr/bin/env python3
"""Compare ISP IQ on ARM32.

Usage: mhal_isp_iq_compare.py [--ours KO] [--vendor KO]
"""

import argparse
from pathlib import Path
import random
import struct

from unicorn.arm_const import UC_ARM_REG_R1

from isp_world import (OURS, BOOT_IQ, IQ_FILE, VENDOR, IspWorld, IQ_METHOD_SLOTS, check, ctx_at, ctx_fields, ctx_layout, ctx_read, ctx_size, ctx_write, item_info, selected_boot_iq, shadow_at, shadow_read, words)

SHADOW_SIZE = 0x8710

METHODS = (
    'pIQ_GetIQVersion', 'pIQ_SetIQVersion', 'pIQ_GetIQParaInitStatus', 'pIQ_GetIsoInd',
    'pIQ_IQTrigger', 'pIQ_SetParaMode', 'pIQ_GetParaMode', 'pIQ_SetFastMode',
    'pIQ_GetFastMode', 'pIQ_SetMirrorFlip', 'pIQ_Cali_OBC_Apply', 'pIQ_Cali_ALSC_Apply',
    'pIQ_Cali_LSC_Apply', 'pIQ_Cali_SDC_Apply',
)

PORTS = {
    'hal_IQ_Set_INIT': 1, 'hal_IQ_Set_ALL': 4, 'IQ_Yuv2Bayer_Init': 1, 'IQ_Yuv_Init': 1,
    'IQ_Temp_Index_Check': 2, 'IQ_Patch_NR3D_bAEAccControlMdThGain': 1,
    'IQ_DoEffect': 2, 'IQ_Patch_YCUVM10': 1, 'hal_IQ_API20_InitFuncPtr': 1,
    'hal_IQ_API20_InitParameters': 2, 'IQ_API20_IPMode_Update': 1,
    'IQ_API20_Trigger_CHK': 1, 'hal_IQ_API20_SET_ALL': 3,
}
PORTS.update({f'IspRegSet{name}': 2 for name in (
    'DECOMP', 'BNR', 'NR3D', 'OBC', 'OBC_P1', 'LSC', 'ALSC', 'DPC', 'ANTICT', 'WDRLOC',
    'SpikeNR', 'SDC', 'DM', 'CCM', 'HSV', 'GAMA_C2A_ISP', 'R2Y', 'XNR', 'YEE', 'SIIR',
    'PFC', 'GNR', 'UVM', 'ADJUV', 'MXNR', 'YUVGAMA', 'YCUVM10', 'COLORTRANS',
)})


def get32(data, offset):
    return struct.unpack_from('<I', data, offset)[0]


def ctx_snapshot(mem, image, *cleared):
    """A context's bytes as its fields, the fields cleared zero: addresses, not state values."""
    image, layout = bytearray(image), ctx_layout(mem)
    for path in [p for c in cleared for p in layout if p == c or p.startswith(c + '.')]:
        at, size = layout[path]
        image[at:at + size] = bytes(size)
    return ctx_fields(mem, image)


def compare(actual, expected, label):
    if actual == expected:
        return
    if isinstance(actual, bytes):
        check(len(actual), len(expected), label + ' length')
        offset = next(i for i, pair in enumerate(zip(actual, expected)) if pair[0] != pair[1])
        raise AssertionError(f'{label} byte {offset:#x}: '
                             f'{actual[offset:offset+8].hex()} != {expected[offset:offset+8].hex()}')
    if isinstance(actual, tuple):
        for i, (have, want) in enumerate(zip(actual, expected, strict=True)):
            compare(have, want, f'{label}[{i}]')
    else:
        check(actual, expected, label)


class IqRun:
    def __init__(self, ko, data):
        self.world = IspWorld(ko, data)
        self.mem = self.world.ko
        self.data = data
        self.cfg_ref = self.mem.alloc(bytes(4))
        self.inputs = [self.mem.alloc(bytes(0x84)) for _ in range(2)]
        self.shadows = [self.mem.alloc(bytes(SHADOW_SIZE)) for _ in range(2)]
        self.ne = self.mem.alloc(bytes(0x200))
        self.ae = self.mem.alloc(bytes([32, 64, 96, 64]) * 1024)
        self.hdr = self.mem.alloc(bytes(16))
        self.alignment = self.mem.alloc(bytes(32))
        self.world.call('Cfg_InitDbgBuf', (self.cfg_ref,))
        self.cfg = self.mem.u32(self.cfg_ref)
        self.checksum = self.world.call('cfg_InitBinInfo', (self.cfg, self.mem.alloc(data)))
        self.ctx = None

    def tune(self, item, data):
        return self.world.call('cfg_setcfgbyenum', (self.cfg, item, self.mem.alloc(data)))

    def initialize(self, pipe=0):
        in_, shadow = self.frame_input(0, pipe=pipe)
        self.ctx = self.world.call('IqInit', (self.cfg, in_, shadow))
        check(bool(self.ctx), True, 'IQ context allocated')
        return self.snapshot()

    def frame_input(self, frame, *, slot=0, gain=1024, ct=5000, pipe=0,
                    width=3840, debug=None, debug_code=0, ccm_update=0, ir=0, short=1024):
        shadow, in_ = self.shadows[slot], self.inputs[slot]
        if debug is None:
            debug = {0: 1, 5: 16, 8: 16, 30: 10, 31: 45, 32: 63, 33: 71, 34: 150, 35: 200}
        debug_at = shadow + shadow_at(self.mem, 'debug')
        self.mem.write(debug_at, words(*(debug.get(i, 0) for i in range(38))))
        self.mem.write(self.ne + 0x1fc, struct.pack('<H', debug_code))
        values = words(0x84, frame, 0, 1024, short, gain, 5000, 36, 36, ct, 1024, 1024, 1024,
                       1024, ir, width, 2160, 16, 16, 0, pipe, self.ae, debug_at, 0, ccm_update)
        ccm = struct.pack('<10H', 1024, 0, 0, 0, 1024, 0, 0, 0, 1024, 0)
        self.mem.write(in_, values + ccm + words(self.ne, self.hdr, self.alignment))
        return in_, shadow

    def process(self, frame, *, per_frame=False, **inputs):
        in_, shadow = self.frame_input(frame, **inputs)
        name = 'DoIqPerFrame' if per_frame else 'DoIq'
        ret = self.world.call(name, (self.ctx, in_, shadow))
        return ret, self.snapshot()

    def api(self, item, payload):
        return self.world.call('DrvAlgo_IF_ApiSet', (item, 0, 0, 0, self.ctx, len(payload),
                                                    self.mem.alloc(payload)))

    def method(self, index, *args):
        fn = self.mem.u32(self.ctx + ctx_at(self.mem, f'run.methods.{IQ_METHOD_SLOTS[index]}'))
        return self.world.call(fn, (self.ctx, *args))

    def put(self, stock_offset, data):
        """data at its place in stock's context, written into the module's."""
        ctx_write(self.mem, self.ctx, stock_offset, data)

    def get(self, stock_offset, size):
        return ctx_read(self.mem, self.ctx, stock_offset, size)

    def snapshot(self):
        mem = self.mem
        ctx = bytearray(mem.read(self.ctx, ctx_size(mem)))
        for slot, name in zip(IQ_METHOD_SLOTS, METHODS):
            check(get32(ctx, ctx_at(mem, f'run.methods.{slot}')) & ~1, mem.syms[name] & ~1, f'IQ method {name}')
        for path in ('index.ir_table', 'index.gain_table'):
            ptr = get32(ctx, ctx_at(mem, path))
            struct.pack_into('<I', ctx, ctx_at(mem, path), ptr - self.ctx if ptr else 0)
        at = lambda field: [slot + shadow_at(mem, field) for slot in self.shadows]
        for path, ptrs in (
            ('input', self.inputs), ('shadow', self.shadows), ('shadow_flags', at('flags')),
            ('mload', at('mload')), ('cfg', [self.cfg]),
            ('run.wdr_enable', at('wdr_enabled')), ('run.hdr_enable', at('hdr_enabled')),
        ):
            ptr = get32(ctx, ctx_at(mem, path))
            struct.pack_into('<I', ctx, ctx_at(mem, path), ptrs.index(ptr) + 1 if ptr else 0)
        return (ctx_snapshot(mem, ctx, 'run.methods'),
                *(shadow_read(mem, shadow) for shadow in self.shadows))

    def release(self):
        status = self.world.call('IqRelease', (self.ctx,))
        cfg_status = self.world.call('cfg_ReleaseDBGInfo', (self.cfg_ref,))
        return status, cfg_status, self.mem.u32(self.cfg_ref)


def config_cases(run):
    data, cfg, mem, world = run.data, run.cfg, run.mem, run.world
    size = world.call('Cfg_GetDbgBufSize', (cfg,))
    yield 'file size and checksum', (size, run.checksum)
    dst = mem.alloc(bytes(len(data)))
    yield 'fallback', (world.call('IspAlgoReadIqBinH', (dst, len(data))), mem.read(dst, len(data)))
    out, pointer = mem.alloc(bytes(16)), mem.alloc(bytes(4))
    first = None
    sentinel = bytes([0xa5]) * max(size, 0x1000)
    value = mem.alloc(sentinel)
    for item in range(0x430):
        status, info = item_info(world, mem, cfg, item, out)
        yield f'item {item:#x} metadata', (status, info)
        cols, rows, type_, offset = struct.unpack('<4I', info)
        if type_ & 31 == 22:
            continue
        width = world.call('IQ_PARAMETER_TYPE', (type_,))
        length = cols * rows * width
        mem.write(value, sentinel[:length + 4])
        status = world.call('cfg_getcfgbyenum', (cfg, item, value))
        ptr_status = world.call('cfg_getcfgbyenum_ptr', (cfg, item, pointer))
        # The item's place in the file, seen from the first item's: the reader's own layout stays out.
        first = mem.u32(pointer) if first is None else first
        yield f'item {item:#x} payload', (status, ptr_status, mem.u32(pointer) - first,
                                       mem.read(value, length + 4))
    for item, value in ((1, words(0x24)), (0xe0, b'\x03\x00'), (0x102, bytes(range(256))),
                        (0x103, words(*(1024 * (i + 1) for i in range(16))))):
        status = run.tune(item, value)
        dst = mem.alloc(bytes(len(value)))
        world.call('cfg_getcfgbyenum', (cfg, item, dst))
        yield f'item {item:#x} write', (status, mem.read(dst, len(value)))
    modified = bytearray(data)
    modified[12] ^= 1
    yield 'damaged IQ checksum', world.call('cfg_InitBinInfo', (cfg, mem.alloc(modified)))


def math_cases(run):
    rng = random.Random(1167)
    world = run.world
    for j in range(32):
        x0, x1, y0, y1 = rng.sample(range(-200, 200), 4)
        for x in (min(x0, x1) - 1, x0, (x0 + x1) // 2, x1, max(x0, x1) + 1):
            yield f'Interp {j}/{x}', world.call('Interp', (x0, x1, y0, y1, x))
            x64 = struct.unpack('<10I', struct.pack('<5Q', *((1 << 34) + v for v in (x0, x1, y0, y1, x))))
            low = world.call('InterpU64', x64)
            yield f'InterpU64 {j}/{x}', (low, world.u.reg_read(UC_ARM_REG_R1))
    curve_x = (-150, -12, 0, 28, 1024)
    curve_y = (100, 40, 39, 320, 80)
    for rev in (1, -1):
        curve = (len(curve_x), *curve_y[::rev], *([0] * 11), *curve_x[::rev], *([0] * 11))
        for x in (-200, -150, -100, -12, -1, 0, 1, 27, 28, 1000, 1024, 2000):
            for name in ('Interp_LUT', 'Interp_LUT_IQ'):
                yield f'{name} {rev}/{x}', world.call(name, (*curve, x))
    for x in range(100, 132):
        for y0, y1 in ((101, 70), (-150, 150)):
            yield f'IQ blend {x}/{y0}', world.call('IQ_para_inter', (0, 1, x, 100, 132, y0, y1))
    yield 'IQ blend close thresholds', world.call('IQ_para_inter', (0, 1, 5, 0, 10, 1, 2))
    for n in range(6):
        yield f'power {n}', world.call('_exp', (11, n))
    for value in (-0x100000001, -37, -5, 0, 5, 37, 0x100000001):
        for shift in (1, 3, 10, 32):
            low, high = struct.unpack('<2I', struct.pack('<q', value))
            lo = world.call('roundRSl', (low, high, shift))
            yield f'rounded shift {value}/{shift}', (lo, world.u.reg_read(UC_ARM_REG_R1))
    for value in (-1015, -1, 0, 1, 128, 1023, 4096, 8191):
        for name in ('int_to_twos_complement', 'twos_complement_to_int'):
            yield f'{name} {value}', world.call(name, (value, 1, 9, 13))
        yield f'CCM encode {value}', world.call('interto_twos_complement', (value,))
        for range_ in (128, 1023, 3080):
            yield f'CCM decode {value}/{range_}', world.call('TwoComp2Int', (value, range_))
    table = world.call('Callocate2dArray', (13, 5, 7))
    yield '2D allocation', tuple(run.mem.read(run.mem.u32(table + i * 4), 35)
                                 for i in range(13))
    world.call('Decallocate2dArray', (table,))


def engine_cases(run, api=False):
    yield 'init with camera IQ data', run.initialize()
    gains = [1024, 1218, 1219, 1024]
    gains.extend((1024 << row) + delta for row in range(16) for delta in (-1, 0, 1))
    gains.append(1024)
    for frame, gain in enumerate(gains, 1):
        yield f'gain {gain}', run.process(frame, gain=gain)
    for frame, ct in enumerate((3000, 3470, 3500, 3510, 4500, 5099, 5100, 5101, 5500,
                                4901, 4900, 4899, 6000, 6500, 9500), 60):
        yield f'CT {ct}', run.process(frame, ct=ct)
    for frame, mode in enumerate((0, 1, 2, 3), 80):
        check(run.method(9, mode), 0, 'IQ mirror/flip')
        yield f'mirror and flip {mode}', run.process(frame, slot=mode % 2)
    yield 'resolution jump', run.process(90, width=1280)
    yield 'disabled IQ input', run.process(91, debug={0: 0})
    yield 'debug force and reset', run.process(92, debug={0: 1, 2: 6, 6: 1, 9: 1, 10: 4, 14: 15})
    yield 'CCM refresh', run.process(93, ccm_update=1)
    for frame, command in enumerate((1, 2, 3, 0x102, 0x103, 0x104, 0x400, 0x502, 0x602, 0x5ff, 0x6ff,
                                     0x517, 0x51b, 0x617, 0x61b, 0x71a, 0x70c, 0x714, 0x727, 0x1727,
                                     0xdb, 0), 100):
        yield f'per-frame debug {command:#x}', run.process(frame, per_frame=True, debug_code=command)
    if api:
        rng = random.Random(0x47)
        boot = tuple(selected_boot_iq(BOOT_IQ.read_bytes()))
        for frame, (item, payload) in enumerate(boot, 150):
            status = run.api(item, payload)
            check(status, 0, f'camera bin API {item:#x}')
            yield f'camera bin API {item:#x}', run.process(frame)
        for frame, (item, payload) in enumerate(boot, 200):
            copy = bytearray(payload)
            if item == 0x1001:
                struct.pack_into('<I', copy, 0, rng.randrange(256))
            elif item in (0x1005, 0x1006, 0x1007):
                struct.pack_into('<16I', copy, 8, *(rng.randrange(101) for _ in range(16)))
            else:
                check(get32(copy, 0) in (0, 1), True, f'API control field {item:#x}')
                struct.pack_into('<I', copy, 0, rng.randrange(2))
            check(run.api(item, copy), 0, f'bounded API {item:#x}')
            yield f'bounded API {item:#x}', run.process(frame)
        for frame, item in enumerate((0x1004, 0x1036), 250):
            copy = bytearray(dict(boot)[item])
            struct.pack_into('<I', copy, 0, 1)
            check(run.api(item, copy), 0, f'per-frame API {item:#x}')
            yield f'per-frame API {item:#x}', run.process(frame, per_frame=True)
    yield 'release context and cfg', run.release()


def compare_cases(stock, ours, kind):
    count = 0
    for (label, expected), (actual_label, actual) in zip(stock, ours, strict=True):
        check(actual_label, label, 'IQ test case')
        compare(actual, expected, f'{kind}/{label}')
        count += 1
    return count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--ours', type=Path, default=OURS, help='our full mhal.ko')
    args = parser.parse_args()
    data = IQ_FILE.read_bytes()
    stock, ours = IqRun(args.vendor, data), IqRun(args.ours, data)
    count = compare_cases(config_cases(stock), config_cases(ours), 'ours')
    count += compare_cases(math_cases(stock), math_cases(ours), 'ours')
    stock, ours = IqRun(args.vendor, data), IqRun(args.ours, data)
    count += compare_cases(engine_cases(stock, api=True), engine_cases(ours, api=True), 'ours')
    print(f'ours: {count}/{count} IQ cases passed', flush=True)


if __name__ == '__main__':
    main()
