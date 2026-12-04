#!/usr/bin/env python3
"""Compare ISP API converters (iqconv) on ARM32.

Usage: mhal_isp_iqconv_compare.py [--ours KO] [--vendor KO]
"""

import argparse
from pathlib import Path
import random
import struct


from isp_world import OURS, IQ_FILE, STOCK_CTX_SIZE, VENDOR, check, ctx_size, shadow_at, words
from mhal_isp_iq_compare import (
    IqRun, compare, compare_cases, ctx_snapshot, engine_cases,
)

# (function name, API slot, payload offset, payload size, partner slot, partner payload offset)
CONVERTERS = (
    ('IQ_API20_SET_OBC', 4, 0x3893c, 144, None, None),
    ('IQ_API20_SET_OBC_P1', 5, 0x389cc, 144, None, None),
    ('IQ_API20_SET_GE', 7, 0x38aec, 348, None, None),
    ('IQ_API20_SET_DPC', 19, 0x45490, 756, 39, 0x45784),
    ('IQ_API20_SET_DPC_CLUSTER', 39, 0x45784, 1164, 19, 0x45490),
    ('IQ_API20_SET_RGBIR', 22, 0x49504, 756, None, None),
    ('IQ_API20_SET_DEMOSAIC', 30, 0x36d54, 416, 6, 0x38a5c),
    ('IQ_API20_SET_PFC', 28, 0x497fc, 400, 40, 0x4998c),
    ('IQ_API20_SET_PFC_EX', 40, 0x4998c, 32, 28, 0x497fc),
    ('IQ_API20_SET_SpikeNR', 8, 0x36ef4, 588, None, None),
    ('IQ_API20_SET_NLM', 16, 0x37140, 588, None, None),
    ('IQ_API20_SET_GNR', 44, 0x3738c, 2492, None, None),
    ('IQ_API20_SET_MXNR', 33, 0x499c8, 280, None, None),
    ('IQ_API20_SET_SIIR', 29, 0x49ae0, 776, None, None),
    ('IQ_API20_SET_XNR', 49, 0x49de8, 416, None, None),
    ('IQ_API20_SET_NR3D', 10, 0x37d48, 2116, 43, 0x3858c),
    ('IQ_API20_SET_NR3D_EX', 43, 0x3858c, 36, 10, 0x37d48),
    ('IQ_API20_SET_YEE', 9, 0x38c48, 4904, 42, 0x39f70),
    ('IQ_API20_SET_YEE_EX', 42, 0x39f70, 1572, 9, 0x38c48),
    ('IQ_API20_SET_DUMMY', 45, 0x4c7b8, 26192, None, None),
    ('IQ_API20_SET_DUMMY_EX', 46, 0x52e08, 1548, None, None),
    ('IQ_API20_SET_WDR_LOC', 21, 0x46f5c, 1640, None, None),
    ('IQ_API20_SET_WDRCurveFull', 47, 0x475c8, 3900, None, None),
    ('IQ_API20_SET_DEFOG', 17, 0x499ac, 28, None, None),
    ('IQ_API20_SET_HDR', 26, 0x49fbc, 960, 41, 0x4a37c),
    ('IQ_API20_SET_HDR_EX', 41, 0x4a37c, 28, 26, 0x49fbc),
    ('IQ_API20_SET_LSC', 35, 0x4a398, 592, None, None),
    ('IQ_API20_SET_ALSC', 37, 0x4a67c, 8336, None, None),
)

NO_OPTYPE = {
    'IQ_API20_SET_PFC_EX', 'IQ_API20_SET_NR3D_EX', 'IQ_API20_SET_HDR_EX',
    'IQ_API20_SET_LSC', 'IQ_API20_SET_ALSC', 'IQ_API20_SET_DUMMY_EX',
    'IQ_API20_SET_WDRCurveFull',
}


def halfwords(*values):
    return struct.pack(f'<{len(values)}H', *(v & 0xffff for v in values))


class ConvRun(IqRun):
    def __init__(self, ko, data):
        super().__init__(ko, data)
        self.ctx = self.mem.alloc(bytes(ctx_size(self.mem)))
        self.rng_base = random.Random(0x349)

    def seed(self, *, pipe=0, file_seed=1, api_fill=0x55):
        rng = random.Random(file_seed)
        buf = bytearray(STOCK_CTX_SIZE)
        # Deterministic file_tables and distinct api_tables sentinel
        buf[0x2c2:0x1a1d8] = rng.randbytes(0x1a1d8 - 0x2c2)
        buf[0x1ce40:0x36d54] = bytes([api_fill]) * (0x36d54 - 0x1ce40)
        # Valid DPC X knots in file_tables so default slopes stay well-defined
        for r in range(16):
            base = 0x6c3c + r * 0xb0
            struct.pack_into('<5H', buf, base + 0x38, 80, 255, 1100, 2100, 3100)
            struct.pack_into('<5H', buf, base + 0x58, 80, 255, 1100, 2100, 3100)
        # Seed NR3D side tables and latch
        buf[0x53ccc:0x53e50] = bytes([0x40]) * (0x53e50 - 0x53ccc)
        buf[0x54706] = 1
        # Seed contrast curves used by LutGen_GAMA_EFFECT (called by DEFOG)
        for off, factor in ((0x540c0, 3), (0x542c0, 2)):
            buf[off:off + 512] = halfwords(*(min(1023, i * factor + 40) for i in range(256)))
        self.mem.write(self.ctx, bytes(ctx_size(self.mem)))
        self.put(0, buf)
        in_, shadow = self.frame_input(0, gain=2048, ct=4500, pipe=pipe)
        self.put(0x53b88, words(in_, shadow, shadow + shadow_at(self.mem, 'flags'),
                                shadow + shadow_at(self.mem, 'mload'), self.cfg))
        self.put(0x53bac, words(self.mem.syms['pIQ_IQTrigger']))

    def snapshot(self):
        return ctx_snapshot(self.mem, self.mem.read(self.ctx, ctx_size(self.mem)), 'index.gain_table', 'input',
                            'shadow', 'shadow_flags', 'mload', 'cfg', 'run.methods')

    def call_conv(self, name, iso=0):
        return self.world.call(name, (self.ctx, iso))


def valid_payload(rng, name, psz, optype=0, enable=1):
    pl = bytearray(rng.randbytes(psz))
    struct.pack_into('<I', pl, 0, enable)
    if name not in NO_OPTYPE:
        struct.pack_into('<I', pl, 4, optype)
    if name == 'IQ_API20_SET_WDR_LOC':
        for r in range(17):
            pl[8 + r * 96 + 9] = rng.randrange(0, 16)
    elif name == 'IQ_API20_SET_WDRCurveFull':
        struct.pack_into('<6I', pl, 0, enable, enable, enable, optype, optype, optype)
    elif name == 'IQ_API20_SET_ALSC':
        pl[4], pl[5] = 27, 17
        struct.pack_into('<I', pl, 16, optype & 1)
        pl[12] = rng.randrange(0, 18)
    elif name == 'IQ_API20_SET_DUMMY':
        struct.pack_into('<I', pl, 8, 0)  # LogEn = 0
    elif name == 'IQ_API20_SET_DUMMY_EX':
        struct.pack_into('<I', pl, 4, 0)  # LogEn = 0
    return bytes(pl)


def common_cases(run):
    rng = random.Random(0x3490)
    for name, slot, poff, psz, pslot, pen in CONVERTERS:
        # 1. Blocked state ctx+0x53bd4 == 4
        run.seed(file_seed=slot + 1)
        run.put(0x53bd4, words(4))
        run.put(poff, valid_payload(rng, name, psz, optype=0, enable=1))
        yield f'{name} blocked', (run.call_conv(name, 0), run.snapshot())

        # 2. Bypassed (1) and non-bypassed (2)
        for bv in (1, 2):
            run.seed(file_seed=slot + bv * 10)
            run.put(0x5368c + 4 * slot, words(bv))
            run.put(poff, valid_payload(rng, name, psz, optype=0, enable=1))
            yield f'{name} bypass={bv}', (run.call_conv(name, 0), run.snapshot())

        # 3. Disabled (0 and 2)
        for en in (0, 2):
            run.seed(file_seed=slot + en * 100)
            run.put(poff, valid_payload(rng, name, psz, optype=0, enable=en))
            yield f'{name} enable={en}', (run.call_conv(name, 0), run.snapshot())

        # 4. Active auto (0), manual (1), and non-zero optype (2)
        optypes = (0,) if name in NO_OPTYPE else (0, 1, 2)
        for op in optypes:
            run.seed(file_seed=slot + op * 37 + 5)
            run.put(poff, valid_payload(rng, name, psz, optype=op, enable=1))
            yield f'{name} optype={op}', (run.call_conv(name, 0), run.snapshot())

        # 5. Partner interactions for paired converters
        if pslot is not None:
            for pb, pe, sb, se, iso in (
                (1, 0, 0, 1, 0),
                (0, 1, 0, 1, 0),
                (0, 1, 0, 0, 0),
                (1, 0, 0, 0, 0),
                (0, 1, 1, 1, 0),
                (0, 1, 0, 1, 0xff),
                (1, 0, 0, 1, 0xff),
                (0, 0, 0, 1, 0xff),
            ):
                run.seed(file_seed=slot * 17 + pb * 8 + pe * 4 + sb * 2 + se)
                run.put(0x5368c + 4 * pslot, words(pb))
                run.put(pen, words(pe))
                run.put(0x5368c + 4 * slot, words(sb))
                run.put(poff, valid_payload(rng, name, psz, optype=0, enable=se))
                yield f'{name} pair pb={pb} pe={pe} sb={sb} se={se} iso={iso:#x}', (
                    run.call_conv(name, iso), run.snapshot())


def edge_cases(run):
    # OBC / OBC_P1 gain edge values including 65534 and 65535
    for name, poff in (('IQ_API20_SET_OBC', 0x3893c), ('IQ_API20_SET_OBC_P1', 0x389cc)):
        run.seed(file_seed=11)
        pl = bytearray(144)
        struct.pack_into('<II', pl, 0, 1, 0)
        vals = (0, 1, 63, 64, 100, 3840, 32768, 60000, 65528, 65530, 65533, 65534, 65535, 1234, 5678, 9999)
        for r, v in enumerate(vals):
            struct.pack_into('<4H', pl, 8 + r * 8, v, (v + 17) & 0xffff, (v * 3) & 0xffff, 65535 - v)
        run.put(poff, bytes(pl))
        yield f'{name} gain sweep', (run.call_conv(name, 0), run.snapshot())

    # GE Strength boundary values (0, 31, 32, 255)
    run.seed(file_seed=12)
    pl = bytearray(348)
    struct.pack_into('<II', pl, 0, 1, 0)
    for r, s in enumerate((0, 1, 15, 30, 31, 32, 100, 255) * 2):
        pl[8 + r * 20] = s
        pl[8 + r * 20 + 16] = r * 15
        struct.pack_into('<H', pl, 8 + r * 20 + 18, r * 257)
    run.put(0x38aec, bytes(pl))
    yield 'GE strength sweep', (run.call_conv('IQ_API20_SET_GE', 0), run.snapshot())

    # DPC: zero-denom, negative dx, blend_en=0/1/2, clamp at 0xfff
    for case, knots in (
        ('normal', (80, 255, 1100, 2100, 3100)),
        ('zero-dx', (0, 0, 100, 100, 4095)),
        ('neg-dx', (200, 100, 50, 4096, 4097)),
    ):
        run.seed(file_seed=13)
        for r in range(16):
            run.put(0x6c3c + r * 0xb0 + 0x38, halfwords(*knots))
            run.put(0x6c3c + r * 0xb0 + 0x58, halfwords(*knots))
        pl = bytearray(756)
        struct.pack_into('<II', pl, 0, 1, 0)
        for r in range(16):
            struct.pack_into('<IH2xIHHI6H6H', pl, 8 + r * 44,
                             r & 3, r * 30, (r + 1) & 3, 250 + r * 5, 250 + r * 4, r % 3,
                             10 * r, 50, 400 - 10 * r, 200, 1000, 0,
                             0, 500, 2000, 1024, 4095, 700)
        run.put(0x45490, bytes(pl))
        yield f'DPC {case}', (run.call_conv('IQ_API20_SET_DPC', 0xff), run.snapshot())

    # DEMOSAIC detail scale sweep
    run.seed(file_seed=14)
    pl = bytearray(416)
    struct.pack_into('<II', pl, 0, 1, 0)
    for r, sc in enumerate((0, 1, 2, 3, 4, 5, 7, 8, 12, 16, 31, 32, 64, 127, 200, 255)):
        struct.pack_into('<3BxI2B2xII4B', pl, 8 + r * 24, r & 3, r * 10, r * 11,
                         r & 2, r, 255 - r, r & 3, (r + 1) & 3, r * 7, r * 5, sc, 255 - sc)
    run.put(0x36d54, bytes(pl))
    yield 'DEMOSAIC scale sweep', (run.call_conv('IQ_API20_SET_DEMOSAIC', 0xff), run.snapshot())

    # PFC SatByY saturation clamp & PFC_EX all 9 (mask, amp) combinations
    run.seed(file_seed=15)
    pl = bytearray(400)
    struct.pack_into('<II', pl, 0, 1, 0)
    for r, (s0, s1) in enumerate(((0, 0), (10, 20), (25, 26), (28, 30), (31, 31), (255, 255)) + ((15, 15),) * 10):
        pl[8 + r * 23 + 12] = s0
        pl[8 + r * 23 + 13] = s1
    run.put(0x497fc, bytes(pl))
    yield 'PFC SatByY clamp', (run.call_conv('IQ_API20_SET_PFC', 0xff), run.snapshot())

    for sm in (0, 1, 2):
        for sa in (0, 1, 2):
            run.seed(file_seed=16)
            run.put(0x4998c, struct.pack('<IIIB3xI12B', 1, sm, sa, sm, sa, *range(12)))
            yield f'PFC_EX sm={sm} sa={sa}', (run.call_conv('IQ_API20_SET_PFC_EX', 0xff), run.snapshot())

    # MXNR / XNR edge wraps and DbgEn
    run.seed(file_seed=17)
    pl = bytearray(280)
    struct.pack_into('<II', pl, 0, 1, 0)
    for r, (mr, ce) in enumerate(((0, 0), (31, 0x1ff), (32, 0x200), (255, 0xffff)) * 4):
        struct.pack_into('<BxH6H', pl, 8 + r * 16, mr, r * 50, ce, ce ^ 1, 0, 0x1ff, 0x200, 0xffff)
    run.put(0x499c8, bytes(pl))
    yield 'MXNR invert edge', (run.call_conv('IQ_API20_SET_MXNR', 0), run.snapshot())

    run.seed(file_seed=18)
    pl = bytearray(416)
    struct.pack_into('<II', pl, 0, 1, 0)
    for r, (dbg, st) in enumerate(((0, 0), (1, 100), (2, 256), (0, 257), (3, 500), (0, 0xffff), (1, 1), (0, 255)) * 2):
        struct.pack_into('<IH2B6HBx', pl, 8 + r * 24, dbg, st, r, 255 - r, 100, 200, 300, 400, 500, 600, r)
    run.put(0x49de8, bytes(pl))
    yield 'XNR edge', (run.call_conv('IQ_API20_SET_XNR', 0), run.snapshot())

    # SIIR U/S/YEdge/MotionClip full extremes
    run.seed(file_seed=19)
    pl = bytearray(776)
    struct.pack_into('<II', pl, 0, 1, 0)
    combos = (
        (0, 0, 0, 0, 0), (1, 63, 79, 128, 128), (255, 64, 80, 255, 255),
        (17, 10, 10, 200, 100), (255, 255, 255, 255, 1), (100, 1, 254, 1, 255),
    )
    for r in range(16):
        mc, ye0, ye1, red, rec = combos[r % len(combos)]
        e = 8 + r * 45
        pl[e + 8] = ye0
        for k in range(1, 8):
            pl[e + 8 + k] = ye1
        for k in range(16):
            pl[e + 25 + k] = (r * 16 + k) & 0xff
        pl[e + 41], pl[e + 42], pl[e + 43], pl[e + 44] = mc, red, rec, r * 9
    run.put(0x49ae0, bytes(pl))
    yield 'SIIR curve extremes', (run.call_conv('IQ_API20_SET_SIIR', 0), run.snapshot())

    # NR3D YSfBlendLut / YSfBlendOffset + side-table 12-byte stride overlap
    run.seed(file_seed=20)
    pl = bytearray(2116)
    struct.pack_into('<II', pl, 0, 1, 0)
    for r in range(16):
        e = 8 + r * 124
        pl[e] = r * 7
        struct.pack_into('<H', pl, e + 2, 100 + r * 50)
        pl[e + 4], pl[e + 5] = 63 - r, r
        for k in range(16):
            pl[e + 6 + k] = ((r << 4) | k) & 0xff
            pl[e + 0x16 + k] = (0x80 | ((r & 7) << 4) | k) & 0xff
            pl[e + 0x56 + k] = k * 2
        pl[e + 0x66] = (0, 5, 16, 250)[r % 4]
    run.put(0x37d48, bytes(pl))
    yield 'NR3D blend and side tables', (run.call_conv('IQ_API20_SET_NR3D', 0xff), run.snapshot())

    # YEE overshoot/undershoot extremes + state swap
    run.seed(file_seed=21)
    pl = bytearray(4904)
    struct.pack_into('<II', pl, 0, 1, 0)
    for r in range(16):
        e = 8 + r * 288
        struct.pack_into('<6H', pl, e + 0x8c, 100, 200, 300, 400, 500, 600)
        pl[e + 0xf3], pl[e + 0xf4] = (0, 64, 128, 255)[r % 4], (255, 128, 64, 0)[r % 4]
        for k in range(9):
            pl[e + 0xf5 + k] = (0, 1, 32, 64, 128, 200, 255, 63, 65)[k]
    run.put(0x38c48, bytes(pl))
    yield 'YEE overshoot and swap', (run.call_conv('IQ_API20_SET_YEE', 0xff), run.snapshot())

    # DUMMY: Dummy3 = -5, -1, 0, 100, 255, 256, 500 (LogEn=0 and LogEn=1)
    for en, op, logen in ((1, 0, 0), (1, 1, 0), (1, 0, 1), (0, 0, 1)):
        run.seed(file_seed=22)
        pl = bytearray(26192)
        struct.pack_into('<III', pl, 0, en, op, logen)
        vals = (-100, -5, -1, 0, 1, 100, 254, 255, 256, 257, 500, -1, 128, 255, -2, 300)
        for r, v in enumerate(vals):
            struct.pack_into('<h', pl, 12 + r * 1540 + 1536, v)
        struct.pack_into('<h', pl, 12 + 16 * 1540 + 1536, 255)
        run.put(0x4c7b8, bytes(pl))
        yield f'DUMMY en={en} op={op} log={logen}', (run.call_conv('IQ_API20_SET_DUMMY', 0), run.snapshot())

    # DUMMY_EX: all clamping & sentinel branches, plus non-zero upper bytes in effect struct
    for en, logen, d0, d1, iso in (
        (1, 0, (-1, 5, 2), (-1, 3, 50), 0),
        (1, 0, (-5, -2, -1), (0, -5, -10), 0),
        (1, 0, (100, 5, 2), (1, 3, 50), 0xff),
        (1, 1, (300, 10, 5), (5, 20, 200), 3),
        (0, 1, (100, 5, 2), (1, 3, 50), 0),
    ):
        run.seed(file_seed=23)
        pl = bytearray(1548)
        struct.pack_into('<II', pl, 0, en, logen)
        struct.pack_into('<3h', pl, 8, *d0)
        struct.pack_into('<3h', pl, 8 + 512, *d1)
        run.put(0x52e08, bytes(pl))
        run.put(0x4c7a0, words(0x11223344, 0x55667788, 0x99aabbcc))
        yield f'DUMMY_EX en={en} log={logen} d0={d0} d1={d1}', (
            run.call_conv('IQ_API20_SET_DUMMY_EX', iso), run.snapshot())

    # WDR_LOC: HDR pipe=1 vs 0, WDRCurveFull.ENABLE_GlobalTone=0/1/2, strength sweep
    for pipe in (0, 1):
        for gt_en in (0, 1, 2):
            run.seed(pipe=pipe, file_seed=24 + pipe * 3 + gt_en)
            run.put(0x475c8, words(gt_en))
            pl = bytearray(1640)
            struct.pack_into('<II', pl, 0, 1, 0)
            for r in range(16):
                e = 8 + r * 96
                pl[e] = r
                struct.pack_into('<I', pl, e + 4, r % 3)
                pl[e + 8] = r * 11
                pl[e + 9] = 15 - r
                for k in range(33):
                    pl[e + 10 + k] = (r * 16 + k) & 0xff
                pl[e + 43] = (0, 1, 20, 39, 40, 41, 100, 200, 254, 255, 10, 50, 80, 150, 220, 30)[r]
                pl[e + 44] = (0, 1, 254, 255)[r % 4]
                pl[e + 45] = (255, 254, 1, 0)[r % 4]
                pl[e + 62] = r & 3
            run.put(0x46f5c, bytes(pl))
            yield f'WDR_LOC pipe={pipe} gt_en={gt_en}', (run.call_conv('IQ_API20_SET_WDR_LOC', 0), run.snapshot())

    # WDRCurveFull: all 8 enable masks + signed overflow + clamp
    for mask in range(8):
        run.seed(file_seed=30 + mask)
        run.put(0x7d0c + 0x15a, halfwords(*(100 + k * 50 if k < 30 else 50000 for k in range(33))))
        run.put(0x7d0c + 0x19c, halfwords(*(200 + k * 40 if k < 30 else 40000 for k in range(33))))
        pl = bytearray(3900)
        struct.pack_into('<6I', pl, 0, mask & 1, (mask >> 1) & 1, (mask >> 2) & 1,
                         mask & 1, (mask >> 1) & 1, (mask >> 2) & 1)
        for r in range(17):
            e = 24 + r * 228
            for k in range(31):
                pl[e + k] = (r + k) & 0x7f
            struct.pack_into('<32H', pl, e + 0x20, *(min(5000, k * 200) for k in range(32)))
            struct.pack_into('<33H', pl, e + 0x60, *(50 + k * 128 if k < 30 else 60000 for k in range(33)))
            struct.pack_into('<33H', pl, e + 0xa2, *(50 + k * 150 if k < 30 else 60000 for k in range(33)))
        run.put(0x475c8, bytes(pl))
        yield f'WDRCurveFull mask={mask}', (run.call_conv('IQ_API20_SET_WDRCurveFull', 0), run.snapshot())

    # DEFOG: iso=0 vs 0xff, bypass=0/1, strength=0/50/100/255
    for iso in (0, 0xff):
        for byp in (0, 1):
            for op in (0, 1):
                run.seed(file_seed=40 + op)
                run.put(0x5368c + 4 * 17, words(byp))
                pl = struct.pack('<II17B3x', 1, op, *(min(255, i * 17) for i in range(16)), 85)
                run.put(0x499ac, pl)
                yield f'DEFOG iso={iso:#x} byp={byp} op={op}', (run.call_conv('IQ_API20_SET_DEFOG', iso), run.snapshot())

    # ALSC: all 18 DeltaMode presets + AdvEn=1 + non-27x17 grids
    for dm in range(18):
        run.seed(file_seed=50 + dm)
        pl = bytearray(8336)
        struct.pack_into('<I2B3HB3xI', pl, 0, 1, 27, 17, 2800, 4000, 6500, dm, 0)
        pl[20:46] = bytes([9] * 26)
        pl[46:72] = bytes([8] * 26)
        run.put(0x4a67c, bytes(pl))
        yield f'ALSC preset dm={dm}', (run.call_conv('IQ_API20_SET_ALSC', 0), run.snapshot())

    for gx, gy in ((5, 4), (7, 5), (27, 17)):
        run.seed(file_seed=70 + gx)
        pl = bytearray(8336)
        struct.pack_into('<I2B3HB3xI', pl, 0, 1, gx, gy, 2700, 4500, 6800, 3, 1)
        pl[20:46] = bytes(range(1, 27))
        pl[46:72] = bytes(range(101, 127))
        for ct in range(3):
            for ch in range(3):
                for y in range(gy):
                    for x in range(gx):
                        off = 72 + ((ch * 3 + ct) * 459 + y * 27 + x) * 2
                        struct.pack_into('<H', pl, off, (ct * 1000 + ch * 300 + y * 20 + x) & 0xffff)
        run.put(0x4a67c, bytes(pl))
        yield f'ALSC grid {gx}x{gy}', (run.call_conv('IQ_API20_SET_ALSC', 0), run.snapshot())


def compare_conv(stock, ours, kind):
    count = 0
    for suite in (common_cases, edge_cases):
        for (label, want), (our_label, have) in zip(suite(stock), suite(ours), strict=True):
            check(our_label, label, 'iqconv case')
            compare(have, want, f'{kind}/{label}')
            count += 1
    return count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--ours', type=Path, default=OURS, help='our full mhal.ko')
    args = parser.parse_args()
    data = IQ_FILE.read_bytes()
    stock, ours = ConvRun(args.vendor, data), ConvRun(args.ours, data)
    count = compare_cases(engine_cases(IqRun(args.vendor, data), api=True),
                          engine_cases(IqRun(args.ours, data), api=True), 'IQ')
    count += compare_conv(stock, ours, 'ours')
    print(f'ours: {count}/{count} IQ converter cases passed', flush=True)


if __name__ == '__main__':
    main()
