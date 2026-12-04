#!/usr/bin/env python3
"""Compare ISP color processing on ARM32.

Usage: mhal_isp_iqcolor_compare.py [--ours KO] [--vendor KO]
"""

import argparse
from pathlib import Path
import random
import struct

from isp_world import OURS, check, ctx_size, shadow_at, shadow_read, words
from mhal_isp_iq_compare import (
    IQ_FILE, SHADOW_SIZE, VENDOR, IqRun, compare, compare_cases, ctx_snapshot, engine_cases,
)

PATCHES = (
    'BNR', 'OBC', 'OBC_P1', 'LSC', 'ALSC', 'DPC', 'ANTICT', 'RGBIR',
    'WDRLOC', 'SpikeNR', 'YEE', 'YCUVM10', 'NR3D',
)


def halfwords(*values):
    return struct.pack(f'<{len(values)}H', *(value & 0xffff for value in values))


class ColorRun(IqRun):
    def __init__(self, ko, data):
        super().__init__(ko, data)
        self.ctx = self.mem.alloc(bytes(ctx_size(self.mem)))
        self.gains = self.mem.alloc(words(*(1024 << i for i in range(16))))

    def seed(self, *, iso=2, gain=3072, ct=4500, pipe=0, temp=36, ae=None, ccm=None):
        self.mem.write(self.ctx, bytes(ctx_size(self.mem)))
        self.mem.write(self.shadows[0], bytes(SHADOW_SIZE))
        self.mem.write(self.ne, bytes(0x200))
        self.mem.write(self.ae, ae if ae is not None else bytes([64, 64, 64, 32]) * 1024)
        in_, shadow = self.frame_input(0, gain=gain, ct=ct, pipe=pipe)
        self.mem.write(in_ + 0x1c, words(temp))
        if ccm is not None:
            self.mem.write(in_ + 0x64, halfwords(*(value & 0x1fff for value in ccm)))
        self.put(0x53774, words(self.gains, iso, gain))
        self.put(0x537a0, words(ct))
        self.put(0x537ac, words(2500, 3200, 5000, 6500, *([0] * 12)))
        self.put(0x537f8, words(*range(16)))
        self.put(0x53b88, words(in_, shadow, shadow + shadow_at(self.mem, 'flags'),
                                shadow + shadow_at(self.mem, 'mload'), self.cfg))
        self.put(0x53bac, words(self.mem.syms['pIQ_IQTrigger']))
        self.put(0x53bd8, halfwords(16, 32, 32, 1))
        self.put(0x58038, words(pipe != 4))

    def color_snapshot(self):
        ctx = ctx_snapshot(self.mem, self.mem.read(self.ctx, ctx_size(self.mem)), 'index.gain_table', 'input',
                           'shadow', 'shadow_flags', 'mload', 'cfg', 'run.methods')
        return ctx, shadow_read(self.mem, self.shadows[0])

    def call_color(self, name, *args):
        return self.world.call(name, (self.ctx, *args))


def temperature(run, mode):
    rows = b''.join(halfwords(-400 + i * 52) + bytes((50 + i * 3 + j * 5) & 255 for j in range(12))
                   for i in range(17))
    run.put(0x53414, words(1) + bytes(range(0, 160, 10)) + words(mode) + rows)
    forced = run.mem.alloc(bytes(1))
    run.call_color('IQ_Temp_Index_Check', forced)
    return run.mem.read(forced, 1)


def color_cases(run):
    rng = random.Random(0x348)
    random_bytes = rng.randbytes

    run.seed()
    yield 'automatic temperature', (temperature(run, 0), run.color_snapshot())
    for t in (35, 37, 38, 71, 255, 12, 0):
        run.mem.write(run.inputs[0] + 0x1c, words(t))
        forced = run.mem.alloc(b'\x03')
        result = run.call_color('IQ_Temp_Index_Check', forced)
        yield f'temperature {t}', (result, run.mem.read(forced, 1), run.color_snapshot())

    run.seed(ct=5100)
    run.put(0x5383c, words(*range(32)))
    for target, current in ((4400, 5300), (4900, 5400), (6300, 5100),
                            (5100, 5500), (4000, 4500), (5100, 5100)):
        yield f'CCM smoothing {target}/{current}', (
            run.call_color('IQ_CCM_smooth', target, current), run.color_snapshot())

    for effect in range(9):
        for ip in (21, 24, 26, 30, 34, 37, 40, 41):
            run.seed()
            run.put(0x1a1dc, random_bytes(0x2c64))
            run.put(0x4c7a0, words(1, effect, rng.randrange(150)))
            yield f'effect {effect} IP {ip}', (run.call_color('IQ_DoEffect', ip), run.color_snapshot())

    for levels in ((50, 50, 50), (0, 100, 0), (100, 0, 100), (25, 65, 48), (60, 45, 80)):
        run.seed()
        for off, factor in ((0x540c0, 3), (0x542c0, 2)):
            run.put(off, halfwords(*(min(1023, i * factor + 40) for i in range(256))))
        ref = run.mem.alloc(halfwords(*(min(1023, i * 4 + 16) for i in range(256))))
        output, work = (run.mem.alloc(bytes(512)) for _ in range(2))
        result = run.call_color('LutGen_GAMA_EFFECT', output, ref, work, *levels)
        yield f'gamma effect {levels}', (result, run.mem.read(output, 512), run.mem.read(work, 512))

    for temp_mode in (None, 0, 1):
        for ip in PATCHES:
            run.seed(pipe=1 if ip == 'WDRLOC' else 0)
            if temp_mode is not None:
                temperature(run, temp_mode)
            run.put(0x1a1dc, random_bytes(0x2c64))
            run.put(0x538dc, words(1))
            run.put(0x53760, words(1 << 16))
            run.put(0x1a640, b'\x05\x00\x03')
            run.put(0x95fc, random_bytes(0x40))
            for addr in (0x4a5e8, 0x4c70c):
                run.put(addr, words(1) + bytes([80, 128, 144] * 3 + [0] * 3) +
                        words(1, 100) + bytes(124))
            run.put(0x53ccc, bytes([64]) * 0x180)
            yield f'{ip} patch, temperature {temp_mode}', (
                run.call_color(f'IQ_Patch_{ip}'), run.color_snapshot())

    for pipe in (0, 1, 4):
        for case in ('empty', 'normal', 'override'):
            run.seed(pipe=pipe, iso=3, gain=5900)
            if case != 'empty':
                for channel in range(3):
                    ne = halfwords(*(i * 32 + 1 for i in range(12)))
                    ne += words(*(rng.randrange(10_000) for _ in range(12)))
                    ne += halfwords(*(12 + i for i in range(12)))
                    ne += words(*(rng.randrange(10_000) for _ in range(12)))
                    ne += halfwords(*(23 - i for i in range(12)))
                    run.mem.write(run.ne + 0xa8 * channel, ne)
            if case == 'override':
                run.mem.write(run.ne + 0x1f8, halfwords(0xdb01, 0x337f))
            run.put(0x1a2aa, halfwords(*(rng.randrange(1024) for _ in range(144))))
            run.put(0x1a3ca, halfwords(250, 1024))
            run.put(0x53ccc, random_bytes(0x180))
            yield f'NR3D pipe {pipe} {case}', (run.call_color('IQ_Patch_NR3D'), run.color_snapshot())

    for manual in (False, True):
        run.seed()
        run.put(0x1a3ca, halfwords(60, 200))
        run.put(0x4c7b8, words(1, manual))
        for row in range(17):
            run.put(0x4c7c4 + row * 0x604, halfwords(90, 120, 190, 0))
        yield f'NR3D AE trim {manual}', (run.call_color('IQ_Patch_NR3D'), run.color_snapshot())
        yield f'NR3D AE trim calls runner {manual}', (
            run.call_color('IQ_Patch_NR3D_bAEAccControlMdThGain'), run.color_snapshot())

    for mode in (1, 2, 3, 4):
        for ct, ct_index in ((2400, 0), (3200, 1), (4260, 2), (5500, 3), (6500, 3)):
            run.seed(ct=ct, ccm=(1100, -20, -56, 33, 966, 25, 10, 15, 999))
            temperature(run, mode % 2)
            for row in range(16):
                ccm = halfwords(1, row & 1, 4 * row)
                coeff = (1024 + row * 60, -170, 170 - row * 60,
                         -230, 1254, 0, -30, -95, 1149)
                ccm += halfwords(*(value & 0x1fff for value in coeff), 200 + row * 20)
                ccm += halfwords(2500, 3200, 5000, 6500, *([0] * 12))
                hsv = bytes((1, 0)) + bytes([0x83 + row] * 24) + bytes([40 + row] * 24)
                for base in (0xac7a, 0x277f8):
                    run.put(base + row * 0x3c, ccm)
                for base in (0xb03a, 0x27bb8):
                    run.put(base + row * 0x34, hsv)
                run.put(0x1caf0 + row, bytes((row * 9,)))
            run.put(0x53a76, b'\x01' * 7 + b'\x00' + b'\x01' * 4)
            run.put(0x5564c, words(*([1] * 6)))
            run.put(0x5566c, words(*([1] * 3)))
            yield f'CCM mode {mode} CT {ct}', (
                run.call_color('IQ_SET_CCM', 2, ct_index, mode), run.color_snapshot())
            run.put(0x45c10, words(mode != 2, mode & 1))
            for row in range(17):
                hue = halfwords(*(rng.randrange(-100, 101) for _ in range(24)))
                sat = halfwords(*(rng.randrange(0, 300) for _ in range(24)))
                run.put(0x45c18 + row * 0x122, (hue + sat) * 3 + bytes([90 + row, 0]))
            yield f'HSV mode {mode} CT {ct}', (
                run.call_color('IQ_SET_HSV', 2, ct_index, mode), run.color_snapshot())

    # The saturation step of the colour matrix, its limit crossed by the larger values.
    for saturation in (0, 128, 256, 512, 900, 2000):
        run.seed(ct=3200, ccm=(1024, 0, 0, 0, 1024, 0, 0, 0, 1024))
        temperature(run, 0)
        coeff = (1424, -200, -200, 40, 1000, -16, 200, -200, 1024)
        ccm = halfwords(1, 1, 20, *(value & 0x1fff for value in coeff), saturation)
        ccm += halfwords(2500, 3200, 5000, 6500, *([0] * 12))
        for row in range(16):
            for base in (0xac7a, 0x277f8):
                run.put(base + row * 0x3c, ccm)
        run.put(0x53a76, b'\x01' * 7 + b'\x00' + b'\x01' * 4)
        run.put(0x5564c, words(*([1] * 6)))
        yield f'CCM saturation {saturation}', (run.call_color('IQ_SET_CCM', 2, 1, 2), run.color_snapshot())


def calibration_cases(run):
    for name in ('OBC', 'LSC', 'ALSC', 'SDC'):
        run.seed()
        yield f'{name} wrong version', (
            run.call_color(f'pIQ_Cali_{name}_Apply', run.mem.alloc(bytes(0x40))), run.color_snapshot())
    run.seed()
    obc = b'\x03' + bytes(0x33) + halfwords(*(1024 + i for i in range(64)))
    yield 'OBC valid calibration', (
        run.call_color('pIQ_Cali_OBC_Apply', run.mem.alloc(obc)), run.color_snapshot())

    run.seed(pipe=4)
    run.put(0x53bd4, words(4))
    yield 'OBC conversion rejection', (
        run.call_color('pIQ_Cali_OBC_Apply', run.mem.alloc(obc)), run.color_snapshot())

    for count, mask in ((1, 1), (2, 3), (3, 5), (3, 7)):
        for fmt in (0, 1, 2):
            run.seed()
            header = bytearray(0x14 + 0x3c * count)
            header[0], header[0xc], header[0x10], header[0x12] = 5, count, 32, fmt
            for slot in range(count):
                header += bytes((mask & (1 << slot), 3 + slot, 0)) + bytes(fmt == 1)
                header += halfwords(320 + slot, 256 + slot, 2800 + slot * 2000)
                header += halfwords(*(600 + slot * 100 + i for i in range(3 * 32)))
                header += bytes((3, 2, 0)[fmt])
            yield f'LSC records {count}/{mask} layout {fmt}', (
                run.call_color('pIQ_Cali_LSC_Apply', run.mem.alloc(header)), run.color_snapshot())

        for width, height in ((7, 5), (5, 17), (27, 17)):
            run.seed()
            header = bytearray(0x14 + 0x34 * count)
            header[0], header[0xc], header[0x10], header[0x11] = 5, count, width, height
            for slot in range(count):
                header += bytes((mask & (1 << slot), 0)) + halfwords(2800 + slot * 2000)
                header += halfwords(*(600 + slot * 400 + i for i in range(3 * width * height)))
                header += bytes(range(2 * max(width, height)))
            yield f'ALSC records {count}/{mask} grid {width}x{height}', (
                run.call_color('pIQ_Cali_ALSC_Apply', run.mem.alloc(header)), run.color_snapshot())

    for cells in (0, 1, 128, 256, 257):
        run.seed()
        header = bytearray(0x40 + 16 * cells)
        header[0] = 4
        struct.pack_into('<I', header, 0x18, 2)
        struct.pack_into('<H', header, 0x1e, cells)
        for i in range(256):
            header += halfwords(100 + i, 300 + i, 30 + i, 0)
        yield f'SDC table length {cells}', (
            run.call_color('pIQ_Cali_SDC_Apply', run.mem.alloc(header)), run.color_snapshot())


def shading_api(run, limit=16000, lines=18):
    api = words(1) + halfwords(limit, 480, 160, 450, 150) + bytes((8, lines, 0, 0, 0, 0))
    run.put(0x53520, api + words(1, 100) + bytes(124))
    run.put(0x1a640, b'\x07\x00\x05')
    for off in (0x1a680, 0x1aa16, 0x1adac):
        run.put(off, halfwords(*range(900, 948)))


def shading_cases(run):
    # The uniform lines and their trims, seen in what the ALSC adjustment does with them.
    for y in (9, 10, 14, 15, 63, 64, 79, 128, 129):
        for pattern in ('flat', 'gradient', 'gaps', 'low-green'):
            run.seed()
            shading_api(run, limit=0x2fff, lines=12)
            ae = bytearray()
            for i in range(1024):
                col, row = i % 32, i // 32
                green = (col + row) % 64 if pattern == 'low-green' else 160
                red, blue = (140 + col, 120 + row) if pattern == 'gradient' else (140, 120)
                ae += bytes((red, green, blue, 9 if pattern == 'gaps' and i % 3 == 0 else y))
            run.mem.write(run.ae, ae)
            for frame in range(2):
                run.put(0x55bfc, words(frame))
                yield f'shading {y} {pattern} frame {frame}', (
                    run.call_color('IQ_Patch_ALSC'), run.color_snapshot())

    for pattern in ('stable', 'complex', 'slope', 'no stats'):
        run.seed()
        shading_api(run)
        if pattern == 'no stats':
            run.mem.write(run.inputs[0] + 0x54, words(0))
        else:
            ae = bytearray()
            for i in range(1024):
                step = i % 32
                red = 120 + step // 4 if pattern == 'slope' else 120
                ae += bytes((red, 140, 110, 64 if pattern == 'complex' else 40))
            run.mem.write(run.ae, ae)
        for frame in range(96):
            run.put(0x55bfc, words(frame))
            yield f'ALSC adjustment {pattern} frame {frame}', (
                run.call_color('IQ_Patch_ALSC'), run.color_snapshot())


def short_lsc_case(run):
    run.seed()
    header = bytearray(0x14 + 0x3c)
    header[0], header[0xc], header[0x10], header[0x12] = 5, 1, 3, 1
    header += bytes((1, 3, 0, 0)) + halfwords(320, 256, 2800)
    header += halfwords(*range(512, 521)) + bytes(2)
    check(run.call_color('pIQ_Cali_LSC_Apply', run.mem.alloc(header)), 0, 'short LSC status')
    for channel in range(3):
        expected = halfwords(*(512 + channel * 3 + i for i in range(3))) + bytes(58)
        for slot in range(3):
            table = run.get(0x4a3a6 + 64 * (3 * channel + slot), 64)
            compare(table, expected, 'short LSC channel data and padding')


def compare_color(stock, ours, kind):
    count = 0
    for suite in (color_cases, calibration_cases, shading_cases):
        for (label, want), (our_label, have) in zip(suite(stock), suite(ours), strict=True):
            check(our_label, label, 'color case')
            compare(have, want, f'{kind}/{label}')
            count += 1
    return count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--ours', type=Path, default=OURS, help='our full mhal.ko')
    args = parser.parse_args()
    data = IQ_FILE.read_bytes()
    stock, ours = ColorRun(args.vendor, data), ColorRun(args.ours, data)
    count = compare_cases(engine_cases(IqRun(args.vendor, data), api=True),
                          engine_cases(IqRun(args.ours, data), api=True), 'IQ')
    count += compare_color(stock, ours, 'ours')
    short_lsc_case(ColorRun(args.ours, data))
    count += 1
    print(f'ours: {count}/{count} IQ color cases passed', flush=True)


if __name__ == '__main__':
    main()
