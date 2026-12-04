#!/usr/bin/env python3
"""Compare ISP IQ API slots, defaults and converters on ARM32.

Usage: mhal_isp_iqapi_compare.py [--ours KO] [--vendor KO]
"""

import argparse
from pathlib import Path
import random
import struct


from isp_world import OURS, check, ctx_at, ctx_size, shadow_at, words
from mhal_isp_iq_compare import (
    IQ_FILE, SHADOW_SIZE, VENDOR, IqRun, compare, compare_cases, ctx_snapshot, engine_cases,
)

ENABLE_OFFSETS = {
    1: 0x497f8, 2: 0x385b4, 3: 0x3879c, 4: 0x3893c, 5: 0x389cc, 6: 0x38a5c,
    7: 0x38aec, 8: 0x36ef4, 9: 0x38c48, 10: 0x37d48, 11: 0x3a594, 12: 0x3a5e0,
    13: 0x3a62c, 14: 0x3a678, 15: 0x4548c, 16: 0x37140, 17: 0x499ac, 19: 0x45490,
    20: 0x45c10, 21: 0x46f5c, 22: 0x49504, 23: 0x40c80, 25: 0x49fa0, 26: 0x49fbc,
    27: 0x4c7a0, 28: 0x497fc, 29: 0x49ae0, 30: 0x36d54, 31: 0x385b0, 32: 0x475c4,
    33: 0x499c8, 34: 0x49f88, 35: 0x4a398, 36: 0x4a5e8, 37: 0x4a67c, 38: 0x4c70c,
    39: 0x45784, 40: 0x4998c, 41: 0x4a37c, 42: 0x39f70, 43: 0x3858c, 44: 0x3738c,
    45: 0x4c7b8, 46: 0x52e08, 47: 0x475c8, 48: 0x45088, 49: 0x49de8, 50: 0x53414,
    52: 0x53520,
}

CONVERTERS = (
    'IQ_API20_SET_CCM', 'IQ_API20_SET_CTG', 'IQ_API20_SET_YCUVM10',
    'IQ_API20_SET_ADJUV', 'IQ_API20_SET_HSV', 'IQ_API20_SET_GAMA_C2A_ISP',
    'IQ_API20_SET_R2Y', 'IQ_API20_SET_COLORTRANS', 'IQ_API20_SET_EFFECT',
    'IQ_API20_SET_TEMP', 'IQ_API20_SET_FCOLOR', 'IQ_API20_SET_YUVGAMA',
)


def halfwords(*values):
    return struct.pack(f'<{len(values)}H', *(v & 0xffff for v in values))


def s32(val):
    return val - 0x100000000 if val >= 0x80000000 else val


class ApiRun(IqRun):
    def __init__(self, ko, data):
        super().__init__(ko, data)
        self.ctx = self.mem.alloc(bytes(ctx_size(self.mem)))

    def seed(self, *, width=3840, height=2160, gamma_weight=0x201, mode=0):
        self.mem.write(self.ctx, bytes(ctx_size(self.mem)))
        self.mem.write(self.shadows[0], bytes(SHADOW_SIZE))
        in_, shadow = self.frame_input(0, gain=3072, ct=4500, pipe=0)
        self.mem.write(in_ + 0x3c, words(width, height))
        self.mem.write(in_ + 0x4e, halfwords(gamma_weight))
        self.put(0x538dc, words(mode))
        self.put(0x53b88, words(in_, shadow, shadow + shadow_at(self.mem, 'flags'),
                                shadow + shadow_at(self.mem, 'mload'), self.cfg))
        self.put(0x53bac, words(self.mem.syms['pIQ_IQTrigger']))
        self.put(0x54636, bytes([3]))
        self.put(0x545a0, bytes([6, 24, 30]))
        for off, factor in ((0x540c0, 3), (0x542c0, 2)):
            self.put(off, halfwords(*(min(1023, i * factor + 40) for i in range(256))))

    def snapshot(self):
        return ctx_snapshot(self.mem, self.mem.read(self.ctx, ctx_size(self.mem)), 'input', 'shadow',
                            'shadow_flags', 'mload', 'cfg', 'run.methods')

    def call_api(self, name, *args):
        return s32(self.world.call(name, (self.ctx, *args)))


def slots_cases(run):
    run.seed()
    run.world.call('hal_IQ_API20_InitFuncPtr', (run.ctx + ctx_at(run.mem, 'api_payloads'),))
    yield 'InitFuncPtr', run.snapshot()

    # Which blocks each slot feeds, seen in the modes and triggers IPMode_Update gives.
    for slot in range(53):
        run.seed()
        run.put(0x535b8 + 4 * slot, words(1))
        run.put(0x5368c + 4 * slot, words(1))
        yield f'IPMode_Update feeds of slot {slot}', (run.call_api('IQ_API20_IPMode_Update'), run.snapshot())

    for val in (0, 1, 2, 0x100):
        res = []
        for slot in range(53):
            run.seed()
            if slot in ENABLE_OFFSETS:
                run.put(ENABLE_OFFSETS[slot], words(val))
            r = run.call_api('hal_IQ_API20_EnGet', slot)
            stored = struct.unpack('<I', run.get(0x55b18 + 4 * slot, 4))[0]
            res.append((r, stored))
        yield f'EnGet all slots val={val:#x}', tuple(res)

    for name, off in (('bri', 0x3a594), ('lig', 0x3a5e0), ('con', 0x3a62c),
                      ('gam', 0x3a678), ('agm', 0x45088)):
        for val in (1, 2, 0x100):
            run.seed()
            run.put(off, words(val))
            yield f'EnGet slot14 {name}={val:#x}', (run.call_api('hal_IQ_API20_EnGet', 14), run.snapshot())

    for off in (0x475c8, 0x475cc, 0x475d0):
        for val in (1, 2, 0x100):
            run.seed()
            run.put(off, words(val))
            yield f'EnGet slot47 +{off:#x}={val:#x}', (run.call_api('hal_IQ_API20_EnGet', 47), run.snapshot())

    for rst in (0, 2, 14, 47, 52, 53, 54):
        run.seed()
        run.put(0x385b4, words(1))
        run.put(0x3a678, words(1))
        run.put(0x475c8, words(1))
        run.put(0x544d6, bytes([rst]))
        vals = tuple(run.call_api('hal_IQ_API20_EnGet', s) for s in (2, 14, 47))
        yield f'EnGet debug_reset={rst}', (vals, run.snapshot())

    for dirty_cfg in ((), ((2, 1),), ((2, 2),), ((2, 1), (14, 1), (50, 1))):
        run.seed()
        run.put(0x385b4, words(1))
        run.put(0x3a678, words(1))
        run.put(0x53414, words(1))
        for s, v in dirty_cfg:
            run.put(0x535b8 + 4 * s, words(v))
        yield f'Trigger_CHK {dirty_cfg}', (run.call_api('IQ_API20_Trigger_CHK'), run.snapshot())

    run.seed()
    for ip in range(50):
        run.put(0x54738 + 4 * ip, words(1))
        run.put(0x548c8 + 4 * ip, words(0x20))
    yield 'IPMode_Update all clean', (run.call_api('IQ_API20_IPMode_Update'), run.snapshot())

    for slot in (1, 2, 3, 6, 10, 14, 15, 17, 20, 21, 23, 25, 27, 29, 30, 34, 35, 37, 45, 47, 49, 50):
        for kind in ('dirty', 'enable', 'bypass'):
            run.seed()
            if kind == 'dirty':
                run.put(0x535b8 + 4 * slot, words(1))
            elif kind == 'enable' and slot in ENABLE_OFFSETS:
                run.put(ENABLE_OFFSETS[slot], words(1))
            elif kind == 'bypass':
                run.put(0x5368c + 4 * slot, words(1))
            yield f'IPMode_Update slot {slot} {kind}', (run.call_api('IQ_API20_IPMode_Update'), run.snapshot())

    for rst, en, drt in ((0, 0, 1), (0, 1, 0), (0, 1, 1), (0, 1, 2), (0, 2, 1), (27, 1, 1)):
        run.seed()
        run.put(0x544d6, bytes([rst]))
        run.put(0x4c7a0, words(en))
        run.put(0x535b8 + 4 * 27, words(drt))
        yield f'IPMode_Update effect rst={rst} en={en} drt={drt}', (
            run.call_api('IQ_API20_IPMode_Update'), run.snapshot())

    run.seed()
    run.put(0x5368c + 4 * 2, words(2))
    run.put(0x535b8 + 4 * 2, words(2))
    yield 'IPMode_Update bypass=2 dirty=2', (run.call_api('IQ_API20_IPMode_Update'), run.snapshot())

    # hal_IQ_API20_SET_ALL across all slots 0..54 (with valid shifts for saturation)
    valid_sat = bytes([42, 5, 5, 5, 6, 7, 10, 20, 30, 40, 50, 60,
                       5, 5, 5, 6, 7, 11, 21, 31, 41, 51, 61, 99])
    for slot in range(55):
        run.seed()
        if slot == 3:
            run.put(0x3879c, words(1, 0))
            for i in range(16):
                run.put(0x3879c + 8 + i * 24, valid_sat)
            run.put(0x3879c + 392, valid_sat)
        elif slot in ENABLE_OFFSETS and slot not in (1, 31, 32, 36, 38, 52):
            run.put(ENABLE_OFFSETS[slot], words(1))
        yield f'SET_ALL slot {slot}', (run.call_api('hal_IQ_API20_SET_ALL', slot, 3), run.snapshot())


def init_params_cases(run):
    rng = random.Random(0x35301)

    for idx, (w, h, lsc_shift) in enumerate((
        (3840, 2160, 13), (3840, 2160, 0), (1920, 1080, 0),
        (640, 480, 0), (32, 32, 0), (0, 0, 0),
    )):
        run.seed(width=w, height=h)
        run.put(0x002c2, rng.randbytes(0x1a1d8 - 0x002c2))
        run.put(0x1a1dc, rng.randbytes(0x1ce40 - 0x1a1dc))
        run.put(0x0391e, bytes([lsc_shift]))
        run.put(0x5351c, bytes([0x24]))  # TemperatureInfo must be preserved
        r = run.call_api('hal_IQ_API20_InitParameters', run.ctx + ctx_at(run.mem, 'api_payloads'))
        yield f'InitParameters random #{idx} {w}x{h} shift={lsc_shift}', (r, run.snapshot())

    # Edge cases for all 11 computed formulas
    run.seed(width=1920, height=1080)
    run.put(0x0391e, bytes([0x11]))
    # NR3D: +0x42..+0x52 edges
    for i in range(16):
        w0 = (0, 5, 16, 17, 255)[i % 5]
        wb = (0, 10, 16, 40, 3)[i % 5]
        run.put(0x00666 + i * 0x2fa + 0x42, bytes([w0] * 16 + [wb]))
    run.put(0x1a238 + 0x42, bytes([5] * 16 + [25]))
    # CCM: negative 13-bit coeffs
    ccm_edge = halfwords(1224, 0x1f38, 0, 0x1e0c, 0x1e0c, 0x1e0c, 2000, 2000, 2000)
    for i in range(16):
        run.put(0x0ac80 + i * 0x3c, ccm_edge)
    # CrossTalk wrap
    for i in range(16):
        run.put(0x0774c + i * 0x20 + 8, bytes([(i * 19) & 255]))
    run.put(0x1b384 + 8, bytes([32]))
    # DynamicDP shifts
    for i in range(16):
        run.put(0x06c3c + i * 0xb0 + 0x0c, halfwords(0x0350 + i * 17))
        run.put(0x06c3c + i * 0xb0 + 0x24, halfwords(0x05a0 + i * 31))
        run.put(0x06c3c + i * 0xb0 + 0x2e, halfwords(0x0ff0 - i * 29))
    # HSV sign-magnitude including 128
    hsv_bytes = bytes([0, 1, 64, 65, 127, 128, 129, 192, 193, 255] + list(range(14)))
    for i in range(16):
        run.put(0x0b03a + i * 0x34 + 2, hsv_bytes)
    run.put(0x1bae0 + 2, hsv_bytes)
    # UVM DESAT_BYMOT edges (0, 1, 64, 127, 128, 129, 200, 255)
    desat_edges = [0, 1, 64, 127, 128, 129, 200, 255]
    for i in range(16):
        run.put(0x157f3 + i * 0x16 + 4, bytes([desat_edges[i % len(desat_edges)]]))
    run.put(0x1c572 + 4, bytes([129]))
    # MXNR / XNR / ALSC wrap
    for i in range(16):
        run.put(0x15e53 + i * 0x1a + 4, bytes([i * 3]))
        run.put(0x15e53 + i * 0x1a + 0x0c, halfwords(*(i * 40 + k * 70 for k in range(6))))
        run.put(0x11422 + i * 0x26 + 0x22, halfwords(i * 30))
    run.put(0x03b99, bytes([255]))
    run.put(0x03b9b, bytes([16]))
    run.put(0x5351c, bytes([0x33]))
    r = run.call_api('hal_IQ_API20_InitParameters', run.ctx + ctx_at(run.mem, 'api_payloads'))
    yield 'InitParameters computed edges', (r, run.snapshot())


def converter_cases(run):
    rng = random.Random(0x35302)

    # 1. Blocked check (ctx+0x53bd4 == 4) for all 12 converters
    for name in CONVERTERS:
        run.seed()
        run.put(0x53bd4, words(4))
        yield f'blocked {name}', (run.call_api(name, 0), run.snapshot())

    # 2. CCM
    for case in ('disabled', 'bypass', 'auto_day', 'auto_night_isoact',
                 'auto_night_noisoact', 'manual_day', 'manual_night_isoact'):
        run.seed(mode=1 if 'night' in case else 0)
        en = 0 if case == 'disabled' else 1
        op = 1 if 'manual' in case else 0
        iso_act = 1 if 'isoact' in case and 'noisoact' not in case else 0
        if case == 'bypass':
            run.put(0x5368c + 4 * 2, words(1))
        buf = bytearray(488)
        struct.pack_into('<III', buf, 0, en, op, iso_act)
        for i in range(16):
            off = 12 + i * 28
            struct.pack_into('<H', buf, off, 2000 + i * 300)
            vals = [1224 + i, 0x1f38, 0, 999, 0x1e0c, 0x1e0c, 0x1e0c, 999, 2000, 2000, 2000, 999]
            struct.pack_into('<12H', buf, off + 2, *vals)
            buf[off + 26] = 40 + i * 4
        struct.pack_into('<12H', buf, 460,
                         1300, 0x1f00, 0x1fc4, 777, 0x1e0c, 0x1e0c, 0x1e0c, 777, 0x1ff0, 16, 1024, 777)
        buf[484] = 73
        run.put(0x385b4, buf)
        run.put(0x277f8, bytes([0x5a]) * (16 * 0x3c))
        run.put(0x1caf0, bytes([0x77]) * 16)
        yield f'CCM {case}', (run.call_api('IQ_API20_SET_CCM', 0), run.snapshot())

    # 3. HSV
    hues = [-32768, -65, -64, -63, -1, 0, 1, 63, 64, 65, 127, 128, 32767] + [-10, 10] * 5 + [0]
    sats = [0, 1, 128, 254, 255, 256, 300, 65535] + [64] * 16
    for en, op, byp in ((0, 0, 0), (1, 0, 0), (1, 1, 0), (1, 0, 1)):
        run.seed()
        run.put(0x5368c + 4 * 20, words(byp))
        run.put(0x45c10, words(en, op))
        for i in range(16):
            off = 0x45c10 + 8 + i * 290
            run.put(off, struct.pack('<24h', *hues))
            run.put(off + 48, halfwords(*sats))
            run.put(off + 192, struct.pack('<24h', *reversed(hues)))
            run.put(off + 240, halfwords(*reversed(sats)))
        run.put(0x45c10 + 4648, struct.pack('<24h', *hues))
        run.put(0x45c10 + 4696, halfwords(*sats))
        run.put(0x45c10 + 4840, struct.pack('<24h', *reversed(hues)))
        run.put(0x45c10 + 4888, halfwords(*reversed(sats)))
        run.put(0x27bb8, bytes([0xaa]) * (16 * 0x34))
        run.put(0x1cb00, bytes([0xbb]) * (16 * 0x34))
        yield f'HSV en={en} op={op} byp={byp}', (run.call_api('IQ_API20_SET_HSV', 0), run.snapshot())

    # 4. YCUVM10 & ADJUV
    valid_sat = bytes([42, 5, 5, 5, 6, 7, 10, 20, 30, 40, 50, 60,
                       5, 5, 5, 6, 7, 11, 21, 31, 41, 51, 61, 99])
    for en, op, byp in ((0, 0, 0), (1, 0, 0), (1, 1, 0), (1, 0, 1)):
        run.seed()
        run.put(0x5368c + 4 * 3, words(byp))
        run.put(0x3879c, words(en, op))
        for i in range(16):
            row = bytearray(valid_sat)
            row[0] = (40 + i * 5) & 127
            row[23] = (10 + i * 9) & 255
            run.put(0x3879c + 8 + i * 24, row)
        run.put(0x3879c + 392, valid_sat)
        run.put(0x36c51, bytes([0xaa]) * (16 * 0x0e))
        run.put(0x32671, bytes([0xbb]) * (16 * 0x50))
        yield f'YCUVM10 en={en} op={op} byp={byp}', (run.call_api('IQ_API20_SET_YCUVM10', 0), run.snapshot())
        yield f'ADJUV en={en} op={op} byp={byp}', (run.call_api('IQ_API20_SET_ADJUV', 0), run.snapshot())

    for label, en, op, bad_where, sfts in (
        ('sum4_224_sum5_256', 1, 1, 'man_y', [6, 6, 6, 5, 5]),
        ('sum4_256_fail', 1, 1, 'man_y', [6, 6, 6, 6, 0]),
        ('sum5_240_fail', 1, 1, 'man_y', [6, 6, 6, 5, 4]),
        ('bad_ssft_fail', 1, 1, 'man_s', [6, 6, 6, 6, 0]),
        ('bad_auto_in_manual', 1, 1, 'auto3_y', [6, 6, 6, 6, 0]),
        ('bad_man_in_auto', 1, 0, 'man_y', [0, 0, 0, 0, 0]),
        ('disabled_bad_shifts', 0, 0, 'man_y', [0, 0, 0, 0, 0]),
    ):
        run.seed()
        run.put(0x3879c, words(en, op))
        for i in range(16):
            run.put(0x3879c + 8 + i * 24, valid_sat)
        run.put(0x3879c + 392, valid_sat)
        if bad_where == 'man_y':
            run.put(0x3879c + 393, bytes(sfts))
        elif bad_where == 'man_s':
            run.put(0x3879c + 404, bytes(sfts))
        elif bad_where == 'auto3_y':
            run.put(0x3879c + 8 + 3 * 24 + 1, bytes(sfts))
        run.put(0x32671, bytes([0xbb]) * (16 * 0x50))
        yield f'ADJUV shift {label}', (run.call_api('IQ_API20_SET_ADJUV', 0), run.snapshot())

    # 5. CTG
    for byp in (0, 1, 2):
        for val in (0, 1, 2):
            run.seed()
            run.put(0x5368c + 4 * 15, words(byp))
            run.put(0x4548c, words(val))
            run.put(0x53762, bytes([9]))
            yield f'CTG byp={byp} val={val}', (run.call_api('IQ_API20_SET_CTG', 0), run.snapshot())

    # 6. R2Y
    for en, byp in ((0, 0), (1, 0), (1, 1)):
        run.seed()
        run.put(0x5368c + 4 * 34, words(byp))
        run.put(0x49f88, words(en) + halfwords(511, 0x1e54, 0x1fad, 306, 601, 117, 0x1f53, 0x1ead, 511) + bytes([1, 0]))
        run.put(0x2df78, bytes([0xaa]) * 0x18)
        yield f'R2Y en={en} byp={byp}', (run.call_api('IQ_API20_SET_R2Y', 0), run.snapshot())

    # 7. COLORTRANS
    ct_mats = (
        ('bt601', [66, 129, 25, 0x3da, 0x3b6, 112, 112, 0x3a2, 0x3ee]),
        ('neg_eye', [0x300, 0, 0, 0, 0x300, 0, 0, 0, 0x300]),
        ('rand', [rng.randrange(1024) for _ in range(9)]),
    )
    for en, byp in ((0, 0), (1, 1)):
        run.seed()
        run.put(0x5368c + 4 * 25, words(byp))
        run.put(0x49fa0, words(en) + halfwords(64, 0x7f0, 100, *ct_mats[0][1]))
        run.put(0x36d31, bytes([0xaa]) * 0x20)
        yield f'COLORTRANS en={en} byp={byp}', (run.call_api('IQ_API20_SET_COLORTRANS', 0), run.snapshot())
    for label, mat in ct_mats:
        run.seed()
        run.put(0x49fa0, words(1) + halfwords(64, 0x7f0, 100, *mat))
        run.put(0x36d31, bytes([0xaa]) * 0x20)
        yield f'COLORTRANS {label}', (run.call_api('IQ_API20_SET_COLORTRANS', 0), run.snapshot())

    # 8. EFFECT & TEMP
    for byp in (0, 1, 2):
        run.seed()
        run.put(0x5368c + 4 * 27, words(byp))
        run.put(0x4c7a0, words(1, 3, 50))
        yield f'EFFECT byp={byp}', (run.call_api('IQ_API20_SET_EFFECT', 0), run.snapshot())
    for byp in (0, 1):
        run.seed()
        run.put(0x5368c + 4 * 50, words(byp))
        yield f'TEMP byp={byp}', (run.call_api('IQ_API20_SET_TEMP', 0), run.snapshot())

    # 9. FCOLOR
    for dm_en, dm_byp, fc_en, fc_op, fc_byp, iso_arg, dbg in (
        (0, 0, 1, 1, 0, 0, 0),
        (0, 0, 1, 1, 0, 0, 1),
        (0, 0, 1, 1, 0, 0, 2),
        (0, 0, 1, 0, 0, 0, 0),
        (1, 0, 1, 1, 0, 0, 0),
        (0, 1, 1, 1, 0, 0, 0),
        (1, 0, 1, 1, 0, 0xff, 0),
        (0, 0, 1, 0, 1, 0, 0),
        (1, 0, 0, 0, 1, 0, 0),
        (0, 0, 0, 0, 0, 0, 0),
    ):
        run.seed()
        run.put(0x0a5ba, rng.randbytes(16 * 0x6c))
        run.put(0x27138, bytes([0xaa]) * (16 * 0x6c))
        run.put(0x36d54, words(dm_en, 1))
        run.put(0x5368c + 4 * 30, words(dm_byp))
        run.put(0x5368c + 4 * 6, words(fc_byp))
        run.put(0x38a5c, words(fc_en, fc_op))
        for i in range(16):
            run.put(0x38a5c + 8 + i * 8, words(i & 1) + bytes([i & 1, i & 7, 10 + i, 0]))
        run.put(0x38a5c + 136, words(dbg) + bytes([1, 5, 22, 0]))
        yield f'FCOLOR dm=({dm_en},{dm_byp}) fc=({fc_en},{fc_op},{fc_byp}) iso={iso_arg} dbg={dbg}', (
            run.call_api('IQ_API20_SET_FCOLOR', iso_arg), run.snapshot())

    # 10. GAMA_C2A_ISP
    file_gamma_row = bytearray(0x608)
    file_gamma_row[0] = 1
    for k in range(256):
        struct.pack_into('<H', file_gamma_row, 2 + 2 * k, k * 2)
        struct.pack_into('<H', file_gamma_row, 0x202 + 2 * k, k * 3)
        struct.pack_into('<H', file_gamma_row, 0x402 + 2 * k, k * 4)

    def seed_gamma(*, gam_en=0, gam_op=0, agm_en=0, gw=0x201, byp=(), bri=None, lig=None, con=None):
        run.seed(gamma_weight=gw)
        for i in range(16):
            run.put(0x0b37a + i * 0x608, file_gamma_row)
        run.put(0x27ef8, bytes([0xaa]) * (16 * 0x608))
        run.put(0x3a678, words(gam_en, gam_op))
        for i in range(16):
            off = 0x3a678 + 8 + i * 1536
            run.put(off, halfwords(*(min(1023, k * 4) for k in range(256))))
            run.put(off + 512, halfwords(*(min(1023, k * 3 + i) for k in range(256))))
            run.put(off + 1024, halfwords(*(min(1023, k * 2 + i) for k in range(256))))
        run.put(0x3a678 + 24584, halfwords(*(min(1023, k + 10) for k in range(256))))
        run.put(0x3a678 + 25096, halfwords(*(min(1023, k * 2 + 20) for k in range(256))))
        run.put(0x3a678 + 25608, halfwords(*(min(1023, k * 3 + 30) for k in range(256))))
        run.put(0x45088, words(agm_en) + halfwords(*([1000] * 256)) + halfwords(*([100] * 256)))
        for slot in byp:
            run.put(0x5368c + 4 * slot, words(1))
        for off, spec in ((0x3a594, bri), (0x3a5e0, lig), (0x3a62c, con)):
            if spec is not None:
                en, op, vals, man = spec
                run.put(off, words(en, op, *vals, man))

    for label, kw in (
        ('off', {}),
        ('auto', {'gam_en': 1, 'gam_op': 0}),
        ('manual', {'gam_en': 1, 'gam_op': 1}),
        ('bypass14', {'gam_en': 1, 'byp': (14,), 'bri': (1, 1, [50] * 16, 80)}),
        ('agm_with_gam_off', {'gam_en': 0, 'agm_en': 1, 'gw': 0x101}),
        ('bri_auto', {'bri': (1, 0, [30 + i * 4 for i in range(16)], 70)}),
        ('lig_manual', {'lig': (1, 1, [50] * 16, 75)}),
        ('con_manual', {'con': (1, 1, [50] * 16, 85)}),
        ('all_levels_auto', {
            'gam_en': 1, 'gam_op': 0,
            'bri': (1, 0, [20 + i * 3 for i in range(16)], 60),
            'lig': (1, 0, [30 + i * 3 for i in range(16)], 65),
            'con': (1, 0, [40 + i * 3 for i in range(16)], 70),
        }),
        ('levels_bypassed', {
            'byp': (11, 12, 13),
            'bri': (1, 1, [50] * 16, 80),
            'lig': (1, 1, [50] * 16, 80),
            'con': (1, 1, [50] * 16, 80),
        }),
        ('agm_plus_bri', {
            'gam_en': 1, 'gam_op': 1, 'agm_en': 1, 'gw': 0x101,
            'bri': (1, 1, [50] * 16, 65),
        }),
    ):
        seed_gamma(**kw)
        yield f'GAMA_C2A_ISP {label}', (run.call_api('IQ_API20_SET_GAMA_C2A_ISP', 0), run.snapshot())

    for gw in (0, 1, 0x101, 0x1ff, 0x200, 0x201, 0x202, 0x301, 0x3ff, 0x400, 0x401, 0x402, 0x500):
        seed_gamma(gam_en=1, gam_op=1, agm_en=1, gw=gw)
        yield f'GAMA_C2A_ISP agm gw={gw:#x}', (run.call_api('IQ_API20_SET_GAMA_C2A_ISP', 0), run.snapshot())

    # 11. YUVGAMA (including cascade to DEFOG when iso != 0xff)
    for en, op, byp, df_en, iso_arg in (
        (0, 0, 0, 0, 0),
        (1, 0, 0, 0, 0),
        (1, 1, 0, 0, 0),
        (1, 0, 1, 0, 0),
        (1, 1, 0, 1, 0),
        (1, 1, 0, 1, 0xff),
    ):
        run.seed()
        run.put(0x5368c + 4 * 23, words(byp))
        run.put(0x40c80, words(en, op))
        run.put(0x499ac, words(df_en, 1) + bytes([50] * 16 + [80]))
        run.put(0x15ff3, rng.randbytes(16 * 0x40e))
        run.put(0x32b71, bytes([0xaa]) * (16 * 0x40e))
        for i in range(16):
            run.put(0x40c80 + 8 + i * 1024,
                    halfwords(*((k * 3 + i) & 1023 for k in range(256))) +
                    halfwords(*((k * 2 + i) & 511 for k in range(128))) +
                    halfwords(*((k * 4 + i) & 511 for k in range(128))))
        run.put(0x40c80 + 16392,
                halfwords(*(k + 10 for k in range(256))) +
                halfwords(*(k + 20 for k in range(128))) +
                halfwords(*(k + 30 for k in range(128))))
        yield f'YUVGAMA en={en} op={op} byp={byp} df={df_en} iso={iso_arg}', (
            run.call_api('IQ_API20_SET_YUVGAMA', iso_arg), run.snapshot())


def compare_iqapi(stock, ours, kind):
    count = 0
    for suite in (slots_cases, init_params_cases, converter_cases):
        for (label, want), (our_label, have) in zip(suite(stock), suite(ours), strict=True):
            check(our_label, label, 'iqapi case')
            compare(have, want, f'{kind}/{label}')
            count += 1
    return count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--ours', type=Path, default=OURS, help='our full mhal.ko')
    args = parser.parse_args()
    data = IQ_FILE.read_bytes()
    stock, ours = ApiRun(args.vendor, data), ApiRun(args.ours, data)
    count = compare_cases(engine_cases(IqRun(args.vendor, data), api=True),
                          engine_cases(IqRun(args.ours, data), api=True), 'IQ')
    count += compare_iqapi(stock, ours, 'ours')
    print(f'ours: {count}/{count} IQ API cases passed', flush=True)


if __name__ == '__main__':
    main()
